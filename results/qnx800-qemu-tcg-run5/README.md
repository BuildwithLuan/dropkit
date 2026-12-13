# Run 5 — QNX 8.0.0 x86_64 on QEMU without KVM (DropKit v5, 2026-12-13)

Reference run of the reviewed code. Source: commit `c26da72` (`dropkit-src-v5`, sw 1.3.0).

| File | Content |
|---|---|
| `qnx-serial-run5.log` | Serial console of one boot: `uname -a`, `platform.txt` (4 CPUs), the console of `run_demo.sh` (30 scenarios, `failed scenarios: none`), `summary.txt`, every `.report` and `.out`, the command-path transcript (27) and `test_core` on the target (28) |
| `build-qnx-v5.log` | `make qnx` with `qcc -Vgcc_ntox86_64` from QNX SDP 8.0: 7 binaries, 3 `-Wsign-compare` warnings in `dropkitd.c` (fixed in v5.1) |
| `results-host-test-v5.txt` | `make test` on the Linux build VM (same core code) |

Command: `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 sh run_demo.sh ./ /tmp/res 60` as root,
4 vCPUs, 2 GB. Scenario 00 always uses the default timing guard; scenarios 11 and 11b the default
10 ms watchdog.

Notes:

- **11:** the 10 ms watchdog tripped at 3.3 s on an 11.6 ms emulator stall, before the hang
  injected at 15 s (see `11_watchdog_hang.out`). That is the watchdog working, but not a hang
  measurement. **11b** measured the injected hang: relay opened at a heartbeat age of 10.05 ms, and
  the restarted controller refused `start`.
- **06:** the SENSOR_STALE alarm at 0.9 s was a false positive of v5. After the control thread
  waited 43 ms for the mutex (no priority inheritance), the queued timer pulses arrived
  microseconds apart; the sensor sample could not change between them, and 20 of them counted as
  "frozen sensors". v5.1 also requires 20 ms of real time. The mutex-wait measurement itself
  (43.2 ms vs 2.7 ms in 05) is valid.
- **13:** plain start at 1 mL/h; "line live" was reported at 19 s (host: 62 s), most likely on a
  pressure sample taken during an emulator stall. The under-infusion check then stopped the pump
  at 49 s with nothing delivered.
- **24:** the generic 1 mL bolus was cut short by the watchdog after a 458 ms emulator stall
  (116.5 µL given, reported as ABORTED). Scenario 25 (slow-push bolus) completed: 1000.6 µL
  (+0.06 %) in 60.0 s.
- `Memory fault (core dumped)` near the top of the serial log is the image's `sshd` at boot.

Follow-up run 5b (v5.1): see the section at the end.

## Run 5b — v5.1 (sw 1.3.1), selected scenarios

Files: `qnx-serial-run5b.log`, `build-qnx-v5.1.log` (0 warnings), `results-host-test-v5.1.txt`.
Same emulator settings as run 5, scenarios 05, 06, 13 and 24.

| Scenario | Result |
|---|---|
| 05 / 06 priority inversion | both stopped by SENSOR_STALE (at 0.45 s and 0.90 s of the run); longest mutex wait 2.9 ms / 22.5 ms. In 05 the motor stop reached the simulated hardware 27 ms after the alarm, so the hwsim process itself was starved under TCG |
| 13 plain start 1 mL/h | UNDER_INFUSION at 32.6 s (safe direction) |
| 24 bolus 1 mL, 200 mL/h | completed: 999.0 µL above basal (−0.10 %), 18 s |

Consequences in v5.2: one sample counts for at most two periods in every time-based check, and
the stale-sensor time became configurable (`-S`, `DK_SENSOR_STALE_MS=200` on emulators).
