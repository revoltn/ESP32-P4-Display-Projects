# Blink Controller: the to-be plan, version 2

Started by Kent on 2026-11-28 as answers to Fable's proposal; reworked by Fable the same evening.
Lines marked **Kent:** are Kent's decisions, kept in his meaning. Everything else is Fable's
comment, scope and implementation notes, written so a subagent can build from it.

Status words used below: **Decided** (Kent said so), **Proposed** (Fable's suggestion, needs a yes),
**Open** (needs an answer), **To verify** (a technical claim that must be checked before building).

The goal, in Kent's words: a shield for the home, to know what is happening around the family
outside the house; a web app good enough for the whole family; excellent configuration of cameras
and alerts; and viewing of the videos for specific events.

## 0. Decisions so far

| Topic | Decision | By |
|---|---|---|
| First item | The timeline (in progress) | Kent |
| Users | Four family members, all on Android phones. Names are left out of this file because the repository is public | Kent |
| Sign-in | A separate account for each person in the existing sign-in proxy | Kent |
| Indoor cameras | None. All cameras are outside. The indoor privacy items are out of scope | Kent |
| Doorbell press with a picture | Yes | Kent |
| Health watch | Yes, shown in the app and sent as alerts | Kent |
| Daily digest | Yes, as a page per day in the web app and as a notification | Kent |
| Known faces, AI descriptions | A placeholder page now that says what is planned; build later | Kent |
| Zones in rules | Rules name a zone as `{camera}.{zone}`, picked from lists, not typed | Kent |
| Phone app | Yes: an installable web app that is usable offline (section 1). No native app | Kent |
| Own login page | No. Use the existing sign-in proxy (section 2) | Kent |
| Family accounts | Fable creates the three other accounts in the proxy and hardens it, through the server-management project, with a capable subagent | Kent |
| Timeline export | Export a chosen time range and chosen cameras to a USB drive (section 3.3) | Kent |
| Timeline and event improvements | All of section 3.2, including sharing a clip by link | Kent |

## 1. The phone app

**Kent:** likely last or not at all, because Android is stopping side loading and a developer
account is needed to make the app. Tell me if this is not a good summary.

**Fable: it is a fair summary for a native Android app, but that is not what I proposed.**

- A native app (an APK) is affected by Google's developer verification rules, and I agree it is
  not worth building. (To verify: I have not re-checked the current rollout dates of those rules.)
- What I proposed is an **installable web app**. It is the existing web app plus two small files.
  Chrome on Android offers "Install app"; it then has a home-screen icon, opens full screen and can
  show notifications. There is no APK, no side loading, no Play Store and no developer account.
- Notifications use the browser's standard Web Push. The hub sends them itself; no Firebase
  project or Google account is needed.

This matters for the rest of the plan: without it, alerts reach the family only through a
third-party service such as Telegram, which each person must install and join.

**Kent:** yes. An installable web app that is usable offline; add it to the plan.

### 1.1 Scope (Decided)

- Install: web manifest, icons, a small service worker.
- Notifications per person: each signed-in user switches notifications on for their own phone and
  chooses what they get (doorbell, a person, vehicles, health) and their quiet hours.
- A tap on a notification opens that event. Actions on the notification: Open, Snooze 1 hour.
- Phone-first layout for the three pages the family uses: Home (cameras), Timeline, Event.
- Apprise stays, for Telegram, Slack or e-mail when wanted.
- **Offline use.** What "offline" can mean here, since the pictures and clips live on the hub:

| When the phone cannot reach the hub | Behaviour |
|---|---|
| Opening the app | It opens at once from the installed copy, never a browser error page |
| Home, Timeline, recent events | Shown from the last data received, marked "as of 18:42", with their thumbnails |
| Notifications | Still arrive (they come through the phone's push service, not from the hub directly) and their text is readable; the notification list in the app keeps the last 50 |
| Clips and live view | Not available; the button says so. A clip the user chose to "keep on this phone" plays offline |
| Actions (mark reviewed, snooze, mode) | Queued and sent when the hub is reachable again, with a visible "waiting to send" mark |

  Implementation: the service worker caches the app shell and hashed assets; API reads go through
  a small cache in IndexedDB (cameras, the last timeline range, the last 200 events, thumbnails up
  to about 30 MB); writes go to an outbox table and are replayed in order. A sign-in redirect is
  treated as "offline, sign-in needed", never cached. Everything cached is cleared on sign-out.

### 1.2 Implementation notes

- **Manifest:** `webapp/public/manifest.webmanifest` (name, short name, `display: standalone`,
  theme and background colours from the existing tokens, icons 192 and 512, maskable). The link tag
  needs `crossorigin="use-credentials"` because the file sits behind the sign-in proxy.
- **Service worker:** hand-written, about 100 lines, no library. It handles `push`,
  `notificationclick` and `pushsubscriptionchange`. It must **not** cache page navigations: a
  response that was redirected to the sign-in page would be cached as the app. Cache only hashed
  files under `assets/`.
- **Hub:** library `pywebpush`; one VAPID key pair made on first start and kept in `SecretsStore`.
- **Table** (additive, no schema bump): `push_subs(id, user, endpoint UNIQUE, p256dh, auth, ua,
  created_at, last_ok_at, fails)`.
- **Routes:** `GET /push/key`, `POST /push/subs`, `DELETE /push/subs/{id}`, `POST /push/test` (send
  one to me), `GET/PUT /me/prefs`.
- **Delivery:** a new built-in target kind in `notify.py` beside Apprise, addressed to people, not
  to a secret. Reuse the retry and delivery records. A `404` or `410` from the push service deletes
  that subscription.
- **Payload:** under 4 KB, encrypted by the library: title, body, event id, camera, kind, a tag so
  repeats replace each other. Urgency `high` and a 60 s lifetime for a doorbell press; `normal` and
  10 minutes for clip alerts, so a phone that was off does not get a flood.
- **People:** `system.people[]` in the config: id, display name, sign-in names, role. Preferences
  (kinds, cameras, quiet hours) live in a `user_prefs` table so each person edits their own.
- **To verify (a one-hour spike before the build):**
  1. That the service worker and manifest load correctly behind the sign-in proxy.
  2. Whether a notification can carry the event picture. The picture URL is behind sign-in, and
     the browser may fetch it without the session.
  3. How long the proxy's session lasts on a phone, since a tap on a notification lands on the
     sign-in page when it has expired.

### 1.3 Built 2026-11-28 (tested against fakes only; not yet on a phone, not deployed)

- **Install:** manifest, icons from the brand mark, an "Install app" button where Chrome offers it and the
  steps where it does not. Hub serves the manifest and `/sw.js` with the right types and no caching.
- **Offline, as in the table in 1.1:** the app opens from the phone; Home, Timeline (last range), recent events
  and opened events show the last data with "Offline ... as of 18:42" and their pictures (up to about 30 MB);
  clips and live view say they need the hub; mark reviewed, mark all and snooze wait as "Waiting to send (n)"
  and go in order when the hub is back. A sign-in that ran out says "Sign in again", never "offline"; kept data
  is cleared then and when someone else signs in. "Clip kept on this phone" is not built.
- **Notifications per person:** a Notifications page (bell menu, or Alerts in the bottom bar) to turn them on
  for this phone, send a test, rename, mute or remove devices, and choose doorbell, person, vehicle, animal, any
  movement, health, cameras and quiet hours (the doorbell may ring through). Admins see everyone's devices.
  Actions on a notification: Open, Snooze 1 hour (that camera). The last 50 received are listed on the phone.
- **Hub:** Web Push sent by the hub itself (one key pair, kept in the secrets file; no Google account),
  urgency and lifetime per kind, retries, a per-person hourly cap, 404/410 removes the device.
- **Picture (question 2 above):** each message carries a signed link to that event's thumbnail, valid 10
  minutes; it loads with the phone's session, and without one only if the proxy lets `/api/v1/push/pic/`
  through. Can be switched off (`system.webpush.pictures`). A doorbell press has no picture yet (step 1's
  snapshot will add it).
- **Phone layout:** a bottom bar (Cameras, Timeline, Events, Alerts, More) on phones; larger touch targets.
- Questions 1 to 3 above still need Kent's phone behind the real proxy; see the final report's live checks.

## 2. Sign-in and security

**Kent:** separate logins in the sign-in proxy; maybe a very secure front page for user name and
password. It must be minimal code and heavily safeguarded, so that automated attackers cannot use
it as a way in.

**Fable: do not build a login page. Use the one the proxy already has, and harden around it.**

- A login form is the part of a system attackers probe first. The proxy's page is maintained by
  its project, receives security fixes and already protects the other services on the server. A
  page of our own would be new code holding passwords, with nobody auditing it.
- The hub already works this way: it never sees a password. It accepts the user's identity only
  from the proxy's address (`auth.py`) and refuses everyone else.

### 2.1 Scope (Proposed)

| Layer | Item | Notes |
|---|---|---|
| Proxy | One account per person; second factor required for all four | Kent sets this up; the hub needs no change. To verify: which second factors this proxy version offers (authenticator app, passkey) |
| Proxy | Sign-in rate limit, and a block list for repeated failures | To verify: what the proxy has built in |
| Proxy | Optional: only allow sign-in from Australia | A rule in the proxy if it supports country rules |
| Hub | New role `family` between `viewer` and `admin` | See the table below |
| Hub | Refuse state-changing requests whose `Origin` is not the app's own address | I found no such check in `api_web.py` or `auth.py`. To verify, then add |
| Hub | Security headers on every response: content security policy, no framing, no sniffing | I found none set |
| Hub | Audit log: sign-ins seen, role, and every change (rule, mode, delete, config) with who and when | New table `audit`; shown on the System page |
| Hub | Share links for a clip: signed, expiring, single clip, revocable | Only if "share" in section 3 is built |
| Hub | Review of the break-glass admin path | It exists in `auth.py`; confirm it is off unless set |
| Process | A security review pass by a separate agent before the family is invited | Use the `security-review` skill on the branch |

**Kent:** agreed, use the current sign-in provider. Fable may change the proxy to make this happen:
create accounts for the three other family members (their addresses are kept out of this file) and
harden the proxy. The server-management project beside this one has the skills, code and
documentation for such changes; use a capable subagent for that work.

**Kent, on the viewer role:** the proxy only lets signed-in people in, so a viewer would need a
login of its own that Kent hands out. Not likely to be used.

**Fable:** then `viewer` stays as the lowest role for a possible guest account, and costs nothing.
For "let someone see one clip", a share link (section 3.2) is the better tool: no account, one
clip, and it expires.

### 2.1a The proxy work (in progress, by a subagent in the server-management project)

- Rules for that work: back up before any change; use the proxy's own supported ways to add users
  (invitations, so each person sets their own password; no password is chosen or seen by an
  agent); change nothing that affects the other services behind the proxy without listing it for
  Kent first; write its notes in that project, not here.
- Accounts: three new users with a role that reaches only the camera app.
- Hub side: map those sign-in names to a role in the hub's config (on the server, not in the
  repository): `viewer` now, `family` once that role exists.
- Hardening: an assessment first (version, second-factor options, rate limits, block lists,
  country rules, session length), then the changes that carry no risk for the other services;
  the rest as a list for Kent to approve.

### 2.2 Roles

| Action | viewer | family | admin |
|---|---|---|---|
| See cameras, timeline, events, digest; play clips | yes | yes | yes |
| Live view | yes | yes | yes |
| Mark reviewed; own notification settings | yes | yes | yes |
| Snooze; switch mode (Home, Away, Night) | no | yes | yes |
| Request a snapshot; keep (pin) a clip | no | yes | yes |
| Delete clips; rules, zones, cameras, people, system | no | no | yes |

Implementation: `resolve_role` in `auth.py` has a fixed precedence list; add `family` between the
two. Routes use a `require(role)` dependency; go through every route in `api_web.py` once and set
the lowest role allowed. The web app hides what the role cannot do, but the hub is what enforces it.

### 2.3 Built (2026-11-28, plan step 2, hub side; tested against the fakes only, not deployed)

- **Roles:** `viewer < family < admin` as in 2.2. Talk through a camera is `family` (answering the door is the
  family's use; a guest viewer may not speak through the doorbell); the talk variant and loudness overrides stay
  admin. Every web route and socket names its lowest role with one `Require` (`hub/blink_hub/access.py`); the hub
  will not start with a route that has none, and `hub/tests/test_access.py` checks every route against a table.
- **People:** optional `system.people[]` (id, display name, sign-in names, role), edited on Settings, People; the
  names show in the header, "reviewed by", snoozes and the audit log. `webapp.users` and the proxy's role header
  still work; the highest role found wins. `webapp.roles.family` names the proxy's family group.
- **Origin rule:** changes and live sockets from another site's page are refused (`bad_origin`); `webapp.allowed_origins`
  for development. **Security headers** on every answer, with a content security policy the whole app runs under.
- **Audit log:** table `audit`; sign-ins (first request per day), role changes, every change through the web API,
  exports, talk, break-glass; 180 days; System, Activity (admins); `GET /audit`.
- **Break-glass:** off unless set; ignored through the proxy; refused with identity headers; always audited.
- **Review fixes:** a stop of live view no longer ends someone else's view; a still error no longer names its file.
- Requirements FR-SEC-01 to 08, NFR-SEC-06 and 07. Not done here: the proxy work (2.1a), share links, modes.

## 3. Timeline and event viewing

**Kent:** I have already asked for this; see if the proposal can improve it. (The timeline:
all cameras in rows, adjustable from and to, grey, yellow and green bars, hover and click for the
picture, play, drag across the bars to change the time frame.)

### 3.1 In progress now

An Opus subagent is building the Timeline page: rows per camera, range inputs and presets, drag to
zoom, pan, wheel zoom, hover preview, click to select with an inline player, clusters when zoomed
out, filters, live updates, phone layout, and a typed `GET /timeline` endpoint.

Bar colours as built (one function, easy to change): **green** = a doorbell press or an event that
raised an alert; **yellow** = a clip in which something was detected, no alert; **grey** = a clip
with nothing detected. **Open:** Kent to confirm or change this meaning.

### 3.2 Improvements from the proposal (Decided: Kent agrees to all of them)

| Item | What it adds | Implementation notes |
|---|---|---|
| Visits | A press, the movement and the clips that follow become one entry, on the timeline and in the list | A visit = events on any camera with gaps under 90 s. Compute in the hub at read time first (`visits.py`, pure function over time-ordered events); store only if it proves slow. The timeline draws a thin bracket over the bars of one visit |
| Instant movement on the timeline | Today a motion push is only counted, so it cannot be drawn | Store motion pushes in a small table `push_marks(camera_id, ts, type)` with 14-day retention; draw as small green ticks. Lets the timeline show movement that produced no clip |
| Search | By camera, what was seen, time of day, reviewed or not, kept, with a picture | Extend `GET /events` filters: `tod_from`, `tod_to`, `pinned`, `has_alert`; add the same chips to the Timeline |
| Player | Detection boxes over the playing video, frame step, speed, next and previous | Boxes come from `analysis.frames` (kept per clip), interpolated between the analysed frames; drawn on a canvas over the video element |
| Download, keep, share | Download exists. Keep = pin. Share = signed expiring link | Share needs section 2's signed links, and Kent's yes: it makes a clip reachable without sign-in |
| Scrub strip | Hover along a clip's bar to see its frames | Needs a sprite of about 10 frames per clip, made in the pipeline with one ffmpeg run (`tile` filter); about 30 KB per clip |
| Day summary on the timeline | A header per day with counts and the day's digest link | After the digest (section 5.3) |

### 3.3 Export to a USB drive (Decided)

**Kent:** an export that dumps a selected date and time range, for selected cameras, to a USB drive.

- On the Timeline: an "Export" button that uses the range and the cameras currently shown, with a
  dialog to adjust them, choose what to include (clips; optionally stills and a summary page) and
  see the count and total size before starting.
- **Two ways to write, chosen by the browser:**
  1. **Straight to a folder** (Chrome and Edge on a computer): the user picks the USB drive's
     folder once; the app writes each clip into it as `camera/YYYY-MM-DD/HH-MM-SS_what.mp4`, shows
     progress, can be paused and resumed, and skips files already there. Uses the browser's File
     System Access API; no size limit, nothing held in memory.
  2. **One ZIP download** (everywhere else, including phones): the hub streams a ZIP without
     compression (clips are already compressed), so it starts at once and uses no temporary space.
- Every export includes `index.html` (a self-contained page listing the clips by camera and time
  with thumbnails, playable from the drive with no hub) and `export.csv` (camera, start, length,
  what was seen, alert, file name, SHA-256).
- Hub: `GET /export/plan?from=&to=&cameras=` gives the file list with sizes and hashes;
  `GET /export.zip?...` streams the ZIP using the standard library's `zipfile` in streaming mode
  (ZIP64). Role: `family` and `admin`. Each export is written to the audit log.
- Limits: a confirmation above 5 GB; a cap per export set in the config (default 50 GB).
- Later, if wanted: export from the display's own card, or a scheduled export to a network share.

## 4. Configuring cameras and alerts

### 4.1 Rule builder in plain words

**Kent:** zones can be named in the words, as `{camera}.{zone}`; names, events and zones are picked
from a list and inserted at the cursor, or a better interface.

**Fable:** build it as a **sentence made of pickers**, not as free text that the hub must parse.
Free text needs a parser, and a parser guesses. A sentence of pickers reads the same and cannot be
misunderstood:

> When **a person** is seen at **Driveway . path** between **22:00** and **06:00** while the home is
> **Away**, tell **everyone** and **chime the display**. At most once every **2 minutes**.

- Each bold part is a picker: what (person, vehicle, animal, any movement, doorbell press), where
  (camera, then one of its zones or "anywhere"), when (always, or a time window, or days), mode,
  who (people, the display, a service), how often.
- "Add a condition" and "add another place" extend the sentence. An advanced panel shows the same
  rule as fields for anything the sentence does not cover.
- The sentence and the stored rule convert both ways (`ruleToSentence`, `sentenceToRule` in
  `webapp/src/lib/rules.ts`, fully unit-tested), so existing rules open in the builder.
- **Try it:** before saving, "Test against the last 24 hours" lists the events that would have
  fired and those held back, with pictures and the reason. Hub route `POST /alerts/rules/try`
  `{rule, hours}`: runs the pure `alerts.evaluate` over stored events. Zones are replayable because
  every analysed frame is kept in `events.data.analysis`.
- **Model changes** (`AlertRuleCfg`): `places: [{camera, zones[]}]` replacing the separate
  `cameras` and `required_zones` lists (read the old form, write the new); `modes: []`;
  `people: []`; `display: {banner, chime}`.
- Templates: "Person at any camera", "Doorbell press", "Vehicle on the driveway at night",
  "Anything while Away".

### 4.2 Zone editor

- On the camera's latest still: click to add points, drag to move, name the zone, choose "count
  here" or "ignore here". Several zones per camera. Works with touch.
- Stored as fractions of the picture (already the model in `zones.py`), so it survives a change of
  resolution.
- Overlay: the last 24 hours of detections drawn as dots at their foot point, so Kent can see where
  people actually walk before drawing.
- Only useful once the cameras are mounted in their final place. Build the editor before then;
  draw the zones after.

### 4.3 Modes: Home, Away, Night

Two layers, kept apart because they cost different things:

| Layer | What changes | Cost |
|---|---|---|
| Hub mode | Which rules run and who is told. Cameras keep recording | None. Instant, no Blink call |
| Blink arming (optional per mode) | Blink stops or starts recording on a system; motion on or off per camera | Unofficial calls; needs one supervised test. Saves battery when disarmed |

- **Proposed:** start with the hub mode only. A disarmed camera records nothing, and a shield that
  sees nothing is a poor shield. Add Blink arming later for battery reasons if wanted.
- State: table `home_state(mode, set_by, set_at, until)`; message `mode` to web and displays; a
  mode chip in the app header and on the display's status bar.
- Schedules: `system.schedules[]` = days, time, mode. Run by a hub task; a manual switch holds
  until the next scheduled change.
- Later: switch by presence (whose phone is on the home network). Not in this phase.

### 4.4 Camera page

- One page per camera: latest still, live view, battery, signal, temperature, firmware, last clip,
  clips per day, its zones, its rules, its highlight settings.
- **To verify:** the hub currently stores only battery "ok or low", online and armed
  (`blink_cloud.py`). Whether the data it already polls carries temperature and signal for these
  camera models must be checked against a real response before promising graphs.
- History: table `camera_health(camera_id, ts, battery, temp_c, wifi, lfr)`, one row per hour from
  the polls the hub already makes (no extra Blink calls), kept 90 days.

## 5. A shield for the home

### 5.1 Doorbell press with a picture

**Kent:** yes, yes, yes.

- On a press event (`push.py` `_press`), the hub asks the doorbell for a snapshot, waits for it,
  then sends the alert with the picture. Target: on phones within about 10 s.
- The snapshot flow exists (`POST /cameras/{id}/still/refresh` and the Blink command behind it).
- **Risk, to verify with one real press:** at the moment of a press the doorbell is usually
  recording, and Blink may refuse a snapshot while it is busy. Fallbacks, in order:
  1. Send the text alert at once, and the picture as soon as the snapshot arrives.
  2. If the snapshot fails, send the best frame of the clip when it arrives (40 to 90 s).
- The existing 60 s minimum gap between snapshots applies; a second press inside it reuses the
  picture.
- Config: `system.doorbell: {snapshot: true, live_on_display: false}`. The second switch opens live
  view on the display at a press; the firmware code exists and is off. Both cost battery per press.

**Kent (live view on a press):** "doorbell press = live view - yes please. After an amount of time,
this should go back to home page", and does the web app do it too?

**Built 2026-11-28 (not yet flashed, deployed or tried with a real press):**

- The display switch is `auto_open_doorbell` in each display's `live` block (`esp_devices`, in the
  configuration editor), not `system.doorbell.live_on_display`. A live view it opens now ends by
  itself after `system.live.doorbell_s` (new, default 60 s, 15 to 300) of picture and the summary
  screen comes back; the countdown on the screen shows it. A touch on the live screen (anything but
  Stop) means someone is watching: it then runs to the normal 5-minute cap. Firmware 0.3.2-db-dev.
- The web app: a doorbell toast has a **Watch live** button. A per-browser switch in the bell menu,
  **Open live view when the doorbell is pressed** (off by default), opens the doorbell's live view by
  itself while the page is showing and nothing else is live, shows "Opened by the doorbell - closes in
  N s", and after the same `doorbell_s` closes it and returns to the page you were on. A click, tap or
  key in the view keeps it open. Never in a hidden tab, for an old press (over 30 s) or a repeat.
- The hub still never starts a live view on its own; each view is asked for by a display or a browser,
  under Blink's limits (opens per hour, rest time). Requirements FR-LIVE-13 to 15, FR-WEB-28 and 29.
- Not built yet: the snapshot with the alert (the bullets above).

**Built 2026-11-28, the picture with the press (tested against the fakes only; not yet tried with a real press):**

- The text alert goes out at the press as before and never waits. Then the hub asks the doorbell for a snapshot (the
  same Blink call as the Refresh button), at most once per camera per `system.snapshots.on_request_min_gap_s` (60 s),
  never while Blink is signed out or a live view of that camera is open. When it arrives (`snapshot_timeout_s`,
  default 40) it becomes the press's picture, the toast and the event page show it, and each service that got the
  text gets one more message, "<title> - picture", with the picture (Apprise cannot edit a sent message).
- Refused or too slow: the best frame of the clip that follows within 120 s is sent instead (the clip and the press
  are linked). Never more than one picture message per press; a second press inside the gap reuses the first picture.
- Switch: `system.doorbell.snapshot` (default on), with `snapshot_timeout_s` and `clip_window_s`. Each press's
  `data.picture` and a `doorbell_picture` line in the hub log say what happened. Requirements FR-PUSH-08 to 12.
- The display's banner asks for the press's picture for about 8 s only (firmware: 3 tries, 4 s apart), so a later
  picture reaches the display's tile (as the camera's latest still) but not its banner. A firmware change would fix it.

