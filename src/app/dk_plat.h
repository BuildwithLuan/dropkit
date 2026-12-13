/* DropKit - thin platform layer.
 * QNX: periodic timer delivering a PULSE to a private channel, ClockCycles()
 *      for nanosecond timestamps, runmask for CPU pinning.
 * Other POSIX (host build for tests): clock_nanosleep(TIMER_ABSTIME).
 * SPDX-License-Identifier: Apache-2.0 */
#ifndef DK_PLAT_H
#define DK_PLAT_H
#include <stdint.h>
#include <pthread.h>
#include "dk_hw.h"

typedef struct {
    long     period_ns;
    uint64_t last_ns;
#ifdef __QNXNTO__
    int chid, coid;
    timer_t tid;
#else
    uint64_t next_ns;
#endif
} dk_timer_t;

uint64_t dk_now_ns(void);          /* fine timestamps (ClockCycles on QNX): jitter, latencies */
uint64_t dk_mono_ms(void);         /* CLOCK_MONOTONIC in ms: command timestamps across processes */
void     dk_lock_memory(void);     /* mlockall: no page faults in the control path */
/* Create a periodic timer whose events are delivered at priority `prio`. */
int  dk_timer_start(dk_timer_t *t, long period_ns, int prio);
/* Block until the next period. Returns the measured interval since the
 * previous wake-up, in ns. */
int64_t dk_timer_wait(dk_timer_t *t);

/* Make the calling thread SCHED_FIFO at `prio`. Returns 0 on success. */
int  dk_set_prio(int prio);
/* Create a thread with an explicit SCHED_FIFO priority. */
int  dk_thread(pthread_t *th, int prio, void *(*fn)(void *), void *arg);
/* Pin the calling thread to one CPU (-1: no pinning). */
int  dk_pin_cpu(int cpu);             /* 0 ok, -1 not applied */

/* Map the shared virtual-hardware block. create=1 only in dropkit-hwsim. */
dk_hw_t *dk_hw_map(int create);
void dk_hw_publish(dk_hw_t *hw);    /* owner: block fully initialised */
void dk_busy_ns(uint64_t ns);
const char *dk_os_name(void);
#endif
