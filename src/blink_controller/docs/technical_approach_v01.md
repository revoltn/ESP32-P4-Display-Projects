# Blink Controller: technical approach (v01)

Date: 2026-11-20. Companions: [requirements_v01.md](requirements_v01.md),
[research_findings_v01.md](research_findings_v01.md),
[prior_art_code_study_v01.md](prior_art_code_study_v01.md).

This document says how the requirements will be met. It is a design, not a record of working code.
It was written before anything was built; since 2026-11-21 the hub and the first spikes exist (see
the [README](../README.md) for their state), and the sections marked "(2026-11-21)" record what
building them showed. Where a statement depends on something not yet measured it
names the spike that settles it (S1-S5 on the display, H1-H5 on the hub; section 7). Rule numbers
such as "A21" or "B19" refer to the catalogues in the code study.

Revised 2026-11-20 with Kent's answers to the open questions (requirements section 7): sections
2.2, 2.3, 5.1, 5.4, 5.8, 5.10, 5.12 and spike H4. The web app's host name is written in one place
only, requirements section 7 (Q4), and referred to from here.

Revised 2026-11-21 with what building spikes S1 and S4 and the hub showed, from reading the
vendor code and from PC tests: sections 2.1, 3.6, 3.8, 3.12 and 4. Each change is marked
"(2026-11-21)". The same afternoon the first bench session with the Sync Module measured the
sockets and the SM2's behaviour: [spike_s1_s2_results_v01.md](spike_s1_s2_results_v01.md).

## 1. System overview

```
 Blink cameras ──900 MHz + Wi-Fi──> Sync Module 2 ──USB data only, ~1 m──┐
        │                                                               │
        └── live view / snapshots / push via Blink cloud ──┐   ┌────────▼──────────────────┐
                                                           │   │ ESP32-P4 10.1" display     │
 ┌──────────────── Server (Docker + NAS) ──────────────────▼┐  │  USB drive on microSD      │
 │ blink-hub (Python / FastAPI / SQLite)                    │<─┤  clip scan + HTTP upload   │
 │  clip ingest → share      stills (ffmpeg)                │─>│  hub link (config, events) │
 │  Blink client: status, snapshots, push, live sessions    │  │  UI: summary / live / opts │
 │  live relay: JPEG + PCM (ESP), go2rtc (browser)          │  │  audio 16 kHz, hold-to-talk│
 │  zones (OpenCV)   alerts (Apprise)   config.json         │  └────────────────────────────┘
 │  web app (React)  <── Pangolin SSO (Remote-* headers)    │     LAN: HTTP + WebSocket, API key
 └──────────────────────────────────────────────────────────┘
```

### 1.1 Three parts

| Part | Runs on | Role |
|---|---|---|
| Firmware | The display | Is the SM2's USB drive; finds and uploads clips; thin client for stills, live video and audio |
| Hub | The home server, Docker | Stores clips; makes stills; talks to Blink; relays live view; runs zones and alerts; owns the configuration; serves the web app |
| Web app | Browser, through Pangolin | The same views as the display, plus the editors |

### 1.2 Data flows

| Flow | Path | Needs Blink login? |
|---|---|---|
| Clip | Camera → SM2 → microSD (as USB drive) → display scans → HTTP PUT → hub → share | No |
| Still from clip | Hub → ffmpeg → share → event to display and web → display fetches a tile-sized JPEG | No |
| Zone alert | Hub analyses the clip → rule match → Apprise | No |
| Status | Hub polls Blink's home screen → cache → display and web | Yes |
| Snapshot | User or schedule → hub → Blink → camera wakes → hub fetches image → cache | Yes |
| Live view | Viewer → hub opens a Blink session → relay → hub transcodes → JPEG + PCM to the display, MPEG-TS to go2rtc for browsers | Yes |
| Push event | Blink → Google push → hub → event to display and web | Yes (opt-in) |
| Talk | Display or browser microphone → hub → Blink session → camera | Yes (unproven) |
| Config | Web or display edit → hub validates → `config.json` on the share → change event → clients refetch | No |

### 1.3 Design principles

1. **The drive comes first.** The display is in the SM2's storage path. USB and SD start before
   everything else, depend on nothing else, and keep running in safe mode.
2. **The display never writes to the card while the SM2 owns it.** Enforced in two places.
3. **The hub is the brain.** Anything that needs a big CPU, a Python library or a secret lives there.
4. **Blink is treated as fragile.** One interface, pinned versions, gentle rates, no automatic
   retries that wake cameras, and a clip path that works without it.
5. **Borrow proven rules.** Defaults come from the code study, then from our own measurements.

## 2. Hardware setup

### 2.1 Sockets

The board has three USB-C sockets (schematic sheet 6):

| Socket | Label on the schematic | Used for |
|---|---|---|
| USB1 | "USB-TTL" (CH340 to UART0) | Power in; flashing and the primary console during development |
| USB2 | "Full Speed USB" (GPIO24/25) | USB-Serial/JTAG: secondary console and debugger |
| USB3 | "High speed USB" | (see the correction below) |

The device README currently says USB3 enumerated as the COM port, which contradicts the chip's
default mapping. Spike S1 settles which physical socket is which by plugging each into a PC.

**(2026-11-21, measured in S1) The board's labels for the two native ports are swapped.** The
socket labelled "Full Speed USB" is the high-speed port: the drive enumerated there at 480 Mbit/s,
from a PC and from the Sync Module. **The SM2 goes in the socket labelled "Full Speed USB".** The
one labelled "High speed USB" is USB-Serial/JTAG (COM4). "USB-TTL" is the CH340. Results:
[spike_s1_s2_results_v01.md](spike_s1_s2_results_v01.md).

(2026-11-21) On Kent's PC the board's USB-Serial/JTAG port is COM4 (`VID_303A&PID_1001`); the
CH340 needs WCH's driver and gets its own number. ESP-IDF only writes to a secondary console, so the
spike firmware reads commands from both ports itself (`spikes/s1_usb_sd/main/console_io.c`); the
product does the same.

### 2.2 Power and the SM2 cable

All three sockets' 5 V pins are joined on the board with no switch or diode, and the SM2 itself runs
from a 5 V / 1 A supply. Therefore:

- The display is powered from its own 5 V supply of at least 2 A (USB1 or the CN2 header).
- The SM2 cable is USB-A to USB-C with the **5 V conductor open**: data pair and ground only. Cut the
  red wire in a cable, or use an inline adapter, and confirm with a multimeter before first use.
- **A standard cable must never join the SM2 and a separately powered display.** It would tie the
  two supplies together.
- Start with 1 m or less. Kent can place the display next to the SM2, so a short cable (30 cm to
  1 m) is the plan. A longer cable is a separate test.
- There is no VBUS sensing, so attach and detach are inferred from USB bus events.

Parts to have before spike S1: a USB-A plug to USB-C plug cable to modify (or a data-only inline
adapter), a 64 GB high-endurance microSD card, a 5 V / 2 A supply for the display, a multimeter.

### 2.3 microSD card

- The card is the storage behind the emulated drive: the board has nowhere else to keep gigabytes
  of clips, and local storage is what lets recording continue while Wi-Fi or the hub is down
  (requirements 7.1).
- High-endurance card, 64 GB recommended. At roughly 150 MB of clips per day that is about a year
  between cleanups (estimate); 128 GB doubles it.
- SDMMC slot 0, 4-bit, GPIO39-44, powered from on-chip LDO channel 4.
- LDO channel 4 also feeds the camera connector. The firmware does not initialise the camera.
- The card has never been mounted on this board in this repo. Bring-up steps (spike S1):
  1. Acquire LDO channel 4 with `sd_pwr_ctrl_new_on_chip_ldo`.
  2. `sdmmc_host_init()`, `sdmmc_host_init_slot(SDMMC_HOST_SLOT_0, …)` at 4-bit, `sdmmc_card_init()`
     at 20 MHz. No VFS, and not `bsp_sdcard_mount()` (it is FAT-only and shadows its LDO handle).
  3. Raw read test; write test on a scratch card.
  4. Repeat with Wi-Fi traffic running.
  5. Try 40 MHz; watch for CRC errors over 1 GB.
  6. If error 0x107 persists: measure the LDO output, try 1-bit mode, try another card.

### 2.4 Shared SDMMC controller

The card (slot 0) and the Wi-Fi coprocessor link (slot 1) use one SDMMC controller and one global
lock (`sdmmc_host_do_transaction`). Consequences:

