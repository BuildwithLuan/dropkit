#!/bin/sh
# DropKit scenario runner - run ON the QNX 8.0 target as root.
#   sh scripts/run_demo.sh [bin_dir] [out_dir] [seconds]
# Produces one .report/.csv/.out per scenario and summary.txt.
# SPDX-License-Identifier: Apache-2.0
B=${1:-./build/qnx-x86_64}
O=${2:-./results/run-$(date +%Y%m%d-%H%M%S)}
T=${3:-60}
# DK_TIMING_ALARM: consecutive late ticks that stop the pump (default 3).
# Set 0 on emulated targets (QEMU without KVM) to exercise dosing and faults anyway;
# scenario 00 always runs with the default to show the timing guard.
TA=${DK_TIMING_ALARM:-3}
# DK_WD_TIMEOUT_US: watchdog heartbeat timeout (default 10000 us). Emulators stall for tens of ms;
# scenario 11 (controller hang) always uses the default.
WDT=${DK_WD_TIMEOUT_US:-10000}
mkdir -p "$O" || exit 1

{
  echo "date: $(date)"; uname -a
  command -v pidin >/dev/null && pidin info
} > "$O/platform.txt" 2>&1

cleanup() { kill $HW $WD $LD 2>/dev/null; wait 2>/dev/null; }
trap cleanup EXIT INT TERM

run() {  # run <name> <dropkitd args...>  - fresh virtual hardware + watchdog per scenario
  n=$1; shift
  echo "== $n: dropkitd $*"
  "$B/dropkit-hwsim" > "$O/$n.hwsim.log" 2>&1 & HW=$!
  sleep 1
  "$B/dropkit-wd" -t "$WDT" > "$O/$n.wd.log" 2>&1 & WD=$!
  sleep 1
  "$B/dropkitd" -T "$TA" -L "$O/$n.csv" -R "$O/$n.report" "$@" > "$O/$n.out" 2>&1
  kill $WD $HW 2>/dev/null; wait $WD $HW 2>/dev/null
  grep -E "timing.interval_dev_max|timing.abs_dev_p999|deadline_misses|volume_error|steady_flow|final.alarm|detection_latency|watchdog.cut" "$O/$n.report" | sed 's/^/   /'
}
load_on()  { "$B/dropkit-load" "$@" > "$O/load.log" 2>&1 & LD=$!; sleep 0.5; }
load_off() { kill $LD 2>/dev/null; wait $LD 2>/dev/null; LD=; }

NCPU=$(pidin info 2>/dev/null | sed -n 's/.*Processors: *\([0-9]*\).*/\1/p'); NCPU=${NCPU:-1}

# 0. timing guard with the default threshold, whatever DK_TIMING_ALARM says
TA_SAVE=$TA; TA=3
run 00_timing_guard_default -t 20 -r 10
TA=$TA_SAVE

# 1. accuracy: closed loop vs open loop (the syringe is 1.5 % off its label)
run 01_closed_10mlh   -t "$T" -r 10
run 02_open_10mlh     -t "$T" -r 10 -o
run 03_closed_100mlh  -t "$T" -r 100

# 2. timing under heavy competing load (all CPUs, lower priority than control)
load_on -p 30 -n "$NCPU" -b 50 -i 1
run 04_closed_10mlh_cpu_load -t "$T" -r 10
load_off

# 3. priority inversion: control + logger + mid-priority hog on CPU 0,
#    logger holds the shared mutex for 300 us once per second
load_on -p 30 -c 0 -b 20 -i 20
run 05_inversion_PI_on  -t 30 -r 10 -c 0 -I 300
run 06_inversion_PI_off -t 30 -r 10 -c 0 -I 300 -n
load_off

# 4. safety: inject a fault at 15 s
run 07_fault_occlusion -t 25 -r 10 -f occlusion@15
run 08_fault_air       -t 25 -r 10 -f air@15
run 09_fault_runaway   -t 25 -r 10 -f runaway@15
run 10_fault_freeflow  -t 25 -r 10 -f freeflow@15
WDT=10000
run 11_watchdog_hang   -t 25 -r 10 -H 300@15

{
  echo "DropKit results - $(uname -a)"
  for f in "$O"/*.report; do
    echo; echo "### $(basename "$f" .report)"
    grep -E "^(timing|dose|accuracy|final|alarm|watchdog|control.mutex|control.timing|syringe)" "$f"
  done
} > "$O/summary.txt"
echo "results in $O (summary.txt)"
