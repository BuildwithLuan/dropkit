# DropKit — demo video script (target 2:48, hard limit < 3:00)

Format: screen recording of the QNX 8.0 target (QEMU window or SSH terminal) plus a few slides.
Voice-over in English. Use no copyrighted music and no third-party logos except QNX, as the
rules allow.

The main scene is scenarios 18 and 19: the pump has already stopped, and the danger is what is
still in the line.

| Time | Screen | Voice-over |
|---|---|---|
| 0:00–0:12 | Title card: **DropKit: after the pump stops.** Subtitle: "real-time core for a simulated syringe pump on QNX 8.0". Banner on the same card, kept as a lower third until 0:40: **QEMU TCG simulation · one run per condition · not verified on real hardware · not a medical device** | "A syringe pump sees a blocked line and stops its motor. Is that safe? Not yet. The line is still under pressure." |
| 0:12–0:40 | Scenario 19 report lines from `qnx-serial-run7.log`: `OCCLUSION` 1.37 s after the occlusion; line released 7.00 s after the occlusion, 5.63 s after the alarm; `release.bolus_ul 65.80`. Caption: "measured at the simulated outlet" | "Here the line blocks at 100 millilitres an hour. DropKit stops the forward drive 1.37 seconds later. Seven seconds after the blockage, the line opens. A pump that had already stopped still pushes out 66 microlitres at once, measured at the simulated outlet." |
| 0:40–1:00 | Scenario 18 next to 19: `alarm.relief_planned_ul 64.6`, `release.bolus_ul 2.28` vs `65.80`. Small caption: "line 30 % softer than assumed: 19.0 µL (host test)" | "So DropKit does not stop at stopping. It backs the plunger off by the volume stored in the line. Same blockage, same release: 2.3 microlitres instead of 66. It depends on knowing the line: if it is 30 percent softer than assumed, 19 remain." |
| 1:00–1:12 | 22 vs 23: onset → alarm about 3.04 s; `delivered_after_alarm_ul` 0.00 vs 122.67, caption "measured at the simulated outlet" | "Free flow is the same lesson. A siphon doesn't care that the motor stopped. DropKit closes the line clamp: zero instead of 123 microlitres after the alarm." |
| 1:12–1:25 | Architecture diagram from the README | "Under this is a real-time core on QNX 8.0: a 1-millisecond control loop driving a simulated syringe in 0.05-microlitre steps, with the watchdog and the communication path as separate processes." |
| 1:25–1:35 | Terminal: `uname -a` showing QNX 8.0, then start `dropkit-hwsim`, `dropkit-wd -t 100000`, `dropkitd -s -X -F -T 0 -S 200 -d slowpush_demo`, `dropkit-comm` (emulator settings; see checklist) | "This is QNX 8.0 on x86-64, emulated. The pump and sensors are simulated." |
| 1:35–1:50 | `dropkit-ctl start 10`, `dropkit-ctl status`; cut to 01 vs 02 report lines. Then 12 vs 13: line live 3.0 s vs 65.7 s after Start | "The syringe is 1.5 percent smaller than its label; fusing the encoder with a flow sensor takes a 60-second run from minus 1.8 to minus 0.1 percent. At 1 millilitre an hour, drive slack delays a plain start by over a minute; fast start gets fluid moving in 3 seconds." |
| 1:50–2:08 | Live: `dropkit-ctl bolus 2` → EPERM (limit 1 mL); `dropkit-ctl -a 5000 bolus 0.1` → ETIMEDOUT; `kill -9` dropkit-comm, restart it, `status` still RUNNING; then `dropkit-ctl -a 5000 stop` → accepted | "Commands are checked against a drug library and carry a sequence number and a timestamp: too large, too old or replayed, they are refused. A stop is never refused for its envelope, but it needs the command path. If the communication process dies, the pump keeps running." |
| 2:08–2:20 | Logged scenario 11b: `dropkit-wd: … MOTOR RELAY OPENED`, then the restarted controller's `start refused` | "If the controller hangs, the watchdog, a separate higher-priority process, opens the motor relay once the heartbeat is about 12 milliseconds old in this emulator run. A restarted controller finds the latch set and refuses to start." |
| 2:20–2:35 | `00_timing_guard_default` report (`TIMING`, 0.012 s, 0.000 µL); priority plan table | "Timing is a safety input too. On this emulated clock DropKit's default timing guard refused to dose. On this emulator, without priority inheritance the control loop waited 43 milliseconds for a shared lock instead of 2.6, one run each. Real-hardware timing is our next measurement." |
| 2:35–2:48 | Repo page: README verification table, `docs/CODELAB.md` | "Everything is open source under Apache 2.0, with a codelab whose first step reproduces this release-bolus result. DropKit: what happens after the stop matters." |

Recording checklist:
- The test-status banner must be readable on the first screen (≥ 3 s, large font).
- Run `sh scripts/run_demo.sh` before recording, so the reports exist. On QEMU without KVM, use
  `DK_TIMING_ALARM=0 DK_WD_TIMEOUT_US=100000 DK_SENSOR_STALE_MS=200` (see README); the live part
  uses the same settings as options (`-T 0 -S 200`, `dropkit-wd -t 100000`).
- Fault injection and hang need `dropkitd -F`; they are shown from the logged scenarios so the
  live session never needs a `reset`.
- In the stock QEMU image sshd crashes, so record the interactive `/dev/dropkit` part on the QEMU serial
  console, or show the logged runs from `results/qnx800-qemu-tcg-run7/qnx-serial-run7.log`.
- Say "measured at the simulated outlet" for every volume; never "reaches the patient".
- Use a large terminal font (≥ 18 pt). Crop to the terminal.
- Show `uname -a` (QNX 8.0) on screen, as the rules require.
- Keep the final cut under 2:55.
