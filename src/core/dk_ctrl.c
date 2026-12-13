/* SPDX-License-Identifier: Apache-2.0 */
#include "dk_ctrl.h"
#include "dk_hw.h"
#include <math.h>
#include <string.h>

#define ZERO_TIME   2.0     /* s, auto-zero of the flow sensor before every start */
#define ZERO_MAX    0.3     /* uL/s, reject the zero if the line is not still     */
#define ZERO_GIVEUP 5.0     /* s, then the pump-off flow is a free-flow alarm     */
#define GAIN_TAU    20.0    /* s, window for syringe gain estimation               */
#define GAIN_MIN_UL 5.0     /* uL of travel before trusting the estimate           */
#define GAIN_WARMUP 2.0     /* s, skip the line-compliance transient after start   */
#define GAIN_MIN_RATE 1.0   /* uL/s (3.6 mL/h): below this the flow sensor SNR is too low;
                               keep the gain learned at higher rates (e.g. priming) */
#define FAST_TAU    1.0     /* s, window for step/flow mismatch (early occlusion)  */
#define KP          0.5     /* 1/s, volume error -> rate correction                */
#define KI          0.02

const char *dk_state_name(dk_state_t s)
{
    static const char *n[] = {"IDLE", "ZEROING", "RUNNING", "DONE", "ALARM"};
    return (unsigned)s < 5 ? n[s] : "?";
}
const char *dk_alarm_name(dk_alarm_t a)
{
    static const char *n[] = {"NONE", "OCCLUSION", "AIR_IN_LINE", "OVER_INFUSION",
                              "FREE_FLOW", "UNDER_INFUSION", "TIMING", "WATCHDOG"};
    return (unsigned)a < 8 ? n[a] : "?";
}

void dk_ctrl_init(dk_ctrl_t *c)
{
    memset(c, 0, sizeof *c);
    c->closed_loop = 1;
    c->p_occl = 300.0;
    c->timing_alarm_n = 3;
    c->g_hat = 1.0;
}

static void enter(dk_ctrl_t *c, dk_state_t s) { c->state = s; c->t_state = 0; }

static void raise_alarm(dk_ctrl_t *c, dk_alarm_t a)
{
    if (c->state == DK_ALARM) return;
    c->alarm = a; c->alarm_t = c->t_run;
    c->out_msps = 0; c->out_enable = 0;        /* safe state in the same tick */
    enter(c, DK_ALARM);
}

void dk_ctrl_start(dk_ctrl_t *c, double rate_ml_h, double vtbi_ml)
{
    if (c->state == DK_ALARM || rate_ml_h <= 0) return;
    c->rate_ul_s = rate_ml_h * 1000.0 / 3600.0;
    c->vtbi_ul = vtbi_ml * 1000.0;
    c->cmd_ul = c->est_ul = c->sens_ul = 0;
    c->t_run = 0; c->integ = 0;
    c->zero_sum = 0; c->zero_n = 0; c->zero_t = 0;
    c->win_step = c->win_sens = c->fast_step = c->fast_sens = 0;
    c->bubble_run = c->freeflow_run = c->late_run = 0;
    c->enc0 = c->enc_last;
    enter(c, DK_ZEROING);
}

void dk_ctrl_stop(dk_ctrl_t *c) { if (c->state != DK_ALARM) enter(c, DK_IDLE); }
void dk_ctrl_reset(dk_ctrl_t *c) { if (c->state == DK_ALARM) { c->alarm = DK_ALM_NONE; enter(c, DK_IDLE); } }