### 5.2 Health watch

**Kent:** also alerts for these things.

| Check | Fires when | Source |
|---|---|---|
| Display offline | No contact for 10 minutes | Heartbeats (exists) |
| Drive removed | At once | Blink sends a push for it: `local_storage_usb_removed` and `..._inserted` were seen on 2026-11-28 |
| No clips | No clip for N hours while movement pushes arrived | New check; compares push counts with clips filed |
| Blink sign-in lost | State leaves `ok` for 15 minutes | Exists as an event |
| Push disconnected | Not connected for 15 minutes | `PushService` state |
| Battery low | A camera reports low | Polls (exists) |
| Card space low | Under 2 GB free | Needs the firmware to measure free space (`sd.free_mb` is typed but never sent) |
| Share space low | Under 10 % free | Hub |
| Detector missing | Model not loaded | Exists on the System page |
| Wi-Fi poor | More than N drops in a day | Display metrics (exist) |

- New module `health.py`: each check is a pure function of a snapshot of state, giving ok, warn or
  bad with a sentence. A task runs them every minute. A change of level makes one alert through the
  normal targets, with a "recovered" message when it clears, and no repeats while it stays bad.
- Shown as a Health card on the System page and a small shield icon in the header that turns amber
  or red.

**Built 2026-11-28 (tested against the fakes only):**

