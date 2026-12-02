# blink_controller

A 10.1" ESP32-P4 display that plugs into a Blink Sync Module 2 as its USB drive, copies every motion
clip to the home server, and shows the cameras at a glance with live view on tap. A hub service and
a web app on the server do the heavy lifting: stills, Blink access, live relay, zones and alerts.

**Status (2026-11-21): running end to end at home.** The Sync Module accepts the display as its USB
drive (high speed, takes it back by itself after a disconnect). The display runs the M1 firmware and
is registered with the hub, which runs on the home server behind Pangolin's sign-in. The Blink plan
was cancelled the same evening: per-event clips now reach the hub 30-45 s after each motion. The hub
has a Blink client, signed in from the web app the same night (camera status, Blink's camera list, snapshots).
Results: [docs/spike_s1_s2_results_v01.md](docs/spike_s1_s2_results_v01.md).

| Part | State |
|---|---|
| [hub/](hub/README.md) | Milestone M1 (clip pump, stills, events, device API) plus the M2 foundations (config, web API, proxy login, retention). 175 tests pass; a simulated display filed 10 clips exactly once through cut connections and torn reads. The Docker image (hub + web app) runs on the home server since 2026-11-21, web app behind Pangolin SSO. Blink client (sign-in with PIN, camera status and list, snapshots) deployed and signed in; the first real sign-in found one parsing fix (Blink's `Client-Id` header). 2026-11-22: live view (M3) in the hub for browsers (MPEG-TS) and displays (JPEG + PCM), 194 tests; deployed, not yet tried on a real camera. Costs and next features: [docs/live_view_costs_and_next_features_v01.md](docs/live_view_costs_and_next_features_v01.md) |
| [contract/](contract/) | Device API, web API, WebSocket messages and config schema, generated from the hub's code |
| [firmware/](firmware/README.md) | Milestone M1 written and built (ESP-IDF 5.5.5, no warnings in its own code, 2.09 MB image in a 6 MB OTA slot): USB drive and card from S1, scan and resumable upload around the core, hub link (register, config with ETag, events socket, commands), summary/status/diagnostics screens, console provisioning. Flashed 2026-11-21: drive ready 337 ms after reset, all safety checks pass, registered with the hub. The core: read-only exFAT/FAT32 reading, readiness rule, drive state machine, write gate, upload protocol, hub messages; 105 PC tests pass. 2026-11-22: live view (M3) written and built as 0.2.0-m3 (tap a tile: video decoded into the panel, sound through the ES8311, Stop/volume/mute strip, quality steps down on a slow link; 2.19 MB image, +3.3 KB static internal RAM); not flashed, never run on the board |
| [webapp/](webapp/README.md) | Web app v1: cameras, events with playback, system with Blink sign-in, settings (cameras page, displays, secrets, all settings); live updates. 92 unit tests and 9 browser end-to-end tests against a real hub pass. Behind Pangolin SSO |
| [spikes/s1_usb_sd](spikes/s1_usb_sd/README.md) | On the board. Bench session 1 done: high-speed socket found (labels are swapped: use "Full Speed USB"), cable verified 5 V-open, 128 GB card reads and writes cleanly. Still to do: the 10 GB write-verify, 40 MHz, Wi-Fi under card load, a capacity check of the no-name card |
| [spikes/s2_sm2_trace](spikes/s2_sm2_trace/README.md) | Enumeration, the module's own format (MBR + exFAT, `.recs/` folder) and an automatic re-attach recorded. Per-event recording seen after the plan was cancelled (names in UTC). Idle behaviour and the 24 h run still to do |
| [spikes/s4_mjpeg](spikes/s4_mjpeg/README.md) | Built, not flashed; PC loopback passes (15 fps) |
| [spikes/h1_blink_client](spikes/h1_blink_client/README.md) | Both Blink clients wrapped behind one interface; 258 offline tests pass. Not run against Blink: the hub took the madmachinations client directly so the sign-in could happen from the web app |
| [spikes/h5_pangolin](spikes/h5_pangolin/README.md) | Ready to run on the home server (about 15 minutes) |

The board's original flash is backed up; see [spikes/s1_usb_sd/backup/](spikes/s1_usb_sd/backup/README.md).

**Next phase (2026-11-28):** the cameras show on the display, but nothing tells Kent when movement
happens: the hub's detection and alert stages are empty and neither the display nor the web app reacts to
a new clip. The approved plan is person/vehicle/animal detection on the hub, alert rules, notifications
through Apprise to services chosen in the web app, a banner and chime on the display, firmware update
over Wi-Fi, then Blink push (one supervised test), a Blink-style clip roll, arm/disarm with hub schedules,
photo capture and card clean-up. See [docs/review_and_next_phase_v01.md](docs/review_and_next_phase_v01.md)
and [docs/n1_alerts_design_v01.md](docs/n1_alerts_design_v01.md).

## Documents

| Document | What it answers |
|---|---|
| [kents_plan_v01.md](kents_plan_v01.md) | The original idea |
| [docs/review_and_next_phase_v01.md](docs/review_and_next_phase_v01.md) | Review of the display, hub and web app (2026-11-28), Blink's paid features against this project, the unofficial API, the push question, the phases |
| [docs/n1_alerts_design_v01.md](docs/n1_alerts_design_v01.md) | How the first phase is built: detection, rules, notifications, web alerts, display banner and chime, update over Wi-Fi |
| [docs/requirements_v01.md](docs/requirements_v01.md) | What the system must do: numbered requirements, priorities, limits, the questions Kent answered (section 7), and a line-by-line trace to the original plan |
| [docs/technical_approach_v01.md](docs/technical_approach_v01.md) | How: architecture, firmware and hub design, the device API, resource plan, spikes, milestones, risks |
| [docs/spike_s1_s2_results_v01.md](docs/spike_s1_s2_results_v01.md) | What the first bench session with the Sync Module measured, and what it changed |
| [docs/research_findings_v01.md](docs/research_findings_v01.md) | The evidence: what is verified, reported or unknown about Blink, the ESP32-P4 and this board, with sources |
| [docs/prior_art_code_study_v01.md](docs/prior_art_code_study_v01.md) | What about 30 similar open-source projects do in code: rules, constants, failure modes, libraries |

Thirteen of those projects are on disk under [reference/](../../reference/README.md) at pinned
commits.

## The five things to know first

1. **The display is the Sync Module's USB drive.** A reset of the display is a drive unplug for the
   Sync Module, so the drive starts first and runs even in safe mode.
2. **The display never writes to the card while the Sync Module owns it**, and never formats it.
3. **It needs a special cable**: USB data and ground only, with the 5 V wire open, and the display on
   its own 2 A supply. A normal cable would tie two power supplies together.
4. **No subscription.** With a Blink plan or trial, per-event clips stop arriving on the drive.
5. **Blink's cloud is still in the loop.** Live view, snapshots and talk go through it using
   unofficial code. Talk to a camera has not been demonstrated by any open project.

## Decisions (2026-11-20)

| Topic | Decision |
|---|---|
| USB offload | The ESP32-P4 emulates the drive itself |
| Clip upload | HTTP from the display to the hub on the home server, which writes to the share |
| Blink access | The hub logs into the Blink account; the display holds no Blink credentials |
| Server side | A standalone Docker service, no Home Assistant |
| Cameras | Three battery cameras and the doorbell: four tiles, no paging |
| Snapshots | Taken when someone asks; scheduled snapshots off |
| Alerts | Slack first, through Apprise; services are configuration |
| Push events | Undecided; off, and not tested, until Kent says yes |
| Web app | React; time zone `Australia/Brisbane` |

## Layout

```
firmware/   ESP-IDF project for the 10.1" board
hub/        Python service and Docker Compose
webapp/     React web app
contract/   API and message schemas shared by all three
spikes/     small throwaway test programs (S1-S5, H1-H5)
docs/       the documents above, later spike reports
```

## Next steps

Spikes S1 (sockets, cable, SD card), S2 (does the Sync Module accept the display as a drive) and
H1 (Blink login and live view from the server) decide whether the rest is reachable. They are
described in section 7 of the technical approach.

Parts needed for S1: a 64 GB high-endurance microSD card, a USB-A to USB-C cable with its 5 V wire
opened (or a data-only adapter), and a 5 V / 2 A supply for the display.
