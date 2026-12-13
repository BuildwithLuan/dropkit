# Devpost submission draft — DropKit

> Draft only. Fields map to the QNX Global Hackathon submission form.
> `[[...]]` marks values to fill in after the final QNX run, or that the entrant decides.

**Project name:** DropKit

**Tagline (≤ 200 chars):**
Educational real-time core for precision dosing (simulated syringe pump) on QNX 8.0: 1 ms dose loop, sensor fusion, safe stop measured scenario by scenario.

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

- **Estimates what was really delivered.** It fuses the motor encoder, which is precise but
  biased by the syringe bore, with a noisy thermal flow sensor (σ 0.3 µL/s). A still-line
  auto-zero plus online gain learning largely remove a 1.5 % syringe error that an open-loop pump keeps
  forever. Below 10 mL/h, where the sensor zero error would bias the gain, a 30 s calibration
  prime at 20 mL/h supplies it.
- **Starts fast.** Drive slack (15 µL in the model) is taken up at 60 mL/h until the line
  pressurises. At 1 mL/h a plain start delivered nothing for almost a minute.
- **Doses accurately.** A PI loop drives the estimated delivered volume onto the programmed volume integral,
  with VTBI (volume to be infused) and a rate cap of +10 % plus 0.05 µL/s (at 1 mL/h that is +28 %). A bolus adds the drug-library entry's
  bolus rate on top of the basal (slow push).
- **Stops safely.** It detects downstream occlusion (a step/flow mismatch before the pressure limit at
  ≥ 7 mL/h; below that the pressure limit or under-infusion), plus air-in-line, runaway motor,
  free flow, under-infusion, frozen sensors, a stopped watchdog and timing failure (repeated
  late ticks or one gap > 10 periods).
  The forward drive stops in the same tick. After an occlusion the plunger backs off, so the line
  releases far less of its stored volume when it opens (2 µL instead of 66 µL in the model). On uncontrolled flow a line
  clamp closes.
- **Refuses bad input.** Rates and boluses are checked against a drug-library entry
  (illustrative values). Commands carry a sequence number and a timestamp; replayed,
  out-of-order and stale ones are rejected; a `stop` gets through whatever its envelope, as long as
  the command path is up. A start-up self-test checks the library CRC and the
  hardware/software versions.
- **Survives its own failures.** An independent watchdog process at higher priority opens the
  motor relay if the controller's heartbeat stops. Its latch survives a controller restart (a
  restarted controller refused `start`); only a sensor-checked `reset` asks the watchdog to
  release it. The communication process is separate too:
  `kill -9` it and the pump keeps running.

Operators and UIs talk to it as a file: `cat /dev/dropkit`, `dropkit-ctl start 10 5`.

The scripted scenarios (30) run on the QNX target and are measured against the simulator's
ground truth:
- tick interval deviation and late wake-ups, alone and under CPU load;
- the priority-inversion experiment with and without priority inheritance;
- dose error and IEC 60601-2-24-style trumpet windows, from 0.5 to 100 mL/h;
- start-up time, occlusion release bolus, free-flow volume after the alarm, bolus accuracy;
- fault onset → alarm and alarm → motor stop, for each injected fault;
- the command path, including the comm process being killed.

## How we built it (QNX evidence)

| QNX feature | File / function |
|---|---|
| `timer_create()` delivering a **pulse** to a private channel; `MsgReceivePulse()` 1 ms loop | `src/app/dk_plat.c` → `dk_timer_start()`, `dk_timer_wait()` |
| `ClockCycles()` + `SYSPAGE_ENTRY(qtime)` timestamps | `dk_plat.c` → `dk_now_ns()` |
| **Resource manager** `/dev/dropkit` (`resmgr_attach`, `iofunc_*`, `dispatch_*`, `resmgr_msgget`, `MsgReply`) | `src/app/dropkitd.c` → `run_resmgr()`; `src/app/dropkit_comm.c` |
| **Message passing** between processes: `name_attach`, `name_open`, `MsgSend`, `MsgReceive`, `_PULSE_CODE_DISCONNECT` | `dropkitd.c` → `msg_thread()`; `dropkit_comm.c` → `to_ctrl()` |
| `PTHREAD_PRIO_INHERIT` vs `PTHREAD_PRIO_NONE` experiment | `dropkitd.c` `main()` (`-n`, `-I`), `scripts/run_demo.sh` scenarios 05/06 |
| `SCHED_FIFO` priority plan, `ThreadCtl(_NTO_TCTL_RUNMASK)` | `dk_plat.c` → `dk_thread()`, `dk_pin_cpu()` |
| Process isolation: independent watchdog over POSIX shared memory; separate comm process | `src/app/dropkit_wd.c`, `dk_plat.c` → `dk_hw_map()`, `dropkit_comm.c` |
| Built with `qcc -Vgcc_ntox86_64` from QNX SDP 8.0 | `Makefile` (`make qnx`), `results/qnx800-qemu-tcg-run7/build-qnx-v5.4.log` |
| Ran on QNX 8.0 x86_64 (QEMU) | `results/qnx800-qemu-tcg-run7/qnx-serial-run7.log` (`uname -a`, every scenario report) |

The controller core (`src/core/`) is OS-free C, so the same code is unit-tested on a host
(`make test`) and on the target (scenario 28). The dose numbers match; errno values differ
between Linux and QNX. The QNX layer is
deliberately thin and readable, so the repo doubles as a teaching example. The codelab walks
through it step by step.

## Results on QNX 8.0 (x86_64, QEMU without KVM; full logs in `results/qnx800-qemu-tcg-run7/`)

