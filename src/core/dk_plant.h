/* DropKit - simulated pump mechanics, fluid line and sensors.
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE: a numerical model used to exercise the controller. */
#ifndef DK_PLANT_H
#define DK_PLANT_H
#include <stdint.h>

#define DK_MOTOR_MAX_MSPS 6666667   /* 1200 mL/h at 0.05 uL/step, in milli-steps/s */

typedef struct {
    /* parameters */
    double gain_true;        /* actual uL/step divided by nominal (syringe tolerance) */
    double compliance;       /* uL per mmHg (syringe plunger + tubing)    */
    double resistance;       /* mmHg per (uL/s) (catheter + vein)         */
    double slack_max;        /* uL of mechanical slack (lead-screw backlash, plunger stiction) */
    double flow_noise;       /* sensor noise sigma, uL/s                  */
    double flow_offset;      /* sensor zero offset, uL/s                  */
    double offset_drift;     /* random-walk step of the offset per tick, x dt (uL/s per s): small, zero-mean */
    double offset_ramp;      /* deterministic offset drift, uL/s per s (0 by default; sensitivity test) */
    double press_noise;      /* pressure sensor sigma, mmHg               */
    /* state */
    double slack_ul;         /* slack still to take up before fluid moves */
    double stored_ul;        /* fluid stored in line compliance           */
    double air_left_ul;      /* air bubble still to pass                  */
    double delivered_ul;     /* ground truth: liquid out of the line      */
    double pressure;         /* mmHg                                      */
    double meas_flow;        /* last sensor flow reading, uL/s            */
    double meas_press;       /* last sensor pressure, mmHg                */
    int    bubble;           /* air-in-line detector output               */
    double  step_acc;        /* step generator phase accumulator (steps)  */
    int64_t steps;           /* encoder (signed: retraction counts down)  */
    uint64_t rng;
} dk_plant_t;

void dk_plant_init(dk_plant_t *p, uint64_t seed);
/* Advance the physical world by dt seconds.
 * rate_msps: commanded milli-steps/s (negative = retract); enable: motor relay;
 * faults: DK_FAULT_* bits; clamp: line clamp closed (no flow at all). */
void dk_plant_step(dk_plant_t *p, double dt, int64_t rate_msps, int enable, uint32_t faults, int clamp);
void dk_plant_inject_air(dk_plant_t *p, double ul);
double dk_gauss(uint64_t *s);

#endif
