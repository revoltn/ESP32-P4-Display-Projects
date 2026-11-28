# Review of the display, hub and web app, and the next phase (v01)

Written 2026-11-28 after Kent reported: "the cameras show on the display, but I cannot see when the
movement occurs. The Blink cameras don't seem to send an alert to the display or the web app. The web
app should be able to do everything the Blink subscription features have, plus things I want to develop
later."

How this was made: three read-only code reviews (display firmware, hub and web app), research into
Blink's paid features and the unofficial API (five reference projects on disk plus Blink's public
support pages), and a design pass over the result. Tags used below: **verified** = read in code or on
a public page, **reported** = someone else's claim, **unknown** = looked for, not found.

Companion document: [n1_alerts_design_v01.md](n1_alerts_design_v01.md) (how the first phase is built).

## 1. Why nothing tells Kent about movement

The system already knows about each movement 29-45 s after it happens (measured 2026-11-21): the clip
reaches the hub, which files it and makes stills. Everything after that point is missing.

| Where | What happens today (verified) | What is missing |
|---|---|---|
| Hub | Files the clip, writes an `events` row (always `kind='motion'`, `severity='detection'`), sends `event`, then `still` and `event_updated`. The detection and alert stages are empty (`hub/blink_hub/pipeline.py:119-137`). | Detection, alert rules, notifications. No Apprise dependency. Alert rules, zones and targets exist only as config schema that nothing reads. `AlertMsg`, `DoorbellMsg` and `OtaMsg` exist but are never sent. |
| Web app | If a page is open: the camera tile's "last event" time, "N new" count and picture change; the Events page inserts a row with a "new" badge. | Toast, sound, nav badge, page-title count, desktop notification, installable app or service worker. Nothing at all when no tab is open. |
| Display | On `event` the tile's "N min ago" text changes; a new picture follows if a `still` arrives (`firmware/main/hub_events.c:540-547`). | Banner, chime, wake from dim, "new" marker. `wake_on_motion` is parsed and never read. The `alert` and `doorbell` handlers work but the hub never sends those messages. |

Why a tile "does not change often": the picture changes only when the hub has a newer clip still. The
display never asks for a snapshot, and scheduled snapshots are off. Stills also stop updating while a
live view is open. Only four tiles exist, so other cameras never update on the screen.

## 2. What the display does and lacks

Works: USB drive for the Sync Module (read-only towards the card), clip scan and resumable upload, 2x2
camera tiles with last-motion time, live view with sound and an automatic quality ladder, Status and
Diagnostics screens, Wi-Fi history, a journal forwarded to the hub, night dimming, safe mode after
three crashes, a console with about 20 commands.

| Missing on the display | Note |
|---|---|
| Alerts: banner, chime, wake, tile marker | Part of N1b |
| Armed state | `cap_arm` is parsed and unused |
| Recent-events screen, clip playback | N2; playback reuses the live pipeline |
| Firmware update over Wi-Fi | Two 6 MB slots, rollback and mark-good exist; the update message parser drops the URL and hash; no download |
| On-screen settings and Wi-Fi setup | Serial console only today |
| Card free-space gauge, warning, clean-up | `sd.free_mb` is never computed; clean-up answers "not supported yet". **The Sync Module never deletes and stops recording below 375 MB free.** |
| Talk (microphone to camera) | Not opened; unproven in any open project |
| Still age and source on tiles, battery shown only when low | Minor |
| Watchdog on upload and drive tasks | Only the UI task is watched |

Budget: image 2.25 MB of a 6 MB slot; about 108 KB internal RAM free in the worst case, PSRAM plentiful.
A reset of the display is a drive unplug for the Sync Module, so every flash or update waits for the
drive to be write-idle.

## 3. What the hub and web app do and lack

Hub works: resumable clip ingest with checks, stills and thumbnails, events, retention, shared
configuration with history and rollback, secrets store, display registry with log and metrics, Blink
sign-in with PIN, status poll, snapshots, live view for browsers and displays, experimental talk.

| Missing in the hub | Note |
|---|---|
| Detection, alert rules, notifications | N1a |
| Health alerts (no clips for N hours, display offline, sign-in lost, card or share nearly full) | System events are recorded, never sent |
| Arm/disarm, per-camera motion switch, schedules | The vendored client already has `set_network_armed` and `set_motion_enabled`; the hub raises `not_yet` |
| Camera health history | Battery, temperature and signal are in the home-screen data; only online and battery-low are kept |
| Scheduled snapshots, digest | `snapshots.default_interval_min` exists, no scheduler |
| Firmware upload for displays | The download route exists, nothing announces a version |
| Per-user unread | "Reviewed" is stored per user but counted globally |

