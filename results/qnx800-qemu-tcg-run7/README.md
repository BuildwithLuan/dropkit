# Run 7 — DropKit v5.4 (sw 1.3.4) on QNX 8.0, QEMU TCG (reference run)

QNX 8.0.0 x86_64 in QEMU 8.2.2 **without KVM**, 4 vCPUs, 2 GB, one boot, every scenario:
`DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200 sh run_demo.sh ./ /tmp/res 60`
(scenario 00 keeps the default timing guard and stale time; 11 and 11b the default 10 ms
watchdog). Each scenario ran once. `failed scenarios: none` means every process ran and wrote
its report; the verdicts are read from the reports and summarised in the top-level README
("Verification table (run 7)": expected / observed / verdict / log line).

Files:
- `qnx-serial-run7.log`: serial console, `uname -a`, summary and every scenario report.
- `build-qnx-v5.4.log`: `make qnx` with `qcc -Vgcc_ntox86_64`, 0 warnings.
- `results-host-test-v5.4.txt`: `make test` on the build host, all tests passed.

The `Memory fault (core dumped)` near the top of the serial log is the image's sshd at boot, not
DropKit. The binaries were copied into the image with `mkqnximage` snippets (see the README,
"Run on the target").

Compared with run 6 (v5.3): scenario 04 (CPU load) no longer declares line contact early and
runs without an alarm (+1.76 %); in 13 (plain start) the line becomes live 63.7 s after motor start
(65.7 s after Start), as in the host model (62 s); 11 now measures the hang (relay opened at a heartbeat age of 11.9 ms).
