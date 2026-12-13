# Codelab: build a 1 ms safety-critical control loop on QNX 8.0

**Pulse timers, a resource manager, priority inheritance and an independent watchdog, built
step by step and measured.**

| | |
|---|---|
| Duration | about 60–90 minutes |
| Level | intermediate C. No prior QNX experience needed. |
| You need | QNX SDP 8.0 (free non-commercial licence), a Linux or Windows host, and QEMU or a Raspberry Pi 4 |
| You build | `dropkitd`, the controller of a **simulated** precision infusion pump, plus its virtual hardware and watchdog |
| Source | this repository (Apache-2.0) |

> ⚠️ The pump is simulated. This is a teaching example, **not a medical device**.

## What you'll learn

1. Wake a thread every 1 ms with a **timer that delivers a pulse**, and measure its jitter with
   `ClockCycles()`.
2. Give threads a **priority plan** (`SCHED_FIFO`) and pin them to a CPU with a **runmask**.
3. Expose your device as a file with a **resource manager**: `/dev/dropkit`.
4. See **priority inversion** happen, then remove it with `PTHREAD_PRIO_INHERIT`.
5. Add a **watchdog process** that cuts the motor when the controller hangs.
6. Move the **command path into its own process** with `name_attach` / `MsgSend`, and reject
   replayed, out-of-order and stale commands.
7. Produce a reproducible measurement report from the target.

## Step 0 — Set up the SDK and a QNX 8.0 target

1. Get QNX SDP 8.0 through the QNX Software Center with a free QNX Everywhere licence.
   Install it to `~/qnx800`.
2. In every shell you build from, load the environment:

   ```sh
   source ~/qnx800/qnxsdp-env.sh
   qcc -V                  # lists the gcc_nto* targets
   ```

3. Create a QEMU x86_64 target image and boot it. `mkqnximage` ships with SDP 8.0:

   ```sh
   mkdir -p ~/qnx-vm && cd ~/qnx-vm
   mkqnximage --type=qemu --arch=x86_64 --run
   ```

   The VM boots to a shell. If the host has KVM (`/dev/kvm`), QEMU uses it. Without KVM the
   target is fully emulated: timing numbers get worse but every step still works. Keep that in
   mind when you read the jitter figures.

4. Get the sources and build for both the host and QNX:

   ```sh
   git clone <this repo> dropkit && cd dropkit
   make && make test        # host: deterministic controller tests, should print "all tests passed"
   make qnx                 # QNX: build/qnx-x86_64/*
   ```

5. Copy `build/qnx-x86_64/*` and `scripts/run_demo.sh` to the target, for example with `scp`
   to the VM's IP, which `mkqnximage --getip` prints. Run as `root`.

## Step 1 — A 1 ms loop driven by a pulse

On QNX, a timer can deliver its expiry as a **pulse**: a tiny, non-blocking message sent to a
channel. The pulse carries a **priority**. The thread that receives it runs at that priority, so
scheduling and wake-up are one mechanism. Open `src/app/dk_plat.c`:

```c
t->chid = ChannelCreate(_NTO_CHF_PRIVATE);
t->coid = ConnectAttach(0, 0, t->chid, _NTO_SIDE_CHANNEL, 0);
SIGEV_PULSE_INIT(&ev, t->coid, prio, _PULSE_CODE_MINAVAIL, 0);   // pulse at `prio`
timer_create(CLOCK_MONOTONIC, &ev, &t->tid);
its.it_value.tv_nsec = its.it_interval.tv_nsec = period_ns;      // 1 000 000 ns
timer_settime(t->tid, 0, &its, NULL);
```

Each period, the loop blocks in `MsgReceivePulse()` and timestamps the wake-up with
`ClockCycles()`, a free-running CPU cycle counter:

```c
MsgReceivePulse(t->chid, &p, sizeof p, NULL);
uint64_t now = dk_now_ns();          // ClockCycles() scaled by SYSPAGE_ENTRY(qtime)->cycles_per_sec
int64_t interval = now - t->last_ns; // jitter = interval - period
```

**Try it.** Start the virtual hardware, then one scripted 20 s run:

```sh
./dropkit-hwsim &
./dropkitd -t 20 -r 10
```

Look at the `timing.*` lines of the report:

- `interval_dev_min/max_us`: the worst early and late wake-ups.
- `abs_dev_p999_us`: the 99.9th percentile.
- `deadline_misses`: intervals longer than 1.5 × the period.

## Step 2 — A priority plan and a runmask

Real-time design starts with a priority plan, not with code. DropKit uses rate-monotonic
reasoning: the faster and more critical a task is, the higher its priority.

