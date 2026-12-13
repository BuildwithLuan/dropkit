/* dropkitd - DropKit precision infusion controller.
 *
 *  - control thread: SCHED_FIFO, woken by a periodic timer PULSE (QNX),
 *    fuses encoder + flow sensor, closes the dose loop, runs the safety
 *    supervisor and drives the virtual pump every period (default 1 ms).
 *  - /dev/dropkit resource manager (QNX): `cat` for status, `echo cmd >`
 *    for commands. Message passing makes the server thread inherit the
 *    client's priority.
 *  - logger thread: low priority, 1 Hz CSV. Shares one mutex with the
 *    control thread; the mutex uses PTHREAD_PRIO_INHERIT (switchable with -n
 *    to demonstrate priority inversion).
 *
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE. Educational demo driving a simulated pump only.
 */
#define _GNU_SOURCE
#include "dk_plat.h"
#include "dk_ctrl.h"
#include "dk_stats.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#else
#include <sys/stat.h>
#include <fcntl.h>
#endif

/* ------------------------------------------------------------------ */
static struct {
    int    ctrl_prio, log_prio, io_prio, cpu, pi, inversion_cs_us, open_loop, timing_n;
    long   period_us;
    double rate_ml_h, vtbi_ml, duration_s, fault_at_s, hang_at_s;
    long   hang_ms;
    uint32_t fault_bits;
    const char *log_path, *report_path;
} opt = { 63, 10, 10, -1, 1, 0, 0, 3, 1000, 10.0, 0, 0, -1, -1, 0, 0, "/tmp/dropkit_log.csv", "/tmp/dropkit_report.txt" };

static dk_hw_t        *hw;
static pthread_mutex_t lock;
static dk_ctrl_t       ctl;
static dk_jitter_t     jit;
static dk_trumpet_t    trump;
static volatile long   hang_req_ms;
static volatile int    finished;
static double          t_now;          /* s since control start */
static double          alarm_latency_ms = -1;
static double          truth_at_start_ul, truth_at_end_ul, cmd_at_end_ul, est_at_end_ul;
static double          wd_stale_ms = -1;

static double truth_ul(void) { return (double)__atomic_load_n(&hw->truth_delivered_nl, __ATOMIC_ACQUIRE) / 1000.0; }

/* ------------------------------------------------------------------ */
static int parse_fault(const char *s, uint32_t *bits)
{
    if (!strcmp(s, "occlusion")) *bits = DK_FAULT_OCCLUSION;
    else if (!strcmp(s, "air")) *bits = DK_FAULT_AIR;
    else if (!strcmp(s, "freeflow")) *bits = DK_FAULT_FREEFLOW;
    else if (!strcmp(s, "runaway")) *bits = DK_FAULT_RUNAWAY;
    else if (!strcmp(s, "clear")) *bits = 0;
    else return -1;
    return 0;
}

/* Called with `lock` held. Returns 0 or an errno. */
static int handle_cmd(char *line)
{
    char w[4][32] = {{0}};
    int n = sscanf(line, "%31s %31s %31s %31s", w[0], w[1], w[2], w[3]);
    if (n <= 0) return EINVAL;
    if (!strcmp(w[0], "start") && n >= 2) {
        if (ctl.state == DK_RUNNING || ctl.state == DK_ZEROING) return EBUSY;
        ctl.closed_loop = !opt.open_loop;
        dk_ctrl_start(&ctl, atof(w[1]), n >= 3 ? atof(w[2]) : 0);
        truth_at_start_ul = truth_ul();
        dk_trumpet_init(&trump, ctl.rate_ul_s);
        return ctl.state == DK_ZEROING ? 0 : EINVAL;
    }
    if (!strcmp(w[0], "stop"))  { dk_ctrl_stop(&ctl); return 0; }
    if (!strcmp(w[0], "reset")) {
        if (hw->fault_active) return EBUSY;          /* clear the cause first */
        hw->wd_tripped = 0; dk_ctrl_reset(&ctl); alarm_latency_ms = -1; return 0;
    }
    if (!strcmp(w[0], "fault") && n >= 2) {
        uint32_t b;
        if (parse_fault(w[1], &b)) return EINVAL;
        __atomic_store_n(&hw->fault_request, b ? (hw->fault_request | b) : 0, __ATOMIC_RELEASE);
        return 0;
    }
    if (!strcmp(w[0], "hang") && n >= 2) { hang_req_ms = atol(w[1]); return 0; }
    if (!strcmp(w[0], "loop") && n >= 2) { opt.open_loop = !strcmp(w[1], "open"); ctl.closed_loop = !opt.open_loop; return 0; }
    return EINVAL;
}

