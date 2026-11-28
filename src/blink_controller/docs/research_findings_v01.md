# Blink Controller: research findings (v01)

Date: 2026-11-20. Companion to [requirements_v01.md](requirements_v01.md),
[technical_approach_v01.md](technical_approach_v01.md) and
[prior_art_code_study_v01.md](prior_art_code_study_v01.md).

This file is the evidence base. It answers "what is actually true about Blink, the ESP32-P4 and the
10.1" board" before any design is built on it. Nothing here was measured on Kent's own Sync Module or
cameras yet; the spikes in the technical approach do that.

## How to read the tags

| Tag | Meaning |
|---|---|
| **[V]** | Verified: read on a vendor page, in source code, or in a file in this repository |
| **[R]** | Reported: a project README, forum post, issue thread or one author's claim |
| **[I]** | Inference: reasoning from verified facts, not stated anywhere |
| **[U]** | Unknown: looked for and not found |

## 1. Summary of what changed the plan

| # | Finding | Tag |
|---|---|---|
| 1 | Three open projects already emulate a USB drive for the Sync Module 2 on a Raspberry Pi Zero. None does it on an ESP32. | [V] |
| 2 | With any subscription or trial the Sync Module writes only a daily backup; per-event clips need no plan at all. | [V] / [R] |
| 3 | The Sync Module formats the drive as MBR + exFAT. ESP-IDF 5.5 ships with exFAT compiled out. | [R] / [V] |
| 4 | esp_tinyusb formats a card it cannot mount unless told not to. | [V] |
| 5 | All three USB-C sockets on the 10.1" board share one 5 V rail and there is no VBUS sensing. | [V] |
| 6 | Blink has no local API and no official developer API. Live view, snapshots and talk go through Blink's cloud. | [V] / [R] |
| 7 | Live view works without a subscription: 5 minutes per session, one live view per sync module at a time. | [V] / [R] |
| 8 | No released open-source code performs two-way talk, and nobody has shown audio played out of a camera by open code. | [R] |
| 9 | Doorbell presses and motion can be received as push notifications by registering as an extra Blink client. | [V] in one project's code |
| 10 | The ESP32-P4 has no hardware H.264 decoder. Its hardware JPEG decoder is fast and can write into the display frame buffer. | [V] |
| 11 | No replacement firmware exists for any Blink camera, doorbell or sync module. Camera USB ports are power only. | [R] / [V] |
| 12 | Cameras appear to need a live cloud session to record even in local-storage mode. | [R] |

## 2. Sync Module 2 local storage

### 2.1 Drive requirements

