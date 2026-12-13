/* DropKit - dose controller, sensor fusion and safety supervisor.
 * Pure C, no OS calls: the same code runs on QNX and in host unit tests.
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef DK_CTRL_H
#define DK_CTRL_H
#include <stdint.h>

typedef enum { DK_IDLE, DK_ZEROING, DK_RUNNING, DK_DONE, DK_ALARM } dk_state_t;
typedef enum {
    DK_ALM_NONE, DK_ALM_OCCLUSION, DK_ALM_AIR, DK_ALM_OVER, DK_ALM_FREEFLOW,
    DK_ALM_UNDER, DK_ALM_TIMING, DK_ALM_WATCHDOG, DK_ALM_SENSOR, DK_ALM_SUPERVISOR
} dk_alarm_t;

typedef struct {               /* what the controller can sense in one tick */
    double   dt;               /* seconds since previous tick (measured)    */
    int64_t  encoder;          /* motor encoder, absolute (signed)           */
    double   flow;             /* flow sensor, uL/s                          */
    double   pressure;         /* mmHg                                       */
    int      bubble;
    int      relay_on;         /* motor relay read-back (watchdog may cut it)*/
    int      late;             /* this tick missed its deadline              */
    int      sensor_stale;     /* sensor sample did not refresh (hardware/sim stopped) */
    int      supervisor_lost;  /* the independent watchdog stopped running       */
} dk_inputs_t;

typedef struct {
    /* settings */
    double rate_ul_s;          /* programmed basal rate */
    double vtbi_ul;            /* volume to be infused (0 = unlimited) */
    int    closed_loop;        /* fuse flow sensor to correct syringe error */
    int    fast_start;         /* take up drive slack quickly until the line pressurises */
    int    relief;             /* back the plunger off on occlusion (post-occlusion bolus reduction) */
    int    clamp_on_alarm;     /* close the line clamp on uncommanded-flow alarms */
    double p_occl;             /* mmHg occlusion limit */
    double compliance_nom;     /* uL/mmHg, known for the loaded syringe/set (relief volume) */
    int    timing_alarm_n;     /* consecutive late ticks that trip TIMING (0 = off) */
    double period_s;           /* nominal control period (1 ms); one interval > 10 periods also trips TIMING */
    /* state */
    dk_state_t state;
    dk_alarm_t alarm;
    double   t_run;            /* s in RUNNING */
    double   t_state;
    int64_t  enc_last;
    double   zero_sum, zero_sum2, zero_t, p_sum, p_sum2; long zero_n; int zero_retries; double offset, p0;
    double   p_filt;           /* low-pass pressure (50 ms) */
    double   p_gain_prev;      /* p_filt at the previous running tick (gain estimator) */
    double   p_fast;           /* low-pass pressure (10 ms), line-contact detection */
    int      line_live;        /* fluid is moving / line pressurised */
    double   prime_ul;         /* volume pushed during fast start */
    double   live_t;           /* t_run when the line became live */
    double   cmd_ul;           /* ideal programmed volume so far (basal + bolus) */
    double   est_ul;           /* fused estimate of delivered volume */
    double   sens_ul;          /* flow-sensor-only integrated volume (independent channel) */
    double   sens_live_ul, cmd_live_ul;
    double   g_hat;            /* estimated real/nominal syringe gain */
    double   g_start;          /* g_hat when this run started: restored on an alarm (a fault corrupts the window) */
    double   live_hold_t;      /* s the 10 ms pressure filter has stayed above the line-contact level */
    int      live_hold_n;      /* ... and for this many consecutive fresh sensor samples */
    double   win_step, win_sens;
    double   fast_step, fast_sens;
    double   integ;
    double   bubble_t, freeflow_t; /* s the condition has held (measured dt, not tick count) */
    int      late_run, stale_run;
    double   stale_t;          /* time without a fresh sensor sample */
    double   stale_s;          /* SENSOR_STALE after this long (s, default 0.02) */
    int      bolus_aborted;    /* a bolus was cut short by an alarm or a stop */
    double   bolus_left_ul, bolus_rate_ul_s, bolus_given_ul;
    double   relief_left_ul;
    int      relief_timeout;   /* back-off did not complete in time (no encoder progress) */
    double   out_rate_ul_s;
    int64_t  out_msps;
    int      out_enable;
    int      out_clamp;
    double   alarm_t;          /* t_run when the alarm latched */
} dk_ctrl_t;

void dk_ctrl_init(dk_ctrl_t *c);
void dk_ctrl_start(dk_ctrl_t *c, double rate_ml_h, double vtbi_ml);
void dk_ctrl_stop(dk_ctrl_t *c);
void dk_ctrl_reset(dk_ctrl_t *c);
int  dk_ctrl_vent(dk_ctrl_t *c);   /* ALARM with the clamp closed: back the plunger off to release trapped pressure; 0 = started */
int  dk_ctrl_bolus(dk_ctrl_t *c, double ml, double rate_ml_h);   /* 0 ok */
/* One control period. Writes c->out_msps / out_enable / out_clamp. */
void dk_ctrl_tick(dk_ctrl_t *c, const dk_inputs_t *in);
const char *dk_state_name(dk_state_t s);
const char *dk_alarm_name(dk_alarm_t a);
#endif