/* Called with `lock` held. */
static int format_status(char *b, size_t n)
{
    return snprintf(b, n,
        "state=%s\nalarm=%s\nrate_ml_h=%.3f\nvtbi_ml=%.3f\n"
        "programmed_ul=%.3f\nestimated_ul=%.3f\nsensor_ul=%.3f\n"
        "syringe_gain_est=%.5f\nloop=%s\npressure_mmhg=%.1f\nflow_ul_s=%.3f\n"
        "relay=%s\nwatchdog=%s\nfaults=0x%x\nticks=%llu\njitter_max_us=%.1f\n"
        "jitter_p999_us=%.0f\ndeadline_misses=%llu\nalarm_latency_ms=%.2f\n",
        dk_state_name(ctl.state), dk_alarm_name(ctl.alarm), ctl.rate_ul_s * 3.6, ctl.vtbi_ul / 1000.0,
        ctl.cmd_ul, ctl.est_ul, ctl.sens_ul, ctl.g_hat, ctl.closed_loop ? "closed" : "open",
        hw->pressure_dmmhg / 10.0, hw->flow_nl_s / 1000.0,
        hw->pump_enable ? "closed" : "open", hw->wd_tripped ? "TRIPPED" : "ok",
        hw->fault_active, (unsigned long long)jit.n,
        jit.n ? (double)(jit.max_ns > -jit.min_ns ? jit.max_ns : -jit.min_ns) / 1000.0 : 0.0,
        dk_jitter_pct_us(&jit, 99.9), (unsigned long long)jit.misses, alarm_latency_ms);
}

