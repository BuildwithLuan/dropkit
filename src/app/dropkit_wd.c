/* dropkit-wd - independent watchdog process.
 * Runs at a priority above the controller. If the controller's heartbeat
 * stops while it has armed supervision, the watchdog opens the motor relay
 * (pump_enable = 0). It shares nothing with the controller except the
 * register block, so a hung or crashed controller cannot stop it.
 * SPDX-License-Identifier: Apache-2.0
 * NOT A MEDICAL DEVICE. */
#include "dk_plat.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

int main(int argc, char **argv)
{
    int prio = 70, opt; long period_us = 2000, limit_us = 10000;
    while ((opt = getopt(argc, argv, "p:P:t:h")) != -1) switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'P': period_us = atol(optarg); break;
        case 't': limit_us = atol(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p prio(70)] [-P check_period_us(2000)] [-t timeout_us(10000)]\n", argv[0]);
            return opt == 'h' ? 0 : 2;
    }
    signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    dk_hw_t *hw = dk_hw_map(0);
    if (!hw) return 1;
    dk_set_prio(prio);
    dk_timer_t tm;
    if (dk_timer_start(&tm, period_us * 1000L, prio)) return 1;
    printf("dropkit-wd: supervising controller heartbeat, prio %d, check %ld us, timeout %ld us\n",
           prio, period_us, limit_us);
    fflush(stdout);
    uint64_t last_hb = hw->ctrl_heartbeat, last_change = dk_now_ns();
    while (!stop) {
        if (dk_timer_wait(&tm) < 0) break;
        uint64_t now = dk_now_ns();
        uint64_t hb = __atomic_load_n(&hw->ctrl_heartbeat, __ATOMIC_ACQUIRE);
        if (hb != last_hb) { last_hb = hb; last_change = now; continue; }
        uint64_t age = now - last_change;
        if (hw->wd_armed && hw->pump_enable && age > (uint64_t)limit_us * 1000ull) {
            __atomic_store_n(&hw->pump_enable, 0, __ATOMIC_RELEASE);   /* open the relay */
            hw->clamp_closed = 1;                                       /* and close the line clamp */
            hw->wd_stale_ns = age;
            hw->wd_trip_ns = now;
            hw->wd_tripped = 1;
            printf("dropkit-wd: controller heartbeat stale for %.2f ms -> MOTOR RELAY OPENED, LINE CLAMPED\n", age / 1e6);
            fflush(stdout);
        }
    }
    return 0;
}
