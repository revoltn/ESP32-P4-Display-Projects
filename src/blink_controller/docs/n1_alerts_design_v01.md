# N1: alerts, detection, display banner and update over Wi-Fi (design v01)

How the first phase of [review_and_next_phase_v01.md](review_and_next_phase_v01.md) is built. N1 is cut
into three deliveries: **N1a** hub and web, **N1b** display and firmware update, **N1c** tuning.
N1a is safe to deploy before any flash: firmware 0.2.2-m3 already accepts `alert` messages.

Library names and options for Apprise, and the exact model URL, are from memory or copied from the
`vidette` reference and must be checked against the pinned versions when each part is written.

## 1. Hub

### 1.1 Data (new tables only)

`db.py` has no migrator and refuses a database with a higher schema number, so N1 adds tables with
`CREATE TABLE IF NOT EXISTS` and does **not** change `SCHEMA_VERSION`. The previous image still starts on
the same data folder.

```sql
CREATE TABLE IF NOT EXISTS event_labels (
  event_id TEXT NOT NULL, label TEXT NOT NULL,      -- person | vehicle | animal
  score REAL NOT NULL, frames INTEGER NOT NULL,
  PRIMARY KEY (event_id, label));
CREATE INDEX IF NOT EXISTS event_labels_label ON event_labels (label, event_id);

CREATE TABLE IF NOT EXISTS alerts (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  event_id TEXT NOT NULL, rule_id TEXT NOT NULL,    -- 'health:<code>' for system alerts
  camera_id TEXT, ts REAL NOT NULL, created_at REAL NOT NULL,
  fired INTEGER NOT NULL,                           -- 0 = matched but held back
  reason TEXT,                -- backlog | snoozed | cooldown | cooldown_global | rate_limit
  label TEXT, title TEXT NOT NULL, still_id TEXT,
  deliveries TEXT NOT NULL DEFAULT '[]',            -- [{target,state,attempts,error,at}]
  next_retry_at REAL,
  UNIQUE (event_id, rule_id));
CREATE INDEX IF NOT EXISTS alerts_cool ON alerts (rule_id, camera_id, ts DESC);

CREATE TABLE IF NOT EXISTS user_state (user TEXT PRIMARY KEY, read_before REAL NOT NULL DEFAULT 0);
CREATE TABLE IF NOT EXISTS snoozes (scope TEXT PRIMARY KEY, until REAL NOT NULL, by TEXT NOT NULL, at REAL NOT NULL);
-- scope: all | camera:<id> | rule:<id>
```

- **Labels** are a table so filters and counts use an index. The full analysis (boxes, scores per frame)
  goes to `events.data.analysis`, which `EventStore.to_api` already returns.
- **Alert records** are the `alerts` table, not `events.data.notifications`: retries rewrite delivery
  state, cooldown needs an indexed lookup, and the unique key makes re-runs harmless. `to_api` fills the
  existing `notifications` field from it, so the API shape does not change.
- **Unread per user:** `ts > read_before AND NOT EXISTS (reviewed_by contains the user)`. "Mark all
  reviewed" sets `read_before`. The nav badge counts unread events with `severity='alert'`.
- A matched alert rule sets `events.severity='alert'` even when the notification was held back
  (retention then keeps the clip 30 days). `retention.delete_event` also removes the event's label and
  alert rows.

### 1.2 Detection

- **Process:** one long-lived child (`detect_worker.py`, spawn context, pipe). The hub never imports
  OpenCV. A crash or a 30 s timeout kills and restarts the child and fails only that stage (the pipeline
  already isolates stages). One inference at a time, so the event loop never blocks.
- **Poison guard:** `analysis={"state":"running"}` is written before the call. A clip found in that state
  at start-up is skipped as `crashed`, never retried in a loop.
- **Queue:** newest clip first (today FIFO, `pipeline.py:145`), so a fresh person clip is not stuck behind
  a backlog after a card swap.
- **Sampling:** one ffmpeg run, `n = clamp(ceil(2 x duration), 6, 24)` frames at 640 px wide. Wall budget
  20 s; what was seen stands and `analysis.partial` is set.
