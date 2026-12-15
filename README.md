# DropKit — precision dosing control on QNX 8.0

> **Test status: QEMU TCG simulation (no KVM), one run per condition, not verified on real hardware.**
> The pump, sensors and line are simulated. Not a medical device.

**DropKit is an open reference design for the real-time core of a precision liquid-dosing
machine — any system that must meter a fluid through a compliant line and stay safe when
that line blocks.** We prove it where the stakes are clearest, in medicine: an infusion
pump, a syringe driver, or the agent-delivery part of an anesthesia workstation. But the
structure is not medical. A metering actuator, a compliant line that stores pressure while
it is blocked, and a release that must not turn into an uncontrolled bolus recur wherever
liquid flow is dosed precisely — chemical-process dosing, refinery additive injection,
analytical instruments, and semiconductor chemical dispense. DropKit is the medical proof
of a general liquid-flow control core. This is a design claim, not a validation claim: the
control and supervision structure transfers; the plant model, sensors, and safety case must
be re-validated per domain.

> Two recorded runs, two number pairs: the video and Try-it-out replay show the live
> console run (65.74 µL stop-only vs 2.18 µL stop + relief, scenarios #19/#18); the tables
> below show the archived Run 7 (65.80 µL vs 2.28 µL). Same scenarios, separate executions,
> one run per condition, simulated outlet volume over 20 s after release.
It drives a (simulated) syringe in 0.05 µL steps and closes a loop on the delivered volume,
estimated from the encoder and a flow sensor. It stops the motor when the line is occluded, air
gets in, the motor runs away, fluid free-flows, the sensors stop updating, or the controller
itself hangs. After an occlusion it backs the plunger off so that much less of the stored
pressure reaches the line as a bolus when it opens, and on uncontrolled flow it closes a line
clamp. Rates and boluses
are checked against a drug-library entry, commands carry a sequence number and a timestamp, and
a start-up self-test checks the library CRC and the hardware/software versions.

It runs on **QNX SDP 8.0**. It uses the parts of QNX that make this kind of machine possible:
a **resource manager** (`/dev/dropkit`), **pulse-driven periodic timers**, **priority-inheriting
mutexes**, **message passing** (`name_attach` / `MsgSend`) with priority propagation, **CPU
runmasks**, and **process isolation** for a separate **watchdog process** and for the
**communication process**, which can crash and restart while the pump keeps running.

> ⚠️ **NOT A MEDICAL DEVICE.** The pump, flow sensor, pressure sensor and air detector are
> **simulated** (`dropkit-hwsim`). DropKit is an educational and engineering demo of the
> real-time and safety patterns such devices need. Do not connect it to a patient or to real
> fluid-delivery hardware.

---

## Why this needs a real-time OS

| What the machine must do | What goes wrong on a general-purpose OS |
|---|---|
| Run the dose loop every **1 ms**. At 100 mL/h the motor makes 555 microsteps/s, so each tick's step budget matters. | A late tick bunches steps together. Flow pulses and the delivered volume drift from the programme. |
| Detect occlusion, air or a runaway motor and **cut the motor within a bounded time**. | Detection latency becomes "usually fast". Safety arguments need a worst case, not an average. |
| Keep a **low-priority logger or UI from blocking** the control loop when they share data. | Priority inversion, the Mars Pathfinder bug: a medium-priority task starves the lock holder, and the control loop waits. |
| Survive a **hung controller**. | Without a separate, higher-priority supervisor process, a stuck loop leaves the motor running at its last command. |

DropKit turns each row into a measurement. The scripted scenarios in `scripts/run_demo.sh`
log the tick-interval jitter, late wake-ups, the time the control thread waited for the shared
mutex, delivered-volume error, and fault-to-safe-state latency. They also run the
priority-inversion experiment with and without `PTHREAD_PRIO_INHERIT`. So far DropKit has only
been measured on an **emulated** QNX target (QEMU without KVM): the timing rows are therefore
not yet demonstrated on real hardware (see Results).

## Architecture

```mermaid
flowchart LR
  subgraph HW["dropkit-hwsim  (prio 80, 1 ms pulse timer)<br/>simulated physical world"]
    M[stepper + encoder] --> L[compliant line<br/>+ resistance]
    L --> FS[flow sensor<br/>σ 0.3 µL/s]
    L --> PS[pressure sensor]
    L --> AD[air detector]
  end
  subgraph D["dropkitd"]
    C["control thread<br/>SCHED_FIFO 63<br/>1 ms timer PULSE"]
    N["dropkit-ctl channel<br/>name_attach, validates<br/>seq / age / drug limits"]
    G["logger thread<br/>prio 10, 1 Hz CSV,<br/>prints console events"]
    C <-- "PI mutex" --> G
    N <-- "PI mutex" --> C
  end
  K["dropkit-comm<br/>owns /dev/dropkit<br/>(separate process)"]
  K -- "MsgSend" --> N
  W["dropkit-wd<br/>prio 70, 2 ms"]
  SHM[("shared registers<br/>/dropkit_hw")]
  C -- "rate cmd, relay, heartbeat" --> SHM
  SHM -- "encoder, flow, pressure, bubble" --> C
  HW <--> SHM
  W -- "heartbeat stale → open relay" --> SHM
  U["operator / UI<br/>dropkit-ctl, cat"] -- "open/read/write<br/>(message passing)" --> K
```

- **`dropkit-hwsim`** owns the shared register block. It advances the physics every millisecond
  at a priority above the controller, as real hardware keeps moving whatever the software does.
  It also applies injected faults.
- **`dropkitd`** is the controller. Its control thread is woken by a `timer_create()` timer that
  delivers a **pulse** to a private channel. The pulse carries the thread's priority, so
  `MsgReceivePulse()` runs the loop at exactly that priority. Each tick does the following:
  1. reads one consistent sensor sample (encoder, flow, pressure, bubble detector) through a
     sequence lock, and notes whether the hardware published a fresh one;
  2. fuses the measurements (below);
  3. runs the safety supervisor;
  4. integrates the programmed volume and closes a PI loop on the volume error;
  5. writes the step rate and the relay state, and bumps the heartbeat.

  The control thread never does console or file I/O: it formats events into a ring buffer that
  the low-priority logger thread prints.
- **`/dev/dropkit`** is a QNX resource manager. Any program, or the shell, controls the pump
  with plain `open/read/write`: `cat /dev/dropkit`, `dropkit-ctl start 10`.
  The server thread receives at the client's priority (QNX message-driven priority). The
  command handlers in `dropkitd` (`/dev/dropkit` write and the message channel) then drop to the
  I/O priority before taking the shared lock, so a high-priority client cannot run commands above
  the control loop. Status reads (`io_read`) drop too. The separate `dropkit-comm` process does
  not drop its priority yet (see Limitations).
  By default `dropkitd` serves it itself. With `dropkitd -X`, a separate **`dropkit-comm`**
  process owns `/dev/dropkit` and forwards each request to the controller's `dropkit-ctl`
  channel with `MsgSend`. All validation stays in the controller; the comm process only carries
  bytes, so killing it (scenario 27 does `kill -9`) leaves the control loop untouched.
- **Commands** can be required (`-s`) to carry `@<sequence> <client CLOCK_MONOTONIC ms>`:
  replayed, out-of-order, stale (> 500 ms old, or more than 100 ms ahead) commands, and
  sequence numbers that jump more than an hour of microseconds ahead, are rejected. `start` and
  `bolus` are checked against the selected drug-library entry. A **`stop`** is accepted whatever
  its envelope says (stale, replayed, missing or malformed), as long as the command path is up:
  refusing the safe direction would be the wrong failure. A write must be one line: no embedded
  NUL, no second command, at most four short words.
  `dropkit-ctl` adds the envelope. Test commands (`fault`, `hang`, `loop`) are refused unless
  `dropkitd` runs with `-F`.
- **`dropkit-wd`** is a separate process at priority 70. It watches the controller's heartbeat.
  If the heartbeat goes stale for more than 10 ms while the motor relay is closed (infusing, or
  backing off after an alarm), it sets its latch, opens the relay and closes the clamp. The
  latch is written by the watchdog only and is obeyed by the (simulated) hardware whatever the
  controller writes; it survives a controller restart (scenario 11b), and only the watchdog
  releases it, after an operator `reset` and with a live controller: the first `reset` asks for
  the release (`EINPROGRESS`), a second one clears the alarm once the latch is open. `dropkitd`
  refuses to start without a live watchdog heartbeat, and stops the pump (WATCHDOG_LOST) if the
  watchdog stops running while the motor may move (`-W` overrides both for bench use). Limits: it is a
  process on the same OS and CPUs, not a hardware watchdog, and the shared register block is
  writable by every DropKit process (see Limitations).
- **`dropkit-load`** generates competing load for timing and priority-inversion experiments.

### QNX techniques used and where

| QNX feature | Where | Why it matters here |
|---|---|---|
| Periodic timer → **pulse** on a private channel | `src/app/dk_plat.c` `dk_timer_start()` / `dk_timer_wait()` | The 1 ms wake-up. The pulse priority sets the receiving thread's priority. Its jitter on real hardware is not yet measured (emulator only). |
| `ClockCycles()` + `SYSPAGE_ENTRY(qtime)->cycles_per_sec` | `dk_plat.c` `dk_now_ns()` | Fine timestamps for jitter and latency. Command timestamps between processes use `CLOCK_MONOTONIC` instead (`dk_mono_ms()`). |
| **Resource manager** (`resmgr_attach`, `iofunc_*`, `dispatch_*`) | `src/app/dropkitd.c` `run_resmgr()`, `io_read()`, `io_write()` | The device appears in the pathname space as `/dev/dropkit`. POSIX clients need no custom library. |
| Message-passing **priority inheritance** | `/dev/dropkit` server thread, `dropkit-ctl` channel | The receive happens at the client's priority; the command handlers then drop to the I/O priority (`pthread_setschedprio`) so no client command outranks the control loop. Status reads (`io_read`) drop too; the separate `dropkit-comm` does not drop. |
| `PTHREAD_PRIO_INHERIT` mutex | `dropkitd.c` `main()`, `-n` switches to `PTHREAD_PRIO_NONE` | Meant to bound the time the control loop waits for the logger. Scenarios 05 and 06 measure that wait directly (`control.lock_wait_max_us`). On the emulator the waits were much longer without inheritance in both runs, but these are single uncontrolled observations, not an effect size (Results). |
| `SCHED_FIFO` priorities + `ThreadCtl(_NTO_TCTL_RUNMASK)` | `dk_plat.c` `dk_thread()`, `dk_set_prio()`, `dk_pin_cpu()` | A fixed-priority plan by criticality, not pure rate-monotonic: hwsim 80 (the "physics") > watchdog 70 (2 ms, but must preempt a runaway controller) > control 63 > load 30 > logger and I/O 10. The report records the priority and policy the control thread actually got, and whether pinning succeeded. No formal schedulability analysis. |
| **Process isolation** + POSIX shared memory | `dropkit_wd.c`, `dk_plat.c` `dk_hw_map()` | The watchdog shares only the register block with the controller, so a hang or crash of the controller cannot stop it; the hardware model obeys the watchdog latch. A controller that deliberately wrote the block could still interfere (no per-writer protection). `dropkitd`, `dropkit-hwsim` and `dropkit-wd` call `mlockall()` (a failure is only a warning). |
| `name_attach` / `name_open` / `MsgSend` / `MsgReply`, `_PULSE_CODE_DISCONNECT` | `dropkitd.c` `msg_thread()`, `dropkit_comm.c` | The communication process is a separate address space. It can be killed and restarted (it reconnects with `name_open`) without touching the control loop. The receiving thread runs at the sender's priority. |

## Precision measurement: how DropKit knows how much it delivered

A stepper pump knows how many steps it made, but not how much fluid each step pushed. The real
syringe bore, plunger stiction and tolerances bias every step. DropKit's simulated syringe is
**1.5 % smaller than its label**, a realistic tolerance. Open loop, the pump under-delivers by
1.5 %, forever.

A thermal MEMS flow sensor is unbiased but noisy. DropKit models σ = 0.3 µL/s per 1 ms sample,
which is larger than the signal at 1 mL/h (0.28 µL/s).

DropKit fuses the two signals:

1. **Auto-zero.** The pump is held off for 2 s before every start. The sensor offset is learned as
   a time-weighted mean while the true flow is known to be zero. The two 1 s halves must agree
   (0.05 µL/s, 0.5 mmHg), so a line that is still draining is refused and the zero is retried.
2. **Fast start.** A syringe drive has slack (lead-screw backlash, plunger stiction; 15 µL in the
   model) that moves no fluid. At 1 mL/h that is 54 s of nothing. DropKit drives at 60 mL/h until
   the line pressure rises 1.5 mmHg (10 ms filter), starts the dose clock there, and counts the
   fluid already in the line as delivered.
3. **Gain learning.** Three seconds after the line is live, the ratio of (sensor volume + change of
   the volume stored in the line's compliance) to encoder volume over a 20 s exponential window
   estimates the real µL/step (`g_hat`). It learns only at ≥ 10 mL/h: below that, the residual
   zero error after a 2 s auto-zero (about 0.01 µL/s) would bias the gain by more than 0.3 %.
   For low rates, run a short **calibration prime** at 20 mL/h first (`-G 20:30`); the gain is a
   property of the syringe, not of the rate, and is kept.
4. **Volume loop.** The delivered volume estimate is encoder steps × nominal µL/step × `g_hat`.
   A PI loop drives it onto the programmed volume integral. The correction is capped at
   +10 % of the target rate plus 0.05 µL/s (0.18 mL/h), so a deficit can still be made up at
   very low rates: at 1 mL/h the cap is +28 % of the rate, at 0.5 mL/h +46 %, at 10 mL/h +12 %.
5. **Independent channel.** The raw flow-sensor volume is also integrated on its own. It is
   checked against the programme to catch faults the encoder cannot see, such as free flow.

The report measures the result against the simulator's ground truth. The ground truth is never
an input to the control law (`dk_ctrl_tick`); `dropkitd` reads it only for the report, the CSV
log and the scripted bolus bookkeeping. It uses an **IEC 60601-2-24-style trumpet analysis**: the worst mean-flow error over
2/5/11/19/31-second observation windows. The standard uses minutes; seconds keep a demo run
short.

## Safety supervisor

| Hazard | Detection (every 1 ms tick) | Action |
|---|---|---|
| Downstream occlusion | Pressure > 300 mmHg, **or** an early mismatch: the encoder volume moves while the flow sensor sees < 25 % of it over 1 s. The early check needs > 2 µL of steps per second, so it acts only above about 7 mL/h; at 1 mL/h the independent flow channel (UNDER_INFUSION) caught a simulated occlusion injected 30 s after start after 24 s | Forward drive stopped **in the same tick**, alarm latched. Then the plunger backs off by the volume stored in the line (pressure rise × the set's nominal compliance), so much less is released when the line opens. The back-off is supervised by the watchdog and stops after 2 s even if the motor does not move |
| Air in line | Air detector active ≥ 5 ms (one sample counts for at most 2 periods) | Motor stopped, line clamp closed |
| Over-infusion / runaway motor | Fused volume > programme + (2 % + 5 µL), or sensor volume > programme + 2× that. The margin grows with the volume already given, so detection gets slower late in a long infusion (see Limitations) | Motor stopped, line clamp closed (the motor alone cannot stop a siphon) |
| Free flow | Flow sensor > 1.5 µL/s while the pump is not driving (after 3 s settle); auto-zero refuses a moving line. While the pump runs, the independent sensor-volume check catches it as OVER_INFUSION | Motor stopped, line clamp closed |
| Under-infusion / no line | Sensor volume < 50 % of the programme after 30 s; or no pressure after 60 µL of fast start, or after 10 s of fast start (motor not moving) | Motor stopped |
| Sensors not updating | No new consistent sensor sample for 20 consecutive ticks **and** 20 ms (`-S ms`; one sample counts for at most 2 periods, so queued ticks after a stall do not count as time) | Motor stopped (SENSOR_STALE) |
| Watchdog not running | No watchdog heartbeat for 200 ticks and 0.2 s while infusing | Motor stopped (WATCHDOG_LOST) |
| Programming error | Rate above the drug's limit, bolus above its limit or for a no-bolus entry | Command rejected (`EPERM`). An accepted bolus adds the entry's bolus rate on top of the basal (slow-push limit for that entry); the PI correction still applies on top |
| Bad command | Replayed/out-of-order sequence number, sequence jump > 1 h of µs, timestamp > 500 ms old or > 100 ms ahead, no envelope in strict mode, malformed numbers, more than one line or an embedded NUL, over-long writes | Command rejected (`EALREADY`, `ERANGE`, `ETIMEDOUT`, `EACCES`, `EINVAL`, `E2BIG`); `stop` is the exception and is accepted whatever its envelope |
| Corrupted library or mismatched parts | Start-up self-test: drug-library CRC against the release value, hardware protocol version, hwsim software version | `start` refused (`EIO`) |
| Timing failure | 3 consecutive ticks later than 1.5 × period, or one single interval longer than 10 periods (`-T n`; `-T 0` disables both for emulated targets) | Motor stopped (TIMING) |
| Controller hang or crash | `dropkit-wd`: heartbeat stale > 10 ms (`-t us`) while the relay is closed | Watchdog latches, opens the relay and closes the clamp. The controller latches WATCHDOG when it resumes and keeps the clamp closed. On `SIGTERM`/`SIGINT` the control thread writes the safe state (relay open, clamp closed) as its last output before `dropkitd` exits |

Alarms latch. `reset` is refused without a fresh sensor sample (`EIO`) and while the controller's
own sensors still show the hazard (air at the detector, flow with the pump off, pressure more than
50 mmHg above the zero). At high rates an alarm that closes the clamp traps that much pressure
between plunger and clamp; then `reset` backs the plunger off behind the closed clamp first
(`EINPROGRESS`) and the operator repeats `reset` (`test_core`: 100 mL/h, +54.5 mmHg trapped →
−1.6 mmHg after the back-off). A back-off stops at once if the motor moves forward. Any alarm
also restores the syringe-gain estimate to its value at the start of the run, because the fault
was inside the estimator's window. An occlusion that persists after the back-off is caught again
on the next start.

## Results

<!-- RESULTS:BEGIN -->
Measured by `scripts/run_demo.sh`.

### Evidence that it builds and runs on QNX 8.0

| What | Where to look |
|---|---|
| Built with the QNX SDP 8.0 toolchain (`qcc -Vgcc_ntox86_64`), 0 warnings | [`results/qnx800-qemu-tcg-run7/build-qnx-v5.4.log`](results/qnx800-qemu-tcg-run7/build-qnx-v5.4.log) |
| Target is QNX 8.0.0 x86_64: `uname -a` → `QNX noname 8.0.0 2026/10/30-09:10:05EDT x86pc x86_64` | [`qnx-serial-run7.log`](results/qnx800-qemu-tcg-run7/qnx-serial-run7.log) lines 28 and 409 |
| Every scenario ran on that target: `failed scenarios: none`, then each report (`platform QNX 8.0.0 x86pc`) | same log, line 406 onwards |
| QNX APIs in the code (pulse timer, resource manager, message passing, PI mutex, runmask) | "QNX techniques used and where" above |

### On QNX 8.0 (reference run 7)

[`results/qnx800-qemu-tcg-run7/`](results/qnx800-qemu-tcg-run7/): DropKit v5.4 (sw 1.3.4) on
QNX 8.0.0 x86_64 in QEMU 8.2.2 **without KVM** (pure emulation), 4 vCPUs, 2 GB, one boot, every
scenario. The folder holds the serial console log (every report), the `make qnx` log (0
warnings) and the host test output. Ground truth comes from the simulated plant, which the
controller never reads.

**Run conditions.** Each scenario ran **once**, under emulator settings, with these exceptions:

| Scenarios | Timing guard | Watchdog timeout | Sensor-stale time |
|---|---|---|---|
| 00 | default (3 late ticks in a row, or one gap > 10 periods) | 100 ms | 20 ms (default) |
| 11, 11b | off (`-T 0`) | 10 ms (default) | 200 ms |
| all others | off (`-T 0`) | 100 ms (10× default) | 200 ms (10× default) |

Command: `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200 sh run_demo.sh ./ /tmp/res 60`;
`run_demo.sh` itself applies the exceptions for 00, 11 and 11b.
Times called "after Start" count from the start command. The reports' own `startup.*` and
`alarm.at_run_s` times count from motor start, which comes 2 s later (auto-zero). `failed scenarios: none` means every process ran and wrote its report;
whether a scenario behaved as intended is read from its report (below), the script does not
assert it. Fault times are measured with the fault injected 13–15 s after start (see
Limitations: detection slows down later in a long infusion).

| Scenario on QNX 8.0 | Result |
|---|---|
| 00 Timing guard, default threshold | TIMING alarm 0.012 s after motor start, 0.000 µL delivered (largest wake-up deviation over the 20 s run: 58.9 ms) |
| 01 / 02 Dose error 10 mL/h, 60 s, closed / open loop | **−0.10 %** / −1.76 % (learned gain 0.98611, true 0.985) |
| 03 Dose error 100 mL/h, 60 s, closed loop | −0.30 % (gain 0.98455) |
| 04 Same as 01 with every CPU loaded by a lower-priority hog, **timing guard off** | +1.76 %, no alarm only because the guard was off: largest wake-up deviation 69.9 ms (one such gap trips TIMING at the default). The stalls disturbed the gain estimate (0.97304 vs 0.985), so the pump over-delivered |
| 05 / 06 Priority inversion: logger holds the mutex 2 ms, mid-priority hog on the same CPU | longest wait of the control thread for the mutex: 2.6 ms with priority inheritance, 43.3 ms without (one run each, see below) |
| 12 / 13 Start-up 1 mL/h, fast start / plain | see the start-up table below (same metrics, counted from Start) |
| 14–17 Low rate after a 30 s calibration prime, 120 s | 0.5 mL/h +1.01 %, 1 mL/h +0.47 %, 2 mL/h +0.65 %, 5 mL/h +0.24 % |
| 14–17 Worst 30 s block (the first block includes start-up) | 0.5: −19.5 … +1.5 %; 1: −3.5 … +0.7 %; 2: −0.9 … +0.3 %; 5: −0.3 … +0.2 % |
| 14 Worst 2 s window at 0.5 mL/h | −99.6 %: for at least one 2 s window almost nothing was delivered (the log does not say when) |
| 07 Occlusion, 10 mL/h | onset → alarm **1.35 s** (step/flow mismatch, before the pressure limit); alarm → the simulated motor saw a non-forward command 0.77 ms later (one update of the 1 ms simulated hardware, not an actuator or QNX latency) |
| **18 / 19 Occlusion 100 mL/h, then the line is released** (7.00 s after the occlusion, 5.63 s after the alarm) | measured at the simulated outlet in the 20 s after release: **2.28 µL** with plunger back-off / **65.80 µL** without. Host test with a line 30 % softer than the controller assumes: 19.0 µL |
| 20 / 21 Same at 10 mL/h | 0.25 µL / 6.58 µL |
| 08 Air in line | onset → alarm **5.1 ms**, drive off 0.9 ms later |
| 09 Runaway motor | onset → alarm **115 ms** |
| 10 / 22 / 23 Free flow (5 µL/s siphon) while infusing | onset → alarm 3.02 / 3.04 / 2.99 s; measured at the simulated outlet after the alarm: **0.00 µL** with the clamp (22), **122.67 µL** without (23, `-K`) |
| 11 / 11b Controller hang (default 10 ms watchdog) | watchdog opened the relay at a heartbeat age of **11.9 / 12.0 ms** (polled every 2 ms); the restarted controller in 11b refused `start` (`EBUSY`): the latch survives the restart |
| 24 Bolus 1 mL, `generic` (bolus rate 200 mL/h on top of the 10 mL/h basal) | 18.0 s, **1001.9 µL** above basal (+0.19 %) |
| 25 Bolus 1 mL, `slowpush_demo` (bolus rate 60 mL/h on top of the 10 mL/h basal, about 70 mL/h in total) | 60.0 s, **1008.0 µL** above basal (+0.80 %); the bolus part ran at 60.5 mL/h |
| 26 Bolus 2 mL on `slowpush_demo` (limit 1 mL) | rejected (`EPERM`) |
| 27 Command path, separate `dropkit-comm` | stale (5 s) → `ETIMEDOUT`, replayed sequence → `EALREADY`, no envelope → `EACCES`, sequence `UINT64_MAX` → `ERANGE`, over drug limit (bolus 2 mL, start 150 mL/h) → `EPERM`, drug change while running → `EBUSY`. A stale (5 s), replayed `stop` sent while RUNNING returned success, and the next valid `start 10` was accepted, which the controller refuses while RUNNING: the stop took effect (its timing was not measured). `kill -9 dropkit-comm` while infusing: pump stayed RUNNING with no alarm; while comm was down `/dev/dropkit` did not exist, so no command, `stop` included, could reach the pump; a restarted comm process served it again |
| 28 `test_core` on the target | all tests passed |
| Every scenario | start-up self-test passed (library CRC 0xA258C16A, protocol 4, sw 1.3.4); control thread got SCHED_FIFO 63 as requested |

The occlusion time is split into two parts. **Onset → alarm** runs from the moment the simulated
line closes to the alarm latching. **Alarm → drive off** runs from the latch to the virtual motor
seeing a non-forward command; it is bounded by the simulated hardware's own 1 ms update, so it is
not an actuator or QNX latency.

**Start-up at 1 mL/h (12 / 13), counted from Start.** Same metrics for both; the runs have different lengths.

| Metric | 12 Fast start | 13 Plain start |
|---|---|---|
| Line live (fluid starts to reach the outlet) | 3.0 s | 65.7 s |
| 10 s mean flow within ±5 % | 20 s | 68 s |
| Run length (pump stopped at) | 40 s | 90 s |
| Delivered vs rate × time since Start | 9.98 of 11.11 µL (−10.2 %) | 9.05 of 25.00 µL (−63.8 %) |
| Delivered vs the pump's own dose clock | 9.98 of 10.29 µL (−2.9 %) | 9.05 of 24.44 µL (−63.0 %) |

Delivered volumes are measured at the simulated outlet after a 2 s drain. At 40 s after Start
the plain-start line was not yet live.

**Plain start (13).** Without fast start, the drive slack keeps fluid from moving for about a
minute at 1 mL/h. That is the reason fast start exists. In earlier runs (5, 5b, 6) the line was
declared live too early (19–33 s) on noisy pressure samples after emulator stalls; v5.4 counts
only consecutive fresh samples, and run 7 (63.7 s after motor start) matches the host model (62 s).

### Verification table (run 7)

Expected behaviour written before the run; observed values from `results/qnx800-qemu-tcg-run7/qnx-serial-run7.log` (line numbers).

| # | Expected | Observed | Verdict | Log |
|---|---|---|---|---|
| 00 | Default timing guard stops dosing on the emulated timebase | `final.alarm TIMING`, `alarm.at_run_s 0.012`, `dose.delivered_truth_ul 0.000` | as expected | 37, 453–456 |
| 07 | Occlusion at 10 mL/h caught by step/flow mismatch before 300 mmHg | `OCCLUSION`, onset → alarm 1352.22 ms, alarm → drive off 0.77 ms, 0.00 µL after the alarm | as expected | 113–117 |
| 11b | Watchdog latch survives a controller restart | first controller `WATCHDOG` (cut at 12.01 ms); restarted controller `start refused: Resource busy` | as expected | 172–175 |
| 18 / 19 | Back-off makes the release bolus much smaller | 2.28 µL vs 65.80 µL at the simulated outlet; both `OCCLUSION` after 1.37 s | as expected | 251–256, 266–270 |
| 22 / 23 | Clamp stops free flow after the alarm | 0.00 µL vs 122.67 µL after `OVER_INFUSION` (3.04 / 2.99 s) | as expected | 309–312, 322–325 |
| 27 | Bad envelopes refused; `stop` passes whatever its envelope; comm crash does not stop the pump | `ETIMEDOUT`, `EALREADY`, `EACCES`, `ERANGE`, `EPERM`, `EBUSY`; stale replayed `stop` accepted, next `start 10` accepted; state RUNNING after `kill -9`; `/dev/dropkit` missing while comm was down | as expected; `stop` cannot pass while comm is down | 366–402 |

`run_demo.sh` does not assert these verdicts; they were read from the reports.

**What emulation cannot show.** Under QEMU TCG the 1 ms loop sees deviations of tens of
milliseconds (every report lists them, together with the actual priority the control thread got).
Those numbers describe the emulator, not QNX. The priority-inversion pair points the expected way
in every run so far (run 5: 2.7 vs 43.2 ms, run 6: 2.8 vs 56.6 ms, run 7: 2.6 vs 43.3 ms), but each
is a single run, the logger's 2 ms hold is a wall-clock busy-wait, and runs without a forced
critical section also saw waits of 10–90 ms (13, 18). Treat it as a direction, not an effect size.
DropKit's own guards flagged the untrustworthy timebase: scenario 00 refused to dose. Run
`scripts/run_demo.sh` on KVM or real hardware to measure real QNX jitter.

Earlier runs: `results/qnx800-qemu-tcg-run1/` (every scenario stopped by the timing guard),
`run2/`, `run3/` (v3), `run4/` (v4), `run5/` (v5, with 5b on v5.1), `run6/` (v5.3: found the
false line contact under CPU load fixed in v5.4).

### Deterministic tests (`make test`, same core code, simulated ground truth)

`tests/test_core.c` drives the controller against the plant model tick by tick, with no OS
timing involved. It runs on the host and, as scenario 28, on the QNX target. Output:
[`results/qnx800-qemu-tcg-run7/results-host-test-v5.4.txt`](results/qnx800-qemu-tcg-run7/).

Volume error over 300 s after 20 s settling. "Closed + cal" runs a 30 s calibration prime at
20 mL/h first, with the same syringe.

| Rate | Open loop | Closed loop | Closed + cal | Worst 30 s window (closed + cal) |
|---|---|---|---|---|
| 0.5 mL/h | −1.07 % | −1.07 % | −0.05 % | −0.39 … +1.90 % |
| 1 mL/h | −1.40 % | −1.40 % | −0.10 % | −0.17 … +0.37 % |
| 2 mL/h | −1.47 % | −1.47 % | +0.11 % | +0.07 … +0.33 % |
| 5 mL/h | −1.49 % | −1.49 % | +0.05 % | +0.03 … +0.15 % |
| 10 mL/h | −1.49 % | +0.02 % | +0.30 % | +0.23 … +0.39 % |
| 100 mL/h | −1.50 % | −0.03 % | +0.07 % | +0.06 … +0.07 % |

Below 10 mL/h the closed loop does not learn the gain (see above), so without a calibration
prime it is no better than open loop. Across 10 random seeds, closed loop without calibration:
10 mL/h mean +0.04 %, sd 0.21 %, worst 0.39 %; 100 mL/h mean +0.00 %, sd 0.02 %, worst 0.04 %.
The 2 s sensor zero sets this limit.

| Start-up (slack 15 µL) | First 0.5 µL out | 10 s mean within ±5 % | Dose error of a 60 s infusion |
|---|---|---|---|
| 1 mL/h, fast start | 2 s | 19 s | −2.61 % |
| 1 mL/h, plain start | 58 s | 66 s | **−91.7 %** |
| 10 mL/h, fast start | 2 s | 13 s | −0.03 % |
| 10 mL/h, plain start | 7 s | 17 s | −9.20 % |
| 100 mL/h, fast start | 2 s | 12 s | −0.23 % |

Times count from motor start; the 2 s auto-zero comes before. The 10 s window makes 10 s the
shortest possible value.

| Occlusion (host test), released 5 s after the alarm | Onset → alarm | Volume in the line at the alarm | Measured at the simulated outlet after release |
|---|---|---|---|
| 100 mL/h, plunger back-off | 1.37 s | 66.0 µL (132 mmHg) | **2.3 µL** |
| 100 mL/h, no back-off | 1.37 s | 66.0 µL | 65.8 µL |
| 100 mL/h, back-off, real line 30 % softer than assumed | 1.36 s | 74.5 µL | 19.0 µL |
| 10 mL/h, back-off / no back-off | 1.35 s | 6.6 µL | 0.2 µL / 6.6 µL |

Free flow (5 µL/s siphon) while infusing 10 mL/h: OVER_INFUSION after 3.35 s; 25.7 µL was measured at
the simulated outlet before the alarm. In the 20 s after the alarm: **0.0 µL with the clamp, 102.6 µL
without**. Idle pump: FREE_FLOW after 0.20 s.

Bolus on a 10 mL/h basal: `generic` 1.00 mL at 200 mL/h took 18.0 s, 997.2 µL above basal
(−0.28 %); `slowpush_demo` 1.00 mL at its 60 mL/h bolus rate (on top of the basal) took 60.0 s, 1002.7 µL (+0.27 %).
Rejected: `slowpush_demo` 2.0 mL (limit 1.0), `nobolus_demo` any bolus, `generic` 300 mL/h
(limit 200). Commands: replay, out-of-order, 708 ms old, from the future, and unenveloped
commands were all rejected; a valid command after them was accepted. A table with one limit
changed by 1 mL/h fails the CRC self-test.

Other faults at 10 mL/h, injected 30 s after start: occlusion 1.37 s, air 5 ms, runaway 131 ms.
A 1.000 mL VTBI at 100 mL/h delivered 998.42 µL (−0.16 %). The stop command is accepted even when stale, replayed
or unenveloped; a sequence number near `UINT64_MAX` is rejected (`ERANGE`) and does not lock out
later commands.

Robustness (unit tests, added after review):

| Case | Result |
|---|---|
| Tick period alternating 0.4 / 1.6 ms, air in line | AIR_IN_LINE after 6 ms (bubble detection is time-based) |
| One 30 ms gap in the control loop | TIMING alarm (one gap > 10 periods trips, not only repeated late ticks) |
| Motor jammed during fast start | UNDER_INFUSION at 10 s (prime time limit) |
| Plunger back-off with a jammed motor | relief times out after 2 s, motor off, reported |
| Sensors frozen (no new hardware tick) | SENSOR_STALE after 20 ticks and 20 ms |
| 43 queued ticks after a 43 ms stall (first sample fresh, or also stale) | no alarm (one sample counts for at most 2 periods) |
| One bubble sample right after a 6 ms gap | no alarm (needs 5 ms of air) |
| Watchdog process lost while infusing | WATCHDOG_LOST, motor off |
| 100 mL/h air alarm, clamp closed | +54.6 mmHg trapped; `reset` backs the plunger off first → −1.5 mmHg, then `reset` passes |
| Runaway alarm after a calibrated start | syringe-gain estimate restored to its start value (0.98411) |
| Fast start: one 12 ms tick at +5 mmHg, or 40 stalled noisy samples with stale repeats | line not declared live; normal ticks then finish the prime (16.6 µL, slack 15) |
| Occlusion during a bolus | bolus reported ABORTED after 105.7 of 1000 µL |
| Sensor zero drifting 0 / 0.00001 / 0.0001 µL/s per s, 10 mL/h, 300 s | volume error −0.38 / −0.44 / −0.92 % |
| Occlusion at 1 mL/h | UNDER_INFUSION after 24 s (the early step/flow check needs ≥ ~7 mL/h) |
| 1 mL/h with a 50 µL deficit | commanded flow capped at +28 % of the rate |

The default plant has no zero drift; the drift rows show how much the 2 s auto-zero depends on
that assumption.
<!-- RESULTS:END -->

## Limitations, and what is built versus design-only

Built and measured: everything in the tables above, on the simulated pump. Not built, or only
partly:

- **Hardware.** Motor, encoder, flow and pressure sensors, air detector and line clamp are a
  numerical model (`dk_plant.c`). Its parameters (1.5 % syringe error, 15 µL slack, 0.5 µL/mmHg
  compliance, 2 mmHg per µL/s line resistance, sensor noise) are plausible orders of magnitude,
  not measurements of a real set. The controller assumes the same compliance as the model, so
  the back-off and gain results depend on knowing the set well (the "+30 % softer line" test
  shows what happens when it is wrong). The clamp is ideal: it stops flow in the tick it closes.
  The sensor zero only does a small random walk; a steady drift is not in the default model.
  `test_core` shows its effect: a drift of 0.0001 µL/s per s moves the 10 mL/h error from
  −0.38 % to −0.92 % over 300 s.
- **Timing.** Every QNX run so far is on QEMU without KVM. Jitter, late intervals, lock waits
  and the priority-inheritance comparison there describe the emulator. **Real-hardware timing is
  not measured.** The "motor stop after detection" times (~1 ms) are one period of the simulated
  hardware's 1 ms update, not an actuator or QNX latency. Under TCG even the simulated hardware
  process was starved for tens of ms at times, which is why emulator runs relax the sensor-stale
  time (`DK_SENSOR_STALE_MS=200`) as they relax the timing guard.
- **Priority-inversion experiment.** Scenarios 05/06 compare one run each, with a busy-wait
  critical section in the logger and a CPU hog on the control thread's CPU. They record the
  control thread's longest mutex wait, but not who preempted whom, and the emulator adds its own
  stalls. Repeated runs with a trace (System Profiler) are needed for a real effect size.
- **Scenario verdicts.** `run_demo.sh` reports `failed scenarios` only when a process fails or a
  report is missing. Whether a scenario behaved as expected (which alarm, how much volume) is read
  from its report and summarised in the tables above; the script does not assert it.
- **Drug library.** Three illustrative entries compiled into the binary. The CRC detects a
  corrupted table; it does not authenticate one. No library editor, versioning or soft limits.
- **Commands.** The envelope stops replayed, reordered and stale commands from a client on the
  same node (shared monotonic clock). There is no authentication or encryption, no check of the
  sender's credentials, and no network path. Parsing happens in `dropkitd` (the comm process
  only carries bytes), under the controller's lock, at I/O priority; status reads in `dropkitd`
  drop to the I/O priority too (`io_read`). Everything in `dropkit-comm` still runs at the
  client's priority. While `dropkit-comm` is down there is no `/dev/dropkit`, so no command,
  `stop` included, reaches the pump (scenario 27). A `stop` is accepted whatever its envelope;
  the reply means the controller acted on it, not that the motor stop was timed. The 200 ms IPC timeout in
  `dropkit-comm` covers send and reply, not `name_open()`, and the server does not handle
  unblock requests.
- **Communication process.** `dropkit-comm` exists on QNX only; the host build uses an
  in-process FIFO. Its status reads share one buffer, so two clients reading at the same moment
  can see a mixed snapshot.
- **Free flow while infusing** is caught by the volume channel after about 3 s. A faster
  flow-versus-steps detector was not built: it falsely alarms when the line relaxes after a
  bolus unless the compliance is known well.
- **Detection times depend on when the fault starts.** Over-infusion, runaway and free flow
  while infusing are checked against a volume margin of 2 % of everything programmed so far
  plus 5 µL (UNDER_INFUSION likewise uses a cumulative ratio). Every measured time here comes from
  a fault injected 15–30 s after start. By hand calculation, after one hour at 10 mL/h the
  margin is about 205 µL: a runaway would take about 4 s and a 5 µL/s siphon about 80 s, instead
  of 0.1 s and 3 s. A moving-window check was not built. At 1 mL/h an occlusion is caught by the
  pressure limit or the flow channel, which can take minutes.
- **Long low-rate infusions.** The independent sensor channel integrates the residual sensor
  zero error without bound. The longest test is 300 s; whether 0.5 mL/h runs for hours raise a
  false OVER_INFUSION is not tested.
- **Free flow with the pump idle** uses single raw samples (1.5 µL/s for 200 ms in a row); a
  slow siphon just above that level (about 5–7 mL/h) is unlikely to be caught. A filtered or
  volume-based check was not built.
- **Command priority.** Commands, including `stop`, are handled at the I/O priority (10). A
  CPU-bound task above 10 delays them; a `stop` pulse to the control thread's channel is
  design-only.
- **1 ms timer basis.** Both 1 ms timers use the default clock period; `ClockPeriod()` and timer
  tolerance are not set. The simulated hardware and the controller wake on the same tick, which
  is why the controller sometimes re-reads the sensor sample (`sensor_retries` in each report).
- **Low rates** need the calibration prime; without it they carry the syringe error (≈ −1.5 %).
  The early occlusion check is inactive below about 7 mL/h.
- **Watchdog and shared memory.** The watchdog is a process on the same OS and CPUs, with a
  simple heartbeat (no windowed or challenge-response check). All DropKit processes map the
  register block read-write (mode 0600, one user); a per-writer split with a read-only mapping
  for the controller's view of the watchdog is design-only.
- **Supervisor independence.** The safety checks run in the same thread and on the same state
  as the control law. A separate supervisor process or core is design-only.
- **Not used yet:** QNX adaptive partitioning, `procmgr_ability()` privilege reduction (all
  processes run as root), a restart supervisor (restarts in scenario 27 are scripted), structured
  `devctl()` commands, and System Profiler traces.
- **Platforms.** QNX: built and run on x86_64 (QEMU) only. `make qnx ARCH=aarch64le` for a
  Raspberry Pi 4 is expected to work but is **not tested**. Host: tested on Linux.
- **Bolus on top of the basal.** The drug entry's maximum rate is checked for the programmed
  rate only. A bolus adds its rate on top, so the total can exceed the entry's maximum
  (`generic`: 10 + 200 = 210 mL/h against a 200 mL/h limit).
- **Process.** No IEC 62304 lifecycle, hazard analysis or verification against IEC 60601-2-24
  (trumpet windows here are seconds, not minutes).

### Roadmap (not built)

- **Long low-rate fault tests.** Inject occlusion, runaway and free flow after hours at
  0.5–1 mL/h, where the cumulative margin and the sensor zero matter most.
- **Clearer stopped states.** Report separately whether the pump is stopped, whether pressure is
  still trapped in the line, and whether a restart is locked (watchdog latch, `reset` needed).
  Today these are spread over `state`, `alarm`, the pressure reading and `watchdog`.
- Real hardware (KVM or a board), repeated runs with System Profiler traces.

## Build and run

### Quick start (fresh clone)

```sh
git clone https://github.com/buildwithluan/dropkit && cd dropkit
make && make test                      # host (Linux, gcc): prints "RESULT: all tests passed"
source ~/qnx800/qnxsdp-env.sh && make qnx   # QNX 8.0 x86_64 binaries in build/qnx-x86_64/
```

Then put the binaries on a QNX 8.0 target (below) and run `sh run_demo.sh`.

### Requirements

- **QNX SDP 8.0** (QNX Neutrino 8.0; free non-commercial licence: [QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere)), on a Linux or Windows host.
  Toolchain: `qcc -Vgcc_ntox86_64` from the SDP (on `PATH` after `source qnxsdp-env.sh`); `make qnx` calls it.
- Host: Linux with `make` and `gcc` (for `make test`) and `qemu-system-x86_64` (tested: QEMU 8.2.2
  without KVM; use KVM for meaningful timing).
- A QNX 8.0 target. Tested on **x86_64 under QEMU** (no KVM), built with `mkqnximage`.
  `ARCH=aarch64le` (Raspberry Pi 4) should build but has not been tested.

### Build for QNX

```sh
source ~/qnx800/qnxsdp-env.sh          # sets QNX_HOST / QNX_TARGET and puts qcc on PATH
make qnx                               # → build/qnx-x86_64/{dropkitd,dropkit-hwsim,dropkit-wd,dropkit-load,
                                       #    dropkit-comm,dropkit-ctl,test_core}
make qnx ARCH=aarch64le                # → ARM64 targets (untested)
```

### Run on the target

Get `build/qnx-x86_64/` and `scripts/` onto the target. With a working network, `scp` into a
QEMU image made by `mkqnximage --type=qemu --ssh-ident=none` is simplest. In our image `sshd`
crashed, so we baked the binaries into the image and ran everything from the serial console.
In a `mkqnximage` working folder (paths shortened to `<repo>`):

```sh
# first time: mkdir ~/qnx-vm && cd ~/qnx-vm && mkqnximage --type=qemu --arch=x86_64 (CODELAB Step 0)
mkdir -p local/snippets
# local/snippets/data_files.custom: one line per file, copied to /data/dropkit in the image
[uid=0 gid=0 perms=0755] dropkit/dropkitd=<repo>/build/qnx-x86_64/dropkitd
#   ... same for dropkit-hwsim dropkit-wd dropkit-load dropkit-comm dropkit-ctl test_core
[uid=0 gid=0 perms=0755] dropkit/run_demo.sh=<repo>/scripts/run_demo.sh
# local/snippets/post_start.custom: runs at boot, prints the results to the serial console
cd /data/dropkit && DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200 sh run_demo.sh ./ /tmp/res 60
cat /tmp/res/summary.txt /tmp/res/*.report

source ~/qnx800/qnxsdp-env.sh && mkqnximage --build --noprompt
qemu-system-x86_64 -smp 4 -cpu max -m 2G -nographic -kernel output/ifs.bin \
  -drive file=output/disk-qemu.vmdk,if=ide -serial mon:stdio \
  -netdev user,id=net0 -device virtio-net-pci,netdev=net0 \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0
```

To run by hand instead, leave `post_start.custom` out and, as root in `/data/dropkit`:

```sh
./dropkit-hwsim &          # virtual pump + sensors (owns /dropkit_hw)
./dropkit-wd &             # separate watchdog process (dropkitd refuses to start without it);
                           #   on QEMU without KVM: ./dropkit-wd -t 100000 &
./dropkitd -s -X -F &      # controller; strict commands; no /dev/dropkit of its own;
                           #   -F accepts the test commands used below; on QEMU without KVM add -T 0 -S 200
./dropkit-comm &           # separate process that owns /dev/dropkit

./dropkit-ctl status                  # same as: cat /dev/dropkit
./dropkit-ctl drug slowpush_demo      # select a drug-library entry (pump idle)
./dropkit-ctl start 10 5              # 10 mL/h, stop after 5 mL (VTBI)
./dropkit-ctl bolus 0.5               # bolus at the entry's capped bolus rate
./dropkit-ctl -a 5000 bolus 0.1       # 5 s old → rejected (ETIMEDOUT)
./dropkit-ctl -s 1 bolus 0.1          # old sequence number → rejected (EALREADY)
./dropkit-ctl -a 5000 -s 2 stop       # stale and old, but a stop is accepted whatever its envelope
./dropkit-ctl start 10
./dropkit-ctl fault occlusion         # clamp the simulated line → OCCLUSION alarm, plunger backs off
./dropkit-ctl fault clear ; ./dropkit-ctl reset
./dropkit-ctl start 10 ; sleep 5      # the watchdog only arms while the motor relay is closed
./dropkit-ctl hang 300                # freeze the control loop 300 ms → watchdog cuts the relay
./dropkit-ctl reset                   # EINPROGRESS: asks the watchdog to release its latch
sleep 1; ./dropkit-ctl reset ; ./dropkit-ctl status   # alarm cleared, watchdog=ok
```

Without `-s`, plain `echo "start 10" > /dev/dropkit` also works; without `-X`, `dropkitd` serves
`/dev/dropkit` itself and `dropkit-comm` is not needed.

Commands: `start <mL/h> [VTBI mL]`, `stop`, `reset`, `drug <name>`, `bolus <mL>`, and with
`-F` only: `fault occlusion|air|freeflow|runaway|clear`, `hang <ms>`, `loop open|closed`.
Useful `dropkitd` options: `-d drug`, `-s`, `-A ms`, `-X`, `-F`, `-W`, `-T n`, `-Z` (no fast
start), `-B` (no plunger back-off), `-K` (no clamp), and for scripted runs `-t s -r mL/h
-G mL/h:s -f fault@s -C s -b mL@s -H ms@s`. In a scripted run without `-X`, `/dev/dropkit` is
served by its own thread. `dropkitd -h` lists them all.

### Reproduce all measurements

```sh
sh scripts/run_demo.sh ./ ./results/my-run 60     # bin dir, output dir, seconds per accuracy run
cat ./results/my-run/summary.txt
DK_ONLY="18 19" sh scripts/run_demo.sh ./ ./results/occl 60   # only some scenarios

# On an emulated target (QEMU without KVM), the timebase stalls for tens of ms. Keep scenario 00
# as the demonstration of the timing guard, and relax the guards for the others:
DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200 sh scripts/run_demo.sh ./ ./results/emu 60
```

### Host build (logic tests, no RTOS)

```sh
make && make test       # Linux (tested): builds the same sources with a POSIX timer fallback
```

On a host, the processes also run, with `/tmp/dropkit.ctl` as a FIFO instead of the resource
manager. Their timing numbers mean nothing without an RTOS, which is the point.

## Repository layout

```
src/core/   dk_ctrl.[ch]   controller, sensor fusion, safety supervisor (pure C, OS-free)
            dk_cmd.[ch]    drug library (illustrative values), command envelope, self-test
            dk_plant.[ch]  simulated syringe, slack, line, clamp, sensors
            dk_stats.[ch]  jitter histogram, trumpet analysis, steady-flow time
            dk_hw.h        shared register block layout
src/app/    dk_plat.[ch]   QNX platform layer (pulse timer, ClockCycles, runmask) + POSIX fallback
            dropkitd.c     controller process, /dev/dropkit resource manager, dropkit-ctl channel
            dropkit_comm.c separate communication process (QNX)
            dropkit_ctl.c  command-line client (adds sequence number + timestamp)
            dk_msg.h       comm ↔ controller message format
            dropkit_hwsim.c, dropkit_wd.c, dropkit_load.c
tests/      test_core.c    deterministic closed-loop tests
scripts/    run_demo.sh    scenario runner for the QNX target
docs/       CODELAB.md     step-by-step tutorial
results/    measured reports from the QNX target
```

## Licence

Apache License 2.0. See [LICENSE](LICENSE).