/* ------------------------------------------------------------------ */
static void *control_thread(void *arg)
{
    (void)arg;
    dk_pin_cpu(opt.cpu);
    dk_timer_t tm;
    long period_ns = opt.period_us * 1000L;
    if (dk_timer_start(&tm, period_ns, opt.ctrl_prio)) { finished = 1; return NULL; }
    double sec_acc = 0, truth_mark = truth_ul();
    dk_alarm_t prev_alarm = DK_ALM_NONE;
    int auto_started = 0, fault_done = 0, hang_done = 0, warm = 0;
    long skip_jit = 0;
    int stopping = 0;          /* ticks to ignore after an injected hang (queued pulses) */

    while (!finished) {
        int64_t dt_ns = dk_timer_wait(&tm);
        if (dt_ns < 0) break;
        uint64_t t0 = dk_now_ns();
        pthread_mutex_lock(&lock);

        double dt = (double)dt_ns * 1e-9;
        t_now += dt;
        int late = dt_ns > period_ns + period_ns / 2;
        uint32_t relay = __atomic_load_n(&hw->pump_enable, __ATOMIC_ACQUIRE) && !hw->wd_tripped;
        dk_inputs_t in = {
            .dt = dt, .encoder = __atomic_load_n(&hw->encoder_steps, __ATOMIC_ACQUIRE),
            .flow = hw->flow_nl_s / 1000.0, .pressure = hw->pressure_dmmhg / 10.0,
            .bubble = (int)hw->bubble, .relay_on = (int)relay, .late = late,
        };
        if (!warm) { ctl.enc_last = in.encoder; warm = 1; }
        dk_ctrl_tick(&ctl, &in);

        /* outputs to the (virtual) hardware */
        __atomic_store_n(&hw->cmd_rate_msps, ctl.out_msps, __ATOMIC_RELEASE);
        __atomic_store_n(&hw->pump_enable, (uint32_t)(ctl.out_enable && !hw->wd_tripped), __ATOMIC_RELEASE);
        hw->wd_armed = (ctl.state == DK_RUNNING);
        __atomic_add_fetch(&hw->ctrl_heartbeat, 1, __ATOMIC_RELEASE);

        /* bookkeeping for the report */
        if (ctl.alarm != prev_alarm && ctl.alarm != DK_ALM_NONE) {
            if (hw->fault_active && hw->fault_applied_ns)
                alarm_latency_ms = (double)(dk_now_ns() - hw->fault_applied_ns) / 1e6;
            if (ctl.alarm == DK_ALM_WATCHDOG) wd_stale_ms = hw->wd_stale_ns / 1e6;
            printf("[%8.3f s] ALARM %s -> pump stopped (relay %s)%s\n", t_now, dk_alarm_name(ctl.alarm),
                   hw->pump_enable ? "closed" : "open", "");
            if (alarm_latency_ms >= 0) printf("[%8.3f s] detection latency from fault: %.2f ms\n", t_now, alarm_latency_ms);
            fflush(stdout);
        }
        prev_alarm = ctl.alarm;
        if (ctl.state == DK_RUNNING) {
            sec_acc += dt;
            if (sec_acc >= 1.0) { double t = truth_ul(); dk_trumpet_add(&trump, t - truth_mark); truth_mark = t; sec_acc -= 1.0; }
        } else { truth_mark = truth_ul(); sec_acc = 0; }

        /* scripted run (-t) */
        if (opt.duration_s > 0) {
            if (!auto_started && t_now > 0.2) {
                char c[64]; snprintf(c, sizeof c, "start %f %f", opt.rate_ml_h, opt.vtbi_ml);
                handle_cmd(c); auto_started = 1;
            }
            if (!fault_done && opt.fault_at_s >= 0 && t_now >= opt.fault_at_s) {
                __atomic_store_n(&hw->fault_request, opt.fault_bits, __ATOMIC_RELEASE);
                printf("[%8.3f s] injecting fault 0x%x\n", t_now, opt.fault_bits); fflush(stdout);
                fault_done = 1;
            }
            if (!hang_done && opt.hang_at_s >= 0 && t_now >= opt.hang_at_s) {
                hang_req_ms = opt.hang_ms; hang_done = 1;
            }
            if (!stopping && t_now >= opt.duration_s) {
                cmd_at_end_ul = ctl.cmd_ul; est_at_end_ul = ctl.est_ul;
                dk_ctrl_stop(&ctl);
                __atomic_store_n(&hw->cmd_rate_msps, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&hw->pump_enable, 0, __ATOMIC_RELEASE);
                stopping = 1;
            }
            if (stopping && t_now >= opt.duration_s + 2.0) {   /* let the line drain */
                truth_at_end_ul = truth_ul();
                finished = 1;
            }
        }
        long hang = hang_req_ms; hang_req_ms = 0;
        pthread_mutex_unlock(&lock);

        int64_t exec = (int64_t)(dk_now_ns() - t0);
        if (skip_jit > 0) skip_jit--;
        else if (ctl.state == DK_RUNNING || opt.duration_s > 0)
            dk_jitter_add(&jit, dt_ns - period_ns, exec, late);

        if (hang > 0) {   /* fault injection: simulate a stuck control loop */
            printf("[%8.3f s] control loop HANGS for %ld ms (fault injection)\n", t_now, hang); fflush(stdout);
            dk_busy_ns((uint64_t)hang * 1000000ull);
            skip_jit = hang * 1000L / opt.period_us + 20;   /* do not count the hang as timer jitter */
        }
    }
    return NULL;
}

