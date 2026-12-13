/* SPDX-License-Identifier: Apache-2.0 */
#include "dk_ctrl.h"
#include "dk_hw.h"
#include <math.h>
#include <string.h>

#define ZERO_TIME   2.0     /* s, auto-zero of the flow sensor before every start  */
#define ZERO_MAX    0.3     /* uL/s, reject the zero if the line is not still      */
#define ZERO_GIVEUP 5.0     /* s, then the pump-off flow is a free-flow alarm      */
#define ZERO_STILL  0.05    /* uL/s, max difference of the two 1 s half means      */
#define ZERO_STILL_P 0.5    /* mmHg, same for pressure (line still relaxing)       */
#define ZERO_TIMEOUT 20.0   /* s, the line never settles: treat as uncontrolled flow */
#define GAIN_TAU    20.0    /* s, window for syringe gain estimation               */
#define GAIN_MIN_UL 5.0     /* uL of travel before trusting the estimate           */
#define GAIN_WARMUP 3.0     /* s after the line is live: skip the compliance transient */
#define GAIN_LO     0.95    /* plausible syringe gain range: a fault outside it is not learned */
#define GAIN_HI     1.05
#define LIVE_HOLD   0.003   /* s the filtered pressure must stay above LIVE_DP ... */
#define LIVE_HOLD_N 5      /* ... over this many consecutive fresh samples: after a stall the
                               10 ms filter follows single raw samples (sd 1 mmHg), and a repeated
                               stale sample is not new evidence */
#define GAIN_MIN_RATE 2.77  /* uL/s (10 mL/h): below this the flow sensor zero error
                               (about 0.01 uL/s after a 2 s zero) biases the gain by
                               more than 0.3 %; keep the gain learned at a higher rate
                               (calibration prime) instead */
#define FAST_TAU    1.0     /* s, window for step/flow mismatch (early occlusion)  */
#define LIVE_DP     1.5     /* mmHg above the zero-time pressure = line pressurised (10 ms filter) */
#define LIVE_SENS_UL 2.0    /* uL seen by the flow sensor = fluid is moving (low rates) */
#define PRIME_RATE  16.7    /* uL/s (60 mL/h) fast start: slack is gone in ~1 s and the
                               overshoot past line contact stays below ~1 uL          */
#define PRIME_MAX   60.0    /* uL: no pressure after this much travel -> no flow   */
#define PRIME_TIME_MAX 10.0 /* s: fast start never reached the line (motor not moving) */
#define RELIEF_TIME_MAX 2.0 /* s: back-off must finish, else stop the motor anyway */
#define SENSOR_STALE_N 20   /* consecutive ticks without a fresh sensor sample ...   */
/* ... that also span c->stale_s (default 20 ms): queued timer pulses after a stall arrive
 * microseconds apart and are not "frozen" */
#define CAP_FRAC    0.10    /* rate correction cap: +10 % of the target ...        */
#define CAP_ABS     0.05    /* ... plus 0.05 uL/s (0.18 mL/h) so very low rates can still correct */
#define RELIEF_RATE 166.7   /* uL/s (600 mL/h) plunger back-off                    */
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
                              "FREE_FLOW", "UNDER_INFUSION", "TIMING", "WATCHDOG", "SENSOR_STALE",
                              "WATCHDOG_LOST"};
    return (unsigned)a < 10 ? n[a] : "?";
}

void dk_ctrl_init(dk_ctrl_t *c)
{
    memset(c, 0, sizeof *c);
    c->closed_loop = 1;
    c->fast_start = 1;
    c->relief = 1;
    c->clamp_on_alarm = 1;
    c->p_occl = 300.0;
    c->compliance_nom = 0.5;
    c->timing_alarm_n = 3;
    c->period_s = 1e-3; c->stale_s = 0.02;
    c->g_hat = 1.0;
}

static void enter(dk_ctrl_t *c, dk_state_t s) { c->state = s; c->t_state = 0; }