| Missing in the web app | Note |
|---|---|
| Alert UX (toast, sound, badge, desktop notification) | N1a |
| Alerts settings (targets and rules), zone editor | Zones and rules are edited as raw JSON in the generic form today; `/zones` is a placeholder |
| Label and "unread" filters, text search | N1a, N2 |
| Clip roll like Blink's (day timeline, bulk actions, grouped visits) | N2 |
| Arm/disarm, schedules | N3 |
| Display log and metrics page | The routes exist, the app never calls them |

Docs that disagree with the code: the technical approach plans a go2rtc sidecar and `react-konva`; the
code uses mpegts.js over a direct stream and has neither. The web app README says the Docker image does
not build the web app; the Dockerfile does.

## 4. Blink's paid features against this project

Blink's plans (US prices, for context): Basic US$3.99/month, Plus US$11.99, "ai" tiers US$6.99 and
US$19.99; the Australian launch (October 2024) was reported at AU$5 and AU$15. The owner has no plan, and a
plan or trial stops per-clip USB recording, so the project never uses one.

Tag in the last column: **hub** = built from the clips the hub already has; **API** = through the
unofficial Blink API; **push** = needs push registration.

| Blink feature | Tier | Here |
|---|---|---|
| Cloud clip history (60 days in Australia) | paid | **hub**: kept as long as disk allows |
| Motion clip recording | free with Sync Module 2 local storage | already working |
| Clip list in the app | free | **hub**, without the module's "system busy" side effect |
| Live view (5 min, continue prompt) | free | already working via API |
| Extended live view (up to 90 min) | paid, wired models only | **API**: chain sessions; costs battery. Not planned |
| Live view recording | paid | **hub**: save the stream it already receives (N2) |
| Photo capture (regular stills, 24 h summary) | paid | **API** scheduled snapshot (wakes the camera) or **hub** clip stills at no battery cost (N4) |
| Person and vehicle detection | paid; not on Outdoor 3rd gen or first-generation doorbell | **hub**: local detector covers every camera and also animals (N1a) |
| Image in the notification | free but not on Outdoor 4 or doorbell, and not with local storage | **hub**: alert with the best still (N1a) |
| Early notification (alert at motion start) | free; always on for Outdoor 4 and doorbell | **push** (H4) |
| Doorbell press notification | free | **push** (H4); without push a press is just another clip |
| Activity zones and privacy zones | free | **hub** zones for filtering alerts (N1c); Blink's own zone writes untested, no project does it |
| Sensitivity, retrigger, clip length, night vision | free | **API**: fields known from an app contract file, only video quality, early notification and illuminator written by any project. Shown read-only; Kent chose not to change them from the web app |
| Arm / disarm, per-camera motion switch | free | **API**: three independent projects (N3) |
| Schedules | free | **hub** scheduler calling arm/disarm; Blink's programs API has no implementation anywhere (N3) |
| Snooze | basic free; custom paid | **hub** (N1c) |
| Share and download clips | paid for cloud, app for local | **hub**: download exists; expiring links dropped for now (they need a route around the sign-in) |
| Moments (clips of several cameras joined) | paid | **hub**: grouping at query time (N2) |
| Video descriptions, unusual-activity and single-event alerts | AI tiers, US/CA/UK or US only | not sold in Australia; **hub** local AI later |
| Known faces (beta) | AI tier | **hub** later (YuNet + SFace, as the `vidette` reference does) |
| Two-way talk | free | unproven in any open project; experimental in the hub |
| Chime and Mini as chime | free | **API** endpoints known, nobody implements them |
| Battery, temperature, signal | free | home-screen read; history is N3 |
| Blink web portal | none exists | this web app fills the gap |
| Alexa | free | not replicable |

Sources (all public): Blink support pages "Subscription plan features", "Smart detection", "Extended live
view", "Image notifications", "Early notification", "Snooze", "Subscription FAQ", "Sync Module 2 FAQ",
blinkforhome.com/plans; the reference projects under `reference/` (blinkpy, madmachinations-blink,
ha-blink-plus, homebridge-blink-new-api, vidette).

## 5. The unofficial API, what is solid

