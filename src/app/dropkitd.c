/* dropkitd - DropKit precision infusion controller.
 *
 *  - control thread: SCHED_FIFO, woken by a periodic timer PULSE (QNX),
 *    fuses encoder + flow sensor, closes the dose loop, runs the safety
 *    supervisor and drives the virtual pump every period (default 1 ms).
 *  - command path: /dev/dropkit resource manager in this process (default),
 *    or, with -X, only the "dropkit-ctl" message-passing channel, so that a
 *    separate dropkit-comm process owns /dev/dropkit and can crash or be
 *    restarted without touching the control loop. Commands can be required
 *    to carry a sequence number and timestamp (-s): replayed, out-of-order
 *    and stale commands are rejected. Rates and boluses are checked against
 *    the selected drug-library entry.
 *  - logger thread: low priority, 1 Hz CSV. Shares one mutex with the
 *    control thread; the mutex uses PTHREAD_PRIO_INHERIT (switchable with -n
 *    to demonstrate priority inversion).
 *  - start-up self-test: drug library CRC, virtual hardware protocol and
 *    version. The pump does not start if it fails.
 *
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE. Educational demo driving a simulated pump only.
 */
#define _GNU_SOURCE
#include "dk_plat.h"
#include "dk_ctrl.h"
#include "dk_stats.h"
#include "dk_cmd.h"
#include "dk_msg.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>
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
    const char *drug;
    double bolus_ml, bolus_at_s, clear_at_s, cal_rate, cal_s;
    int    no_relief, no_clamp, no_fast, strict, no_dev;
    unsigned max_age_ms;
} opt = { 63, 10, 10, -1, 1, 0, 0, 3, 1000, 10.0, 0, 0, -1, -1, 0, 0,
          "/tmp/dropkit_log.csv", "/tmp/dropkit_report.txt",
          "generic", 0, -1, -1, 0, 0, 0, 0, 0, 0, 0, 500 };

static dk_hw_t        *hw;
static pthread_mutex_t lock;
static dk_ctrl_t       ctl;
static dk_jitter_t     jit;
static dk_trumpet_t    trump;
static dk_seq_t        seq;
static const dk_drug_t *drug;
static char            selftest_msg[160];
static int             selftest_rc;
static volatile long   hang_req_ms;
static volatile int    finished;
static double          t_now;          /* s since control start */
static uint64_t        rej_limit, rej_state, cmds_ok;

/* report bookkeeping (control thread, under `lock`) */
static double truth_at_start_ul, truth_at_end_ul, cmd_at_end_ul, est_at_end_ul;
static double wd_stale_ms = -1;
static uint64_t alarm_ns_local;
static double truth_at_alarm_ul = -1, relief_planned_ul = -1;
static double truth_at_clear_ul = -1, t_clear = -1;
static int    bolus_result = -1000;    /* not requested */
static double bolus_t0 = -1, bolus_t1 = -1, bolus_truth0, bolus_extra_ul = -1, bolus_req_ml, bolus_rate;
static int    steady_s = -1;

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

