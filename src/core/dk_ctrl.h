/* DropKit - dose controller, sensor fusion and safety supervisor.
 * Pure C, no OS calls: the same code runs on QNX and in host unit tests.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef DK_CTRL_H
#define DK_CTRL_H
#include <stdint.h>

typedef enum { DK_IDLE, DK_ZEROING, DK_RUNNING, DK_DONE, DK_ALARM } dk_state_t;
typedef enum {
    DK_ALM_NONE, DK_ALM_OCCLUSION, DK_ALM_AIR, DK_ALM_OVER, DK_ALM_FREEFLOW,
    DK_ALM_UNDER, DK_ALM_TIMING, DK_ALM_WATCHDOG
} dk_alarm_t;

typedef struct {               /* what the controller can sense in one tick */
    double   dt;               /* seconds since previous tick (measured)    */
    uint64_t encoder;          /* motor encoder, absolute                    */
    double   flow;             /* flow sensor, uL/s                          */
    double   pressure;         /* mmHg                                       */
    int      bubble;
    int      relay_on;         /* motor relay read-back (watchdog may cut it)*/
    int      late;             /* this tick missed its deadline              */
} dk_inputs_t;

typedef struct {
    /* settings */
    double rate_ul_s;          /* programmed rate */
    double vtbi_ul;            /* volume to be infused (0 = unlimited) */
    int    closed_loop;        /* 1: fuse flow sensor to correct syringe error */
    double p_occl;             /* mmHg occlusion limit */
    int    timing_alarm_n;     /* consecutive late ticks that trip TIMING (0 = off) */
    /* state */
    dk_state_t state;
    dk_alarm_t alarm;
    double   t_run;            /* s in RUNNING */
    double   t_state;
    uint64_t enc0, enc_last;
    double   zero_sum, zero_t; long zero_n; double offset;
    double   cmd_ul;           /* ideal programmed volume so far */
    double   est_ul;           /* fused estimate of delivered volume */
    double   sens_ul;          /* flow-sensor-only integrated volume (independent channel) */
    double   g_hat;            /* estimated real/nominal syringe gain */
    double   win_step, win_sens; /* exponentially weighted volumes for g_hat */
    double   fast_step, fast_sens; /* 1 s windows for mismatch detection */
    double   integ;
    int      bubble_run, freeflow_run, late_run;
    double   out_rate_ul_s;
    int64_t  out_msps;
    int      out_enable;
    double   alarm_t;          /* t_run when the alarm latched */
} dk_ctrl_t;

void dk_ctrl_init(dk_ctrl_t *c);
void dk_ctrl_start(dk_ctrl_t *c, double rate_ml_h, double vtbi_ml);
void dk_ctrl_stop(dk_ctrl_t *c);
void dk_ctrl_reset(dk_ctrl_t *c);
/* One control period. Writes c->out_msps / c->out_enable. */
void dk_ctrl_tick(dk_ctrl_t *c, const dk_inputs_t *in);
const char *dk_state_name(dk_state_t s);
const char *dk_alarm_name(dk_alarm_t a);
#endif
