/* Deterministic closed-loop tests of the DropKit controller against the
 * simulated plant (no OS timing involved). Runs on host and on QNX.
 * Every number printed here comes from the simulation's ground truth.
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE. */
#include "dk_ctrl.h"
#include "dk_plant.h"
#include "dk_stats.h"
#include "dk_cmd.h"
#include "dk_hw.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct {
    dk_ctrl_t c; dk_plant_t p; double t;
    uint32_t faults;          /* active fault bits (air handled separately) */
    double sec_acc, mark;     /* per-second ground truth while RUNNING */
    dk_trumpet_t tr;
    double alarm_t;           /* sim time of the first alarm */
    int vardt;                /* tick interval alternates 0.4 / 1.6 ms (variable dt) */
    int motor_stuck;          /* relay closed but the motor does not move */
    int stale;                /* sensors frozen (hardware stopped publishing) */
} sim_t;
static sim_t S, S2;           /* large (trumpet buffer): keep off the stack */

static void sim_init(sim_t *s, uint64_t seed, int closed)
{
    memset(s, 0, sizeof *s);
    dk_ctrl_init(&s->c); s->c.closed_loop = closed;
    dk_plant_init(&s->p, seed);
    s->alarm_t = -1;
}
static void sim_start(sim_t *s, double rate, double vtbi)
{
    dk_ctrl_start(&s->c, rate, vtbi);
    dk_trumpet_init(&s->tr, s->c.rate_ul_s);
    s->sec_acc = 0; s->mark = s->p.delivered_ul;
}
static void sim_run(sim_t *s, double secs)
{
    for (long k = 0, n = (long)llround(secs / 1e-3); k < n; k++) {
        double dt = s->vardt ? (k & 1 ? 1.6e-3 : 0.4e-3) : 1e-3;
        s->t += dt;
        dk_plant_step(&s->p, dt, s->c.out_msps, s->c.out_enable && !s->motor_stuck, s->faults, s->c.out_clamp);
        dk_inputs_t in = { .dt = dt, .encoder = s->p.steps, .flow = s->p.meas_flow, .pressure = s->p.meas_press,
                           .bubble = s->p.bubble, .relay_on = s->c.out_enable, .late = 0, .sensor_stale = s->stale };
        dk_ctrl_tick(&s->c, &in);
        if (s->c.state == DK_ALARM && s->alarm_t < 0) s->alarm_t = s->t;
        if (s->c.state == DK_RUNNING) {
            s->sec_acc += dt;
            if (s->sec_acc >= 1.0 - 1e-9) { dk_trumpet_add(&s->tr, s->p.delivered_ul - s->mark); s->mark = s->p.delivered_ul; s->sec_acc = 0; }
        } else { s->mark = s->p.delivered_ul; s->sec_acc = 0; }
    }
}
/* worst error of the mean flow over any `w`-second window in [from, n) */
static void window_err(const dk_trumpet_t *t, int from, int w, double *lo, double *hi)
{
    *lo = 1e9; *hi = -1e9;
    for (int s = from; s + w <= t->n; s++) {
        double v = 0; for (int i = s; i < s + w; i++) v += t->per_s[i];
        double e = 100.0 * (v / w - t->rate_ul_s) / t->rate_ul_s;
        if (e < *lo) *lo = e;
        if (e > *hi) *hi = e;
    }
}

/* Syringe calibration prime: run at `rate` for `secs` so the gain estimator
 * learns the syringe, then stop. Same syringe stays loaded. */
static void calib(sim_t *s, double rate, double secs) { sim_start(s, rate, 0); sim_run(s, 2.0 + secs); dk_ctrl_stop(&s->c); sim_run(s, 3.0); }

static double accuracy(int closed, int cal, double rate, double secs, uint64_t seed, double *w30lo, double *w30hi)
{
    sim_t *s = &S; sim_init(s, seed, closed);
    if (cal) calib(s, 20.0, 30.0);
    sim_start(s, rate, 0);
    sim_run(s, 2.0 + 20.0);                       /* zeroing + settle */
    int from = s->tr.n;
    double t0 = s->p.delivered_ul, c1 = s->c.cmd_ul;
    sim_run(s, secs);
    double delivered = s->p.delivered_ul - t0, programmed = s->c.cmd_ul - c1;
    CHECK(s->c.state == DK_RUNNING, "unexpected %s at %.1f mL/h", dk_alarm_name(s->c.alarm), rate);
    window_err(&s->tr, from, 30, w30lo, w30hi);
    return 100.0 * (delivered - programmed) / programmed;
}

