# Blink Controller: functionality and requirements (v01)

Date: 2026-11-20. Source plan: [kents_plan_v01.md](../kents_plan_v01.md). Companions:
[technical_approach_v01.md](technical_approach_v01.md),
[research_findings_v01.md](research_findings_v01.md),
[prior_art_code_study_v01.md](prior_art_code_study_v01.md).

Revised 2026-11-20 after Kent answered the open questions (section 7). Changed by the answers:
section 3.1, FR-USB-02, FR-CLIP-10, FR-STILL-04 and 05, FR-SUM-01, 06 and 08, FR-EVT-04,
FR-ALERT-01 and 03, FR-WEB-01, FR-HUB-01 and 10, NFR-PWR-03.

## 1. Purpose

Turn the 10.1" ESP32-P4 display into a home camera panel for a Blink system:

1. It plugs into the Blink Sync Module 2 as its USB drive, so every motion clip is copied to the home server
   automatically and stays under Kent's control.
2. It shows the cameras at a glance, and a live view with sound on tap.
3. A web app on the home server offers the same views from a browser, plus zones and alerts.

## 2. Terms

| Term | Meaning |
|---|---|
| SM2 | Blink Sync Module 2, the only Blink hub with a USB-A storage port |
| Display | The Guition JC8012P4A1C 10.1" ESP32-P4 board running this project's firmware |
| Hub | The `blink-hub` service in a Docker container on the home server |
| Home server | Kent's server at home: Docker host and NAS in one box |
| Share | The folder on the home server's storage where clips, stills and the config file live |
| Clip | A motion-triggered MP4 recording written by the SM2 |
| Still | A single image of a camera: extracted from a clip, or a snapshot requested from Blink |
| Snapshot | A new still requested from a camera through Blink's cloud; it wakes the camera |
| Live view | An on-demand video and audio stream from a camera, relayed through Blink's cloud |
| Talk | Sending microphone audio to a camera's speaker |
| Pangolin | The reverse proxy with single sign-on that fronts the home server's web apps |

## 3. Context

### 3.1 What Kent has

- Three Blink battery cameras (Outdoor 4 and/or Outdoor 3rd gen) and one Blink Video Doorbell:
  **four cameras in total**, on one SM2.
- **No Blink subscription.** This matters: only without a plan does the SM2 write each clip to its
  USB drive as it happens.
- The home server running Docker, also the NAS; Pangolin in front of its web apps. The clip library starts in
  the share `\\<server>\<share>\Blink`.
- The 10.1" display board, with 2.4 GHz Wi-Fi. It can sit next to the SM2 on a short cable.
- Local time zone: `Australia/Brisbane`.

### 3.2 Decisions already made (2026-11-20)

| # | Decision |
|---|---|
| D1 | The display emulates the USB drive itself (not a Raspberry Pi, not cloud download) |
| D2 | The display uploads clips over HTTP to the hub, which writes them to the share. The display does not speak SMB |
| D3 | The hub logs into Kent's Blink account using the unofficial cloud API |
| D4 | The hub is a standalone container. No Home Assistant dependency |

### 3.3 Hard limits found in research

These are facts about Blink and the hardware that no design can remove. Evidence is in the research
findings.

| # | Limit | Effect on requirements |
|---|---|---|
| L1 | Blink has no local API and no official developer API | Live view, snapshots, status and talk depend on Blink's cloud and on unofficial code that breaks when Blink changes things |
| L2 | No replacement firmware exists for any Blink device; camera USB ports are power only | The firmware item in v01 is closed as not feasible |
| L3 | Cameras appear to need a live cloud session to record, even to local storage | Clips stop during an internet outage longer than about a minute; nothing here can prevent that |
| L4 | Live view without a plan: 5 minutes per session, one live view per sync module at a time | The summary screen shows stills, not four live videos |
| L5 | Every snapshot or live view wakes a battery camera | Refresh rates are deliberately slow and capped |
| L6 | No open code has been shown to play audio out of a Blink camera | Talk is a "Could" requirement behind a go/no-go test |
| L7 | The display sits in the SM2's storage path | Any reset of the display is a drive unplug for the SM2 |
| L8 | The board's USB sockets share one 5 V rail | A special data cable and a separate power supply are required |
| L9 | The ESP32-P4 cannot decode the cameras' H.264 video at a usable rate | The hub converts live video to JPEG frames; clips are not played on the display |
| L10 | The SM2 never deletes clips and stops recording when the drive is nearly full | The system must manage free space on the card |
| L11 | Activating a Blink plan or trial stops per-event clips to USB | The system must notice and say so |

### 3.4 Priorities and milestones

Priority: **Must** (the product is not useful without it), **Should** (expected, can follow),
**Could** (wanted, depends on a spike or on spare effort).

Milestones (detail in the technical approach): **M1** clip pump, **M2** summary + hub + web v1,
**M3** live view, **M4** zones + alerts, **M5** talk, **M6** lifecycle and hardening.

The "v01" column traces each requirement to a line of `kents_plan_v01.md` (E = ESP Device,
W = Webapp, F = Firmware; "new" = added by research).

## 4. Functional requirements

### 4.1 FR-USB: USB drive emulation

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-USB-01 | The display shall present itself to the SM2 as one USB mass-storage drive on its high-speed USB socket. | Must | M1 | E1 |
| FR-USB-02 | The drive's storage shall be a removable microSD card in the board's card slot, 32 GB to 256 GB (64 GB recommended). Blink accepts 1-256 GB. Why a card is needed at all: section 7.1. | Must | M1 | E1 |
| FR-USB-03 | The card shall be formatted by the SM2 through the Blink app. The display shall never format, repair or re-partition the card. | Must | M1 | new |
| FR-USB-04 | While the SM2 owns the drive, the display shall send no write or erase command to the card. | Must | M1 | new |
| FR-USB-05 | The drive shall be available to the SM2 within 1.5 s of power-on or reset, before the screen, Wi-Fi or hub link start, and also in safe mode. | Must | M1 | new |
| FR-USB-06 | The drive shall keep working when Wi-Fi, the hub or Blink's cloud is unavailable. | Must | M1 | new |
| FR-USB-07 | The display shall detect whether the SM2 is attached and show it. | Must | M1 | new |
| FR-USB-08 | The display shall report the drive's state: SM2 attached / idle / writing, scanning, uploading, cleanup, error; filesystem type; card size and free space; time of the SM2's last write. | Must | M1 | new |
| FR-USB-09 | The display shall warn when free space falls below a configurable level (default 4 GB), far above the SM2's 375 MB cut-off. | Must | M1 | new |
| FR-USB-10 | When the card holds no supported filesystem or no `blink/` folder, the display shall keep serving the SM2 and show "waiting for Blink to format the drive". | Must | M1 | new |
| FR-USB-11 | The display shall detect a reformat or card swap and restart its archive tracking for the new volume. | Must | M1 | new |
| FR-USB-12 | On repeated card errors the display shall retry, show the fault, and report it to the hub. It shall not present a failing drive silently. | Must | M1 | new |
| FR-USB-13 | The options screen shall offer "prepare to unplug": wait for the SM2 to go idle, detach the drive, and say when the card or cable can be removed. | Should | M2 | new |
| FR-USB-14 | Planned restarts (firmware update, reboot from the menu) shall wait for the SM2 to be idle and warn that the SM2 will see the drive disappear. | Should | M1 | new |

### 4.2 FR-CLIP: clip archiving

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-CLIP-01 | The display shall find new clips on the card without detaching the drive from the SM2. | Must | M1 | E1.a |
| FR-CLIP-02 | A clip shall be uploaded only when it is complete: in a dated folder, at least 64 KiB, unchanged between two scans at least 10 s apart, and structurally a whole MP4 file. | Must | M1 | new |
| FR-CLIP-03 | The display shall upload each complete clip to the hub over HTTP on the LAN. The hub shall store it on the share. | Must | M1 | E1.a (changed by D2) |
| FR-CLIP-04 | Uploads shall be resumable and idempotent: after any interruption or power loss the share holds exactly one complete copy of each clip. | Must | M1 | new |
| FR-CLIP-05 | When the hub is unreachable, clips shall wait on the card and upload automatically when it returns. No clip is lost while it remains on the card. | Must | M1 | new |
| FR-CLIP-06 | A clip should be on the share within 2 minutes of the SM2 finishing it (95th percentile, hub reachable). | Should | M1 | new |
| FR-CLIP-07 | Uploaded clips shall stay on the card, so the Blink app can still play them. | Must | M1 | new |
| FR-CLIP-08 | After an outage, the newest clips shall upload first. | Should | M1 | new |
| FR-CLIP-09 | The hub shall check each received clip (size, checksum, playable) and ask the display to resend a bad one. | Must | M1 | new |
| FR-CLIP-10 | The hub shall name and file clips by camera and local date and time, taken from the clip's path (which is UTC), not from file timestamps. Local time is the configured time zone, initially `Australia/Brisbane`. Both SM2 folder layouts shall be accepted. | Must | M1 | new |
| FR-CLIP-11 | Card cleanup shall delete only clips the hub confirms it holds, oldest first, keeping the newest N days (default 30) and the SM2's folder skeleton. | Must | M1 (manual), M6 (scheduled) | new |
| FR-CLIP-12 | Cleanup shall run only when the SM2 is idle, in a configurable night window, for a bounded time, and shall always reattach the drive afterwards. | Must | M6 | new |
| FR-CLIP-13 | If Blink's own eject and mount calls prove usable, cleanup should be coordinated through them so the SM2 is never surprised. | Could | M6 | new |
| FR-CLIP-14 | The daily-backup folder (`blink_backup/`) should be archivable as an option, for the case where a plan is active. | Could | M6 | new |