/* Called with `lock` held. `body` has no envelope. Returns 0 or an errno. */
static int do_cmd(const char *body)
{
    char w[4][32] = {{0}};
    int n = sscanf(body, "%31s %31s %31s %31s", w[0], w[1], w[2], w[3]);
    if (n <= 0) return EINVAL;
    if (!strcmp(w[0], "start") && n >= 2) {
        double r = atof(w[1]);
        if (ctl.state == DK_RUNNING || ctl.state == DK_ZEROING || ctl.state == DK_ALARM) { rej_state++; return EBUSY; }
        if (selftest_rc) { rej_state++; return EIO; }
        if (dk_drug_check_rate(drug, r)) { rej_limit++; return EPERM; }
        ctl.closed_loop = !opt.open_loop;
        dk_ctrl_start(&ctl, r, n >= 3 ? atof(w[2]) : 0);
        truth_at_start_ul = truth_ul();
        dk_trumpet_init(&trump, ctl.rate_ul_s);
        return ctl.state == DK_ZEROING ? 0 : EINVAL;
    }
    if (!strcmp(w[0], "stop"))  { dk_ctrl_stop(&ctl); return 0; }
    if (!strcmp(w[0], "reset")) {
        if (hw->fault_active) { rej_state++; return EBUSY; }        /* clear the cause first */
        hw->wd_tripped = 0; dk_ctrl_reset(&ctl); return 0;
    }
    if (!strcmp(w[0], "drug") && n >= 2) {
        const dk_drug_t *d = dk_drug_find(w[1]);
        if (!d) return ENOENT;
        if (ctl.state == DK_RUNNING || ctl.state == DK_ZEROING) { rej_state++; return EBUSY; }
        drug = d; return 0;
    }
    if (!strcmp(w[0], "bolus") && n >= 2) {
        double ml = atof(w[1]);
        if (dk_drug_check_bolus(drug, ml)) { rej_limit++; return EPERM; }
        if (dk_ctrl_bolus(&ctl, ml, drug->bolus_rate_ml_h)) { rej_state++; return EBUSY; }
        bolus_t0 = t_now; bolus_t1 = -1; bolus_truth0 = truth_ul(); bolus_req_ml = ml; bolus_rate = drug->bolus_rate_ml_h;
        bolus_extra_ul = -1;
        return 0;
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

/* External command (resmgr, message channel, FIFO). Called with `lock` held. */
static int handle_ext(char *line)
{
    char *body, *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    int r = dk_cmd_unwrap(&seq, line, dk_now_ns() / 1000000ull, &body);
    if (r == 0) r = do_cmd(body);
    if (r == 0) cmds_ok++;
    printf("[%8.3f s] command '%s' -> %s\n", t_now, line, r ? strerror(r) : "accepted");
    fflush(stdout);
    return r;
}

/* Called with `lock` held. */
static int format_status(char *b, size_t n)
{
    return snprintf(b, n,
        "state=%s\nalarm=%s\ndrug=%s\nrate_ml_h=%.3f\nvtbi_ml=%.3f\n"
        "programmed_ul=%.3f\nestimated_ul=%.3f\nsensor_ul=%.3f\nbolus_left_ul=%.1f\n"
        "syringe_gain_est=%.5f\nloop=%s\npressure_mmhg=%.1f\nflow_ul_s=%.3f\n"
        "relay=%s\nclamp=%s\nwatchdog=%s\nfaults=0x%x\nticks=%llu\njitter_max_us=%.1f\n"
        "jitter_p999_us=%.0f\ndeadline_misses=%llu\n"
        "commands_ok=%llu\nrejected_stale=%llu\nrejected_order=%llu\nrejected_limit=%llu\nrejected_state=%llu\n"
        "selftest=%s\n",
        dk_state_name(ctl.state), dk_alarm_name(ctl.alarm), drug->name, ctl.rate_ul_s * 3.6, ctl.vtbi_ul / 1000.0,
        ctl.cmd_ul, ctl.est_ul, ctl.sens_ul, ctl.bolus_left_ul, ctl.g_hat, ctl.closed_loop ? "closed" : "open",
        hw->pressure_dmmhg / 10.0, hw->flow_nl_s / 1000.0,
        hw->pump_enable ? "closed" : "open", hw->clamp_closed ? "CLOSED" : "open", hw->wd_tripped ? "TRIPPED" : "ok",
        hw->fault_active, (unsigned long long)jit.n,
        jit.n ? (double)(jit.max_ns > -jit.min_ns ? jit.max_ns : -jit.min_ns) / 1000.0 : 0.0,
        dk_jitter_pct_us(&jit, 99.9), (unsigned long long)jit.misses,
        (unsigned long long)cmds_ok, (unsigned long long)seq.rejected_stale, (unsigned long long)seq.rejected_order,
        (unsigned long long)rej_limit, (unsigned long long)rej_state, selftest_rc ? "FAIL" : "ok");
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
    int phase = 0;             /* scripted: 0 wait, 1 calibration prime, 2 pause, 3 main run, 4 draining */
    double t_main = -1, t_pause = -1;
    int fault_done = 0, hang_done = 0, bolus_done = 0, clear_done = 0, warm = 0;
    long skip_jit = 0;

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
        if (!warm) { ctl.enc_last = in.encoder; ctl.p_filt = ctl.p_fast = in.pressure; warm = 1; }
        dk_ctrl_tick(&ctl, &in);

        /* outputs to the (virtual) hardware */
        __atomic_store_n(&hw->cmd_rate_msps, ctl.out_msps, __ATOMIC_RELEASE);
        __atomic_store_n(&hw->pump_enable, (uint32_t)(ctl.out_enable && !hw->wd_tripped), __ATOMIC_RELEASE);
        __atomic_store_n(&hw->clamp_closed, (uint32_t)(ctl.out_clamp || hw->wd_tripped), __ATOMIC_RELEASE);
        hw->wd_armed = (ctl.state == DK_RUNNING);
        __atomic_add_fetch(&hw->ctrl_heartbeat, 1, __ATOMIC_RELEASE);

        /* bookkeeping for the report */
        if (ctl.alarm != prev_alarm && ctl.alarm != DK_ALM_NONE) {
            alarm_ns_local = dk_now_ns();
            hw->alarm_ns = alarm_ns_local;
            truth_at_alarm_ul = truth_ul();
            relief_planned_ul = ctl.relief_left_ul;
            if (ctl.alarm == DK_ALM_WATCHDOG) wd_stale_ms = hw->wd_stale_ns / 1e6;
            printf("[%8.3f s] ALARM %s -> motor forward drive stopped%s%s\n", t_now, dk_alarm_name(ctl.alarm),
                   ctl.out_clamp ? ", line clamp CLOSED" : "",
                   ctl.relief_left_ul > 0 ? ", plunger backing off" : "");
            if (hw->fault_active && hw->fault_applied_ns)
                printf("[%8.3f s] detection latency from fault onset: %.2f ms\n", t_now,
                       (double)(alarm_ns_local - hw->fault_applied_ns) / 1e6);
            fflush(stdout);
        }
        prev_alarm = ctl.alarm;
        if (ctl.state == DK_RUNNING) {
            sec_acc += dt;
            if (sec_acc >= 1.0) { double t = truth_ul(); dk_trumpet_add(&trump, t - truth_mark); truth_mark = t; sec_acc -= 1.0; }
        } else { truth_mark = truth_ul(); sec_acc = 0; }
        if (bolus_t0 >= 0 && bolus_t1 < 0 && ctl.bolus_left_ul <= 0) bolus_t1 = t_now;
        if (bolus_t1 >= 0 && bolus_extra_ul < 0 && t_now >= bolus_t1 + 5.0)
            bolus_extra_ul = truth_ul() - bolus_truth0 - ctl.rate_ul_s * (t_now - bolus_t0);

        /* scripted run (-t): times are relative to the main start */
        if (opt.duration_s > 0) {
            char c[64];
            if (phase == 0 && t_now > 0.2) {
                if (opt.cal_s > 0) {
                    snprintf(c, sizeof c, "start %f 0", opt.cal_rate); do_cmd(c); phase = 1;
                    printf("[%8.3f s] calibration prime %.1f mL/h for %.0f s\n", t_now, opt.cal_rate, opt.cal_s);
                } else { phase = 2; t_pause = t_now - 10; }
            }
            if (phase == 1 && ctl.state == DK_RUNNING && ctl.t_run >= opt.cal_s) {
                printf("[%8.3f s] calibration done, syringe gain estimate %.5f\n", t_now, ctl.g_hat);
                dk_ctrl_stop(&ctl); phase = 2; t_pause = t_now;
            }
            if (phase == 1 && ctl.state == DK_ALARM) { phase = 2; t_pause = t_now - 10; }
            if (phase == 2 && t_now >= t_pause + 3.0) {
                snprintf(c, sizeof c, "start %f %f", opt.rate_ml_h, opt.vtbi_ml);
                int r = do_cmd(c);
                if (r) printf("[%8.3f s] start refused: %s\n", t_now, strerror(r));
                phase = 3; t_main = t_now;
            }
            double tm_rel = phase >= 3 ? t_now - t_main : -1;
            if (phase >= 3 && !fault_done && opt.fault_at_s >= 0 && tm_rel >= opt.fault_at_s) {
                __atomic_store_n(&hw->fault_request, opt.fault_bits, __ATOMIC_RELEASE);
                printf("[%8.3f s] injecting fault 0x%x\n", t_now, opt.fault_bits); fflush(stdout);
                fault_done = 1;
            }
            if (phase >= 3 && !clear_done && opt.clear_at_s >= 0 && tm_rel >= opt.clear_at_s) {
                __atomic_store_n(&hw->fault_request, 0, __ATOMIC_RELEASE);
                truth_at_clear_ul = truth_ul(); t_clear = t_now;
                printf("[%8.3f s] fault cleared (line released), pump state %s\n", t_now, dk_state_name(ctl.state)); fflush(stdout);
                clear_done = 1;
            }
            if (phase >= 3 && !bolus_done && opt.bolus_at_s >= 0 && tm_rel >= opt.bolus_at_s) {
                snprintf(c, sizeof c, "bolus %f", opt.bolus_ml);
                bolus_result = do_cmd(c);
                printf("[%8.3f s] bolus %.3f mL (%s, %.0f mL/h) -> %s\n", t_now, opt.bolus_ml, drug->name,
                       drug->bolus_rate_ml_h, bolus_result ? strerror(bolus_result) : "accepted");
                fflush(stdout);
                bolus_done = 1;
            }
            if (phase >= 3 && !hang_done && opt.hang_at_s >= 0 && tm_rel >= opt.hang_at_s) {
                hang_req_ms = opt.hang_ms; hang_done = 1;
            }
            if (phase == 3 && tm_rel >= opt.duration_s) {
                cmd_at_end_ul = ctl.cmd_ul; est_at_end_ul = ctl.est_ul;
                steady_s = dk_trumpet_steady_s(&trump, 10, 5.0);
                dk_ctrl_stop(&ctl);
                __atomic_store_n(&hw->cmd_rate_msps, 0, __ATOMIC_RELEASE);
                __atomic_store_n(&hw->pump_enable, 0, __ATOMIC_RELEASE);
                phase = 4;
            }
            if (phase == 4 && tm_rel >= opt.duration_s + 2.0) {   /* let the line drain */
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
/* Message-passing command channel. The receiving thread runs at the priority
 * of the sending client (QNX message-driven priority inheritance). */
static void *msg_thread(void *arg)
{
    (void)arg;
    name_attach_t *att = name_attach(NULL, DK_CTL_NAME, 0);
    if (!att) { perror("name_attach " DK_CTL_NAME); return NULL; }
    printf("dropkitd: message channel /dev/name/local/%s ready\n", DK_CTL_NAME); fflush(stdout);
    static dk_reply_t rep;
    while (!finished) {
        union { dk_msg_t m; struct _pulse p; uint16_t type; } u;
        int rcvid = MsgReceive(att->chid, &u, sizeof u, NULL);
        if (rcvid == -1) { if (errno == EINTR) continue; perror("MsgReceive"); break; }
        if (rcvid == 0) { if (u.p.code == _PULSE_CODE_DISCONNECT) ConnectDetach(u.p.scoid); continue; }
        if (u.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (u.type > _IO_BASE && u.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }
        if (u.type == DK_MSG_CMD) {
            char line[248]; unsigned l = u.m.len < sizeof line - 1 ? u.m.len : sizeof line - 1;
            memcpy(line, u.m.text, l); line[l] = 0;
            pthread_mutex_lock(&lock);
            rep.err = handle_ext(line);
            pthread_mutex_unlock(&lock);
            MsgReply(rcvid, EOK, &rep, sizeof rep.err);
        } else if (u.type == DK_MSG_STATUS) {
            pthread_mutex_lock(&lock);
            int l = format_status(rep.text, sizeof rep.text);
            pthread_mutex_unlock(&lock);
            rep.err = 0;
            MsgReply(rcvid, EOK, &rep, sizeof rep.err + (size_t)l + 1);
        } else MsgError(rcvid, ENOSYS);
    }
    return NULL;
}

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
    st = handle_ext(buf);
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
    printf("dropkitd: /dev/dropkit ready  (cat /dev/dropkit ; dropkit-ctl start 10)\n");
    fflush(stdout);
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    while (!finished) {
        if ((ctp = dispatch_block(ctp)) == NULL) { if (errno == EINTR) continue; perror("dispatch_block"); break; }
        dispatch_handler(ctp);
    }
    return 0;
}
#else
/* Host build: commands through a FIFO (results on stdout), `status` prints a snapshot. */
static void *fifo_thread(void *arg)
{
    (void)arg;
    const char *p = "/tmp/dropkit.ctl";
    unlink(p);
    if (mkfifo(p, 0666)) { perror("mkfifo"); return NULL; }
    printf("dropkitd(host): commands via %s\n", p); fflush(stdout);
    while (!finished) {
        FILE *f = fopen(p, "r");
        if (!f) break;
        char line[256];
        while (fgets(line, sizeof line, f)) {
            pthread_mutex_lock(&lock);
            if (!strncmp(line, "status", 6)) { char b[2048]; format_status(b, sizeof b); fputs(b, stdout); fflush(stdout); }
            else handle_ext(line);
            pthread_mutex_unlock(&lock);
        }
        fclose(f);
    }
    return NULL;
}
#endif

/* ------------------------------------------------------------------ */
static void report(FILE *f)
{
    fprintf(f, "# DropKit run report (simulated pump - NOT A MEDICAL DEVICE)\n");
    fprintf(f, "platform                %s\n", dk_os_name());
    fprintf(f, "selftest                %s\n", selftest_msg);
    fprintf(f, "control.priority        %d (SCHED_FIFO)\n", opt.ctrl_prio);
    fprintf(f, "control.mutex_protocol  %s\n", opt.pi ? "PTHREAD_PRIO_INHERIT" : "PTHREAD_PRIO_NONE");
    fprintf(f, "control.cpu             %d\n", opt.cpu);
    fprintf(f, "logger.critical_section_us %d\n", opt.inversion_cs_us);
    fprintf(f, "control.timing_alarm_n  %d%s\n", opt.timing_n, opt.timing_n ? "" : " (disabled)");
    fprintf(f, "control.options         fast_start=%d relief=%d clamp_on_alarm=%d\n", ctl.fast_start, ctl.relief, ctl.clamp_on_alarm);
    fprintf(f, "loop                    %s\n", opt.open_loop ? "open (encoder only)" : "closed (encoder + flow sensor fusion)");
    fprintf(f, "drug                    %s (max %.0f mL/h, bolus <= %.1f mL at %.0f mL/h; illustrative values)\n",
            drug->name, drug->max_rate_ml_h, drug->max_bolus_ml, drug->bolus_rate_ml_h);
    if (opt.cal_s > 0) fprintf(f, "calibration             %.1f mL/h for %.0f s before the run\n", opt.cal_rate, opt.cal_s);
    fprintf(f, "syringe_gain_true       %.5f\n", hw->gain_true);
    fprintf(f, "syringe_gain_estimated  %.5f\n", ctl.g_hat);
    dk_jitter_print(f, &jit, opt.period_us * 1000L);
    fprintf(f, "startup.zero_retries    %d\n", ctl.zero_retries);
    fprintf(f, "startup.prime_ul        %.2f\n", ctl.prime_ul);
    fprintf(f, "startup.line_live_s     %.3f (after motor start)\n", ctl.live_t);
    fprintf(f, "startup.steady_s        %d (motor start -> 10 s mean within +/-5 %%; -1 = never)\n", steady_s);
    double delivered = truth_at_end_ul - truth_at_start_ul;
    fprintf(f, "dose.rate_ml_h          %.3f\n", opt.rate_ml_h);
    fprintf(f, "dose.programmed_ul      %.3f\n", cmd_at_end_ul);
    fprintf(f, "dose.estimated_ul       %.3f\n", est_at_end_ul);
    fprintf(f, "dose.delivered_truth_ul %.3f\n", delivered);
    if (cmd_at_end_ul > 0)
        fprintf(f, "dose.volume_error_pct   %+.3f\n", 100.0 * (delivered - cmd_at_end_ul) / cmd_at_end_ul);
    if (bolus_result == 0) fprintf(f, "accuracy                (not computed: a bolus was given during the run)\n");
    else dk_trumpet_print(f, &trump, 5);
    if (bolus_result != -1000) {
        fprintf(f, "bolus.requested_ml      %.3f at %.0f mL/h (%s)\n", opt.bolus_ml, drug->bolus_rate_ml_h, drug->name);
        fprintf(f, "bolus.result            %s\n", bolus_result ? strerror(bolus_result) : "accepted");
        if (!bolus_result && bolus_t1 >= 0) {
            double dur = bolus_t1 - bolus_t0;
            fprintf(f, "bolus.duration_s        %.2f\n", dur);
            if (bolus_extra_ul >= 0) {
                fprintf(f, "bolus.delivered_above_basal_ul %.1f (%+.2f %%)\n", bolus_extra_ul,
                        100.0 * (bolus_extra_ul - bolus_req_ml * 1000) / (bolus_req_ml * 1000));
                fprintf(f, "bolus.effective_rate_ml_h %.1f\n", bolus_extra_ul / 1000.0 / (dur / 3600.0));
            }
        }
    }
    fprintf(f, "final.state             %s\n", dk_state_name(ctl.state));
    fprintf(f, "final.alarm             %s\n", dk_alarm_name(ctl.alarm));
    if (ctl.alarm != DK_ALM_NONE) {
        fprintf(f, "alarm.at_run_s          %.3f\n", ctl.alarm_t);
        if (hw->fault_applied_ns && alarm_ns_local > hw->fault_applied_ns && opt.fault_bits)
            fprintf(f, "alarm.detect_from_onset_ms %.2f (fault applied -> alarm latched)\n",
                    (double)(alarm_ns_local - hw->fault_applied_ns) / 1e6);
        if (hw->fwd_stop_ns + opt.period_us * 1000ull >= alarm_ns_local)
            fprintf(f, "alarm.motor_stop_after_detect_ms %.2f (alarm latched -> virtual motor forward drive off)\n",
                    ((double)hw->fwd_stop_ns - (double)alarm_ns_local) / 1e6);
        if (relief_planned_ul > 0) fprintf(f, "alarm.relief_planned_ul %.1f (plunger back-off)\n", relief_planned_ul);
        if (truth_at_alarm_ul >= 0) {
            double end = truth_at_clear_ul >= 0 ? truth_at_clear_ul : truth_at_end_ul;
            fprintf(f, "alarm.delivered_after_alarm_ul %.2f (alarm -> %s)\n", end - truth_at_alarm_ul,
                    truth_at_clear_ul >= 0 ? "fault cleared" : "end of run");
        }
        fprintf(f, "alarm.clamp             %s\n", hw->clamp_closed ? "closed" : "open");
    }
    if (truth_at_clear_ul >= 0)
        fprintf(f, "release.bolus_ul        %.2f (fault cleared -> end of run, %.1f s, pump stopped)\n",
                truth_at_end_ul - truth_at_clear_ul, t_now - t_clear);
    if (wd_stale_ms >= 0) fprintf(f, "watchdog.cut_after_ms   %.2f\n", wd_stale_ms);
    fprintf(f, "commands                ok %llu, rejected stale %llu, out-of-order %llu, limit %llu, state %llu\n",
            (unsigned long long)cmds_ok, (unsigned long long)seq.rejected_stale, (unsigned long long)seq.rejected_order,
            (unsigned long long)rej_limit, (unsigned long long)rej_state);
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
      "  -d drug      drug library entry (generic | slowpush_demo | nobolus_demo)\n"
      "  -s           strict commands: require '@seq client_ms cmd' (dropkit-ctl adds it)\n"
      "  -A ms        maximum command age in strict mode (500)\n"
      "  -X           no /dev/dropkit in this process (dropkit-comm owns it; QNX)\n"
      "  -Z -B -K     disable fast start / occlusion pressure relief / line clamp on alarm\n"
      "scripted run (times relative to the main start):\n"
      "  -t s         run for s seconds, then print a report and exit\n"
      "  -r mL/h      rate (10)      -v mL  volume to be infused (0 = none)\n"
      "  -G mL/h:s    calibration prime at this rate before the run (low-rate accuracy)\n"
      "  -f name@s    inject fault occlusion|air|freeflow|runaway at s seconds\n"
      "  -C s         clear the fault at s seconds (measures the release bolus)\n"
      "  -b mL@s      request a bolus at s seconds\n"
      "  -H ms@s      hang the control loop for ms at s seconds (watchdog demo)\n"
      "  -L file      CSV log (/tmp/dropkit_log.csv)   -R file report (/tmp/dropkit_report.txt)\n", a);
}

int main(int argc, char **argv)
{
    int o;
    while ((o = getopt(argc, argv, "p:P:c:nI:oT:d:sA:XZBKt:r:v:G:f:C:b:H:L:R:h")) != -1) switch (o) {
        case 'p': opt.ctrl_prio = atoi(optarg); break;
        case 'P': opt.period_us = atol(optarg); break;
        case 'c': opt.cpu = atoi(optarg); break;
        case 'n': opt.pi = 0; break;
        case 'I': opt.inversion_cs_us = atoi(optarg); break;
        case 'o': opt.open_loop = 1; break;
        case 'T': opt.timing_n = atoi(optarg); break;
        case 'd': opt.drug = optarg; break;
        case 's': opt.strict = 1; break;
        case 'A': opt.max_age_ms = (unsigned)atoi(optarg); break;
        case 'X': opt.no_dev = 1; break;
        case 'Z': opt.no_fast = 1; break;
        case 'B': opt.no_relief = 1; break;
        case 'K': opt.no_clamp = 1; break;
        case 't': opt.duration_s = atof(optarg); break;
        case 'r': opt.rate_ml_h = atof(optarg); break;
        case 'v': opt.vtbi_ml = atof(optarg); break;
        case 'G': if (sscanf(optarg, "%lf:%lf", &opt.cal_rate, &opt.cal_s) != 2) { usage(argv[0]); return 2; } break;
        case 'f': {
            char n[32]; double at;
            if (sscanf(optarg, "%31[^@]@%lf", n, &at) != 2 || parse_fault(n, &opt.fault_bits)) { usage(argv[0]); return 2; }
            opt.fault_at_s = at; break; }
        case 'C': opt.clear_at_s = atof(optarg); break;
        case 'b': if (sscanf(optarg, "%lf@%lf", &opt.bolus_ml, &opt.bolus_at_s) != 2) { usage(argv[0]); return 2; } break;
        case 'H':
            if (sscanf(optarg, "%ld@%lf", &opt.hang_ms, &opt.hang_at_s) != 2) { usage(argv[0]); return 2; }
            break;
        case 'L': opt.log_path = optarg; break;
        case 'R': opt.report_path = optarg; break;
        default: usage(argv[0]); return o == 'h' ? 0 : 2;
    }
    signal(SIGPIPE, SIG_IGN);
    if (!(drug = dk_drug_find(opt.drug))) { fprintf(stderr, "unknown drug '%s'\n", opt.drug); return 2; }
    if (!(hw = dk_hw_map(0))) return 1;
    hw->fault_request = 0; hw->wd_tripped = 0; hw->clamp_closed = 0;

    char hv[17]; memcpy(hv, (const char *)hw->hwsim_version, 16); hv[16] = 0;
    selftest_rc = dk_selftest(selftest_msg, sizeof selftest_msg, hv, hw->version);
    printf("dropkitd: selftest %s: %s\n", selftest_rc ? "FAILED" : "passed", selftest_msg);

    seq.strict = opt.strict; seq.max_age_ms = opt.max_age_ms;

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    pthread_mutexattr_setprotocol(&ma, opt.pi ? PTHREAD_PRIO_INHERIT : PTHREAD_PRIO_NONE);
    pthread_mutex_init(&lock, &ma);

    dk_ctrl_init(&ctl);
    ctl.closed_loop = !opt.open_loop;
    ctl.timing_alarm_n = opt.timing_n;
    ctl.fast_start = !opt.no_fast; ctl.relief = !opt.no_relief; ctl.clamp_on_alarm = !opt.no_clamp;
    dk_jitter_init(&jit);
    dk_trumpet_init(&trump, 0);

    printf("dropkitd %s: %s | control prio %d period %ld us | mutex %s | %s loop | drug %s | commands %s\n",
           DK_SW_VERSION, dk_os_name(), opt.ctrl_prio, opt.period_us, opt.pi ? "PRIO_INHERIT" : "PRIO_NONE",
           opt.open_loop ? "open" : "closed", drug->name, opt.strict ? "strict (seq+age)" : "plain allowed");
    fflush(stdout);

    pthread_t tc, tl, tm;
    if (dk_thread(&tc, opt.ctrl_prio, control_thread, NULL)) { fprintf(stderr, "control thread failed\n"); return 1; }
    dk_thread(&tl, opt.log_prio, logger_thread, NULL);
#ifdef __QNXNTO__
    dk_thread(&tm, opt.io_prio, msg_thread, NULL);
#else
    dk_thread(&tm, opt.io_prio, fifo_thread, NULL);
#endif
    dk_set_prio(opt.io_prio);

    if (opt.duration_s > 0 || opt.no_dev) {
        pthread_join(tc, NULL);
        pthread_join(tl, NULL);
        report(stdout);
        FILE *f = fopen(opt.report_path, "w");
        if (f) { report(f); fclose(f); }
        fflush(stdout);
        _exit(0);     /* the command thread may be blocked in a receive */
    }
#ifdef __QNXNTO__
    run_resmgr();
#else
    pthread_join(tm, NULL);
#endif
    finished = 1;
    pthread_join(tc, NULL);
    return 0;
}