- **Aggregation** (pure functions in `detect.py`):
  1. Keep detections scoring at least 0.2, at most 6 per frame.
  2. Drop a detection whose bottom-centre lies in an enabled `ignore` zone of the camera.
  3. A track present in 80 % of frames with box overlap of at least 0.85 is `static` (a parked car) and
     does not count. **A person is never judged static** (changed 2026-11-28 after the first label report:
     someone sitting or standing still through a clip, such as a visitor waiting at the door, must count).
  4. A label counts when at least 2 frames score 0.5 or more, or one frame scores 0.8 or more.
  5. Best frame = highest person score, then any label.
- **Best still:** the best frame is re-extracted at the normal still width and stored as role `best`; the
  thumbnail and, if this event held it, the camera's latest still are updated.
- **Message order:** stages append messages to an outbox that the pipeline publishes after the last
  stage: still, event update, alert. (Today the stills stage publishes at once.)
- **Model:** YOLOX-S (Apache-2.0) through OpenCV DNN on the CPU, as `vidette` does (about 0.1 s a frame).
  The spec (name, pinned URL, SHA-256, size) lives in `blink_hub/models.py`. A Docker build stage fetches
  it, verifies the hash and fails on mismatch; a `--selftest` build step proves OpenCV and the model load.
  Nothing downloads at run time. New dependencies: `opencv-python-headless` and `numpy`, pinned exactly.
  Ultralytics YOLO is not used (AGPL).
- **Missing model or OpenCV:** the stage records `analysis={"skipped":"no_model"}`, raises one
  `detector_unavailable` system event per start and shows it on the System page. **Rules that need labels
  do not fire** (fail closed); failing open would send about 340 notifications a day.

### 1.3 Rules (`alerts.py`, pure `evaluate(rule, facts)`)

Changes to the existing models in `config_models.py`:

| Model | Change |
|---|---|
| `AlertRuleCfg` | Add `name`, `labels` (person/vehicle/animal, empty = any movement), `kinds` (motion/doorbell, for push later), `in_app`, `external`, `body`. Default `title` becomes `"{what} at {camera}"`. Keep `snooze_until` and honour it. |
| templates | Fixed names substituted by regex: `{what} {label} {camera} {camera_id} {zones} {time} {date} {event_id} {base_url} {rule}`. Not `str.format` (attribute access). A validator rejects unknown names. |
| `SystemCfg` | Add `alerts` (`max_age_s` 600, `max_per_hour` 20). Validators: a rule's targets and required zones must exist. |
| `DetectionCfg` | Add `objects` (`enabled`, `min_score` 0.5, `strong_score` 0.8, `min_frames` 2, `max_frames` 24, `budget_s` 20, `ignore_static`). The pixel-motion fields are left alone. |
| `EspDeviceCfg` | Add `alerts` (`banner`, `banner_s` 20, `chime`, `chime_volume` 45, `quiet` "22:00-07:00", `cameras`). Reaches the display with no API change. |
| `DeviceScreenCfg.wake_on_motion` | Now means "wake on an alert". Waking on raw motion would light the screen hundreds of times a day. |
| `ZoneCfg`, `AlertTargetCfg`, `CooldownCfg`, `ScheduleCfg` | Unchanged. |

Evaluation order for each event and each enabled rule with severity `alert`:

1. **Match:** camera, kind, labels (no analysis = no match), required zones (a counted detection's
   bottom-centre inside an include polygon, ray casting), schedule at the event's local time (including
   windows past midnight), armed state (unknown passes).
2. Any match sets the event severity to `alert`.
3. **Idempotent:** an existing (event, rule) row ends processing. A re-run that newly matches is the
   `severity_upgrade` case.
4. **Held back**, first hit wins, stored with `fired=0`: `backlog` (event older than `max_age_s`),
   `snoozed` (rule `snooze_until` or a `snoozes` row), `cooldown` (per camera, by event time so
   out-of-order clips behave), `cooldown_global`, `rate_limit` (external sends only).
5. **Fire:** several rules on one event produce one display/web message and each target at most once.

The Alerts page offers a "Person at any camera" template with a 120 s camera cooldown and 45 s global
cooldown, a stand-in for grouped visits until N2.

### 1.4 Notifications (`notify.py`)

- Apprise in-process, one instance per target built at send time from the target's secret in
  `SecretsStore`. A missing secret gives `failed: secret_missing`, no retry (the `/secrets` listing already
  shows missing ones).
- Sends are serialised through one task (`asyncio.to_thread`, 30 s timeout), so the error text captured
  from Apprise belongs to one target. It is scrubbed of the secret before it is stored.