static void raise_alarm(dk_ctrl_t *c, dk_alarm_t a)
{
    if (c->state == DK_ALARM) return;
    c->alarm = a; c->alarm_t = c->t_run;
    c->g_hat = c->g_start;                      /* the fault stretch is in the gain window: discard it */
    c->out_msps = 0; c->out_enable = 0;         /* safe state in the same tick */
    if (c->bolus_left_ul > 0) c->bolus_aborted = 1;
    c->bolus_left_ul = 0;
    if (c->clamp_on_alarm && (a == DK_ALM_FREEFLOW || a == DK_ALM_OVER || a == DK_ALM_AIR ||
                              a == DK_ALM_WATCHDOG))   /* the watchdog closed it already; keep it closed */
        c->out_clamp = 1;                       /* stop flow that the motor cannot stop */
    if (a == DK_ALM_OCCLUSION && c->relief) {
        double dp = c->p_filt - c->p0;
        c->relief_left_ul = dp > 0 ? dp * c->compliance_nom : 0;   /* volume stored in the line */
    }
    enter(c, DK_ALARM);
}

void dk_ctrl_start(dk_ctrl_t *c, double rate_ml_h, double vtbi_ml)
{
    if (c->state == DK_ALARM || rate_ml_h <= 0) return;
    c->rate_ul_s = rate_ml_h * 1000.0 / 3600.0;
    c->vtbi_ul = vtbi_ml * 1000.0;
    c->cmd_ul = c->est_ul = c->sens_ul = c->sens_live_ul = c->cmd_live_ul = 0;
    c->t_run = 0; c->integ = 0; c->prime_ul = 0; c->live_t = 0;
    c->zero_sum = c->zero_t = c->p_sum = c->zero_sum2 = c->p_sum2 = 0; c->zero_n = 0; c->zero_retries = 0;
    c->win_step = c->win_sens = c->fast_step = c->fast_sens = 0;
    c->bubble_t = c->freeflow_t = 0; c->late_run = c->stale_run = 0; c->stale_t = 0;
    c->bolus_left_ul = c->bolus_given_ul = 0; c->bolus_aborted = 0;
    c->line_live = 0; c->live_hold_t = 0; c->live_hold_n = 0;
    c->g_start = c->g_hat;
    enter(c, DK_ZEROING);
}

void dk_ctrl_stop(dk_ctrl_t *c)
{
    if (c->state != DK_ALARM) {
        if (c->bolus_left_ul > 0) c->bolus_aborted = 1;
        c->bolus_left_ul = 0; enter(c, DK_IDLE);
    }
}
void dk_ctrl_reset(dk_ctrl_t *c)
{
    if (c->state == DK_ALARM) {
        c->alarm = DK_ALM_NONE; c->out_clamp = 0; c->relief_left_ul = 0; c->relief_timeout = 0; enter(c, DK_IDLE);
    }
}

int dk_ctrl_vent(dk_ctrl_t *c)
{
    if (c->state != DK_ALARM || !c->relief || !c->out_clamp || c->relief_left_ul > 0) return -1;
    double dp = c->p_filt - c->p0;
    if (dp <= 0) return -1;
    c->relief_left_ul = dp * c->compliance_nom;     /* volume stored between plunger and clamp */
    c->relief_timeout = 0; c->t_state = 0;
    return 0;
}

int dk_ctrl_bolus(dk_ctrl_t *c, double ml, double rate_ml_h)
{
    if (c->state != DK_RUNNING || ml <= 0 || rate_ml_h <= 0 || c->bolus_left_ul > 0) return -1;
    c->bolus_left_ul = ml * 1000.0;
    c->bolus_rate_ul_s = rate_ml_h * 1000.0 / 3600.0;
    c->bolus_given_ul = 0; c->bolus_aborted = 0;
    return 0;
}

