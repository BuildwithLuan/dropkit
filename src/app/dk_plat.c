/* SPDX-License-Identifier: Apache-2.0 */
#define _GNU_SOURCE
#include "dk_plat.h"
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#ifdef __QNXNTO__
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <inttypes.h>
#endif

#ifdef __QNXNTO__
static uint64_t cps;
uint64_t dk_now_ns(void)
{
    if (!cps) cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    uint64_t c = ClockCycles();
    /* split to avoid 64-bit overflow of c * 1e9 */
    return (c / cps) * 1000000000ull + ((c % cps) * 1000000000ull) / cps;
}

int dk_timer_start(dk_timer_t *t, long period_ns, int prio)
{
    struct sigevent ev;
    struct itimerspec its;
    memset(t, 0, sizeof *t);
    t->period_ns = period_ns;
    if ((t->chid = ChannelCreate(_NTO_CHF_PRIVATE)) == -1) { perror("ChannelCreate"); return -1; }
    if ((t->coid = ConnectAttach(0, 0, t->chid, _NTO_SIDE_CHANNEL, 0)) == -1) { perror("ConnectAttach"); return -1; }
    /* The pulse carries the priority: the receiving thread runs at `prio`. */
    SIGEV_PULSE_INIT(&ev, t->coid, prio, _PULSE_CODE_MINAVAIL, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &t->tid) == -1) { perror("timer_create"); return -1; }
    its.it_value.tv_sec = period_ns / 1000000000L;   its.it_value.tv_nsec = period_ns % 1000000000L;
    its.it_interval.tv_sec = period_ns / 1000000000L;
    its.it_interval.tv_nsec = period_ns % 1000000000L;
    if (timer_settime(t->tid, 0, &its, NULL) == -1) { perror("timer_settime"); return -1; }
    t->last_ns = dk_now_ns();
    return 0;
}

int64_t dk_timer_wait(dk_timer_t *t)
{
    struct _pulse p;
    for (;;) {
        if (MsgReceivePulse(t->chid, &p, sizeof p, NULL) == -1) {
            if (errno == EINTR) continue;
            perror("MsgReceivePulse"); return -1;
        }
        if (p.code == _PULSE_CODE_MINAVAIL) break;
    }
    uint64_t now = dk_now_ns();
    int64_t d = (int64_t)(now - t->last_ns);
    t->last_ns = now;
    return d;
}

int dk_pin_cpu(int cpu)
{
    if (cpu < 0) return 0;
    if (cpu >= (int)(sizeof(uintptr_t) * 8) || cpu >= _syspage_ptr->num_cpu) {
        fprintf(stderr, "dk_pin_cpu: no CPU %d (have %d)\n", cpu, _syspage_ptr->num_cpu); return -1;
    }
    uintptr_t mask = (uintptr_t)1 << cpu;
    if (ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask) == -1) { perror("ThreadCtl(RUNMASK)"); return -1; }
    return 0;
}
#else
uint64_t dk_now_ns(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
int dk_timer_start(dk_timer_t *t, long period_ns, int prio)
{
    (void)prio; memset(t, 0, sizeof *t);
    t->period_ns = period_ns;
    t->last_ns = dk_now_ns();
    t->next_ns = t->last_ns + (uint64_t)period_ns;
    return 0;
}
int64_t dk_timer_wait(dk_timer_t *t)
{
    struct timespec ts = { (time_t)(t->next_ns / 1000000000ull), (long)(t->next_ns % 1000000000ull) };
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR) {}
    t->next_ns += (uint64_t)t->period_ns;
    uint64_t now = dk_now_ns();
    int64_t d = (int64_t)(now - t->last_ns);
    t->last_ns = now;
    return d;
}
int dk_pin_cpu(int cpu)
{
    if (cpu < 0) return 0;
#ifdef __linux__
    if (cpu >= CPU_SETSIZE) return -1;
    cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s);
    return pthread_setaffinity_np(pthread_self(), sizeof s, &s) ? -1 : 0;
#else
    return -1;
