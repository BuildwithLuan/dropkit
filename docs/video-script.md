# DropKit — demo video script (target 2:48, hard limit < 3:00)

Format: screen recording of the QNX 8.0 target (QEMU window or SSH terminal) plus a few slides.
Voice-over in English. Use no copyrighted music and no third-party logos except QNX, as the
rules allow.

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:12 | Title card: **DropKit: exact volume, exact time.** Subtitle: "real-time core for precision dosing on QNX 8.0" | "In an operating room, machines push drugs into patients at programmed rates. Infusion pumps, syringe drivers, anesthesia delivery. Exact volume, exact time, and a safe stop when something is wrong." |
| 0:12–0:28 | Architecture diagram from the README | "DropKit is the real-time core of such a machine, on QNX 8.0. A 1-millisecond control loop drives a simulated syringe pump in 0.05-microlitre steps. The watchdog and the communication path are separate processes." |
| 0:28–0:40 | Terminal: `uname -a` showing QNX 8.0, then start `dropkit-hwsim`, `dropkit-wd -t 100000`, `dropkitd -s -X -F -T 0 -S 200 -d slowpush_demo`, `dropkit-comm` (emulator settings; see checklist) | "This is QNX 8.0 on x86-64. The pump and sensors are simulated: this is not a medical device." |
| 0:40–0:58 | `dropkit-ctl start 10`, then `dropkit-ctl status` twice; highlight `syringe_gain_est` moving toward 0.985. Cut to 01 vs 02 report lines | "The syringe is 1.5 percent smaller than its label. DropKit fuses the motor encoder with a noisy flow sensor and learns the real gain. In a 60-second run at 10 millilitres an hour, open loop is off by @@V_OPEN@@ percent, closed loop by @@V_CLOSED@@." |
| 0:58–1:12 | 12 vs 13 report lines (fast start: steady at 18 s; plain start: nothing delivered, UNDER_INFUSION at 49 s) | "At 1 millilitre an hour, drive slack alone swallows the first minute: without help, nothing reaches the patient and the supervisor raises an under-infusion alarm. Fast start takes up the slack and starts the dose clock when the line pressurises." |
| 1:12–1:35 | Logged scenario 07 console (`injecting fault` → `ALARM OCCLUSION … plunger backing off`); then 18 vs 19 `release.bolus_ul` @@V_REL@@ vs @@V_NOREL@@ | "Clamp the line. DropKit sees steps going in and nothing coming out and stops the forward drive in the same control tick, @@V_OCC@@ seconds after the clamp. Then it backs the plunger off. When the line opens, about @@V_REL_SAY@@ microlitres reach the patient instead of 66." |
| 1:35–1:50 | 22 vs 23 `delivered_after_alarm_ul` 0.00 vs @@V_FF@@ | "Free flow can't be stopped by the motor. DropKit closes the line clamp: zero microlitres after the alarm, instead of @@V_FF_SAY@@." |
| 1:50–2:08 | Live, while running: `dropkit-ctl bolus 2` → EPERM (limit 1 mL); `dropkit-ctl -a 5000 bolus 0.1` → ETIMEDOUT; `kill -9` dropkit-comm, restart it, `status` still RUNNING; then `dropkit-ctl -a 5000 stop` → accepted | "Commands are checked against a drug library and carry a sequence number and a timestamp: too large, too old or replayed, they are refused. A stop gets through whatever its envelope. And if the communication process dies, the pump doesn't notice." |
| 2:08–2:20 | Logged scenario 11b: `dropkit-wd: … MOTOR RELAY OPENED`, then the restarted controller's `start refused` | "If the controller itself hangs, the watchdog, a separate higher-priority process, opens the motor relay once the heartbeat is about @@V_WD@@ milliseconds old, in this emulator run. A restarted controller still finds the relay latched open and refuses to start." |
| 2:20–2:35 | `00_timing_guard_default` report; priority plan table | "Why an RTOS? Timing is a safety input. On this emulated CPU the clock stalls, and DropKit refuses to dose. On QNX every part gets a fixed priority and the shared lock uses priority inheritance. On this emulator, with inheritance off, the control loop waited @@V_PIOFF@@ milliseconds for the lock instead of @@V_PION@@, in one run each. Real-hardware jitter is our next measurement." |
| 2:35–2:48 | Repo page: README, `docs/CODELAB.md` | "Everything is open source under Apache 2.0, with a step-by-step codelab: pulse timers, a resource manager, message passing, priority inheritance and a watchdog on QNX 8.0. DropKit. Exact volume, exact time." |

Recording checklist:
- Run `sh scripts/run_demo.sh` before recording, so the reports exist. On QEMU without KVM, use
  `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200` (see README); the live part
  uses the same settings as options (`-T 0 -S 200`, `dropkit-wd -t 100000`).
- Fault injection and hang need `dropkitd -F`; they are shown from the logged scenarios so the
  live session never needs a `reset`.
- In the stock QEMU image sshd crashes, so record the interactive `/dev/dropkit` part on the QEMU serial
  console, or show the logged runs from `results/qnx800-qemu-tcg-run5/qnx-serial-run5.log`.
- Use a large terminal font (≥ 18 pt). Crop to the terminal.
- Show `uname -a` (QNX 8.0) on screen, as the rules require.
- Keep the final cut under 2:55.
