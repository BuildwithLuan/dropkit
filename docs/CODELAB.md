# Codelab: a 1 ms safety-critical control loop on QNX 8.0

**Pulse timers, a resource manager, priority inheritance, message passing and a separate
watchdog process: a guided, hands-on tour of a working codebase, with a measurement at every step.**

| | |
|---|---|
| Duration | about 60–90 minutes |
| Level | intermediate C. No prior QNX experience needed. |
| You need | QNX SDP 8.0 (free non-commercial licence), a Linux host (SDP also runs on Windows; the commands here are for Linux), and a QNX 8.0 x86_64 target (QEMU; KVM strongly recommended for the timing steps) |
| You build | `dropkitd`, the controller of a **simulated** precision infusion pump, plus its virtual hardware, watchdog and communication process |
| Source | https://github.com/buildwithluan/dropkit (Apache-2.0) |

> ⚠️ The pump is simulated. This is a teaching example, **not a medical device**.

This is not a write-from-scratch tutorial: the code is complete. Each step opens the part of
the source that uses one QNX mechanism, explains it, and has you run it and read a number.

## Fast path: what happens after the pump stops (scenarios 18 / 19)

If you only have a few minutes, do Step 0, then run the two scenarios that show DropKit's main
result: a pump that has already stopped for an occlusion can still push out the volume stored in
the line when the blockage clears. On the target, in the folder with the binaries and
`run_demo.sh`:

```sh
# QEMU without KVM: relaxed guards (on KVM or real hardware leave the three variables out)
DK_ONLY="18 19" DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200 \
  sh run_demo.sh ./ ./results/occl 60
grep -E "detect_from_onset|relief_planned|release.bolus" ./results/occl/18_*.report ./results/occl/19_*.report
```

Both runs infuse at 100 mL/h, block the simulated line 15 s after Start and release it at 22 s
(7.00 s after the blockage). 19 only stops the motor; 18 also backs the plunger off by the volume
stored in the line. `release.bolus_ul` is what came out at the simulated outlet in the 20 s after
release: 65.80 µL vs 2.28 µL in our run 7 (QEMU TCG, one run each). Step 7 explains the rest of
the scenarios; the README's limitations say what this does not show.

## What you'll learn

1. Wake a thread every 1 ms with a **timer that delivers a pulse**, and measure its jitter with
   `ClockCycles()`.
2. Give threads a **priority plan** (`SCHED_FIFO`) and pin them to a CPU with a **runmask**.
3. Expose your device as a file with a **resource manager**: `/dev/dropkit`.
4. Provoke **priority inversion**, and measure how long the control loop waits for a lock with
   and without `PTHREAD_PRIO_INHERIT`.
5. Add a **watchdog process** that cuts the motor when the controller hangs, and keeps it cut.
6. Move the **command path into its own process** with `name_attach` / `MsgSend`, and reject
   replayed, out-of-order and stale commands (but never a `stop`).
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

   If the host has KVM (`/dev/kvm`), QEMU uses it. **Without KVM the target is fully
   emulated:** the guest is stalled for milliseconds, sometimes hundreds of milliseconds, at
   random; even the simulated hardware process can be starved for tens of ms. The functional
   steps still work, but you must relax DropKit's timing guard and sensor-stale time
   (`$T0` below) and the watchdog timeout (`$WT`), and the timing numbers (Steps 1, 2, 4)
   describe the emulator, not QNX.

   ```sh
   T0="-T 0 -S 200"; WT="-t 100000"   # QEMU without KVM; on KVM or real hardware: T0= WT=
   ```

   Step 5 restarts the watchdog with its default 10 ms timeout on purpose. On QEMU without KVM
   it can then trip on an emulator stall before you inject the hang; that is the watchdog
   working, just early.

4. Get the sources and build for both the host and QNX:

   ```sh
   git clone https://github.com/buildwithluan/dropkit dropkit && cd dropkit
   make && make test        # host: deterministic controller tests, should print "all tests passed"
   make qnx                 # QNX: build/qnx-x86_64/*
   ```

