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
 *  - logger thread: low priority, 1 Hz CSV, and the only thread that prints
 *    console events (the control thread formats them into a ring buffer and
 *    never blocks on output). Shares one mutex with the control thread; the
 *    mutex uses PTHREAD_PRIO_INHERIT (switchable with -n to demonstrate
 *    priority inversion).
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
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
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
    int    test_cmds, no_wd_check;
    double stale_ms;           /* sensor-stale alarm time (ms); 0 = default 20 */
} opt = { 63, 10, 10, -1, 1, 0, 0, 3, 1000, 10.0, 0, 0, -1, -1, 0, 0,
          "/tmp/dropkit_log.csv", "/tmp/dropkit_report.txt",
          "generic", 0, -1, -1, 0, 0, 0, 0, 0, 0, 0, 500, 0, 0, 0 };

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
static int             finished_flag;  /* atomic: set once, read by every thread */
static int             run_failed;     /* atomic: timer/thread failure -> exit code 1 */
static inline int  finished(void)       { return __atomic_load_n(&finished_flag, __ATOMIC_ACQUIRE); }
static inline void set_finished(void)   { __atomic_store_n(&finished_flag, 1, __ATOMIC_RELEASE); }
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
static uint64_t lock_wait_max_ns, lock_wait_over100us, jit_excluded;
static uint64_t sensor_retries;
static dk_inputs_t last_in;            /* last sensor sample the controller saw (for reset checks) */
static double  wd_seen_t = -1;         /* t_now when the watchdog heartbeat last changed (-1 never) */
static double  fresh_t = -1;           /* t_now of the last fresh sensor sample (-1 never) */
static int     term_req, term_ack;     /* SIGTERM: request / control thread wrote the safe state */
static uint64_t wd_hb_last;
static int     ctrl_policy = -1, ctrl_prio_actual = -1, ctrl_pin_rc, mutex_proto_ok = 1;

/* Console events: formatted by any thread into a ring, printed by the logger.
 * The ring has its own short lock and no I/O happens while it is held. */
#define EV_N 64
static char      ev_buf[EV_N][192];
static unsigned  ev_head, ev_tail, ev_dropped;
static pthread_mutex_t ev_lock = PTHREAD_MUTEX_INITIALIZER;
static void ev_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void ev_printf(const char *fmt, ...)
{
    char b[192];
    va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    pthread_mutex_lock(&ev_lock);
    if (ev_head - ev_tail < EV_N) { memcpy(ev_buf[ev_head % EV_N], b, sizeof b); ev_head++; }
    else ev_dropped++;
    pthread_mutex_unlock(&ev_lock);
}
static void ev_drain(void)
{
    for (;;) {
        char b[192];
        pthread_mutex_lock(&ev_lock);
        if (ev_tail == ev_head) { pthread_mutex_unlock(&ev_lock); break; }
        memcpy(b, ev_buf[ev_tail % EV_N], sizeof b); ev_tail++;
        pthread_mutex_unlock(&ev_lock);
        fputs(b, stdout);
    }
    fflush(stdout);
}