static void *logger_thread(void *arg)
{
    (void)arg;
    dk_pin_cpu(opt.cpu);
    FILE *f = fopen(opt.log_path, "w");
    if (f) fprintf(f, "t_s,state,alarm,programmed_ul,estimated_ul,truth_ul,gain_est,pressure_mmhg,jitter_max_us,misses\n");
    while (!finished) {
        sleep(1);
        char row[256];
        pthread_mutex_lock(&lock);
        if (opt.inversion_cs_us > 0) dk_busy_ns((uint64_t)opt.inversion_cs_us * 1000ull); /* long critical section */
        snprintf(row, sizeof row, "%.3f,%s,%s,%.3f,%.3f,%.3f,%.5f,%.1f,%.1f,%llu\n", t_now,
                 dk_state_name(ctl.state), dk_alarm_name(ctl.alarm), ctl.cmd_ul, ctl.est_ul,
                 truth_ul() - truth_at_start_ul, ctl.g_hat, hw->pressure_dmmhg / 10.0,
                 jit.n ? (jit.max_ns > -jit.min_ns ? jit.max_ns : -jit.min_ns) / 1000.0 : 0.0,
                 (unsigned long long)jit.misses);
        pthread_mutex_unlock(&lock);
        if (f) { fputs(row, f); fflush(f); }
    }
    if (f) fclose(f);
    return NULL;
}

/* ------------------------------------------------------------------ */
#ifdef __QNXNTO__
static char rd_buf[2048]; static int rd_len;

static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int st;
    if ((st = iofunc_read_verify(ctp, msg, ocb, NULL)) != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    if (ocb->offset == 0) {          /* fresh snapshot for every new read pass */
        pthread_mutex_lock(&lock);
        rd_len = format_status(rd_buf, sizeof rd_buf);
        pthread_mutex_unlock(&lock);
    }
    size_t left = ocb->offset < rd_len ? (size_t)(rd_len - ocb->offset) : 0;
    size_t nb = msg->i.nbytes < left ? msg->i.nbytes : left;
    MsgReply(ctp->rcvid, (long)nb, rd_buf + ocb->offset, nb);
    ocb->offset += nb;
    return _RESMGR_NOREPLY;
}

static int io_write(resmgr_context_t *ctp, io_write_t *msg, RESMGR_OCB_T *ocb)
{
    int st;
    char buf[256];
    if ((st = iofunc_write_verify(ctp, msg, ocb, NULL)) != EOK) return st;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE) return ENOSYS;
    size_t nb = _IO_WRITE_GET_NBYTES(msg), take = nb < sizeof buf - 1 ? nb : sizeof buf - 1;
    if (resmgr_msgget(ctp, buf, take, sizeof msg->i) == -1) return errno;
    buf[take] = 0;
    pthread_mutex_lock(&lock);
    st = handle_cmd(buf);
    pthread_mutex_unlock(&lock);
    if (st) return st;
    _IO_SET_WRITE_NBYTES(ctp, nb);
    return _RESMGR_NPARTS(0);
}

