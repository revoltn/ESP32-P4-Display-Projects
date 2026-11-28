# blink_controller firmware

The display's firmware for the Guition JC8012P4A1C 10.1" (ESP32-P4 rev v1.3, ESP32-C6 Wi-Fi over
esp_hosted 2.12.12). It is the Blink Sync Module 2's USB drive: it serves the microSD card to the
Sync Module, reads the card underneath it without ever writing, uploads each finished clip to the
hub, and shows the cameras on a summary screen. Design: [technical approach](../docs/technical_approach_v01.md)
sections 3 and 4; the device API is [contract/](../contract/).

**Status (2026-11-21): milestone M1 (clip pump + summary screen) written and built with ESP-IDF
5.5.5, no warnings in its own code. Not flashed: the board runs the S1 spike firmware for the
bench tests. Nothing below "needs the board" has been seen working on hardware.**

**Status (2026-11-22): milestone M3 (live view with sound) written and built (0.2.0-m3), no
warnings in its own code; PC tests pass. NOT flashed: the board runs M1. See "Live view" below.**

**Status (2026-11-28): milestone N1b (alerts on the display: banner, tile highlight, chime, wake) written
and built (0.3.0-n1b-dev); PC tests pass. NOT flashed, and nothing of it has been seen or heard on the
board. See "Alerts (N1b)" below. OTA download (the other half of N1b) is not written.**

**Status (2026-11-28, later): tile highlights reworked (0.3.1-hl-dev): doorbell press and immediate movement from Blink push
green for 30 s, a fresh clip from the queue light yellow for 30 s, per camera on/off and seconds, priority
doorbell > movement > clip. Built; PC tests pass. NOT flashed. See "Tile highlights" under "Alerts (N1b)".**

**Status (2026-11-28, later still): doorbell live view limit (0.3.2-db-dev): a live view opened by a doorbell press
ends after `system.live.doorbell_s` (60 s) of picture and returns to the summary unless the screen is touched. Built;
PC tests pass. NOT flashed. See "Doorbell press opens live view" under "Live view".**

Two parts:

- `components/blink_core/`: the hardware-independent core (card reading, readiness rule, drive
  state machine, write gate, journal, scan, clip table, upload protocol, hub messages, events
  timing, safe-mode counter). Built as an ESP-IDF component and, with plain CMake, on a PC where a
  simulated card, Sync Module and hub exercise it (118 tests).
- `main/`: the ESP-IDF application around it.

```
firmware/
  CMakeLists.txt  partitions.csv  sdkconfig.defaults  sdkconfig.syncio.defaults  dependencies.lock
  main/                    the application (modules below), Kconfig.projbuild, idf_component.yml
    fonts/                 Montserrat with an accented-Latin/Cyrillic fallback (from bedside_clock)
  components/fatfs/        IDF v5.5.5's fatfs with exFAT on; every change marked LOCAL PATCH
  components/blink_core/   portable C11, no ESP-IDF or OS headers (except port/esp_idf)
    include/  src/         the modules below
    port/esp_idf/          bc_fatfs_idf.c: registers the read-only disk driver with IDF's fatfs
  patches/README.md        provenance of the fatfs copy and what changed
  test_host/               PC tests, the image builder and the scan tool
    sim/                   simulated card, Sync Module stand-in, MP4 generator, hub stand-in
    tests/                 unit, scenario, reader, end-to-end and hub-message tests
    tools/                 bc_mkimage (host only: formats), bc_scan (read-only)
    scripts/               build_msvc.cmd, riscv_compile_check.py, check_fake_card.py
    shim/, shim_msvc/, port/   what FatFs expects from IDF/FreeRTOS, for the PC
```

## Build

```powershell
& $env:USERPROFILE\esp\esp-idf\export.ps1
cd U:\Dev\ESP32-P4\ESP32-P4-Function-EV-Board\src\blink_controller\firmware
idf.py -B build set-target esp32p4      # first time only
idf.py -B build build
```

`build/`, `managed_components/` and `sdkconfig` are generated and gitignored; after editing a
`*.defaults` file delete `sdkconfig`. The fallback build with MSC async I/O off (spike S1's first
fallback) is `idf.py -B build_syncio -D SDKCONFIG=build_syncio/sdkconfig -D
"SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.syncio.defaults" build`.

The 10.1" board is selected the way bedside_clock selects it, by its overlay
(`sdkconfig.jc8012p4a1c.defaults`: `BSP_LCD_TYPE_1280_800`, `BSP_JD9365_PANEL_V2`,
`BSP_TOUCH_MIRROR_X`), here folded into `sdkconfig.defaults` because this firmware has no other
board.

