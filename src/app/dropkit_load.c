/* dropkit-load - competing CPU load for timing and priority-inversion tests.
 * Spawns N threads at a given priority that busy-loop for `busy` ms and then
 * sleep for `idle` ms, optionally pinned to one CPU.
 * SPDX-License-Identifier: Apache-2.0 */
#include "dk_plat.h"
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static int cpu = -1; static long busy_ms = 20, idle_ms = 20;
static void *hog(void *a)
{
    (void)a; dk_pin_cpu(cpu);
    for (;;) {
        dk_busy_ns((uint64_t)busy_ms * 1000000ull);
        struct timespec ts = { idle_ms / 1000, (idle_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int main(int argc, char **argv)
{
    int prio = 30, n = 1, opt; long secs = 0;
    while ((opt = getopt(argc, argv, "p:n:c:b:i:t:h")) != -1) switch (opt) {
        case 'p': prio = atoi(optarg); break;
        case 'n': n = atoi(optarg); break;
        case 'c': cpu = atoi(optarg); break;
        case 'b': busy_ms = atol(optarg); break;
        case 'i': idle_ms = atol(optarg); break;
        case 't': secs = atol(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-p prio(30)] [-n threads(1)] [-c cpu] [-b busy_ms(20)] [-i idle_ms(20)] [-t seconds]\n", argv[0]);
            return opt == 'h' ? 0 : 2;
    }
    printf("dropkit-load: %d thread(s) at prio %d, %ld ms busy / %ld ms idle, cpu %d\n", n, prio, busy_ms, idle_ms, cpu);
    fflush(stdout);
    for (int i = 0; i < n; i++) { pthread_t t; dk_thread(&t, prio, hog, NULL); }
    if (secs > 0) { sleep((unsigned)secs); return 0; }
    for (;;) pause();
}