### 4.3 FR-STILL: stills

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-STILL-01 | The hub shall extract stills from every archived clip and keep the latest per camera. This costs no camera battery. | Must | M1 | E1.b |
| FR-STILL-02 | The hub shall serve stills at the size a client asks for (display tile, web thumbnail, full size). | Must | M1 | E1.b |
| FR-STILL-03 | Every still shown shall carry its age and source (clip or snapshot). | Must | M2 | new |
| FR-STILL-04 | A user shall be able to request a fresh snapshot of a camera from the display and the web app. This is the normal way to get a fresh picture: a camera is woken only when someone asks. | Must | M2 | E2.a |
| FR-STILL-05 | Scheduled snapshots shall be configurable per camera, **off by default**, with a minimum interval enforced by the hub (default floor 15 minutes) and a battery warning in the UI. | Should | M2 | E2.a "refresh rate configurable" |
| FR-STILL-06 | Redrawing a screen shall never wake a camera. Screens always show the hub's cached stills. | Must | M2 | new |

### 4.4 FR-SUM: summary screen

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-SUM-01 | The display shall show a landscape summary of up to 4 cameras: one camera full size, two side by side, three or four in a 2x2 grid. Kent's four cameras fill the 2x2 grid. | Must | M2 | E2.a |
| FR-SUM-02 | Each tile shall show the still, camera name, still age, battery state, online state, and time of last motion. | Must | M2 | E2.a |
| FR-SUM-03 | A tile shall be marked when new motion arrives and until it is viewed. | Should | M2 | new |
| FR-SUM-04 | A status bar shall show time, Wi-Fi, hub link, Blink link, drive state, free space and pending uploads. | Must | M1 (status), M2 | new |
| FR-SUM-05 | A tile shall update within 5 s of the hub having a new still. | Should | M2 | E2.a |
| FR-SUM-06 | Which cameras appear, and in what order, shall be configurable. Paging for more than 4 cameras is not built until a fifth camera exists. | Should | M2 | E2.c |
| FR-SUM-07 | The system's armed state shall be shown and changeable from the summary. | Should | M2 | new |
| FR-SUM-08 | A long press on a tile should offer: refresh snapshot (from M2, see FR-STILL-04), recent events, snooze alerts. | Should | M2, M4 | new |
| FR-SUM-09 | When the hub is unreachable the summary shall keep showing the last stills with their age and a clear "hub offline" state. | Must | M2 | new |
| FR-SUM-10 | The screen shall dim or sleep on a schedule and wake on touch; waking on motion or a doorbell press shall be configurable. | Should | M2 | new |
| FR-SUM-11 | Before M2, a status screen shall show drive state, upload counts and the latest clip still per camera. | Must | M1 | new |

### 4.5 FR-LIVE: live view

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-LIVE-01 | Tapping a camera tile shall open its live view. | Must | M3 | E2.b |
| FR-LIVE-02 | While connecting, the screen shall show the last still, a progress indication, elapsed time and a cancel control. Typical start is 5-10 s; the hub gives up after 30 s without video. | Must | M3 | new |
| FR-LIVE-03 | Live video shall play at 12 frames per second or better on the display. | Must | M3 | E2.b |
| FR-LIVE-04 | Camera sound shall play through the display's speaker, with volume and mute controls. | Must | M3 | E2.b "speaker volume / off" |
| FR-LIVE-05 | A quality control shall let the user trade frame rate and image quality (v01 "refresh rate"). | Should | M3 | E2.b |
| FR-LIVE-06 | The view shall show the time left in the session. At the cap (default 5 minutes) it shall ask "Continue?" and end if not answered. | Must | M3 | new |
| FR-LIVE-07 | Leaving the view, a timeout or an error shall end the Blink session promptly. | Must | M3 | new |
| FR-LIVE-08 | If another viewer (web app or second display) is watching the same camera, the display shall join that session. If a different camera on the same SM2 is live, the display shall say so and offer to take over. | Must | M3 | new |
| FR-LIVE-09 | When live view cannot start, the reason shall be shown in plain words: Blink login needed, Blink unreachable, camera offline, hourly limit reached, cooling down after a failure. | Must | M3 | new |
| FR-LIVE-10 | The display shall not retry a failed live view on its own. | Must | M3 | new |
| FR-LIVE-11 | The microphone shall be off unless the user holds the talk control; an on-screen indicator shall show when it is live. The control is hidden when the hub reports talk is unavailable. *Status 2026-11-22: the web app's control follows this as a mute/unmute toggle (Kent asked for "mute/unmute like the esp"), starting muted, with a "Mic live" indicator; the display has no microphone path yet.* | Could | M5 | E2.b "mute mic" |
| FR-LIVE-12 | Full two-way conversation without holding a button should follow if echo cancellation proves workable on this board. | Could | M5 | E2.b |

### 4.6 FR-OPT: options and provisioning

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-OPT-01 | On first boot the display shall let the user enter Wi-Fi details, the hub address and the device key on screen. | Must | M1 | E2.c |
| FR-OPT-02 | Settings local to the display (brightness, sleep schedule, volume, microphone gain) shall be editable on screen and kept on the device. | Must | M2 | E2.c |
| FR-OPT-03 | Shared settings shall be editable on the display where it makes sense: camera order and visibility, snapshot interval, live-view defaults, alerts on/off and snooze, zones on/off, card retention. | Should | M2-M6 | E2.c |
| FR-OPT-04 | A storage page shall show card size and free space, filesystem, SM2 state, pending uploads, last upload, and offer manual cleanup and "prepare to unplug". | Must | M1-M2 | new |
| FR-OPT-05 | A system page shall show firmware and hub versions, the event journal, Blink login state, and offer reboot and firmware update, each with the SM2 warning. | Must | M2 | new |
| FR-OPT-06 | Zone drawing on the display (rectangles by touch). The web app is the primary editor. | Could | M6 | E3.a |

### 4.7 FR-EVT: events

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-EVT-01 | The hub shall record events: clip archived, motion, doorbell press, alert sent, and system events (drive, storage, login, device link). | Must | M1 | new |
| FR-EVT-02 | The hub shall push events to displays and open web pages within 2 s of knowing them. | Must | M2 | new |
| FR-EVT-03 | The display and web app shall list recent events with a still. | Should | M2 | new |
| FR-EVT-04 | The hub should receive Blink's push notifications so that motion and doorbell presses arrive within seconds. Experimental, a configuration switch, **off by default**. Not enabled, and spike H4 not run, until Kent says yes (Q7). | Could | M4 | new |
| FR-EVT-05 | On a doorbell press the display should chime and show a banner; opening the doorbell's live view automatically shall be configurable. | Could | M4 | new |
| FR-EVT-06 | Without push, motion and doorbell presses shall still be detected when their clip is archived. | Must | M1 | new |
| FR-EVT-07 | Playing an archived clip on the display (hub converts it to the live-view format). | Could | M6 | new |

### 4.8 FR-CFG: configuration

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-CFG-01 | Shared configuration shall be one JSON document on the share with three trees: `system`, `esp_devices` (one entry per display) and `webapp`. | Must | M2 | E2.c |
| FR-CFG-02 | The hub shall validate every change against a schema and refuse invalid ones. | Must | M2 | new |
| FR-CFG-03 | Each saved version shall be numbered; the last N versions shall be kept for rollback. | Should | M2 | new |
| FR-CFG-04 | Hand edits to the file on the NAS should be picked up after validation; an invalid hand edit shall be reported and ignored. | Should | M2 | E2.c |
| FR-CFG-05 | Secrets (Blink tokens, device keys, notification service addresses with credentials) shall not be stored in the share copy. | Must | M2 | new |
| FR-CFG-06 | Each display shall cache its part of the configuration and start from the cache when the hub is unreachable. | Must | M2 | new |
| FR-CFG-09 | Each camera shall have a `highlights` block in `system.cameras[]` with `doorbell` (only offered for a doorbell camera), `motion` and `clip`, each `{on, s}` (default on, 30 s, 5 to 300 s), edited in Settings, Cameras and carried to displays and web viewers on the camera list (`hl`: `bell_s`, `mov_s`, `clip_s`, 0 = off) so a viewer who cannot read the configuration honours it. | Must | N1b | Kent 2026-11-28 |
| FR-CFG-07 | Displays and web pages shall be told when the configuration changes. | Must | M2 | new |
| FR-CFG-08 | What a display needs in order to reach the hub (Wi-Fi, hub address, key) shall live on the display, not in the shared file. | Must | M1 | new |

### 4.9 FR-ZONE: change detection in zones

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-ZONE-01 | A user shall be able to define named zones per camera as polygons drawn on a still. | Must | M4 | E3.a |
| FR-ZONE-02 | A zone shall be either "watch here" or "ignore here". | Must | M4 | E3.a |
| FR-ZONE-03 | Each zone shall have its own sensitivity. | Should | M4 | E3.a |
| FR-ZONE-04 | For every archived clip the hub shall measure motion inside each zone and store the result with the event. | Must | M4 | E3.a |
| FR-ZONE-05 | Whole-picture changes (lights switching, infrared mode changing) shall not count as motion in a zone. | Should | M4 | new |
| FR-ZONE-06 | Zones shall stay valid when the picture size changes (stored as fractions of the picture). | Must | M4 | new |
| FR-ZONE-07 | Scene-change detection between scheduled snapshots and a reference picture (for example "the gate is open"). | Could | M6 | E3.a |
| FR-ZONE-08 | Re-running detection on stored clips after zones change. | Could | M6 | new |
| FR-ZONE-09 | Showing or changing Blink's own motion settings (clip length, retrigger time, sensitivity). | Could | M6 | new |

