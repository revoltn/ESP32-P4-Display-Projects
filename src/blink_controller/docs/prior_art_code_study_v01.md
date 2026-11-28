# Blink Controller: prior-art code study (v01)

Date: 2026-11-20. Companion to [requirements_v01.md](requirements_v01.md),
[technical_approach_v01.md](technical_approach_v01.md) and
[research_findings_v01.md](research_findings_v01.md).

Other people have solved large parts of this project. This file records what their **code** does:
the libraries they use, the rules and constants they settled on, and the mistakes they hit, so that
our defaults come from experience and not from guesses. About 30 projects were read at source level
in three groups:

- **A. USB-drive offload**: a device pretends to be a drive for some host and gets the files off.
- **B. Blink cloud clients**: login, status, snapshots, live view, push events, talk.
- **C. Viewers, zones, alerts and thin clients**: camera software, and ESP32 display and intercom
  firmware.

## How to read this file

| Tag | Meaning |
|---|---|
| **[CODE]** | Read in a source file (including source comments) |
| **[README]** | README, docs or a config template only |
| **[ISSUE]** | Issue thread, pull-request discussion or forum post |
| **[OURS]** | Our recommendation; no source behind it |

Most files were read through a web fetcher that returns extracts, so check any constant against the
linked file before hard-coding it. Thirteen projects are now on disk under `reference/` at pinned
commits (section 1), which makes that check a local file read. Items marked ✔ were re-read in the
local copy on 2026-11-20.

Verdicts: **Adopt** (use as is), **Adapt** (use the idea, change the value or mechanism),
**Avoid** (a mistake to design against).

## 1. Where the code is

Local copies follow the rules in [reference/README.md](../../../reference/README.md): only the
pointer README is tracked; `upstream/` is gitignored.

