/* Deterministic closed-loop tests of the DropKit controller against the
 * simulated plant (no OS timing involved). Runs on host and on QNX.
 * SPDX-License-Identifier: Apache-2.0 */
#include "dk_ctrl.h"
#include "dk_plant.h"
#include "dk_hw.h"
#include <math.h>
#include <stdio.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { dk_ctrl_t c; dk_plant_t p; double t, truth0; } sim_t;

static void sim_init(sim_t *s, uint64_t seed, int closed)
{
    dk_ctrl_init(&s->c); s->c.closed_loop = closed;
    dk_plant_init(&s->p, seed);
    s->t = 0; s->truth0 = 0;
}

/* run for `secs`; inject `faults` from `fault_at`; returns time of first alarm or -1 */
static double sim_run(sim_t *s, double secs, uint32_t faults, double fault_at)
{
    const double dt = 1e-3; double alarm_t = -1; int air_done = 0;
    for (double end = s->t + secs; s->t < end; s->t += dt) {
        uint32_t f = (fault_at >= 0 && s->t >= fault_at) ? faults : 0;
        if ((f & DK_FAULT_AIR) && !air_done) { dk_plant_inject_air(&s->p, 30.0); air_done = 1; }
        dk_plant_step(&s->p, dt, s->c.out_msps, s->c.out_enable, f & ~DK_FAULT_AIR);
        dk_inputs_t in = { dt, s->p.steps, s->p.meas_flow, s->p.meas_press, s->p.bubble, s->c.out_enable, 0 };
        dk_ctrl_tick(&s->c, &in);
        if (s->c.state == DK_ALARM && alarm_t < 0) alarm_t = s->t;
    }
    return alarm_t;
}

static double accuracy(int closed, double rate, double secs, uint64_t seed)
{
    sim_t s; sim_init(&s, seed, closed);
    if (closed && rate < 3.6) {              /* low rate: learn the syringe at priming rate first */
        dk_ctrl_start(&s.c, 20.0, 0); sim_run(&s, 30.0, 0, -1); dk_ctrl_stop(&s.c); sim_run(&s, 3.0, 0, -1);
    }
    dk_ctrl_start(&s.c, rate, 0);
    sim_run(&s, 2.0, 0, -1);                 /* zeroing */
    double c0 = s.c.cmd_ul;
    sim_run(&s, 20.0, 0, -1);                /* settle: gain estimator converges */
    double t0 = s.p.delivered_ul, c1 = s.c.cmd_ul;
    sim_run(&s, secs, 0, -1);
    (void)c0;
    double delivered = s.p.delivered_ul - t0, programmed = s.c.cmd_ul - c1;
    CHECK(s.c.state == DK_RUNNING, "unexpected alarm %s at rate %.1f", dk_alarm_name(s.c.alarm), rate);
    return 100.0 * (delivered - programmed) / programmed;
}

int main(void)
{
    printf("DropKit core tests (simulated pump - not a medical device)\n");

    printf("[accuracy] steady-state volume error over 120 s after 20 s settling\n");
    double rates[] = {1.0, 10.0, 100.0};
    for (unsigned i = 0; i < 3; i++) {
        double eo = accuracy(0, rates[i], 120, 7 + i), ec = accuracy(1, rates[i], 120, 7 + i);
        printf("  %6.1f mL/h  open loop %+7.3f %%   closed loop %+7.3f %%\n", rates[i], eo, ec);
        CHECK(fabs(eo + 1.5) < 0.3, "open loop should show the -1.5 %% syringe error");
        CHECK(fabs(ec) < 0.3, "closed loop error too large");
    }

    struct { const char *name; uint32_t f; dk_alarm_t want; double max_s; } fc[] = {
        {"occlusion", DK_FAULT_OCCLUSION, DK_ALM_OCCLUSION, 5.0},
        {"air",       DK_FAULT_AIR,       DK_ALM_AIR,       0.5},
        {"runaway",   DK_FAULT_RUNAWAY,   DK_ALM_OVER,      1.0},
    };
    printf("[safety] fault injected at 30 s, 10 mL/h\n");
    for (unsigned i = 0; i < 3; i++) {
        sim_t s; sim_init(&s, 99 + i, 1);
        dk_ctrl_start(&s.c, 10.0, 0);
        double at = sim_run(&s, 90.0, fc[i].f, 30.0);
        double lat = at - 30.0;
        printf("  %-10s -> %-14s after %.3f s, motor %s\n", fc[i].name, dk_alarm_name(s.c.alarm), lat,
               s.c.out_enable ? "ON" : "off");
        CHECK(s.c.alarm == fc[i].want, "%s: wrong alarm", fc[i].name);
        CHECK(at >= 30.0 && lat <= fc[i].max_s, "%s: latency %.3f s", fc[i].name, lat);
        CHECK(!s.c.out_enable && s.c.out_msps == 0, "%s: motor not stopped", fc[i].name);
    }
    {   /* free flow while the pump is idle */
        sim_t s; sim_init(&s, 5, 1);
        double at = sim_run(&s, 20.0, DK_FAULT_FREEFLOW, 10.0);
        printf("  %-10s -> %-14s after %.3f s (pump idle)\n", "freeflow", dk_alarm_name(s.c.alarm), at - 10.0);
        CHECK(s.c.alarm == DK_ALM_FREEFLOW && at - 10.0 < 1.0, "freeflow not detected");
    }
    {   /* VTBI completes with no false alarm, and stays quiet afterwards */
        sim_t s; sim_init(&s, 11, 1);
        dk_ctrl_start(&s.c, 100.0, 1.0);      /* 1 mL at 100 mL/h = 36 s */
        sim_run(&s, 60.0, 0, -1);
        double err = 100.0 * (s.p.delivered_ul - 1000.0) / 1000.0;
        printf("[vtbi] 1.000 mL at 100 mL/h -> state %s, delivered %.2f uL (%+.2f %%)\n",
               dk_state_name(s.c.state), s.p.delivered_ul, err);
        CHECK(s.c.state == DK_DONE, "VTBI not completed (%s %s)", dk_state_name(s.c.state), dk_alarm_name(s.c.alarm));
        CHECK(fabs(err) < 1.0, "VTBI volume error");
    }
    printf(fails ? "RESULT: %d FAILED\n" : "RESULT: all tests passed\n", fails);
    return fails ? 1 : 0;
}