static int run_resmgr(void)
{
    static resmgr_connect_funcs_t cf; static resmgr_io_funcs_t iof; static iofunc_attr_t attr;
    resmgr_attr_t ra; memset(&ra, 0, sizeof ra);
    ra.nparts_max = 1; ra.msg_max_size = 2048;
    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return -1; }
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
    iof.read = io_read; iof.write = io_write;
    iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
    if (resmgr_attach(dpp, &ra, "/dev/dropkit", _FTYPE_ANY, 0, &cf, &iof, &attr) == -1) {
        perror("resmgr_attach /dev/dropkit (run as root)"); return -1;
    }
    printf("dropkitd: /dev/dropkit ready  (cat /dev/dropkit ; echo 'start 10' > /dev/dropkit)\n");
    fflush(stdout);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    while (!finished) {
        if ((ctp = dispatch_block(ctp)) == NULL) { if (errno == EINTR) continue; perror("dispatch_block"); break; }
        dispatch_handler(ctp);
    }
    return 0;
}
#else
/* Host build: commands through a FIFO, status on `status` command. */
static int run_resmgr(void)
{
    const char *p = "/tmp/dropkit.ctl";
    unlink(p);
    if (mkfifo(p, 0666)) { perror("mkfifo"); return -1; }
    printf("dropkitd(host): commands via %s\n", p); fflush(stdout);
    while (!finished) {
        FILE *f = fopen(p, "r");
        if (!f) break;
        char line[256];
        while (fgets(line, sizeof line, f)) {
            pthread_mutex_lock(&lock);
            if (!strncmp(line, "status", 6)) { char b[2048]; format_status(b, sizeof b); fputs(b, stdout); fflush(stdout); }
            else if (handle_cmd(line)) fprintf(stderr, "bad command: %s", line);
            pthread_mutex_unlock(&lock);
        }
        fclose(f);
    }
    return 0;
}
#endif

/* ------------------------------------------------------------------ */
static void report(FILE *f)
{
    fprintf(f, "# DropKit run report (simulated pump - NOT A MEDICAL DEVICE)\n");
    fprintf(f, "platform                %s\n", dk_os_name());
    fprintf(f, "control.priority        %d (SCHED_FIFO)\n", opt.ctrl_prio);
    fprintf(f, "control.mutex_protocol  %s\n", opt.pi ? "PTHREAD_PRIO_INHERIT" : "PTHREAD_PRIO_NONE");
    fprintf(f, "control.cpu             %d\n", opt.cpu);
    fprintf(f, "logger.critical_section_us %d\n", opt.inversion_cs_us);
    fprintf(f, "control.timing_alarm_n  %d%s\n", opt.timing_n, opt.timing_n ? "" : " (disabled)");
    fprintf(f, "loop                    %s\n", opt.open_loop ? "open (encoder only)" : "closed (encoder + flow sensor fusion)");
    fprintf(f, "syringe_gain_true       %.5f\n", hw->gain_true);
    fprintf(f, "syringe_gain_estimated  %.5f\n", ctl.g_hat);
    dk_jitter_print(f, &jit, opt.period_us * 1000L);
    double delivered = truth_at_end_ul - truth_at_start_ul;
    fprintf(f, "dose.rate_ml_h          %.3f\n", opt.rate_ml_h);
    fprintf(f, "dose.programmed_ul      %.3f\n", cmd_at_end_ul);
    fprintf(f, "dose.estimated_ul       %.3f\n", est_at_end_ul);
    fprintf(f, "dose.delivered_truth_ul %.3f\n", delivered);
    if (cmd_at_end_ul > 0)
        fprintf(f, "dose.volume_error_pct   %+.3f\n", 100.0 * (delivered - cmd_at_end_ul) / cmd_at_end_ul);
    dk_trumpet_print(f, &trump, 5);
    fprintf(f, "final.state             %s\n", dk_state_name(ctl.state));
    fprintf(f, "final.alarm             %s\n", dk_alarm_name(ctl.alarm));
    if (ctl.alarm != DK_ALM_NONE) fprintf(f, "alarm.at_run_s          %.3f\n", ctl.alarm_t);
    if (alarm_latency_ms >= 0) fprintf(f, "alarm.detection_latency_ms %.2f\n", alarm_latency_ms);
    if (wd_stale_ms >= 0) fprintf(f, "watchdog.cut_after_ms   %.2f\n", wd_stale_ms);
}