- `health.py` with the ten checks above, each with its own switch and threshold under `system.health` (defaults as in
  the table; no clips = 6 hours with at least 3 movement pushes; Wi-Fi poor = more than 10 drops in 24 h). Checked
  every minute; one alert per change of level through the normal targets, one "recovered" message, no repeats, and a
  restart does not alert again (the last level is kept in the database). Snooze "all" holds them back.
- The drive-removed check uses Blink's `local_storage_usb_removed` / `..._inserted` pushes (needs push on), and clears
  when a display sees the Sync Module write again. Card space says "unknown" until the display reports its free space.
- Web: the shield in the header for everyone (neutral, amber, red, tooltip), the Health card at the top of the System
  page, and a quiet notice (no sound) when something changes. `GET /health` for the app. Requirements FR-HEALTH-05 to
  09, FR-WEB-31 and 32.

### 5.3 Daily digest

**Kent:** a daily digest by date in the web app, and also as an alert or notification.

- Page `/digest/{date}`: counts per camera and kind, the day's visits with pictures, alerts raised
  and held back, health changes, and a link into the Timeline for that day.
- Notification at a set time (default 20:00): one message, "Today: 3 visits, 1 doorbell press,
  12 clips, all healthy", with a collage of up to four pictures.
- Built at read time from the events table (no stored digest), so past days work at once. The
  collage is one ffmpeg run, cached.
