/*
 * DropKit - shared "virtual hardware" register block.
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * The simulated pump/sensor process (dropkit-hwsim) owns this block in
 * POSIX shared memory. It plays the role of the physical world: a stepper
 * motor driver with an encoder, a thermal flow sensor, a pressure sensor and
 * an air-in-line detector. The controller (dropkitd) and the independent
 * watchdog (dropkit-wd) map the same block.
 *
 * NOT A MEDICAL DEVICE. All hardware here is simulated.
 */
#ifndef DK_HW_H
#define DK_HW_H

#include <stdint.h>

#define DK_HW_SHM_NAME   "/dropkit_hw"
#define DK_HW_MAGIC      0x444B4857u /* 'DKHW' */
#define DK_HW_VERSION    4u

/* Nominal mechanics: 50 mL syringe, lead screw + 1/16 microstepping. */
#define DK_UL_PER_STEP_NOM  0.05     /* uL displaced per microstep (nominal) */

/* Fault injection bits (simulation of physical events). */
enum {
    DK_FAULT_OCCLUSION = 1u << 0,  /* downstream line clamped             */
    DK_FAULT_AIR       = 1u << 1,  /* 30 uL air bubble enters the line     */
    DK_FAULT_FREEFLOW  = 1u << 2,  /* siphon: fluid flows without the pump */
    DK_FAULT_RUNAWAY   = 1u << 3,  /* motor driver ignores commands, full speed */
};

typedef struct {
    uint32_t magic;
    uint32_t version;

    /* ---- written by controller, cut by watchdog ---- */
    volatile uint32_t pump_enable;        /* motor power relay: 1 = on       */
    volatile int64_t  cmd_rate_msps;      /* commanded step rate, milli-steps/s (negative = retract) */
    volatile uint64_t ctrl_heartbeat;     /* incremented every control tick   */
    volatile uint32_t wd_armed;           /* informational: controller expects supervision (the watchdog arms on pump_enable) */
    volatile uint32_t clamp_closed;       /* line clamp (controller or watchdog closes it) */
    volatile uint64_t alarm_ns;           /* controller: time the last alarm latched */

    volatile uint32_t wd_reset_req;       /* operator reset: asks the watchdog to release its latch */

    /* ---- written by watchdog (the only writer of wd_tripped) ---- */
    volatile uint64_t wd_heartbeat;       /* watchdog alive (controller refuses to start without it) */
    volatile uint32_t wd_tripped;
    volatile uint64_t wd_trip_ns;         /* monotonic time of the trip      */
    volatile uint64_t wd_stale_ns;        /* heartbeat age when tripped      */

    /* ---- written by hwsim (sensors) ----
     * snap_seq is a sequence lock: odd while hwsim writes the sensor fields,
     * even when they form one consistent sample. Readers retry on change. */
    volatile uint32_t snap_seq;
    volatile uint64_t hw_tick;            /* hwsim period counter (staleness check) */
    volatile int64_t  encoder_steps;      /* motor encoder (signed)           */
    volatile uint64_t fwd_stop_ns;        /* time forward motion last stopped (relay open or rate <= 0) */
    volatile int32_t  flow_nl_s;          /* flow sensor, nL/s (noisy)        */
    volatile int32_t  pressure_dmmhg;     /* line pressure, 0.1 mmHg          */
    volatile uint32_t bubble;             /* air-in-line detector             */

    /* ---- fault injection (requested by operator, applied by hwsim) ---- */
    volatile uint32_t fault_request;      /* bits requested                   */
    volatile uint32_t fault_active;       /* bits applied by hwsim            */
    volatile uint64_t fault_applied_ns;   /* time the last fault became active */
    volatile double   gain_true;          /* real uL/step vs nominal (syringe tolerance) */
    char              hwsim_version[16];  /* software version of the virtual hardware */

    /* ---- ground truth: used ONLY by the report, never by the controller ---- */
    volatile uint64_t truth_delivered_nl; /* liquid that reached the patient line end */
} dk_hw_t;

#endif
