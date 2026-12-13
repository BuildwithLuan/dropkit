# Run 2 - QNX 8.0.0 x86_64 under QEMU without KVM (TCG emulation), 2026-12-13

Source v2 (adds `-T` timing guard threshold and scenario 00). Built with `make qnx` (QNX SDP 8.0
qcc, warnings only). Ran `DK_TIMING_ALARM=0 sh run_demo.sh ./ /tmp/res 60` as root at boot,
with 4 vCPUs and 2 GB.

- qnx-serial.log: the complete serial console, including the boot log, every scenario report and
  the alarm and fault event lines;
- build-qnx.log: the `make qnx` output.

Main observations:
- 00 (default guard): TIMING alarm at 0.77 s. The emulated timebase stalls up to 57 ms, so the
  pump is refused.
- Faults, with the guard relaxed:
  - occlusion: 1288 ms
  - air: 4.9 ms
  - runaway: 120 ms
  - free flow: 2646 ms, caught by the sensor channel as OVER_INFUSION
  - controller hang: the watchdog opened the relay after 10.0 ms
- Accuracy:
  - 100 mL/h closed loop: +0.070 % (learned gain 0.98415 vs true 0.985)
  - 10 mL/h closed loop: +0.91 % (learned gain 0.9755); the 0.5 s auto-zero was too short
    under emulation (fixed in v3: 2 s, time-weighted)
  - 10 mL/h open loop: -1.47 %
- 02/04/06: emulation stalls of 12-40 ms tripped the 10 ms watchdog, so the pump was stopped
  safely. v3 makes the watchdog timeout configurable for emulators.