| Capability | State |
|---|---|
| Arm/disarm a network, motion on/off for a camera or doorbell | Implemented in blinkpy, madmachinations and homebridge; 409 means "already in that state" and is read back |
| Snapshot, live view | Already used by the hub |
| Camera settings read | `GET /api/v2/accounts/{a}/networks/{n}/cameras/{c}/config` |
| Camera settings write | Only video quality, early notification and illuminator have been written by any project. Other fields (sensitivity, clip length, retrigger, zones) come from an app contract file and are untried |
| Schedules, zones, chime | Endpoints documented, no implementation anywhere |
| Cloud media list | Needs a plan for content |
| USB clip list through the cloud | Makes the module "busy" in the Blink app; the hub does not need it |

## 6. Blink push (spike H4)

Kent answered "yes, but after clip alerts work, as one supervised test". **Built 2026-11-28, tested against
fakes only, not yet run live:** see [push_test_procedure_v01.md](push_test_procedure_v01.md) and the hub README.

- **What it is (verified in two projects):** the hub registers with Google's push service using the Blink
  app's public identifiers and makes one call to Blink to bind that token to the hub's own sign-in. Pushes
  then arrive with `event_type` motion, doorbell press and similar, a camera id and a time.
- **Why it matters:** it is the only way to see a doorbell *press*, and an "instant movement" marker.
- **What it does not give:** no picture and no clip. "Alert me only for a person" still waits for the clip
  (30-45 s).
- **Evidence:** the homebridge project recorded 14 real motion pushes on a local-storage account, one about
  1.1 s after its timestamp; tested hardware is the Video Doorbell and Outdoor 3rd gen. **Not tested on the
  Outdoor 4.**
- **Risks:** a new sign-in may ask for a PIN; the phone app's own notifications should be unaffected but
  that is untested on this account; Blink's terms on third-party clients not located.
- **Safeguards:** a separate process that talks only to Google, two switches (`system.push_events` and an
  environment variable), the guard stays closed otherwise, easy to switch off. Pass: pushes arrive for the
  doorbell and the Outdoor 4, and the phone app keeps its notifications.

## 7. Phases

| Phase | What Kent gets | Kent needed for |
|---|---|---|
| **N1a** Alerts: hub and web | Every clip labelled person / vehicle / animal; alert rules; web toast, sound, unread badge; Apprise targets with "Send test"; armed state shown | One target (Telegram or Slack); a day of labels to review |
| **N1b** Alerts: display | Banner with still, chime, wake from dim, tile marker; firmware update over Wi-Fi; display log page | Look and listen once; one cable flash |
| **N1c** Tuning | Zone editor and zone rules, snooze, "why was I not told", health alerts | Draw the zones |
| **H4** Push test | Doorbell press (ding-dong, optional auto live view), instant movement marker | Present; maybe a PIN |
| **N2** Clip roll | Day timeline, label/camera/unread filters, mark all, bulk delete, grouped visits, text digest, live recording, recent-alerts screen | Review |
| **N3** Control | Arm/disarm and motion switch from web and display, hub schedules, health history, wake ledger | One real arm/disarm check |
| **N4** Photo capture | Scheduled snapshots (off by default, battery cost shown), day scrubber, digest with pictures | Opt in per camera |
| **N5** Upkeep | Card gauge and clean-up, on-screen settings and Wi-Fi setup | Present for the clean-up test on a scratch card |
| Later | Known faces, AI descriptions (local only), phone push | |

Order reasons: OTA moves into N1b because that release needs a cable anyway, and every later display
feature can then ship without one. Health alerts come early because an alert path that dies silently is
worse than none. Dropped: marking doorbell-camera clips as `doorbell` (a clip is movement at the door, not a
press), expiring share links, and clip playback on the display until the clip roll exists.

## 8. Open questions that need a live test

1. Do pushes arrive for the Outdoor 4 and this doorbell, and how soon? What does the payload hold?
2. After the hub binds its token, does the phone app keep its own notifications?
3. Does Blink's snooze also silence pushes to the hub?
4. Is the doorbell first or second generation? (Decides what Blink's own detection could cover.)
5. Zone encoding, sensitivity and retrigger field names for the Outdoor 4; whether writes need a plan.
6. Does the Sync Module write to the drive at the start of a recording or only at the end? An early USB
   write would be a cloud-free, instant motion signal (the display can see it).
7. Does a person detector cope with this house's night infrared clips? (Answered by the label report.)
