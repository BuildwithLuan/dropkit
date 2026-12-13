# Run 3 (reference run): QNX 8.0.0 x86_64 under QEMU without KVM (TCG emulation), 2026-12-13

Source v3. Built with `make qnx` (QNX SDP 8.0, `qcc -Vgcc_ntox86_64`, no warnings; see
`build-qnx-v3.log`). Host `make test` output is in `results-host-test.txt`. On the target, as root
at boot, with 4 vCPUs and 2 GB:

    DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 sh run_demo.sh ./ /tmp/res 60

`qnx-serial-run3.log` is the complete serial console: boot, `uname -a`, `summary.txt`, every
`.report` and every `.out` file.

| Scenario | Result |
|---|---|
| 00 timing guard (default, 3 late ticks) | Emulated timebase stalls up to 102 ms → **TIMING alarm, pump stopped at 0.98 s** |
| 01 closed loop 10 mL/h, 60 s | volume error **+0.58 %**, trumpet 31 s +0.67…+0.74 %, learned gain 0.9785 (true 0.985) |
| 02 open loop 10 mL/h | volume error **−1.50 %** (the syringe tolerance, uncorrected) |
| 03 closed loop 100 mL/h | volume error **+0.057 %**, trumpet 31 s +0.086…+0.103 %, learned gain 0.98404 |
| 04 closed loop 10 mL/h + all-CPU load at prio 30 | volume error +0.58 %, no alarm |
| 07 occlusion | OCCLUSION **1304 ms** after the clamp (step/flow mismatch, before pressure builds) |
| 08 air in line | AIR_IN_LINE **4.0 ms** |
| 09 runaway motor | OVER_INFUSION **119 ms** |
| 10 free flow while running | OVER_INFUSION (sensor channel) **2611 ms** |
| 11 controller hangs 300 ms | `dropkit-wd` opened the motor relay after **14.6 ms** of stale heartbeat (10 ms limit + 2 ms check period + emulation) |

Limits of this run:
- TCG emulation has no real-time timebase: interval deviations reach tens of ms and there are
  hundreds of deadline misses per minute. Jitter numbers here describe the emulator, not QNX.
- For the same reason, the priority-inversion pair (05 PI on / 06 PI off) is **inconclusive**:
  emulator stalls dwarf the 300 µs critical section. That experiment needs KVM or real hardware.
- At 10 mL/h, the learned gain carries a +0.6 % bias under emulation, against −0.26 % in the
  deterministic host test. A likely cause is irregular tick spacing between the sensor process
  and the controller. A totalizing (cumulative-volume) sensor interface is the planned fix.
