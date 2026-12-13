# Run 1 - QNX 8.0.0 x86_64 under QEMU without KVM (TCG emulation), 2026-12-13

Built with `make qnx` (QNX SDP 8.0, qcc -Vgcc_ntox86_64). Warnings only, no source changes.
Ran `sh run_demo.sh ./ /tmp/res 30` as root at boot, with 4 vCPUs and 2 GB.

Finding: emulated timing stalls of up to 67-81 ms per 1 ms tick produced hundreds of deadline
misses. The timing supervisor (3 consecutive late ticks) stopped the pump within 0.01-1.0 s in
every scenario, before any injected fault. This is the intended safe behaviour on an untrustworthy
timebase, but it means the accuracy and fault scenarios were not exercised in this run. See run 2.

Files: platform.txt (`uname -a`, `pidin info`) and summary-part1.txt (scenarios 01-06, copied
from the run's console output). The rest of the console output was not transferable from the
test environment's chat.