- Attachment: a 1280 px JPEG of the best still with the detection box drawn on a cache copy.
- Apprise persistent storage is set to a folder under the data volume or memory-only (the image runs
  as an unprivileged user with no home).
- Retries at +30 s, +2 min, +10 min, then `gave_up`; driven by `alerts.next_retry_at` from a 15 s loop.
  Retries older than 30 min are dropped after a restart.
- Flood cap: above `max_per_hour`, hold back and send one "alerts are rate-limited" notice.
- Web flow: store the secret (`PUT /secrets/alert_<name>`, exists), then patch the config to add the
  target. Service forms (Telegram, Slack bot token, Discord, ntfy, e-mail, raw address) build the address
  in the browser.

### 1.5 Messages and routes

`AlertMsg` gains optional short-keyed members. Old firmware fails a whole message on a member key of 24 or
more characters, so new hub-to-display keys stay short; unknown short keys are ignored.

```json
{"t":"alert","camera":"front","kind":"motion","ts":1795000000,"event":"ev_...",
 "label":"person","title":"Person at Front door","still":"st_...","etag":"3f2a...","rule":"people"}
```

`kind` stays required (the firmware rejects an alert without it). The hub renders `title` (at most 96
characters), so the firmware needs no templates. The message stays under about 600 bytes (the display's
receive buffer is 4096).

| Route | Purpose |
|---|---|
| web `GET /alerts`, `GET /alerts/state` | Alert list with reasons; unread count, snoozes, detector state, targets, rate |
| web `POST /alerts/snooze`, `DELETE /alerts/snooze/{scope}` | Snooze |
| web `POST /alerts/targets/{name}/test` (admin) | Send a sample alert |
| web `POST /alerts/rules/{id}/dry-run?hours=24` (N1c) | Replay stored analysis against a rule |
| web `GET /events` | New filters `label` and `unread` |
| device `GET /events/{event_id}/still?w&h&fit&rot&q` | The event's own still for the banner |
| both `GET /cameras` | New `last_alert {event, ts, label, title}` and `armed` |

The banner uses the event route, not the camera still route: that one serves the latest still, which may
already belong to a newer clip or a snapshot, and a 320x180 picture is about a quarter of a tile's bytes
on a weak Wi-Fi link. `EventUpdatedMsg.change` gains `"analysis"` (web only).

### 1.6 Health alerts (N1c)

System events already exist (display offline, Blink state, storage). New: map them to the same targets,
add "no clips for N hours" and "detector unavailable", with the same cooldown and cap. Rule id
`health:<code>`.

## 2. Web app

- `state/alerts.tsx` (on `useLive`): subscribes to `alert`, holds unread from `/alerts/state`, drives the
  toast (still, title, link to the event), the nav badge and the page title.
- Sound: WebAudio with the same two notes as the display, no asset. Browsers need one user gesture, so an
  "Enable sound" control appears once per tab. Desktop notification is opt-in and works only while a tab is
  open, matching Kent's choice.
- Expired sign-in: detect socket close plus a 401 from `/me` and show "sign in again", so alerts do not
  stop silently.
- `pages/settings/Alerts.tsx`: targets with "Send test"; rules with a dry-run (N1c). Replaces the "Zones and
  alerts: later" link.