| Process / thread | Priority | Period |
|---|---|---|
| `dropkit-hwsim` (stands in for physics) | 80 | 1 ms |
| `dropkit-wd` watchdog | 70 | 2 ms |
| `dropkitd` control thread | 63 | 1 ms |
| `dropkit-load` (test load) | 30 | – |
| `dropkitd` logger, `/dev/dropkit` server | 10 | 1 s / on demand |

Threads get explicit priorities at creation (`dk_thread()` uses `PTHREAD_EXPLICIT_SCHED` and
`SCHED_FIFO`). `ThreadCtl(_NTO_TCTL_RUNMASK)` pins a thread to a CPU:

```c
uintptr_t mask = (uintptr_t)1 << cpu;
ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask);
```

**Try it.** Load every CPU with busy threads at priority 30, then run the controller again:

```sh
./dropkit-load -p 30 -n 4 -b 50 -i 1 &
./dropkitd -t 20 -r 10
kill %2
```

The control loop is above the load, so its jitter should barely move. Run `pidin` in another
shell to watch the priorities.

## Step 3 — Your device as a file: a resource manager

Under QNX, drivers and services are ordinary processes that **own a part of the pathname space**.
`dropkitd` registers `/dev/dropkit`. After that, `open()`, `read()` and `write()` from any
process become messages to `dropkitd`. Clients need no custom library, and the shell is a
complete UI.

The skeleton, from `src/app/dropkitd.c` `run_resmgr()`:

```c
dispatch_t *dpp = dispatch_create();
iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &cf, _RESMGR_IO_NFUNCS, &iof);
iof.read  = io_read;                     // cat /dev/dropkit
iof.write = io_write;                    // echo "start 10" > /dev/dropkit
iofunc_attr_init(&attr, S_IFCHR | 0666, NULL, NULL);
resmgr_attach(dpp, &ra, "/dev/dropkit", _FTYPE_ANY, 0, &cf, &iof, &attr);
for (;;) { ctp = dispatch_block(ctp); dispatch_handler(ctp); }
```

`io_write()` copies the client's bytes with `resmgr_msgget()` and parses a command.
`io_read()` formats a status snapshot and replies with `MsgReply()`.

**Try it.** As root:

```sh
./dropkit-hwsim & sleep 1; ./dropkit-wd & ./dropkitd &
cat /dev/dropkit
echo "start 10 2" > /dev/dropkit      # 10 mL/h, stop after 2 mL
sleep 5; cat /dev/dropkit             # state=RUNNING, estimated_ul climbs, syringe_gain_est converges to ~0.985
echo "fault occlusion" > /dev/dropkit; sleep 3; cat /dev/dropkit   # alarm=OCCLUSION, relay=open
echo "fault clear" > /dev/dropkit; echo reset > /dev/dropkit
```

A bonus of message passing is that **the server inherits the client's priority** while it
serves that client. An urgent client is never stuck behind a low-priority one inside the server.

## Step 4 — Make priority inversion happen, then fix it

The control thread (63) and the logger (10) share one mutex. Run `dropkitd -I 300` to make the
logger hold it for 300 µs once per second. Add a medium-priority CPU hog (30) on the same CPU.
That is the classic recipe for unbounded priority inversion, the bug that reset the Mars
Pathfinder lander:

1. The logger takes the lock.
2. The hog preempts the logger.
3. The control thread needs the lock and waits for the hog to finish, even though the hog has
   a lower priority than the control thread.

```sh
./dropkit-load -p 30 -c 0 -b 20 -i 20 &
./dropkitd -t 30 -r 10 -c 0 -I 300 -n    # PTHREAD_PRIO_NONE      → expect multi-ms stalls, misses
./dropkitd -t 30 -r 10 -c 0 -I 300       # PTHREAD_PRIO_INHERIT   → bounded by the 300 µs critical section
kill %1
```

With `PTHREAD_PRIO_INHERIT`, the kernel temporarily raises the logger to 63 while the control
thread waits for it. The hog cannot preempt the logger any more, so the wait is bounded by the
critical section. Compare `timing.interval_dev_max_us` and `deadline_misses` between the two
reports.

> **On QEMU without KVM** this comparison is not meaningful: the emulator stalls the guest for
> milliseconds at random, which swamps a 300 µs critical section. Our own emulated run was
> inconclusive in runs 3 and 4 (run 4: 30.1 ms max with inheritance, 14.5 ms without; see
> `results/qnx800-qemu-tcg-run4/`). Use KVM or a Raspberry Pi 4 for
> this step.

The fix in code is a single attribute:

```c
pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
```

## Step 5 — An independent watchdog

What if the controller hangs with the motor running? A thread inside the same process is not
enough, because a memory bug or a lock-up can take it down too. `dropkit-wd` is a **separate
process** at a **higher priority** (70) that shares only the register block:

