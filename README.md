# DropKit — precision dosing control on QNX 8.0

**DropKit is an open reference design for the real-time core of a precision dosing machine:
an infusion pump, a syringe driver, or the agent-delivery part of an anesthesia workstation.**
It pushes an exact volume at an exact rate in 0.05 µL steps. It measures what really reaches
the line with a fused encoder plus flow-sensor estimate. It stops the motor in milliseconds
when the line is occluded, air gets in, the motor runs away, fluid free-flows, or the controller
itself hangs.

It runs on **QNX SDP 8.0**. It uses the parts of QNX that make this kind of machine possible:
a **resource manager** (`/dev/dropkit`), **pulse-driven periodic timers**, **priority-inheriting
mutexes**, **message-passing priority propagation**, **CPU runmasks**, and **process isolation**
for an independent **watchdog**.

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
| Survive a **hung controller**. | Without an independent, higher-priority supervisor, a stuck loop leaves the motor running at its last command. |

DropKit turns each row into a measurement. The scripted scenarios in `scripts/run_demo.sh`
log the tick-interval jitter, deadline misses, delivered-volume error, and fault-to-safe-state
latency. They also run the priority-inversion experiment with and without
`PTHREAD_PRIO_INHERIT` on the same hardware.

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
    R["/dev/dropkit<br/>resource manager"]
    G["logger thread<br/>prio 10, 1 Hz CSV"]
    C <-- "PI mutex" --> G
    R <-- "PI mutex" --> C
  end
  W["dropkit-wd<br/>prio 70, 2 ms"]
  SHM[("shared registers<br/>/dropkit_hw")]
  C -- "rate cmd, relay, heartbeat" --> SHM
  SHM -- "encoder, flow, pressure, bubble" --> C
  HW <--> SHM
  W -- "heartbeat stale → open relay" --> SHM
  U["operator / UI<br/>cat, echo"] -- "open/read/write<br/>(message passing)" --> R