void dk_ctrl_tick(dk_ctrl_t *c, const dk_inputs_t *in)
{
    double dt = in->dt > 0 ? in->dt : 1e-3;
    int64_t d_enc = in->encoder - c->enc_last;
    c->enc_last = in->encoder;
    double step_ul = (double)d_enc * DK_UL_PER_STEP_NOM;   /* nominal volume of this tick */
    double sens = in->flow - c->offset;                     /* zero-corrected flow, uL/s  */
    double a_p = dt / 0.05;                                 /* 50 ms pressure filter      */
    c->p_filt += (a_p > 1 ? 1 : a_p) * (in->pressure - c->p_filt);
    double a_f = dt / 0.01;                                 /* 10 ms filter: line contact  */
    c->p_fast += (a_f > 1 ? 1 : a_f) * (in->pressure - c->p_fast);
    c->t_state += dt;
    /* time credited to a condition seen in one sample: at most two periods. One sample after a
     * long gap is one observation, not proof that the condition lasted the whole gap. */
    double dt_obs = dt < 2.0 * c->period_s ? dt : 2.0 * c->period_s;

    /* ---- safety checks valid in every state ---- */
    if (c->state != DK_ALARM) {
        int pump_driving = (c->state == DK_RUNNING);
        if (!pump_driving && c->state != DK_ZEROING && c->t_state > 3.0 && sens > 1.5) {
            c->freeflow_t += dt_obs;
            if (c->freeflow_t > 0.2) raise_alarm(c, DK_ALM_FREEFLOW);
        } else c->freeflow_t = 0;
        /* the relay read-back first: if the watchdog has already cut the motor, that is the alarm */
        if (pump_driving && c->out_enable && !in->relay_on && c->t_state > 0.01)
            raise_alarm(c, DK_ALM_WATCHDOG);
        c->late_run = in->late ? c->late_run + 1 : 0;
        /* several late ticks in a row, or one single long gap (queued timer pulses arrive
         * back to back after a stall, so a long gap alone does not make a run) */
        if (c->timing_alarm_n > 0 && pump_driving &&
            (c->late_run >= c->timing_alarm_n || in->dt > 10.0 * c->period_s)) raise_alarm(c, DK_ALM_TIMING);
        if (in->sensor_stale) { c->stale_run++; c->stale_t += dt_obs; } else { c->stale_run = 0; c->stale_t = 0; }
        if (pump_driving && c->stale_run >= SENSOR_STALE_N && c->stale_t >= c->stale_s)
            raise_alarm(c, DK_ALM_SENSOR);
        if (pump_driving && in->supervisor_lost) raise_alarm(c, DK_ALM_SUPERVISOR);
    }

    switch (c->state) {
    case DK_ALARM:
        if (c->relief_left_ul > 0 && c->t_state > RELIEF_TIME_MAX) {
            c->relief_left_ul = 0; c->relief_timeout = 1;    /* no progress: stop the motor anyway */
        }
        if (c->relief_left_ul > 0) {     /* back the plunger off, then stop */
            if (step_ul < 0) c->relief_left_ul += step_ul;
            else if (step_ul > 0 && c->t_state > 0.005) {      /* motor moving forward (runaway): stop now */
                c->relief_left_ul = 0; c->relief_timeout = 1; c->out_msps = 0; c->out_enable = 0;
                return;
            }
            c->out_enable = 1;
            c->out_msps = c->relief_left_ul > 0 ? -(int64_t)llround(RELIEF_RATE / DK_UL_PER_STEP_NOM * 1000.0) : 0;
            if (c->relief_left_ul <= 0) { c->relief_left_ul = 0; c->out_enable = 0; }
        } else { c->relief_left_ul = 0; c->out_msps = 0; c->out_enable = 0; }
        return;
    case DK_IDLE: case DK_DONE:
        c->out_msps = 0; c->out_enable = 0;
        return;
    case DK_ZEROING:                       /* pump off, learn the sensor zero and line pressure */
        c->out_msps = 0; c->out_enable = 0;
        if (c->zero_t < ZERO_TIME / 2) { c->zero_sum += in->flow * dt; c->p_sum += in->pressure * dt; }
        else { c->zero_sum2 += in->flow * dt; c->p_sum2 += in->pressure * dt; }
        c->zero_n++;
        c->zero_t += dt;
        if (c->zero_t >= ZERO_TIME) {
            double h = c->zero_t / 2, m1 = c->zero_sum / h, m2 = c->zero_sum2 / h;
            double p1 = c->p_sum / h, p2 = c->p_sum2 / h, m = (m1 + m2) / 2;
            /* a still line: small mean AND the two halves agree (a draining line decays) */
            int still = fabs(m2 - m1) <= ZERO_STILL && fabs(p2 - p1) <= ZERO_STILL_P;
            if (fabs(m) <= ZERO_MAX && still) {
                c->offset = m; c->p0 = (p1 + p2) / 2;
                enter(c, DK_RUNNING);
            } else if ((fabs(m) > ZERO_MAX && c->t_state > ZERO_GIVEUP) || c->t_state > ZERO_TIMEOUT) {
                raise_alarm(c, DK_ALM_FREEFLOW);
            } else { c->zero_sum = c->p_sum = c->zero_sum2 = c->p_sum2 = c->zero_t = 0; c->zero_n = 0; c->zero_retries++; }
        }
        return;
    case DK_RUNNING: break;
    }

    c->t_run += dt;
    c->sens_ul += sens * dt;

    /* ---- line establishment: drive slack is taken up before fluid moves ---- */
    if (!c->line_live) {
        if (!in->sensor_stale) {
            /* the raw sample too: the filter carries one high sample over several ticks */
            if (c->p_fast > c->p0 + LIVE_DP && in->pressure > c->p0 + LIVE_DP) { c->live_hold_t += dt_obs; c->live_hold_n++; }
            else { c->live_hold_t = 0; c->live_hold_n = 0; }
        }
        if ((c->live_hold_t >= LIVE_HOLD && c->live_hold_n >= LIVE_HOLD_N) || c->sens_ul > LIVE_SENS_UL) {
            c->line_live = 1; c->live_t = c->t_run;
            c->sens_live_ul = c->sens_ul; c->cmd_live_ul = c->cmd_ul;
            if (c->fast_start) {
                /* dose clock starts now; the fluid already pushed into the line (stored in its
                 * compliance, plus what the 10 ms pressure filter has not shown yet) will still
                 * reach the patient, so it counts as delivered */
                double dp = c->p_fast - c->p0;
                c->est_ul = (dp > 0 ? dp * c->compliance_nom : 0) + PRIME_RATE * 0.01;
                c->cmd_ul = 0; c->cmd_live_ul = 0; c->integ = 0;
            }
        } else if (c->fast_start) {
            c->prime_ul += step_ul;
            /* the supervision below also applies while priming */
            if (in->pressure > c->p_occl && c->p_filt > c->p_occl) { raise_alarm(c, DK_ALM_OCCLUSION); return; }
            c->bubble_t = in->bubble ? c->bubble_t + dt_obs : 0;
            if (c->bubble_t >= 0.005) { raise_alarm(c, DK_ALM_AIR); return; }
            if (c->sens_ul > LIVE_SENS_UL + 10.0) { raise_alarm(c, DK_ALM_OVER); return; }
            if (c->prime_ul > PRIME_MAX || c->t_run > PRIME_TIME_MAX) { raise_alarm(c, DK_ALM_UNDER); return; }
            c->out_rate_ul_s = PRIME_RATE;
            c->out_msps = (int64_t)llround(PRIME_RATE / DK_UL_PER_STEP_NOM * 1000.0);
            c->out_enable = 1;
            return;                         /* dose clock starts when the line is live */
        } else if (c->est_ul > PRIME_MAX + 10.0 && c->cmd_ul > PRIME_MAX) {
            raise_alarm(c, DK_ALM_UNDER); return;
        }
    }

    /* ---- measurement fusion ---- */
    double a = dt / GAIN_TAU;
    int learn = c->closed_loop && c->line_live && (c->t_run - c->live_t) > GAIN_WARMUP
                && c->rate_ul_s >= GAIN_MIN_RATE && c->bolus_left_ul <= 0;
    if (learn) {
        c->win_step += step_ul - a * c->win_step;
        /* outflow + growth of the volume stored in the line = what the plunger displaced */
        double dstore = c->compliance_nom * (c->p_filt - c->p_gain_prev);
        c->win_sens += sens * dt + dstore - a * c->win_sens;
        if (c->win_step > GAIN_MIN_UL) {
            double g = c->win_sens / c->win_step;
            if (g > GAIN_LO && g < GAIN_HI) c->g_hat = g;
        }
    }
    c->p_gain_prev = c->p_filt;
    if (!c->closed_loop) c->g_hat = 1.0;
    c->est_ul += step_ul * c->g_hat;

    double b = dt / FAST_TAU;
    c->fast_step += step_ul - b * c->fast_step;
    c->fast_sens += sens * dt - b * c->fast_sens;

    /* ---- safety ---- */
    if (in->pressure > c->p_occl && c->p_filt > c->p_occl) { raise_alarm(c, DK_ALM_OCCLUSION); return; }
    if (c->line_live && (c->t_run - c->live_t) > 3.0 && c->fast_step > 2.0
        && c->fast_sens < 0.25 * c->fast_step && !in->bubble) {
        raise_alarm(c, DK_ALM_OCCLUSION); return;          /* steps in, nothing out */
    }
    c->bubble_t = in->bubble ? c->bubble_t + dt_obs : 0;
    if (c->bubble_t >= 0.005) { raise_alarm(c, DK_ALM_AIR); return; }
    double tol = 0.02 * c->cmd_ul + 5.0;
    if (c->est_ul > c->cmd_ul + tol + (c->line_live ? 0 : 20.0) ||
        (c->sens_ul - c->sens_live_ul) > (c->cmd_ul - c->cmd_live_ul) + 2.0 * tol) { raise_alarm(c, DK_ALM_OVER); return; }
    if (c->line_live && (c->t_run - c->live_t) > 30.0 &&
        (c->sens_ul - c->sens_live_ul) < 0.5 * (c->cmd_ul - c->cmd_live_ul)) { raise_alarm(c, DK_ALM_UNDER); return; }

    /* ---- dose: programmed volume integral (basal + bolus), VTBI ---- */
    if (c->vtbi_ul > 0 && c->est_ul >= c->vtbi_ul) {
        c->out_msps = 0; c->out_enable = 0; enter(c, DK_DONE); return;
    }
    double target = c->rate_ul_s;
    c->cmd_ul += c->rate_ul_s * dt;
    if (c->bolus_left_ul > 0) {
        double add = c->bolus_rate_ul_s * dt;
        if (add > c->bolus_left_ul) add = c->bolus_left_ul;
        c->cmd_ul += add; c->bolus_left_ul -= add; c->bolus_given_ul += add;
        target += c->bolus_rate_ul_s;
    }
    if (c->vtbi_ul > 0 && c->cmd_ul > c->vtbi_ul) c->cmd_ul = c->vtbi_ul;

    /* ---- control: PI on volume error, rate trimmed by the gain estimate ---- */
    double err = c->cmd_ul - c->est_ul;
    c->integ += err * dt;
    if (c->integ > 20) c->integ = 20; else if (c->integ < -20) c->integ = -20;
    double r = target + KP * err + KI * c->integ;
    double lim = CAP_FRAC * target + CAP_ABS;            /* +10 % + 0.05 uL/s at most */
    if (r > target + lim) r = target + lim;
    if (r < 0) r = 0;
    c->out_rate_ul_s = r;
    c->out_msps = (int64_t)llround(r / (DK_UL_PER_STEP_NOM * c->g_hat) * 1000.0);
    c->out_enable = 1;
}