/* strict number parsing: the whole word must be a finite number */
static int num(const char *w, double *v)
{
    char *e; errno = 0;
    double d = strtod(w, &e);
    if (errno || e == w || *e || !isfinite(d)) return -1;
    *v = d; return 0;
}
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
    int n = 0;
    for (const char *p = body; *p; ) {                     /* at most 4 tokens of < 32 chars */
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        if (n == 4) return EINVAL;
        size_t k = 0;
        while (*p && *p != ' ' && *p != '\t') { if (k == sizeof w[0] - 1) return EINVAL; w[n][k++] = *p++; }
        n++;
    }
    if (n <= 0) return EINVAL;
    if (!strcmp(w[0], "start") && (n == 2 || n == 3)) {
        double r, v = 0;
        if (num(w[1], &r) || (n == 3 && (num(w[2], &v) || v < 0))) return EINVAL;
        if (ctl.state == DK_RUNNING || ctl.state == DK_ZEROING || ctl.state == DK_ALARM) { rej_state++; return EBUSY; }
        if (__atomic_load_n(&hw->wd_tripped, __ATOMIC_ACQUIRE)) { rej_state++; return EBUSY; }  /* reset first */
        if (!opt.no_wd_check && (wd_seen_t < 0 || t_now - wd_seen_t > 0.1)) { rej_state++; return ENOTCONN; } /* no watchdog */
        if (selftest_rc) { rej_state++; return EIO; }
        if (dk_drug_check_rate(drug, r)) { rej_limit++; return EPERM; }
        ctl.closed_loop = !opt.open_loop;
        dk_ctrl_start(&ctl, r, v);
        truth_at_start_ul = truth_ul();
        dk_trumpet_init(&trump, ctl.rate_ul_s);
        return ctl.state == DK_ZEROING ? 0 : EINVAL;
    }
    if (!strcmp(w[0], "stop") && n == 1)  { dk_ctrl_stop(&ctl); return 0; }
    if (!strcmp(w[0], "reset") && n == 1) {
        /* refuse while the controller's own sensors still show the hazard; the operator
         * clears the cause first (an occlusion that persists is caught again on the next start) */
        if (fresh_t < 0 || t_now - fresh_t > 0.1) { rej_state++; return EIO; }   /* no live sensor data */
        if (last_in.bubble || fabs(last_in.flow - ctl.offset) > 1.5) { rej_state++; return EBUSY; }
        if (__atomic_load_n(&hw->wd_tripped, __ATOMIC_ACQUIRE)) {     /* only the watchdog releases its latch */
            __atomic_store_n(&hw->wd_reset_req, 1, __ATOMIC_RELEASE);
            return EINPROGRESS;          /* asked; the alarm keeps the clamp closed. Repeat 'reset' */
        }
        if (last_in.pressure > ctl.p0 + 50.0) {
            /* pressure trapped behind a closed clamp (high rate): back the plunger off first,
             * then the operator repeats 'reset'. Anything else (a real occlusion) is refused. */
            if (ctl.relief_left_ul > 0 || dk_ctrl_vent(&ctl) == 0) return EINPROGRESS;
            rej_state++; return EBUSY;
        }
        dk_ctrl_reset(&ctl); return 0;
    }
    if (!strcmp(w[0], "drug") && n == 2) {
        const dk_drug_t *d = dk_drug_find(w[1]);
        if (!d) return ENOENT;
        if (ctl.state == DK_RUNNING || ctl.state == DK_ZEROING) { rej_state++; return EBUSY; }
        drug = d; return 0;
    }
    if (!strcmp(w[0], "bolus") && n == 2) {
        double ml;
        if (num(w[1], &ml)) return EINVAL;
        if (dk_drug_check_bolus(drug, ml)) { rej_limit++; return EPERM; }
        if (dk_ctrl_bolus(&ctl, ml, drug->bolus_rate_ml_h)) { rej_state++; return EBUSY; }
        bolus_t0 = t_now; bolus_t1 = -1; bolus_truth0 = truth_ul(); bolus_req_ml = ml; bolus_rate = drug->bolus_rate_ml_h;
        bolus_extra_ul = -1;
        return 0;
    }
    /* test commands (fault injection, hang, open loop): only with -F */
    if (!opt.test_cmds && (!strcmp(w[0], "fault") || !strcmp(w[0], "hang") || !strcmp(w[0], "loop"))) return EPERM;
    if (!strcmp(w[0], "fault") && n == 2) {
        uint32_t b;
        if (parse_fault(w[1], &b)) return EINVAL;
        __atomic_store_n(&hw->fault_request, b ? (hw->fault_request | b) : 0, __ATOMIC_RELEASE);
        return 0;
    }
    if (!strcmp(w[0], "hang") && n == 2) {
        double ms;
        if (num(w[1], &ms) || ms < 0 || ms > 10000) return EINVAL;
        hang_req_ms = (long)ms; return 0;
    }
    if (!strcmp(w[0], "loop") && n == 2) {
        if (strcmp(w[1], "open") && strcmp(w[1], "closed")) return EINVAL;
        opt.open_loop = !strcmp(w[1], "open"); ctl.closed_loop = !opt.open_loop; return 0;
    }
    return EINVAL;
}

/* External command (resmgr, message channel, FIFO). Called with `lock` held. */
static int handle_ext(char *line, size_t len)
{
    char *body;
    int r = 0;
    if (memchr(line, 0, len)) r = EINVAL;                  /* embedded NUL: data would be ignored */
    if (len && line[len - 1] == '\n') line[--len] = 0;      /* one trailing newline is allowed */
    if (len && line[len - 1] == '\r') line[--len] = 0;
    if (!r && (memchr(line, '\n', len) || memchr(line, '\r', len))) r = EINVAL;   /* one command per write */
    if (r) { ev_printf("[%8.3f s] command rejected: not a single line\n", t_now); return r; }
    r = dk_cmd_unwrap(&seq, line, dk_mono_ms(), &body);
    if (r == 0) r = do_cmd(body);
    if (r == 0) cmds_ok++;
    ev_printf("[%8.3f s] command '%.100s' -> %s\n", t_now, line, r ? strerror(r) : "accepted");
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
        "jitter_p999_us=%.0f\nlate_intervals=%llu\n"
        "commands_ok=%llu\nrejected_stale=%llu\nrejected_order=%llu\nrejected_limit=%llu\nrejected_state=%llu\n"
        "selftest=%s\n",
        dk_state_name(ctl.state), dk_alarm_name(ctl.alarm), drug->name, ctl.rate_ul_s * 3.6, ctl.vtbi_ul / 1000.0,
        ctl.cmd_ul, ctl.est_ul, ctl.sens_ul, ctl.bolus_left_ul, ctl.g_hat, ctl.closed_loop ? "closed" : "open",
        hw->pressure_dmmhg / 10.0, hw->flow_nl_s / 1000.0,
        hw->pump_enable ? "closed" : "open", hw->clamp_closed ? "CLOSED" : "open", hw->wd_tripped ? "TRIPPED" : "ok",
        hw->fault_active, (unsigned long long)jit.n,
        jit.n ? (double)(jit.max_ns > -jit.min_ns ? jit.max_ns : -jit.min_ns) / 1000.0 : 0.0,
        fabs(dk_jitter_pct_us(&jit, 99.9)), (unsigned long long)jit.misses,
        (unsigned long long)cmds_ok, (unsigned long long)seq.rejected_stale, (unsigned long long)seq.rejected_order,
        (unsigned long long)rej_limit, (unsigned long long)rej_state, selftest_rc ? "FAIL" : "ok");
}