- Every card transfer blocks Wi-Fi traffic for its duration, and the reverse.
- esp_hosted's teardown path de-initialises the whole SDMMC host, so the SD slot must be
  re-initialised after any hosted transport restart.
- Mitigations: 8 KB USB transfer chunks to bound each lock hold; SD at 20 MHz first; measure the
  combined load in S1 and S4. Fallback: run the card in SPI mode on the same pins, which frees the
  controller at the cost of throughput the SM2 does not need.

## 3. Firmware

### 3.1 Project layout

```
src/blink_controller/
  README.md   kents_plan_v01.md
  docs/        the four v01 documents; later spike reports and SM2 observations
  contract/    device-hub.openapi.yaml, ws-messages.schema.json, config.schema.json
  firmware/    CMakeLists.txt, partitions.csv, sdkconfig.defaults, dependencies.lock
    main/      CMakeLists.txt, idf_component.yml, Kconfig.projbuild, sources, fonts/
    components/fatfs/   copy of IDF v5.5.5 fatfs with exFAT on, marked LOCAL PATCH
    patches/README.md   provenance of the fatfs change
    test_host/          PC tests against disk images captured from the SM2
  spikes/      s1_usb_sd/ s2_sm2_trace/ s3_exfat_ro/ s4_mjpeg/ s5_audio/ tools/
  hub/         the Python service, Dockerfile, compose file
  webapp/      the React app
```

`contract/` is the single definition of the device API, the WebSocket messages and the config
schema. Firmware, hub and web app are all checked against it.

### 3.2 Dependencies

Shared by path from `src/bedside_clock/components/`, the pattern `src/tool_c6_ota` already uses:

| Component | Why from there |
|---|---|
| `espressif__esp32_p4_function_ev_board` | The only BSP with the 10.1" panel, touch and LDO setup |
| `espressif__esp_lvgl_port` | Carries the bounded PPA wait that rev v1.3 silicon needs |
| `espressif__esp_codec_dev` | Carries a null-pointer fix |
| `espressif__esp_hosted` 2.12.12 | Matches the C6 firmware on the board |
| `bsp_extra` | Codec helpers |

From the registry, pinned exactly: `espressif/esp_tinyusb ==3.0.1`, `lvgl/lvgl 9.5.0`,
`espressif/esp_wifi_remote`, `espressif/esp_websocket_client`. esp-sr only if milestone M5 reaches
echo cancellation.

### 3.3 Modules in `firmware/main/`

| Module | Responsibility |
|---|---|
| `app_main.c` | NVS, crash guard, core-dump check, event journal, settings, worker task |
| `boot_seq.c` | Ordered start: SD and USB first, then UI, Wi-Fi, hub, audio; safe mode still serves USB |
| `settings.c` | Device-local settings in NVS: Wi-Fi, hub address, key, brightness, volume |
| `hub_config.c` | Hub configuration with ETag, cached in NVS, typed getters |
| `sd_card.c` | LDO, raw slot-0 init, the transaction wrapper (journal, idle timer, write gate) |
| `usb_drive.c` | esp_tinyusb install with the safe flags, bus events, soft eject |
| `blkdev.c` | MBR parsing; read-only and exclusive disk drivers for FatFs |
| `clip_scan.c` | Drive state machine, incremental folder walk, stability and MP4 checks |
| `clip_upload.c` | Hub query, resumable PUT, CRC32, cursor |
| `clip_retention.c` | Free-space gauge, policy, cleanup window |
| `hub_client.c`, `hub_events.c` | REST calls; events WebSocket, heartbeat, commands |
| `media_jpeg.c`, `stills.c` | Shared hardware decoder and aligned buffers; tile fetch and decode |
| `live_session.c`, `live_video.c`, `live_audio.c` | Session lifecycle; in-place decode; jitter buffer and hold-to-talk |
| `audio_hal.c` | Thin layer over `bsp_extra` |
| `ui_summary.c`, `ui_live.c`, `ui_options.c`, `ui_status.c` | Screens |
| `diag_server.c`, `ota.c` | Local status page and provisioning; hub-driven update |

### 3.4 Reuse from `src/bedside_clock/main/`

| File | How |
|---|---|
| `wifi_mgr.c`, `evlog.c`, `ui_watch.c`, `clock_sync.c` | Copy nearly verbatim with a provenance header. `wifi_mgr.c` carries the lock that makes esp_hosted's RPC layer safe |
| `app_main.c` | Copy the worker, crash guard, core-dump check and failed-allocation trace |
| `boot_seq.c` | Pattern only (staged start, safe mode after three crashes) |
| `api_server.c` | Lifecycle and `X-Api-Key` check for the local diagnostics server |
| `navidrome_client.c`, `localai_client.c` | Templates for `esp_http_client` use |
| `fonts/app_fonts.c` + Montserrat extension fonts | Text with accents |
| `usb_audio.c`, `voice.c`, `music_player.c` | **Not reused.** `usb_audio.c` claims the high-speed controller as a USB host |

### 3.5 Boot order

| Step | What | Target |
|---|---|---|
| 1 | NVS, crash counter, event journal | |
| 2 | LDO channel 4, SD card init, transaction wrapper installed | |
| 3 | USB drive started, safe flags asserted | **1.5 s after reset** |
| 4 | Display, LVGL, status screen | |
| 5 | Wi-Fi through the C6 | |
| 6 | Hub registration, configuration, events channel | |
| 7 | Clip scan and upload tasks | |
| 8 | Audio, on first use | |

Safe mode (after three crashes in a row) runs steps 1-5 and the diagnostics page only.

### 3.6 USB drive

#### Component and flags

`espressif/esp_tinyusb` 3.0.1, unmodified. Fallback version 2.4.0. Mandatory configuration, checked
by an assert at boot:

| Setting | Value | Why |
|---|---|---|
| Storage mount point | USB | The SM2 owns the volume |
| `fat_fs.do_not_format` | true | Otherwise an unreadable card is reformatted |
| `user_flags.auto_mount_off` | 1 | Otherwise a detach or host eject mounts the card to the application |
| Application mount point | never requested | Same reason |
| `CONFIG_TINYUSB_MSC_BUFSIZE` | 8192 | Costs twice its size in internal RAM; bounds each SD lock hold |
| `CONFIG_TINYUSB_MSC_ASYNC_IO` | y | Off if it fails the S1 integrity test |
| Port | `TINYUSB_PORT_HIGH_SPEED_0`, self-powered, serial from the MAC | |
| MSC driver installed explicitly, with `auto_mount_off = 1`, **before** the storage is created (2026-11-21) | | `tinyusb_msc_new_storage_sdmmc()` otherwise installs it itself with `auto_mount_off = 0` |

(2026-11-21) Two things esp_tinyusb 3.0.1 does that the first draft missed, both read in its source
and handled in the S1 spike:

- **Write-behind.** With async I/O on, each WRITE(10) chunk (up to 8 KB) is copied and acknowledged
  to the host before it reaches the card. A failed card write is reported on the host's *next*
  command (sense "medium error, write error"). S1's 10 GB write-verify decides whether that is
  acceptable; the fallback is async I/O off.
- **One I/O task.** All card reads and writes for the host run in esp_tinyusb's task
  `msc_async_io`. That is the task the write gate below lets through.
- esp_tinyusb's storage event callback can only run if the application mount is enabled, so the
  firmware treats any call to it as a tripwire (S1: `usb status` prints `TRIPWIRE`).

#### Seeing what the SM2 does

esp_tinyusb defines the main MSC callbacks itself (test unit ready, capacity, read, write,
start/stop, inquiry, other SCSI). (2026-11-21, corrected: the first draft said custom callbacks
were therefore impossible. The S1 spike builds with both of the following.)

