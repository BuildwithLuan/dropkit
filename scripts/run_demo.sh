#!/bin/sh
# DropKit scenario runner - run ON the QNX 8.0 target as root.
#   sh scripts/run_demo.sh [bin_dir] [out_dir] [seconds]
# Produces one .report/.csv/.out per scenario and summary.txt.
# DK_ONLY="12 13" runs only the scenarios whose number is listed.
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
trap cleanup EXIT
trap "cleanup; exit 1" INT TERM

want() { [ -z "$DK_ONLY" ] && return 0; for k in $DK_ONLY; do case "$1" in "$k"_*) return 0;; esac; done; return 1; }
run() {  # run <name> <dropkitd args...>  - fresh virtual hardware + watchdog per scenario
  n=$1; shift
  want "$n" || return 0
  echo "== $n: dropkitd $*"
  "$B/dropkit-hwsim" > "$O/$n.hwsim.log" 2>&1 & HW=$!
  sleep 1
  "$B/dropkit-wd" -t "$WDT" > "$O/$n.wd.log" 2>&1 & WD=$!
  sleep 1
  "$B/dropkitd" -T "$TA" -L "$O/$n.csv" -R "$O/$n.report" "$@" > "$O/$n.out" 2>&1
  kill $WD $HW 2>/dev/null; wait $WD $HW 2>/dev/null
  grep -E "selftest|timing.interval_dev_max|timing.abs_dev_p999|deadline_misses|volume_error|steady_flow|block30s|startup.steady|final.alarm|detect_from_onset|motor_stop_after|after_alarm|release.bolus|bolus\.|watchdog.cut" "$O/$n.report" | sed 's/^/   /'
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
if want 04_x; then
load_on -p 30 -n "$NCPU" -b 50 -i 1
run 04_closed_10mlh_cpu_load -t "$T" -r 10
load_off
fi

# 3. priority inversion: control + logger + mid-priority hog on CPU 0,
#    logger holds the shared mutex for 300 us once per second
if want 05_x || want 06_x; then
load_on -p 30 -c 0 -b 20 -i 20
run 05_inversion_PI_on  -t 30 -r 10 -c 0 -I 300
run 06_inversion_PI_off -t 30 -r 10 -c 0 -I 300 -n
load_off
fi

# 4. safety: inject a fault at 15 s
run 07_fault_occlusion -t 25 -r 10 -f occlusion@15
run 08_fault_air       -t 25 -r 10 -f air@15
run 09_fault_runaway   -t 25 -r 10 -f runaway@15
run 10_fault_freeflow  -t 25 -r 10 -f freeflow@15
WDT_SAVE=$WDT; WDT=10000
run 11_watchdog_hang   -t 25 -r 10 -H 300@15
WDT=$WDT_SAVE

# 5. start-up: drive slack (15 uL) taken up by fast start vs plain start at 1 mL/h
run 12_startup_fast_1mlh   -t 40 -r 1
run 13_startup_nofast_1mlh -t 90 -r 1 -Z

# 6. low-rate accuracy after a 30 s calibration prime at 20 mL/h (same syringe)
run 14_lowrate_0.5mlh -t 120 -r 0.5 -G 20:30
run 15_lowrate_1mlh   -t 120 -r 1   -G 20:30
run 16_lowrate_2mlh   -t 120 -r 2   -G 20:30
run 17_lowrate_5mlh   -t 120 -r 5   -G 20:30

# 7. occlusion at 15 s, line released at 22 s: bolus on release with / without plunger back-off
run 18_occl_100mlh_relief    -t 40 -r 100 -f occlusion@15 -C 22
run 19_occl_100mlh_norelief  -t 40 -r 100 -f occlusion@15 -C 22 -B
run 20_occl_10mlh_relief     -t 40 -r 10  -f occlusion@15 -C 22
run 21_occl_10mlh_norelief   -t 40 -r 10  -f occlusion@15 -C 22 -B

# 8. free flow at 15 s: line clamp on alarm vs no clamp
run 22_freeflow_clamp    -t 40 -r 10 -f freeflow@15
run 23_freeflow_noclamp  -t 40 -r 10 -f freeflow@15 -K

# 9. bolus at the drug's capped rate (illustrative library values), and an over-limit request
run 24_bolus_generic_1ml   -t 50 -r 10 -b 1@15
run 25_bolus_slowpush_1ml  -t 90 -r 10 -b 1@15 -d slowpush_demo
run 26_bolus_slowpush_2ml  -t 25 -r 10 -b 2@10 -d slowpush_demo

# 10. command path: strict sequenced commands; on QNX through a separate dropkit-comm
#     process that is killed and restarted while the pump runs
if want 27_cmd; then
  n=27_cmd_path; echo "== $n"
  "$B/dropkit-hwsim" > "$O/$n.hwsim.log" 2>&1 & HW=$!; sleep 1
  "$B/dropkit-wd" -t "$WDT" > "$O/$n.wd.log" 2>&1 & WD=$!; sleep 1
  X=; [ -x "$B/dropkit-comm" ] && X=-X
  "$B/dropkitd" -T "$TA" -s $X -d slowpush_demo -t 45 -r 10 -L "$O/$n.csv" -R "$O/$n.report" > "$O/$n.out" 2>&1 & DK=$!
  sleep 1
  [ -n "$X" ] && { "$B/dropkit-comm" > "$O/$n.comm1.log" 2>&1 & CM=$!; sleep 1; }
  C="$B/dropkit-ctl"
  {
    sleep 8
    echo "# status"; $C status | grep -E "^(state|drug|ticks|selftest)="
    echo "# valid bolus";            $C bolus 0.5
    echo "# stale (5 s old)";        $C -a 5000 stop
    echo "# replay / out-of-order";  $C -s 1 stop
    echo "# no envelope";            $C -P stop
    echo "# over drug limit";        $C bolus 2
    echo "# drug change while running"; $C drug generic
    if [ -n "$X" ]; then
      echo "# kill -9 dropkit-comm (pid $CM) while infusing"; kill -9 $CM; wait $CM 2>/dev/null
      sleep 3
      echo "# command with comm down"; $C status 2>&1 | head -1
      "$B/dropkit-comm" > "$O/$n.comm2.log" 2>&1 & CM=$!; sleep 1
      echo "# after comm restart"; $C status | grep -E "^(state|alarm|ticks|deadline_misses|comm_pid)="
    fi
    echo "# stop, then start above the drug limit, then valid start"
    $C stop; sleep 1; $C start 150; $C start 10
  } > "$O/$n.ctl.txt" 2>&1
  wait $DK; kill $CM 2>/dev/null; wait $CM 2>/dev/null
  kill $WD $HW 2>/dev/null; wait $WD $HW 2>/dev/null
  sed 's/^/   /' "$O/$n.ctl.txt"; grep -E "^commands|final" "$O/$n.report" | sed 's/^/   /'
fi

# 11. deterministic controller tests, built for and run on this target
if want 28_test; then
  echo "== 28_test_core"; "$B/test_core" > "$O/28_test_core.txt" 2>&1; tail -1 "$O/28_test_core.txt" | sed 's/^/   /'
fi

{
  echo "DropKit results - $(uname -a)"
  for f in "$O"/*.report; do
    echo; echo "### $(basename "$f" .report)"
    grep -E "^(selftest|timing|dose|accuracy|startup|bolus|release|final|alarm|watchdog|commands|control.mutex|control.timing|control.options|calibration|drug|syringe)" "$f"
  done
} > "$O/summary.txt"
echo "results in $O (summary.txt)"
