# DropKit — demo video script (target 2:48, hard limit < 3:00)

Format: screen recording of the QNX 8.0 target (QEMU window or SSH terminal) plus a few slides.
Voice-over in English. Use no copyrighted music and no third-party logos except QNX, as the
rules allow.

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:12 | Title card: **DropKit: exact volume, exact time.** Subtitle: "real-time core for precision dosing on QNX 8.0" | "In an operating room, machines push drugs into patients at programmed rates. Infusion pumps, syringe drivers, anesthesia delivery. Exact volume, exact time, and a safe stop when something is wrong." |
| 0:12–0:28 | Architecture diagram from the README | "DropKit is the real-time core of such a machine, on QNX 8.0. A 1-millisecond control loop drives a simulated syringe pump in 0.05-microlitre steps. The watchdog and the communication path are separate processes." |
| 0:28–0:40 | Terminal: `uname -a` showing QNX 8.0, then start `dropkit-hwsim`, `dropkit-wd`, `dropkitd -s -X`, `dropkit-comm` | "This is QNX 8.0 on x86-64. The pump and sensors are simulated: this is not a medical device." |
| 0:40–0:58 | `dropkit-ctl start 10`, then `dropkit-ctl status` twice; highlight `syringe_gain_est` moving toward 0.984. Cut to 01 vs 02 report lines | "The syringe is 1.5 percent smaller than its label. DropKit fuses the motor encoder with a noisy flow sensor and learns the real gain. Over a minute at 10 millilitres an hour, open loop is off by minus 1.7 percent, closed loop by plus 0.3." |
| 0:58–1:12 | 12 vs 13 report lines (fast start: steady at 18 s; plain start: nothing delivered, UNDER_INFUSION at 49 s) | "At 1 millilitre an hour, drive slack alone swallows the first minute: without help, nothing reaches the patient and the supervisor raises an under-infusion alarm. Fast start takes up the slack and starts the dose clock when the line pressurises." |
| 1:12–1:35 | `dropkit-ctl fault occlusion` → console `ALARM OCCLUSION … plunger backing off`; then 18 vs 19 `release.bolus_ul` 2.0 vs 65.8 | "Clamp the line. DropKit sees steps going in and nothing coming out and stops the forward drive in the same control tick, 1.3 seconds after the clamp. Then it backs the plunger off. When the line opens, 2 microlitres reach the patient instead of 66." |
| 1:35–1:50 | 22 vs 23 `delivered_after_alarm_ul` 0.00 vs 122.3 | "Free flow can't be stopped by the motor. DropKit closes the line clamp: zero microlitres after the alarm, instead of 122." |
| 1:50–2:08 | `dropkit-ctl bolus 2` → EPERM; `dropkit-ctl -a 5000 bolus 0.1` → ETIMEDOUT; `dropkit-ctl -a 5000 stop` → accepted (stop is never refused); `kill -9` dropkit-comm, `status` after restart still RUNNING | "Commands are checked against a drug library and carry a sequence number and a timestamp: too large, too old or replayed, they are refused. Only stop always gets through. And if the communication process dies, the pump doesn't notice." |
| 2:08–2:20 | `dropkit-ctl hang 300` → `dropkit-wd: … MOTOR RELAY OPENED` | "If the controller itself hangs, the watchdog, a separate higher-priority process, opens the motor relay 10 milliseconds after the heartbeat stops, and the pump stays stopped until someone resets it." |
| 2:20–2:35 | `00_timing_guard_default` report; priority plan table | "Why an RTOS? Timing is a safety input. On this emulated CPU the clock stalls, and DropKit refuses to dose. On QNX every part gets a fixed priority and the shared lock uses priority inheritance. Even on this emulator, turning inheritance off made the control loop wait 43 milliseconds instead of 3. Real-hardware jitter is our next measurement." |
| 2:35–2:48 | Repo page: README, `docs/CODELAB.md` | "Everything is open source under Apache 2.0, with a step-by-step codelab: pulse timers, a resource manager, message passing, priority inheritance and a watchdog on QNX 8.0. DropKit. Exact volume, exact time." |

Recording checklist:
- Run `sh scripts/run_demo.sh` before recording, so the summary numbers exist. On QEMU without KVM, use
  `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000` (see README).
- In the stock QEMU image sshd crashes, so record the interactive `/dev/dropkit` part on the QEMU serial
  console, or show the logged runs from `results/qnx800-qemu-tcg-run5/qnx-serial-run5.log`.
- Use a large terminal font (≥ 18 pt). Crop to the terminal.
- Show `uname -a` (QNX 8.0) on screen, as the rules require.
- Keep the final cut under 2:55.