Result on 2026-11-21 (with `blink_backup/`): `blink_controller.bin` 2,094,976 bytes (0x1FF780) in
a 6 MB OTA slot (67 % free); bootloader 0x5E60 bytes (0x1A0 free). Static internal RAM (`idf.py
size`, DIRAM) 160,874 bytes used, 284,518 left before the heap; this firmware's own `libmain.a`
holds 7,165 bytes of it (3,088 of them the journal's noinit ring), blink_core 23 bytes,
esp_tinyusb 9,727 (its 8 KB endpoint buffer). The clip table grew by 8 bytes an entry (the root;
2048 entries, PSRAM). Run-time headroom with Wi-Fi, LVGL and USB up needs the board (below).

**Flashing** (not done yet; the board currently carries the S1 spike for the bench tests): the
partition table differs from bedside_clock's and S1's, so the first flash must be a full
`idf.py -B build -p COM4 flash`. Afterwards `idf.py -B build -p COM4 erase-otadata app-flash`. The
settings live in their own NVS namespace (`blinkctl`); `erase-flash` loses Wi-Fi, the hub key and
the upload cursor.

## Provisioning

bedside_clock's on-screen Wi-Fi form is part of its large settings screen and settings module and
is not reusable, so M1 provisions over the serial console. Both serial ports accept commands (the
CH340 socket USB1 at 115200, and the USB-Serial/JTAG port, COM4 on Kent's PC); the status screen
shows these lines until everything is set:

```
wifi set "<network>" "<password>"
hub url http://<host>:<port>
hub id <device-id>            the id the hub's esp_devices knows
hub key <device-key>          never printed back
wifi join                     (or reboot)
prov                          what is set, secrets shown as set / not set
```

No credential has a default value anywhere in this tree. Typed characters are echoed (the S1
console): clear the terminal after typing a password.

Other commands: `status`, `drive`, `clips [n]`, `scan`, `journal [n]`, `sd [info|layout]`,
`usb status|scsi|id|ua|medium|reconnect|debug`, `hub status`, `wifi status|scan|leave`, `heap`,
`tasks`, `live [status]|open <camera-id>|stop|vol <0..100>|mute on|off`, `reboot [now]`,
`forget ERASE`, `crash CRASH-NOW` (bench aid for the safe-mode test).

## Boot order (technical approach 3.5)

| Step | What | Where |
|---|---|---|
| 1 | NVS, crash counter (bc_boot), event journal | `app_main.c` |
| 2 | LDO channel 4, SD card init, transaction wrapper | `app_main.c` → `clip_scan_boot_drive()` |
| 3 | USB drive started; safety settings printed and asserted first | `usb_drive.c`; target 1.5 s after reset, `status` prints the measured time |
| 4 | Display, LVGL (core 1), screens, UI watch; console on both ports | `app_main.c` |
| 5 | Wi-Fi through the C6 | `boot_seq.c` (worker) |
| 6 | Hub link task: register, configuration, cameras, stills, events socket | `hub_events.c` |
| 7 | Scanning on, upload task started | `clip_scan.c`, `clip_upload.c` |
| 8 | Live view: receive buffers, tasks, the codec opened once (16 kHz, 16-bit, stereo) | `live_session.c` (`live_init`) |

Safe mode (three crashes in a row, cleared after 120 s up) runs steps 1-5, the status and
diagnostics screens and the console. The drive task (card retries every 10 s, USB start, planned
restarts) runs in every mode; a card that arrives after boot is exported when it answers.

## Application modules (`main/`)

| Module | What | From |
|---|---|---|
| `app_main.c` | Steps 1-4, the worker (all flash writes), crash counter, planned restarts | bedside_clock's app_main pattern |
| `boot_seq.c` | Steps 5-7 on the worker; safe mode stops after 5 | bedside_clock's boot_seq pattern |
| `sd_card.c` | LDO 4, slot 0 init/re-init, read-only blkdev for blink_core | S1 `sd_card.c` |
| `sd_gate.c` | `do_transaction` wrapper: `bc_gate_check` + journal + card-I/O results to the drive state machine | S1 `sd_trace.c` (decisions now blink_core's) |
| `usb_drive.c` | esp_tinyusb 3.0.1 with the safe flags (asserted), wrapped MSC callbacks, identity, SCSI observers | S1 `usb_drive.c` |
| `clip_scan.c` | `bc_drive_t`, clip table (2048 entries, PSRAM), scan, drive task, cursor in NVS, the `blink_backup/` switch | test_e2e.c `dev_tick` |
| `clip_upload.c` | Query batches, newest-first PUTs streamed in 8 KiB chunks, HEAD on no answer, back-off | test_e2e.c `dev_query`/`dev_upload_one`, display_protocol.py |
| `hub_client.c` | One esp_http_client request per call, response headers collected | |
| `hub_events.c` | Register, config with ETag (cached in NVS), cameras, events WebSocket, status heartbeat, `cmd` handling, journal forwarding | display_protocol.py |
| `stills.c`, `media_jpeg.c` | Tile selection, still fetch with ETag, hardware JPEG decode into 5 PSRAM buffers; the same engine decodes live frames into the band (`media_jpeg_decode_into`) | S4 `video_sink.c` |
| `board_display.c`, `ui.c` | Panel, LVGL and touch with the BSP's public steps (to keep the panel handle), the video band, the 2D-DMA arbiter; summary / status / diagnostics screens, tile taps, the toast | bedside_clock, S4 `board_display.c` |
| `live_session.c` | Live view session task: POST /live, both sockets, states, the picture ladder, DELETE, back to the summary | S4 `app_main.c` |
| `live_video.c` | Video socket (credit of two 256 KB PSRAM buffers, acks, TCP_NODELAY) and the video task (contract check, decode into the band) | S4 `stream_client.c`, `video_sink.c` |
| `live_audio.c` | Codec opened once, audio socket, jitter buffer, speaker task, volume (NVS) and mute | bedside_clock `bsp_extra` codec bring-up |
| `ui_live.c` | Live screen: video area, 160 px strip (name, state, countdown, notes, volume, mute, Stop) | S4 `ui_strip.c` |
| `wifi_mgr.c` | C6 link, RPC lock, background reconnect, transport failure -> planned restart | bedside_clock `wifi_mgr.c` + S1 `wifi_link.c` |
| `settings.c` | Wi-Fi, hub address, device id and key, S2 switches (NVS `blinkctl`) | |
| `evlog.c`, `ui_watch.c`, `clock_sync.c` | Journal (noinit + NVS), LVGL stall watch, clock and time zone | bedside_clock, adapted (provenance in each header) |
| `console_io.c`, `console_cmds.c`, `diag.c` | Two-port console, commands | S1 |
| `alerts.c` | Alert and doorbell messages: highlight and banner state, chime and wake requests, the banner's picture fetch | N1b |
| `ui_alerts.c` | The tile highlight objects and the banner card on the LVGL top layer | N1b |
| `ota.c` | Marks an OTA image good after USB up + one heartbeat (no download in M1) | |

Tasks (resource plan 3.11): TinyUSB 10 and MSC I/O 9 on core 0 (internal); `clip_scan` 4 and
`clip_upload` 3 on core 0 (PSRAM stacks); LVGL 4 on core 1 (12 KB internal); `hub_link` 4 on
core 1 (PSRAM); `ws_events` 5 on core 1 (6 KB internal); `worker` 5 (8 KB internal); console
readers 4 and executor 3. Live view: `live_ctl` 5, `live_video` 6, `audio_play` 8 (PSRAM stacks,
created at step 8), and per session `video_ws` 6 (6 KB internal) and `audio_ws` 7 (4 KB internal),
all on core 1. Tasks with PSRAM stacks never touch flash or NVS: those go through the worker.

## The spike S2 switches

Kept switchable because the Sync Module test has not happened yet:

| Switch | Build time | Run time (NVS, next boot) |
|---|---|---|
| USB identity: default / sandisk / stock | `CONFIG_BLINK_USB_IDENTITY_*` | `usb id default|sandisk|stock|kconfig` |
| "Medium may have changed" once after every attach | `CONFIG_BLINK_USB_UA_ON_ATTACH` | `usb ua on|off|kconfig` |
| MSC async I/O off | `sdkconfig.syncio.defaults` (sets `CONFIG_BLINK_ALLOW_SYNC_MSC_IO`) | - |

## The daily backup folder (`blink_backup/`)

While a Blink plan or trial is active the Sync Module writes no clip to `blink/`; once a day it
writes a backup of the day's clips into `blink_backup/` at the volume root, with the same folders
and names. The display archives it when the hub's `system.card.archive_backup_folder` is true
(it arrives in `GET /device/config` as `system.card`; `bc_hubmsg_parse_config` reads it into
`bc_devcfg_t.archive_backup`). Off (the hub's default, and the display's until a configuration
says otherwise) nothing changes: `blink_backup/` is not even listed.

- **Same rules.** `blink_backup/` goes through the same walk (dated folders, both layouts), the
  same readiness rule (64 KiB, two equal sightings, no host write in between, whole MP4) and the
  same upload. Paths start with `blink_backup/` exactly, as `hub/blink_hub/sm2.py` expects.
  `.tmp/` and `.recs/` are never entered in either root.
- **No cursor for `blink_backup/`.** Its clips carry the dates of the day backed up, at or before
  the cursor of `blink/`, and nothing is known about the order in which the module writes a
  backup's days or whether it adds to an older day later; any cursor could hide a clip. So every
  day folder of it is listed on every scan. Finished days are kept as summaries (sealed, as in
  `blink/`), so the table holds entries only for its two newest days and for days with work left;
  backup entries may use at most 75 % of the table (`bc_scan_cfg_t.backup_max_pct`), so a large
  backup cannot crowd out new clips of `blink/`. Cost: after a restart its clips are proven and
  asked about once more (the hub answers "held"; nothing is sent again). The NVS cursor record
  is unchanged (version 1, `blink/` only), so a record stored by the earlier firmware is read as
  before; any other version is refused and the walk starts from the oldest folder.
- **Run-time switch.** `hub_events.c` passes the value of every configuration it applies (the
  cached one at boot, then each one fetched after `config_changed`) to `clip_scan_set_backup()`;
  the drive task applies it before its next scan and asks for a scan. Switched off, entries from
  `blink_backup/` are dropped at once (an upload in flight is then void).
- **The same clip in both roots** costs one filed copy: the hub recognises bytes it already holds
  under another path and answers the second PUT 200 "held" (duplicate), which the device takes as
  done. The second PUT still carries the bytes (the hub compares SHA-256 after the body).
- **Console and screen.** `status` has a `blink_backup/` line (on/off, folder present, clips seen,
  entries, done); `clips` tags every entry `blink` or `backup`; the upload lines and the
  "stored" journal entries carry the tag; the status page has a "Backup" line.

## Live view (milestone M3)

A tap on a summary tile opens full-screen live video with sound for that camera; Stop, the hub's
end of the session, a dead socket or 15 s without any message returns to the summary with a short
message. Nothing is retried (B33: only the user starts another session). With the hub's
`device.live.auto_open_doorbell` on, a doorbell event opens it too (only when nothing runs).

- **Request.** `POST /live` with `device.live` (fit, quality, fps_max; the hub's defaults when no
  configuration has arrived), 800x1120, rot 90, audio 16000. An error answer's `detail` (or the
  error word, or the HTTP status) shows on the summary for 6 s. On 201 the live screen appears and
  both sockets open at once; the video socket must connect within 10 s.
- **Screen** (technical approach 3.8). Video area 1120x800 on the left = panel rows 160-1279 of
  frame buffer 0, written by the hardware decoder in place; a 160 px strip on the right (name,
  "Waking the camera..." until the first frame, then the countdown from `remaining_s`, picture
  and sound notes, volume -/+, mute, Stop). Before the first frame the cover over the video area
  is hidden and LVGL's repaint awaited; from then on only strip children change. The live screen
  and its strip neither scroll nor react to touches on the picture; toasts live on the summary.
- **Video** (ported from spike S4): two 256 KB PSRAM receive buffers (the hub's credit of two),
  frames refused before decoding unless exactly 800x1120 4:2:0 baseline (`bc_live_jpeg_check`),
  buffer freed before the `{"ack":seq,"dec_ms":n}` (with `drop`/`err` when not shown),
  TCP_NODELAY on the socket, decoder timeout 100 ms with the two-period wait before re-creating
  it. Defaults: **2D-DMA arbiter on** (`CONFIG_BLINK_LIVE_ARBITER`; S4 never ran on the board, so
  this follows the design's plan in 3.8), **vsync off** (`CONFIG_BLINK_LIVE_VSYNC`, S4's default;
  it would replace the DPI callbacks). If the band were not cache-line aligned (checked at boot)
  the decoder writes a PSRAM buffer that is copied in (S4's blit). Stills are not fetched while a
  session exists; the C6's modem power save is off for the session (as S4 ran) and back on after.
- **Picture ladder** (`bc_rate_t`, every 5 s of picture): two windows in a row with >= 25 % of
  frames replaced by the hub (holes in `seq`) or the socket busy receiving >= 85 % of the time
  step quality, then rate, down (60/15 -> 50/15 -> 40/10 -> 30/6 -> 30/3, capped by the
  configuration) with `{"t":"set","q":..,"fps":..}`; six good windows (<= 5 %, <= 50 %) step back
  up. The strip says "Picture reduced (weak link, -NN dBm)".
- **Sound** (3.9). The ES8311 speaker is brought up as bedside_clock does on this board (BSP fork
  `bsp_audio_codec_speaker_init`, `esp_codec_dev_open` at 16 kHz / 16-bit / stereo, output volume)
  once at boot step 8, after an I2C probe (the BSP asserts on a silent codec); never reconfigured,
  never touched from the LVGL task (the `audio_play` task owns it). Not `bsp_extra` (it would pull
  an MP3 player) and not `usb_audio.c` (it takes the Sync Module's USB controller). 20 ms frames
  of 16 kHz mono go through a PSRAM jitter buffer (`bc_jitter_t`: start at 60 ms, trim towards
  100-120 ms, drop the oldest above 200 ms, silence on underrun) and are written to both channels.
  The I2S DMA ring adds up to 90 ms. Volume is the codec's (NVS key `live_vol`, default 60); mute
  writes silence and resets at each session. No audio socket or no frames: the video runs anyway.
- **Hub link.** Register reports `capabilities.live: true` (when the display has a frame buffer);
  the status heartbeat carries `"live":{"active":...}`.
- **Doorbell press opens live view** (FR-LIVE-13, FR-LIVE-14; 0.3.2-db-dev). With
  `device.live.auto_open_doorbell` on, a `doorbell` message opens that camera's session when nothing runs
  (`live_on_doorbell`). Such a session ends by itself `system.live.doorbell_s` seconds (default 60, 15..300,
  parsed from `GET /device/config`; an older hub that does not send it means 60) after its **first frame**,
  exactly like Stop (DELETE, back to the summary, the message "Doorbell live view closed after 60 s"). The
  strip's countdown shows the sooner of that and the hub's `remaining_s`, with "Doorbell: 60 s / Touch to keep
  it" above the notes. Any touch on the live screen other than Stop (the picture, the strip, volume, mute)
  makes it an ordinary session that runs to the hub's cap: a style-less, transparent full-screen object under
  the strip's buttons takes the press (LVGL does not invalidate a state change without a style difference, so
  the video band is never redrawn) and `live_touch()` posts to the session task, only while a doorbell
  session exists. A session opened from a tile never has the limit. Rule: `bc_live_limit_t` in blink_core
  (`bc_live_limit_open/picture/touch/left_s/due`, `bc_live_countdown_s`; suite `live`, test
  `live_doorbell_limit`). `live status` prints the switch and the limit. The hub never starts a session
  on a press. Old firmware with a new hub ignores the new key; this firmware with an old hub uses 60.

Build on 2026-11-22: `blink_controller.bin` 2,192,736 bytes (0x217560; +97,760 over M1) in the
6 MB slot (65 % free). Static internal RAM (`idf.py size`, DIRAM) 164,226 bytes used, 281,166
left (M1: 160,874 / 284,518; +3,352: IRAM code +2,472 mostly the I2S/I2C drivers, data +224,
bss +656). Run time adds, per session, the two socket task stacks (10 KB internal) and their
small buffers; permanently the I2S DMA buffers (estimated 8-12 KB internal DMA RAM). `live_init`
logs what it took and the first frame of every session logs internal free / minimum / largest.

### Live view: needs the board

| What | Check |
|---|---|
| Boot | `board_display: ... band = rows 160..1279 ...: aligned`; `live_video: ... decode in place, arbiter on`; `live_audio: codec open at 16 kHz ...` and the internal RAM it took; USB still exported first (`status`) |
| Colours and orientation | First session: the picture upright with right colours (BGR order and rot 90 come from S4 and the vendor demo, never seen on glass); if it is mirrored or turned, the hub's rotation for rot 90 is the first suspect |
| Tearing | A vertical edge drifting through fast motion means the scan and the decoder crossed; rebuild with `CONFIG_BLINK_LIVE_VSYNC` and look again |
| Hangs | `live status` and the diagnostics page: JPEG timeouts 0, arbiter waits failed 0, no `LVGL stalled` in the journal; the strip's buttons react while video runs |
| DSI under in-place decode | No `underrun` lines, no blue or shifted picture (S4 README 9.4) |
| Sound | Clear speech at volume 60, no crackle; `live status` underruns low and buffered 60-120 ms; mute and -/+ react at once |
| Weak Wi-Fi (about -91 dBm here) | The ladder steps down within ~10 s ("Picture reduced"), acks keep flowing (hub never drops the viewer for 10 s without one) |
| USB and uploads during live view | The Sync Module stays attached, uploads continue (`status` before and after), write gate still 0 refused |
| Internal RAM | `live status` / the first-frame log line: minimum internal free stays well above 60 KB with a session, an upload and the Sync Module writing |
| Doorbell session | `device.live.auto_open_doorbell` on: a real press (or the hub's `doorbell` message) opens live view; the countdown starts with the picture at 1:00 (or the hub's figure if sooner) and the summary returns after 60 s with "Doorbell live view closed after 60 s" and a DELETE in the hub log; a tap on the picture during it clears "Touch to keep it" and the session runs to the 5-minute cap; the tap causes no flash or tearing in the band |
| End paths | Stop; the 5-minute cap; another camera on the same Sync Module (preempted); Wi-Fi pulled (15 s silence): each returns to the summary with a message, DELETE in the hub log when the display ended it |

## Alerts (N1b)

Written against `docs/n1_alerts_design_v01.md` section 3 (FR-SUM-12, FR-SUM-13). **Built and PC-tested,
never run on the board: nobody has seen the banner, the highlight or the brightness change, or heard
the chime.** The hub side (the new `alert` members, `device.alerts`, the event still route) is written
elsewhere; the firmware reads every new member as optional, so an older hub still works.

What exists:

- `blink_core`: `bc_hubmsg_t` gains `label`, `title` (up to 129 bytes, cut at a character), `still`, and
  for `ota` `url` and `sha256` (the OTA download itself is not written); `bc_devcfg_t.alerts`
  (`bc_alertcfg_t`, the hub's defaults when absent); `bc_alert_decide()` (an alert over 120 s old gets
  the highlight only; no chime in the quiet window, nor when the window is set and the clock is not
  valid; one chime per 30 s; live view gets a strip note instead of banner and chime); `bc_chime`
  (integer phase accumulator, parabolic sine, decay envelope, 16 kHz, 320-sample frames; 1 = rising
  pair 0.7 s, 2 = ding-dong 0.8 s). The parser's limits are unchanged (a member key of 24 or more
  characters still fails the whole message, as in older firmware); the new keys are short.
- Tile highlights (`ui_alerts.c`, `alerts.c`; rules in `bc_alert.c`, PC-tested): three kinds, strongest first.
  **Doorbell press** (message `doorbell`, or an `alert` of kind doorbell): 6 px green frame (`COL_OK`) and a
  64 px round semi-transparent bell chip top right whose fill pulses three times. **Immediate movement**
  (new message `motion` from Blink push): the same green frame and a note top left, "Movement - now"; quiet:
  no banner, no chime, no wake. **Fresh clip** (message `event` with `kind` "motion", `src` "clip", `fresh`
  true, i.e. a clip that ended within 3 minutes of being filed; backlog clips never): a 6 px light yellow
  frame (`COL_CLIP` 0xF2E27A) and the note "Clip - Movement"; quiet too; a rule alert for the clip keeps the
  yellow and puts its label or title in the note, and still banners and chimes as before (an alert whose clip
  is over 240 s old marks nothing). Each lasts the camera's own seconds (`hl` of the `/cameras` item:
  `bell_s`, `mov_s`, `clip_s`; 0 = off, 5..300; kept in `bc_camera_t`, read by `stills_get_camera_hl()`),
  else `device.alerts` `ring_s` / `hl_s` (both 30 now). A weaker kind never replaces a stronger one that is
  on; the same or a stronger kind replaces it and restarts the clock (`bc_hl_wins`). The note is at most a
  third of the tile wide; nothing covers the middle. It ends on a tap on the tile or the banner, or on
  expiry. Styles change only on a transition (start, kind, restart, end); the note's text only when its
  words change. Skipped while live view is up.
- Banner (`ui_alerts.c`, `alerts.c`): a 760x228 card at the top of the LVGL top layer (picture
  320x180, title, camera and age) for `banner_s`, on summary, status and diagnostics. A tap dismisses
  it and opens the summary. `ui_live_enter()` hides it (the top layer would draw into the decoder's
  band); during live view the strip shows "Alert: <title>" instead, and an alert under 60 s old shows
  after live view. Its state advances in the 1 s timer on every screen, not only the summary.
- Picture: `alerts_fetch_pending()` (hub task, before `stills_fetch_pending()`; both paused during live
  view) fetches `GET /events/{event}/still?w=320&h=180&fit=cover&rot=0&q=75` (only when the message
  carries an event id; three tries 4 s apart, none after 60 s), decodes with the shared hardware
  decoder into one of two PSRAM buffers and swaps under the display lock. It reuses the stills' input
  buffer (`stills_scratch()`), so the only large new allocation is the two 320x192 RGB565 buffers
  (245,760 bytes of PSRAM).
- Chime (`live_audio_chime()`): the speaker task plays it only when no live session is playing: the
  codec opens at the fixed 16 kHz / 16-bit / stereo format, two silent frames, the tone on both
  channels, two silent frames, 250 ms, close, the live volume restored. About 1.3 s of amplifier per
  alert; no always-on amplifier.
- Wake: `device.screen.wake_on_motion` means "wake on an alert". For 60 s after a fresh alert the
  backlight inside `device.screen.sleep` is 40 % instead of 10 % (`apply_brightness()`).
- Console: `alert [status]` and `alert test <camera-id> [doorbell|motion|clip] [<event-id>]` send a synthetic
  message through the same path (with an event id the banner fetches that event's still). Not in the
  design; added so the first-boot checks below need not wait for a real clip.

Fields read. Message `alert`: `t`, `camera`, `kind` and `ts` (required); `event`, `label`, `title`,
`still`, `etag` (optional; `rule` and anything else skipped). Message `doorbell`: `camera`, `ts`
(unchanged; the optional ones are read if present). Message `motion`: `camera`, `ts` (both required;
an older firmware parses the unknown type as `BC_HM_UNKNOWN`, which `hub_events.c` ignores). Message `event`: also
`src` and `fresh` (optional). Camera list item: `hl` {`bell_s`, `mov_s`, `clip_s`} (optional; 1..4 is raised to 5, over
300 cut to 300, a wrong type reads as off). Config `device.alerts`: `banner`, `banner_s`
(3..300, 20), `chime`, `chime_volume` (0..100, 45), `quiet` ("HH:MM-HH:MM", "" = none, 22:00-07:00 when
absent), `cameras[]` (up to 16; empty = every camera; a camera not listed gets the highlight only),
`ring_s` (5..3600, 30), `hl_s` (5..3600, 30), used only for a camera without its own `hl`; `device.screen.wake_on_motion` and
`device.screen.sleep` as before. Message `ota`: `url`, `sha256` parsed, not used yet.

Memory (build of 2026-11-28, 0.3.0-n1b-dev, against 0.2.2-m3): `blink_controller.bin` 2,266,768 bytes
(0x229690; +13,776) in the 6 MB slot (64 % free); static internal RAM (DIRAM) 171,574 bytes used,
273,818 left (0.2.2-m3: 170,446 / 274,946; +1,128: data +64, bss +1,064, IRAM code +0). PSRAM:
+245,760 bytes of picture buffers plus the alert tables (about 2 KB). About 35 LVGL objects.

Memory of the doorbell limit (0.3.2-db-dev): `blink_controller.bin` 2,270,416 bytes (0x22A4D0; +1,520 over
0.3.1-hl-dev) in the 6 MB slot (64 % free); no new task or buffer: one 24-byte `bc_live_limit_t`, one LVGL object.
PC tests: `bc_tests` 22 suites, 142 tests, 0 failed; `bc_tests_cw` 19 suites, 102 tests, 0 failed.

Memory of the highlight rework (0.3.1-hl-dev): `blink_controller.bin` 2,268,896 bytes (+2,128 over the
0.3.0-n1b-dev build of 2,266,768), no new internal RAM (no new task or buffer); `bc_camera_t` grows 8 bytes
(two copies of 16, about 256 bytes of PSRAM BSS); `GET /cameras` items grow by about 45 bytes each (the 16 KB
body holds 16 cameras easily).

### Alerts: first boot on the board (nothing here has been seen or heard)

| What | Check |
|---|---|
| Banner layout | `alert test <camera-id>`, then with a real event id: the card at the top, the picture 320x180 about a second after the text, the title fits in three lines, a tap opens the summary; looks right over Status and Diagnostics |
| Highlight appearance | `alert test <camera-id> doorbell`: green 6 px frame and bell chip top right, 30 s; `... motion`: green frame and "Movement - now", no chime, no banner; `... clip`: light yellow frame and "Clip - Movement"; nothing over the middle, note not wider than a third of the tile; a weaker one does not replace a stronger one; ends on a tap or after the camera's seconds; no flicker once a second; yellow readable on the display |
| Live view | An alert while live view runs: no banner, no frame, one amber line in the strip, no chime; after Stop the banner shows if the alert is under 60 s old; no `LVGL stalled`, no tearing in the video band |
| Chime | Audible but not loud at volume 45; two rising notes (camera) and ding-dong (doorbell); no pop at start or end; none inside the quiet window and none within 30 s of the last; Wi-Fi drops (`status`) after a day of alerts, the amplifier being on about 1.3 s per alert |
| Brightness | Inside the sleep window the backlight goes to 40 % for a minute after an alert, then back to 10 %; a touch gives the day level as before |
| Picture fetch | `alert status` counts pictures ok; a 404 or a late still is retried three times and the banner stays without a picture |
| Memory | `heap` internal minimum free before and after a few alerts; PSRAM free down by about 250 KB |

## Licensing of a built image

The BSP's manifest pulls `mangoo1/esp_lcd_touch_gsl3680` (GPL-2.0-or-later) from the registry and
it **is linked** into `blink_controller.bin` (the touch controller is initialised by
`bsp_display_start_with_config()`). The source tree stays MIT (the driver is never vendored), but
a binary built from it is for personal use only, as with bedside_clock's 10.1" build; see
`docs/licensing.md`. The exFAT note in `patches/README.md` applies as well.

## Needs the board

Built and PC-tested only. To check after the first flash (S1's bench steps first: the socket, the
cable and the card must already be known good):

| What | Check |
|---|---|
| Boot order and the 1.5 s target | Boot log: seven `PASS` lines under "USB drive safety settings", then `USB drive exported N ms after reset`; `status` repeats it. N <= 1500 |
| BSP and esp_tinyusb together | PC on the high-speed socket: the drive enumerates at HIGH speed with the display running (`usb status`) |
| Card init after esp_hosted's constructor | `sd` shows the card ready at 20 MHz 4-bit; `status` later shows Wi-Fi connected (S1 order A: SD first) |
| Write gate | Diagnostics page: `Write gate REFUSED 0`, own writes 0, host writes counting while a PC copies files |
| Scan of a real SM2 card | `clips` lists the clips with state `done`/`queued`; `drive` shows the volume serial and cursor |
| Upload byte for byte | Against the hub: every clip filed once (hub log), no 422 `crc_mismatch` (would point at the PSRAM DMA chunk buffer in `clip_upload.c`); unplug Wi-Fi mid-upload: HEAD, resume, nothing sent twice |
| Events channel | Hub log: `hello` answered, `status` every 30 s; hub `cmd` rescan / usb_reconnect / reboot / cleanup get `cmd_result` (cleanup "not supported yet") |
| Stills | Tiles show the hub's stills upright with correct colours (decoder element order BGR, from S4/vendor demo, unseen on glass); diagnostics `JPEG ... timeouts 0`; the UI never freezes during a decode |
| Layout and touch | 2x2 tiles and the 80 px bar on the 1280x800 landscape screen; a tap on the bar opens Status (touch mirror X from bedside_clock) |
| Safe mode | `crash CRASH-NOW` three times: the fourth boot shows SAFE MODE on the status screen, the drive is still exported, no hub link |
| esp_hosted transport failure | With `RESTART_ON_FAILURE=n`: the journal shows the failure, the restart waits for the Sync Module to be idle, the card works after the restart |
| Run-time internal RAM | `heap` with Wi-Fi, hub socket, USB and an upload running: internal free and minimum (design budget leaves about 108 KB) |
| Screen sleep | With a configured `screen.sleep` window the backlight dims to 10 % inside it; a touch brings it back for 60 s |
| `blink_backup/` on a real card | With the hub's `archive_backup_folder` true: `status` shows "blink_backup/: archived ... folder present"; after the module's daily backup, `clips` lists `backup` entries going `done`; hub log: each filed under `blink_backup/...`, none refused `backup_folder_off`. How the module writes a backup (in place, or via `.tmp` and rename; one day or several; UTC dates of which days) is still unseen |
| Switch at run time | Toggle `archive_backup_folder` on the hub: the journal shows "blink_backup/ archived from the next scan" / "not archived ... N entries dropped" within seconds, no restart |

## blink_core modules

| Header | What | Main calls |
|---|---|---|
| `bc_types.h`, `bc_config.h` | error codes, log sink, lock hooks; `BC_CARD_WRITE` (0 = read-only build) | `bc_log_set` |
| `bc_blkdev.h` | the card as 512-byte sectors (no write member in the read-only build); MBR / VBR parsing | `bc_volume_probe`, `bc_volume_same` |
| `bc_fatfs.h` | read-only FatFs disk driver (writes return `RES_WRPRT`, status `STA_PROTECT`) and `bc_fs_t` on it; re-mounted for every scan | `bc_fatvol_init`, `bc_fatvol_fs`; on IDF `bc_fatfs_idf_attach` |
| `bc_sm2path.h` | both SM2 layouts, camera, UTC time, sequence; the two roots `blink/` and `blink_backup/` | `bc_sm2_parse_path`, `bc_sm2_root_dir` |
| `bc_mp4.h` | top-level boxes tile the file and include `ftyp`, `moov`, `mdat` | `bc_mp4_check` |
| `bc_journal.h` | ring of host writes, idle timer | `bc_journal_note_write`, `bc_journal_written_since`, `bc_journal_idle_ms` |
| `bc_gate.h` | the decision of the SD transaction wrapper: serve the host, journal its writes, refuse every device write | `bc_gate_check` |
| `bc_drive.h` | drive state machine: when to scan, discard, re-init the card, restart; the cleanup cycle (only with `BC_CARD_WRITE=1`) | `bc_drive_poll`, `bc_drive_scan_due`, `bc_drive_state` |
| `bc_clips.h` | readiness rule as one pure function; the clip table | `bc_ready_decide`, `bc_cliptab_init` |
| `bc_scan.h` | one scan: mount, walk `blink/` from the cursor (and all of `blink_backup/` when switched on), update the table, apply the rule | `bc_scan_run`, `bc_scan_set_backup`, `bc_scan_end_kind` |
| `bc_upload.h` | cursor record (NVS blob), query body and answer, newest-first queue, PUT target and headers, answer to outcome, back-off, clip reader with CRC-32 | see the header's opening comment |
| `bc_json.h`, `bc_crc32.h` | small JSON reader/writer; CRC-32 as zlib | |
| `bc_hubmsg.h` | hub messages on the events channel parsed into one struct; status, cmd_result, journal and register bodies built; register, configuration (with `device.live`) and camera answers; tile selection; ETag, sleep window, UTF-8 cut; live view: POST /live body, its 201 and error answers, the video socket's "live" message, ack and set | `bc_hubmsg_parse`, `bc_hubmsg_status`, `bc_tiles_select`, `bc_live_parse_start`, `bc_live_parse_msg` |
| `bc_alert.h`, `bc_chime.h` | what the display does with an alert as one pure function (banner, chime, wake, highlight); the synthesised chime | `bc_alert_decide`, `bc_chime_start` / `bc_chime_next` |
| `bc_live.h` | live view frame headers (video 16 bytes, audio 4), the JPEG contract check, the audio jitter buffer, the picture ladder | `bc_live_jpeg_check`, `bc_jitter_push`/`_pop`, `bc_rate_window` |
| `bc_hublink.h` | the events channel's clock (hello, heartbeat, silence, back-off); planned restarts that wait for the drive | `bc_evlink_poll`, `bc_reboot_due` |
| `bc_boot.h` | crash counter and safe mode (three in a row; cleared after 120 s up); reset reason names | `bc_boot_next_crash_count`, `bc_boot_safe_mode` |

How the card stays unwritten while the SM2 owns it: (1) in the read-only build `bc_blkdev_t`
has no write function, so blink_core cannot express a write; (2) FatFs is told the disk is
write-protected and the driver's write refuses; (3) `bc_gate_check` in the SD wrapper refuses any
write, erase or card-altering command not issued by the USB task. On the PC, `bc_scan` links
against a FatFs built with `FF_FS_READONLY=1`, which has no writing function at all.

`main/` now wraps all of this (see "Application modules" above); the deleting part of cleanup
is still unwritten (the read-only build cannot express it, and M1 answers the hub's `cleanup`
command with "not supported yet"). `test_host/tests/test_e2e.c` (`dev_tick`, `dev_query`,
`dev_upload_one`) is the loop `clip_scan.c` and `clip_upload.c` follow.

## Build and run the PC tests

Compiler used: Visual Studio 2022 (MSVC 19.42.34438, toolset 14.42), with ESP-IDF's CMake 3.30.2
and Ninja 1.12.1, `/W4 /WX` for all project code. The same sources also compile warning-free
with GCC 14.2 (`-std=c11 -Wall -Wextra -Werror -Wshadow -Wstrict-prototypes`).

```powershell
src\blink_controller\firmware\test_host\scripts\build_msvc.cmd
```

or by hand from a "x64 Native Tools" prompt:

```
cmake -S firmware/test_host -B firmware/test_host/build -G Ninja
cmake --build firmware/test_host/build
ctest --test-dir firmware/test_host/build --output-on-failure
```

`bc_tests [suite ...]` runs single suites (`crc32 sm2path mp4 ready cursor upload journal gate
drive json query put scan reader e2e hubmsg live hublink boot`). `bc_tests_cw` is the same unit
tests against `BC_CARD_WRITE=1`.

Results on 2026-11-21 (with `blink_backup/`): ctest 6/6; `bc_tests` 19 suites, 118 tests, 2422
checks, 0 failed; `bc_tests_cw` 16 suites, 78 tests, 1392 checks, 0 failed.

Results on 2026-11-22 (with live view): ctest 6/6; `bc_tests` 20 suites, 126 tests, 3085 checks,
0 failed; `bc_tests_cw` 17 suites, 86 tests, 2055 checks, 0 failed. `riscv_compile_check.py
--idf-build build` OK. The `live` suite (`test_live.c`): request body and answers, error bodies,
the "live" message (states, null `remaining_s`, unknown members), ack and set, both frame headers,
the JPEG check against built layouts (size, 4:2:2/4:4:4, progressive, restart interval, no
Huffman tables, cut segments), the jitter buffer (priming, underrun and re-priming, late and
repeated frames, the 200 ms cap, trimming to 120 ms, seq wrap) and the ladder (bad and good runs,
collapsing equal steps, clamping).

Results on 2026-11-28 (with the alerts, N1b): ctest 6/6; `bc_tests` 22 suites, 134 tests, 3574 checks,
0 failed; `bc_tests_cw` 19 suites, 94 tests, 2544 checks, 0 failed. `riscv_compile_check.py --idf-build
build` OK. New suites `alert` (`test_alert.c`: the alert message in its old and new shapes including
96-character titles in one-, three- and four-byte characters, an over-long title, a member key of 23 and
of 24 characters, wrong types; `device.alerts` defaults, clamping, quiet window, camera list;
`bc_alert_decide` as a 26-row table) and `chime` (length, peak, no clipping, starts and ends at zero,
same bytes every time, note frequencies by zero crossings, decay, over = silence).

### What the tests cover

- **Scenarios** (`test_scan.c`), real exFAT/FAT32 through FatFs on both sides: blank, foreign and
  GPT cards; skeleton only; a clip from recording to ready; `.tmp` then rename; size still
  growing; directory entry on the card before the data (host write cache); boxes that do not
  tile; small files; both layouts; unusual names (accents, CJK, emoji, spaces, `#`, `%`, too
  long, not the pattern); reformat (new serial); partition at 0, 32, 62, 2048; a host write
  during a scan; a card read error; deletion and in-place rewrite; cursor, restart from the NVS
  blob, day sealing; a full table; and that scanning changes no byte of the card.
  `blink_backup/`: ignored when off; when on, both layouts, the same rules (small, not a whole
  MP4, a host write between the sightings), `.tmp`/`.recs` skipped in both roots; clips dated
  before the cursor of `blink/` found, sealed days, a restart; switched on and off between scans;
  the folder missing or deleted; its share of the table; and a cursor record built byte by byte
  as the earlier firmware stored it, read after the upgrade.
- **Reader** (`test_reader.c`): CRC and bytes from any offset, host write during an upload,
  replaced and deleted files, fragmented files on exFAT and FAT32 (exact runs and bounding range).
- **Protocol** (`test_hubproto.c`): JSON reader/writer, the query body, the hub's answers
  (including `rejected` and escapes), applying them ("not listed = held"), PUT target, headers
  and answer bodies, back-off.
- **End to end** (`test_e2e.c`), device loop against the hub stand-in: every clip archived once
  and byte for byte; newest first after an outage; connection cut (HEAD, resume), HEAD failing,
  202/408/409 resume, bounded resume loop; 422 then resend, unplayable until `final`; 503/507
  wait at least 60 s; 400/413 and the query's `rejected` never retried; host write into a clip
  being sent; restart sends nothing twice. `blink_backup/` against a hub stand-in with the hub's
  switch and its "same bytes under another path = held" rule: off, nothing sent; on, uploaded
  under `blink_backup/...`; dated before the cursor; the same clip in both roots filed once (the
  second PUT 200, marked done); the switch toggled at run time (including the hub switching off
  before the device hears of it); the earlier firmware's cursor record after the upgrade.
- **Hub link** (`test_hubmsg.c`): every hub message type of `ws-messages.schema.json`, members in
  any order, unknown types and members, wrong types, missing required members, cut and skipped
  values; status, cmd_result, journal (the contract's length limits, never splitting a UTF-8
  character) and register bodies byte for byte; the register, configuration (including
  `system.card.archive_backup_folder`: true, false, absent, null, wrong type) and camera answers;
  tile selection; ETag unquoting and the sleep window. The events channel's clock (hello within
  10 s, status every heartbeat, 120 s silence, 1/2/5/10/30 s back-off reset by a hello), planned
  restarts, and the crash counter behind safe mode.

## Tools

`bc_mkimage OUT.img [--demo] [--fs exfat|fat32] [--part-start N] [--au BYTES] [--clip REL:SIZE[:KIND]]
[--from-dir DIR] ...` builds a raw image (MBR + exFAT, the SM2 skeleton, clips recorded through
`.tmp` and renamed). Host only: it formats.

`bc_scan IMAGE [--query] [--cursor YYMMDD] [--backup] [--expect-ready N]` scans any raw image
read-only, twice on a virtual clock, and prints the volume, every clip with its root, state and
reason, what would be uploaded newest first with its CRC-32, and optionally the first query body.
`--backup` includes `blink_backup/`. Works on a `dd` copy of a real SM2 card (NFR-MNT-02).

`scripts/check_fake_card.py --build test_host/build --work <dir>` runs the hub's
`make_fake_card.py` (real ffmpeg MP4s), packs the folder into an image and checks that `bc_scan`
selects exactly the clips the hub's manifest says, with the same sizes and zlib CRCs. Passed on
exFAT and FAT32.

`scripts/riscv_compile_check.py --out <dir> [--idf-build <an ESP32-P4 build folder>]` compiles
blink_core with the ESP-IDF RISC-V GCC (`-std=gnu11 -Wall -Wextra -Werror`, both
`BC_CARD_WRITE` values), and with `--idf-build` replays that build's real compile commands for
the fatfs copy and blink_core. Passed with `src/bedside_clock/build_jc8012p4a1c_mww`, and on
2026-11-21 with this firmware's own `build/` (78 compiles, no warning; again after `blink_backup/`);
blink_core is now about 50 KB of code (`-O2`, part 1: 50,252 bytes of text, read-only build).

## Settings and decisions the firmware must follow

- `sdkconfig.defaults`: the FatFs lines in `patches/README.md`, including
  `CONFIG_FATFS_VOLUME_COUNT=3` (the design's list lacks it; IDF's default 2 is one short).
- Give the scan and the clip reader each their own `bc_fatvol_t` (they run in different tasks).
- After an upload outcome `BC_UP_REJECTED` or `BC_UP_SOURCE_CHANGED`, call
  `bc_drive_request_scan()`; after `BC_UP_FAILED` / `BC_UP_HUB_BUSY`, back the link off.
- The log sink (`bc_log_set`) receives a warning for every clip the hub refuses; route warnings
  to the event journal.
- Starting values (5 s quiet, 10 s stable, 15 s between scans, 5 min periodic, 10 min quarantine,
  64 KiB minimum) are the design's; spike S2 replaces them.
