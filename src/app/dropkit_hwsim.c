/* dropkit-hwsim - the "physical world" for DropKit.
 * Owns the shared register block and advances the pump/line/sensor model
 * every period at a priority above the controller, like real hardware that
 * keeps moving whatever the software does.
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE. */
#include "dk_plat.h"
#include "dk_plant.h"
#include "dk_cmd.h"
#include <string.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

int main(int argc, char **argv)
{
    int prio = 80, cpu = -1, opt; long period_us = 1000; unsigned long long seed = 1; double gain = 0.985;
    while ((opt = getopt(argc, argv, "p:P:s:g:c:h")) != -1) switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'P': period_us = atol(optarg); break;
        case 's': seed = strtoull(optarg, NULL, 0); break;
        case 'g': gain = atof(optarg); break;
        case 'c': cpu = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p prio(80)] [-P period_us(1000)] [-s seed] [-g syringe_gain(0.985)] [-c cpu]\n", argv[0]);
            return opt == 'h' ? 0 : 2;
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    dk_hw_t *hw = dk_hw_map(1);
    if (!hw) return 1;
    dk_plant_t pl; dk_plant_init(&pl, seed); pl.gain_true = gain;
    hw->gain_true = gain;
    strncpy(hw->hwsim_version, DK_SW_VERSION, sizeof hw->hwsim_version - 1);
    dk_hw_publish(hw);                     /* only now may the controller and watchdog attach */
    dk_lock_memory();
    if (dk_set_prio(prio)) fprintf(stderr, "dropkit-hwsim: WARNING running without its real-time priority\n");
    dk_pin_cpu(cpu);
    dk_timer_t tm;
    if (dk_timer_start(&tm, period_us * 1000L, prio)) return 1;
    printf("dropkit-hwsim %s: virtual pump online (%s), prio %d, period %ld us, syringe gain %.4f, slack %.1f uL\n",
           DK_SW_VERSION, dk_os_name(), prio, period_us, gain, pl.slack_max);
    fflush(stdout);
    uint32_t prev_faults = 0; int prev_fwd = 0;
    while (!stop) {
        int64_t dt_ns = dk_timer_wait(&tm);
        if (dt_ns < 0) break;
        double dt = (double)dt_ns * 1e-9;
        if (dt > 1.0) dt = 1.0;                /* after a suspend: the model resumes, it does not catch up hours */
        uint32_t req = __atomic_load_n(&hw->fault_request, __ATOMIC_ACQUIRE);
        if ((req & DK_FAULT_AIR) && !(prev_faults & DK_FAULT_AIR)) dk_plant_inject_air(&pl, 30.0);
        if (!(req & DK_FAULT_AIR) && (prev_faults & DK_FAULT_AIR)) pl.air_left_ul = 0;  /* operator re-primed the line */
        if ((req & ~prev_faults) != 0) hw->fault_applied_ns = dk_now_ns();
        prev_faults = req;
        hw->fault_active = req;
        /* the watchdog latch wins over whatever the controller writes: relay open, clamp closed */
        int wd = (int)__atomic_load_n(&hw->wd_tripped, __ATOMIC_ACQUIRE);
        int en = (int)__atomic_load_n(&hw->pump_enable, __ATOMIC_ACQUIRE) && !wd;
        int clamp = (int)__atomic_load_n(&hw->clamp_closed, __ATOMIC_ACQUIRE) || wd;
        int64_t rate = __atomic_load_n(&hw->cmd_rate_msps, __ATOMIC_ACQUIRE);
        int fwd = en && (rate > 0 || (req & DK_FAULT_RUNAWAY));   /* a runaway motor moves while powered */
        if (prev_fwd && !fwd) hw->fwd_stop_ns = dk_now_ns();   /* forward motion stopped */
        prev_fwd = fwd;
        /* a late period is integrated in <= 1 ms sub-steps, so the model covers the
         * same elapsed time as the controller (which integrates the measured dt) */
        int nsub = (int)(dt / 1e-3); if ((double)nsub * 1e-3 < dt - 1e-9) nsub++; if (nsub < 1) nsub = 1;
        for (int k = 0; k < nsub; k++)
            dk_plant_step(&pl, dt / nsub, rate, en, req & ~DK_FAULT_AIR, clamp);
        /* publish one consistent sensor sample (sequence lock: odd = being written) */
        __atomic_add_fetch(&hw->snap_seq, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&hw->encoder_steps, pl.steps, __ATOMIC_RELAXED);
        __atomic_store_n(&hw->flow_nl_s, (int32_t)(pl.meas_flow * 1000.0), __ATOMIC_RELAXED);
        __atomic_store_n(&hw->pressure_dmmhg, (int32_t)(pl.meas_press * 10.0), __ATOMIC_RELAXED);
        __atomic_store_n(&hw->bubble, (uint32_t)pl.bubble, __ATOMIC_RELAXED);
        __atomic_add_fetch(&hw->hw_tick, 1, __ATOMIC_RELAXED);     /* sample number, same snapshot */
        __atomic_add_fetch(&hw->snap_seq, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&hw->truth_delivered_nl, (uint64_t)(pl.delivered_ul * 1000.0), __ATOMIC_RELEASE);
    }
    printf("dropkit-hwsim: stopped, ground truth delivered %.3f uL\n", pl.delivered_ul);
    shm_unlink(DK_HW_SHM_NAME);
    return 0;
}