```c
uint64_t hb = __atomic_load_n(&hw->ctrl_heartbeat, __ATOMIC_ACQUIRE);
if (hb == last_hb && hw->wd_armed && hw->pump_enable && age > limit) {
    __atomic_store_n(&hw->pump_enable, 0, __ATOMIC_RELEASE);   // open the motor relay
    hw->wd_tripped = 1;                                         // latched until operator reset
}
```

**Try it.** `echo "hang 300" > /dev/dropkit` freezes the control loop for 300 ms. The
watchdog prints `heartbeat stale for ~10–12 ms -> MOTOR RELAY OPENED`. When the controller
resumes, it sees the relay open behind its back and latches a `WATCHDOG` alarm. Scripted
version: `./dropkitd -t 25 -r 10 -H 300@15`.

## Step 6 — Give the command path its own process

The resource manager in Step 3 lives inside `dropkitd`. A parsing bug or a hostile client there
shares an address space with the 1 ms loop. QNX makes splitting it cheap, because a "device" is
just a server that receives messages.

The controller publishes a named channel and validates everything it receives:

```c
name_attach_t *att = name_attach(NULL, "dropkit-ctl", 0);   // /dev/name/local/dropkit-ctl
for (;;) {
    int rcvid = MsgReceive(att->chid, &u, sizeof u, NULL);
    if (rcvid == 0) {                       // pulse: a client went away
        if (u.p.code == _PULSE_CODE_DISCONNECT) ConnectDetach(u.p.scoid);
        continue;
    }
    if (u.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }  // name_open()
    ...                                     // DK_MSG_CMD: check, act, reply with an errno
}
```

`dropkit-comm` is a separate process that owns `/dev/dropkit` and only forwards bytes:

```c
if (coid == -1) coid = name_open("dropkit-ctl", 0);
MsgSend(coid, &msg, sizeof msg, &reply, sizeof reply.err);   // blocks; the server runs at our priority
return reply.err;                                            // the writer's write() fails with it
```

Every command carries `@<sequence> <client monotonic ms>`. The controller keeps the last
accepted sequence number and refuses anything not newer (`EALREADY`), older than 500 ms or from
the future (`ETIMEDOUT`), or without the envelope (`EACCES`). `dropkit-ctl` adds the envelope.
`start` and `bolus` are then checked against the selected drug-library entry (`EPERM`), and a
bolus always runs at that entry's bolus rate.

**Try it.**

```sh
./dropkitd -s -X & ./dropkit-comm &
./dropkit-ctl start 10            # accepted
./dropkit-ctl -a 5000 stop        # REJECTED: Connection timed out (5 s old)
./dropkit-ctl -s 1 stop           # REJECTED: Operation already in progress (old sequence)
echo stop > /dev/dropkit          # REJECTED: Permission denied (no envelope)
slay -9 dropkit-comm              # the pump keeps running: cat /dev/dropkit fails, nothing else
./dropkit-comm &                  # reconnects with name_open(); status shows the same run
```

Scenario 27 of `run_demo.sh` does exactly this and records the replies.

## Step 7 — Measure everything

```sh
sh run_demo.sh ./ ./results/run1 60
cat ./results/run1/summary.txt
```

Twenty-nine scenarios run in about 35 minutes (`DK_ONLY="18 19"` picks a subset). On QEMU without KVM, prefix the command with
`DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000`: scenario 00 still shows the timing guard stopping
the pump when emulated timing stalls, and the others run to completion. The scenarios are:

- the timing guard at its default threshold (00);
- accuracy, closed loop vs open loop;
- timing under full CPU load;
- priority inversion with and without priority inheritance;
- five fault injections: occlusion, air, runaway, free flow and controller hang;
- start-up with and without fast start, low-rate accuracy after a calibration prime;
- occlusion release with and without plunger back-off, free flow with and without the clamp;
- boluses at capped rates and an over-limit request; the command path (27); `test_core` (28).

Each scenario produces a `.report`, a 1 Hz `.csv` and the console output.

How to read the accuracy lines:

- The simulated syringe is 1.5 % undersized. Open loop (`02`) therefore reads about −1.5 %.
- Closed loop (`01`, `03`) learns `syringe_gain_estimated ≈ 0.985` from the flow sensor and
  cancels the error.
- `accuracy.trumpet_XXs` is the worst mean-flow error over windows of XX seconds, in the style
  of IEC 60601-2-24 trumpet curves.

## Where to go next

- Replace `dropkit-hwsim` with a real driver: keep the `dk_hw_t` contract and fill it from
  GPIO/PWM and SPI or I²C sensors. On a Raspberry Pi 4, build with `make qnx ARCH=aarch64le`.
- Move the safety supervisor into its own process and use QNX adaptive partitioning to
  guarantee its CPU budget; give `dropkit-comm` a small partition so a flood of requests cannot
  starve anything else.
- Read the QNX docs on resource managers, pulses, and `pthread_mutexattr_setprotocol()`.