- Per person: on or off, and the time.

### 5.4 Known faces and descriptions

**Kent:** a placeholder in the app that makes clear what the features will be and that they are in
planning. He has photos of the four family members to help.

- A page "People and descriptions (planned)" under Settings: what it will do, what it needs, and
  that everything runs on the home server and nothing is sent out.
- Planned design, for later: face detection and matching with small local models on the best
  frames of person clips; a gallery of named people built from Kent's photos and from confirmed
  clips; "unknown person" as its own label; descriptions from a local vision model.
- Honest limit to state on the page: these cameras are wide-angle and people are often far away or
  seen from above, so recognition will work at the doorbell far better than on the driveway.

## 6. Out of scope

- Indoor cameras and the indoor privacy items (**Kent:** not needed).
- A native Android app.
- A login page of our own (Proposed: see section 2).
- Presence detection, phone location.

## 7. Order of work

| Step | Content | Size | Needs Kent for |
|---|---|---|---|
| 0 | Timeline, first version (in progress), then export to a USB drive (3.3). Family accounts and proxy hardening (2.1a, in progress). Baseline git commit | Small | Review; yes to the commit |
| 1 | Doorbell picture (5.1). Health watch (5.2) | Small | One real press; one alert service or step 2 |
| 2 | Installable app and phone notifications (1), people and the `family` role (2.2), hub hardening (2.1) | Medium | Accounts and second factor in the proxy; each phone installs once |
| 3 | Visits, search, player, instant movement on the timeline (3.2). Daily digest (5.3) | Medium | Review |
| 4 | Rule builder with "try it" (4.1), zone editor (4.2), modes and schedules (4.3) | Large | Draw zones once cameras are mounted |
| 5 | Camera page with history (4.4). Planned-features page (5.4) | Small | |
| Any time | Display firmware update over Wi-Fi; card free space | Small | One last cable flash |