- **Callbacks esp_tinyusb leaves out** are weak stubs in TinyUSB and can be defined by the
  application: `tud_msc_inquiry2_cb` (TinyUSB asks it before esp_tinyusb's inquiry callback, so the
  drive's vendor and product strings can be set, for example a SanDisk identity),
  `tud_msc_request_sense_cb`, `tud_msc_scsi_complete_cb`, `tud_msc_read10_complete_cb`,
  `tud_msc_write10_complete_cb` and `tud_msc_prevent_allow_medium_removal_cb`.
- **esp_tinyusb's own callbacks** can be intercepted at link time with `-Wl,--wrap=<name>`; the
  wrapper forwards to `__real_<name>`. The spike wraps test unit ready, capacity, read and write so
  it can answer "medium not present" and then a single "medium changed" unit attention.

All card I/O, from USB and from our own reader, passes through `card->host.do_transaction`. `sd_card.c` wraps that
function pointer and gets, for every command, the opcode (read, write, erase), block address and
length. The wrapper does three jobs:

- **Write journal:** a ring of (block address, count, time) for host writes.
- **Idle timer:** time since the SM2's last write.
- **Write gate:** rejects any write or erase that does not come from the USB I/O task, unless the
  drive state is "device exclusive" (cleanup). This is the second barrier behind the read-only disk
  driver.

If spike S2 shows the SM2 needs things esp_tinyusb does not provide (a media-changed signal on
reattach, no stalls, a particular identity string; rules A36, A37 and section 2.4 of the code study),
the first answer is the two hooks above (2026-11-21). Raw `espressif/tinyusb` with our own callbacks
and PHY setup, as the vendor's `usb_extend_screen` demo does on this board, remains the fallback
only for what they cannot reach, such as stall behaviour inside TinyUSB's MSC class.

#### Reading exFAT

- A project-local copy of IDF's `fatfs` component with `FF_FS_EXFAT 1` and long file names on the
  heap. A project component with the same name overrides IDF's (confirm in the S3 build log).
- FatFs is called directly, not through the VFS layer.
- `blkdev.c` registers a disk driver whose read calls `sdmmc_read_sectors` and whose write returns
  "write protected". It parses the MBR and offsets block addresses so FatFs sees a bare volume.
- The volume is **re-mounted for every scan**, because FatFs caches sectors and the SM2 changes them
  underneath. An internal-error return (a torn directory entry) means "try again next scan".
- With exFAT readable, esp_tinyusb's mount path can no longer reach its format call on this card.
- The same component gives the cleanup window a tested `f_unlink` for exFAT.
- Fallback if FatFs cannot cope with the live volume: a purpose-built read-only exFAT reader of
  about 500 lines.

#### Drive state machine

| State | Entered when | Behaviour |
|---|---|---|
| `SD_INIT` / `SD_ERROR` | Boot, or three card errors in a row | Retry card init every 10 s. If the SM2 is attached: soft-disconnect, re-init, reconnect |
| `WAIT_HOST` | No attach event, or suspended for more than 2 s | Drive stays exported; scans and uploads run, still read-only |
| `HOST_IDLE` | Attached; no SM2 write for 5 s | Scan allowed if something changed and 15 s have passed since the last scan; otherwise every 5 minutes |
| `HOST_WRITING` | SM2 wrote within 5 s | No new scan; a running scan is discarded; uploads of validated files continue |
| `SCANNING` | From `HOST_IDLE` | Mount read-only, walk only folders at or after the cursor, build candidates |
| `UPLOADING` | A candidate is validated | Ask the hub, then PUT. Abort the file if the journal shows a write into it |
| `CLEANUP` | See "Cleanup" below | Detach, exclusive read-write mount, delete, unmount, reattach |
| `FS_UNSUPPORTED` | No exFAT/FAT32 volume, or no `blink/` | Keep serving the SM2 (it may be about to format); rescan on the next idle |

The 5 s, 10 s and 120 s thresholds are starting values from the prior art (A21, A25). S2 replaces
them with measurements of the SM2's real write gaps (A22).

#### When a clip is ready

All of these must hold:

1. Its path is under a dated folder of `blink/` and ends in `.mp4`. Files in `blink/.tmp/` are
   ignored (A1).
2. Size ≥ 64 KiB (A5).
3. Size and first cluster are equal in two scans at least 10 s apart (A6, A17).
4. The journal shows no write into the file between those scans.
5. Its top-level MP4 boxes tile the file exactly and include `ftyp`, `moov` and `mdat`. This needs
   only a few sector reads.

The device does not parse file names. It sends the path; the hub parses it (A10-A12).

#### Ledger

- The hub is the source of truth. The device asks in batches: "which of these (volume serial, path,
  size) are you missing or holding partially?"