void dk_ctrl_tick(dk_ctrl_t *c, const dk_inputs_t *in)
{
    double dt = in->dt > 0 ? in->dt : 1e-3;
    uint64_t d_enc = in->encoder - c->enc_last;
    c->enc_last = in->encoder;
    double step_ul = (double)d_enc * DK_UL_PER_STEP_NOM;   /* nominal volume of this tick */
    double sens = in->flow - c->offset;                     /* zero-corrected flow, uL/s  */
    c->t_state += dt;

    /* ---- safety checks valid in every state ---- */
    if (c->state != DK_ALARM) {
        /* free flow: liquid moving while the pump is not driving */
        int pump_driving = (c->state == DK_RUNNING);
        if (!pump_driving && c->state != DK_ZEROING && c->t_state > 3.0 && sens > 1.5) {
            if (++c->freeflow_run > (int)(0.2 / dt)) raise_alarm(c, DK_ALM_FREEFLOW);
        } else c->freeflow_run = 0;
        /* timing: N consecutive missed deadlines (default 3) */
        c->late_run = in->late ? c->late_run + 1 : 0;
        if (c->timing_alarm_n > 0 && c->late_run >= c->timing_alarm_n && pump_driving) raise_alarm(c, DK_ALM_TIMING);
        /* watchdog cut the relay behind our back */
        if (pump_driving && c->out_enable && !in->relay_on && c->t_state > 0.01)
            raise_alarm(c, DK_ALM_WATCHDOG);
    }

    switch (c->state) {
    case DK_IDLE: case DK_DONE: case DK_ALARM:
        c->out_msps = 0; c->out_enable = 0;
        return;

    case DK_ZEROING:                       /* pump off, learn the sensor zero */
        c->out_msps = 0; c->out_enable = 0;
        c->zero_sum += in->flow * dt; c->zero_n++;   /* time-weighted: robust to irregular ticks */
        c->zero_t += dt;
        if (c->zero_t >= ZERO_TIME) {
            double m = c->zero_sum / c->zero_t;
            if (fabs(m) <= ZERO_MAX) {           /* line is still: accept the zero */
                c->offset = m;
                enter(c, DK_RUNNING);
            } else if (c->t_state > ZERO_GIVEUP) {
                raise_alarm(c, DK_ALM_FREEFLOW); /* fluid keeps moving with the pump off */
            } else {                             /* line still settling: try again */
                c->zero_sum = 0; c->zero_n = 0; c->zero_t = 0;
            }
        }
        return;

    case DK_RUNNING: break;
    }

    c->t_run += dt;
    /* ---- measurement fusion ----
     * The encoder is precise tick-to-tick but biased by the syringe's real bore.
     * The flow sensor is unbiased but noisy (sigma 0.3 uL/s per sample).
     * Long-window ratio of the two estimates the bias (g_hat). */
    double a = dt / GAIN_TAU;
    int learn = c->closed_loop && c->t_run > GAIN_WARMUP && c->rate_ul_s >= GAIN_MIN_RATE;
    if (learn) {
        c->win_step += step_ul - a * c->win_step;
        c->win_sens += sens * dt - a * c->win_sens;
        if (c->win_step > GAIN_MIN_UL) {
            double g = c->win_sens / c->win_step;
            if (g > 0.90 && g < 1.10) c->g_hat = g;      /* outside: leave it to alarms */
        }
    }
    if (!c->closed_loop) c->g_hat = 1.0;
    c->est_ul  += step_ul * c->g_hat;
    c->sens_ul += sens * dt;

    double b = dt / FAST_TAU;
    c->fast_step += step_ul - b * c->fast_step;
    c->fast_sens += sens * dt - b * c->fast_sens;

    /* ---- safety ---- */
    if (in->pressure > c->p_occl) { raise_alarm(c, DK_ALM_OCCLUSION); return; }
    /* early occlusion: steps go in, nothing comes out, before pressure builds up */
    if (c->t_run > 3.0 && c->fast_step > 2.0 && c->fast_sens < 0.25 * c->fast_step && !in->bubble) {
        raise_alarm(c, DK_ALM_OCCLUSION); return;
    }
    c->bubble_run = in->bubble ? c->bubble_run + 1 : 0;
    if (c->bubble_run * dt >= 0.005) { raise_alarm(c, DK_ALM_AIR); return; }
    double tol = 0.02 * c->cmd_ul + 5.0;
    if (c->est_ul > c->cmd_ul + tol || c->sens_ul > c->cmd_ul + 2.0 * tol) { raise_alarm(c, DK_ALM_OVER); return; }
    if (c->t_run > 30.0 && c->sens_ul < 0.5 * c->cmd_ul) { raise_alarm(c, DK_ALM_UNDER); return; }

    /* ---- dose: ideal volume integral, VTBI ---- */
    if (c->vtbi_ul > 0 && c->est_ul >= c->vtbi_ul) {
        c->out_msps = 0; c->out_enable = 0; enter(c, DK_DONE); return;
    }
    c->cmd_ul += c->rate_ul_s * dt;
    if (c->vtbi_ul > 0 && c->cmd_ul > c->vtbi_ul) c->cmd_ul = c->vtbi_ul;

    /* ---- control: PI on volume error, rate trimmed by the gain estimate ---- */
    double err = c->cmd_ul - c->est_ul;
    c->integ += err * dt;
    if (c->integ > 20) c->integ = 20; else if (c->integ < -20) c->integ = -20;
    double r = c->rate_ul_s + KP * err + KI * c->integ;
    double lim = 0.10 * c->rate_ul_s + 0.5;              /* never more than +10 % */
    if (r > c->rate_ul_s + lim) r = c->rate_ul_s + lim;
    if (r < 0) r = 0;
    c->out_rate_ul_s = r;
    c->out_msps = (int64_t)llround(r / (DK_UL_PER_STEP_NOM * c->g_hat) * 1000.0);
    c->out_enable = 1;
}