/* ------------------------------------------------------------------ */
/* One consistent sensor sample (sequence lock written by hwsim). */
/* Returns the sample number (hw_tick) of the snapshot. If no consistent snapshot can be
 * read, the last good sample is used again and the caller sees an unchanged sample number. */
static uint64_t read_sensors(dk_inputs_t *in)
{
    static dk_inputs_t good;          /* last consistent sample (control thread only) */
    static uint64_t good_tick;
    for (int tries = 0; tries < 100; tries++) {
        uint32_t s0 = __atomic_load_n(&hw->snap_seq, __ATOMIC_ACQUIRE);
        if (s0 & 1) { sensor_retries++; continue; }
        dk_inputs_t t = good;
        t.encoder  = __atomic_load_n(&hw->encoder_steps, __ATOMIC_RELAXED);
        t.flow     = __atomic_load_n(&hw->flow_nl_s, __ATOMIC_RELAXED) / 1000.0;
        t.pressure = __atomic_load_n(&hw->pressure_dmmhg, __ATOMIC_RELAXED) / 10.0;
        t.bubble   = (int)__atomic_load_n(&hw->bubble, __ATOMIC_RELAXED);
        uint64_t tick = __atomic_load_n(&hw->hw_tick, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&hw->snap_seq, __ATOMIC_RELAXED) == s0) { good = t; good_tick = tick; break; }
        sensor_retries++;
    }
    in->encoder = good.encoder; in->flow = good.flow; in->pressure = good.pressure; in->bubble = good.bubble;
    return good_tick;
}