- On the device: one NVS record holding the volume serial and a folder cursor ("every folder before
  D is complete"), written at most once per completed day folder.
- The last two day folders are always re-checked against the hub.
- A new volume serial (reformat or card swap) resets the cursor (B34).
- Nothing is written to the card.

#### Cleanup

Policy from hub configuration: keep the newest N days (default 30) and at least 20 % free.

| Step | Rule |
|---|---|
| Preconditions | Retention due; inside the night window; upload queue empty; hub reachable and confirming each file; SM2 write-idle for 120 s; at least 30 minutes since the last disruptive cycle (A23, A26, A30, A34) |
| 1 | If spike H3 succeeded: the hub asks Blink to eject, and waits for Blink's storage status to agree |
| 2 | `tud_disconnect()`; stay detached at least 5 s (A24) |
| 3 | Mount read-write with the gate open ("device exclusive") |
| 4 | Delete whole day folders, oldest first; remove a month folder only when empty and not current; never touch `blink/`, `blink/.tmp/`, `blink/.recs/` (seen in S2, 2026-11-21), `blink_backup/` (A2, A31, A32). Hold the card at most 5 minutes (A27) |
| 5 | Unmount; `tud_connect()`; wait for attach, three attempts, then raise an alert (A29) |
| 6 | If H3 succeeded: the hub asks Blink to mount |
| 7 | Ignore writes for 120 s (A25). "Cleanup begin" and "cleanup end" are written to the event journal so an interrupted run is flagged at the next boot |

Version 1 ships the storage gauge and this procedure started by hand. Scheduling comes in M6.

#### Power loss and resets

- Losing power mid-write is the same as pulling a USB stick; exposure is one 8 KB chunk.
- Planned restarts wait for `HOST_IDLE`.
- Optional: a LiPo cell on the board's battery connector (the charger chip is fitted).

### 3.7 Hub link, stills and the summary screen

- `hub_client.c` does REST with `esp_http_client`; `hub_events.c` keeps one WebSocket open for events
  and the 30 s heartbeat.
- Configuration is fetched with `If-None-Match` and cached as an NVS blob.
- Summary layout: 2x2 tiles of 640x360 with an 80 px status bar (1280x800 landscape).
- The hub serves unrotated 640x360 baseline JPEGs. They are decoded by the hardware decoder into
  aligned PSRAM buffers (640x368x2 bytes each) and shown as RGB565 LVGL images. Five buffers: four
  shown and one spare so a tile swaps atomically. About 2.4 MB of PSRAM.
- Tiles refresh on `still` events; nothing on the display wakes a camera (B13).
- LVGL rule inherited from bedside_clock: callbacks never block; work is posted to the worker; the
  display lock is taken with a timeout.
- UI sizes are written for the 1280x800 landscape UI. bedside_clock's `ui_common.c` uses 4.3" pixel
  literals and is not copied as is.

### 3.8 Live video

**Why not the obvious ways.** The LVGL port flushes with `esp_lcd_panel_draw_bitmap` and relies on
the panel's "transfer done" callback to release LVGL. Drawing from a second task would fire that
callback for the wrong transfer and could silently drop an LVGL update. Going through an LVGL image
widget passes every frame through software rotation in 160-line chunks: 3-7 fps in a comparable
project (C1).

**Design: a reserved band, decoded in place.**

- The panel is 800x1280 portrait; the UI is rotated 90° to 1280x800 landscape. In that rotation a
  full-height strip of the landscape screen is a contiguous block of panel rows.
- Live view splits the landscape screen into a **1120x800 video area on the left** and a **160x800
  control strip on the right**. In panel terms the video occupies rows 160-1279 (800 wide, 1120
  rows) and the strip rows 0-159.
- The video task points the hardware JPEG decoder at the frame buffer rows of the band. No
  `draw_bitmap`, no lock, no copy, no PPA. The start offset and size are multiples of 128 bytes,
  which satisfies the decoder's alignment check.
- LVGL keeps running and owns the control strip. No LVGL object inside the band may be invalidated
  while streaming; a modal dialog pauses the video writer; a stray repaint heals on the next frame.
- The vendor demo `usb_extend_screen/main/app_lcd.c` decodes into the frame buffer on this board, so
  the mechanism is known to work here.

**What the hub must send** (C2, C3):

| Property | Value |
|---|---|
| Format | Baseline sequential JPEG, 8-bit, YCbCr 4:2:0, Huffman tables in every frame, no restart interval, no EXIF |
| Size | Exactly 800 wide x 1120 high, fixed for the session |
| Rotation | Pre-rotated by the hub (90° counter-clockwise expected; confirmed with a corner-marked test card in S4; the device reports its rotation) |
| Fit | Hub letterboxes or crops the camera picture into 1120x800 (`contain` or `cover`); the 1:1 doorbell picture is centred |
| Quality | 55-65; target ≤ 120 KB per frame; hard cap 256 KB |
| Rate | Capped at 15 fps |

**Known weaknesses.**

- Tearing: with tear avoidance off, a frame can be scanned out half-written, visible as a vertical
  line in landscape. S4 judges whether it matters. The defined upgrade is to decode into the unused
  second frame buffer and flip, plus a patch of about 30 lines to the LVGL port so strip updates go
  to both buffers.
- The JPEG decoder shares a DMA engine with the PPA, which lost an interrupt once on this silicon.
  The decoder is given a 100 ms timeout, re-created on timeout, and soak-tested in S4.
- (2026-11-21, from building S4) **Three users share that 2D-DMA engine, not two.** The JD9365
  driver sets `use_dma2d`, so every LVGL flush is also a 2D-DMA copy after the PPA rotation.
  HomeTiles (`reference/hometiles`, `dma2d_arbiter.h`) reports lost PPA transactions on IDF 5.5 when
  a JPEG decode and a PPA operation overlap, and serialises them with a mutex.
- (2026-11-21) **Re-creating the decoder is safe only for a decode that started and hung.** If the
  decode was still queued, the driver's `dma2d_force_end()` can stop another user's transfer instead
  (the PPA rotation or the panel copy). LVGL 9.5 then waits for that copy in an endless
  `while (disp->flushing);` with its mutex held, and only the task watchdog ends it. The firmware
  therefore (a) makes the decoder and LVGL's flush take turns (the arbiter, S4 `arb on`), (b) waits
  two timeout periods before deleting a timed-out decoder, and (c) keeps the watchdog as the last
  resort. S4 decides whether (a) is on by default.
- (2026-11-21) **A cheaper fix for tearing may exist.** The DPI panel's `on_frame_buf_complete`
  event marks the end of each scan-out (16.6 ms per refresh on the V2 panel). Starting each decode
  just after it may remove tearing without the flip patch (S4 `vsync on`). Registering it replaces
  the LVGL port's whole callback set, so the firmware re-registers the port's one-line "flush
  ready" callback alongside it.
- (2026-11-21) For RGB565 output the decoder's `rgb_order` is a byte order: `BGR` is the panel's
  little-endian RGB565 (as in the vendor demo); `RGB` swaps each pixel's two bytes. The decoder
  writes whole 16x16 blocks, so the device refuses any frame that is not exactly 800x1120 4:2:0
  before decoding it; another height would overrun the band.

Expected rate: decode is around 10 ms per frame, so the limits are the camera's stream, the hub's
transcode and Wi-Fi. Plan for 12-20 fps.

### 3.9 Audio

- The codec is opened **once at boot** at 16 kHz, 16-bit, stereo, and never reconfigured.
  Reconfiguring reallocates I2S DMA memory, which crashed bedside_clock when internal RAM was low.
- Capture is interleaved: left = microphone, right = the speaker signal looped back inside the
  ES8311 (the codec driver's default). Playback is mono duplicated to both channels.
- Transport: 20 ms frames of 16 kHz mono PCM (640 bytes) each way on a dedicated WebSocket with
  `TCP_NODELAY`.
- Jitter buffer in PSRAM: start playing at 60 ms, aim for 60-120 ms, drop the oldest above 200 ms,
  play silence on underrun.
- **Hold-to-talk first (M5).** While the control is held: stop feeding the speaker and send
  microphone frames. On release: flush and resume. No echo cancellation needed; it matches Blink's
  own behaviour and what xiaozhi does on this board family (C10).
- **Full duplex later, if S5 passes.** esp-sr's standalone canceller (`aec_create`, `aec_process`)
  with the right channel as reference. It needs no model partition. It costs about 69 KB of internal
  RAM, so it is gated on at least 60 KB staying free with video running.
- The codec is never touched from the LVGL task.

### 3.10 Options and provisioning

- First boot with no Wi-Fi or hub settings opens a provisioning screen: Wi-Fi network and password,
  hub address, device key. These live in NVS (they are needed to reach the hub at all).
- The local diagnostics page offers the same fields from a browser on the LAN.
- Shared settings are edited by sending a JSON merge patch to the hub with `If-Match`; a conflict
  refetches and asks again.

### 3.11 Resource plan

**Tasks.** Core 0 carries everything that takes the SDMMC lock; core 1 carries UI and media. Tasks
with PSRAM stacks must not write flash, so NVS writes go through the worker.

| Task | Core | Priority | Stack | Stack memory |
|---|---|---|---|---|
| TinyUSB device | 0 | 10 | 4096 | internal |
| MSC async I/O (esp_tinyusb) | 0 | 9 | 4096 | internal |
| `clip_scan` | 0 | 4 | 8192 | PSRAM |
| `clip_upload` | 0 | 3 | 8192 | PSRAM |
| esp_hosted tasks | default | default | default | PSRAM (existing setting) |
| `worker` | any | 5 | 8192 | internal |
| LVGL | 1 | 4 | 12288 | internal |
| `hub_link` | 1 | 4 | 8192 | PSRAM |
| Events WebSocket | 1 | 5 | 6144 | internal |
| `live_video` | 1 | 6 | 6144 | PSRAM |
| Video / audio WebSockets (live only) | 1 | 6 / 7 | 6144 / 4096 | internal |
| `audio_play` | 1 | 8 | 4096 | internal |
| `audio_cap` | 1 | 7 | 4096 (8192 with echo cancellation) | internal |
| Diagnostics HTTP server | 1 | 3 | 8192 | internal |

**Internal RAM, worst case** (live view + audio + SM2 writing + upload). Baseline measured on this
board: about 232 KB free with display, LVGL, codec and Wi-Fi up. The rest is estimate.

| Consumer | KB |
|---|---|
| TinyUSB (two stacks, storage object, endpoint buffer, driver) | 29 |
| lwIP and esp_hosted transients | 35 |
| Three WebSocket clients | 24 |
| I2S DMA, 16 kHz stereo both ways | 12 |
| Audio task stacks | 8 |
| Diagnostics server | 8 |
| JPEG engine, queues, mutexes | 8 |
| **Total with hold-to-talk** | **about 124, leaving about 108** |
| Echo canceller (later) | 69, leaving about 39: too tight without the levers below |

Levers: run the WebSocket clients on `esp_transport_ws` inside our own PSRAM-stack tasks (saves about
20 KB); stop the diagnostics server during live view.

**PSRAM** (about 27 MB available) is not a constraint: about 12 MB used (frame buffers 4.1, LVGL 1.8,
stills 2.6, live buffers 0.5, networking 1.5, the rest small).

**Partition table (16 MB flash):**

```
nvs,      data, nvs,      0x9000,   0x10000
otadata,  data, ota,      0x19000,  0x2000
phy_init, data, phy,      0x1b000,  0x1000
ota_0,    app,  ota_0,    0x20000,  0x600000
ota_1,    app,  ota_1,    0x620000, 0x600000
storage,  data, spiffs,   0xC20000, 0x300000    # reserved, not mounted in v1
coredump, data, coredump, 0xF20000, 0x40000
```

No factory slot and no speech-model partition. Updates come from the hub over plain HTTP with a
SHA-256 from the announcing event, with rollback enabled; an image is marked good once USB is up and
one hub heartbeat has succeeded.

**sdkconfig**, relative to bedside_clock's `sdkconfig.defaults` plus its 10.1" overlay:

- Fold in the overlay: `BSP_LCD_TYPE_1280_800`, `BSP_JD9365_PANEL_V2`, `BSP_TOUCH_MIRROR_X`.
- Remove: USB host hub support, the OV02C10 camera options, the ISP pipeline, all speech-recognition
  options, the 48 px Montserrat font.
- Keep: PSRAM, cache, software AES, esp_hosted at 20 MHz, lwIP tuning, watchdog, core dump, two DPI
  buffers, tear avoidance off, PPA enabled in the LVGL port.
- Add:

```
CONFIG_TINYUSB_MSC_ENABLED=y
CONFIG_TINYUSB_MSC_BUFSIZE=8192
CONFIG_TINYUSB_MSC_ASYNC_IO=y
CONFIG_FATFS_LFN_HEAP=y
CONFIG_FATFS_MAX_LFN=255
CONFIG_FATFS_API_ENCODING_UTF_8=y
CONFIG_WL_SECTOR_SIZE_512=y
CONFIG_LWIP_MAX_SOCKETS=16
CONFIG_ESP_HTTPS_OTA_ALLOW_HTTP=y
CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
```

### 3.12 Build and flash

```powershell
& $env:USERPROFILE\esp\esp-idf\export.ps1
cd U:\Dev\ESP32-P4\ESP32-P4-Function-EV-Board\src\blink_controller\firmware
idf.py set-target esp32p4          # first time only
idf.py build
idf.py -p COM4 flash monitor       # COM4 = USB-Serial/JTAG on Kent's PC (2026-11-21); the high-speed socket goes to the SM2
idf.py -p COM4 erase-otadata app-flash   # fast path; without erase-otadata a unit on ota_1 keeps the old image
```

After editing a defaults file, delete `sdkconfig`. `erase-flash` also wipes Wi-Fi, the hub key and
the upload cursor.

## 4. Device ↔ hub contract

Base `http://<hub>:<port>/api/v1`. Every request and WebSocket upgrade carries `X-Api-Key` (the
bedside_clock convention) and `X-Device-Id`. Plain HTTP on the LAN (NFR-SEC-01).

(2026-11-21) The authoritative form now exists: `contract/device-hub.openapi.yaml`,
`contract/ws-messages.schema.json` and `contract/config.schema.json`, generated from the hub's code
by `hub/tools/export_contract.py` (a hub test fails when they drift). Where this section and the
contract differ, the contract wins. The hub's `tools/display_protocol.py` and `tools/card_scan.py`
are the executable reference for the firmware's uploader. What the contract added:

- Upload answers: 202 (body ended early) and 408 (no data for 60 s) continue from `Upload-Offset`,
  like 409. A 422 body may say `final`: the clip failed the same check three times with identical
  bytes and must not be sent again. 503 (hub cannot check now; bytes kept) and 507 (share full):
  try later. 413, and 400 with `"error": "bad_path"`: never send that clip again. Any other 400
  (`bad_volume`, `bad_crc`, `bad_length`, `body_too_long`, a validation error) is a malformed
  request, a device-side fault that would hit every clip, so the clip stays queued with back-off
  instead of being quarantined. On this listener 422 always means "the clip failed a check".
- The clip query also returns a `rejected` list (clips the hub has given up on). `HEAD /clips/{path}`
  needs `X-Volume`.
- Extra events-channel messages: `hello`, `ping`, `event`, `event_updated`, `config_rejected` and
  `device` from the hub; `cmd_result` and `journal` from the display.
- Live view (`POST /live`, `DELETE /live/{sid}`) is not in the contract yet (M3).

### 4.1 Why three channels

REST, plus a persistent events WebSocket, plus one video and one audio WebSocket per live session.
Separate connections stop a 100 KB picture from delaying 20 ms audio frames. WebSocket framing gives
a back channel for pacing: **the hub sends a video frame only while fewer than two are
unacknowledged; otherwise it replaces the waiting frame with the newest** (C5). That keeps latency
flat whatever the socket buffers hold.

### 4.2 Endpoints

| Purpose | Endpoint | Notes |
|---|---|---|
| Register | `POST /device/register` | Firmware, hardware, capabilities, reset reason → server time, config ETag, events URL, `caps.talk` |
| Events and heartbeat | `WS /device/ws` | JSON text frames both ways; status every 30 s |
| Config | `GET /device/config` with `If-None-Match` | 200 `{etag, system, device}` or 304 |
| Config edit | `PATCH /device/config` with `If-Match` | JSON merge patch; 412 on conflict |
| Clip query | `POST /clips/query` | `{volume, clips:[{path,size}]}` → `{missing:[…], partial:[{path,offset}]}` |
| Clip state | `HEAD /clips/{path}` | 404, or 200 with `Upload-Offset`, `Upload-Length`, `X-Complete` |
| Clip upload | `PUT /clips/{path}?offset=N` | Body = bytes N to end. Headers `Upload-Length`, `X-Clip-Crc32`, `X-Volume`. 201 created, 200 already held, 409 with the current offset, 422 failed check (device re-queues) |
| Cameras | `GET /cameras` | id, name, type, online, battery, last motion, still ETag |
| Still | `GET /cameras/{id}/still?w=640&h=360&fit=cover` | Baseline 4:2:0 JPEG with ETag |
| Snapshot request | `POST /cameras/{id}/still/refresh` | 202; rate-limited by the hub |
| Live start | `POST /live` | 201 with a session id and both WebSocket paths; 409 or 429 with a reason |
| Live stop | `DELETE /live/{sid}` | Video acknowledgements double as keepalive (10 s timeout) |
| Firmware | `GET /device/firmware/{version}.bin` | Announced by an `ota` event with SHA-256 and size |

### 4.3 Messages

```json
// device -> hub, events channel
{"t":"status","uptime":8123,
 "heap":{"int_free":104000,"int_min":88000,"dma_largest":30000,"psram_free":15200000},
 "wifi":{"rssi":-52},
 "usb":{"state":"host_idle","idle_s":412},
 "sd":{"ok":true,"fs":"exfat","free_mb":118000},
 "clips":{"pending":0,"uploaded":1284,"failed":0},
 "live":{"active":false}}

// hub -> device, events channel
{"t":"still","camera":"front","etag":"a1b2"}
{"t":"alert","camera":"front","kind":"motion","ts":1795000000,"event":"ev_01J"}
{"t":"doorbell","camera":"door","ts":1795000100}
{"t":"config_changed","etag":"9f3c"}
{"t":"live","sid":"s1","state":"starting|streaming|ended|error","reason":""}
{"t":"blink","state":"ok|needs_login|unreachable"}
{"t":"cmd","id":7,"op":"reboot|rescan|usb_reconnect|cleanup"}

// POST /live request
{"camera":"front",
 "video":{"w":800,"h":1120,"rot":90,"fit":"contain","fps_max":15,"q":60},
 "audio":{"rate":16000}}
```

- **Video frame** (binary, little-endian): 16-byte header `'B','J', ver u8, flags u8, seq u32,
  pts_ms u32, w u16, h u16`, then the JPEG. The device answers each with `{"ack":seq,"dec_ms":11}`.
- **Audio frame** (binary, both ways): `type u8 (1 = PCM), flags u8, seq u16`, then 640 bytes.
- **Audio control** (text): `{"t":"talk","on":true}` from the device; `{"t":"talk_state","granted":true}`
  from the hub.

### 4.4 Client behaviour rules

- 10 s to receive the session's first message; close after 120 s of silence on the events channel (C8).
- **No reconnect loops on live channels.** A failed or ended live session returns to the summary;
  only the user starts another (B33).
- The events channel reconnects with back-off (1, 2, 5, 10, 30 s).

## 5. Hub

### 5.1 Stack and deployment

| Piece | Choice |
|---|---|
| Language and framework | Python 3.12, FastAPI, uvicorn, Pydantic v2 |
| Store | SQLite (WAL) in the private volume: events, clips, devices, sessions, alert log |
| Media tools | FFmpeg and ffprobe as separate programs; OpenCV (headless) + NumPy |
| Notifications | Apprise, in-process |
| Blink | One internal interface; implementation chosen in spike H1 |
| Browser streaming | go2rtc sidecar, no published ports |
| Packaging | Docker Compose: `hub` and `go2rtc` |

Two listeners on the hub: the **web listener** (published only to Pangolin's tunnel) and the
**device listener** (published on the LAN). They share code and differ in authentication (5.11).

Volumes:

| Mount | Content |
|---|---|
| `/share` (the NAS folder) | `config/`, `clips/`, `stills/`, `thumbs/`, `incoming/` |
| `/data` (private) | `hub.sqlite`, Blink tokens, device keys, notification secrets |

Where the share is (requirements Q3). Kent names it by its network path, `\\<server>\<share>\Blink`.
The hub runs on the home server itself, so it does not go over the network: Compose bind-mounts the folder on
the home server's disk that `media_share` shares out, plus `/Blink`, at `/share`. Clips written there appear
under the network path at once.

- The folder is set in the Compose project's `.env` file as `BLINK_SHARE_DIR`. This is the one
  setting that cannot live in `config.json`, because `config.json` is inside the share. Moving the
  library means changing this line and restarting the hub.
- The folder on the home server's disk is not known yet (requirements 7.2). It is looked up at first
  deployment.
- The hub runs as the user and group that own the share's files, so that files it writes can be
  opened and deleted over the network like any others.
- `system.share_network_path` in `config.json` holds the network path for display only: the web app
  shows it beside a clip so the file can be found from a PC.

Share layout:

```
<share>/
  config/config.json
  config/history/config-000123.json
  clips/<camera>/YYYY/MM/DD/<camera>_YYYY-MM-DD_HH-MM-SS[_n].mp4
  stills/<camera>/latest.jpg
  stills/<camera>/YYYY/MM/DD/<clip-name>_<n>.jpg
  thumbs/<event-id>.webp
  incoming/                     partial uploads
```

Vidette (`reference/vidette/`) uses the same stack and is the first place to look for structure.

### 5.2 Modules

| Module | Responsibility |
|---|---|
| `devices` | Display registry, keys, heartbeat, health |
| `ingest` | Clip query, resumable upload, checks, filing |
| `media` | Stills, thumbnails, sized and rotated JPEG renditions |
| `blink` | The Blink interface and its implementation: login, status, snapshots, commands, storage calls |
| `push` | Optional push-notification receiver |
| `live` | Live-session manager and relay pipelines |
| `talk` | Microphone audio path |
| `detect` | Motion in zones |
| `alerts` | Rules, Apprise, cooldowns, snooze |
| `config` | The JSON document, schema, versions, secrets |
| `retention` | Pruning the share |
| `events` | Internal bus and WebSocket fan-out |
| `auth` | Proxy-header login and device keys |
| `api_device`, `api_web` | The two HTTP surfaces |

### 5.3 Ingest

1. Device asks `POST /clips/query`; the hub answers from the `clips` table (key: volume serial +
   path + size).
2. Device PUTs to `incoming/<hash>.part` with an offset; a dropped connection resumes from
   `Upload-Offset` (A19).
3. On the last byte: check length and CRC32, run `ffprobe` (a failure returns 422 and the device
   re-queues, A7), compute SHA-256.
4. Parse the path with BlinkPi's pattern (A10); accept both layouts (A11); take the time from the
   path as UTC (A12, A14); sanitise the camera name.
5. Move into `clips/…` under the configured time zone's date; insert the clip and an event.
6. Queue stills, then detection, then alert evaluation. Each stage publishes events.

A clip whose camera name is unknown creates the camera entry; names are later matched to Blink's
camera list when a Blink session exists.

### 5.4 Stills

- From each clip: I-frames only; keep the first plus the frames least similar to their predecessor,
  up to 4 (C22). The "best" frame becomes the camera's latest still.
- Thumbnails: 16:9 crop, 180 px high, WebP (C29).
- Renditions are produced on request and cached: unrotated tiles for the summary; any size for the
  web app.
- Snapshots from Blink follow rule B12 and are stored as stills with source "snapshot".
- Snapshots are taken **on request** (requirements Q9): a refresh control on each tile of the
  display and the web app calls `POST /cameras/{id}/still/refresh`. The hub allows one request per
  camera per 60 s (a starting value, configurable) and answers a faster repeat with the cached
  still. Scheduled snapshots exist as a
  per-camera setting and are off (`default_interval_min: 0`).

### 5.5 Blink access

The `blink` module exposes one interface; everything else in the hub calls only that.

| Method | Purpose |
|---|---|
| `login_start()` / `login_complete(callback_url)` | Hosted-page sign-in (B1) |
| `refresh()` | Token refresh under a lock; save after every refresh (B3, B4) |
| `home()` | One home-screen read: cameras, doorbells, sync modules, armed state |
| `snapshot(camera)` | Request, wait, re-read until the thumbnail reference changes (B12) |
| `arm(network, on)` | With 409 handling (B8) |
| `live_start(camera, intent)` / `command_status()` / `command_done()` | Live-view commands |
| `storage_status(sync_module)` / `storage_eject()` / `storage_mount()` | Blink's own storage calls (spike H3) |
| `push_register(key)` | Push registration (spike H4) |

Rules built into the module: retries only for GETs (B6); commands serialised per account, at least
300 ms apart (B7); never an automatic full login (B5); status every 60-300 s with back-off, and not
during a live view (B10, B11); no background reads of the USB clip list (B15); tokens stored
owner-readable only and never logged; the password never stored.

**Implementation choice (spike H1).**

| Option | For | Against |
|---|---|---|
| blinkpy, pinned, with PR #1309 and the resync part of #1303 as local patches | Long-lived, many users, clean REST coverage | Its sign-in has returned 401 since 2026-10-14; its refresh loop must be replaced; its live view is basic |
| madmachinations' standalone client (MIT) | Hosted sign-in, retries, locks, pinned relay certificate, push receiver, all in one package | One month old, 4 stars |

Either way the live-session logic is ours (5.6), informed by ha-blink-plus.

### 5.6 Live sessions

The state machine is in the code study, section 3.3. Parameters:

| Parameter | Default | Rule |
|---|---|---|
| Sessions per sync module | 1; a new camera pre-empts, 1 s pause, 10 s cooldown for the pre-empted one | B19 |
| Viewers per session | 4; bounded queue each; slow viewers dropped; each new viewer starts at a stream header | B18 |
| Wait for another sync-module job | up to 45 s | ha-blink-plus |
| First video | 30 s, else failed | B20 |
| Stall | 25 s without data | B20 |
| Keepalive / stats | 10 s / 1 s | B21 |
| Linger after the last viewer | 8 s | B23, C33 |
| Cap | 5 minutes, then 60 s rest | B24 |
| "Continue" | Shown at the cap warning; yes = request an extended session | section 3.3 |
| After a failure | No automatic retry; 120 s cooldown | B25 |
| Opens per hour | 40 per camera | B26 |
| Teardown | STOP frame, 0.3 s, close, mark the command done | B22 |

**Relay pipelines.** The upstream session yields resynchronised MPEG-TS (H.264 1080p + AAC 16 kHz).

- *Display rendition*, one FFmpeg process per display session, two outputs:
  - video: frame-rate cap, scale and pad into 1120x800, rotate, JPEG quality from the request,
    standard Huffman tables, written as a JPEG stream that the hub splits on markers into frames;
  - audio: mono 16 kHz signed 16-bit PCM, cut into 20 ms frames.
  The hub keeps only the newest unsent frame (C5).
- *Browser rendition*: the MPEG-TS is normalised (video copied, audio re-encoded to AAC, stream
  headers repeated) and pushed into go2rtc, which serves it to browsers as fragmented MP4 over a
  WebSocket. The hub proxies that WebSocket after its own login check; go2rtc is never exposed (C36).
  WebRTC is not used because its media cannot pass through Pangolin's HTTP proxy (C40).
  Simpler alternative if go2rtc adds more trouble than it saves: FFmpeg producing fragmented MP4
  straight to the browser's media source.

Exact FFmpeg arguments are fixed in M3 against real streams; the argument sets used by
madmachinations (normaliser) and Olivex24 (low-delay MJPEG) are the starting points and are quoted in
the code study's sources.

### 5.7 Talk

- One ingest for both clients: 16 kHz mono PCM frames over a WebSocket; one talker per camera at a
  time, granted by the hub.
- The browser captures with an AudioWorklet at the native rate, resamples, and sends 16-bit PCM;
  an empty message ends the stream (C39, C41, C42).
- The last hop is the unproven part: encode AAC-LC in ADTS frames and send them on the live session
  as in blinkpy PR #1303 (code study 3.4). **Spike H2 decides whether M5 delivers talk at all.** If
  H2 fails, the hub reports `caps.talk = false` and both UIs hide the control.
- **Status 2026-11-22:** the browser half and the hub half are implemented, the uplink
  experimentally (`hub/blink_hub/talk.py`, `webapp/src/components/TalkControl.tsx`), pending Kent's
  first try, which is spike H2 in practice. Differences from the plan above: muting is a text
  message `{"t":"mic","on":false}` rather than an empty frame; the microphone starts muted and
  nothing goes to Blink before the user unmutes it; when the camera sends no audio-config answer
  within 5 s the hub logs it and sends audio anyway; every step logs a `talk:` line. The display
  has no microphone path yet.
- **Status 2026-11-28:** the first try at the doorbell was silent, though the official app's talk
  plays through it. Projects that have been heard at Blink cameras (no doorbell yet) turn off FFmpeg's
  PNS and restart the audio sequence at 0 each press. The hub now has named uplink variants
  (`BLINK_HUB_TALK_VARIANT`, or an admin's per-unmute pick) and logs every relay control message
  during talk: [talk_uplink_research_v01.md](talk_uplink_research_v01.md).

### 5.8 Push events

Optional and off by default (NFR-PRIV-03). Kent's answer to Q7 is "maybe", so nothing in M1-M3
depends on push, and spike H4 (which has to register the hub with Blink to test anything) is not run
until he agrees. When enabled, the `push` module follows madmachinations'
flow (code study 3.5), classifies `button_press` as a doorbell press and the motion types as motion,
rejects events older than 120 s, and remembers the last 1000 ids (B31). Motion state clears 15 s
after the last push (B32). Events feed the same bus as clip-derived events, so the UIs do not care
which source fired first.

### 5.9 Zones and detection

Zone and settings shapes are in the code study, section 4.4. Per clip:

1. Decode at 5 fps, grayscale, resize to 180 px high.
2. Contrast stretch (4th to 96th percentile), blur.
3. Background: seeded from the camera's reference still (the last quiet frame seen), because a
   motion clip begins with the motion already in view (C20); then a running average.
4. Absolute difference, threshold 30, one dilation (C16).
5. For each zone: score = changed fraction of that zone's pixels only (C17); "ignore" zones are
   masked out first.
6. A frame where more than 0.8 of the picture changed is a lighting change: skip it and the next 5
   (C18). A zone score above the maximum-area fraction is vetoed (C19).
7. A zone is "in motion" after `enter_frames` consecutive frames over its threshold and leaves after
   `exit_frames` under it (C15); events shorter than the minimum are dropped and close ones merged
   (C21).
8. Store per-zone peak and frame counts on the event, plus any suppression reason.

### 5.10 Alerts

- Rule evaluation on every event: cameras, required zones (empty = whole picture), schedule, armed
  state, severity (C23).
- Send on a new event or an upgrade only (C24); per-camera cooldown 120 s (C25); snooze per camera
  until a time (C26).
- Payload: title, time, zones, link to the event, the best still attached; the clip is linked, not
  attached (C27, C28).
- Apprise targets are named in the config and their addresses kept in the secrets file. Sends run
  off the request path, with `overflow=split` and retry with back-off.
- System alerts come from the same engine with fixed rules (FR-ALERT-06).
- The link in an alert is `webapp.public_url` plus the event's path. `public_url` is the Pangolin
  address from requirements Q4, so opening a link from Slack goes through Pangolin's sign-in.

**Slack, the first service (requirements Q5).** Adding or changing a service is a new Apprise
address in the secrets file and a name in `alert_targets`; no code changes.

- Use a Slack app with a bot token, address form `slack://<bot token>/<channel name>` (Apprise adds
  the `#`). Apprise attaches
  files to Slack only in this mode. With an incoming-webhook address it logs "Slack Webhooks do not
  support attachments" and sends the text without the still (research findings section 12).
- The Slack app needs the `chat:write` and `files:write` permissions, and the bot has to be invited
  to the channel; Apprise does not join channels by itself.
- Slack switched off its old upload call (`files.upload`) on 2025-11-12. Apprise's current source
  uploads through the replacement (`files.getUploadURLExternal`, then
  `files.completeUploadExternal`). This was read from a partly summarised copy of the plugin, so the
  first M4 test is one alert with a still arriving in the channel, using the pinned Apprise version.

### 5.11 Authentication

**Web listener.**

1. Check the peer address against `trusted_proxies` **before reading any header** (C34). Not in the
   list → 401.
2. Read `Remote-User`, `Remote-Email`, `Remote-Name`, `Remote-Role`. No `Remote-User` (and no
   `Remote-Email`) → 401.
3. Map the role through a fixed-order table (`admin` first); unknown or missing role → the
   configured default, which is **deny** (C35).
4. A break-glass local admin, enabled only by an environment variable, exists for first setup.

Spike H5 checks whether Pangolin strips `Remote-*` headers sent by a client and how it formats
several roles; step 1 makes the hub safe either way.

**Device listener.** `X-Api-Key` compared in constant time against the device's key; requests
carrying any `Remote-*` header are rejected; no web routes are served here.

### 5.12 Configuration

- `config/config.json` on the share is the document; the hub's Pydantic models are the schema
  (exported to `contract/config.schema.json`).
- ETag = hash of the canonical JSON. Every save writes `config/history/config-NNNNNN.json`.
- A file watcher validates hand edits; an invalid one is rejected with an event and the last good
  version stays in force.
- Secrets live in `/data/secrets.json` and are referenced by name.
- `GET /device/config` returns the `system` values a display needs plus its own `esp_devices` entry.
- Time zone: `system.timezone` is a zone name, `Australia/Brisbane` to start with (requirements
  Q10). The hub uses it for clip folder dates, schedules and alert times. The display has no zone
  database, so the hub also sends the matching POSIX rule in `/device/config` (`AEST-10` for
  Brisbane, which has no daylight saving) and the display's clock, sleep schedule and cleanup window
  use that.

Skeleton, with Kent's starting values (four cameras; the camera names are placeholders until Blink
reports the real ones):

```json
{
  "version": 1,
  "system": {
    "timezone": "Australia/Brisbane",
    "share_network_path": "<network path of the share, requirements Q3>",
    "cameras": [
      {"id": "front", "name": "Front", "blink_name": "Front", "order": 1, "visible": true},
      {"id": "back", "name": "Back", "blink_name": "Back", "order": 2, "visible": true},
      {"id": "side", "name": "Side", "blink_name": "Side", "order": 3, "visible": true},
      {"id": "door", "name": "Doorbell", "blink_name": "Doorbell", "order": 4, "visible": true}
    ],
    "snapshots": {"default_interval_min": 0, "min_interval_min": 15, "on_request_min_gap_s": 60},
    "live": {"cap_s": 300, "rest_s": 60, "opens_per_hour": 40, "linger_s": 8},
    "detection": {},
    "zones": [],
    "alert_rules": [],
    "alert_targets": [{"name": "slack", "secret": "apprise_slack"}],
    "retention": {"alert_days": 30, "detection_days": 10, "share_cap_gb": 200},
    "card": {"keep_days": 30, "min_free_pct": 20, "warn_free_gb": 4, "cleanup_window": "03:00-04:00"},
    "push_events": false
  },
  "esp_devices": {
    "display-1": {
      "name": "Hall display", "summary_cameras": ["front", "back", "side", "door"],
      "live": {"fit": "contain", "fps_max": 15, "quality": 60, "auto_open_doorbell": false},
      "screen": {"sleep": "23:00-06:30", "wake_on_motion": false}
    }
  },
  "webapp": {
    "public_url": "https://<web host name, requirements Q4>",
    "roles": {"admin": "admin", "viewer": "viewer"}, "default_role": "none",
    "trusted_proxies": ["172.20.0.5/32"]
  }
}
```

### 5.13 Retention on the share

Hourly sweep (C30): delete by age per severity; then, if the library exceeds 95 % of its cap, delete
the oldest down to 90 %, keeping pinned events and the last 24 hours (C31). Stills and thumbnails
follow their event.

## 6. Web app

| Aspect | Choice |
|---|---|
| Stack | React + TypeScript + Vite, served by the hub as static files |
| Pages | Dashboard, Events, Live, Zones, Alerts, Settings, System |
| Live player | Media-source playback of the go2rtc stream through the hub's proxied WebSocket; a plain JPEG stream as fallback |
| Zone editor | `react-konva` over the camera's latest still: click to add points, click the first point to close, drag to move, right-click to delete (C37) |
| Config editor | JSON-Schema forms generated from the hub's schema (C38) |
| Talk | AudioWorklet microphone capture to the talk WebSocket; needs HTTPS, which Pangolin provides |
| Events | One WebSocket for live updates |

## 7. Spikes

Each spike is a small throwaway program under `spikes/` with a short report in `docs/`.

### 7.1 Display

| Spike | Build | Measure | Pass | If it fails |
|---|---|---|---|---|
| **S1** socket, cable, SD | LDO channel 4, raw SD init, esp_tinyusb MSC with the safe flags, wrapper trace; plug each socket into a PC | Which socket enumerates at high speed; continuity of the power-open cable; SD at 20 and 40 MHz; 10 GB write-verify on a scratch card; Windows eject; `tud_disconnect` / `tud_connect`; Wi-Fi throughput during SD writes; both init orders of SD and Wi-Fi | High-speed socket found; zero verify errors; no esp_hosted errors in 1 h mixed load | Async I/O off; esp_tinyusb 2.4.0; SD at 20 MHz; card in SPI mode |
| **S2** SM2 acceptance | S1 firmware with USB debug logging and an SD trace ring | Enumeration; what the Blink app formats (partition scheme, filesystem, cluster size, skeleton); writes per clip and the delay to final metadata; whether `.tmp` then rename holds; idle polling; clip read-back; reaction to a 10 s soft disconnect, a 3 s reboot, "medium not present" and Safe Eject; codec of the clips (`ffprobe`) | The SM2 formats and records; 24 h with 20+ clips all valid on a PC; recording resumes within 60 s of a soft disconnect with no user action | Descriptor changes; SanDisk identity; full speed; raw TinyUSB with a media-changed signal. If the SM2 refuses the P4 outright, stop and decide with Kent (Pi Zero fallback) |
| **S3** read-only exFAT while attached | fatfs override, read-only driver, scan and validate, upload to a stub | Mount success; listing against a PC's view; internal-error count; time from last write to "validated"; device write opcodes (must be zero); CRC of 50 uploads | Every clip detected within 60 s of completion; zero corrupt uploads; zero device writes; SM2 unaffected | Purpose-built exFAT reader; else periodic soft eject (120 s idle, 30 min apart) |
| **S4** JPEG into the rotated panel | A PC script sending rotated 800x1120 JPEGs at quality 50/60/70 and 10-25 fps; an LVGL strip with a running animation; in-place decode | Decode time; frame rate and 95th-percentile frame interval; latency (timestamp in the picture, photographed); tearing; decoder timeouts over 2 h; minimum internal RAM; frame rate while a PC writes to the card over USB | ≥ 12 fps at quality 60; 95th-percentile interval < 150 ms; added latency < 250 ms; zero hangs; ≥ 80 KB internal RAM free | Lower quality; the buffer-flip variant; decode to a buffer and blit; stills only |
| **S5** echo reference | 16 kHz stereo both ways; play speech; capture 5 s; analyse offline; then `esp_aec` | Correlation of the right channel with the played signal; levels; echo reduction; CPU; internal RAM and image size | Correlation > 0.9; ≥ 15 dB echo reduction; ≥ 60 KB internal RAM free with video running | A software reference with a fixed delay; stay with hold-to-talk |

Order: S1 → S2 → S3. S4 and S5 can run in parallel from the start.

### 7.2 Hub

| Spike | Build | Pass | If it fails |
|---|---|---|---|
| **H1** Blink client | Both candidate clients: sign in, home screen, snapshot, live view to a file, on an Outdoor 4, an Outdoor 3rd gen and the doorbell | A playable MPEG-TS from each camera type; status fields present; choose the client | Carry more patches; a browser-like HTTP client for sign-in; in the worst case no live view (clip path unaffected) |
| **H2** talk | Send test audio as in blinkpy PR #1303 on the doorbell and one camera | Speech heard at the device | Capture the official app's traffic; if still no, talk is dropped and the UIs hide it |
| **H3** storage calls | Call Blink's storage status, eject and mount with a real USB stick, then with the display | Status reflects reality; the SM2 follows eject and mount | Uncoordinated soft eject (the design's default) |
| **H4** push (only after Kent agrees, Q7) | Register and listen for a week | Doorbell press and motion events within seconds, including Outdoor 4; the phone app's notifications unaffected | Clip-derived events only |
| **H5** Pangolin | Send requests with forged `Remote-*` headers through and around Pangolin | Behaviour documented; hub rejects what it should | The address allow-list already covers it |

H1 should start alongside S1: it decides whether M3 and M5 are reachable.

## 8. Milestones

| Milestone | Scope | Gate |
|---|---|---|
| **M1 Clip pump** | SD, USB, scan, upload, hub ingest, stills from clips, status screen, event journal, provisioning, firmware update, manual cleanup | 7 days: every clip archived, no "USB removed" alert, no display reset |
| **M2 Summary + hub** | Blink session, status, snapshots; summary screen; options; `config.json`; web app v1 (dashboard, events, settings, system) behind Pangolin | Browse clips and change settings from both UIs |
| **M3 Live view** | Display video and sound; browser live view | Video within 10 s typically; ≥ 12 fps |
| **M4 Zones + alerts** | Zone editor, detection, Apprise, system alerts, push events if H4 passed | An alert with a still arrives only for motion inside a zone |
| **M5 Talk** | Hold-to-talk on display and web, only if H2 passed; full duplex only if S5 passed | Intelligible at the camera |
| **M6 Lifecycle** | Scheduled cleanup (coordinated if H3 passed), config editing on the display, share retention, hardening | 30 days unattended |

## 9. Risk register

| # | Risk | Likelihood | Impact | Retired or reduced by |
|---|---|---|---|---|
| 1 | The SM2 rejects the P4 as a drive, or needs a tap in the app after every reconnect (reboot, update, cleanup) | Medium | Project-defining | S2; fallbacks listed there |
| 2 | Reads of the live exFAT volume return torn or late metadata | Medium | High | S3; hub `ffprobe` with resend |
| 3 | Blink changes its API again and login or live view breaks | High over a year | Medium (clip path survives) | One Blink interface; pinned client; "needs login" state |
| 4 | Live view does not work for these cameras on this account | Low-medium | High for M3 | H1 |
| 5 | Talk cannot be made to work | High | Low (declared "Could") | H2; hidden control |
| 6 | SD and Wi-Fi contention, or the coupled teardown, on the shared controller | Medium | Medium | S1, S4; SPI-mode fallback |
| 7 | The SD card does not work on this board | Low-medium | High | S1 bring-up steps |
| 8 | esp_tinyusb 3.0.1 is a week old; the format trap | Medium | High | Safe flags with a boot assert; S1 integrity test; exact pin |
| 9 | Internal RAM with echo cancellation; a lost DMA interrupt hitting the JPEG decoder | Medium | Medium | S5 and S4 soak; bounded timeouts; hold-to-talk baseline |
| 10 | Power loss or a crash corrupts the SM2's volume | Low | Medium | USB-first boot; endurance card; optional LiPo; cleanup journal |
| 11 | Account throttling or a two-factor lockout | Low with the rules | High | No automatic login; rate caps; serialised commands |
| 12 | Battery drain from snapshots and live view | Medium | Medium | Snapshots off by default; caps; cached images |
| 13 | Plain HTTP on the LAN exposes clips, audio and the device key | Accepted | Medium | NFR-SEC-01; device listener never routed outside |
| 14 | Tearing in live view | Medium | Low | S4 verdict; flip upgrade |
| 15 | The fatfs override drifts from IDF | Low | Low | IDF pinned at 5.5.5; one-line change recorded in `patches/README.md` |
| 16 | Licensing: exFAT patents and the GPL touch driver | Certain | Low for a personal build | Source-only for 10.1" binaries; recorded in `docs/licensing.md` |
| 17 | Blink retires the SM2 or changes its local-storage policy | Low before 2030 | Project-defining | None; updates are promised until 2030-12-31 |

## 10. Licensing notes

- Own code: MIT. Copied bedside_clock files keep their headers plus a provenance line.
- The fatfs copy is marked "LOCAL PATCH" per `docs/licensing.md`; enabling exFAT is a deliberate
  choice that IDF leaves to the integrator. Record the patent consideration there before publishing.
- MIT and Apache-2.0 references may be adapted with attribution (Apache: keep NOTICE, mark changes).
- GPL (CPAP uploader), AGPL (blink-liveview-middleware), noncommercial (Dash-USB) and unlicensed
  (watchman) code is read, never copied.
- FFmpeg and go2rtc are used as separate programs in the container, not linked.
- esp-sr carries Espressif's field-of-use clause; it is only pulled in if M5 reaches echo
  cancellation.

## 11. Versions to pin

| Component | Version | Licence |
|---|---|---|
| ESP-IDF | 5.5.5 | Apache-2.0 |
| espressif/esp_tinyusb | ==3.0.1 (fallback 2.4.0) | Apache-2.0 |
| espressif/esp_hosted | 2.12.12 (repo copy) | Apache-2.0 |
| lvgl/lvgl | 9.5.0 | MIT |
| espressif/esp_lvgl_port | 2.9.0 (repo's patched copy) | Apache-2.0 |
| espressif/esp_codec_dev | 1.5.11 (repo's patched copy) | Apache-2.0 |
| IDF fatfs | v5.5.5 copy, exFAT on | BSD-style |
| blinkpy | 0.25.9 + patches, or madmachinations `ef2a7fd` | MIT |
| Apprise | 2.2.0 | BSD-2-Clause |
| go2rtc | current release at M3 | MIT |
| Pangolin | ≥ 1.22.0 | per upstream |
