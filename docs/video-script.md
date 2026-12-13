# DropKit — demo video script (target 2:40, hard limit < 3:00)

Format: screen recording of the QNX 8.0 target (QEMU window or SSH terminal) plus a few slides.
Voice-over in English. Use no copyrighted music and no third-party logos except QNX, as the
rules allow.

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:12 | Title card: **DropKit: exact volume, exact time.** Subtitle: "real-time core for precision dosing on QNX 8.0" | "In an operating room, machines push drugs into patients at programmed rates. Infusion pumps, syringe drivers, anesthesia delivery. Exact volume, exact time, and a fast stop when something is wrong." |
| 0:12–0:30 | Architecture diagram from the README | "DropKit is the real-time core of such a machine, on QNX 8.0. A 1-millisecond control loop drives a simulated syringe pump in 0.05-microlitre steps. A resource manager makes the pump a file. An independent watchdog process can cut motor power." |
| 0:30–0:45 | Terminal: `uname -a` showing QNX 8.0, then start `dropkit-hwsim`, `dropkit-wd`, `dropkitd` | "This is QNX 8.0 running on x86-64. The pump and sensors are simulated: this is not a medical device." |
| 0:45–1:05 | `echo "start 10 2" > /dev/dropkit`, then `cat /dev/dropkit` twice; highlight `syringe_gain_est` moving toward 0.98 | "Start ten millilitres an hour. The syringe is 1.5 percent smaller than its label. The controller fuses the motor encoder with a noisy flow sensor and learns the real gain, about 0.98. It corrects the dose online." |
| 1:05–1:20 | Side by side: `02_open` vs `01_closed` report lines `dose.volume_error_pct` and trumpet | "Open loop, the error stays at minus 1.5 percent. Closed loop at 100 millilitres an hour, it is plus 0.06 percent." |
| 1:20–1:40 | `echo "fault occlusion" > /dev/dropkit` → console `ALARM OCCLUSION`, `cat` showing relay=open, latency | "Now clamp the line. DropKit sees steps going in and nothing coming out, and stops the motor in 1.3 seconds, before the pressure even builds. Air, runaway and free flow are caught the same way, in milliseconds." |
| 1:40–2:00 | `echo "hang 300" > /dev/dropkit` → `dropkit-wd: heartbeat stale … MOTOR RELAY OPENED` | "What if the controller itself hangs? The watchdog is a separate, higher-priority process. It opens the motor relay 15 milliseconds after the heartbeat stops." |
| 2:00–2:25 | `00_timing_guard_default` report (TIMING alarm at 0.98 s), then the priority plan table | "Why an RTOS? Timing is a safety input. On this emulated CPU the clock stalls for up to 100 milliseconds, and DropKit refuses to dose: its timing guard stops the pump in under a second. On QNX, the dose loop, the watchdog and the simulated hardware each get a fixed priority, and the shared lock uses priority inheritance. A low-priority logger can never stall the dose loop, the classic Mars Pathfinder bug." |
| 2:25–2:40 | Repo page: README, `docs/CODELAB.md` | "Everything is open source under Apache 2.0, with a step-by-step codelab: pulse timers, a resource manager, priority inheritance and a watchdog on QNX 8.0. DropKit. Exact volume, exact time." |

Recording checklist:
- Run `sh scripts/run_demo.sh` before recording, so the summary numbers exist. On QEMU without KVM, use
  `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000` (see README).
- In the stock QEMU image sshd crashes, so record the interactive `/dev/dropkit` part on the QEMU serial
  console, or show the logged runs from `results/qnx800-qemu-tcg-run3/qnx-serial-run3.log`.
- Use a large terminal font (≥ 18 pt). Crop to the terminal.
- Show `uname -a` (QNX 8.0) on screen, as the rules require.
- Keep the final cut under 2:55.