static void *control_thread(void *arg)
{
    (void)arg;
    ctrl_pin_rc = dk_pin_cpu(opt.cpu);
    { struct sched_param sp; int pol;
      if (!pthread_getschedparam(pthread_self(), &pol, &sp)) { ctrl_policy = pol; ctrl_prio_actual = sp.sched_priority; } }
    dk_timer_t tm;
    long period_ns = opt.period_us * 1000L;
    if (dk_timer_start(&tm, period_ns, opt.ctrl_prio)) {
        __atomic_store_n(&run_failed, 1, __ATOMIC_RELEASE); set_finished(); return NULL;
    }
    double sec_acc = 0, truth_mark = truth_ul();
    dk_alarm_t prev_alarm = DK_ALM_NONE;
    int phase = 0;             /* scripted: 0 wait, 1 calibration prime, 2 pause, 3 main run, 4 draining */
    double t_main = -1, t_pause = -1;
    int fault_done = 0, hang_done = 0, bolus_done = 0, clear_done = 0, warm = 0;
    long skip_jit = 0;
    uint64_t last_hw_tick = 0;                 /* the first consistent sample counts as fresh */
    long wd_ticks = 0;                         /* control ticks since the watchdog heartbeat changed */
    wd_hb_last = __atomic_load_n(&hw->wd_heartbeat, __ATOMIC_ACQUIRE);  /* a stopped watchdog's old count is not a sign of life */
    /* timing sample of the previous tick, added under the lock at the next tick */
    int have_pend = 0, pend_late = 0; int64_t pend_dev = 0, pend_exec = 0;

    while (!finished()) {
        int64_t dt_ns = dk_timer_wait(&tm);
        if (dt_ns < 0) { __atomic_store_n(&run_failed, 1, __ATOMIC_RELEASE); set_finished(); break; }
        uint64_t t0 = dk_now_ns();
        pthread_mutex_lock(&lock);
        uint64_t wait = dk_now_ns() - t0;            /* time blocked on the shared mutex */
        if (wait > lock_wait_max_ns) lock_wait_max_ns = wait;
        if (wait > 100000) lock_wait_over100us++;
        if (have_pend) { dk_jitter_add(&jit, pend_dev, pend_exec, pend_late); have_pend = 0; }

        double dt = (double)dt_ns * 1e-9;
        t_now += dt;
        int late = dt_ns > period_ns + period_ns / 2;
        uint32_t wd_trip = __atomic_load_n(&hw->wd_tripped, __ATOMIC_ACQUIRE);
        uint32_t relay = __atomic_load_n(&hw->pump_enable, __ATOMIC_ACQUIRE) && !wd_trip;
        dk_inputs_t in = { .dt = dt, .relay_on = (int)relay, .late = late };
        uint64_t hwt = read_sensors(&in);
        if (hwt == last_hw_tick) in.sensor_stale = 1;   /* no new consistent sample since the last tick */
        else fresh_t = t_now;
        last_hw_tick = hwt;
        /* the watchdog must keep running while the motor may move (not only at start) */
        /* (both 200 ticks and 0.2 s: queued ticks after an emulator stall arrive back to back) */
        in.supervisor_lost = !opt.no_wd_check && ++wd_ticks > 200 && t_now - wd_seen_t > 0.2;
        if (!warm) { ctl.enc_last = in.encoder; ctl.p_filt = ctl.p_fast = in.pressure; warm = 1; }
        dk_ctrl_tick(&ctl, &in);
        last_in = in;
        uint64_t whb = __atomic_load_n(&hw->wd_heartbeat, __ATOMIC_ACQUIRE);
        if (whb != wd_hb_last) { wd_hb_last = whb; wd_seen_t = t_now; wd_ticks = 0; }

        /* alarm time is taken when the decision is made, before the outputs are written */
        int new_alarm = ctl.alarm != prev_alarm && ctl.alarm != DK_ALM_NONE;
        if (new_alarm) {
            alarm_ns_local = dk_now_ns();
            hw->alarm_ns = alarm_ns_local;
        }

        /* outputs to the (virtual) hardware; hwsim also gives the watchdog latch priority */
        __atomic_store_n(&hw->cmd_rate_msps, ctl.out_msps, __ATOMIC_RELEASE);
        __atomic_store_n(&hw->pump_enable, (uint32_t)(ctl.out_enable && !wd_trip), __ATOMIC_RELEASE);
        __atomic_store_n(&hw->clamp_closed, (uint32_t)(ctl.out_clamp || wd_trip), __ATOMIC_RELEASE);
        /* supervised whenever the motor may move: infusing, and while backing off after an alarm */
        __atomic_store_n(&hw->wd_armed, (uint32_t)(ctl.state == DK_RUNNING || ctl.out_enable), __ATOMIC_RELEASE);
        __atomic_add_fetch(&hw->ctrl_heartbeat, 1, __ATOMIC_RELEASE);
        if (__atomic_load_n(&term_req, __ATOMIC_ACQUIRE)) {       /* SIGTERM: last outputs are safe ones */
            __atomic_store_n(&hw->cmd_rate_msps, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&hw->pump_enable, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&hw->clamp_closed, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&term_ack, 1, __ATOMIC_RELEASE);
            pthread_mutex_unlock(&lock);
            break;
        }

        /* bookkeeping for the report */
        if (new_alarm) {
            truth_at_alarm_ul = truth_ul();
            relief_planned_ul = ctl.relief_left_ul;
            if (ctl.alarm == DK_ALM_WATCHDOG) wd_stale_ms = hw->wd_stale_ns / 1e6;
            ev_printf("[%8.3f s] ALARM %s -> motor forward drive stopped%s%s\n", t_now, dk_alarm_name(ctl.alarm),
                      ctl.out_clamp ? ", line clamp CLOSED" : "",
                      ctl.relief_left_ul > 0 ? ", plunger backing off" : "");
            if (hw->fault_active && hw->fault_applied_ns)
                ev_printf("[%8.3f s] detection latency from fault onset: %.2f ms\n", t_now,
                          (double)(alarm_ns_local - hw->fault_applied_ns) / 1e6);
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
                    snprintf(c, sizeof c, "start %f 0", opt.cal_rate);
                    int r = do_cmd(c);
                    ev_printf("[%8.3f s] calibration prime %.1f mL/h for %.0f s -> %s\n", t_now, opt.cal_rate, opt.cal_s,
                              r ? strerror(r) : "started");
                    if (r) { phase = 2; t_pause = t_now - 10; } else phase = 1;
                } else { phase = 2; t_pause = t_now - 10; }
            }
            if (phase == 1 && ctl.state == DK_RUNNING && ctl.t_run >= opt.cal_s) {
                ev_printf("[%8.3f s] calibration done, syringe gain estimate %.5f\n", t_now, ctl.g_hat);
                dk_ctrl_stop(&ctl); phase = 2; t_pause = t_now;
            }
            if (phase == 1 && (ctl.state == DK_ALARM || ctl.state == DK_IDLE)) { phase = 2; t_pause = t_now - 10; }
            if (phase == 2 && t_now >= t_pause + 3.0) {
                snprintf(c, sizeof c, "start %f %f", opt.rate_ml_h, opt.vtbi_ml);
                int r = do_cmd(c);
                if (r) ev_printf("[%8.3f s] start refused: %s\n", t_now, strerror(r));
                phase = 3; t_main = t_now;
            }
            double tm_rel = phase >= 3 ? t_now - t_main : -1;
            if (phase >= 3 && !fault_done && opt.fault_at_s >= 0 && tm_rel >= opt.fault_at_s) {
                __atomic_store_n(&hw->fault_request, opt.fault_bits, __ATOMIC_RELEASE);
                ev_printf("[%8.3f s] injecting fault 0x%x\n", t_now, opt.fault_bits);
                fault_done = 1;
            }
            if (phase >= 3 && !clear_done && opt.clear_at_s >= 0 && tm_rel >= opt.clear_at_s) {
                __atomic_store_n(&hw->fault_request, 0, __ATOMIC_RELEASE);
                truth_at_clear_ul = truth_ul(); t_clear = t_now;
                ev_printf("[%8.3f s] fault cleared (line released), pump state %s\n", t_now, dk_state_name(ctl.state));
                clear_done = 1;
            }
            if (phase >= 3 && !bolus_done && opt.bolus_at_s >= 0 && tm_rel >= opt.bolus_at_s) {
                snprintf(c, sizeof c, "bolus %f", opt.bolus_ml);
                bolus_result = do_cmd(c);
                ev_printf("[%8.3f s] bolus %.3f mL (%s, %.0f mL/h) -> %s\n", t_now, opt.bolus_ml, drug->name,
                          drug->bolus_rate_ml_h, bolus_result ? strerror(bolus_result) : "accepted");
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
                set_finished();
            }
        }
        long hang = hang_req_ms; hang_req_ms = 0;
        pthread_mutex_unlock(&lock);

        int64_t exec = (int64_t)(dk_now_ns() - t0);
        if (skip_jit > 0) { skip_jit--; jit_excluded++; }
        else if (ctl.state == DK_RUNNING || opt.duration_s > 0) {
            pend_dev = dt_ns - period_ns; pend_exec = exec; pend_late = late; have_pend = 1;
        }

        if (hang > 0) {   /* fault injection: simulate a stuck control loop */
            ev_printf("[%8.3f s] control loop HANGS for %ld ms (fault injection)\n", t_now, hang);
            dk_busy_ns((uint64_t)hang * 1000000ull);
            skip_jit = hang * 1000L / opt.period_us + 20;   /* do not count the hang as timer jitter */
        }
    }
    pthread_mutex_lock(&lock);
    if (have_pend) dk_jitter_add(&jit, pend_dev, pend_exec, pend_late);
    pthread_mutex_unlock(&lock);
    return NULL;
}