#endif
}
#endif

int dk_set_prio(int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    int e = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (e) { fprintf(stderr, "warning: SCHED_FIFO %d not granted (%s)\n", prio, strerror(e)); return -1; }
    return 0;
}

int dk_thread(pthread_t *th, int prio, void *(*fn)(void *), void *arg)
{
    pthread_attr_t a; struct sched_param sp = { .sched_priority = prio };
    pthread_attr_init(&a);
    pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&a, SCHED_FIFO);
    pthread_attr_setschedparam(&a, &sp);
    int e = pthread_create(th, &a, fn, arg);
    if (e == EPERM) {   /* host without RT privileges: fall back to default policy */
        fprintf(stderr, "warning: no RT privilege, thread prio %d runs SCHED_OTHER\n", prio);
        e = pthread_create(th, NULL, fn, arg);
    }
    pthread_attr_destroy(&a);
    return e;
}

/* create = 1 (hwsim): become the single owner of a fresh block. A block left by
 * a crashed hwsim (its hw_tick no longer advances) is replaced; a live one is
 * refused. The block is published (magic) by dk_hw_publish() only after the
 * owner has finished initialising it. */
dk_hw_t *dk_hw_map(int create)
{
    int fd = -1;
    if (create) {
        fd = shm_open(DK_HW_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd == -1 && errno == EEXIST) {
            dk_hw_t *old = dk_hw_map(0);
            if (old) {
                uint64_t t0 = __atomic_load_n(&old->hw_tick, __ATOMIC_ACQUIRE);
                usleep(100000);
                uint64_t t1 = __atomic_load_n(&old->hw_tick, __ATOMIC_ACQUIRE);
                munmap(old, sizeof *old);
                if (t1 != t0) { fprintf(stderr, "another dropkit-hwsim is running\n"); return NULL; }
            }
            shm_unlink(DK_HW_SHM_NAME);             /* stale block from a dead hwsim */
            fd = shm_open(DK_HW_SHM_NAME, O_RDWR | O_CREAT | O_EXCL, 0600);
        }
    } else fd = shm_open(DK_HW_SHM_NAME, O_RDWR, 0666);
    if (fd == -1) { perror("shm_open " DK_HW_SHM_NAME); return NULL; }
    if (create && ftruncate(fd, sizeof(dk_hw_t)) == -1) { perror("ftruncate"); close(fd); return NULL; }
    void *p = mmap(NULL, sizeof(dk_hw_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) { perror("mmap"); return NULL; }
    dk_hw_t *hw = p;
    if (create) {
        memset(hw, 0, sizeof *hw);
        hw->version = DK_HW_VERSION;
    } else if (__atomic_load_n(&hw->magic, __ATOMIC_ACQUIRE) != DK_HW_MAGIC || hw->version != DK_HW_VERSION) {
        fprintf(stderr, "virtual hardware not initialised: start dropkit-hwsim first\n");
        munmap(p, sizeof(dk_hw_t));
        return NULL;
    }
    return hw;
}

void dk_hw_publish(dk_hw_t *hw) { __atomic_store_n(&hw->magic, DK_HW_MAGIC, __ATOMIC_RELEASE); }

uint64_t dk_mono_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

void dk_lock_memory(void)
{
#ifdef __QNXNTO__
    if (mlockall(MCL_CURRENT | MCL_FUTURE) == -1)
        fprintf(stderr, "warning: mlockall failed (%s): page faults possible\n", strerror(errno));
#else
    /* host: MCL_FUTURE under an unprivileged RLIMIT_MEMLOCK makes thread creation fail */
#endif
}

void dk_busy_ns(uint64_t ns)
{
    uint64_t end = dk_now_ns() + ns;
    while (dk_now_ns() < end) {}
}

const char *dk_os_name(void)
{
    static char b[800]; struct utsname u;
    if (uname(&u) == 0) snprintf(b, sizeof b, "%s %s %s", u.sysname, u.release, u.machine);
    else snprintf(b, sizeof b, "unknown");
    return b;
}