### 4.10 FR-ALERT: alerts

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-ALERT-01 | The hub shall send alerts through Apprise to the services the user configures (email, Slack, Discord and others). Slack is the first service set up and tested; the list is configuration, not code. | Must | M4 | E3.b |
| FR-ALERT-02 | Alert rules shall select by camera, required zones, days and times, and system armed state. | Must | M4 | E3.b |
| FR-ALERT-03 | An alert shall carry the camera, time, zones, a still image and a link to the event in the web app. For Slack the still needs a Slack app with a bot token; a plain incoming webhook delivers the text and link only. | Must | M4 | E3.b |
| FR-ALERT-04 | Repeated motion shall not flood: a per-camera cooldown (default 120 s) applies, and one event produces at most one alert plus one upgrade. | Must | M4 | new |
| FR-ALERT-05 | Alerts for a camera shall be snoozable for a chosen time from the display and the web app. | Should | M4 | new |
| FR-ALERT-06 | System alerts shall cover: card nearly full, card error, no clips for N hours, Blink login needed, a display offline, share nearly full, camera battery low or offline. | Should | M4 | E2.c "System wide settings (eg alerts)" |
| FR-ALERT-07 | A test button shall send a sample alert to each configured service. | Should | M4 | new |
| FR-ALERT-08 | Failed sends shall be logged and retried with increasing delay. | Should | M4 | new |