static void *logger_thread(void *arg)
{
    (void)arg;
    dk_pin_cpu(opt.cpu);
    FILE *f = fopen(opt.log_path, "w");
    if (f) fprintf(f, "t_s,state,alarm,programmed_ul,estimated_ul,truth_ul,gain_est,pressure_mmhg,jitter_max_us,late_intervals\n");
    uint64_t next_row = dk_now_ns() + 1000000000ull;
    while (!finished()) {
        usleep(20000);
        ev_drain();                               /* console output happens here, never in the control thread */
        if (dk_now_ns() < next_row) continue;
        next_row += 1000000000ull;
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
    ev_drain();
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
    while (!finished()) {
        union { dk_msg_t m; struct _pulse p; uint16_t type; } u;
        struct _msg_info info;
        memset(&u, 0, sizeof u);
        int rcvid = MsgReceive(att->chid, &u, sizeof u, &info);
        if (rcvid == -1) { if (errno == EINTR) continue; perror("MsgReceive"); break; }
        if (rcvid == 0) { if (u.p.code == _PULSE_CODE_DISCONNECT) ConnectDetach(u.p.scoid); continue; }
        size_t mlen = info.msglen > 0 ? (size_t)info.msglen : 0;        /* bytes received   */
        size_t slen = info.srcmsglen > 0 ? (size_t)info.srcmsglen : 0;  /* bytes the client sent */
        if (mlen < sizeof u.type) { MsgError(rcvid, EBADMSG); continue; }
        if (u.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }
        if (u.type > _IO_BASE && u.type <= _IO_MAX) { MsgError(rcvid, ENOSYS); continue; }
        if (u.type == DK_MSG_CMD) {
            /* the declared length must fit the text field and what was actually received */
            size_t hdr = offsetof(dk_msg_t, text);
            if (mlen < hdr || slen > sizeof u.m || u.m.len > sizeof u.m.text
                || (size_t)u.m.len > mlen - hdr) { MsgError(rcvid, EBADMSG); continue; }
            char line[sizeof u.m.text + 1];
            memcpy(line, u.m.text, u.m.len); line[u.m.len] = 0;
            pthread_setschedprio(pthread_self(), opt.io_prio);   /* do not run commands above the control loop */
            pthread_mutex_lock(&lock);
            rep.err = handle_ext(line, u.m.len);
            pthread_mutex_unlock(&lock);
            MsgReply(rcvid, EOK, &rep, sizeof rep.err);
        } else if (u.type == DK_MSG_STATUS) {
            pthread_setschedprio(pthread_self(), opt.io_prio);
            pthread_mutex_lock(&lock);
            int l = format_status(rep.text, sizeof rep.text);
            pthread_mutex_unlock(&lock);
            if (l < 0) l = 0;
            if ((size_t)l >= sizeof rep.text) l = (int)sizeof rep.text - 1;   /* truncated snapshot */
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
    pthread_setschedprio(pthread_self(), opt.io_prio);           /* a high-priority reader must not outrank control */
    if (ocb->offset == 0) {          /* fresh snapshot for every new read pass */
        pthread_mutex_lock(&lock);
        rd_len = format_status(rd_buf, sizeof rd_buf);
        pthread_mutex_unlock(&lock);
        if (rd_len < 0) rd_len = 0;
        if ((size_t)rd_len >= sizeof rd_buf) rd_len = (int)sizeof rd_buf - 1;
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
    pthread_setschedprio(pthread_self(), opt.io_prio);           /* client priority must not outrank control */
    size_t nb = _IO_WRITE_GET_NBYTES(msg);
    if (nb >= sizeof buf) return E2BIG;                    /* never execute a truncated command */
    int got = resmgr_msgget(ctp, buf, nb, sizeof msg->i);
    if (got == -1) return errno;
    if ((size_t)got != nb) return EIO;
    buf[nb] = 0;
    pthread_mutex_lock(&lock);
    st = handle_ext(buf, nb);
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
    if (!ctp) { perror("dispatch_context_alloc"); return -1; }
    while (!finished()) {
        dispatch_context_t *c = dispatch_block(ctp);
        if (c == NULL) { if (errno == EINTR) continue; perror("dispatch_block"); break; }
        ctp = c;
        dispatch_handler(ctp);
    }
    return 0;
}
static void *resmgr_thread(void *arg) { (void)arg; run_resmgr(); return NULL; }
#else
/* Host build: commands through a FIFO (results on stdout), `status` prints a snapshot. */
static void *fifo_thread(void *arg)
{
    (void)arg;
    const char *p = "/tmp/dropkit.ctl";
    unlink(p);
    if (mkfifo(p, 0666)) { perror("mkfifo"); return NULL; }
    printf("dropkitd(host): commands via %s\n", p); fflush(stdout);
    while (!finished()) {
        FILE *f = fopen(p, "r");
        if (!f) break;
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char b[2048]; int st = 0;
            pthread_mutex_lock(&lock);
            if (!strncmp(line, "status", 6)) st = format_status(b, sizeof b) > 0;
            else handle_ext(line, strlen(line));
            pthread_mutex_unlock(&lock);
            if (st) { fputs(b, stdout); fflush(stdout); }   /* I/O outside the lock */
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
    fprintf(f, "control.priority        requested %d SCHED_FIFO, actual %d %s\n", opt.ctrl_prio, ctrl_prio_actual,
            ctrl_policy == SCHED_FIFO ? "SCHED_FIFO" : ctrl_policy == SCHED_RR ? "SCHED_RR" : "other (no RT privilege?)");
    fprintf(f, "control.mutex_protocol  %s%s\n", opt.pi ? "PTHREAD_PRIO_INHERIT" : "PTHREAD_PRIO_NONE",
            mutex_proto_ok ? "" : " (setprotocol FAILED: default protocol in use)");
    fprintf(f, "control.cpu             %d%s\n", opt.cpu, ctrl_pin_rc ? " (pinning FAILED)" : "");
    fprintf(f, "control.lock_wait_max_us %.1f (time the control thread waited for the shared mutex; %llu waits > 100 us)\n",
            lock_wait_max_ns / 1000.0, (unsigned long long)lock_wait_over100us);
    fprintf(f, "control.sensor_retries  %llu (sequence-lock re-reads of the sensor sample)\n", (unsigned long long)sensor_retries);
    fprintf(f, "logger.critical_section_us %d\n", opt.inversion_cs_us);
    fprintf(f, "control.timing_alarm_n  %d%s\n", opt.timing_n, opt.timing_n ? "" : " (disabled)");
    fprintf(f, "control.sensor_stale_ms %.0f (no fresh sensor sample for 20 ticks and this long -> SENSOR_STALE)\n", ctl.stale_s * 1000.0);
    fprintf(f, "control.options         fast_start=%d relief=%d clamp_on_alarm=%d\n", ctl.fast_start, ctl.relief, ctl.clamp_on_alarm);
    fprintf(f, "loop                    %s\n", opt.open_loop ? "open (encoder only)" : "closed (encoder + flow sensor fusion)");
    fprintf(f, "drug                    %s (max %.0f mL/h, bolus <= %.1f mL at %.0f mL/h; illustrative values)\n",
            drug->name, drug->max_rate_ml_h, drug->max_bolus_ml, drug->bolus_rate_ml_h);
    if (opt.cal_s > 0) fprintf(f, "calibration             %.1f mL/h for %.0f s before the run\n", opt.cal_rate, opt.cal_s);
    fprintf(f, "syringe_gain_true       %.5f\n", hw->gain_true);
    fprintf(f, "syringe_gain_estimated  %.5f\n", ctl.g_hat);
    dk_jitter_print(f, &jit, opt.period_us * 1000L);
    if (jit_excluded) fprintf(f, "timing.excluded_ticks   %llu (during and just after an injected hang)\n", (unsigned long long)jit_excluded);
    if (ev_dropped) fprintf(f, "console.events_dropped  %u\n", ev_dropped);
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
    int bolus_aborted = bolus_result == 0 && ctl.bolus_aborted;
    if (bolus_result == 0) fprintf(f, "accuracy                (not computed: a bolus was given during the run)\n");
    else dk_trumpet_print(f, &trump, 5);
    if (bolus_result != -1000) {
        fprintf(f, "bolus.requested_ml      %.3f at %.0f mL/h (%s)\n", opt.bolus_ml, drug->bolus_rate_ml_h, drug->name);
        if (bolus_aborted)
            fprintf(f, "bolus.result            accepted, then ABORTED by %s after %.1f uL of %.0f (no accuracy computed)\n",
                    ctl.alarm != DK_ALM_NONE ? dk_alarm_name(ctl.alarm) : "stop", ctl.bolus_given_ul, opt.bolus_ml * 1000);
        else
            fprintf(f, "bolus.result            %s\n", bolus_result ? strerror(bolus_result) : "accepted, completed");
        if (!bolus_result && !bolus_aborted && bolus_t1 >= 0) {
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
        if (hw->fwd_stop_ns >= alarm_ns_local)
            fprintf(f, "alarm.motor_stop_after_detect_ms %.2f (alarm decided -> virtual motor forward drive off)\n",
                    ((double)hw->fwd_stop_ns - (double)alarm_ns_local) / 1e6);
        else if (hw->fwd_stop_ns)
            fprintf(f, "alarm.motor_stop_after_detect_ms forward drive was already off %.2f ms before the alarm%s\n",
                    ((double)alarm_ns_local - (double)hw->fwd_stop_ns) / 1e6,
                    hw->wd_tripped ? " (watchdog relay)" : "");
        if (relief_planned_ul > 0) fprintf(f, "alarm.relief_planned_ul %.1f (plunger back-off)\n", relief_planned_ul);
        if (truth_at_alarm_ul >= 0) {
            double end = truth_at_clear_ul >= 0 ? truth_at_clear_ul : truth_at_end_ul;
            fprintf(f, "alarm.delivered_after_alarm_ul %.2f (alarm -> %s)\n", end - truth_at_alarm_ul,
                    truth_at_clear_ul >= 0 ? "fault cleared" : "end of run");
        }
        fprintf(f, "alarm.clamp             %s\n", hw->clamp_closed ? "closed" : "open");
        if (ctl.relief_timeout) fprintf(f, "alarm.relief            TIMED OUT (no encoder progress), motor stopped\n");
    }
    if (truth_at_clear_ul >= 0)
        fprintf(f, "release.bolus_ul        %.2f (fault cleared -> end of run, %.1f s, pump stopped)\n",
                truth_at_end_ul - truth_at_clear_ul, t_now - t_clear);
    if (wd_stale_ms >= 0) fprintf(f, "watchdog.cut_after_ms   %.2f (heartbeat age the watchdog observed when it tripped)\n", wd_stale_ms);
    fprintf(f, "commands                ok %llu, rejected stale %llu, out-of-order %llu, limit %llu, state %llu; stop accepted despite envelope %llu\n",
            (unsigned long long)cmds_ok, (unsigned long long)seq.rejected_stale, (unsigned long long)seq.rejected_order,
            (unsigned long long)rej_limit, (unsigned long long)rej_state, (unsigned long long)seq.safe_accepted);
}

/* SIGTERM/SIGINT: leave the virtual hardware in its safe state before exiting
 * (only async-signal-safe atomic stores and _exit here). */
/* SIGTERM/SIGINT: ask the control thread to write the safe state as its last output (it is the
 * only output writer, so it cannot overwrite it afterwards), wait up to 50 ms, then write it here
 * too and exit. Only async-signal-safe calls. */
static void on_term(int sig)
{
    (void)sig;
    __atomic_store_n(&term_req, 1, __ATOMIC_RELEASE);
    for (int i = 0; i < 50 && !__atomic_load_n(&term_ack, __ATOMIC_ACQUIRE); i++) {
        struct timespec ts = {0, 1000000}; nanosleep(&ts, NULL);
    }
    if (hw) {
        __atomic_store_n(&hw->cmd_rate_msps, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&hw->pump_enable, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&hw->clamp_closed, 1, __ATOMIC_RELEASE);
    }
    _exit(1);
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
      "  -S ms        SENSOR_STALE after this long without a fresh sample (20; more on emulators)\n"
      "  -d drug      drug library entry (generic | slowpush_demo | nobolus_demo)\n"
      "  -s           strict commands: require '@seq client_ms cmd' (dropkit-ctl adds it)\n"
      "  -A ms        maximum command age in strict mode (500)\n"
      "  -X           no /dev/dropkit in this process (dropkit-comm owns it; QNX)\n"
      "  -Z -B -K     disable fast start / occlusion pressure relief / line clamp on alarm\n"
      "  -F           accept test commands (fault, hang, loop) - demo/bench only\n"
      "  -W           allow start without a live dropkit-wd (bench only)\n"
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
    while ((o = getopt(argc, argv, "p:P:c:nI:oT:S:d:sA:XZBKFWt:r:v:G:f:C:b:H:L:R:h")) != -1) switch (o) {
        case 'p': opt.ctrl_prio = atoi(optarg); break;
        case 'P': opt.period_us = atol(optarg); break;
        case 'c': opt.cpu = atoi(optarg); break;
        case 'n': opt.pi = 0; break;
        case 'I': opt.inversion_cs_us = atoi(optarg); break;
        case 'o': opt.open_loop = 1; break;
        case 'T': opt.timing_n = atoi(optarg); break;
        case 'S': opt.stale_ms = atof(optarg); break;
        case 'd': opt.drug = optarg; break;
        case 's': opt.strict = 1; break;
        case 'A': opt.max_age_ms = (unsigned)atoi(optarg); break;
        case 'X': opt.no_dev = 1; break;
        case 'Z': opt.no_fast = 1; break;
        case 'B': opt.no_relief = 1; break;
        case 'K': opt.no_clamp = 1; break;
        case 'F': opt.test_cmds = 1; break;
        case 'W': opt.no_wd_check = 1; break;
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
    signal(SIGTERM, on_term); signal(SIGINT, on_term);
    dk_lock_memory();
    if (!(drug = dk_drug_find(opt.drug))) { fprintf(stderr, "unknown drug '%s'\n", opt.drug); return 2; }
    if (!(hw = dk_hw_map(0))) return 1;
    hw->fault_request = 0;
    if (__atomic_load_n(&hw->wd_tripped, __ATOMIC_ACQUIRE))     /* the latch survives a controller restart */
        printf("dropkitd: watchdog latch is SET (relay open, clamp closed): 'reset' required before 'start'\n");

    char hv[17]; memcpy(hv, (const char *)hw->hwsim_version, 16); hv[16] = 0;
    selftest_rc = dk_selftest(selftest_msg, sizeof selftest_msg, hv, hw->version);
    printf("dropkitd: selftest %s: %s\n", selftest_rc ? "FAILED" : "passed", selftest_msg);

    seq.strict = opt.strict; seq.max_age_ms = opt.max_age_ms;

    pthread_mutexattr_t ma;
    pthread_mutexattr_init(&ma);
    mutex_proto_ok = pthread_mutexattr_setprotocol(&ma, opt.pi ? PTHREAD_PRIO_INHERIT : PTHREAD_PRIO_NONE) == 0;
    if (pthread_mutex_init(&lock, &ma)) { fprintf(stderr, "mutex init failed\n"); return 1; }

    dk_ctrl_init(&ctl);
    ctl.closed_loop = !opt.open_loop;
    ctl.timing_alarm_n = opt.timing_n;
    if (opt.stale_ms > 0) ctl.stale_s = opt.stale_ms / 1000.0;
    ctl.period_s = opt.period_us * 1e-6;
    ctl.fast_start = !opt.no_fast; ctl.relief = !opt.no_relief; ctl.clamp_on_alarm = !opt.no_clamp;
    dk_jitter_init(&jit);
    dk_trumpet_init(&trump, 0);

    printf("dropkitd %s: %s | control prio %d period %ld us | mutex %s | %s loop | drug %s | commands %s\n",
           DK_SW_VERSION, dk_os_name(), opt.ctrl_prio, opt.period_us, opt.pi ? "PRIO_INHERIT" : "PRIO_NONE",
           opt.open_loop ? "open" : "closed", drug->name, opt.strict ? "strict (seq+age)" : "plain allowed");
    fflush(stdout);

    pthread_t tc, tl, tm;
    if (dk_thread(&tc, opt.ctrl_prio, control_thread, NULL)) { fprintf(stderr, "control thread failed\n"); return 1; }
    if (dk_thread(&tl, opt.log_prio, logger_thread, NULL)) {
        fprintf(stderr, "logger thread failed\n"); set_finished(); pthread_join(tc, NULL); return 1;
    }
#ifdef __QNXNTO__
    if (dk_thread(&tm, opt.io_prio, msg_thread, NULL)) fprintf(stderr, "command thread failed: no message channel\n");
    if (opt.duration_s > 0 && !opt.no_dev) {           /* scripted run: /dev/dropkit served by its own thread */
        pthread_t tr;
        if (dk_thread(&tr, opt.io_prio, resmgr_thread, NULL)) fprintf(stderr, "resmgr thread failed\n");
    }
#else
    if (dk_thread(&tm, opt.io_prio, fifo_thread, NULL)) fprintf(stderr, "command thread failed: no FIFO\n");
#endif
    dk_set_prio(opt.io_prio);

    if (opt.duration_s > 0 || opt.no_dev) {
        pthread_join(tc, NULL);
        pthread_join(tl, NULL);
        report(stdout);
        FILE *f = fopen(opt.report_path, "w");
        if (f) { report(f); fclose(f); }
        fflush(stdout);
        int rc = __atomic_load_n(&run_failed, __ATOMIC_ACQUIRE) ? 1 : 0;
        if (rc) fprintf(stderr, "dropkitd: run FAILED (timer or control loop error)\n");
        _exit(rc);    /* the command thread may be blocked in a receive */
    }
#ifdef __QNXNTO__
    run_resmgr();
#else
    pthread_join(tm, NULL);
#endif
    set_finished();
    pthread_join(tc, NULL);
    return __atomic_load_n(&run_failed, __ATOMIC_ACQUIRE) ? 1 : 0;
}