| Local path | Upstream | Commit | Licence | May we copy code into `src/`? |
|---|---|---|---|---|
| `reference/blinkpy/` | [fronzbot/blinkpy](https://github.com/fronzbot/blinkpy) `dev` | `2687c91` | MIT | Yes, with attribution |
| `reference/madmachinations-blink/` | [madmachinations/blink](https://github.com/madmachinations/blink) | `ef2a7fd` | MIT | Yes, with attribution |
| `reference/ha-blink-plus/` | [akramercury/ha-blink-plus](https://github.com/akramercury/ha-blink-plus) | `bd46ebc` | Apache-2.0 | Yes, keep NOTICE and mark changes |
| `reference/homebridge-blink-new-api/` | [sealad886/homebridge-blink-cameras-new-api](https://github.com/sealad886/homebridge-blink-cameras-new-api) | `bda3322` | MIT | Yes, with attribution |
| `reference/blinkpi/` | [OVR92/BlinkPi](https://github.com/OVR92/BlinkPi) | `0e5d5e2` | MIT | Yes, with attribution |
| `reference/watchman/` | [renanfernandes/watchman](https://github.com/renanfernandes/watchman) | `bfc39b0` | **No licence file** (README: "historically declared MIT") | No. Read only |
| `reference/blinkpibridge/` | [dwilliams6683/blinkpibridge](https://github.com/dwilliams6683/blinkpibridge) | `1f6d5f9` | MIT | Yes, with attribution |
| `reference/teslausb/` | [marcone/teslausb](https://github.com/marcone/teslausb) `main-dev` | `fb4ed15` | MIT | Yes, with attribution |
| `reference/wifi-usb-drive/` | [devkriter/wifi-usb-drive](https://github.com/devkriter/wifi-usb-drive) | `d2812a2` | Apache-2.0 | Yes, keep NOTICE and mark changes |
| `reference/cpap-data-uploader/` | [RocketRunner/CPAP_data_uploader](https://github.com/RocketRunner/CPAP_data_uploader) | `ad3a157` | **GPL-3.0** | No. Read only |
| `reference/esphome-p4-mjpeg-video/` | [Olivex24/esphome-p4-mjpeg-video](https://github.com/Olivex24/esphome-p4-mjpeg-video) | `98e84b0` | MIT | Yes, with attribution |
| `reference/hometiles/` | [GalusPeres/HomeTiles](https://github.com/GalusPeres/HomeTiles) | `5882dfd` | MIT | Yes, with attribution |
| `reference/vidette/` | [baadev/vidette](https://github.com/baadev/vidette) `v0.2` | `e655e8d` | Apache-2.0 | Yes, keep NOTICE and mark changes |

Already in the repo: xiaozhi-esp32 (MIT) under
`devices/guition-jc4880p443c/vendor/package/1-Demo/idf_examples/ESP-IDF_5.5.4/xiaozhi-esp32-main/`,
and the vendor demos for the 10.1" board under `devices/guition-jc8012p4a1c/vendor/package/1-Demo/`.

Read online only, not downloaded: Frigate (MIT), DVR-Scan (BSD-2), Viseron (MIT), go2rtc (MIT),
Apprise (BSD-2), esp-webrtc-solution (licence not confirmed), amattu2/blink-liveview-middleware
(**AGPL-3.0**, ideas only), Sentry-Six/Dash-USB (**PolyForm Noncommercial**, ideas only).

---

## 2. Group A: USB-drive offload

### 2.1 Projects

**OVR92/BlinkPi** (Pi Zero 2 W, Python, MIT, 87 stars, active Sep 2026). The closest project to
ours: a Pi pretends to be the Sync Module 2's USB drive.

- What it knows about the Sync Module's disk ✔ (`reference/blinkpi/upstream/src/blink_usb_bridge/sm2.py`):
  - "SM2 writes an MBR partition table, then a single exFAT partition starting at sector 32"; the
    code now reads the start sector from MBR entry 1 and falls back to sector 32.
  - "SM2 records to .tmp/<id>.mp4, finalizes the MP4 container, then renames into the final date
    folder. So any file in YY-MM/YY-MM-DD/ is guaranteed complete."
  - "Times in the path and filename are UTC."
  - Camera names have spaces removed by Blink and can contain underscores.
  - "do NOT mkfs the backing image as part of any maintenance flow — only delete the contents and
    leave the SM2's filesystem skeleton intact."
- Parser ✔: `^(\d{2})-(\d{2})-(\d{2})_(.+)_(\d+)\.mp4$` (case-insensitive); the path must be exactly
  `blink/YY-MM/YY-MM-DD/<file>`; skips `.tmp` and `blink_backup`; sanitises camera names with
  `[^A-Za-z0-9._-]` → `_`.
- Sync pass every 30 s [CODE]: flush and drop the Linux page cache, loop-mount the image
  **read-only while the Sync Module stays attached**, list `*.mp4`, require size ≥ 65 536 bytes and
  size + mtime unchanged across 0.5 s, run `ffprobe` (duration > 0, 10 s timeout), make a thumbnail,
  push to SMB or rclone.
- De-duplication [CODE]: key `relpath|size|mtime_ns` per destination in a JSON file, saved only at
  the end of a successful pass.
- Nightly wipe at 03:00 [CODE]: stop the gadget, wait 5 s, mount read-write, delete whole day or
  month folders older than the retention cutoff (computed in UTC), keep `blink/`, `blink/.tmp/` and
  `blink_backup/`, restart the gadget.
- Gadget [CODE]: `g_mass_storage stall=0 removable=1 ro=0`; unit comment: "stall=0 prevents the
  gadget from advertising stall, which the SM2 mishandles." The 4 GB image is left unformatted and
  the Sync Module formats it after the app prompt.
- Issues [ISSUE]: with a subscription only `blink_backup/` is written once a day (#1); reading the
  live image occasionally returns an I/O error (#1); inotify cannot see the module's writes (#2).
- Cloud dependency ✔ (`Blink Cloud Dependency Findings.md`): cameras will not record without a live
  cloud session, even to the local drive.

**dwilliams6683/blinkpibridge** (Pi Zero W, bash, MIT, last commit Jul 2025).

- Rotates three 4 GB backing images hourly [CODE]: wait until the image size is equal 3 times at
  10 s intervals, unbind the gadget, `sleep 5` "to allow … Sync Module to notice USB Device is not
  present", bind the next image, then mount the offline image and ship its clips by `tar | ssh`.
- Renames clips using the file's local mtime "instead of the UTC time that the Sync Module uses".
- Cleanup is `find … -delete; find blink -type d -empty -delete`, which can remove `blink/` itself.
- README: "Keep Clip Length shorter than WAIT_TIME"; `stall=1` "can cause the backing file to
  corrupt or the update script to hang"; each image must be formatted once in the app.

**renanfernandes/watchman** (Pi Zero 2 W, Python + Flask, no licence file).

- Detects writes by polling the backing file's mtime every 5 s [CODE]. After a quiet period
  (120 s shipped, 60 s code default) and a minimum gap between cycles (1800 s shipped, 300 s code
  default) it unloads the gadget, mounts, **moves** every clip off the drive, and reloads.
- After each cycle it ignores writes for a cooldown "so Blink's post-reconnect filesystem activity
  doesn't trigger a new cycle".
- Gadget identity mimics a SanDisk Cruzer (`0781:5571`), "known to work with Blink Sync Module 2".
- Self-healing: three consecutive failures reload the USB controller driver.
- Because it moves clips, the Blink app loses its playback copies.

**marcone/teslausb** (Pi, bash, MIT, about 2.4k stars). The reference design for this pattern.

- `waitforidle` [CODE]: samples the gadget's written bytes once a second; first requires a write
  burst (> 500 kB/s), then more than 5 consecutive quiet seconds; gives up after 90 s.
- Takes copy-on-write snapshots of the live image, runs `fsck` on the snapshot only, and archives
  from the snapshot. The live image is touched only with the gadget disconnected.
- Free-space cleaning [CODE]: only when the archive server is reachable; oldest first; at most once
  per 300 s.
- Issue #966 [ISSUE]: the car raised a "bad USB device" warning when the gadget was disconnected
  during a write; adding `waitforidle` before the disconnect fixed it.
- Issue #1007 [ISSUE]: a car firmware update stamped files with dates in 2107, and 32-bit tools then
  failed to archive them.

**devkriter/wifi-usb-drive** (ESP32-S3, ESP-IDF 5.5, esp_tinyusb, Apache-2.0). The closest
ESP-IDF code to ours.

- An ownership state machine `NO_CARD / USB / PENDING / APP` under one mutex [CODE]. TinyUSB's
  completion callbacks record the time of the last host read or write.
- To borrow the card it waits until the host has been idle for 1.5 s, fails with HTTP 503 after
  15 s unless forced, and gives the card back 5 s after its last use.
- The driver is installed with `auto_mount_off=1` and no format flags; "format required" is logged
  and never acted on.
- Measurements on Windows [README]: a soft media change was noticed after 19-23 s, a forced
  re-enumeration after about 15 s; an ejected drive is never re-probed; a 25-minute soak of 15
  cycles showed no corruption.

**RocketRunner/CPAP_data_uploader** (ESP32 on an SD-WIFI-PRO card inside a CPAP machine, GPL-3.0;
read only). The closest *microcontroller* analogue: one SD card shared between a host device and
Wi-Fi upload.

- Detects host activity by counting bus edges with a hardware counter [CODE].
- State machine `IDLE → LISTENING → ACQUIRING → UPLOADING → RELEASING → COOLDOWN` with defaults of
  62 s of silence before takeover, at most 5 minutes holding the card, 10 minutes cooldown. Their
  findings recommend 125 s, "2× therapy interval": **the silence threshold must exceed the host's
  natural write gap.**
- Upload state is a snapshot plus journal keyed on path hash + size; newest folders first.
- A heartbeat watchdog restarts the device if an upload stalls for 120 s.

**Espressif esp_tinyusb MSC** (Apache-2.0; what our build sits on) [CODE]:

- While the application owns the storage, the host gets "not ready, medium not present".
- No "medium may have changed" signal is raised when ownership returns to USB.
- A host eject switches ownership to the application unless `auto_mount_off` is set.
- **The application mount runs `f_mkfs` when the card has no readable filesystem, unless
  `do_not_format` is set.**
- Its companion example `usb_msc_wireless_disk` shares one FAT volume between the USB host and an
  HTTP server with no arbitration at all. Do not copy that.

Lighter references: TerrifiedBug/teslausb-go (same idle rule without the "burst first" step),
tiredboffin/sdwifi (1 s grace period after host activity), Sentry-Six/Dash-USB (ideas only: "the
newest clip per camera is held until its size matches the previous scan"; "unknown or read-only
mount state must never trigger destructive cleanup"), Adafruit's TinyUSB example (clear the
filesystem cache when the host flushes).

### 2.2 Business-logic catalogue

| # | Rule | Value | Source | Verdict for the ESP32-P4 |
|---|---|---|---|---|
| A1 | A clip in a dated folder is complete (recorded in `.tmp/`, then renamed) | — | BlinkPi `sm2.py` ✔ | **Adopt**, confirm in spike S2 |
| A2 | Never format; keep `blink/`, `blink/.tmp/`, `blink_backup/` | — | BlinkPi `sm2.py`, `wipe.py` | **Adopt** |
| A3 | Let the Sync Module format the drive | unformatted image | BlinkPi `install.sh` | **Adopt** |
| A4 | Find the partition from the MBR, never a fixed offset | sector 32 and byte 31744 both seen | BlinkPi, blinkpibridge | **Adopt** |
| A5 | Minimum clip size | 65 536 bytes | BlinkPi `config.py` | **Adopt** |
| A6 | Settle check | size + mtime equal across 0.5 s | BlinkPi | **Adapt**: equal in two scans 10 s apart with no host write between |
| A7 | Content check | `ffprobe` duration > 0 | BlinkPi | **Adapt**: MP4 box walk on the device, `ffprobe` on the hub |
| A8 | Drop caches before every scan, mount read-only | — | BlinkPi `sync.py` | **Adapt**: re-mount FatFs per scan behind a read-only driver |
| A9 | Read errors on the live volume are transient | skip and retry | BlinkPi issue #1 | **Adopt** |
| A10 | Filename pattern; camera may contain `_` | regex above | BlinkPi ✔ | **Adopt** (parsed on the hub) |
| A11 | Accept only the 4-part path | — | BlinkPi | **Adapt**: also accept `blink/YY-MM/<file>` from Blink's own docs |
| A12 | Times are UTC; localise at the destination | — | BlinkPi | **Adopt** |
| A13 | Rename clips by local file mtime | — | blinkpibridge | **Avoid** |
| A14 | Do not trust file timestamps | dates in 1980 and 2107 seen | teslausb #1007 | **Adopt**: order and identify by path |
| A15 | De-dup key | `relpath\|size\|mtime` | BlinkPi | **Adapt**: volume serial + path + size, saved per clip |
| A16 | Save upload state only at the end of a pass | — | BlinkPi | **Avoid**: a crash re-sends everything |
| A17 | Hold the newest clip until its size is stable twice | — | Dash-USB | **Adopt** (idea) |
| A18 | Move clips off the host's drive | — | watchman | **Avoid**: the Blink app loses playback |
| A19 | Write to a temp name, rename when complete | `.name.partial` | BlinkPi `destinations.py` | **Adopt** on the hub, plus a size and checksum check |
| A20 | Upload newest first | — | CPAP uploader | **Adopt**; check the time budget per file, not per folder |
| A21 | Host-idle test | burst, then > 5 quiet seconds at ≤ 500 kB/s, 90 s timeout | teslausb `waitforidle` | **Adopt** as the starting value, counting writes in our SD wrapper |
| A22 | Silence threshold must exceed the host's natural write gap | 62 s default, 125 s recommended there | CPAP uploader | **Adopt** the principle; measure the Sync Module in S2 |
| A23 | Wait for idle before any disconnect | — | teslausb #966 | **Adopt** |
| A24 | Stay detached long enough to be noticed | 5 s | blinkpibridge, BlinkPi | **Adopt**, measure |
| A25 | Ignore writes after reattach | 120 s shipped | watchman | **Adopt** |
| A26 | Minimum gap between disruptive cycles | 1800 s shipped | watchman | **Adopt** |
| A27 | Cap on how long the card is held | 5 min, then cooldown | CPAP uploader | **Adopt** |
| A28 | One lock around detach → work → attach | — | Dash-USB, teslausb | **Adopt** |
| A29 | Always reattach, even on error | BlinkPi has an early return that leaves the gadget stopped | BlinkPi `wipe.py` | **Adopt** the lesson |
| A30 | Disruptive step at a fixed quiet hour | 03:00 | BlinkPi | **Adopt**, configurable |
| A31 | Retention unit | whole day folders older than the cutoff, in UTC | BlinkPi | **Adapt**: only clips the hub confirms |
| A32 | Delete empty directories recursively | can remove `blink/` | blinkpibridge | **Avoid**: explicit allow-list |
| A33 | No destructive action on unknown state | — | Dash-USB | **Adopt** |
| A34 | Clean only when the archive is reachable | — | teslausb | **Adopt** |
| A35 | Free-space floor | Sync Module stops under 375 MB | Blink | **Adopt**: act far above it |
| A36 | USB flags | `removable=1 stall=0` | BlinkPi, blinkpibridge, watchman | **Adopt**; needs checking against esp_tinyusb in S2 |
| A37 | USB identity | `0781:5571` "known to work"; `1d6b:0104` also works | watchman, blinkpibridge | **Adapt**: try our own first, SanDisk as fallback |
| A38 | Expose the drive immediately at boot, no writes | — | watchman | **Adopt** |
| A39 | Run `fsck` and cleanup before connecting at boot | — | teslausb | **Avoid** on the device |
| A40 | Self-reset after repeated failures | 3 failures | watchman | **Adapt**: re-enumerate, then restart |
| A41 | Upload watchdog | 120 s heartbeat | CPAP uploader | **Adapt**: restart only when the Sync Module is idle |
| A42 | Network watchdog pings the internet | reboots on a WAN outage | watchman | **Avoid**: "healthy" means the hub is reachable |
| A43 | Health pushes: ingest done, ingest failed, USB reset, startup | — | watchman | **Adopt**, through the hub |
| A44 | Alert when `blink/` stays quiet | subscription mode or cloud outage | BlinkPi issue #1 | **Adopt** |

### 2.3 Failure modes others hit

| Symptom | Cause | What we do |
|---|---|---|
| App asks to format the drive | Module does not recognise the filesystem (reformatted image, skeleton deleted) | Never format; delete contents only; keep the skeleton |
| **Card wiped by firmware** | esp_tinyusb application mount on a card it cannot read | `do_not_format`, `auto_mount_off`, exFAT-capable FatFs, boot-time assert |
| Sync runs but no clips | Subscription or trial active: only `blink_backup/` daily | Alert when `blink/` is quiet; optional `blink_backup/` source |
| I/O error reading the live volume | Reading while the module writes | Treat as transient, retry next scan |
| Corrupt image or hung script | `stall=1` | No stalls on the commands the module uses |
| Wrong mount offset | Hardcoded partition offset | Parse the MBR |
| Drive left detached after cleanup | Error path skipped the reattach | Reattach in every exit path, watchdog on it |
| `blink/` deleted | Recursive empty-directory delete | Allow-list of deletable folders |
| Host raises "bad USB device" | Disconnect during a write | Wait for idle first |
| Clips never archived | Host stamped impossible file times | Use path-derived time only |
| Phantom cycle after reattach | Host housekeeping on attach | Ignore writes for 120 s |
| Host does not see device-side changes | Host caches the filesystem; soft media change is slow | Re-enumerate after cleanup; measure in S2 |
| Duplicate uploads after a crash | State saved at end of pass | Hub is the ledger; device cursor saved per folder |
| Truncated copy | Newest clip still growing | Dated-folder rule + two-scan stability + box check |
| Device stalls after long uploads | Heap pressure | Heartbeat watchdog; fixed buffers |
| Script silently stops after days | The Pi's own disk filled | Not applicable (no local staging); hub checks share space |

### 2.4 How hosts react when the medium changes

- A Linux gadget raises "not ready to ready transition" when the backing file changes, and "medium
  not present" on eject. Every Pi project therefore sends the Sync Module a media-changed signal on
  reattach. esp_tinyusb sends none. [CODE, kernel `storage_common.c`]
- If the host has issued "prevent medium removal", the Linux gadget refuses a file change. Whether
  the Sync Module issues it is unknown. [CODE]
- On the ESP32-S3, devkriter forces re-enumeration by pulsing the VBUS-valid signal for 50 ms. That
  is specific to the full-speed controller; on the P4's high-speed port plan on
  `tud_disconnect()` / `tud_connect()` and test it. [CODE] / [OURS]

---

## 3. Group B: Blink cloud clients

### 3.1 Projects

**fronzbot/blinkpy** (MIT, Python ≥ 3.10; aiohttp, aiofiles, python-dateutil, python-slugify,
sortedcontainers). The long-standing library. Files: `auth.py`, `api.py`, `blinkpy.py`,
`sync_module.py`, `camera.py`, `livestream.py` under `reference/blinkpy/upstream/blinkpy/`.

- Login is the iOS app's OAuth flow with PKCE; two-factor state lives only in process memory, so the
  process must stay up between requesting and entering the code. [CODE]
- In-session token refresh uses a different (legacy Android) client than start-up refresh. [CODE]
- `save()` writes the plaintext password; debug logs include tokens. [CODE]
- No retry and no 429 handling anywhere. [CODE]
- Throttles are per function and process-wide: one camera's snapshot delays every camera's. [CODE]
- `snap_picture` then `get_media` returns the **old** image, because the home screen is not re-read.
- Motion detection reads the cloud clip list, which needs a subscription. [CODE]
- With a Sync Module 2 and USB, every 30 s refresh requests a storage manifest and has each new clip
  uploaded to the cloud. [CODE]
- Live view: local TCP server feeding raw MPEG-TS; one slow reader stalls all; sends an empty token;
  no "Continue" handling; no reconnect. [CODE]
- Open pull requests that matter: #1309 (real token, about 15 lines), #1303 (talk; also a better
  MPEG-TS resync), #1310-#1312 (session info, protocol notes, extended sessions), #1342 (doorbell
  config), #1329 (sign-in 401, an issue).

**madmachinations/blink** "Blink Live" (MIT, Oct 2026, own client under
`reference/madmachinations-blink/upstream/custom_components/blink_live/blink_live_client/`).

- Login through Blink's hosted browser page; the user pastes the callback URL; the password is never
  stored. [CODE `auth.py`]
- HTTP retries only for GET, on 429/5xx, three tries, honouring `Retry-After`; **never replays a
  POST**. [CODE `client.py`]
- One lock per account for commands; one lock per sync module for storage operations. [CODE]
- Snapshot: request, wait for the command, re-read the home screen up to 6 times 2 s apart until the
  thumbnail reference changes, check the JPEG magic bytes. [CODE]
- Live view: pinned vendor certificate, waits for a START frame, 25 s stall timeout; up to 4 viewers
  per camera with bounded queues, slow viewers dropped. [CODE `immis.py`, `gateway.py`]
- **Push events** in-process ✔ (`push.py`): `category=media` + `event_type=button_press` is a
  doorbell press; `pir`, `cv_motion`, `cloud_motion`, `cam2sm_motion` are motion. Events older than
  120 s are rejected; the last 1000 ids are remembered.
- Clip identity includes `created_at` because "Clip numbers may be reused after storage
  replacement". [CODE `models.py`]

**akramercury/ha-blink-plus** (Apache-2.0; tested on the same device mix as Kent's).

- Timing constants ✔ (`reference/ha-blink-plus/upstream/custom_components/blink_plus/immis.py`):
  `FIRST_DATA_TIMEOUT = 30`, `PREEMPT_COOLDOWN = 10`, `REST_AFTER_LIMIT = 60`,
  `FAIL_COOLDOWN = 120`, `CLIENT_QUEUE_CHUNKS = 600`.
- One live view per network: starting a second camera pre-empts the first. [CODE]
- Token mode "auto": real token first, empty token as fallback, remembers which worked. [CODE]
- Teardown: send a STOP frame, wait 0.3 s, close, then mark the command done. [CODE]
- When Blink ends a session and viewers remain, it requests an extended session, up to a
  configurable cap (default 5 minutes), then rests 60 s. [CODE]
- "Never retry on our own: every retry is a new command to the sync module." [CODE comment]
- Reading the USB clip list in the background is **off by default** because it causes "system busy"
  in the app. Live view waits up to 45 s for an archive upload to finish. [CODE]

**Zaphkiel-Ivanovna/ha-blink-camera** (MIT): self-imposed caps of 40 session opens per hour, 5 s
between opens, back-off from 5 s to 300 s; a session that produces no video counts as a failure.
"Blink publishes no quota."

**sealad886/homebridge-blink-cameras-new-api** (MIT, very active): never replays POSTs; retries a
409 at 1, 2 and 4 s after re-reading state; at least 300 ms between commands; ships the decompiled
app's endpoint and model list ✔
(`reference/homebridge-blink-new-api/upstream/docs/api-contract/blink-59.2-29823413.json`; it
contains `local_storage/status|eject|format|mount` and the `usb_*` status fields).

Others: ioBroker.blink honours the two-factor rate limit and backs off 2 minutes on "system busy";
Blink.NET waits 3.5 s before storage calls because "their server returns empty response without
this delay"; the openHAB binding polls for motion with delays of tens of seconds to minutes.

### 3.2 Business-logic catalogue

| # | Rule | Value | Source | Verdict for the hub |
|---|---|---|---|---|
| B1 | Sign in on Blink's hosted page; user pastes the callback | PKCE, 15-minute window, password never stored | madmachinations | **Adopt** |
| B2 | Stable device identity | a UUID, persisted; a non-UUID is rejected with 406 | blinkpy | **Adopt** |
| B3 | Refresh before expiry, once, under a lock | when < 60 s remain; on 401 refresh once and retry | blinkpy, madmachinations | **Adopt** |
| B4 | Save tokens after every refresh | the refresh token rotates | blinkpy | **Adopt** |
| B5 | Never loop a full login | 24 h two-factor lockout seen | ioBroker forum | **Adopt**: a full login needs a human |
| B6 | Retry only idempotent calls | GET on 429/5xx, 3 tries, honour `Retry-After` | madmachinations | **Adopt** |
| B7 | Serialise commands | one lock per account, ≥ 300 ms apart | madmachinations, homebridge | **Adopt** |
| B8 | A 409 on arm/disarm | re-read state; success if already right; else 1/2/4 s | homebridge | **Adopt** |
| B9 | Command polling | 1 s steps, give up at 90-120 s | blinkpy, madmachinations | **Adopt**, 90 s cap |
| B10 | Status poll | home screen only, 60-300 s, back off on errors | several | **Adopt** |
| B11 | Nothing polled during a live view | — | ha-blink-plus | **Adopt** |
| B12 | Snapshot until the thumbnail reference changes | up to 6 re-reads, 2 s apart | madmachinations | **Adopt** |
| B13 | UI images always from cache | — | madmachinations | **Adopt** |
| B14 | Throttle wake-ups | 5 s, global, sleeps | blinkpy | **Adapt**: per camera, reject instead of sleeping |
| B15 | No background reads of the USB clip list | causes "system busy" | ha-blink-plus | **Adopt**; we do not need the list |
| B16 | Blink's default heavy refresh loop | every 30 s | blinkpy | **Avoid** |
| B17 | Live view only on demand | — | all | **Adopt** |
| B18 | Share one upstream session | ≤ 4 viewers, bounded queues, drop slow ones, start each at a stream header | madmachinations, ha-blink-plus | **Adopt** |
| B19 | One live view per sync module | pre-empt, wait 1 s, 10 s cooldown | ha-blink-plus ✔ | **Adopt** |
| B20 | Session start checks | START frame; 30 s to first video; 25 s stall | both | **Adopt** |
| B21 | Keepalive | every 10 s, stats every 1 s | blinkpy | **Adopt** |
| B22 | Teardown | STOP frame, 0.3 s, close, mark done | ha-blink-plus | **Adopt** |
| B23 | Linger after the last viewer | 0 to 20 s across projects | several | **Adopt** 5-10 s |
| B24 | Cap and rest | 5 min, then 60 s | ha-blink-plus ✔ | **Adopt** |
| B25 | No automatic retry; cooldown after failure | 120 s | ha-blink-plus ✔ | **Adopt** |
| B26 | Opens per hour | 40, self-chosen | ha-blink-camera | **Adopt** as default |
| B27 | Token | real first, empty fallback, remember | ha-blink-plus | **Adopt** |
| B28 | Camera serial for the relay | taken from the relay address | ha-blink-plus | **Adopt** |
| B29 | TLS to the relay | pinned vendor certificate | madmachinations | **Adopt** |
| B30 | MPEG-TS resync across frames | 188-byte packets, check the next sync byte | blinkpy PR #1303 | **Adopt** |
| B31 | Push freshness and de-dup | reject > 120 s old; remember 1000 ids | madmachinations ✔ | **Adopt** |
| B32 | Motion clears | 15 s after the last push | madmachinations | **Adopt** |
| B33 | Downstream clients must not reconnect in a loop | each reconnect wakes the camera | madmachinations README | **Adopt**: applies to the display firmware |
| B34 | Clip identity includes creation time | ids are reused after a format | madmachinations | **Adopt**: volume serial in our key |

### 3.3 Live-session state machine (from ha-blink-plus, hardened with the others)

```
IDLE --viewer connects--> cooldown active? --yes--> refuse, stay IDLE
  | no
  v
WAIT_SM      up to 45 s while another job holds the sync module
  v
CLAIM        another camera live on this sync module? pre-empt it, wait 1 s
  v
REQUEST      ask Blink for a live view ("liveview" first, "extended_liveview" on restarts)
  | error or no relay address --> FAILED
  v
CONNECT      TLS (pinned) -> auth header (real token; on hang-up retry once with an empty one)
  |          wait for START; first video within 30 s, else FAILED
  v
STREAMING    receive + resync MPEG-TS, fan out to <= 4 viewers, drop slow viewers
             keepalive every 10 s, stats every 1 s, poll the command at its interval
  |-- no viewers for the linger time (5-10 s) ----------> TEARDOWN -> IDLE
  |-- 25 s without data, or the relay closes -----------> TEARDOWN -> FAILED
  |-- Blink ends the session:
  |       viewers present, under the cap, user said Continue --> TEARDOWN -> REQUEST (extended)
  |       cap reached (5 min) --------------------------> TEARDOWN, 60 s rest -> IDLE
TEARDOWN     send STOP, wait 0.3 s, close, mark the command done
FAILED       no automatic retry; 120 s cooldown; counts toward 40 opens per hour
```

No project implements the app's "Continue?" prompt as such; ha-blink-plus's notes say the extended
request *is* the app's continue. If the official app is already viewing, Blink's reply may say a
session can be joined; no project handles that. [README] / [ISSUE]

### 3.4 Talk: what an implementation would send, and how weak the evidence is

From [blinkpy PR #1303](https://github.com/fronzbot/blinkpy/pull/1303) [CODE diff]:

1. Open a normal live session authenticated with the real token.
2. Send a session command with no payload whose sequence field is 3 (start audio); 4 stops it.
3. Wait for the 9-byte audio-config message from the camera.
4. Send audio frames of type 0x05, one ADTS AAC-LC frame each, with sequence numbers in a separate
   range starting at 100001.

Conflicts and gaps: the homebridge project's disabled scaffold sends a different payload and marks
it "not yet confirmed"; the meaning of the audio-config word is not decoded; the sample rate is
assumed from the downlink (16 kHz); **no one reports hearing audio at a camera.** Tooling exists to
capture the official app's traffic on a rooted Android phone (jakecrowley/blink-immis-proxy, not
read, no licence) if the hub spike needs ground truth.

**Update 2026-11-28:** that last sentence is out of date. Teethree89/ha-blink-live-view-proxy,
BlinkBridge and zperkd/blink-plus have all been heard at Blink cameras (Mini, Wired Floodlight,
`catalina`, `xt2`; no doorbell). The fix that mattered was FFmpeg's `-aac_pns 0`, and they restart the
audio sequence at 0 for every press. PR #1303's framing was silent at our doorbell. See
[talk_uplink_research_v01.md](talk_uplink_research_v01.md).

### 3.5 Push registration flow (madmachinations, [CODE])

1. Create a Firebase installation with the Blink Android app's public project and app identifiers.
2. Android check-in with Google, repeated weekly.
3. Register for an FCM token; re-register daily.
4. Read the hub's Blink client id from the home-screen response headers.
5. Tell Blink: `POST /clients/{client_id}/update` with the token as `notification_key`.
6. Hold a connection to Google's push service with heartbeats; reconnect with back-off.
7. Acknowledge pushes that ask for a receipt.
8. Classify (section 3.1), reject stale events, de-duplicate.

### 3.6 Data the UI can show (no subscription needed unless noted)

| Entity | Fields |
|---|---|
| Camera | name, serial, firmware, product type, online status, motion enabled, battery state and voltage, signal bars for Wi-Fi and the sub-GHz link, temperature, thumbnail reference, last update |
| Doorbell | the same base fields; a separate config call gives Wi-Fi and sub-GHz signal in dBm and battery voltage |
| Sync module | name, serial, firmware, status, last heartbeat, Wi-Fi strength, local storage enabled / compatible / status |
| USB drive (app call, unused by any project) | `usb_state`, `usb_storage_used`, `usb_storage_full`, `storage_warning`, `usb_format_compatible` |
| System | armed, name, time zone |
| Camera settings (app calls, shapes only partly known) | clip length, retrigger time, sensitivity, Blink's own motion zones, night vision |

---

## 4. Group C: viewers, zones, alerts and thin clients

### 4.1 Projects

**Frigate** (MIT). The reference for zones, motion, review items and proxy login. [CODE]

- Zones: polygon points stored as relative 0-1 values rounded to 3 decimals; per-zone `inertia`
  (frames to enter), loitering time, object filters.
- Motion: grayscale, resize to height 100, contrast stretch from the 4th and 96th percentiles
  averaged over 50 frames, blur, running-average background (weight 0.01, 0.2 while calibrating),
  absolute difference, threshold 30, one dilation, contours with area > 10. If more than 0.8 of the
  frame changes it recalibrates ("lightning").
- Review items: two severities (alert, detection); an item can be upgraded, never downgraded;
  `required_zones`; thumbnails are a 16:9 crop 180 px high.
- Notifications: only for alerts; an update is sent only when severity, object count or zone count
  changes; global and per-camera cooldown (default 0); per-camera suspend until a time.
- Retention: 10 days by default, expiry sweep every 60 minutes.
- Proxy login: header map for user and role, role map, default role; a shared secret header.
- Web UI: zone editor on `konva` / `react-konva`; config forms from JSON Schema (`@rjsf`); talk uses
  a separate send-only connection so toggling the mic never reloads the video.

**DVR-Scan** (BSD 2-Clause). Motion detection on recorded clips inside polygon regions. [CODE]

- Score = **mean of the foreground mask over in-region pixels only**, so one threshold means the
  same thing for any zone size.
- Defaults: threshold 0.15, minimum event 0.1 s, 1.5 s before and 2.0 s after an event, events
  merged when the gap is shorter than the post-event time.
- A score is zeroed if the changed area exceeds a maximum fraction of the frame.
- The first frame is always treated as "no motion".

**Motion** (the motionEye engine) [README]: `lightswitch_percent` ignores frames where most of the
image changes and skips the next 5; a self-learning mask lowers sensitivity where motion repeats.

**ha-llmvision** (Apache-2.0) [CODE]: picks representative stills from a clip by extracting I-frames
only and keeping the first plus the frames least similar (lowest SSIM) to their predecessor.

**Viseron** (MIT) [CODE]: a maximum keepalive so an event cannot run forever.

**Vidette** (Apache-2.0, `reference/vidette/`) [README]: Python, FastAPI, SQLite, FFmpeg, OpenCV and
Apprise, the same stack planned for the hub. Retention prunes the oldest clips from 95 % of a size
cap down to 90 % and keeps labelled, alerted and last-24-hour clips. Its web UI was not read.

**Apprise** (BSD 2-Clause, 2.2.0) [CODE]: attachments are per plugin (Discord ≤ 25 MB and 10 files;
Telegram photo ≤ 10 MB, video ≤ 50 MB; email; Slack only with a bot token, webhooks drop them with a
warning); `overflow` modes upstream / truncate / split; a default gap of 5.5 s between requests per
service. apprise-api (MIT) is the same thing as a separate container.

**go2rtc** (MIT) [CODE / README]: producers start when a consumer attaches and stop **immediately**
when the last one leaves; MSE over WebSocket and MJPEG work through an HTTP proxy, WebRTC does not;
the browser microphone works only on the WebRTC path; localhost requests bypass its auth; an exec
back-channel must declare its codec and Opus was still failing for some users (issue #2084).

**Olivex24/esphome-p4-mjpeg-video** (MIT, `reference/esphome-p4-mjpeg-video/`). MJPEG on a P4 10.1"
panel. [CODE]

- Hardware JPEG decode (about 13 ms) and PPA scale + rotate (about 30 ms) straight into the DSI
  frame buffer: 16-27 fps at 1280x720. Through an LVGL image widget: about 6 fps.
- **JPEG width must be a multiple of 32**, or the picture shears; input capped at 256 KB.
- One frame buffer tears; two do not.
- Server side: a "latest frame only" slot and a 32 KB send buffer stopped latency from growing.
  ffmpeg with `-q:v 7` gave about 79 KB per 720p frame.
- Its intercom server keeps listen and talk as separate legs "so listening never blocks talking",
  allows one session per camera (a second gets HTTP 429) and caps a session at 300 s.

**GalusPeres/HomeTiles** (MIT, `reference/hometiles/`). LVGL home panel for P4 and S3. [CODE]

- Camera protocol where **the client acknowledges each chunk**, so the server can never run ahead.
- JPEG ≤ 256 KB, must start with `FFD8` and end with `FFD9`.
- Three frame buffers with states Free → Writing → Ready → Presenting → Displayed; a displayed
  buffer is never overwritten and older ready frames are dropped.
- The stream stops when DMA memory headroom stays low.

**xiaozhi-esp32** (MIT, local copy in the repo). The best duplex-audio-over-WebSocket example on
this board family. [CODE]

- Handshake: device hello with audio parameters; waits 10 s for the server hello; the channel is
  closed after 120 s with no incoming data.
- Audio: Opus 16 kHz mono in 60 ms frames; decode and send queues hold 2.4 s; playback and encode
  queues hold 2 frames; microphone read in 10 ms chunks.
- Echo cancellation needs a hardware reference channel. Its ES8311 codec class hard-codes "no
  reference", and no Guition board is in its device-AEC list, so **the JC8012P4A1 runs half
  duplex**: the microphone is gated while the speaker plays.
- Its board folder `main/boards/guition-jc8012p4a1/` confirms the audio pins we use.

**espressif/esp-webrtc-solution** demos [CODE]: a doorbell call state machine (none → ringing →
connecting → connected) that builds the media connection only after "accept"; the P4 video-call
demo sends MJPEG at 1024x600, 10 fps; **no echo cancellation is used**.

**Web patterns** [CODE / README]:

- Grafana's auth proxy checks the peer address against an allow-list **before reading any header**
  and ignores `X-Forwarded-For`.
- Frigate's `trusted_proxies` does not gate header trust, and with auth disabled a missing user
  header falls back to viewer. Both are things to avoid.
- Home Assistant's frontend captures the microphone with an AudioWorklet, converts to 16-bit PCM and
  sends it over a WebSocket; an empty message marks the end of the stream.
- Firefox throws when a microphone stream is connected to an audio context at a non-default rate, so
  capture at the native rate and resample. [ISSUE, bugzilla 1674892]

### 4.2 Business-logic catalogue

Part: **F** display firmware, **H** hub, **W** web app.

| # | Rule | Value | Source | Verdict | Part |
|---|---|---|---|---|---|
| C1 | Decode JPEG straight to the frame buffer | 16-27 fps vs about 6 through LVGL | Olivex24 | **Adopt** | F |
| C2 | JPEG width multiple of 32, height padded to 16 | — | Olivex24 | **Adopt** (800 x 1120 satisfies both) | F, H |
| C3 | Frame size cap and marker check | 256 KB, `FFD8` … `FFD9` | Olivex24, HomeTiles | **Adopt** | F |
| C4 | Never overwrite the displayed buffer; drop stale frames | 5-state buffers | HomeTiles | **Adopt** when we move to buffer flipping | F |
| C5 | Receiver-paced delivery | chunk ACKs, or latest-frame slot | HomeTiles, Olivex24 | **Adopt**: hub sends only while < 2 frames are unacknowledged | F, H |
| C6 | Stop video when DMA memory is low | — | HomeTiles | **Adopt** | F |
| C7 | Pause the stills grid during live video | — | Olivex24 | **Adopt** | F |
| C8 | Session handshake timeouts | 10 s hello, 120 s silence | xiaozhi | **Adopt** | F |
| C9 | Bounded audio queues | 2.4 s network side, 2 frames device side | xiaozhi | **Adapt** to 20 ms PCM frames | F |
| C10 | Half duplex when there is no echo reference | gate the mic while playing | xiaozhi | **Adopt** as the baseline | F |
| C11 | Listen and talk as separate legs | — | Olivex24, Frigate | **Adopt** | H, W |
| C12 | One live session per camera, hard cap | 429 for a second; 300 s | Olivex24 | **Adopt** | H |
| C13 | Build the media session only after accept | ring → accept | esp-webrtc | **Adopt** for doorbell presses | F, H, W |
| C14 | Polygons as relative points | 0-1, 3 decimals | Frigate | **Adopt**; reject values > 1 | H, W |
| C15 | Enter / exit hysteresis | 3 frames in | Frigate | **Adapt**: real enter and exit counts (Frigate's exit count does not work) | H |
| C16 | Motion pipeline | Frigate's steps and defaults | Frigate | **Adopt** | H |
| C17 | Per-zone score | changed fraction of zone pixels only | DVR-Scan | **Adopt** | H |
| C18 | Lighting change | > 0.8 of the frame changed; skip the next 5 frames | Frigate, Motion | **Adopt** | H |
| C19 | Maximum-area veto | score zeroed above a fraction | DVR-Scan | **Adopt** (infrared switch) | H |
| C20 | Warm-up | first frame is "no motion" | DVR-Scan, Frigate | **Adapt**: seed the background from a reference still, because our clips *start* with motion [OURS] | H |
| C21 | Minimum event and merge gap | 0.1 s; 2 s | DVR-Scan | **Adopt** | H |
| C22 | Representative stills | I-frames, first + least similar | ha-llmvision | **Adopt** | H |
| C23 | Two severities, upgrade only | alert / detection, `required_zones` | Frigate | **Adopt** | H, W |
| C24 | Notify on meaningful change only | new, or upgraded | Frigate | **Adopt** | H |
| C25 | Cooldown | per camera and global, default 0 | Frigate | **Adapt**: default 120 s per camera [OURS] | H |
| C26 | Snooze | per camera until a time | Frigate | **Adopt** | H, W, F |
| C27 | Alert payload | title, message, link, image | Frigate | **Adopt** | H |
| C28 | Attach the still, link the clip | size limits per service | Apprise plugins | **Adopt** | H |
| C29 | Thumbnails | 16:9, 180 px high | Frigate | **Adopt** | H, W |
| C30 | Retention | days per severity, hourly sweep | Frigate | **Adopt** | H |
| C31 | Disk cap | 95 % → 90 %, keep pinned and last 24 h | Vidette | **Adopt** | H |
| C32 | Never-ending event guard | maximum keepalive | Viseron | **Adopt** for live sessions | H |
| C33 | Linger before stopping a stream | go2rtc has none | go2rtc | **Adopt** a linger on the hub | H |
| C34 | Proxy login: peer address allow-list first | before reading headers | Grafana | **Adopt** | H |
| C35 | Role mapping | map, separator, default | Frigate | **Adapt**: fixed precedence, default deny | H |
| C36 | Unauthenticated internal port | Frigate 5000; go2rtc localhost | Frigate, go2rtc | **Avoid**: bind internal services to the container network only | H |
| C37 | Zone editor | click to add, click first point to close, drag, right-click to delete | Frigate | **Adopt** on `react-konva` | W |
| C38 | Config forms from schema | `@rjsf` | Frigate | **Adopt** | W |
| C39 | Browser mic to server | AudioWorklet → 16-bit PCM → WebSocket; empty message ends | Home Assistant | **Adopt** | W, H |
| C40 | Browser talk over WebRTC | cannot cross an HTTP proxy | go2rtc | **Avoid** behind Pangolin | W |
| C41 | Capture at native rate, resample | Firefox bug | bugzilla | **Adopt** | W |
| C42 | Set echo-cancellation flags explicitly on `getUserMedia` | Frigate relies on defaults | Frigate | **Adopt** | W |

### 4.3 Device protocol checklist

Video

- [ ] JPEG: baseline, 4:2:0, width a multiple of 32, height a multiple of 16, ≤ 256 KB, markers checked.
- [ ] Decoder created once and reused; bounded timeout; recreate on timeout.
- [ ] Write to the frame buffer, not through an LVGL image widget.
- [ ] Hub delivers the newest frame only; device acknowledges each frame.
- [ ] Stop cleanly when memory headroom or Wi-Fi quality drops.

Audio

- [ ] 16 kHz mono, small fixed frames, bounded jitter buffer, silence on underrun.
- [ ] Hold-to-talk with the speaker gated is the baseline.
- [ ] Listen and talk travel on separate legs on the hub.
- [ ] 10 s handshake timeout, close after prolonged silence, no reconnect loops.

### 4.4 Data shapes distilled from the above [OURS]

Zone:

```json
{
  "id": "driveway", "camera_id": "front", "name": "Driveway",
  "enabled": true, "kind": "include",
  "polygon": [[0.012, 0.540], [0.480, 0.512], [0.497, 0.998], [0.004, 0.996]],
  "drawn_on": {"still_id": "st_01J", "width": 1920, "height": 1080},
  "sensitivity": {"pixel_threshold": 30, "min_changed_fraction": 0.004,
                  "enter_frames": 3, "exit_frames": 3},
  "color": "#ff9900"
}
```

Alert rule:

```json
{
  "id": "night-driveway", "enabled": true,
  "cameras": ["front"], "required_zones": ["driveway"], "severity": "alert",
  "schedule": {"windows": [{"days": ["mon","tue","wed","thu","fri","sat","sun"],
                            "start": "22:00", "end": "06:30"}]},
  "cooldown_s": {"per_camera": 120, "global": 0},
  "notify_on": ["new", "severity_upgrade"],
  "targets_any_of": [["family"], ["oncall", "night"]],
  "attach": "best_still",
  "title": "{camera}: motion in {zones}",
  "link": "{base_url}/events/{event_id}",
  "snooze_until": null
}
```

Event record:

```json
{
  "id": "ev_01J", "camera_id": "front", "source": "clip",
  "start": "2026-11-20T21:14:03Z", "end": "2026-11-20T21:14:21Z",
  "clip": {"path": "clips/front/2026/11/20/front_2026-11-20_21-14-03.mp4",
           "bytes": 3456789, "duration_s": 18.4, "codec": "h264", "sha256": "…"},
  "stills": [{"id": "st_a", "t_s": 0.0, "role": "first"},
             {"id": "st_b", "t_s": 6.2, "role": "best"}],
  "analysis": {"algo": "absdiff-v1", "frames_scanned": 92,
               "zones": [{"zone_id": "driveway", "peak_fraction": 0.081, "frames_over": 11}],
               "suppressed": null},
  "severity": "alert",
  "notifications": [{"rule_id": "night-driveway", "sent_at": "…", "result": "ok"}],
  "reviewed_by": [], "retain_until": "2026-11-30", "pinned": false
}
```

Detection settings:

```json
{
  "frame_height": 180, "sample_fps": 5, "improve_contrast": true,
  "background": {"seed": "reference_still", "alpha": 0.01, "calibration_alpha": 0.2},
  "lighting": {"skip_fraction": 0.8, "skip_frames_after": 5},
  "max_area_fraction": 0.9, "min_event_frames": 2, "merge_gap_s": 2.0,
  "stills": {"max": 4, "method": "iframe_ssim", "target_width": 1280}
}
```

---

## 5. Library shortlist

| Part | Library | Licence | Role | Note |
|---|---|---|---|---|
| Firmware | espressif/esp_tinyusb 3.0.1 | Apache-2.0 | USB mass storage | Three traps: format-on-mount, auto-mount on eject, no media-changed signal |
| Firmware | ChaN FatFs (IDF copy, exFAT enabled) | BSD-style | Read the Sync Module's volume; delete in the cleanup window | IDF hardcodes exFAT off; project-local override |
| Firmware | IDF `esp_driver_jpeg`, `esp_lcd`, `esp_http_client` | Apache-2.0 | Decode, panel, uploads | In ESP-IDF 5.5 |
| Firmware | espressif/esp_websocket_client | Apache-2.0 | Events, video, audio channels | |
| Firmware | espressif/esp_codec_dev (repo's patched copy) | Apache-2.0 | ES8311 | |
| Firmware | espressif/esp-sr (`esp_aec` only) | Espressif MIT | Echo cancellation, later | Field-of-use clause; needs spike S5 |
| Firmware | lieff/minimp4 | CC0 | MP4 structure check | A 60-line box walker is probably enough |
| Firmware (fallback) | greiman/SdFat | MIT | exFAT reader | ESP-IDF support not confirmed |
| Hub | FastAPI + Pydantic, SQLite | MIT / public domain | API, config validation, event store | |
| Hub | blinkpy **or** madmachinations' client | MIT | Blink access | Chosen in spike H1 |
| Hub | FFmpeg / ffprobe | LGPL or GPL build | Clip check, stills, live transcode | Used as a separate program |
| Hub | OpenCV (headless) + NumPy | Apache-2.0 / BSD | Motion in zones | |
| Hub | Apprise | BSD-2 | Notifications | In-process |
| Hub | go2rtc | MIT | Browser live view | Sidecar, bound to the internal network |
| Web | React, `konva` / `react-konva`, `@rjsf` | MIT | UI, zone editor, config forms | As used by Frigate |

No embedded client was found for the tus resumable-upload protocol; the device uses a small
offset-based PUT of its own (see the API contract in the technical approach).

## 6. What we take from whom

| Need | Primary source | Why |
|---|---|---|
| The Sync Module's disk format, naming and "never format" rules | BlinkPi | Only project that documents them in code |
| Idle detection and safe-detach discipline | teslausb, CPAP uploader | Years of field use; a microcontroller analogue |
| ESP-IDF ownership switching and its pitfalls | devkriter/wifi-usb-drive, esp_tinyusb source | Same component, same IDF version |
| Blink login and command hygiene | madmachinations, homebridge | Newest, most defensive clients |
| Live-session rules | ha-blink-plus | Tested on Kent's device mix |
| Push events | madmachinations | Only in-process implementation |
| Direct-to-panel video on a P4 | Olivex24, HomeTiles, the vendor `usb_extend_screen` demo | Same chip, same panel class |
| Audio over WebSocket | xiaozhi-esp32 | Same board family, already in the repo |
| Zones, motion, alerts, proxy login, zone editor | Frigate, DVR-Scan | Mature and permissively licensed |
| Overall hub shape | Vidette | Same stack |