- **Dashboard tile highlight (Kent, 2026-11-28; reworked later the same day):** the same look as the display, see
  "Tile highlight" in section 3 for the three kinds, colours, priority and timing. Overlays are positioned over the
  corners with `pointer-events: none`, so the picture stays clear and clickable. It starts only from live
  WebSocket messages (`doorbell`, `motion`, a fresh clip's `event`, `alert`); a page opened later shows nothing
  from history (the earlier idea of seeding from `last_alert` was dropped). The seconds and on/off come per camera
  from the camera list (`hl`), which every viewer can read. Live view keeps the border while the highlight is
  active. Colour is never the only cue: the bell and the pill text carry the meaning.
- Events: label chips and filters. Event view: detection boxes and the alert records, including why an
  alert was held back ("why was I not told"). Dashboard: an Armed / Disarmed chip.
- `pages/Zones.tsx` (N1c): polygon editor on a still. Display log and metrics page (routes exist).

## 3. Display firmware 0.3.0

No new tasks; the work runs in the hub task, the speaker task and the 1 s LVGL timer. New memory: two
320x192 RGB565 buffers in PSRAM (about 246 KB) and a few LVGL objects.

**`blink_core` (PC-tested)**
- `bc_hubmsg_t` gains `label`, `title`, `still`, and for updates `url` and `sha256`; `bc_devcfg_t` gains
  the `alerts` block with defaults when absent.
- `bc_alert.c`: pure `bc_alert_decide()` returning banner, chime, wake and the highlight; also the highlight rules (`bc_hl_plan`, `bc_hl_wins`, `bc_hl_event_is_fresh_clip`, `bc_hl_pill_text`). An alert older than 120 s gets
  the tile marker only; no chime in the quiet window; at most one chime per 30 s; during live view only a
  strip note.
- `bc_chime.c`: integer phase accumulator with a parabolic sine and a decay envelope. No table, no libm,
  no audio files. 320-sample mono frames at 16 kHz, ending on silence. Pattern 1 = two rising notes
  (about 0.35 s each); pattern 2 = ding-dong (doorbell, for H4).

**`main/alerts.c` (hub task)**
- `alerts_on_message()` from the `BC_HM_ALERT` case: stores the alert, marks the tile, shows the banner
  text at once, requests the chime and the wake.
- `alerts_fetch_pending()` next to `stills_fetch_pending()`, also paused during live view: fetches the
  320x180 still, decodes with the shared hardware decoder, swaps buffers under the display lock.

**Banner:** a card on the top layer, so it shows on Summary, Status and Diagnostics. Never shown during
live view (the top layer would draw into the video band); hidden on entering live view, one line in the
control strip instead; a pending alert younger than 60 s shows after live view. A tap dismisses it and goes
to Summary. Expiry moves out of the Summary-only branch of the 1 s refresh.

**Tile highlight (Kent, 2026-11-28, reworked):** the picture itself is marked, and the view is never covered. A tile
has at most one of three highlights; the enum order is the priority (strongest first):
- **Doorbell press** (`doorbell` message from push, or an `alert` of kind doorbell): 6 px green border and the bell
  icon top right (a small round semi-transparent chip, about 64 px, pulsing for the first seconds). 30 s.
- **Immediate movement** (`motion` message, from a Blink motion push): the same green border, no bell, and a pill top
  left, "Movement - now" (with the age). Quiet: no banner, no chime, no wake. 30 s; every further push restarts it.
- **Fresh clip** (the normal clip pipeline's `event` message, kind motion, `src` "clip", `fresh` true: the recording
  ended within 3 minutes of the hub filing it; so a backlog never highlights): a 6 px light yellow border, #F2E27A (enough
  contrast on the dark display and on the web tiles), and the pill "Clip - Movement". Quiet. 30 s. This happens for every
  fresh clip, whether or not a rule matches. When a rule matches, the alert banners and chimes exactly as before and its
  border is this yellow one (its pill then names the label or title); an alert for a clip over 240 s old marks nothing.
- **Priority and expiry:** doorbell > movement > clip. A weaker highlight never replaces a stronger one that is still on; the
  same or a stronger one replaces it and restarts the timer. Expiry returns the tile to normal; a tap ends it early. The
  timers are the same mechanism as before (an end time per tile slot, checked by the 1 s LVGL timer).
- **Settings:** per camera, for each kind, on or off and seconds (5 to 300), default on and 30 s: `system.cameras[].highlights`
  `{doorbell, motion, clip}` each `{on, s}`; the doorbell one only for a doorbell camera. Carried to displays and web pages on
  the camera list as `hl: {bell_s, mov_s, clip_s}` (0 = off; keys short for the display's parser). `esp_devices.<id>.alerts`
  `ring_s` / `hl_s` (default 30 now) remain as the fallback for a camera with no `hl` (an older hub). A disabled highlight draws
  nothing; the hub also sends no `motion` message for it.
- **Source:** with Blink push on, a press and movement show within about a second; the clip's yellow follows 45 to 90 s later.
  Hub rules for `motion`: at most one message per camera per 5 s; none within 30 s of a press at the same camera; none for
  a camera whose movement highlight is off. Firmware before 0.3.1-hl-dev ignores the unknown `motion` type and the new `event`
  members (the parser skips unknown members and answers an unknown type with `BC_HM_UNKNOWN`, which the message switch ignores).
- Style changes only on transitions (no per-second restyle), and the highlight is skipped on tiles that are
  not on screen (live view).

**Tile marker:** cleared by a tap on the tile or banner, or when the highlight expires. **Wake:** a wake deadline honoured in the brightness logic; 40 % inside
the sleep window instead of 80 %.

**Chime:** `live_audio_chime(pattern, volume)`, non-blocking from any task, played by the speaker task only
when no live session plays: open the codec at the existing fixed format, write two silent frames, the
tone, two silent frames, close after 250 ms, restore the live volume. The amplifier is on about 1 s per
alert, against the always-on case that coincided with Wi-Fi drops (see the board notes).

**Update over Wi-Fi (`ota.c`)**
- On an `ota` message: refuse while a live view runs or the drive is not write-idle; download from the
  existing hub route with the device headers on an internal-stack task; hash the stream and compare with the
  message's SHA-256; set the boot slot and call `app_request_restart()` (which already waits for
  write-idle). Rollback and mark-good already exist; HTTP updates are allowed in `sdkconfig.defaults`.
