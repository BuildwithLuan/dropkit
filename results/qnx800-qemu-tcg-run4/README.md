# Run 4 — QNX 8.0.0 x86_64 on QEMU without KVM (DropKit v4, 2026-12-13)

Reference run for the v4 features. Source: commit `52dfbf8` (`dropkit-src-v4`).

| File | Content |
|---|---|
| `qnx-serial-run4.log` | Serial console of one boot: `uname -a`, the console of `run_demo.sh` (29 scenarios), `summary.txt`, every `.report`, the command-path transcript (27) and `test_core` run on the target (28) |
| `build-qnx-v4.log` | `make qnx` with `qcc -Vgcc_ntox86_64` from QNX SDP 8.0 (7 binaries, no warnings) |
| `results-host-test-v4.txt` | `make test` on the Linux build VM (same core code) |
| `qnx-serial-run4b.log` | Re-run of scenarios 24–25 (see below) |

Command: `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 sh run_demo.sh ./ /tmp/res 60` as root,
4 vCPUs, 2 GB. Scenario 00 always uses the default timing guard; scenario 11 the default 10 ms
watchdog.

Notes:

- `Memory fault (core dumped)` near the top of the serial log is the image's `sshd` at boot
  (known in this QEMU image), before DropKit starts.
- Emulated timing: the 1 ms loop saw deviations up to 332 ms. Scenario 25 (slow-push bolus) was
  stopped by the watchdog after a 324 ms stall in which the control thread itself did not run
  (`timing.exec_max_us 324874.6`). That is the watchdog doing its job; the bolus was re-measured
  in run 4b.
- `test_core` on the target prints the same numbers as on the host, to the last digit: the core
  is deterministic C and does not depend on the OS.
- Scenario 27 used `dropkitd -s -X` with a separate `dropkit-comm`; `dropkit-comm` was killed
  with `kill -9` and restarted while the pump ran (ticks 10044 → 14191, state RUNNING, no alarm).