### 4.11 FR-WEB: web app

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-WEB-01 | The hub shall serve a web app reachable through Pangolin at the host name given in Q4. The public address is a configuration value; alert links are built from it. | Must | M2 | W1 |
| FR-WEB-02 | The web app shall take the user's identity and role from Pangolin's headers, accept them only from Pangolin, and deny access when they are missing. | Must | M2 | W1.a |
| FR-WEB-03 | Roles: `admin` (everything) and `viewer` (watch, browse, snooze). *Status 2026-11-28: replaced by FR-SEC-01: three ordered roles, and snooze is `family`.* | Must | M2 | new |
| FR-WEB-04 | A dashboard shall show the camera grid with the same information as the display. | Must | M2 | W1.b |
| FR-WEB-05 | An events page shall list clips by time with filters, play and download them, and let a user pin or mark them reviewed. | Must | M2 | W1 "access the stored files" |
| FR-WEB-06 | Live view with sound shall work in the browser, including through Pangolin from outside the house. | Must | M3 | W1.b "view and listen" |
| FR-WEB-07 | Talk from the browser (hold to talk). Depends on the same go/no-go test as FR-LIVE-11. *Status 2026-11-22: built as an experimental mute/unmute microphone in live view (hub `talk.py`, uplink per blinkpy PR #1303); whether the camera plays it waits for Kent's first try.* *Status 2026-11-28: heard at the doorbell with the uplink `pts90k`, now the default; loudness and start delay in 4.17.* | Could | M5 | W1.b "talk" |
| FR-WEB-08 | Admins shall edit zones, alert rules and the shared configuration in the web app. | Must | M2-M4 | E2.c |
| FR-WEB-09 | A system page shall show each display (online, drive state, versions), the Blink login state with the sign-in flow, share usage and logs. | Must | M2 | new |
| FR-WEB-10 | The web app shall be usable on a phone. | Should | M2 | new |
| FR-WEB-11 | Arm/disarm and snapshot refresh shall be available. | Should | M2 | new |

### 4.12 FR-HUB: hub service

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-HUB-01 | The hub shall run as one Docker Compose project on the home server, with its data on the share and its secrets in a private volume. Which folder is the share shall be a deployment setting (initially `\\<server>\<share>\Blink`), changeable without touching code. | Must | M1 | W1 |
| FR-HUB-02 | Clip archiving, stills, zones and alerts shall work with no Blink login at all. | Must | M1 | new |
| FR-HUB-03 | Blink sign-in shall be done by the user in the web app, including the two-factor step. The hub shall keep the session alive by itself afterwards. | Must | M2 | new |
| FR-HUB-04 | The hub shall never attempt a full sign-in on its own. When the session is lost it shall show "Blink login needed" on every screen and wait for the user. | Must | M2 | new |
| FR-HUB-05 | The hub shall read camera and sync-module status at a gentle rate (60-300 s) and back off on errors. | Must | M2 | new |
| FR-HUB-06 | Commands that wake a camera shall be serialised and rate-limited per camera. | Must | M2 | new |
| FR-HUB-07 | Live sessions shall follow the session rules in the technical approach: one per sync module, shared between viewers, capped, no automatic retry. | Must | M3 | new |
| FR-HUB-08 | The hub shall not ask Blink's cloud for the SM2's clip list in the background. | Must | M2 | new |
| FR-HUB-09 | Each display shall have its own key; the hub shall track each display's last contact and reported health. | Must | M1 | new |
| FR-HUB-10 | The share's clip library shall be pruned by age and by a size cap, both configurable (defaults: 30 days for alert clips, 10 days for the rest, 200 GB); pinned and recent clips are kept. | Should | M4 | new |
| FR-HUB-11 | The device API shall be written down as a machine-readable contract shared by firmware, hub and web app. | Must | M1 | new |
| FR-HUB-12 | Blink access shall sit behind one internal interface so the client library can be replaced. | Must | M2 | new |

### 4.13 FR-OTA and FR-HEALTH

| ID | Requirement | Pri | MS | v01 |
|---|---|---|---|---|
| FR-OTA-01 | The display's firmware shall be updatable from the hub over the LAN, with automatic rollback if the new image fails to start the drive and reach the hub. | Should | M1 | new |
| FR-OTA-02 | An update shall wait for the SM2 to be idle. | Should | M1 | new |
| FR-HEALTH-01 | The display shall send a heartbeat with memory, Wi-Fi, drive and upload figures. | Must | M1 | new |
| FR-HEALTH-02 | The display shall keep a persistent event journal and store a crash dump for diagnosis. | Must | M1 | new |
| FR-HEALTH-03 | Watchdogs shall cover the UI, the upload path and the drive; after three crashes in a row the display shall start in safe mode, in which the drive still works. | Must | M1 | new |
| FR-HEALTH-04 | The hub shall raise "no clips for N hours" (default 24), which catches a plan being activated, an internet outage, or a detached drive. | Should | M4 | new |

### 4.14 Next phase (added 2026-11-28)

Added after Kent reported that movement is not visible on the display or in the web app. Reasons,
research and phasing are in [review_and_next_phase_v01.md](review_and_next_phase_v01.md); the first
phase is designed in [n1_alerts_design_v01.md](n1_alerts_design_v01.md). These refine FR-ZONE and
FR-ALERT where they overlap: detection of *what* moved (person, vehicle, animal) comes before motion
inside zones, and the zone filter then applies to what was detected.

| ID | Requirement | Pri | Phase |
|---|---|---|---|
| FR-DET-01 | For every archived clip the hub shall label what moved (person, vehicle, animal) with a local detector and store the labels, scores and boxes with the event. Nothing leaves the server. | Must | N1a |
| FR-DET-02 | Detection shall run in a separate process with a time limit, newest clips first, and a failing or missing detector shall never stop clip filing. | Must | N1a |
| FR-DET-03 | Objects that do not move (a parked car) shall not count towards a label. | Should | N1a |
| FR-DET-04 | The event's main still shall be the frame where the label was most certain. | Should | N1a |
| FR-ALERT-09 | A rule shall be able to require labels, so that only chosen kinds of movement (for example a person) alert. Without the detector, such a rule shall not fire. | Must | N1a |
| FR-ALERT-10 | Alerts older than a limit (default 10 min) shall not be sent, and an event and rule shall alert at most once, including after re-runs and restarts. | Must | N1a |
| FR-ALERT-11 | There shall be an hourly cap on external sends, with one notice when it is hit. | Should | N1a |
| FR-ALERT-12 | The web app shall show why an alert was or was not sent for an event (matched rule, held back because of snooze, cooldown, age or cap). | Should | N1c |
| FR-ALERT-13 | The same targets shall carry health alerts (FR-ALERT-06, FR-HEALTH-04). | Should | N1c |
| FR-WEB-12 | The web app shall show a new alert at once while a page is open: toast with still, sound after one user gesture, unread count in the navigation and the page title, optional desktop notification. Unread shall be kept per user. | Must | N1a |
| FR-WEB-13 | The web app shall edit alert targets (with a test send) and rules, and filter events by label and unread. | Must | N1a |
| FR-WEB-14 | The web app shall draw zones on a still and show the display log and metrics. | Should | N1c |
| FR-WEB-15 | A clip roll like Blink's: day timeline, filters, mark all reviewed, bulk delete, visits grouped across cameras, text digest. | Should | N2 |
| FR-WEB-16 | Arm and disarm, per-camera motion on/off, and hub-run schedules; Blink's camera settings shown read-only. | Should | N3 |
| FR-SUM-12 | On an alert the display shall show a banner with the still and title on every screen except live view, play a short chime outside quiet hours (at most one per 30 s), wake from dim, and mark the camera's tile. No audio files; the chime is synthesised. | Must | N1b |
| FR-SUM-13 | (Reworked 2026-11-28, Kent.) A camera's tile shall carry up to one of three highlights, each drawn as a 6 px border over the picture and never over its middle, strongest first: **doorbell press** (Blink push; green border and a floating bell), **immediate movement** (Blink push; quiet green border and a one-line note "Movement" with its age), **fresh clip** (a motion clip from the Sync Module's queue whose recording ended within 3 minutes of the hub filing it, whether or not an alert rule matches; quiet light yellow border, #F2E27A, and the note "Clip - Movement"; a backlog clip never highlights). A weaker highlight never replaces a stronger one that is on; the same or a stronger one replaces it and restarts its timer. Movement and clip highlights are quiet: no banner, no chime, no wake from dim. A rule-matched alert banners and chimes exactly as in FR-SUM-12 and its border is the yellow clip border unless a stronger highlight is on. A highlight lasts 30 s by default, or until the tile is tapped. Each camera has its own on/off and seconds (5 to 300) for each of the three kinds (FR-CFG-09); a camera without them falls back to the display's `ring_s` / `hl_s` (30 s). Old, superseded wording: "until tapped or 5 minutes (doorbell) / 60 s (camera)". | Must | N1b | Kent 2026-11-28 |
| FR-WEB-17 | (Reworked 2026-11-28.) The web app shall mark the camera's tile as FR-SUM-13 says: the same three highlights, colours (the app's ok green; light yellow #F2E27A), 30 s default, per-camera on/off and seconds read from the camera list every viewer may read (`hl`), the same priority, the same quiet rules (no toast or sound for movement or a clip), the meaning in text as well as colour, and tab hidden / visible handled as before. Only live WebSocket arrivals mark a tile: nothing is highlighted from history when a page opens. | Must | N1a | Kent 2026-11-28 |
| FR-OTA-03 | The hub shall accept a firmware image from an admin, and a display shall download and verify it (SHA-256) and restart only when the drive is write-idle and no live view runs. | Should | N1b |
| FR-STILL-07 | Scheduled snapshots per camera, off by default, with the battery cost shown; a day scrubber and a digest with pictures. | Could | N4 |
| FR-EVT-08 | If Kent confirms after a supervised test (H4), Blink push shall add doorbell-press events and an instant movement marker. Off by default; the clip-based alert path shall not depend on it. Built 2026-11-28 as FR-PUSH-01 to 07 (the movement marker is the quiet `motion` message of FR-PUSH-05); not yet run live. | Could | H4 |
| FR-PUSH-01 | Blink push shall run only when both switches are on: `system.push_events` in the configuration and `BLINK_HUB_PUSH=1` in the hub's environment. With either off the hub shall start no push process and the request guard shall refuse the two Blink paths push needs (`POST /clients/{id}/update`, `POST /api/v*/notification`); every other guarded path stays refused with the switches on. | Must | H4 |
| FR-PUSH-02 | Push shall run in a child process that talks only to Google and reports to the hub over a pipe (length-prefixed JSON). The single Blink call (bind the registration token to the hub's own sign-in) and the receipts shall be made by the hub, once per token, with its own client. | Must | H4 |
| FR-PUSH-03 | A doorbell press shall become an event (kind `doorbell`, source `push`) and a `doorbell` message to displays and web pages within seconds, so the doorbell tile gets the green border and the bell (FR-SUM-13, FR-WEB-17), and it shall go through the alert rules like any event. | Must | H4 |
| FR-PUSH-04 | A second press for the same camera within 90 s, a redelivered push, and a push older than 120 s (or from another account or sender, or for an unknown camera) shall produce no new event or message. The clip that follows a press shall not announce again unless the detector found something to add (reason `press_dedupe`). | Must | H4 |
| FR-PUSH-05 | (Reworked 2026-11-28.) Motion pushes shall be counted, timed and listed on the System page. They shall not raise banners, chimes or wake the screen (that would be hundreds a day). Each accepted one shall also become a short `motion` message (`camera`, `ts`; keys under 24 characters) to displays and web pages, which draw the quiet green movement highlight of FR-SUM-13 and FR-WEB-17. The hub shall send none for a camera whose movement highlight is off, none within 30 s of a doorbell press at the same camera (the press already marks the tile), and at most one per camera per 5 s (a later one restarts the 30 s). Firmware that does not know the type ignores it. | Should | H4 |
| FR-PUSH-06 | The System page and `GET /system` shall show push as off, registering, connected, reconnecting or error with the reason, the age of the last push, counts by kind, the shape (never the value) of the Blink client ids, and a push failure shall be journaled once. A push failure shall never affect clip filing, detection or alerts. | Must | H4 |
| FR-PUSH-07 | No push credential (FCM token, installation or Android identifiers) shall be committed, logged or sent to the web app; they live in the hub's private data folder, owner-only. When Blink gives no usable client id the hub shall say so (with the id's shape) instead of failing silently. | Must | H4 |
| FR-USB-15 | The display shall measure the card's free space, warn before the Sync Module stops recording (375 MB free), and later clean up clips the hub has confirmed. | Should | N5 |

### 4.15 Timeline and export (added 2026-11-28)

Kent's words: "a timeline showing all cameras in rows, with resizable from/to date/times, and grey, yellow or green
bars in the row where events occurred, and I can either click on a timeline date/time and see the image, hover as
well, and also play, and also change the timeframe using mouse drag/drop over the bars, or adjust the date/times";
and "an export feature to dump to a usb drive a selected date time and selected cameras" (kents_plan_v02 3.3). Built
2026-11-28: web app `pages/Timeline.tsx`, `components/TimelineChart.tsx`, `TimelineDetail.tsx`, `ExportDialog.tsx`,
`lib/timeline.ts`, `lib/export.ts`; hub `GET /timeline`, `export.py` (`GET /export/plan`, `GET /export.zip`,
`POST /export/log`).

| ID | Requirement | Pri | Phase |
|---|---|---|---|
| FR-WEB-18 | A Timeline page (`/timeline`, every role) shall show one row per visible camera in configuration order over a shared time axis in the hub's zone (dates above, wall-clock ticks below, a "now" line), with the camera's event count for the range. | Must | N1 |
| FR-WEB-19 | The range shall be set with editable from / to date-times, presets (1 h, 6 h, 24 h, 3 d, 7 d, Today, Yesterday), earlier / later steps, Now and a "follow now" mode that slides with the clock; it shall be kept in the address (`last=6h`, or `from` / `to` as wall time in the hub's zone, plus hidden cameras, filters and the selected event) so a link or reload restores it. Default the last 24 h; span 5 minutes to 31 days. | Must | N1 |
| FR-WEB-20 | Dragging across the bars shall select a stretch and zoom to it (Esc cancels); Shift- or middle-drag, sideways scrolling and Shift+wheel shall pan; Ctrl+wheel and a trackpad pinch shall zoom around the pointer while a plain wheel scrolls the page; double-click zooms out; "Back" restores earlier ranges; on a touch screen one finger dragging sideways selects and two fingers pan and pinch; arrow keys pan, + and - zoom, and the bars are reachable with Tab and arrow keys and shown with Enter. | Must | N1 |
| FR-WEB-21 | Each event shall be a bar from its start to its end, at least 3 px wide, coloured by one mapping: **blue** a doorbell press (a tall marker with a bell), **green** an event an alert rule fired for, **yellow** a clip in which the detector found a person, vehicle or animal without an alert, **grey** nothing found or not analysed (Kent, 2026-11-28). Colour is never the only signal (names for screen readers, the marker shape, a legend). Bars that would overlap far out merge into a striped cluster with a count, coloured by its strongest member (doorbell > alert > something seen > nothing), which zooms in on click. The selected event is always drawn on its own. | Must | N1 |
| FR-WEB-22 | Hovering a bar shall show a card with the event's thumbnail, camera, what was seen with scores, time, length and alert title; hovering empty track shall show the time. Only thumbnails are loaded for this. | Must | N1 |
| FR-WEB-23 | Clicking a bar shall show it in a detail panel (a bottom sheet on a phone): the large still with the detector's boxes, the facts, Play (the clip plays in the panel), Open event, and earlier / later on the same camera and on all cameras, moving the range when the next event is outside it. A click on empty time shall select the nearest event on that row within a few pixels, or say what is nearest before and after. | Must | N1 |
| FR-WEB-24 | Filters: cameras shown or hidden, what was seen (person, vehicle, animal, doorbell, nothing) and the colours (legend entries switch them). New events shall appear without a reload while the range holds them, and the range slides while following now. | Should | N1 |
| FR-WEB-25 | The hub shall answer `GET /timeline?from&to&camera&order&limit` with compact typed rows (id, camera, start, end, kind, source, labels with scores, analysis state, alert fired and title, thumbnail and clip available), counts per camera, at most 5,000 rows with a `truncated` flag (the page shades and names what was not loaded). Smooth with 2,000 events; works at 380 px wide without sideways scrolling; empty, loading and error states. | Must | N1 |
| FR-WEB-26 | Export to a USB drive: an Export button on the Timeline (admin; one place in the hub, `export.EXPORT_ROLES`, to add the family role) opens a dialog with the Timeline's range and shown cameras, adjustable, an option for a still per clip, and the count and size before starting; a confirmation above 5 GB; refused above `system.export.max_gb` (default 50). | Should | N1 |
| FR-WEB-27 | An export shall be written either straight into a folder the person picks (File System Access API, Chrome and Edge on a computer: progress, cancel, files already there with the same size skipped so a second run resumes) or as one ZIP the hub streams (stored, ZIP64, no temporary file, constant memory) for every other browser. Files: `<camera>/<YYYY-MM-DD>/<HH-MM-SS>_<what>.mp4` in the hub's zone with a thumbnail beside each, `export.csv` (camera, start, length, what was seen, alert, file, SHA-256) and a self-contained `index.html` that plays the clips from the drive without the hub. Each export is a system event (who, range, cameras, count, bytes). | Should | N1 |

### 4.16 Doorbell press opens live view (added 2026-11-28)

Kent's words: "doorbell press = live view - yes please. After an amount of time, this should go back to home page",
and he asked whether the web app does it too. Built 2026-11-28 (not yet seen on the board or with a real press): hub
`system.live.doorbell_s` (`config_models.LiveCfg`) and `GET /me` `live_doorbell_s`; web app `lib/doorbellLive.ts`,
`components/LiveHost.tsx`, `LiveView.tsx` (`autoClose`), `Toasts.tsx` (Watch live, the switch), `state/alerts.tsx`;
firmware 0.3.2-db-dev `bc_live_limit_t` (blink_core), `live_session.c`, `ui_live.c`.

| ID | Requirement | Pri | Phase |
|---|---|---|---|
| FR-LIVE-13 | `system.live.doorbell_s` (default 60, 15 to 300) shall be how long a live view opened BY a doorbell press runs before it closes by itself, counted from its first picture (a refusal or an end shown without a picture counts from then in the web app). One value serves displays and web pages. The display reads it from `GET /device/config` (key under 24 characters); every web role reads it on `GET /me` as `live_doorbell_s`, since `GET /config` is admin-only. A missing value means 60 on both (old hub, new display or page; a new hub's extra key is ignored by old firmware). | Must | N1 |
| FR-LIVE-14 | On the display, a session opened by a doorbell press (`device.live.auto_open_doorbell`, FR-EVT-05) shall end after `doorbell_s` seconds of picture and return to the summary screen as a normal end does (DELETE to the hub, a short message), the strip's countdown showing the sooner of that limit and the hub's cap. Any touch on the live screen other than Stop (the picture, the strip, volume or mute) shall make it an ordinary session that runs to the cap. Stop works as before; a session opened from a tile has no doorbell limit. | Must | N1 |
| FR-LIVE-15 | The hub shall never start a Blink live session because of a press: sessions start only when a display or a browser asks (POST /live), with the usual per-hour open limit and rest time. A refused open shows the hub's reason where it was asked for. | Must | N1 |
| FR-WEB-28 | A doorbell toast shall have a "Watch live" button that opens that camera's live view over the current page; the toast stays (if the hub refuses, the view shows the reason). The doorbell tile's bell takes no clicks, but a click on it reaches the picture under it, which opens the same live view. | Must | N1 |
| FR-WEB-29 | A per-browser setting "Open live view when the doorbell is pressed" (localStorage, default off, in the bell menu with a line of help) shall open the doorbell camera's live view automatically when the page is visible and no live view is open, showing "Opened by the doorbell - closes in N s" counting down from the first picture, and after `live_doorbell_s` close it and return to the page the person was on (the address it had when the view opened). A click, tap or key inside the view shall cancel the auto-close ("Staying open"); Close/Stop work as before. Never for a press older than 30 s, a repeat within the 30 s dedupe window (including the alert for the same press), or in a hidden tab (toast and sound only). | Should | N1 |

### 4.17 Talk loudness and a faster start (added 2026-11-28)

The same evening talk from the browser was **heard at the Blink Video Doorbell** with the uplink variant
`pts90k`, but "very quiet" (the microphone arrived at peak -5 dBFS, rms -29 dBFS), and the first audio
left the hub about 4 s after the unmute. Kent: "can that be a setting in the webapp?". Built 2026-11-28
(tested against the fakes only; not yet heard at the door): hub `talk.py` (`resolve_gain`, warm encoder),
`config_models.py` (`LiveCfg.talk_gain_db`, `CameraCfg.talk_gain_db`); web app `TalkControl.tsx`,
`api/talk.ts` (`saveCameraTalkGain`), `pages/settings/Cameras.tsx` (`TalkLoudness`). Research and the
result: `talk_uplink_research_v01.md`.

| ID | Requirement | Pri | Phase |
|---|---|---|---|
| FR-LIVE-16 | Talk loudness shall be configuration, effective at the next unmute without a restart: `system.live.talk_gain_db` (whole dB, 0 to 24, default 12) for every camera, and an optional `talk_gain_db` per camera (empty = the system value). The hub resolves it at each unmute, first match wins: an admin's `gain` on that unmute (clamped to 0-24; a viewer's is ignored and logged) > the camera's value > `BLINK_HUB_TALK_GAIN_DB` in the hub's environment, only if set (it replaces the system value, never a camera's or an unmute's) > the system value. The boost is a rumble cut, a 4:1 compressor above -28 dBFS with makeup gain, and a limiter at 0.9 of full scale with its auto level off; 0 dB means no filter. Every unmute logs the gain and where it came from, and the mute line logs it beside the microphone's peak and rms. | Must | N1 |
| FR-LIVE-17 | The talk encoder shall be started when the talk socket opens (fed 0.2 s of silence, its output dropped) so that audio flows within a few hundred ms of an unmute. Nothing shall go to Blink before the unmute (no start-audio, no audio), and the microphone starts muted. Every unmute shall get a clean encoder: the one that carried sound is stopped at the mute and a fresh one is warmed, so no sound from before a mute follows the next unmute; a change of encoder settings (bitrate, PNS or loudness) restarts it at the unmute. The hub logs "first audio frame N ms after unmute". | Must | N1 |
| FR-LIVE-18 | The default uplink shall be `pts90k` (heard at the doorbell, 2026-11-28); `pr1303` and the other variants stay selectable per unmute by an admin, and `BLINK_HUB_TALK_VARIANT` still overrides the default. | Must | N1 |
| FR-WEB-30 | Admins only (the same gating as the variant picker: the hub offers it to admins only): the talk control shall have a Loudness slider (0 to 24 dB) that starts at the camera's default and is sent as `gain` with the next unmute only when it differs from it, nothing saved; the text says the default and where it came from, the value in use while live, and that a change takes effect at the next unmute. "Save for this camera" shall store it as the camera's `talk_gain_db` through the configuration save (If-Match; on a 412 read again and change only that field, once; errors shown). Settings > Cameras shall offer each camera's talk loudness beside its highlights: "As all cameras (+N dB)" or its own value on a slider. A viewer sees and sends no loudness. | Should | N1 |

### 4.18 Doorbell press with a picture, and the health watch (added 2026-11-28)

Kent's words: "yes, yes, yes" (plan 5.1) and "also alerts for these things" (plan 5.2). Built 2026-11-28 against
the fakes only (no real press, no real drive removal yet): hub `doorbell_shot.py`, `health.py`, small hooks in
`push.py`, `notify.py` (the `picture` delivery kind), `alerts.py` (`compose`), `hub.py`, `config_models.py`
(`DoorbellCfg`, `HealthCfg`), `messages.py` (`HealthMsg`), `api_web.py` (`GET /health`); web app `lib/health.ts`,
`state/health.ts`, `components/HealthShield.tsx`, `HealthCard.tsx`, `Toasts.tsx`, `state/alerts.tsx`.

| ID | Requirement | Pri | Phase |
|---|---|---|---|
| FR-PUSH-08 | With `system.doorbell.snapshot` on (default), a press heard through push shall make the hub ask that doorbell for a snapshot (the same Blink thumbnail command as the Refresh button) at most once per `system.snapshots.on_request_min_gap_s` per camera (shared with the button), only while Blink's state is ok and no live view of that camera is open. The press's text alert shall go out at once and never wait for it. | Must | N1 |
| FR-PUSH-09 | When the snapshot arrives within `system.doorbell.snapshot_timeout_s` (default 40) it shall become the press event's still and thumbnail and the camera's latest still (`still` and `event_updated` `stills` messages), and each external target that got the press's alert shall get exactly one more delivery in the same alert row, kind `picture`: a second message "<title> - picture" with the picture attached (Apprise cannot edit or thread a sent message). | Must | N1 |
| FR-PUSH-10 | When Blink refuses, is signed out, a live view is open or the snapshot times out, the first clip at that camera starting within `system.doorbell.clip_window_s` (default 120) after the press shall be linked to it both ways (`data.press_event` on the clip's event, `data.picture.clip_event` on the press) and its best frame (a copy) sent as the picture instead. A snapshot that arrives after its timeout is used if no clip frame was sent yet; otherwise it only becomes the camera's latest still. A press older than `system.alerts.max_age_s` gets the picture in the app but no external follow-up. | Must | N1 |
| FR-PUSH-11 | A press shall get at most one picture follow-up. A second press while a snapshot is on its way shares it; a second press inside the gap reuses the last press picture (a copy of the file); a follow-up appended while the text is being sent shall not be lost. | Must | N1 |
| FR-PUSH-12 | What happened shall be kept on the press (`data.picture`: state requested / waiting_clip / sent / off, source snapshot / clip / reused, reason, arrived_s, still, clip_event) and journaled as `doorbell_picture` system events ("snapshot arrived after 8.2 s", "no snapshot (refused: ...)", "used the best frame of the clip"). With the switch off nothing is asked of Blink. A failure here shall never affect the press alert or clip filing. | Must | N1 |
| FR-HEALTH-05 | The hub shall run a health watch every minute (first run a minute after the start): pure checks of a snapshot of state, each giving ok, warn, bad, unknown (the hub cannot tell; never alerts) or off, and one plain sentence. Checks and defaults, each with its own `on` under `system.health`: display not in touch for 10 min (bad); Blink reported the Sync Module's USB drive removed (bad); no clip for 6 h at a camera with at least 3 movement pushes in that time (warn); Blink sign-in not ok for 15 min (bad); push switched on but not connected for 15 min (warn); a camera's battery low (warn); share under 10 % free (warn); a display's card under 2 GB free (warn; unknown, and saying so, while no display reports its free space); detector unavailable (warn); more than 10 Wi-Fi drops in 24 h on a display (warn). This replaces FR-HEALTH-04's default of 24 h. | Must | N1 |
| FR-HEALTH-06 | A change of the announced level among ok, warn and bad shall make one health alert: a system event `health_<check>`, an alerts row with rule `health:<check>` through the alert targets (`system.health.targets`, empty = all; `system.health.external`; the hourly cap applies), and a quiet `health` message to web pages and displays; back to ok is the "recovered" alert. No repeats while a level stays. The last level per check is kept in the table `health_state`, so a restart does not alert again. Snooze `all` holds the alert back (stored, reason `snoozed`, nothing sent or shown) and the level counts as announced. `system.health.enabled` off: shown, never sent. | Must | N1 |
| FR-HEALTH-07 | Blink's `local_storage_usb_removed` and `..._inserted` pushes shall set the drive state (the newer report wins) and wake the watch at once; a display reporting `host_writing` after a removal also clears it. | Must | N1 |
| FR-HEALTH-08 | Every motion push and press the hub accepts shall be kept in `push_marks(camera_id, ts, type)` for 14 days (for the no-clips check; the timeline may draw them). | Must | N1 |
| FR-HEALTH-09 | `GET /health` (every role, a typed response) shall list every check with its level, sentence and since when, the worst level, whether alerts are on and when the checks last ran. | Must | N1 |
| FR-WEB-31 | Every page shall have a small shield in the header (every role): neutral when all is well or not known, amber for warn, red for bad, with a one-line tooltip naming the problems, linking to the Health card on the System page, which lists every check with its level, sentence and since when. A `health` message shall show a quiet toast (no sound, no unread count, no tile) that opens the card. | Must | N1 |
| FR-WEB-32 | A doorbell toast shown before its picture exists shall show the picture when the press's event reports stills (`event_updated` `stills`), without a second toast or sound; the event page shows the picture like any event still. A picture follow-up shall show in the event's delivery list as "<target> (picture): <state>". | Must | N1 |

### 4.19 Roles, origins, security headers and the audit log (added 2026-11-28, plan step 2, `kents_plan_v02.md` 2.1 and 2.2)

Built 2026-11-28 against the fakes only (not deployed): hub `access.py` (the `Require` dependency, the audit
trail), `audit.py` (table `audit`), `websec.py` (Origin rule, headers), `auth.py` (ordered roles, people,
break-glass); web app `lib/roles.ts`, `pages/settings/People.tsx`, `components/ActivityLog.tsx`.

| ID | Requirement | Pri | Phase |
|---|---|---|---|
| FR-SEC-01 | Roles shall be ordered `viewer < family < admin`. Viewer: see cameras, timeline, events and the digest, play clips, live view, mark reviewed, own notification settings. Family: also snooze, request a snapshot, pin a clip, export, talk through a camera (and switch mode, when modes exist), and see where things live: the storage paths and the share's network path on `GET /system`, the displays' addresses (`GET /system`, `GET /devices`; null for a viewer) and a display's journal (`GET /devices/{id}/log`). Admin: everything, including delete, rules, zones, cameras, people, displays, secrets, configuration, the retention sweep and the audit log. Talking to a camera is family, not admin: answering the door is the family's main use, and it acts on the house, so a guest viewer may not; the talk variant and loudness overrides stay admin-only. | Must | 2 |
| FR-SEC-02 | Every route and WebSocket of the web listener shall declare its lowest role with exactly one `access.Require` dependency (`Viewer`/`User`, `Family`, `Admin`), except the listed open paths (`/healthz`, and the signed picture link `GET /push/pic/{event}` of FR-APP-10, whose signature is its only gate); the hub shall refuse to build the app when one has none, and a test shall enumerate every route against a table of expected roles. A refused role answers 403 `<role>_required` (WebSocket: close 1008 before it opens). The web app hides what the role cannot do (`lib/roles.ts`), but the hub enforces it. | Must | 2 |
| FR-SEC-03 | `system.people[]` (id, display name, sign-in names, role) shall be an optional, readable way to give roles; it feeds the same resolution as the proxy's role header and `webapp.users`, the highest role found wins, and a sign-in name may belong to one person only. The display name replaces the sign-in name in the header, the reviewers of an event, the snoozes and the audit log. Admins edit the list on Settings, People. `webapp.roles.family` names the proxy's group(s) for family (default `family`). | Must | 2 |
| FR-SEC-04 | POST, PUT, PATCH and DELETE requests and WebSocket upgrades shall be refused (403 `bad_origin`, logged once per origin) unless their `Origin` (or, without one, the origin of `Referer`) is the origin of `webapp.public_url`, the address the browser used (`Host`), or listed in `webapp.allowed_origins`. A request with neither header and no `Sec-Fetch-*` header (a program, not a page) is allowed; it still needs an identity or the break-glass token. | Must | 2 |
| FR-SEC-05 | Every response of the web listener (pages, API, media, errors) shall carry a Content-Security-Policy that the app runs under without a violation (`default-src 'self'`, `blob:` for the microphone worklet and the live video, `ws:`/`wss:` to the page's own host, `frame-ancestors 'none'`, `object-src 'none'`, `worker-src` and `manifest-src 'self'` for the installable app), `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`, `Referrer-Policy: same-origin`, a `Permissions-Policy` that allows only the microphone (for self), `Cross-Origin-Opener-Policy` and `Cross-Origin-Resource-Policy: same-origin`, and cache rules that keep API answers (`no-store` unless the route sets its own) and media private; hashed assets are cached privately for a year. The Playwright suite fails on any CSP violation. | Must | 2 |
| FR-SEC-06 | An additive table `audit(id, ts, user, role, ip, action, target, detail_json)` shall record each person's first request per day and each role change seen, every state-changing request through the web API (with its status, also when refused), the ZIP export, the talk socket and every break-glass request. Rows are written by the gate, not by the routes, so a new route cannot forget it; request bodies and secret values are never stored (a configuration save records which sections changed). `ip` is the client as the trusted proxy reported it, for the log only. Kept 180 days, pruned by the retention sweep. | Must | 2 |
| FR-SEC-07 | `GET /audit` (admin; filters by user, action and time; cursor paging; typed) and an Activity table on the System page for admins. | Must | 2 |
| FR-SEC-08 | Break-glass (`BLINK_HUB_BREAK_GLASS_TOKEN`) shall be off unless set, shall never apply to a request from a trusted proxy (the token is ignored there), shall be refused when the request carries any `Remote-*` header, and every break-glass request shall be audited. `X-Forwarded-For`, `X-Real-IP`, `Forwarded` and the like shall never change who the hub considers its peer. | Must | 2 |

### 4.20 Phone app and notifications (added 2026-11-28)

Kent: "an installable, offline usable webapp is awesome and I love this" (`kents_plan_v02.md` section 1). The
family is four people on Android phones with Chrome. Built 2026-11-28 against fakes only (no real phone, no
real push service): hub `webpush.py`, `prefs.py`, `api_push.py`; web app `src/sw/`, `src/lib/offline/`,
`src/state/push.tsx`, `src/state/offline.tsx`, `pages/Notifications.tsx`, `components/BottomNav.tsx`,
`components/OfflineBanner.tsx`, `public/manifest.webmanifest`, `public/icons/`.

| ID | Requirement | Pri | Phase |
|---|---|---|---|
| FR-APP-01 | The web app shall be installable: a manifest (`display: standalone`, start URL and scope `/`, theme and background colours from the app's tokens, icons 192 and 512 and a maskable 512, shortcuts to Timeline and Cameras) linked with `crossorigin="use-credentials"`, a theme colour and an Apple touch icon. The bell menu offers "Install app" when the browser does (`beforeinstallprompt`), and how to install otherwise. | Must | 2 |
| FR-APP-02 | A hand-written service worker (no library), built to `/sw.js`, shall keep the app shell and every built file under a versioned cache, delete older versions, and answer page loads from the network first (4 s) with the kept shell when there is no answer or the proxy says the hub is down. It shall never keep a navigation or an API answer that was redirected or is not a same-origin 200 (a sign-in page is never stored as the app), and it never caches API JSON. The hub serves it with `Service-Worker-Allowed: /` and `no-cache`, and the manifest as `application/manifest+json`. | Must | 2 |
| FR-APP-03 | A new version shall be offered as "A new version of the app is ready - Reload"; the page reloads only when the person presses it. The worker is registered only in a built app. | Should | 2 |
| FR-APP-04 | Offline (the hub cannot be reached): the installed app opens; Home, Timeline (the last viewed range), the recent events list and opened events (the last 200) show the last data received with a banner "Offline ... as of HH:MM" in the hub's zone; their pictures come from a cache of at most about 30 MB, least recently used out; clips and live view say they need the hub. | Must | 2 |
| FR-APP-05 | Mark reviewed, mark all reviewed and snooze taken offline shall be kept in an outbox (IndexedDB) shown as "Waiting to send (n)", and sent in order when the hub can be reached (on start, on the browser's online event, on return to the app, every 30 s, after any read that got through). Each action is idempotent (reviewed true/false, "mark all" with its own time, a snooze with its end time). A 4xx drops the action and tells the person; no answer, a 5xx or 429 keeps it. | Must | 2 |
| FR-APP-06 | A sign-in that ran out (a redirect from the proxy, its HTML page, or a 401) shall be shown as "Sign in again", never as offline, and never answered from the kept data. Everything kept (reads, pictures, the notification list) is cleared then, and when another person signs in on the device (the outbox too). | Must | 2 |
| FR-APP-07 | Web Push without any third-party account: one VAPID key pair made on first use and kept in the private secrets file; `system.webpush` (`enabled`, `contact`, `ttl_s` per kind, `pictures`, `max_per_user_hour`). A subscription endpoint must be https on a known browser push service. Routes for any signed-in user: `GET /push/key`, `POST /push/subs` (upsert for the caller), `GET /push/subs` (own; admin all, with counts per person), `PATCH /push/subs/{id}` (rename, mute; own), `DELETE /push/subs/{id}` (own; admin any), `POST /push/test`, `GET /push/log`, `GET`/`PUT /me/prefs`. | Must | 2 |
| FR-APP-08 | Each person's preferences: on/off; kinds (doorbell, person, vehicle, animal, any movement alert, health); all cameras or a list; quiet hours in the hub's zone, with the doorbell ringing through by choice; per-device mute. A fired alert rule (in-app or external), a doorbell press heard through Blink push, and a health alert (section 4.18, kind `health`) go to each subscribed person whose preferences allow it, at most once per event per person in 10 minutes. A doorbell press is not sent while its camera (or all) is snoozed. When the press's picture is ready (FR-PUSH-09, 10) the people who were told about the press get the same notification again, same tag, with the picture and `update: true`, which the worker shows in its place without ringing again. | Must | 2 |
| FR-APP-09 | The message shall be under 3 KB: title, body, kind, event, camera, time, a tag (repeats replace each other; the same, hashed, as the push service's `Topic`), the page to open, the snooze scope. Urgency and lifetime: doorbell high / 60 s, alert normal / 600 s, health low / 3600 s. Delivery reuses the alerts' retry clock (+30 s, +2 min, +10 min, never past the lifetime); 404 or 410 deletes the subscription; other failures count on the device, which rests from the third in a row (5 min doubling, at most 6 h). A per-person hourly cap holds the rest back with one notice. Endpoints and keys are never logged or returned. | Must | 2 |
| FR-APP-10 | A notification shows the event's picture through a signed link the hub mints per message: HMAC-SHA256 with a hub secret, one event, the 320 px thumbnail only, valid 10 minutes, no listing, only from the trusted proxy (the route is declared open on purpose, FR-SEC-02; only a GET of that one path shape skips the identity check, with no audit row); switched off by `system.webpush.pictures`. The worker fetches it with the session and shows it as a data URL. | Should | 2 |
| FR-APP-11 | A tap on a notification focuses an open window of the app and goes to the event, or opens one. Actions: Open, and Snooze 1 hour (the camera, through the existing snooze route with the person's session; if the session ran out, the app is opened instead; if the hub cannot be reached, the snooze goes to the outbox). On `pushsubscriptionchange` the worker subscribes again if needed and tells the hub, naming the old endpoint. The last 50 notifications received are listed on the device, readable offline. | Must | 2 |
| FR-APP-12 | A Notifications page for every role, reachable from the bell menu and the phone's bottom bar: this device's state (not supported, not available, blocked with what to do, off, on), "Turn on notifications on this device" (the permission prompt only on that click), "Send a test", my devices (rename, mute, remove), my preferences, the list received on this device, "Forget data on this device"; admins also see everyone's devices (count per person, remove). | Must | 2 |
| FR-APP-13 | Phone first at 360 to 412 px and installed: a bottom bar (Cameras, Timeline, Events, Alerts, More) replaces the top navigation; safe-area insets; 44 px touch targets; no sideways scrolling; nothing moves under the finger on the first tap; the bell menu fits the screen. | Must | 2 |

### 4.21 The live view after a doorbell press is saved (added 2026-11-29)

Kent's words: "keep the live view, but make sure you save the recording of the live view". Root cause first: on
2026-11-28 a press whose live view the display opened one second later had no clip at all, and Blink's support pages
say why (with local storage, an automatic live view at a press prevents the press clip being saved). Built 2026-11-29:
hub `live_record.py` (`LiveRecordings`, `Recording`), hooks in `live.py` (`LiveManager.open`, `_session_over`,
`Fanout.attach(limit=0)`), `ffmpeg.remux_ts`, `doorbell_shot.py` (`offer_live_frame`, the `live_expected` rule, a press
that owns its clip), `pipeline.py` (`_drop_existing`), `health.py` (clip counts), `system.doorbell.record_live`; tests
`hub/tests/test_live_record.py`. No web app or firmware change: the press event gets a clip, and every page already
plays an event's clip. Not yet seen with a real press.

| ID | Requirement | Priority | Phase |
|---|---|---|---|
| FR-LIVE-19 | With `system.doorbell.record_live` on (the default), a live view of a camera that opens within `system.doorbell.clip_window_s` after a doorbell press at that camera (heard through push) shall be recorded from its first picture to its end; a press while a live view of that camera is already open shall start the recording then. One recording per press and per session. No other live view is ever recorded, and the hub still never starts a live view itself (FR-LIVE-15). The recorder is one more consumer of the session's stream: it shall never delay or end a live view, and a recorder fault is logged and journaled only. | Must | N1 |
| FR-LIVE-20 | When the session ends, the recording shall be rewrapped as MP4 without re-encoding, checked as a clip is (a video stream, a length above zero), and filed as `clips/<camera>/YYYY/MM/DD/<camera>_<date>_<time>_live.mp4` in the configured zone. Its `clips` row (`volume` `live`) shall belong to the press's event: the press gets `clip_id` and an end time, so the events list, the timeline, the player, the download, the export and retention treat it as the press's clip. The clip then runs the ordinary pipeline (stills, thumbnail, detection, rules, the doorbell stage). A session that never showed a picture leaves no file and no clip, and the press's `data.recording` says why. `data.recording.state` is `recording`, `saved`, `empty` or `failed`; each outcome but `recording` is journaled as a `doorbell_recording` system event. | Must | N1 |
| FR-LIVE-21 | A recording in progress when the hub stops shall not be lost: it is written to `incoming/live~<camera>~<press>~<start ms>.ts.part` as it arrives, and at the next start the hub files what it finds there (and removes half-made files). A recording for a press that already has a clip, or that was deleted, is dropped. | Must | N1 |
| FR-PUSH-13 | The press's picture when a live view follows it: about 3 s into the recording the hub shall cut one frame and offer it as the press's picture (source `live`), with the same once-only rule and the same follow-ups as a snapshot (FR-PUSH-08 to -12). While a live view of the doorbell is open, or a display with `live.auto_open_doorbell` is online (and `record_live` is on), the hub shall not ask Blink for a snapshot at a press (`live_expected` / `live_busy`): Blink serves one request at a time and the snapshot must not take the camera from the live view. If no live view opens after all, the press's picture is the best frame of the clip Blink then records, as before. | Must | N1 |
| FR-HEALTH-10 | The "movement but no clips" check shall count clips from the card only: a live view the hub saved itself says nothing about the drive. | Must | N1 |

## 5. Non-functional requirements

### 5.1 Reliability

| ID | Requirement |
|---|---|
| NFR-REL-01 | The drive function shall have no dependency on the UI, Wi-Fi, hub or cloud code paths. |
| NFR-REL-02 | M1 gate: 7 days unattended with every clip archived, no "USB removed" alert from the SM2 and no display reset. M6 gate: 30 days. |
| NFR-REL-03 | The display shall restart itself only when the SM2 is idle, except after a crash. |
| NFR-REL-04 | Loss of power at any moment shall leave the card no worse than unplugging a USB stick would, and shall lose no archived clip. |
| NFR-REL-05 | A failure of live view, snapshots, push or talk shall not affect clip archiving, zones or alerts. |

### 5.2 Performance targets

| ID | Target |
|---|---|
| NFR-PERF-01 | Clip on the share within 2 minutes of completion (95th percentile). |
| NFR-PERF-02 | Summary tile updated within 5 s of a new still. |
| NFR-PERF-03 | Live view: video within 10 s of the tap in the typical case; 12 fps or better; added delay from hub to screen under 250 ms. |
| NFR-PERF-04 | Audio: under 200 ms from hub to speaker. |
| NFR-PERF-05 | Touch response under 200 ms at all times, including during live view and uploads. |
| NFR-PERF-06 | Alert sent within 30 s of a clip reaching the hub. |

### 5.3 Security and privacy

| ID | Requirement |
|---|---|
| NFR-SEC-01 | The display talks to the hub over plain HTTP on the home LAN with a per-device key. This is an accepted risk: TLS on this chip is too slow for video (hardware AES is unusable on this silicon). The device API shall not be reachable from the internet. |
| NFR-SEC-02 | The web app shall be reachable only through Pangolin. Identity headers shall be trusted only when the request comes from Pangolin's address. |
| NFR-SEC-03 | No Blink credentials or tokens shall be stored on the display. |
| NFR-SEC-04 | The hub shall never store the Blink password. Tokens are stored readable only by the hub and never logged. |
| NFR-SEC-05 | Internal services (the browser streaming sidecar, any debug port) shall listen only inside the container network. |
| NFR-SEC-06 | Errors returned by the web listener shall not contain file-system paths, tokens or secret values (2026-11-28 review: a still the decoder cannot read is reported without the decoder's words, which named the file). |
| NFR-SEC-07 | One person's stop of a live view shall never end the view another person or a display is watching (2026-11-28 review: the session id reaches every page on `/ws`). |
| NFR-PRIV-01 | Clips, stills and events stay on the home server. Alerts send one still to the services the user chose. |
| NFR-PRIV-02 | Live view passes through Blink's servers, as it does in Blink's own app. |
| NFR-PRIV-03 | If push events are enabled, the hub appears to Blink as an additional phone-like client. This shall be an explicit opt-in. |

### 5.4 Power and cabling

| ID | Requirement |
|---|---|
| NFR-PWR-01 | The display shall be powered from its own 5 V supply of at least 2 A. |
| NFR-PWR-02 | The cable between the SM2 and the display shall carry data and ground only (the 5 V wire open). A standard cable shall never be used: it would tie the two power supplies together. |
| NFR-PWR-03 | The cable shall be 1 m or shorter to begin with; longer only after it is shown to work. The display therefore lives next to the SM2 (Kent confirmed this is possible, Q2). |
| NFR-PWR-04 | The microSD card should be a high-endurance type. |

### 5.5 Licensing and maintainability

| ID | Requirement |
|---|---|
| NFR-LIC-01 | The project's own code is MIT, like the repository. Third-party code is brought in only under the rules in `docs/licensing.md`. |
| NFR-LIC-02 | Firmware binaries for the 10.1" board are not distributed (GPL touch driver; exFAT patent position). Source only. |
| NFR-LIC-03 | GPL, AGPL, noncommercial and unlicensed projects are read for ideas only. |
| NFR-MNT-01 | Every external component is pinned to an exact version. |
| NFR-MNT-02 | The firmware's filesystem and clip-detection code shall be testable on a PC against disk images captured from a real SM2. |
| NFR-MNT-03 | Pangolin shall be kept current (a share-link bypass was reported fixed in 1.22.0). |

## 6. Non-goals

| Not in scope | Why |
|---|---|
| Replacement firmware for Blink cameras, doorbell or sync module | None exists and the devices are closed (L2) |
| A local connection to the cameras | They have no local interface (L1) |
| Continuous recording | Blink battery cameras record only on motion |
| Live view on the display without the hub | The chip cannot run Blink's login, protocol and video decoding (L9) |
| Four simultaneous live videos on the summary screen | One live view per sync module, 5 minute cap, battery cost (L4, L5) |
| Playing recorded clips directly from the card on the display | L9; a hub-converted playback is a "Could" (FR-EVT-07) |
| SMB client on the display | Replaced by D2 |
| Support for Sync Module Core / XR | They have no USB storage port |
| Remote access to the display itself | The web app covers remote use |

## 7. Questions and answers

Kent answered these on 2026-11-20. His answers are quoted as he wrote them; the last column says
what each one changed.

| # | Question | Needed by | Kent's answer | Outcome |
|---|---|---|---|---|
| Q1 | How many cameras in total? (More than 4 means paging on the summary.) | M2 | 3 + DOORBEL CAMERA = 4 | The 2x2 grid is exactly full. Paging is not built (FR-SUM-01, 06) |
| Q2 | Where is the SM2, and can the display sit within about 1 m of it? | S1 | Can connect closely on a short usb cable | NFR-PWR-03 is met. The cable must still have its 5 V wire open (NFR-PWR-02) |
| Q3 | Which share and folder on the home server, and how much space may the clip library use? How many days to keep? | M1 | This needs to be config - but `\\<server>\<share>\Blink` initially | The share folder is a deployment setting; size cap and days to keep are configuration with defaults (FR-HUB-01, 10). Two parts remain open, see 7.2 |
| Q4 | What hostname will the web app have in Pangolin, and does Pangolin's tunnel client (Newt) run on the home server itself? This decides which address the hub trusts. | M2 | camera.example.org | The web app's public address (FR-WEB-01). Changed by Kent on 2026-11-21 to `ccamera.example.org`, behind Pangolin SSO; live since that day. Pangolin runs on the server itself (no Newt), see 7.2 |
| Q5 | Which alert services first (email, Slack, Discord, other)? | M4 | Slack - but config item | Slack is set up and tested first; services stay configuration (FR-ALERT-01). The still needs a Slack bot token (FR-ALERT-03) |
| Q6 | What size and type of microSD card? | S1 | Why ? You are emulating a usb drive | Answered in 7.1. One 64 GB high-endurance card is needed |
| Q7 | Is opting in to push events acceptable (the hub registers as an extra Blink client)? | M4 | Maybe | Stays off by default and optional. Spike H4 is itself an opt-in, so it waits for a yes (FR-EVT-04) |
| Q8 | Is React acceptable for the web app? | M2 | Yes | Confirmed |
| Q9 | How much camera battery is scheduled snapshotting worth? (Default is off.) | M2 | A little - maybe only if I ask | Snapshots are taken on request; that is now a Must (FR-STILL-04). Scheduled snapshots stay available, off by default (FR-STILL-05) |
| Q10 | Which time zone should clip names and schedules use? | M1 | Australia/Brisbane | The configured time zone for clip names, schedules and the display's clock (FR-CLIP-10) |

### 7.1 Why a microSD card is needed (Q6)

"Emulating a USB drive" means the display answers the SM2's read and write commands the way a
thumb drive would. The bytes the SM2 writes still have to be kept somewhere, and read back later:
by the display to upload each clip, and by the SM2 when the Blink app plays a clip.

- The board has no storage of its own that could do this. Its flash chip is 16 MB and holds the
  firmware; its RAM is 32 MB and is lost on every reset. Blink needs a drive of at least 1 GB and
  stops recording when less than 375 MB is free.
- Passing each write straight on to the home server over Wi-Fi, with nothing stored locally, would make every
  recording depend on Wi-Fi and the hub at that instant. A Wi-Fi drop-out or a hub restart would
  look like a failing drive to the SM2, and clips recorded during it would be gone. FR-USB-06 and
  FR-CLIP-05 (keep recording, upload later) are only possible with local storage.

So the card in the board's own card slot is the drive's storage. The SM2 sees one ordinary USB drive
and formats it through the Blink app; nothing is plugged in besides the card and the cable.

What to buy: one 64 GB microSD card sold as "high endurance" (made for cameras and dash cams), any
major brand. At an estimated 150 MB of clips a day that is about a year between cleanups. 32 GB to
256 GB all work.

### 7.2 Still open

None of these blocks the first spikes.

| Item | Needed by | How it gets settled |
|---|---|---|
| ~~The folder on the home server's own disk that `\\<server>\<share>` shares out~~ | M1 | **Settled 2026-11-21** from the owner's private server notes; the hub runs as Unraid's `nobody:users` (99:100), the owner of files on the share |
| ~~Whether Pangolin's tunnel client (Newt) runs on the home server~~ | M2 | **Settled 2026-11-21:** Pangolin and Traefik run on the server itself; no Newt. Proxied requests arrive from Traefik's address, the only entry in `trusted_proxies`. Pangolin's SSO answers 401 to anonymous and forged-header requests before they reach the hub |
| ~~Where the hub container sits on the home server's networks~~ | M1 | **Settled 2026-11-21 with Kent:** like the server's Trip Manager app, on the network Traefik reaches, with a fixed address; the display on the home network reaches its device listener |
| Size cap and days to keep for the clip library (rest of Q3) | M4 | The defaults stand (200 GB; 30 days for alert clips, 10 for the rest) until changed in the web app |
| Push events yes or no (Q7) | M4 | Kent decides; the phone app's notifications are the thing to watch if it is tried |
| Which generation the doorbell is (the newer one has a square picture) | M2 | Read from Blink in spike H1; the layout handles both |

## 8. Traceability to `kents_plan_v01.md`

| v01 line | Outcome | Requirements |
|---|---|---|
| ESP 1. Connect to the Sync Module 2 by emulating a USB thumb drive | Kept | FR-USB-01 … 14 |
| ESP 1.a Save camera files to a configured attached drive (SMB / share / user / password) | Kept, changed: HTTP to the hub, which writes to the share. SMB settings are not needed on the display | FR-CLIP-01 … 14, FR-HUB-01 |
| ESP 1.b Capture a still for each camera | Kept: from each clip, plus optional snapshots | FR-STILL-01 … 06 |
| ESP 2.a Summary screen with up to 4 cameras, refresh rate configurable | Kept: stills, with a configurable snapshot interval. Not four live videos (L4, L5) | FR-SUM-01 … 11, FR-STILL-04, 05 |
| ESP 2.b Tap for live view with sound and microphone; mute mic, speaker volume/off, refresh rate | Kept for video and sound. Microphone is "Could" (L6) | FR-LIVE-01 … 12 |
| ESP 2.c Options screen; JSON config on the NAS with System / ESP device / Webapp trees | Kept | FR-OPT-01 … 06, FR-CFG-01 … 08 |
| ESP 3.a Configure areas on a camera to detect changes | Kept, done on the hub | FR-ZONE-01 … 09 |
| ESP 3.b Alerts to email, Slack, Discord via an open-source library | Kept: Apprise | FR-ALERT-01 … 08 |
| Webapp 1. Web app on the home server with access to the stored files | Kept | FR-WEB-01, 04, 05, FR-HUB-01 |
| Webapp 1.a Login integration with Pangolin | Kept | FR-WEB-02, 03, NFR-SEC-02 |
| Webapp 1.b Same view / listen / talk as the display | Kept for view and listen; talk is "Could" | FR-WEB-06, 07 |
| Firmware 1. Open-source replacement firmware for cameras, Sync Module 2, doorbell | **Not feasible.** None exists; findings recorded | Non-goals; research findings section 7 |
| "I can connect the cameras to USB to interrogate them" | The ports are power inputs only; nothing to gain is expected | Research findings section 7 |
| "Massive research … pull down sample open source projects" | Done: four documents and 13 projects under `reference/` | Code study section 1 |

Added by research, not in v01: events and doorbell press (FR-EVT), provisioning (FR-OPT-01),
firmware update and health (FR-OTA, FR-HEALTH), card cleanup (FR-CLIP-11 … 13), and the power and
cabling requirements (NFR-PWR).