- Hub: an admin upload route validates the image header and project name, stores the image and its hash,
  and sends the message only to an online display whose heartbeat shows at least 120 s of drive idle and no
  live view.

## 4. Order of work inside N1

1. Tables, newest-first queue, message outbox.
2. `models.py`, worker, `detect.py`, replay tool that labels clips already on the share.
3. `alerts.py` and `notify.py`.
4. Routes, messages, contract export.
5. Web app.
6. `blink_core` changes and PC tests.
7. `alerts.c`, banner, chime.
8. Update over Wi-Fi, hub upload route.
9. Zone editor, snooze, health alerts.

**Gate before any rule is on:** run the detector over the existing archive and give Kent a label report
(counts per camera and label, examples, night infrared). No notification rule exists until he adds one.

## 5. Verification

| Part | Automated, no owner | Needs Kent |
|---|---|---|
| Hub | Frame plan, aggregation, static objects, ignore zones, missing model, worker crash and timeout, poison guard (fake detector injected like the Blink fake). Table-driven rule tests, schedule past midnight, cooldown with out-of-order clips, snooze, backlog, cap, upgrade, re-run and replaced-clip idempotency, message order on both sockets. Real Apprise against a loopback listener (attachment, a 500). Contract export check. Docker self-test. Optional real-model test, skipped without the file. | Rebuild the container; add a target and press "Send test"; review a day of labels |
| Web | Toast, badge, sound gate (mocked audio and Notification), forms, filters; a browser test from clip upload to toast to event view with screenshots | Look at the screenshots |
| Firmware | Host tests for message parsing (old and new shapes, long titles), `bc_alert_decide`, chime properties (length, no clipping, ends silent), config parsing, simulator sending alerts; RISC-V compile; image size; update flow against the display simulator | One cable flash while the drive is write-idle; banner layout; chime loudness; first update observed; Wi-Fi drops after chimes from the metrics page |
| Blink | Tests use the fake Blink server only. No agent contacts Blink or starts a live view | Arm/disarm and push tried first with Kent present |

## 6. Risks

| Risk | Answer |
|---|---|
| Too many or too few person alerts (street walkers, night infrared) | No rule until Kent adds one; labels visible first; dry-run; zones; per-frame scores stored so thresholds can be replayed |
| Detector crash or hang stops clip filing | Child process, timeout, poison guard, hub never imports OpenCV |
| Notification flood (loose rule, backlog, re-run) | Backlog age, unique (event, rule), cooldowns, hourly cap, fail closed without the model |
| Alerts stuck behind a backlog | Newest-first queue |
| Chime brings back Wi-Fi drops | About 1 s of amplifier per alert, rate-limited; drops are recorded per heartbeat |
| A bad update unplugs the drive or bricks the display | Write-idle gate on both sides, hash check, existing rollback and mark-good, refusal during live view |
| A banner draws into the live video band | Banner hidden on entering live view; strip note only |
| A new message shape breaks old firmware | Short keys only; a host test feeds new shapes to the old parser rules |
| Rollback after deploy | Additive tables, no schema bump |
| Web sign-in expires and alerts silently stop | Socket-close plus 401 detection, "sign in again" |
| No git history for this tree | `src/blink_controller/` is untracked: a baseline commit before N1 is recommended (Kent to ask for it) |
