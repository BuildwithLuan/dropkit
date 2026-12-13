# Devpost submission draft — DropKit

> Draft only. Fields map to the QNX Global Hackathon submission form.
> `[[...]]` marks values to fill in after the final QNX run, or that the entrant decides.

**Project name:** DropKit

**Tagline (≤ 200 chars):**
Real-time core for precision dosing machines (infusion pumps, syringe drivers, anesthesia delivery) on QNX 8.0: 1 ms dose loop, µL-level sensor fusion, millisecond safe stop.

**Category:** Robotics & Medical
**Bonus prize:** Best Codelab/Tutorial: `docs/CODELAB.md` ([[public URL of the codelab]])

**Repository:** [[GitHub URL — public, Apache-2.0 shown in About]]
**Video:** [[YouTube URL, < 3 min]]

---

## Inspiration

In an operating room, several machines push drugs into a patient at programmed rates:
infusion pumps, syringe drivers, the agent-delivery path of an anesthesia workstation. Their job
sounds simple: *exact volume, exact time*. Done well, it rests on three hard things:

1. measuring microlitres you cannot see;
2. never missing a control deadline;
3. stopping fast and provably when something goes wrong.

Those are real-time OS problems, so we built the real-time core of such a machine on QNX.

## What it does

DropKit drives a simulated syringe pump in 0.05 µL microsteps. A 1 ms control loop:

- **Measures what was really delivered.** It fuses the motor encoder, which is precise but
  biased by the syringe bore, with a noisy thermal flow sensor (σ 0.3 µL/s). Auto-zero plus
  online gain learning remove a 1.5 % syringe error that an open-loop pump keeps forever.
- **Doses exactly.** A PI loop drives delivered volume onto the programmed volume integral,
  with VTBI (volume to be infused) and a +10 % rate cap.
- **Stops safely.** It detects downstream occlusion, using a step/flow mismatch long before
  pressure builds up, plus air-in-line, runaway motor, free flow, under-infusion and timing
  failure. It cuts motor power in the same tick.
- **Survives its own failure.** An independent watchdog process at higher priority opens the
  motor relay if the controller's heartbeat stops.

Operators and UIs talk to it as a file: `cat /dev/dropkit`, `echo "start 10 5" > /dev/dropkit`.

Everything is measured on the QNX target:
- tick jitter and deadline misses, alone and under full CPU load;
- the priority-inversion experiment with and without priority inheritance;
- dose error with IEC 60601-2-24-style trumpet windows;
- fault-to-safe-state latency for each injected fault.

## How we built it (QNX evidence)

| QNX feature | File / function |
|---|---|
| `timer_create()` delivering a **pulse** to a private channel; `MsgReceivePulse()` 1 ms loop | `src/app/dk_plat.c` → `dk_timer_start()`, `dk_timer_wait()` |
| `ClockCycles()` + `SYSPAGE_ENTRY(qtime)` timestamps | `dk_plat.c` → `dk_now_ns()` |
| **Resource manager** `/dev/dropkit` (`resmgr_attach`, `iofunc_*`, `dispatch_*`, `resmgr_msgget`, `MsgReply`) | `src/app/dropkitd.c` → `run_resmgr()`, `io_read()`, `io_write()` |
| `PTHREAD_PRIO_INHERIT` vs `PTHREAD_PRIO_NONE` experiment | `dropkitd.c` `main()` (`-n`, `-I`), `scripts/run_demo.sh` scenarios 05/06 |
| `SCHED_FIFO` priority plan, `ThreadCtl(_NTO_TCTL_RUNMASK)` | `dk_plat.c` → `dk_thread()`, `dk_pin_cpu()` |
| Process isolation: independent watchdog over POSIX shared memory | `src/app/dropkit_wd.c`, `dk_plat.c` → `dk_hw_map()` |
| Built with `qcc -Vgcc_ntox86_64` from QNX SDP 8.0 | `Makefile` (`make qnx`), `results/qnx800-qemu-tcg-run3/build-qnx-v3.log` |
| Ran on QNX 8.0 x86_64 (QEMU) | `results/qnx800-qemu-tcg-run3/qnx-serial-run3.log` (`uname -a`, every scenario report), `results/qnx800-qemu-tcg-run1/platform.txt` (`pidin info`) |

The controller core (`src/core/`) is OS-free C, so the same code is unit-tested on a host
(`make test`) and runs on the target. The QNX layer is deliberately thin and readable, so the
repo doubles as a teaching example. The codelab walks through it step by step.

## Results on QNX 8.0 (x86_64, QEMU without KVM; full logs in `results/qnx800-qemu-tcg-run3/`)

| Metric | Value |
|---|---|
| Dose error, 100 mL/h, closed loop | **+0.057 %** (learned syringe gain 0.98404 vs true 0.985) |
| Dose error, 10 mL/h: open loop → closed loop | −1.50 % → +0.58 % (host deterministic test: −0.26 %) |
| Occlusion / air / runaway / free flow → motor stopped | 1.30 s / 4.0 ms / 119 ms / 2.61 s |
| Hung controller → watchdog opens motor relay | 14.6 ms |
| Timing guard on an emulated timebase (102 ms stalls) | pump refused, TIMING alarm at 0.98 s |

QEMU without KVM is pure emulation, so its tick jitter (tens of ms) describes the emulator, not
QNX. The priority-inheritance on/off comparison is inconclusive there. We report it as such,
and the scenario script is ready for KVM or Raspberry Pi 4 runs.

## Challenges we ran into

- **Sensor SNR at low rates.** At 1 mL/h the flow signal (0.28 µL/s) is smaller than the
  per-sample noise. We learn the syringe gain only at ≥ 3.6 mL/h, for example while priming, and
  keep it, because the gain belongs to the syringe, not to the rate.
- **Line compliance.** A soft line stores fluid, so the sensor lags the motor. We skip the 2 s
  transient before learning, and drain the line before scoring a run.
- **A runaway the loop can mask.** A 2× faster motor was silently compensated by the PI loop.
  A driver that ignores commands is caught by the volume check and cut by the relay. We made
  the distinction explicit.
- **Honest timing in a VM.** Our test target was QEMU without KVM. Its emulated timebase stalled
  for up to 100 ms, and on the first run DropKit's timing guard refused to dose in every scenario.
  That is correct behaviour, but it hid every other result. We made the guard thresholds
  configurable for emulators, kept one scenario at the default to show the guard, and report
  emulator jitter as emulator jitter.

## Accomplishments we're proud of

- One repo that is a working demo, a measurement harness and a tutorial.
- Every safety claim in the README is backed by a scenario that reproduces it.

## What we learned

The QNX message-passing model makes the "device as a file" interface almost free. It also gives
priority propagation for nothing. Writing the priority plan first made the rest of the design
obvious.

## What's next

- A real driver behind the same register contract: Raspberry Pi 4 GPIO/PWM stepper, SPI/I²C
  flow sensor.
- Adaptive partitioning to guarantee the safety supervisor's CPU budget.
- A drug-library and limits layer, and a UI client over `/dev/dropkit`.

## Built with

QNX SDP 8.0 · QNX Neutrino 8.0 · C11 · qcc/gcc · QEMU · POSIX threads and shared memory

## Disclaimer

DropKit is **not a medical device**. All pump and sensor hardware is simulated. It is an
educational reference for the real-time and safety patterns such devices need.