- USB Type-A, 1 GB to 256 GB, more than 375 MB free. Drives outside that range "are not recognized".
  [V] [SM2 FAQ](https://support.blinkforhome.com/en_US/faq-sync-module-2),
  [Local Storage](https://support.blinkforhome.com/en_US/sync-module-2-local-storage-operation)
- Filesystems: exFAT recommended, FAT32 and FAT supported; NTFS, HFS+, APFS and ext are not.
  [V] [USB troubleshooting](https://support.blinkforhome.com/en_US/troubleshooting-usb-drive)
- The Blink app asks to format a drive on first insertion and has a "Format USB Drive" button. [V]
- The in-app format produces **exFAT**, and the module "prompts for human confirmation whenever it
  sees an unfamiliar filesystem". [R] [BlinkPi](https://github.com/OVR92/BlinkPi)
- Pre-made FAT32 images still had to be formatted once in the app before the module used them.
  [R] [blinkpibridge](https://github.com/dwilliams6683/blinkpibridge)
- Partitioning: MBR with one exFAT partition. BlinkPi first assumed "sector 32 (offset 16384)" and
  later changed to reading the start sector from the MBR; blinkpibridge hardcodes byte offset 31744
  (sector 62). Both layouts have therefore been seen. [V] in those projects' code
- No vendor/product-ID whitelist is documented. Gadgets using a SanDisk Cruzer identity
  (`0781:5571`) and the Linux default (`1d6b:0104`) both work. [R]
- The port is "USB 2.0 Type-A for Local Storage"; the module itself runs from 5 V / 1 A micro-USB.
  [V] [SM2 specifications](https://support.blinkforhome.com/sync-module-2-technical-specifications)
- Current available on the USB-A port: not published. [U]

### 2.2 On-disk layout

| Item | Fact | Tag |
|---|---|---|
| Folder (Blink's page) | `blink/YY-MM/` with files `DD-HH-MM-SS_<CameraName>_<cameraID>.mp4`, UTC | [V] [Accessing clips](https://support.blinkforhome.com/en_US/how-to-access-clip-backups-on-your-usb-drive) |
| Folder (seen in 2026) | `blink/26-04/26-04-28/04-38-40_garage_001.mp4`: year-month, then date folder, then `HH-MM-SS_<camera>_<seq>.mp4` | [R] BlinkPi, [issue #1](https://github.com/OVR92/BlinkPi/issues/1) |
| Recording location | Clips are recorded into `blink/.tmp/<id>.mp4`, finalised, then renamed into the dated folder, so a file in a dated folder is complete | [R] BlinkPi `sm2.py` author comment; to verify in spike S2 |
| Skeleton | `blink/`, `blink/.tmp/`, `blink_backup/` must survive; an unrecognised filesystem causes a format prompt | [R] BlinkPi `sm2.py`, `wipe.py` |
| Times | Path and file names are UTC | [V] Blink page, BlinkPi code |
| Sequence number | Increments only within the same UTC second; "almost always _001" | [R] BlinkPi |
| Camera names | May contain underscores | [R] BlinkPi |
| Daily backup folder | `blink_backup/` with the same naming, used when a plan is active | [V] [Clip Backup](https://support.blinkforhome.com/en_US/how-do-i-use-clip-backup) |
| Container | MP4, not encrypted | [V] SM2 FAQ |
| Video | H.264 up to 1920x1080 at 30 fps for Outdoor/Indoor 3rd gen; Outdoor 4 is 1080p30 with no codec listed; Doorbell 2nd gen is 1440x1440 at 30 fps | [V] Blink spec pages |
| H.264 profile | Not documented | [U] |
| Audio in clips | Not documented; the live stream is AAC 16 kHz mono | [U] / [R] |
| Clip size | 251-290 KB seen for short clips; about 2 Mbit/s live, so roughly 7 MB for 30 s | [R] / [I] |

### 2.3 When clips arrive

- No subscription: "Local Storage automatically begins saving clips to the USB drive unless you are
  on a Blink Subscription Plan." [V] SM2 FAQ
- Subscription or trial: clips go to the cloud and the drive receives "a once-daily clip backup" in
  `blink_backup/`. [V]
- Two users with a trial or a Plus plan saw `blink/` stay empty; cancelling the trial did not change
  that immediately. [R] [BlinkPi issue #1](https://github.com/OVR92/BlinkPi/issues/1)
- Delay between a motion event and the finished file: not documented. [U]
- Whether live-view sessions are saved to USB: not documented; live-view recording is a paid-plan
  feature. [U] / [V] [Storage options](https://support.blinkforhome.com/en_US/blink-storage-options)
- **Cloud dependency.** BlinkPi's author captured a camera's traffic and found that "recording is
  gated on a live cloud session": the footage itself goes camera → Sync Module over the LAN (about
  1.5 MB for a short clip), but with no internet the camera will not start a clip. A WAN blip of
  roughly 30-60 s is tolerated; a 75 s cut tore the session down. The camera pins Blink's
  certificate, so no local server can stand in for the cloud. [R] one author's measurement,
  `reference/blinkpi/upstream/Blink Cloud Dependency Findings.md`

### 2.4 Read-back, deletion, fullness

- The Blink app plays a local clip by asking the module for a manifest, then asking it to upload the
  clip to the cloud, then downloading it. The module therefore also **reads** the drive. [V] in
  blinkpy source (`api.py`, `sync_module.py`)
- The app lists the first 1000 clips from the last 30 days. [R] (search excerpt of a Blink FAQ)
- No rotation: "Clips in Local Storage stay until you delete them manually." Below 375 MB free the
  drive is "Full", an alert is raised, and nothing more is written. [V]
- Deleting clips behind the module's back: deleting month folders works; how the module's manifest
  copes is not known. [R] / [U]

### 2.5 Eject and reinsertion

- App flow: Local Storage → Safely Eject → "USB Drive Disconnected". After removal the app shows
  "USB storage device removed". [V]
- On reinsertion the module "will attempt to reconnect"; no re-enable step is described.
  [V] [Safe eject](https://support.blinkforhome.com/en_US/utilisant-sync-module-2/how-to-safe-eject-the-usb-drive-from-a-sync-module-2)
- What happens on an unexpected unplug: not documented. The Pi projects that detach hourly or
  nightly report no re-enable problem. [U] / [R]
- The Pi projects wait 5 s after detaching "to allow the Sync Module to notice", and one ignores
  writes for 60-120 s after reattaching because the module does housekeeping then. [V] in code

### 2.6 Blink's own storage API

The official app has calls that no open project uses yet: [R] (decompiled-app API contract shipped by
[homebridge-blink-cameras-new-api](https://github.com/sealad886/homebridge-blink-cameras-new-api) and
ha-blink-plus's endpoint list)

- `GET …/sync_modules/{id}/local_storage/status` returning `usb_state`, `usb_storage_used`,
  `usb_storage_full`, `storage_warning`, `usb_format_compatible`, `enabled`.
- `POST …/local_storage/eject`, `…/format`, `…/mount`.

These would let the hub see how the module views our emulated drive and coordinate a clean eject
around cleanup. Unproven; spike H3.

### 2.7 Other sync modules

- Sync Module Core: no local storage. Sync Module XR / XR+: microSD only, USB-C is power only.
  **The Sync Module 2 is the only USB-A storage module.**
  [V] [requirements](https://support.blinkforhome.com/en_US/sync-module-reqs),
  [XR+ FAQ](https://support.blinkforhome.com/en_GB/sync-module-xr-plus-faq)
- Sync Module 2 security updates are promised until 31 Dec 2030.
  [V] [updates page](https://support.blinkforhome.com/en_US/issues-with-your-camera/blink-device-software-security-updates)

## 3. Blink cloud API

There is no official developer API and no local API on the cameras or the sync module. Everything
below is the private API the phone app uses. [V] / [R]

### 3.1 Libraries

| Project | What it is | Licence | State in Nov 2026 |
|---|---|---|---|
| [fronzbot/blinkpy](https://github.com/fronzbot/blinkpy) | Python library | MIT | v0.25.9 (2026-07-21); `dev` is 0.26.0b0; live-view pull requests unreviewed |
| [madmachinations/blink](https://github.com/madmachinations/blink) | Home Assistant integration with its own client: live view, RTSP, push events, clip archive | MIT | Created 2026-10-19, 4 stars |
| [akramercury/ha-blink-plus](https://github.com/akramercury/ha-blink-plus) | Home Assistant integration on blinkpy with its own live-view engine | Apache-2.0 | v0.3.2; tested on "2 battery doorbells, 2 outdoor cameras, Sync Module 2 with USB storage, no subscription" |
| [Zaphkiel-Ivanovna/ha-blink-camera](https://github.com/Zaphkiel-Ivanovna/ha-blink-camera) | Home Assistant add-on, MPEG-TS relay | MIT | v0.3.1 |
| [sealad886/homebridge-blink-cameras-new-api](https://github.com/sealad886/homebridge-blink-cameras-new-api) | TypeScript Homebridge plugin; ships a decompiled-app API contract | MIT | Very active |
| [amattu2/blink-liveview-middleware](https://github.com/amattu2/blink-liveview-middleware) | Go WebSocket relay | AGPL-3.0 | Frozen; sends no camera serial, so stale |

Home Assistant's built-in Blink integration "does NOT allow for live viewing". go2rtc has no Blink
source. [V]

### 3.2 Login

- OAuth with PKCE and two-factor since blinkpy 0.25.0 (Dec 2025). [V]
- Break history: OAuth v2 around Nov 2025; Cloudflare 406 on all sign-ins from about 2026-07-18
  (fixed in 0.25.8); empty-body 401 to blinkpy's HTTP client from 2026-10-14, still open
  ([#1329](https://github.com/fronzbot/blinkpy/issues/1329)); the same requests succeed when the
  client imitates a browser's TLS fingerprint. [R]
- madmachinations avoids the sign-in call entirely: the user signs in on Blink's own hosted page and
  pastes the callback URL. [V] in code
- Two-factor rate limit: after a relogin loop, one user received about 20 SMS codes and then HTTP 429
  `2fa_rate_limit_exceeded` with a 24 h wait. [R] [ioBroker forum](https://forum.iobroker.net/post/1344467)
- Access tokens last about an hour (code falls back to 3600 s); the refresh token rotates on every
  refresh. blinkpy's `save()` also writes the plaintext password. [V] in code
- Blink's terms of service position on third-party clients: not located. [U]

### 3.3 What works without a subscription

| Capability | Works | Notes |
|---|---|---|
| List cameras, doorbells, sync modules | Yes | Home-screen call |
| Status: battery state and voltage, temperature, Wi-Fi and sub-GHz signal, online, firmware, armed, motion enabled | Yes | [V] blinkpy `camera.py` |
| Thumbnail fetch and new snapshot request | Yes | Wakes the camera; battery cost not published |
| Arm / disarm | Yes | |
| Live view | Yes | See section 4 |
| Clips on the Sync Module's USB drive via the cloud | Yes | Makes the module upload each clip; causes "system busy" in the app |
| Cloud clip list (`media/changed`) | **No** | Needs a plan; this is also how blinkpy derives "motion detected" |
| Push notifications | Yes, per one project | Section 6 |

### 3.4 Rules other clients learned

- README guidance: "API calls faster than 60 seconds is not recommended". [V]
- "The sync module can only do one job at once; overlapping sessions make it answer 'system busy' to
  everyone, including the Blink app." [R] ha-blink-plus
- blinkpy's default refresh loop requests a storage manifest and has every new clip uploaded to the
  cloud every 30 s. On a Sync Module 2 with USB this is heavy. [V] in code
- No rate quota is published. All caps in open projects are self-imposed. [V]

## 4. Live view

- Start: `POST …/cameras|doorbells/{id}/liveview`; the reply carries a relay address
  `immis://host:443/<conn>__IMDS_<serial>?client_id=N`, a `liveview_token`, a command id, a polling
  interval, `duration` 300 and `extended_duration` 5400. [V] blinkpy tests, PR #1311
- Transport ("IMMIS"): TLS over TCP to an Amazon-hosted relay; a 122-byte auth header; 9-byte frame
  headers; frame type 0x00 carries MPEG-TS (H.264 1080p + AAC 16 kHz mono, about 1-2 Mbit/s);
  keepalive every 10 s. [V] blinkpy `livestream.py`
- The media always passes through Blink's relay. No LAN-direct path is known. [R]
- Start-up time: typically 5-10 s; the camera "can take 30 s-2 min to pick up the command". [R]
- Without a plan: the app asks "Continue?" every 60 s, 5 minutes maximum. Extended live view
  (90 min) is limited to plugged-in models with a plan.
  [V] [Extended Live View](https://support.blinkforhome.com/en_US/extended-live-view)
- The relay began validating the camera serial in Jan 2026 and, per two pull requests, now rejects an
  empty token; three projects still send an empty token and one tries the real token first and falls
  back. [R] / [V]
- blinkpy's released live view sends an empty token. The fix is open
  [PR #1309](https://github.com/fronzbot/blinkpy/pull/1309) (about 15 lines, no review yet). [V] diff
- Blink asks users to "reduce your use of Live View" to save battery; no figures are published.
  [V] [high usage](https://support.blinkforhome.com/en_US/high-usage-on-my-camera)

## 5. Two-way talk

- Official app: hold-to-talk inside live view; "Only one device will be able to speak at a time."
  [V] [two-way audio](https://support.blinkforhome.com/en_US/using-your-camera/how-to-use-two-way-audio)
- Open implementations: none released.
- [blinkpy PR #1303](https://github.com/fronzbot/blinkpy/pull/1303) (unmerged, conflicts with a later
  merge, no review): a session command arms talk, the camera answers with an audio-config message,
  and AAC-LC frames are sent on the live-view connection. Its author reports frames "sent without the
  connection dropping" on a doorbell and does **not** claim audio was heard. [V] diff / [R] claim
- The homebridge project carries a disabled scaffold with a different framing, marked "not yet
  confirmed". ha-blink-plus: "Not reverse engineered yet". madmachinations: "not provided". [V]
- Conclusion: talk is a research task, not an integration task.

## 6. Push events

[madmachinations/blink](https://github.com/madmachinations/blink) receives Blink's push notifications
in-process: it registers with Firebase using the Blink Android app's public identifiers, tells Blink
its notification key (`POST /clients/{client_id}/update`), and holds a connection to Google's push
service. Payloads distinguish `button_press` (doorbell) from motion types. [V] in code

- Tested hardware per the READMEs: a doorbell, Outdoor 3rd gen, Mini Pan-Tilt. **Outdoor 4 is not
  claimed.** [R]
- No project publishes a latency figure. [U]
- Side effects: the hub appears as an extra Blink client, may trigger a verification PIN, and
  depends on identifiers from Blink's Android app. [R] / [I]
- Without push, a doorbell press is only visible as a finished clip. [R]

## 7. Replacement firmware and hardware

| Device | Inside | Access | Tag |
|---|---|---|---|
| Outdoor / Indoor 3rd gen | Immedia ASIC, Infineon Wi-Fi/BT, Silicon Labs sub-GHz radio | No UART access reported | [R] [Hackaday, Apr 2026](https://hackaday.com/2026/04/13/reverse-engineering-an-amazon-blink-gen-3-camera/) |
| Mini | Immedia AC1002B, 4 MB flash, ThreadX RTOS (not Linux) | Flash dumped in 2022; no custom firmware followed | [R] [astrid.tech](https://astrid.tech/2022/07/13/0/blink-mini-dumping) |
| Outdoor 4, Video Doorbell | No chip data found | | [U] |
| Sync Module 2 (early board) | AR9331, OpenWrt, UART pads | Console window about 0.4 s; **no root shell obtained**; only ports 53 and 80 open | [R] [luekker](https://github.com/luekker/blink-sync-module-2) |
| Sync Module 2 (later board) | NXP i.MX6ULZ | | [R] [RECESSIM](https://wiki.recessim.com/view/Blink_SyncModule_2) |
| Sync Module 1 | UART root and command injection, fixed Dec 2019 | Not relevant to SM2 | [V] [Tenable](https://tenable.com/security/research/tra-2019-51) |

- OpenIPC and thingino do not support any Blink device; those projects target different chips. [R]
- Camera USB ports: Blink describes them only as a power input. No report of data. [V] / [U]
  A quick check with a data cable costs nothing, but expect nothing.
- Radio: cameras talk to the sync module on 900 MHz (902-928 MHz in the US filing) and send video
  over 2.4 GHz Wi-Fi. [V] [FCC](https://fcc.report/FCC-ID/2AF77-H2121520/5345907.pdf)

**Conclusion: open replacement firmware is not an option for any Blink device in 2026.**

## 8. ESP32-P4 as a USB drive

- esp_tinyusb 3.0.1 (2026-11-13, Apache-2.0, IDF 5.3+) supports mass storage backed by an SD card on
  the P4's high-speed port. [V] [registry](https://components.espressif.com/components/espressif/esp_tinyusb),
  [docs](https://docs.espressif.com/projects/esp-usb/en/latest/esp32p4/usb_device.html)
- The ESP-IDF 5.5 documentation still shows the removed 1.x API. [V]
- Published throughput on the P4: 4.7 / 2.2 MB/s read/write with an 8 KB buffer. Far more than
  clip writes need. [V] as published
- Storage has one owner at a time: the USB host or the application. While the application owns it
  the host is told "medium not present". No "medium may have changed" signal is raised when it is
  handed back. [V] [`tinyusb_msc.c`](https://raw.githubusercontent.com/espressif/esp-usb/master/device/esp_tinyusb/tinyusb_msc.c)
- **Format trap.** Mounting to the application calls `f_mount`; on "no filesystem" it runs `f_mkfs`
  unless `do_not_format` is set, and that mount is triggered automatically on detach or host eject
  unless `auto_mount_off` is set. [V] same file
- All MSC callbacks are defined by the component, so custom ones cannot be added without leaving it.
  [V]
- The P4 has three USB controllers. High-speed OTG has its own PHY on dedicated pins and cannot route
  VBUS sensing to a GPIO; USB-Serial/JTAG uses a full-speed PHY on GPIO24/25.
  [V] IDF `usb_dwc_periph.c`, `usb_phy.c`,
  [USB PHY overview](https://docs.espressif.com/projects/esp-iot-solution/en/latest/usb/usb_overview/usb_phy.html)
- Linux gadgets (what the Sync Module has been tested against) raise "not ready to ready" on
  reattach and are run with `stall=0` because "the SM2 mishandles" stalls. esp_tinyusb does neither
  by default. [V] kernel source, BlinkPi unit file
- Windows behaviour measured by another ESP32 project: a soft media change took 19-23 s to be
  noticed, a re-enumeration about 15 s. [R] devkriter/wifi-usb-drive `PLAN.md`

## 9. exFAT on ESP-IDF

- IDF 5.5 `ffconf.h` hardcodes `FF_FS_EXFAT 0`; there is no Kconfig option.
  [V] [ffconf.h](https://raw.githubusercontent.com/espressif/esp-idf/release/v5.5/components/fatfs/src/ffconf.h)
- Newer docs: enable it by editing the FatFs configuration by hand, and "review licensing/IP".
  [V] [FatFs docs](https://docs.espressif.com/projects/esp-idf/en/latest/esp32p4/api-reference/storage/fatfs.html)
- IDF 5.5 has no read-only mount flag for SD cards; a custom disk driver registered with
  `ff_diskio_register` can refuse writes. [V] / [I]
- A synthesised ("ghost") filesystem is not viable for capturing arbitrary large writes. [R]

## 10. Video and audio on the ESP32-P4

| Capability | Fact | Tag |
|---|---|---|
| H.264 decode | No hardware decoder. Software decoder (constrained baseline only): 1280x720 at 7-10 fps | [V] [esp_h264](https://components.espressif.com/components/espressif/esp_h264), [blog](https://developer.espressif.com/blog/2025/07/esp-h264-use-tips/) |
| H.265 | Nothing found | [U] |
| Hardware JPEG decode | 1080p at 48 fps, 720p at 109 fps; RGB565/RGB888 out; baseline JPEG only | [V] [IDF JPEG docs](https://docs.espressif.com/projects/esp-idf/en/v5.5/esp32p4/api-reference/peripherals/jpeg.html) |
| JPEG to MIPI-DSI | A comparable P4 10.1" project reaches 16-27 fps at 1280x720 writing straight to the frame buffer, and only 3-7 fps through an LVGL image widget | [R] [esphome-p4-mjpeg-video](https://github.com/Olivex24/esphome-p4-mjpeg-video) |
| Decoding into the frame buffer | The vendor demo for this exact board does it | [V] `devices/guition-jc8012p4a1c/vendor/package/1-Demo/idf-examples/usb_extend_screen/main/app_lcd.c` |
| Echo cancellation | esp-sr on the P4 at 16 kHz: about 16 % CPU, 69 KB internal RAM | [V] [esp-sr docs](https://docs.espressif.com/projects/esp-sr/en/latest/esp32p4/acoustic_echo_cancellation/README.html) |
| Echo reference on one ES8311 | The driver routes the speaker signal to the right capture channel (register 0x44 = 0x58) unless `no_dac_ref` is set. xiaozhi nevertheless runs all single-ES8311 boards half duplex | [V] `es8311.c`; untested here |
| Wi-Fi through the C6 | About 30 Mbit/s TCP, 2.4 GHz only | [R] [esp-hosted #112](https://github.com/espressif/esp-hosted-mcu/issues/112) |
| Chip errata rev v1.3 | Nothing listed for JPEG, PPA, USB, SDMMC or MIPI-DSI | [V] [errata](https://docs.espressif.com/projects/esp-chip-errata/en/latest/esp32p4/_tags/v1-3.html) |

Playing the 1080p H.264 clips on the device is not realistic. The hub transcodes.

## 11. The 10.1" board (JC8012P4A1C), from this repository

Sources: `devices/guition-jc8012p4a1c/` (README, `board.json`, bring-up notes, schematic sheets) and
the BSP fork in `src/bedside_clock/components/`.

| Topic | Fact | Tag |
|---|---|---|
| USB sockets | USB1 = CH340 serial to UART0; USB2 = "Full Speed USB" on GPIO24/25; USB3 = "High speed USB" on the dedicated pins | [V] schematic sheet 6 |
| Which socket is the COM port | The device README says USB3 enumerated as COM4. The chip's default mapping puts USB-Serial/JTAG on GPIO24/25, which is USB2. The README's labelling is flagged "to be confirmed" | [V] contradiction; resolve in spike S1 |
| Full-speed OTG | Unusable: its PHY pins are the LED and LCD reset | [I] |
| VBUS | All three sockets tie to one `USB5V_IN` net with no switch or diode; 5.1k pull-downs on every CC pin; no VBUS-sense GPIO | [V] schematic |
| Board draw | "About 700 mA" at 5 V | [V] vendor spec |
| SD slot | SDMMC slot 0, 4-bit, GPIO39-44, powered from on-chip LDO channel 4, which also feeds the camera connector | [V] |
| SD history | Never mounted on this board in this repo; factory firmware fails with error 0x107 | [V] bring-up notes |
| SD and Wi-Fi | Separate pins, but one SDMMC controller and one global lock serve both the card and the C6 link | [V] IDF `sdmmc_transaction.c` |
| Microphones | **One** analog microphone into the ES8311. The vendor's "2 mics" does not match the schematic | [V] sheet 7 |
| Speaker | Mono, NS4150 amplifier, enable on GPIO20 | [V] |
| Display | 800x1280 portrait panel; landscape UI needs software rotation; tear avoidance is off | [V] |
| PPA rotation | Hung indefinitely once on rev v1.3; the repo's patched `esp_lvgl_port` bounds the wait | [V] `src/bedside_clock/patches/README.md` |
| TLS | Hardware AES is disabled (it corrupts TLS records in PSRAM on this silicon); software AES gives about 0.6 MB/s | [V] `sdkconfig.defaults` |
| Internal RAM | About 232 KB free with display, LVGL, codec and Wi-Fi up; this is the scarce resource | [V] bring-up notes |
| Flash / PSRAM | 16 MB / 32 MB | [V] |
| Licence | The GSL3680 touch driver is a GPL registry dependency, so 10.1" binaries are source-only | [V] `docs/licensing.md` |

## 12. Server-side building blocks

| Component | Finding | Tag |
|---|---|---|
| [Pangolin](https://docs.pangolin.net/manage/access-control/forwarded-headers) | Forwards `Remote-User`, `Remote-Email`, `Remote-Name`, `Remote-Role` when it knows the user. Email-OTP logins send only `Remote-Email`; share links send none | [V] docs |
| Pangolin gaps | Docs do not say whether client-supplied `Remote-*` headers are stripped, or how multiple roles are formatted | [U]; spike H5 |
| Pangolin rules | Path/IP bypass rules exist; two issues report them not working with platform auth | [R] |
| Pangolin version | Search results mention CVE-2026-72001 (share-link bypass) fixed in 1.22.0 | [R]; keep Pangolin current |
| [go2rtc](https://github.com/AlexxIT/go2rtc) | MIT. Takes MPEG-TS over HTTP/TCP; serves MSE over WebSocket, MJPEG, HLS. WebRTC media "cannot be transferred inside an HTTP connection". Browser microphone only on the WebRTC path. Localhost requests bypass its auth | [V] docs and `video-rtc.js` |
| [Apprise](https://github.com/caronc/apprise) | BSD 2-Clause, version 2.2.0 (2026-11-08). Attachments supported per plugin: Discord, email, Telegram yes; Slack only with a bot token | [V] LICENSE and plugin source |
| Apprise Slack uploads | The plugin on `master` (read 2026-11-20) uploads with `files.getUploadURLExternal` then `files.completeUploadExternal`; no call to the retired `files.upload`. Webhook mode logs "Slack Webhooks do not support attachments". Bot scope `chat:write` is required and the plugin does not auto-join channels | [R] the upload part came from a summarised half of a truncated fetch; the scope and auto-join notes were read verbatim |
| Apprise service count | Sources range from "70+" to "150+"; not confirmed | [U] |
| [DVR-Scan](https://github.com/Breakthrough/DVR-Scan) | BSD 2-Clause. Motion scoring inside polygon regions on recorded clips | [V] |
| [Frigate](https://github.com/blakeblackshear/frigate) | MIT. Zone model, motion pipeline, review logic, proxy-header auth, zone editor | [V] |
| libsmb2 | LGPL-2.1, active upstream, ESP-IDF build exists; no throughput or memory figures | [V] / [U] |

## 13. Still unknown (each has a spike or a test)

| Unknown | Retired by |
|---|---|
| Does the Sync Module accept the P4 as a drive, and what exactly does it format? | S2 |
| Its write pattern, flush timing, and whether `.tmp` then rename holds | S2 |
| Its reaction to "medium not present", re-enumeration and reboot of the display | S2 |
| Whether FatFs tolerates the live exFAT volume | S3 |
| Which socket is high-speed; behaviour of a power-open cable | S1 |
| Whether the SD card works on this board at all | S1 |
| H.264 profile and audio codec of the clips | S2 (`ffprobe` on captured clips) |
| Whether the ES8311 loopback channel is a usable echo reference | S5 |
| Whether live view works for Outdoor 4 and the doorbell on this account | H1 |
| Whether talk can be made to work at all | H2 |
| Whether Blink's eject/mount calls work | H3 |
| Whether push events arrive for Outdoor 4 | H4 |
| Pangolin header stripping and role format | H5 |
| Battery cost per snapshot or live minute | Observation over the first weeks |
| Current available on the Sync Module's USB port | Not needed: the design never draws from it |
