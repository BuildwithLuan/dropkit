# Run 6 — DropKit v5.3 (sw 1.3.3) on QNX 8.0, QEMU TCG

QNX 8.0.0 x86_64 in QEMU 8.2.2 **without KVM**, 4 vCPUs, 2 GB, one boot, all scenarios
(`run_demo.sh ./ /tmp/res 60`) with the emulator settings
`DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200` (scenario 00 keeps the
default timing guard and 20 ms stale time; 11b keeps the default 10 ms watchdog).
`failed scenarios: none` means every process ran and wrote its report; the verdicts are read
from the reports.

Files: `qnx-serial-run6.log` (serial console, every report), `build-qnx-v5.3.log` (`make qnx`,
0 warnings), `results-host-test-v5.3.txt` (`make test` on the build host, all passed).
The `Memory fault (core dumped)` near the top of the serial log is the image's sshd at boot,
not DropKit.

## What this run found

- **04 (10 mL/h, every CPU loaded): false line contact.** The controller declared the line live
  after 9.05 µL of fast start (slack 15 µL), at 0.60 s. After each emulator stall the 10 ms
  pressure filter follows one raw sample (σ 1 mmHg), and the 3 ms hold added in v5.3 also counted
  repeated stale samples. With fluid not yet moving, the step/flow check raised OCCLUSION at
  3.6 s. Safe direction (0.5 µL delivered), but wrong. Fixed in v5.4: contact needs 5
  consecutive *fresh* samples where both the raw value and the filter are above the level.
- **13 (1 mL/h, plain start):** the same check reported the line live at 33.4 s (host: 62 s);
  UNDER_INFUSION at 63.4 s, 0.27 µL delivered. Same cause.
- Everything else behaved as expected. Selected numbers:

| Scenario | Result |
|---|---|
| 00 timing guard (default) | TIMING at 0.29 s, 0.00 µL after the alarm |
| 01 / 02 10 mL/h closed / open loop | −0.04 % / −1.87 % (gain 0.98510) |
| 03 100 mL/h | −0.35 % |
| 05 / 06 priority inversion | mutex wait 2.8 ms with inheritance / 56.6 ms without; no alarm in either |
| 07 occlusion | 1.34 s onset → alarm, 0.65 ms to drive off |
| 08 air | 6.1 ms |
| 09 runaway | 114 ms |
| 10 / 22 / 23 free flow | about 3.0–3.1 s; after the alarm 0.00 µL with clamp, 122.4 µL without |
| 11 / 11b controller hang | relay opened at a heartbeat age of 10.03 / 10.20 ms |
| 18 / 19 occlusion 100 mL/h, release | 2.26 µL with back-off / 65.76 µL without |
| 20 / 21 same at 10 mL/h | 0.35 µL / 6.61 µL |
| 24 / 25 bolus 1 mL | generic 200 mL/h: 18.0 s, 999.5 µL (−0.05 %); slowpush 60 mL/h: 60.0 s, 1014.8 µL (+1.48 %); 26 (2 mL) rejected `EPERM` |
| 27 command path, 28 test_core | all verdicts as expected; all tests passed |

Superseded by run 7 (v5.4) as the reference.