```

- **`dropkit-hwsim`** owns the shared register block. It advances the physics every millisecond
  at a priority above the controller, as real hardware keeps moving whatever the software does.
  It also applies injected faults.
- **`dropkitd`** is the controller. Its control thread is woken by a `timer_create()` timer that
  delivers a **pulse** to a private channel. The pulse carries the thread's priority, so
  `MsgReceivePulse()` runs the loop at exactly that priority. Each tick does the following:
  1. reads encoder, flow, pressure and the bubble detector;
  2. fuses the measurements (below);
  3. runs the safety supervisor;
  4. integrates the programmed volume and closes a PI loop on the volume error;
  5. writes the step rate and the relay state, and bumps the heartbeat.
- **`/dev/dropkit`** is a QNX resource manager. Any program, or the shell, controls the pump
  with plain `open/read/write`: `cat /dev/dropkit`, `echo "start 10" > /dev/dropkit`.
  Because these are QNX messages, the server thread runs at the client's priority.
- **`dropkit-wd`** is a separate process at priority 70. It watches the controller's heartbeat.
  If the heartbeat goes stale for more than 10 ms while the pump is armed, it opens the motor
  relay. The relay stays latched open until an operator `reset`. A crashed, hung or
  mis-scheduled controller cannot prevent the cut.
- **`dropkit-load`** generates competing load for timing and priority-inversion experiments.

### QNX techniques used and where

| QNX feature | Where | Why it matters here |
|---|---|---|
| Periodic timer → **pulse** on a private channel | `src/app/dk_plat.c` `dk_timer_start()` / `dk_timer_wait()` | Deterministic 1 ms wake-up. The pulse priority sets the receiving thread's priority. |
| `ClockCycles()` + `SYSPAGE_ENTRY(qtime)->cycles_per_sec` | `dk_plat.c` `dk_now_ns()` | Cycle-accurate timestamps for jitter and latency measurement. |
| **Resource manager** (`resmgr_attach`, `iofunc_*`, `dispatch_*`) | `src/app/dropkitd.c` `run_resmgr()`, `io_read()`, `io_write()` | The device appears in the pathname space as `/dev/dropkit`. POSIX clients need no custom library. |
| Message-passing **priority inheritance** | `/dev/dropkit` server thread | A high-priority client's `write()` is served at its priority. A low-priority UI does not drag the server down. |
| `PTHREAD_PRIO_INHERIT` mutex | `dropkitd.c` `main()`, `-n` switches to `PTHREAD_PRIO_NONE` | Bounds the time the control loop can be blocked by the logger. Scenarios 05 and 06 show the difference. |
| `SCHED_FIFO` priorities + `ThreadCtl(_NTO_TCTL_RUNMASK)` | `dk_plat.c` `dk_thread()`, `dk_set_prio()`, `dk_pin_cpu()` | A rate-monotonic priority plan: hwsim 80 > watchdog 70 > control 63 > load 30 > logger and IO 10. |
| **Process isolation** + POSIX shared memory | `dropkit_wd.c`, `dk_plat.c` `dk_hw_map()` | The watchdog shares only the register block with the controller. A memory bug or hang in the controller cannot stop the watchdog. |

## Precision measurement: how DropKit knows how much it delivered

A stepper pump knows how many steps it made, but not how much fluid each step pushed. The real
syringe bore, plunger stiction and tolerances bias every step. DropKit's simulated syringe is
**1.5 % smaller than its label**, a realistic tolerance. Open loop, the pump under-delivers by
1.5 %, forever.

A thermal MEMS flow sensor is unbiased but noisy. DropKit models σ = 0.3 µL/s per 1 ms sample,
which is larger than the signal at 1 mL/h (0.28 µL/s).

DropKit fuses the two signals:

1. **Auto-zero.** The pump is held off for 2 s before every start. The sensor offset is learned as
   a time-weighted mean while the true flow is known to be zero. A moving line is refused.
2. **Gain learning.** After the line-compliance transient (2 s), the ratio of the sensor volume to
   the encoder volume over a 20 s exponential window estimates the real µL/step (`g_hat`). It only
   learns at ≥ 3.6 mL/h, where the sensor signal-to-noise ratio is adequate. Below that rate it
   keeps the gain learned earlier, for example during priming. The gain is a property of the
   syringe, not of the rate.
3. **Volume loop.** The delivered volume estimate is encoder steps × nominal µL/step × `g_hat`.
   A PI loop drives it onto the programmed volume integral, with the rate capped at +10 %.
4. **Independent channel.** The raw flow-sensor volume is also integrated on its own. It is
   checked against the programme to catch faults the encoder cannot see, such as free flow.

The report measures the result against the simulator's ground truth, which the controller never
reads. It uses an **IEC 60601-2-24-style trumpet analysis**: the worst mean-flow error over
2/5/11/19/31-second observation windows. The standard uses minutes; seconds keep a demo run
short.

## Safety supervisor

| Hazard | Detection (every 1 ms tick) | Action |
|---|---|---|
| Downstream occlusion | Pressure > 300 mmHg, **or** an early mismatch: the encoder volume moves while the flow sensor sees < 25 % of it over 1 s | Motor rate 0 + relay open **in the same tick**, alarm latched |
| Air in line | Air detector active ≥ 5 ms | Same |
| Over-infusion / runaway motor | Fused volume > programme + (2 % + 5 µL), or sensor volume > programme + 2× that | Same |
| Free flow | Flow sensor > 1.5 µL/s while the pump is not driving (after 3 s settle); auto-zero refuses a moving line and alarms after 5 s. While the pump runs, the independent sensor-volume check catches it as OVER_INFUSION | Same |
| Under-infusion | Sensor volume < 50 % of the programme after 30 s | Same |
| Timing failure | 3 consecutive ticks later than 1.5 × period (`-T n`; `-T 0` disables it for emulated targets) | Same |
| Controller hang or crash | `dropkit-wd`: heartbeat stale > 10 ms (`-t us`) | Watchdog opens the relay. The controller latches WATCHDOG when it resumes. |

Alarms latch. `reset` is refused while the physical cause (the injected fault) is still present.

## Results

Measured on QNX 8.0 by `scripts/run_demo.sh`.

<!-- RESULTS:BEGIN -->
**Reference run:** [`results/qnx800-qemu-tcg-run3/`](results/qnx800-qemu-tcg-run3/). The target is
QNX 8.0.0 x86_64 on QEMU **without KVM** (pure emulation), 4 vCPUs. The repo holds the full
serial console log, the `make qnx` log, and `uname`/`pidin info`.

| Scenario on QNX 8.0 | Result |
|---|---|
| Timing guard, default threshold | Emulated timebase stalls up to 102 ms → TIMING alarm, pump stopped at 0.98 s |
| Volume error 10 mL/h, open loop | −1.50 % (the 1.5 % undersized syringe, uncorrected) |
| Volume error 10 mL/h, closed loop | +0.58 % (trumpet 31 s window: +0.67 … +0.74 %) |
| Volume error 100 mL/h, closed loop | **+0.057 %** (learned syringe gain 0.98404 vs true 0.985) |
| Same, with all CPUs loaded at lower priority | +0.58 %, no alarm |
| Occlusion → motor stopped | **1.30 s** (step/flow mismatch, before pressure builds up) |
| Air in line → motor stopped | **4.0 ms** |
| Runaway motor → motor stopped | **119 ms** |
| Free flow while running → motor stopped | 2.61 s (independent sensor channel) |
| Controller hang → watchdog opens relay | **14.6 ms** after the last heartbeat |

Deterministic host tests (`make test`, same core code):

| Rate | Open loop | Closed loop |
|---|---|---|
| 1 mL/h | −1.51 % | −0.25 % |
| 10 mL/h | −1.50 % | −0.26 % |
| 100 mL/h | −1.50 % | +0.01 % |

Detection on the host: occlusion 1.34 s, air 4 ms, runaway 134 ms, idle free flow 201 ms;
1.000 mL VTBI delivered 999.58 µL.

**What emulation cannot show.** Under QEMU TCG, the 1 ms loop sees interval deviations of tens
of milliseconds. Those numbers describe the emulator, not QNX. The priority-inversion pair
(scenarios 05 and 06) is inconclusive for the same reason. DropKit's own guards flagged the
untrustworthy timebase: the default timing guard refused to run the pump in scenario 00. Run
`scripts/run_demo.sh` on KVM or on a Raspberry Pi 4 to measure real QNX jitter and the
priority-inheritance effect.

Earlier runs are in `results/qnx800-qemu-tcg-run1/` (every scenario stopped by the timing guard)
and `results/qnx800-qemu-tcg-run2/`.
<!-- RESULTS:END -->

## Build and run

### Requirements

- **QNX SDP 8.0** (free non-commercial licence: [QNX Everywhere](https://qnx.software/en/developers/get-started/qnx-everywhere)), on a Linux or Windows host.
- A QNX 8.0 target. Tested on **x86_64 under QEMU**, built with `mkqnximage`. A Raspberry Pi 4
  with the QNX 8.0 image works with `ARCH=aarch64le`.

### Build for QNX

```sh
source ~/qnx800/qnxsdp-env.sh          # sets QNX_HOST / QNX_TARGET and puts qcc on PATH
make qnx                               # → build/qnx-x86_64/{dropkitd,dropkit-hwsim,dropkit-wd,dropkit-load}
make qnx ARCH=aarch64le                # → Raspberry Pi 4 / ARM64 targets
```

### Run on the target

Copy `build/qnx-x86_64/` and `scripts/` to the target, for example with `scp` into a QEMU
image made by `mkqnximage --type=qemu --ssh-ident=none`. Then run as root:

```sh
./dropkit-hwsim &          # virtual pump + sensors (owns /dropkit_hw)
./dropkit-wd &             # independent watchdog
./dropkitd &               # controller + /dev/dropkit

