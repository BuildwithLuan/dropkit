/* SPDX-License-Identifier: Apache-2.0 */
#include "dk_plant.h"
#include "dk_hw.h"
#include <math.h>

static uint64_t xs(uint64_t *s) { uint64_t x = *s; x ^= x << 13; x ^= x >> 7; x ^= x << 17; return *s = x; }
static double u01(uint64_t *s) { return ((xs(s) >> 11) + 0.5) * (1.0 / 9007199254740992.0); }
double dk_gauss(uint64_t *s) { return sqrt(-2.0 * log(u01(s))) * cos(6.283185307179586 * u01(s)); }

void dk_plant_init(dk_plant_t *p, uint64_t seed)
{
    *p = (dk_plant_t){0};
    p->gain_true    = 0.985;  /* syringe 1.5 % smaller than its label: a real-world tolerance */
    p->compliance   = 0.50;   /* uL/mmHg: 50 mL syringe + extension line (order of magnitude) */
    p->resistance   = 2.0;    /* mmHg/(uL/s): ~6 mmHg at 10 mL/h, ~56 mmHg at 100 mL/h */
    p->slack_max    = 15.0;   /* uL of drive slack before the plunger moves fluid */
    p->slack_ul     = p->slack_max;
    p->flow_noise   = 0.30;   /* uL/s per 1 ms sample (thermal MEMS flow sensor class) */
    p->flow_offset  = 0.04;   /* uL/s */
    p->offset_drift = 0.0002; /* random walk: +/- 0.0002 uL/s per s each tick (about 1e-4 uL/s after 300 s) */
    p->offset_ramp  = 0.0;    /* deterministic drift, off by default */
    p->press_noise  = 1.0;
    p->rng = seed ? seed : 0x9E3779B97F4A7C15ull;
}

void dk_plant_inject_air(dk_plant_t *p, double ul) { p->air_left_ul += ul; }

void dk_plant_step(dk_plant_t *p, double dt, int64_t rate_msps, int enable, uint32_t faults, int clamp)
{
    /* 1. stepper driver: phase accumulator turns a rate into whole microsteps */
    int64_t steps = 0;
    if (enable) {
        if (faults & DK_FAULT_RUNAWAY) rate_msps = 1111111; /* broken driver ignores commands: 200 mL/h */
        if (rate_msps >  DK_MOTOR_MAX_MSPS) rate_msps =  DK_MOTOR_MAX_MSPS;
        if (rate_msps < -DK_MOTOR_MAX_MSPS) rate_msps = -DK_MOTOR_MAX_MSPS;
        p->step_acc += (double)rate_msps * dt / 1000.0;   /* fractional steps carry over */
        steps = (int64_t)p->step_acc;                 /* truncates toward zero for both signs */
        p->step_acc -= (double)steps;
    } else {
        p->step_acc = 0;
    }
    p->steps += steps;

    /* 2. plunger: slack first, then fluid */
    double v = (double)steps * DK_UL_PER_STEP_NOM * p->gain_true;
    if (v > 0) {
        double take = v < p->slack_ul ? v : p->slack_ul;
        p->slack_ul -= take; v -= take;
        p->stored_ul += v;
    } else if (v < 0) {                     /* retraction: relieve stored volume, then open slack */
        double back = -v;
        double rel = back < p->stored_ul ? back : (p->stored_ul > 0 ? p->stored_ul : 0);
        p->stored_ul -= rel; back -= rel;
        p->slack_ul += back;
        if (p->slack_ul > p->slack_max) p->slack_ul = p->slack_max;
    }

    /* 3. fluid line: compliant line drained through a resistance */
    p->pressure = p->stored_ul / p->compliance;
    double r = (faults & DK_FAULT_OCCLUSION) ? p->resistance * 2000.0 : p->resistance;
    double out = clamp ? 0.0 : (p->pressure / r) * dt;
    if (out > p->stored_ul) out = p->stored_ul;
    if (out < 0) out = 0;
    p->stored_ul -= out;

    double liquid = out;
    p->bubble = 0;
    if (p->air_left_ul > 0) {             /* air passes the sensor instead of liquid */
        double a = out < p->air_left_ul ? out : p->air_left_ul;
        p->air_left_ul -= a; liquid -= a; p->bubble = 1;
    }
    if ((faults & DK_FAULT_FREEFLOW) && !clamp) liquid += 5.0 * dt;  /* siphon: 18 mL/h uncontrolled */
    p->delivered_ul += liquid;

    /* 4. sensors */
    p->flow_offset += p->offset_drift * dt * (dk_gauss(&p->rng) > 0 ? 1 : -1) + p->offset_ramp * dt;
    double f = liquid / dt;
    if (p->bubble) f = 0.0;               /* thermal sensor sees air: no liquid signal */
    f += p->flow_offset + p->flow_noise * dk_gauss(&p->rng);
    p->meas_flow  = floor(f * 100.0 + 0.5) / 100.0;          /* 0.01 uL/s quantization */
    p->meas_press = p->pressure + p->press_noise * dk_gauss(&p->rng);
}