5. Put `build/qnx-x86_64/*` and `scripts/run_demo.sh` on the target and work as `root` in that
   folder. With networking, `scp` to the address `mkqnximage --getip` prints is simplest. In our
   image `sshd` crashed at boot, so we copied the files into the image itself with a
   `local/snippets/data_files.custom` entry per binary and rebuilt it with `mkqnximage --build`
   (the README's "Run on the target" shows the exact lines); they appear in `/data/dropkit`.

**Process hygiene.** Every step starts the processes it needs and stops them at the end, so the
steps can be run in order. `dropkit-hwsim` refuses to start if another one is running; if a
step was interrupted, run `slay dropkit-hwsim dropkit-wd dropkitd dropkit-comm dropkit-load`
before the next one.

## Step 1 — A 1 ms loop driven by a pulse

On QNX, a timer can deliver its expiry as a **pulse**: a tiny, non-blocking message sent to a
channel. The pulse carries a **priority**. The thread that receives it runs at that priority, so
scheduling and wake-up are one mechanism. Open `src/app/dk_plat.c`:

```c
t->chid = ChannelCreate(_NTO_CHF_PRIVATE);
t->coid = ConnectAttach(0, 0, t->chid, _NTO_SIDE_CHANNEL, 0);
SIGEV_PULSE_INIT(&ev, t->coid, prio, _PULSE_CODE_MINAVAIL, 0);   // pulse at `prio`
timer_create(CLOCK_MONOTONIC, &ev, &t->tid);
its.it_value.tv_sec  = its.it_interval.tv_sec  = period_ns / 1000000000L;
its.it_value.tv_nsec = its.it_interval.tv_nsec = period_ns % 1000000000L;   // 1 000 000 ns
timer_settime(t->tid, 0, &its, NULL);
```

Each period, the loop blocks in `MsgReceivePulse()` and timestamps the wake-up with
`ClockCycles()`, a free-running CPU cycle counter:

```c
MsgReceivePulse(t->chid, &p, sizeof p, NULL);
uint64_t now = dk_now_ns();          // ClockCycles() scaled by SYSPAGE_ENTRY(qtime)->cycles_per_sec
int64_t interval = now - t->last_ns; // jitter = interval - period
```

**Try it.** Start the virtual hardware and the watchdog (the controller refuses to start
without a live watchdog), then one scripted 20 s run:

```sh
./dropkit-hwsim & HW=$!; sleep 1
./dropkit-wd $WT & WD=$!
./dropkitd $T0 -t 20 -r 10            # prints the report and exits
```

Look at the `timing.*` lines of the report:

- `interval_dev_min/max_us`: the worst early and late wake-ups.
- `abs_dev_p999_us`: the 99.9th percentile (`>=5000` means beyond the histogram).
- `late_intervals`: wake-up intervals longer than 1.5 × the period. This is a lateness count,
  not a completion deadline.

We have not measured real hardware or KVM yet; expect far smaller deviations there. On QEMU
without KVM: milliseconds, and without `-T 0` the run stops with `final.alarm TIMING` almost at once. That is the timing guard doing its
job (scenario 00 of `run_demo.sh` shows it). Keep `hwsim` and the watchdog running for Step 2.

## Step 2 — A priority plan and a runmask

Real-time design starts with a priority plan, not with code. DropKit uses fixed priorities by
criticality (not pure rate-monotonic: the 2 ms watchdog sits above the 1 ms controller because
it must preempt a runaway controller):

| Process / thread | Priority | Period |
|---|---|---|
| `dropkit-hwsim` (stands in for physics) | 80 | 1 ms |
| `dropkit-wd` watchdog | 70 | 2 ms |
| `dropkitd` control thread | 63 | 1 ms |
| `dropkit-load` (test load) | 30 | – |
| `dropkitd` logger, `/dev/dropkit` server, command channel | 10 | 1 s / on demand |

Threads get explicit priorities at creation (`dk_thread()` uses `PTHREAD_EXPLICIT_SCHED` and
`SCHED_FIFO`). `ThreadCtl(_NTO_TCTL_RUNMASK)` pins a thread to a CPU:

```c
uintptr_t mask = (uintptr_t)1 << cpu;
ThreadCtl(_NTO_TCTL_RUNMASK, (void *)mask);
```

The report's `control.priority` line shows the priority and policy the control thread really
got, and `control.cpu` says whether pinning failed.

**Try it.** Load every CPU with busy threads at priority 30, then run the controller again:

```sh
N=$(pidin info | grep -c '^Processor[0-9]*:')     # one "ProcessorN:" line per CPU
./dropkit-load -p 30 -n $N -b 50 -i 1 & LD=$!
./dropkitd $T0 -t 20 -r 10
kill $LD
kill $WD $HW
```

The control loop is above the load, so on real hardware its jitter is expected to move little
(not measured here). Run
`pidin` in another shell while it runs to see the priorities.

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
dispatch_context_t *ctp = dispatch_context_alloc(dpp);
for (;;) {
    dispatch_context_t *c = dispatch_block(ctp);   // keep the old pointer if this fails
    if (c == NULL) { if (errno == EINTR) continue; break; }
    ctp = c; dispatch_handler(ctp);
}
```

`io_write()` refuses writes longer than its buffer (`E2BIG`: never run a truncated command),
copies the bytes with `resmgr_msgget()` and checks it got all of them, drops to its own I/O
priority, then parses a command: one line, no embedded NUL, at most four short words.
`io_read()` drops to the I/O priority too, formats a status snapshot and replies with
`MsgReply()`.

**Try it.** As root (`-F` accepts the test command `fault`):

```sh
./dropkit-hwsim & HW=$!; sleep 1
./dropkit-wd $WT & WD=$!
./dropkitd $T0 -F & DK=$!; sleep 1
cat /dev/dropkit                      # state=IDLE, watchdog=ok, selftest=ok
echo "start 10 2" > /dev/dropkit      # 10 mL/h, stop after 2 mL
sleep 15; cat /dev/dropkit            # state=RUNNING, estimated_ul climbs; syringe_gain_est moves
                                      #   from 1.0 towards 0.985 once the line has been live 3 s
echo "fault occlusion" > /dev/dropkit; sleep 3; cat /dev/dropkit   # alarm=OCCLUSION, relay=open
echo "fault clear" > /dev/dropkit; echo reset > /dev/dropkit; cat /dev/dropkit   # state=IDLE
# (at high rates a clamp-closing alarm traps pressure: the first reset backs the plunger off and answers EINPROGRESS; repeat it)
kill $DK; wait $DK                    # keep hwsim and the watchdog for Step 4
```

A bonus of message passing is that the server **receives at the client's priority**. DropKit
then lowers the handling thread to its own I/O priority (`pthread_setschedprio()`), so a
high-priority client cannot make command parsing outrank the 1 ms loop.

## Step 4 — Make priority inversion happen, then measure the fix

The control thread (63) and the logger (10) share one mutex. `dropkitd -I 2000` makes the
logger hold it for 2 ms once per second. A medium-priority CPU hog (30) on the same CPU, busy
for 20 ms with only 1 ms pauses, is the classic recipe for unbounded priority inversion, the
bug that reset the Mars Pathfinder lander:

1. The logger takes the lock.
2. The hog preempts the logger.
3. The control thread needs the lock and waits for the hog, even though the hog has a lower
   priority than the control thread.

The report measures that wait directly: `control.lock_wait_max_us` is the longest time the
control thread spent blocked on the mutex.

```sh
./dropkit-load -p 30 -c 0 -b 20 -i 1 & LD=$!
./dropkitd $T0 -t 30 -r 10 -c 0 -I 2000 -n    # PTHREAD_PRIO_NONE    → expect much longer waits (tens of ms; the emulator adds its own stalls)
./dropkitd $T0 -t 30 -r 10 -c 0 -I 2000       # PTHREAD_PRIO_INHERIT → expect waits near the 2 ms critical section
kill $LD
```

With `PTHREAD_PRIO_INHERIT`, the kernel temporarily raises the logger to 63 while the control
thread waits for it. The hog cannot preempt the logger any more, so the wait is bounded by the
critical section. Compare `control.lock_wait_max_us` (and `timing.interval_dev_max_us`) between
the two reports.

> **On QEMU without KVM** the emulator stalls the whole guest at random, so both runs can show
> long waits and the comparison may not be conclusive. Our emulated results are in
> `results/qnx800-qemu-tcg-run7/`, reported as they came out. Use KVM or real hardware for this
> step.

The fix in code is a single attribute (DropKit sets it explicitly, and `-n` sets
`PTHREAD_PRIO_NONE` to show the problem):

```c
pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT);
```

## Step 5 — A separate watchdog process

What if the controller hangs with the motor running? A thread inside the same process is not
enough, because a memory bug or a lock-up can take it down too. `dropkit-wd` is a **separate
process** at a **higher priority** (70) that shares only the register block:

```c
if (hb == last_hb && !hw->wd_tripped && hw->pump_enable && age > limit) {
    __atomic_store_n(&hw->wd_tripped, 1, __ATOMIC_RELEASE);     // latch first: the hardware obeys it
    __atomic_store_n(&hw->pump_enable, 0, __ATOMIC_RELEASE);    // open the motor relay
    __atomic_store_n(&hw->clamp_closed, 1, __ATOMIC_RELEASE);   // close the line clamp
}
```

It is armed whenever the motor relay is closed, including while the plunger backs off after an
alarm. Only the watchdog writes `wd_tripped`; an operator `reset` merely asks it to release the
latch. The latch survives a controller restart.

**Try it.** Restart the watchdog with its default 10 ms timeout and start a controller that
accepts test commands:

```sh
kill $WD; wait $WD; ./dropkit-wd & WD=$!; sleep 1
./dropkitd $T0 -F & DK=$!; sleep 1
echo "start 10" > /dev/dropkit; sleep 5          # the pump must be RUNNING: the watchdog arms on the relay
echo "hang 300" > /dev/dropkit; sleep 1          # freeze the control loop for 300 ms
cat /dev/dropkit                                 # alarm=WATCHDOG, relay=open, clamp=CLOSED, watchdog=TRIPPED
echo "start 10" > /dev/dropkit                   # refused (Resource busy) while the latch is set
echo reset > /dev/dropkit                        # EINPROGRESS: asks the watchdog to release the latch
sleep 1; echo reset > /dev/dropkit; cat /dev/dropkit   # watchdog=ok, state=IDLE
kill $DK $WD $HW; wait
```

The watchdog prints `heartbeat stale for ~10–12 ms -> MOTOR RELAY OPENED`. Scripted versions:
`./dropkitd $T0 -t 25 -r 10 -H 300@15` (scenario 11) and scenario 11b, which restarts the
controller after the trip and shows that the new one refuses to start.

## Step 6 — Give the command path its own process

The resource manager in Step 3 lives inside `dropkitd`. A bug in its message handling shares
an address space with the 1 ms loop. QNX makes splitting it cheap, because a "device" is just a
server that receives messages. Note what moves and what does not: `dropkit-comm` takes over
`/dev/dropkit` and the client connections; command parsing and validation stay in `dropkitd`.

The controller publishes a named channel and validates everything it receives:

```c
name_attach_t *att = name_attach(NULL, "dropkit-ctl", 0);   // /dev/name/local/dropkit-ctl
for (;;) {
    struct _msg_info info;
    int rcvid = MsgReceive(att->chid, &u, sizeof u, &info);
    if (rcvid == 0) {                       // pulse: a client went away
        if (u.p.code == _PULSE_CODE_DISCONNECT) ConnectDetach(u.p.scoid);
        continue;
    }
    if (u.type == _IO_CONNECT) { MsgReply(rcvid, EOK, NULL, 0); continue; }  // name_open()
    // DK_MSG_CMD: the declared length must fit both the text field and info.msglen,
    // otherwise MsgError(rcvid, EBADMSG); then check, act, reply with an errno
}
```

`dropkit-comm` is a separate process that owns `/dev/dropkit` and only forwards bytes, with a
bounded wait so a stuck controller cannot hang every client:

```c
if (coid == -1) coid = name_open("dropkit-ctl", 0);
uint64_t tmo = 200000000;                                       // 200 ms
TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_SEND | _NTO_TIMEOUT_REPLY, NULL, &tmo, NULL);
MsgSend(coid, &msg, sizeof msg, &reply, sizeof reply.err);
return reply.err;                                               // the writer's write() fails with it
```

Every command carries `@<sequence> <client CLOCK_MONOTONIC ms>`. The controller keeps the last
accepted sequence number and refuses anything not newer (`EALREADY`), a jump of more than an
hour of microseconds (`ERANGE`, so one bad number cannot lock the channel), older than 500 ms or
more than 100 ms ahead (`ETIMEDOUT`), or without the envelope (`EACCES`). `start` and `bolus`
are then checked against the selected drug-library entry (`EPERM`); an accepted bolus adds
that entry's bolus rate on top of the basal. A **`stop`** is accepted whatever its envelope
(stale, replayed, missing or malformed) as long as the command path is up: refusing the safe
direction would be the wrong failure. `dropkit-ctl` adds the envelope.

**Try it.**

```sh
./dropkit-hwsim & HW=$!; sleep 1
./dropkit-wd $WT & WD=$!
./dropkitd $T0 -s -X & DK=$!; sleep 1
./dropkit-comm & CM=$!; sleep 1
./dropkit-ctl start 10              # accepted
./dropkit-ctl -a 5000 bolus 0.1     # REJECTED: Connection timed out (5 s old)
./dropkit-ctl -s 1 bolus 0.1        # REJECTED: Operation already in progress (old sequence)
echo "bolus 0.1" > /dev/dropkit     # REJECTED: Permission denied (no envelope)
kill -9 $CM                         # the pump keeps running: cat /dev/dropkit fails, nothing else
./dropkit-comm & CM=$!; sleep 1     # reconnects with name_open(); status shows the same run
./dropkit-ctl status
./dropkit-ctl -a 5000 -s 2 stop     # stale and old, but accepted: stop
kill $CM $DK $WD $HW; wait
```

Scenario 27 of `run_demo.sh` does the same and records the replies.

## Step 7 — Measure everything

```sh
sh run_demo.sh ./ ./results/run1 60
cat ./results/run1/summary.txt
```

Thirty scenarios run in about 35–40 minutes (`DK_ONLY="18 19"` picks a subset). On QEMU without
KVM, prefix the command with `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200`:
scenario 00 still shows the timing guard at its defaults, and scenarios 11 and 11b keep the
default 10 ms watchdog. The script ends with `failed scenarios: none` (exit status 0) when every
process ran and every scenario produced its report. It does not judge the results: read each
report (which alarm, how much volume) against the tables in the README. The scenarios are:

- the timing guard at its default threshold (00);
- accuracy, closed loop vs open loop (01–03);
- timing under load on every CPU (04);
- priority inversion with and without priority inheritance (05, 06);
- five fault injections: occlusion, air, runaway, free flow and controller hang (07–11), and the
  watchdog latch surviving a controller restart (11b);
- start-up with and without fast start, low-rate accuracy after a calibration prime (12–17);
- occlusion release with and without plunger back-off, free flow with and without the clamp
  (18–23);
- boluses at capped rates and an over-limit request (24–26); the command path (27);
  `test_core` on the target (28).

Each scenario produces a `.report`, a 1 Hz `.csv` and the console output (`.out`); 11b produces
two of each, 27 adds `.ctl.txt`, and 28 produces only `28_test_core.txt`.

How to read the accuracy lines:

- The simulated syringe is 1.5 % undersized. Open loop (`02`) therefore reads about −1.5 %.
- Closed loop (`01`, `03`) learns `syringe_gain_estimated ≈ 0.985` from the flow sensor and
  cancels most of the error. In 60 s runs the result varies by a few tenths of a percent from
  run to run; `test_core` gives the spread over 10 seeds.
- `accuracy.trumpet_XXs` is the worst mean-flow error over windows of XX seconds, in the style
  of IEC 60601-2-24 trumpet curves (which use minutes, not seconds).

## Where to go next

- Replace `dropkit-hwsim` with a real driver: keep the `dk_hw_t` contract and fill it from
  GPIO/PWM and SPI or I²C sensors. For a Raspberry Pi 4, `make qnx ARCH=aarch64le` should build
  (we have not tested it).
- Move the safety supervisor into its own process, split the shared register block so each
  writer owns its part, and give the watchdog a read-only view of the controller's outputs.
- Drop root privileges with `procmgr_ability()`, add a restart supervisor, and look into CPU
  budgets for the comm process (check what your QNX 8.0 release offers, e.g. adaptive
  partitioning).
- Read the QNX docs on resource managers, pulses, `TimerTimeout()` and
  `pthread_mutexattr_setprotocol()`.