cat /dev/dropkit                      # status
echo "start 10 5"  > /dev/dropkit     # 10 mL/h, stop after 5 mL (VTBI)
echo "fault occlusion" > /dev/dropkit # clamp the simulated line → OCCLUSION alarm
echo "fault clear" > /dev/dropkit
echo "reset" > /dev/dropkit
echo "hang 300" > /dev/dropkit        # freeze the control loop 300 ms → watchdog cuts the relay
```

Commands: `start <mL/h> [VTBI mL]`, `stop`, `reset`,
`fault occlusion|air|freeflow|runaway|clear`, `hang <ms>`, `loop open|closed`.

### Reproduce all measurements

```sh
sh scripts/run_demo.sh ./ ./results/my-run 60     # bin dir, output dir, seconds per accuracy run
cat ./results/my-run/summary.txt

# On an emulated target (QEMU without KVM), the timebase stalls for tens of ms. Keep scenario 00
# as the demonstration of the timing guard, and relax the guards for the others:
DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 sh scripts/run_demo.sh ./ ./results/emu 60
```

### Host build (logic tests, no RTOS)

```sh
make && make test       # Linux/macOS: builds the same sources with a POSIX timer fallback
```

On a host, the processes also run, with `/tmp/dropkit.ctl` as a FIFO instead of the resource
manager. Their timing numbers mean nothing without an RTOS, which is the point.

## Repository layout

```
src/core/   dk_ctrl.[ch]   controller, sensor fusion, safety supervisor (pure C, OS-free)
            dk_plant.[ch]  simulated syringe, line, sensors
            dk_stats.[ch]  jitter histogram, trumpet analysis
            dk_hw.h        shared register block layout
src/app/    dk_plat.[ch]   QNX platform layer (pulse timer, ClockCycles, runmask) + POSIX fallback
            dropkitd.c     controller process + /dev/dropkit resource manager
            dropkit_hwsim.c, dropkit_wd.c, dropkit_load.c
tests/      test_core.c    deterministic closed-loop tests
scripts/    run_demo.sh    scenario runner for the QNX target
docs/       CODELAB.md     step-by-step tutorial
results/    measured reports from the QNX target
```

## Licence

Apache License 2.0. See [LICENSE](LICENSE).
