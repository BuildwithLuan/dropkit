/* DropKit - simulated pump mechanics, fluid line and sensors.
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE: a numerical model used to exercise the controller. */
#ifndef DK_PLANT_H
#define DK_PLANT_H
#include <stdint.h>

typedef struct {
    /* parameters */
    double gain_true;        /* actual uL/step divided by nominal (syringe tolerance) */
    double compliance;       /* uL per mmHg (tubing + syringe plunger)   */
    double resistance;       /* mmHg per (uL/s) (catheter + vein)        */
    double flow_noise;       /* sensor noise sigma, uL/s                 */
    double flow_offset;      /* sensor zero offset, uL/s                 */
    double offset_drift;     /* offset drift, uL/s per s                 */
    double press_noise;      /* pressure sensor sigma, mmHg              */
    /* state */
    double stored_ul;        /* fluid stored in line compliance          */
    double air_left_ul;      /* air bubble still to pass                 */
    double delivered_ul;     /* ground truth: liquid out of the line     */
    double pressure;         /* mmHg                                     */
    double meas_flow;        /* last sensor flow reading, uL/s           */
    double meas_press;       /* last sensor pressure, mmHg               */
    int    bubble;           /* air-in-line detector output              */
    int64_t step_acc_milli;  /* step generator phase accumulator         */
    uint64_t steps;          /* encoder                                  */
    uint64_t rng;
} dk_plant_t;

void dk_plant_init(dk_plant_t *p, uint64_t seed);
/* Advance the physical world by dt seconds.
 * rate_msps: commanded milli-steps/s; enable: motor relay; faults: DK_FAULT_* bits. */
void dk_plant_step(dk_plant_t *p, double dt, int64_t rate_msps, int enable, uint32_t faults);
/* Call once when the air fault is (re)applied. */
void dk_plant_inject_air(dk_plant_t *p, double ul);
double dk_gauss(uint64_t *s);

#endif