static void usage(const char *a)
{
    fprintf(stderr,
      "usage: %s [options]\n"
      "  -p prio      control thread priority (63)\n"
      "  -P us        control period in microseconds (1000)\n"
      "  -c cpu       pin control + logger threads to one CPU\n"
      "  -n           use PTHREAD_PRIO_NONE instead of priority inheritance\n"
      "  -I us        logger holds the shared mutex this long (inversion demo)\n"
      "  -o           open loop: do not correct with the flow sensor\n"
      "  -T n         TIMING alarm after n consecutive late ticks (3; 0 = off, e.g. emulators)\n"
      "scripted run:\n"
      "  -t s         run for s seconds, then print a report and exit\n"
      "  -r mL/h      rate (10)      -v mL  volume to be infused (0 = none)\n"
      "  -f name@s    inject fault occlusion|air|freeflow|runaway at s seconds\n"
      "  -H ms@s      hang the control loop for ms at s seconds (watchdog demo)\n"
      "  -L file      CSV log (/tmp/dropkit_log.csv)   -R file report (/tmp/dropkit_report.txt)\n", a);
}

int main(int argc, char **argv)
{
    int o;
    while ((o = getopt(argc, argv, "p:P:c:nI:oT:t:r:v:f:H:L:R:h")) != -1) switch (o) {
        case 'p': opt.ctrl_prio = atoi(optarg); break;
        case 'P': opt.period_us = atol(optarg); break;
        case 'c': opt.cpu = atoi(optarg); break;
        case 'n': opt.pi = 0; break;
        case 'I': opt.inversion_cs_us = atoi(optarg); break;
        case 'o': opt.open_loop = 1; break;
        case 'T': opt.timing_n = atoi(optarg); break;
        case 't': opt.duration_s = atof(optarg); break;
        case 'r': opt.rate_ml_h = atof(optarg); break;
        case 'v': opt.vtbi_ml = atof(optarg); break;
        case 'f': {
            char n[32]; double at;
            if (sscanf(optarg, "%31[^@]@%lf", n, &at) != 2 || parse_fault(n, &opt.fault_bits)) { usage(argv[0]); return 2; }
            opt.fault_at_s = at; break; }
        case 'H':
            if (sscanf(optarg, "%ld@%lf", &opt.hang_ms, &opt.hang_at_s) != 2) { usage(argv[0]); return 2; }
            break;
        case 'L': opt.log_path = optarg; break;
        case 'R': opt.report_path = optarg; break;
        default: usage(argv[0]); return o == 'h' ? 0 : 2;
    }
    signal(SIGPIPE, SIG_IGN);
    if (!(hw = dk_hw_map(0))) return 1;
    hw->fault_request = 0; hw->wd_tripped = 0;

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, opt.pi ? PTHREAD_PRIO_INHERIT : PTHREAD_PRIO_NONE);
    pthread_mutex_init(&lock, &ma);

    dk_ctrl_init(&ctl);
    ctl.closed_loop = !opt.open_loop;
    ctl.timing_alarm_n = opt.timing_n;
    dk_jitter_init(&jit);
    dk_trumpet_init(&trump, 0);

    printf("dropkitd: %s | control prio %d period %ld us | mutex %s | %s loop\n", dk_os_name(),
           opt.ctrl_prio, opt.period_us, opt.pi ? "PRIO_INHERIT" : "PRIO_NONE", opt.open_loop ? "open" : "closed");
    fflush(stdout);

    pthread_t tc, tl;
    if (dk_thread(&tc, opt.ctrl_prio, control_thread, NULL)) { fprintf(stderr, "control thread failed\n"); return 1; }
    dk_thread(&tl, opt.log_prio, logger_thread, NULL);
    dk_set_prio(opt.io_prio);

    if (opt.duration_s > 0) {
        pthread_join(tc, NULL);
        pthread_join(tl, NULL);
        report(stdout);
        FILE *f = fopen(opt.report_path, "w");
        if (f) { report(f); fclose(f); }
        return 0;
    }
    run_resmgr();
    finished = 1;
    pthread_join(tc, NULL);
    return 0;
}