int main(void)
{
    printf("DropKit core tests (simulated pump - not a medical device)\n");
    char msg[160];

    /* ---------------------------------------------------------------- */
    printf("[selftest] %s\n", (dk_selftest(msg, sizeof msg, DK_SW_VERSION, DK_PROTO_VERSION), msg));
    CHECK(dk_selftest(msg, sizeof msg, DK_SW_VERSION, DK_PROTO_VERSION) == 0, "selftest should pass");
    CHECK(dk_selftest(msg, sizeof msg, "1.1.0", DK_PROTO_VERSION) == 3, "version mismatch not caught");
    CHECK(dk_selftest(msg, sizeof msg, DK_SW_VERSION, DK_PROTO_VERSION + 1) == 2, "protocol mismatch not caught");
    {
        dk_drug_t copy[8]; memcpy(copy, dk_drug_lib, dk_drug_lib_n * sizeof copy[0]);
        copy[1].max_rate_ml_h += 1.0;                          /* one corrupted limit */
        CHECK(dk_drug_table_crc(copy, dk_drug_lib_n) != DK_DRUG_LIB_CRC, "corrupted drug table not caught");
        printf("  corrupted table CRC 0x%08X vs release 0x%08X -> rejected\n", dk_drug_table_crc(copy, dk_drug_lib_n), DK_DRUG_LIB_CRC);
    }

    /* ---------------------------------------------------------------- */
    printf("[commands] sequence number + age envelope, drug limits\n");
    {
        dk_seq_t q = { .strict = 1, .max_age_ms = 500 };
        char l1[] = "@10 1000 start 10", l2[] = "@10 1001 bolus 0.1", l3[] = "@9 1002 bolus 0.1", l4[] = "@11 300 bolus 0.1",
             l5[] = "@12 1700 bolus 0.1", l6[] = "bolus 0.1", l7[] = "@13 1900 bolus 1", *b;
        int r1 = dk_cmd_unwrap(&q, l1, 1005, &b);  CHECK(r1 == 0 && !strcmp(b, "start 10"), "valid command rejected");
        int r2 = dk_cmd_unwrap(&q, l2, 1006, &b);  CHECK(r2 == EALREADY, "replayed seq accepted");
        int r3 = dk_cmd_unwrap(&q, l3, 1007, &b);  CHECK(r3 == EALREADY, "out-of-order seq accepted");
        int r4 = dk_cmd_unwrap(&q, l4, 1008, &b);  CHECK(r4 == ETIMEDOUT, "stale (708 ms) command accepted");
        int r5 = dk_cmd_unwrap(&q, l5, 1500, &b);  CHECK(r5 == ETIMEDOUT, "command from the future accepted");
        int r6 = dk_cmd_unwrap(&q, l6, 1500, &b);  CHECK(r6 == EACCES, "plain command accepted in strict mode");
        int r7 = dk_cmd_unwrap(&q, l7, 1950, &b);  CHECK(r7 == 0, "valid command after rejections refused");
        printf("  valid=%d replay=%d out-of-order=%d stale=%d future=%d plain=%d next-valid=%d  (0=accepted)\n", r1, r2, r3, r4, r5, r6, r7);
        /* the safe direction is never refused: stale, replayed and plain "stop" are accepted */
        char s1[] = "@5 100 stop", s2[] = "stop", s3[] = "@1 1900 stop";
        int t1 = dk_cmd_unwrap(&q, s1, 1950, &b);  CHECK(t1 == 0 && !strcmp(b, "stop"), "stale stop refused");
        int t2 = dk_cmd_unwrap(&q, s2, 1950, &b);  CHECK(t2 == 0, "plain stop refused in strict mode");
        int t3 = dk_cmd_unwrap(&q, s3, 1950, &b);  CHECK(t3 == 0, "replayed stop refused");
        /* one huge sequence number must not lock the command path */
        char h1[] = "@18446744073709551615 1960 bolus 0.1", h2[] = "@14 1960 bolus 0.1", h3[] = "@-1 1960 bolus 0.1";
        int u1 = dk_cmd_unwrap(&q, h1, 1960, &b);  CHECK(u1 == ERANGE, "sequence jump to UINT64_MAX accepted");
        int u2 = dk_cmd_unwrap(&q, h2, 1960, &b);  CHECK(u2 == 0, "command after refused jump blocked");
        int u3 = dk_cmd_unwrap(&q, h3, 1960, &b);  CHECK(u3 == EINVAL, "negative sequence accepted");
        char m1[] = "@-1 x stop";                   /* malformed envelope, still a stop */
        int u4 = dk_cmd_unwrap(&q, m1, 1960, &b);  CHECK(u4 == 0 && !strcmp(b, "stop"), "stop with malformed envelope refused");
        /* ratchet: each accepted command just under the ceiling must not raise the ceiling */
        char k1[64], k2[64];
        snprintf(k1, sizeof k1, "@%llu 1970 bolus 0.1", 1970ull * 1000ull + 3500000000ull);
        snprintf(k2, sizeof k2, "@%llu 1971 bolus 0.1", 1971ull * 1000ull + 3500000000ull * 2ull);
        int u5 = dk_cmd_unwrap(&q, k1, 1970, &b);  CHECK(u5 == 0, "sequence within the ceiling refused");
        int u6 = dk_cmd_unwrap(&q, k2, 1971, &b);  CHECK(u6 == ERANGE, "ceiling ratcheted by an accepted command");
        printf("  malformed-envelope stop=%d  within ceiling=%d  ratchet attempt=%d\n", u4, u5, u6);
        printf("  stop exception: stale=%d plain=%d replay=%d (0=accepted)  seq UINT64_MAX=%d next=%d negative=%d\n",
               t1, t2, t3, u1, u2, u3);
        printf("  counters: rejected_order=%llu rejected_stale=%llu safe_accepted=%llu\n", (unsigned long long)q.rejected_order,
               (unsigned long long)q.rejected_stale, (unsigned long long)q.safe_accepted);
        const dk_drug_t *g = dk_drug_find("generic"), *sp = dk_drug_find("slowpush_demo"), *nb = dk_drug_find("nobolus_demo");
        CHECK(g && sp && nb, "drug lookup");
        if (g && sp && nb) {
            CHECK(dk_drug_check_rate(g, 100) == 0 && dk_drug_check_rate(g, 300) != 0, "generic rate limit");
            CHECK(dk_drug_check_rate(sp, 150) != 0, "slowpush rate limit");
            CHECK(dk_drug_check_bolus(sp, 1.0) == 0 && dk_drug_check_bolus(sp, 2.0) != 0, "slowpush bolus limit");
            CHECK(dk_drug_check_bolus(nb, 0.1) != 0, "nobolus bolus allowed");
            for (unsigned i = 0; i < dk_drug_lib_n; i++)
                printf("  drug %-14s max %6.1f mL/h, bolus <= %.1f mL at %.0f mL/h\n", dk_drug_lib[i].name,
                       dk_drug_lib[i].max_rate_ml_h, dk_drug_lib[i].max_bolus_ml, dk_drug_lib[i].bolus_rate_ml_h);
        }
    }

    /* ---------------------------------------------------------------- */
    printf("[accuracy] volume error over 300 s after 20 s settling; worst 30 s window\n");
    printf("  rate mL/h   open loop   closed loop   closed+cal   30s-window (closed+cal)\n");
    double rates[] = {0.5, 1.0, 2.0, 5.0, 10.0, 100.0};
    for (unsigned i = 0; i < sizeof rates / sizeof rates[0]; i++) {
        double lo, hi, lo2, hi2;
        double eo = accuracy(0, 0, rates[i], 300, 7 + i, &lo, &hi);
        double ec = accuracy(1, 0, rates[i], 300, 7 + i, &lo, &hi);
        double ek = accuracy(1, 1, rates[i], 300, 7 + i, &lo2, &hi2);
        printf("  %7.1f   %+8.3f %%   %+8.3f %%    %+8.3f %%   %+7.2f .. %+7.2f %%\n", rates[i], eo, ec, ek, lo2, hi2);
        CHECK(fabs(eo + 1.5) < (rates[i] < 1.0 ? 0.5 : 0.4), "open loop should show the -1.5 %% syringe error (%.3f)", eo);  /* 0.5 mL/h: 300 s is 42 uL, start-up volume shows */
        CHECK(fabs(ek) < 0.5, "calibrated closed loop error too large at %.1f mL/h (%.3f)", rates[i], ek);
        if (rates[i] >= 10.0) CHECK(fabs(ec) < 0.3, "closed loop error too large at %.1f mL/h", rates[i]);
    }

    printf("[spread] closed loop, no calibration, 10 seeds x 300 s: the 2 s sensor zero sets the limit\n");
    for (int r = 0; r < 2; r++) {
        double rate = r ? 100.0 : 10.0, sum = 0, sq = 0, mx = 0, lo, hi;
        for (int k = 0; k < 10; k++) {
            double e = accuracy(1, 0, rate, 300, 1000 + k, &lo, &hi);
            sum += e; sq += e * e; if (fabs(e) > mx) mx = fabs(e);
        }
        double m = sum / 10, sd = sqrt(sq / 10 - m * m);
        printf("  %6.1f mL/h  mean %+.3f %%  sd %.3f %%  worst |error| %.3f %%\n", rate, m, sd, mx);
        CHECK(mx < (r ? 0.3 : 1.0), "closed loop spread too large at %.0f mL/h", rate);
    }

    /* ---------------------------------------------------------------- */
    printf("[startup] motor start -> 10 s mean flow within +/-5 %% (zeroing 2 s not included); slack 15 uL\n");
    double srates[] = {1.0, 10.0, 100.0};
    for (unsigned i = 0; i < 3; i++) {
        for (int fs = 1; fs >= 0; fs--) {
            sim_t *s = &S; sim_init(s, 21 + i, 1); s->c.fast_start = fs;
            sim_start(s, srates[i], 0);
            double tmax = srates[i] < 5 ? 600 : 120;
            sim_run(s, 2.0 + 60.0);                          /* 60 s dose window */
            double cmd60, d60;
            sim_run(s, tmax - 60.0);
            int st = dk_trumpet_steady_s(&s->tr, 10, 5.0);
            double first = -1, cum = 0;
            for (int k = 0; k < s->tr.n; k++) { cum += s->tr.per_s[k]; if (cum > 0.5 && first < 0) first = k + 1; }
            /* dose error of a 60 s infusion: stop, let the line drain, compare with what was programmed */
            sim_init(&S2, 21 + i, 1); S2.c.fast_start = fs; sim_start(&S2, srates[i], 0); sim_run(&S2, 62.0);
            cmd60 = S2.c.cmd_ul; dk_ctrl_stop(&S2.c); sim_run(&S2, 3.0); d60 = S2.p.delivered_ul;
            printf("  %6.1f mL/h fast_start=%d  first 0.5 uL at %4.0f s  steady at %4d s  60 s dose: programmed %6.2f uL delivered %6.2f uL (%+.2f %%)  %s\n",
                   srates[i], fs, first, st, cmd60, d60, 100.0 * (d60 - cmd60) / cmd60,
                   s->c.state == DK_ALARM ? dk_alarm_name(s->c.alarm) : dk_state_name(s->c.state));
            CHECK(s->c.state == DK_RUNNING, "startup alarm %s", dk_alarm_name(s->c.alarm));
            if (fs) CHECK(st > 0 && st <= 25, "fast start should reach steady flow in <= 25 s (%d)", st);
        }
    }

    /* ---------------------------------------------------------------- */
    printf("[occlusion] onset -> detection; bolus released when the occlusion clears 5 s after the alarm\n");
    double orates[] = {10.0, 100.0};
    for (unsigned i = 0; i < 2; i++) {
        for (int rel = 1; rel >= 0; rel--) {
            for (int cm = 0; cm < 2; cm++) {
                if (cm && !rel) continue;
                sim_t *s = &S; sim_init(s, 31 + i, 1); s->c.relief = rel;
                if (cm) s->p.compliance *= 1.3;          /* real line 30 % softer than the controller assumes */
                sim_start(s, orates[i], 0);
                sim_run(s, 32.0);
                s->faults = DK_FAULT_OCCLUSION; double on = s->t;
                while (s->c.state != DK_ALARM && s->t < on + 60) sim_run(s, 0.001);
                double det = s->alarm_t - on, p_alarm = s->p.pressure, stored = s->p.stored_ul;
                sim_run(s, 5.0);
                double stored_before_clear = s->p.stored_ul;
                s->faults = 0; double d0 = s->p.delivered_ul;
                sim_run(s, 15.0);
                double bolus = s->p.delivered_ul - d0;
                printf("  %5.0f mL/h relief=%d%s  %-9s after %6.3f s (%.0f mmHg, %.1f uL stored)  stored at clear %6.1f uL  bolus on release %6.1f uL\n",
                       orates[i], rel, cm ? " (line +30% compliance)" : "", dk_alarm_name(s->c.alarm), det, p_alarm, stored,
                       stored_before_clear, bolus);
                CHECK(s->c.alarm == DK_ALM_OCCLUSION, "occlusion not detected");
                if (rel && !cm) CHECK(bolus < 5.0, "relief should keep the release bolus small (%.1f uL)", bolus);
            }
        }
    }

    /* ---------------------------------------------------------------- */
    printf("[free flow] siphon (5 uL/s) starts at 32 s while infusing 10 mL/h\n");
    for (int cl = 1; cl >= 0; cl--) {
        sim_t *s = &S; sim_init(s, 41, 1); s->c.clamp_on_alarm = cl;
        sim_start(s, 10.0, 0); sim_run(s, 32.0);
        s->faults = DK_FAULT_FREEFLOW; double on = s->t, d0 = s->p.delivered_ul;
        while (s->c.state != DK_ALARM && s->t < on + 30) sim_run(s, 0.001);
        double d1 = s->p.delivered_ul;
        sim_run(s, 20.0);
        double post = s->p.delivered_ul - d1;
        printf("  clamp_on_alarm=%d  %-14s after %.3f s  onset->alarm %.1f uL  in 20 s after the alarm %.1f uL\n", cl,
               dk_alarm_name(s->c.alarm), s->alarm_t - on, d1 - d0, post);
        CHECK(s->c.alarm == DK_ALM_OVER || s->c.alarm == DK_ALM_FREEFLOW, "free flow not detected");
        if (cl) CHECK(post < 3.0, "clamp should stop the siphon (%.1f uL)", post);
    }
    {
        sim_t *s = &S; sim_init(s, 5, 1);
        sim_run(s, 10.0); s->faults = DK_FAULT_FREEFLOW;
        sim_run(s, 10.0);
        printf("  pump idle: %-14s after %.3f s, clamp %s\n", dk_alarm_name(s->c.alarm), s->alarm_t - 10.0, s->c.out_clamp ? "closed" : "open");
        CHECK(s->c.alarm == DK_ALM_FREEFLOW && s->alarm_t - 10.0 < 1.0, "idle freeflow not detected");
    }

    /* ---------------------------------------------------------------- */
    printf("[bolus] 10 mL/h basal; bolus at 30 s at the drug's capped bolus rate\n");
    {
        const char *dn[] = {"generic", "slowpush_demo"};
        for (int k = 0; k < 2; k++) {
            const dk_drug_t *d = dk_drug_find(dn[k]);
            sim_t *s = &S; sim_init(s, 51 + k, 1);
            sim_start(s, 10.0, 0); sim_run(s, 32.0);
            double ml = d->max_bolus_ml < 1.0 ? d->max_bolus_ml : 1.0;
            double d0 = s->p.delivered_ul, t0 = s->t;
            int r = dk_ctrl_bolus(&s->c, ml, d->bolus_rate_ml_h);
            while (s->c.bolus_left_ul > 0 && s->t < t0 + 600) sim_run(s, 0.01);
            double dur = s->t - t0;
            sim_run(s, 5.0);                                   /* line relaxes */
            double extra = s->p.delivered_ul - d0 - s->c.rate_ul_s * (s->t - t0);
            printf("  %-14s %.2f mL at %.0f mL/h: accepted=%s  duration %.1f s  delivered above basal %.1f uL (%+.2f %%)  effective %.1f mL/h  state %s\n",
                   dn[k], ml, d->bolus_rate_ml_h, r == 0 ? "yes" : "no", dur, extra, 100.0 * (extra - ml * 1000) / (ml * 1000),
                   extra / 1000.0 / (dur / 3600.0), dk_state_name(s->c.state));
            CHECK(r == 0 && s->c.state == DK_RUNNING, "bolus failed (%s)", dk_alarm_name(s->c.alarm));
            CHECK(fabs(extra - ml * 1000) < 0.03 * ml * 1000, "bolus volume error");
        }
        printf("  slowpush_demo 2.0 mL -> %s, nobolus_demo 0.1 mL -> %s, generic start 300 mL/h -> %s\n",
               dk_drug_check_bolus(dk_drug_find("slowpush_demo"), 2.0) ? "REJECTED (limit 1.0 mL)" : "accepted",
               dk_drug_check_bolus(dk_drug_find("nobolus_demo"), 0.1) ? "REJECTED (no bolus)" : "accepted",
               dk_drug_check_rate(dk_drug_find("generic"), 300) ? "REJECTED (limit 200 mL/h)" : "accepted");
    }

    /* ---------------------------------------------------------------- */
    struct { const char *name; uint32_t f; dk_alarm_t want; double max_s; } fc[] = {
        {"occlusion", DK_FAULT_OCCLUSION, DK_ALM_OCCLUSION, 5.0},
        {"air",       DK_FAULT_AIR,       DK_ALM_AIR,       0.5},
        {"runaway",   DK_FAULT_RUNAWAY,   DK_ALM_OVER,      1.0},
    };
    printf("[safety] fault injected at 30 s, 10 mL/h\n");
    for (unsigned i = 0; i < 3; i++) {
        sim_t *s = &S; sim_init(s, 99 + i, 1);
        sim_start(s, 10.0, 0);
        sim_run(s, 30.0);
        if (fc[i].f == DK_FAULT_AIR) dk_plant_inject_air(&s->p, 30.0); else s->faults = fc[i].f;
        sim_run(s, 60.0);
        double lat = s->alarm_t - 30.0;
        printf("  %-10s -> %-14s after %.3f s, motor %s\n", fc[i].name, dk_alarm_name(s->c.alarm), lat,
               s->c.out_enable && s->c.out_msps > 0 ? "ON" : "off");
        CHECK(s->c.alarm == fc[i].want, "%s: wrong alarm", fc[i].name);
        CHECK(s->alarm_t >= 30.0 && lat <= fc[i].max_s, "%s: latency %.3f s", fc[i].name, lat);
        CHECK(s->c.out_msps <= 0, "%s: motor still driving forward", fc[i].name);
    }
    {   /* VTBI completes with no false alarm, and stays quiet afterwards */
        sim_t *s = &S; sim_init(s, 11, 1);
        sim_start(s, 100.0, 1.0);      /* 1 mL at 100 mL/h = 36 s */
        sim_run(s, 60.0);
        double err = 100.0 * (s->p.delivered_ul - 1000.0) / 1000.0;
        printf("[vtbi] 1.000 mL at 100 mL/h -> state %s, delivered %.2f uL (%+.2f %%)\n",
               dk_state_name(s->c.state), s->p.delivered_ul, err);
        CHECK(s->c.state == DK_DONE, "VTBI not completed (%s %s)", dk_state_name(s->c.state), dk_alarm_name(s->c.alarm));
        CHECK(fabs(err) < 1.0, "VTBI volume error");
    }
    printf("[robustness] supervision under variable tick, stuck motor, frozen sensors, aborted bolus\n");
    {   /* air detection uses measured time, not tick count: 5 ms of bubble with 0.4/1.6 ms ticks */
        sim_t *s = &S; sim_init(s, 21, 1); s->vardt = 1;
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        double t0 = s->t; dk_plant_inject_air(&s->p, 30.0); sim_run(s, 5.0);
        printf("  variable dt (0.4/1.6 ms): air -> %s after %.4f s\n", dk_alarm_name(s->c.alarm), s->alarm_t - t0);
        CHECK(s->c.alarm == DK_ALM_AIR && s->alarm_t - t0 < 0.02, "variable dt air detection");
    }
    {   /* one single 30 ms gap trips the timing guard even if the next ticks are on time */
        sim_t *s = &S; sim_init(s, 27, 1);
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        dk_plant_step(&s->p, 0.030, s->c.out_msps, s->c.out_enable, 0, s->c.out_clamp);
        dk_inputs_t in = { .dt = 0.030, .encoder = s->p.steps, .flow = s->p.meas_flow, .pressure = s->p.meas_press,
                           .relay_on = 1, .late = 1 };
        dk_ctrl_tick(&s->c, &in);
        printf("  single 30 ms gap -> %s\n", dk_alarm_name(s->c.alarm));
        CHECK(s->c.alarm == DK_ALM_TIMING, "single long gap not caught");
    }
    {   /* fast start with a jammed motor: no line contact ever -> alarm within the time limit */
        sim_t *s = &S; sim_init(s, 22, 1); s->motor_stuck = 1;
        sim_start(s, 1.0, 0); sim_run(s, 20.0);
        printf("  motor jammed during fast start -> %s at run time %.2f s\n", dk_alarm_name(s->c.alarm), s->c.alarm_t);
        CHECK(s->c.alarm == DK_ALM_UNDER && s->c.alarm_t <= 10.1, "jammed fast start not detected in time");
    }
    {   /* occlusion relief with a jammed motor: back-off stops after its time limit */
        sim_t *s = &S; sim_init(s, 23, 1);
        sim_start(s, 100.0, 0); sim_run(s, 30.0);
        s->faults = DK_FAULT_OCCLUSION;
        for (int k = 0; k < 5000 && s->c.state != DK_ALARM; k++) sim_run(s, 0.001);
        s->motor_stuck = 1; sim_run(s, 5.0);       /* jams right as the back-off starts */
        printf("  relief with jammed motor -> relief_timeout=%d, motor %s\n", s->c.relief_timeout, s->c.out_enable ? "ON" : "off");
        CHECK(s->c.state == DK_ALARM && s->c.relief_timeout && !s->c.out_enable, "relief did not time out");
    }
    {   /* frozen sensor sample -> SENSOR_STALE */
        sim_t *s = &S; sim_init(s, 24, 1);
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        s->stale = 1; sim_run(s, 1.0);
        printf("  sensors frozen -> %s\n", dk_alarm_name(s->c.alarm));
        CHECK(s->c.alarm == DK_ALM_SENSOR, "stale sensors not detected");
    }
    {   /* after a 43 ms stall the queued timer pulses arrive microseconds apart: the sensor
         * sample cannot have changed between them, and that must not look like frozen sensors */
        sim_t *s = &S; sim_init(s, 26, 1);
        s->c.timing_alarm_n = 0;                  /* timing guard off, as on an emulator: the gap
                                                     itself would otherwise trip TIMING (see above) */
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        for (int k = 0; k < 43; k++) {
            double dt = k == 0 ? 43e-3 : 2e-6;
            if (k == 0) dk_plant_step(&s->p, dt, s->c.out_msps, s->c.out_enable, 0, s->c.out_clamp);
            dk_inputs_t in = { .dt = dt, .encoder = s->p.steps, .flow = s->p.meas_flow, .pressure = s->p.meas_press,
                               .bubble = s->p.bubble, .relay_on = s->c.out_enable, .sensor_stale = k > 0 };
            dk_ctrl_tick(&s->c, &in);
        }
        printf("  43 queued ticks after a 43 ms stall, timing guard off -> %s\n", s->c.state == DK_ALARM ? dk_alarm_name(s->c.alarm) : "no alarm");
        CHECK(s->c.state != DK_ALARM, "catch-up burst raised an alarm");
    }
    {   /* same, but the first sample after the gap is already stale too (whole VM stalled) */
        sim_t *s = &S; sim_init(s, 27, 1);
        s->c.timing_alarm_n = 0;
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        for (int k = 0; k < 43; k++) {
            dk_inputs_t in = { .dt = k == 0 ? 43e-3 : 2e-6, .encoder = s->p.steps, .flow = s->p.meas_flow,
                               .pressure = s->p.meas_press, .relay_on = s->c.out_enable, .sensor_stale = 1 };
            dk_ctrl_tick(&s->c, &in);
        }
        printf("  same, first sample after the stall also stale -> %s\n", s->c.state == DK_ALARM ? dk_alarm_name(s->c.alarm) : "no alarm");
        CHECK(s->c.state != DK_ALARM, "stall followed by stale burst raised an alarm");
    }
    {   /* one bubble sample right after a 6 ms gap is one observation, not 6 ms of air */
        sim_t *s = &S; sim_init(s, 28, 1);
        s->c.timing_alarm_n = 0;
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        dk_inputs_t in = { .dt = 6e-3, .encoder = s->p.steps, .flow = s->p.meas_flow, .pressure = s->p.meas_press,
                           .bubble = 1, .relay_on = s->c.out_enable };
        dk_ctrl_tick(&s->c, &in);
        printf("  single bubble sample after a 6 ms gap -> %s\n", s->c.state == DK_ALARM ? dk_alarm_name(s->c.alarm) : "no alarm");
        CHECK(s->c.state != DK_ALARM, "single bubble sample after a gap raised AIR_IN_LINE");
    }
    {   /* the watchdog process stops while infusing -> the controller stops too */
        sim_t *s = &S; sim_init(s, 29, 1);
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        dk_inputs_t in = { .dt = 1e-3, .encoder = s->p.steps, .flow = s->p.meas_flow, .pressure = s->p.meas_press,
                           .relay_on = s->c.out_enable, .supervisor_lost = 1 };
        dk_ctrl_tick(&s->c, &in);
        printf("  watchdog process lost while infusing -> %s, motor %s\n", dk_alarm_name(s->c.alarm), s->c.out_enable ? "ON" : "off");
        CHECK(s->c.alarm == DK_ALM_SUPERVISOR && !s->c.out_enable, "lost watchdog not detected");
    }
    {   /* 100 mL/h: an alarm that closes the clamp traps line pressure; reset would refuse it
         * forever, so the plunger backs off behind the closed clamp first (dk_ctrl_vent) */
        sim_t *s = &S; sim_init(s, 30, 1);
        sim_start(s, 100.0, 0); sim_run(s, 30.0);
        dk_plant_inject_air(&s->p, 30.0); sim_run(s, 1.0);
        double p_trap = s->p.meas_press - s->c.p0;
        int v = dk_ctrl_vent(&s->c); sim_run(s, 3.0);
        double p_after = s->p.meas_press - s->c.p0;
        printf("  100 mL/h %s, clamp %s: trapped %+.1f mmHg -> vent %s -> %+.1f mmHg (reset limit +50)\n",
               dk_alarm_name(s->c.alarm), s->c.out_clamp ? "closed" : "open", p_trap, v ? "refused" : "done", p_after);
        CHECK(s->c.out_clamp && v == 0 && p_after < 50.0, "trapped pressure not released by vent");
    }
    {   /* a fault inside the gain window must not leave a wrong syringe gain for the next run */
        sim_t *s = &S; sim_init(s, 31, 1);
        calib(s, 20.0, 30.0);
        double g0 = s->c.g_hat;
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        s->faults = DK_FAULT_RUNAWAY; sim_run(s, 5.0); s->faults = 0;
        printf("  gain before run %.5f, after %s %.5f\n", g0, dk_alarm_name(s->c.alarm), s->c.g_hat);
        CHECK(s->c.state == DK_ALARM && s->c.g_hat == g0, "gain learned during a fault was kept");
    }
    {   /* fast start: one high pressure sample (long tick) is not line contact */
        sim_t *s = &S; sim_init(s, 32, 1);
        sim_start(s, 10.0, 0); sim_run(s, 2.05);
        dk_inputs_t in = { .dt = 12e-3, .encoder = s->p.steps, .flow = s->p.meas_flow, .pressure = s->c.p0 + 5.0,
                           .relay_on = s->c.out_enable };
        int was = s->c.line_live; dk_ctrl_tick(&s->c, &in);
        printf("  priming, one 12 ms tick at +5 mmHg -> line %s\n", s->c.line_live ? "LIVE" : "not live");
        CHECK(!was && !s->c.line_live, "a single pressure sample ended the fast start");
    }
    {   /* fast start under stalls (run 6, scenario 04): after each long gap the 10 ms filter follows
         * one raw sample. 40 fresh samples 12 ms apart, every other one +2.5 mmHg (noise), each
         * also repeated twice as stale -> not line contact; then normal ticks finish the prime */
        sim_t *s = &S; sim_init(s, 33, 1); s->c.timing_alarm_n = 0; s->c.stale_s = 0.2;   /* emulator settings */
        sim_start(s, 10.0, 0); sim_run(s, 2.05);
        for (int k = 0; k < 120; k++) {
            dk_inputs_t in = { .dt = 12e-3, .encoder = s->p.steps, .flow = s->p.meas_flow,
                               .pressure = s->c.p0 + ((k / 3) % 2 ? 2.5 : 0.0),
                               .relay_on = s->c.out_enable, .sensor_stale = k % 3 != 0 };
            dk_ctrl_tick(&s->c, &in);
        }
        printf("  priming, 40 stalled fresh samples, every other one +2.5 mmHg (+ stale repeats) -> line %s\n", s->c.line_live ? "LIVE" : "not live");
        CHECK(!s->c.line_live, "stalled noisy samples ended the fast start");
        sim_run(s, 3.0);
        printf("  then normal ticks: line %s, prime %.1f uL (slack 15), state %s\n", s->c.line_live ? "live" : "NOT live", s->c.prime_ul, dk_state_name(s->c.state));
        CHECK(s->c.line_live && s->c.prime_ul > 12.0, "fast start did not finish after the stall");
    }
    {   /* a bolus cut short by an alarm is reported as aborted, not completed */
        sim_t *s = &S; sim_init(s, 25, 1);
        sim_start(s, 10.0, 0); sim_run(s, 30.0);
        dk_ctrl_bolus(&s->c, 1.0, 60.0); sim_run(s, 5.0);
        s->faults = DK_FAULT_OCCLUSION; sim_run(s, 10.0);
        printf("  bolus interrupted by %s -> aborted=%d, given %.1f uL of 1000\n", dk_alarm_name(s->c.alarm),
               s->c.bolus_aborted, s->c.bolus_given_ul);
        CHECK(s->c.bolus_aborted == 1, "aborted bolus not flagged");
    }
    {   /* sensitivity: a deterministic sensor zero drift that the 2 s auto-zero cannot remove */
        double ramps[] = {0.0, 0.00001, 0.0001};
        for (int k = 0; k < 3; k++) {
            sim_t *s = &S; sim_init(s, 28, 1); s->p.offset_ramp = ramps[k];
            sim_start(s, 10.0, 0); sim_run(s, 2.0 + 20.0);
            double d0 = s->p.delivered_ul, c0 = s->c.cmd_ul;
            sim_run(s, 300.0);
            double e = 100.0 * ((s->p.delivered_ul - d0) - (s->c.cmd_ul - c0)) / (s->c.cmd_ul - c0);
            printf("  10 mL/h, sensor zero drifting %.5f uL/s per s (%.3f uL/s after 300 s) -> volume error %+.3f %%\n",
                   ramps[k], ramps[k] * 322, e);
        }
    }
    {   /* occlusion at 1 mL/h: the early step/flow check needs > 2 uL of steps per second, so at
         * low rates the independent flow channel (UNDER_INFUSION) or the pressure limit catches it */
        sim_t *s = &S; sim_init(s, 29, 1);
        sim_start(s, 1.0, 0); sim_run(s, 30.0);
        double t0 = s->t; s->faults = DK_FAULT_OCCLUSION; sim_run(s, 1200.0);
        printf("  occlusion at 1 mL/h -> %s after %.0f s (early step/flow check inactive below ~7 mL/h)\n",
               dk_alarm_name(s->c.alarm), s->alarm_t - t0);
        CHECK(s->c.alarm == DK_ALM_OCCLUSION || s->c.alarm == DK_ALM_UNDER, "1 mL/h occlusion not detected within 20 min");
    }
    {   /* rate correction cap at 1 mL/h: +10 % + 0.05 uL/s */
        sim_t *s = &S; sim_init(s, 26, 1);
        sim_start(s, 1.0, 0); sim_run(s, 30.0);
        s->c.est_ul -= 50.0;          /* pretend a large deficit */
        sim_run(s, 0.002);
        double cap = 0.10 * s->c.rate_ul_s + 0.05;
        printf("  1 mL/h with a 50 uL deficit -> commanded %.3f uL/s (target %.3f, cap +%.3f = +%.0f %%)\n",
               s->c.out_rate_ul_s, s->c.rate_ul_s, cap, 100.0 * cap / s->c.rate_ul_s);
        CHECK(s->c.out_rate_ul_s <= s->c.rate_ul_s + cap + 1e-9, "rate cap exceeded");
    }
    printf(fails ? "RESULT: %d FAILED\n" : "RESULT: all tests passed\n", fails);
    return fails ? 1 : 0;
}