One run of each scenario, with emulator settings (timing guard off, watchdog 100 ms, sensor-stale
time 200 ms) except where noted. Faults were injected 13–15 s after start.

| Metric | Value |
|---|---|
| Dose error 10 mL/h, 60 s: open → closed loop | −1.76 % → **−0.10 %** (learned syringe gain 0.98611, true 0.985) |
| Dose error 100 mL/h, 60 s, closed loop | −0.30 % |
| Same as 10 mL/h closed loop, every CPU loaded by a lower-priority hog | +1.76 %, no alarm (70 ms emulator stalls disturbed the gain estimate) |
| Low rate after calibration prime, 120 s: 0.5 / 1 / 2 / 5 mL/h | +1.01 / +0.47 / +0.65 / +0.24 % |
| Start-up at 1 mL/h | fast start: steady flow at 18 s, dose −2.9 % (40 s). Plain start: fluid reached the line only at 63.7 s |
| Priority inversion (2 ms critical section, mid-priority hog) | control thread's longest mutex wait 2.6 ms with priority inheritance, 43.3 ms without (single runs on an emulator: a direction, not an effect size) |
| Occlusion, 10 mL/h: onset → alarm | **1.35 s** |
| Bolus released when an occluded 100 mL/h line opens | 65.8 µL → **2.3 µL** with plunger back-off |
| Free flow: volume after the alarm | 122.7 µL → **0.00 µL** with the line clamp |
| Air / runaway: onset → alarm | 5.1 ms / 115 ms |
| Hung controller → watchdog opens motor relay (default 10 ms timeout, 2 ms polling) | relay opened at a heartbeat age of 11.9 ms; a restarted controller refused `start` |
| Bolus 1 mL at 200 / 60 mL/h | 1001.9 µL (+0.19 %) in 18.0 s / 1008.0 µL (+0.80 %) in 60.0 s |
| Over-limit bolus or rate; stale, replayed, out-of-range or unenveloped command | all rejected (`EPERM`, `ETIMEDOUT`, `EALREADY`, `ERANGE`, `EACCES`); a stale, replayed `stop` is still accepted |
| `kill -9` of the comm process while infusing | pump stayed RUNNING, no alarm; a restarted comm process served `/dev/dropkit` again |
| Timing guard at its default on the emulated timebase (59 ms stalls) | pump refused, TIMING alarm at once |

The pump, sensors and line are simulated (plausible parameters, not measured hardware). QEMU
without KVM is pure emulation, so its tick jitter (tens to hundreds of ms) describes the
emulator, not QNX. Earlier runs showed what that costs: the default 10 ms watchdog tripped on an
emulator stall before the injected hang, a bolus run was cut short, and under CPU load the
controller once declared line contact on a noisy sample, which we fixed. All runs are in the
repository. The scripts are ready for KVM or real hardware, which we have not run yet. The drug-library
values are illustrative, not clinical.

## Challenges we ran into

- **Sensor zero at low rates.** At 1 mL/h the flow signal (0.28 µL/s) is smaller than the
  per-sample noise, and a 2 s auto-zero leaves about 0.01 µL/s of offset. Learning the syringe
  gain there would be biased by more than 0.3 % (estimate from that offset). We learn only at ≥ 10 mL/h and use a calibration
  prime for lower rates, because the gain belongs to the syringe, not to the rate. The zero is
  also refused while the line is still draining.
- **Line compliance.** A soft line stores fluid, so the sensor lags the motor. The gain
  estimator adds the change of stored volume (pressure × compliance) to the sensor volume, and
  the start-up accounting counts the fluid already in the line as delivered.
- **Start-up dead time.** Drive slack swallowed the first minute of a 1 mL/h infusion. Fast
  start fixed the delivery; crediting the primed volume without over-crediting took two
  iterations, both measured.
- **Post-occlusion bolus.** Stopping the motor is not enough: the pressurised line still empties
  into the patient when the clamp opens. Backing the plunger off by pressure × compliance cut it
  from 66 µL to 2 µL. It depends on knowing the compliance: with a line 30 % softer than assumed,
  19 µL remains (host test).
- **Honest timing in a VM.** Our test target was QEMU without KVM. Its emulated timebase stalls
  for tens to hundreds of ms. DropKit's timing guard refused to dose (correct, but it hid every
  other result), and in run 5 a 458 ms stall tripped the watchdog. We made the guard
  thresholds configurable for emulators, kept one scenario at the default, and report emulator
  jitter as emulator jitter.

## Accomplishments we're proud of

- One repo that is a working demo, a measurement harness and a tutorial.
- Each measured number in the README names the scenario or unit test that produced it, and
  the README lists what is design-only and what an emulator cannot show.

## What we learned

The QNX message-passing model makes the "device as a file" interface almost free. It also propagates the client's priority to the server thread, so the
controller's command and status handlers drop it before taking the shared lock (the separate
comm process does not yet). Writing the priority plan first made the rest of the design
obvious.

## What's next

- A real driver behind the same register contract: Raspberry Pi 4 GPIO/PWM stepper, SPI/I²C
  flow sensor. Then real jitter and priority-inheritance numbers on hardware.
- Adaptive partitioning to guarantee the safety supervisor's CPU budget and to cap the comm
  process.
- An authenticated command channel and a signed, versioned drug library (today: CRC and a
  sequence/age envelope only).
- A faster free-flow detector while infusing (today about 3 s, through the volume channel).

## Built with

QNX SDP 8.0 · QNX Neutrino 8.0 · C11 · qcc/gcc · QEMU · POSIX threads and shared memory

## Disclaimer

DropKit is **not a medical device**. All pump and sensor hardware is simulated. It is an
educational reference for the real-time and safety patterns such devices need.