Why step 2 before the bigger features: until phones get notifications, the shield only works for
whoever is looking at the display or has the page open.

## 8. Notes for whoever builds this (people or subagents)

- **Layout:** `hub/` Python, FastAPI, SQLite; `webapp/` React, TypeScript, Vite; `firmware/`
  ESP-IDF for the display; `contract/` generated from the hub's models. The hub serves the web app.
- **Database:** no migrator. New tables and `CREATE INDEX IF NOT EXISTS` only; never change an
  existing column.
- **Contract:** new routes get real response models, not free-form objects. Regenerate the
  contract and the web app's generated types; `npm run check:api` must pass.
- **Messages to the display:** every key under 24 characters; old firmware must ignore new types
  and members.
- **Tests:** hub `uv run pytest` (371 passed at this date); web `vitest`, `tsc`, Playwright with
  screenshots in `webapp/_e2e/shots`; firmware host tests in `firmware/test_host`. Run vitest and
  Playwright from PowerShell.
- **Never in tests or by an agent:** contacting Blink or Google (use `hub/tests/fake_blink.py` and
  `fake_push_child.py`), deploying, flashing, opening serial ports, committing.
- **Public repository:** no host names, addresses, server paths, secrets or personal details in
  any file. Family names belong in the hub's config, not in the repository.
- **Line endings:** files are mixed CRLF and LF; keep each file as it is.
- **Display:** a reset unplugs the Sync Module's drive. While this is a test setup Kent allows a
  flash at any time; once the cameras are mounted, only after 45 s of drive idle.
- **A subagent's last message:** one final report with files changed, test counts, what was not
  verified, and anything changed outside its task. Stop any server it started.

## 9. Open questions for Kent

Answered on 2026-11-28: the phone app (yes, with offline use), no login page of our own, the
section 3.2 improvements (yes, including share links), and the proxy accounts (Fable does it).

Answered later the same evening:

| Topic | Kent's answer | Effect |
|---|---|---|
| Third family address | Confirmed | Passed to the proxy work |
| Second factor | Start with the proxy's normal sign-in. A passkey is a nice-to-have, offered as a suggestion | Nothing is forced. The hardening notes will give each person the steps to add one |
| Timeline colours | Correct, and a doorbell press gets its own colour | Four colours: doorbell press (own colour, with the bell marker), green = raised an alert, yellow = something detected, grey = nothing detected |
| Doorbell press on the display | Yes, open live view; after a time return to the home screen | Switched on in the live config on 2026-11-28 (`auto_open_doorbell`). Today it ends at the general live-view limit of 300 s. To build: its own shorter limit, `live.doorbell_s`, default 60 s, then back to the summary |
| Baseline commit | Yes, any time | Done once the timeline work lands, so the tree is in a tested state |

Still open:

1. **Modes, asked again in plain words.** "Away" and "Night" could mean one of two things:
   - **(a) Only the alerts change.** The cameras keep recording all the time. In Home mode you
     are told about little (say, only the doorbell); in Away mode about every person; at Night
     about everything, loudly. Nothing is sent to Blink, so it is instant and cannot fail.
   - **(b) The cameras themselves switch.** In Home mode Blink is disarmed and records nothing,
     which saves camera battery; in Away mode it is armed. This uses Blink's unofficial arm
     and disarm calls and needs one supervised test.

   I suggest building (a) first and adding (b) later only if battery life becomes a problem,
   because with (b) there is no recording of anything that happens while the home is in Home
   mode. Which do you want: (a) now and (b) maybe later, or both from the start?
