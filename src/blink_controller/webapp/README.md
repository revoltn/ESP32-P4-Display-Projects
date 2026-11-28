# blink_controller web app

The browser front end to the hub ([../hub/](../hub/README.md)). The hub serves it from
`BLINK_HUB_WEB_DIST`, behind Pangolin, which signs people in and adds `Remote-User`,
`Remote-Email`, `Remote-Name` and `Remote-Role` to every request. The app itself has no login: it
asks the hub who you are (`GET /api/v1/me`).

Status: version 1, milestone M2 ([requirements](../docs/requirements_v01.md) 4.11 FR-WEB,
[technical approach](../docs/technical_approach_v01.md) 6), plus live view (M3) from the camera
tiles, with an experimental microphone to talk to the camera, plus the web part of **N1a** (alerts:
toasts, sound, unread count, the dashboard tile highlight, the Alerts settings page, labels and
"why was I not told" on events; [design](../docs/n1_alerts_design_v01.md) 2, requirements FR-WEB-12,
13 and 17). The zone editor is not built; the navigation shows "Zones" as a "later" page.

## Pages

| Page | What it does | Who |
|---|---|---|
| Cameras (`/`) | One tile per camera (see "Alerts in the app" for the highlight and the Armed / Disarmed chip): latest still at the tile's size (`?w&h&fit=cover&fmt=webp`, a `srcset`), last event, status, unreviewed count, "Refresh snapshot", "Events". Tapping the still (or "Live") opens **live view** with sound (`components/LiveView.tsx`, mpegts.js loaded on first use): "Waking the camera…", then a countdown to Blink's 5-minute limit; Stop, Escape, a click outside or hiding the tab ends it. "🔊 Mute" / "🔇 Muted" switches the camera's sound, as on the display. When the hub offers talk, "🎙 Use microphone" asks the browser for the microphone (needs https, which Pangolin gives) and connects muted; "Unmute mic" sends sound (a red "● Mic live" shows while it does), "Mute mic" stops it, and closing the view releases the microphone (`components/TalkControl.tsx`, `api/talk.ts`: an AudioWorklet averages the browser's rate down to 16 kHz, 20 ms PCM frames, echo cancellation on). Talk was heard at the Blink Video Doorbell on 2026-11-28 (uplink `pts90k`). Admins also get the uplink variant picker and a **Loudness** slider (0 to 24 dB, starting at the camera's default and saying where it comes from) that is sent with the next unmute only, plus "Save for this camera", which stores the value as the camera's `talk_gain_db` through the config save (`api/talk.ts` `saveCameraTalkGain`); a change while unmuted takes effect at the next unmute. Viewers see neither. A refusal shows the hub's reason and how long to wait. While the hub has no Blink client the snapshot answer is a plain note, not an error. | everyone |
| Events (`/events`) | Newest first, cursor paging ("Load more"), filters for camera, kind, date range (days in the hub's zone), reviewed, pinned, what was seen (Person / Vehicle / Animal chips) and Unread. Filters live in the address, so a link reproduces the view. Rows show label badges, and unread ones are marked (accent edge, "Unread"). "Mark all reviewed" sets this user's read watermark (`POST /events/mark-all-reviewed`). | everyone |
| Timeline (`/timeline`) | Every camera in a row over one time axis; a bar per event, coloured by what happened; drag across the bars to zoom, hover for a preview, click to see the picture and play the clip; Export to a USB drive (admins). See "Timeline" below. | everyone (Export: admins) |
| Event (`/events/:id`) | Clip player (HTTP Range), stills strip with a larger view, download, mark reviewed. **What was seen**: the detector's labels and, on the best still, a box round each thing it counted (the hub's fractions). **Alerts**: what each rule did with the event, announced or held back with the reason in plain words and each target's delivery ("why was I not told"). Pin and delete for admins. | everyone |
| System (`/system`) | Hub version and uptime, time zone, share and library usage, each display (online, last contact, drive state as reported, card, Wi-Fi, firmware), Blink state, the hub log (system events). Admins: retention clean-up, Blink sign-in. | everyone |
| Settings > Cameras (`/settings`) | The camera list in plain controls: name, name in the Blink app, kind (camera or doorbell), show or hide, order, which cameras get one of each display's 4 tiles, talk loudness ("As all cameras (+N dB)" or the camera's own on a 0-24 dB slider, `talk_gain_db`), remove, and add a camera before its first clip. One save; the display follows within seconds. Help on adding a camera to Blink (the Blink app's QR code scan). | admins |
| Settings > Alerts (`/settings/alerts`) | Detector status and the hourly send count (a warning when label rules exist but the detector is unavailable); **targets** (add with a service form that builds the Apprise address in the browser, "Send test", replace address, turn off, remove); **rules** (name, cameras, labels, time windows, cooldowns, tell the app and/or targets, which targets, title and message templates with the allowed names, "Person at any camera" template); **snooze** (all, one camera or one rule; 30 min, 1 h, 4 h, clear). | admins |
| Settings, other tabs | All settings (`/settings/config`): configuration editor generated from the hub's JSON Schema, with history and going back to a version; Displays (add, new key, remove, send a command); Secrets (names only; set and delete). | admins |

Roles (2026-11-28, `kents_plan_v02.md` 2.2): `viewer < family < admin`, mirrored in `lib/roles.ts` (`NEEDS`,
`can`, `atLeast`) and offered by the session as `can('pin')` and the `<Can what="pin">` wrapper (`AdminOnly` stays).
Family members also get "Refresh snapshot", Pin, Export, talk in live view and **Snooze** in the bell menu (all alerts,
1 or 4 hours); delete and Settings stay for admins. Settings > **People** (admins) lists `system.people` (display name,
id, sign-in names, role; add, edit, remove with the hub's checks mirrored in the page); System > **Activity** (admins)
shows the hub's audit log (`GET /audit`) with Who and What filters and "Older". Names from People replace sign-in
names in the header, "Reviewed by" and the snoozes. Everything hidden is also refused by the hub (403
`family_required`, `admin_required`); a change from another origin gets 403 `bad_origin`.

### Times

Every time on screen is in the hub's zone (`system.timezone`, `Australia/Brisbane`), never the
browser's. Events carry `start_local`; other times are formatted with `Intl` in that zone. The date
filter turns a day in that zone into an epoch range for the hub.

### Live updates

One WebSocket to `/api/v1/ws` for the whole app. A new event is fetched and put into an open list
in its place; `event_updated` refreshes or removes it; stills, devices, configuration and Blink
state messages refresh what shows them. The hub's messages are hints, so after a reconnect
(back-off 1, 2, 5, 10, 30 s with jitter; a link silent for 75 s counts as dead) the pages refetch.
The header shows "Live" or "Reconnecting".

### Alerts in the app

`state/alerts.tsx` (`AlertsProvider`, inside the session, around the routes) listens to the one socket
and owns: the unread count from `GET /alerts/state` (read again on `alert`, `doorbell`,
`event_updated` analysis / reviewed / deleted, a reconnect, and when the tab gets focus; an alert also
adds one at once), the toasts, the tile highlights, the sound and desktop-notification settings, and
the "Sign in again" notice. The pure parts are in `lib/alerts.ts` (reducers, plain-word texts, the
detector record) and `lib/chime.ts` (WebAudio).

- **Nav badge and title:** unread events with severity alert for this user, on the Events link, and
  `(3) Blink hub` in the tab title (`99+` above 99).
- **Toast** (`components/Toasts.tsx`): the event's own still (`/stills/{id}`), the hub's title, camera,
  label and age, a link to the event; newest first, four at most, a repeat of an event replaces its
  toast, 10 s (20 s for a doorbell), paused while the pointer or focus is on it; in an `aria-live`
  region that exists before the first alert. It slides in unless the person asked for reduced motion.
- **Sound:** two rising notes, a "ding-dong" for a doorbell press, made with WebAudio (no file).
  Browsers keep a page silent until the person has used it, so an "Enable sound" button shows in the
  top bar until the first click, key press or tap anywhere (which unlocks the audio by itself). The bell
  menu in the top bar (everyone) turns the sound off or on for this browser, plays a test, and has the
  desktop-notification switch. Both are remembered in `localStorage` (guarded: private windows and
  blocked storage just forget).
- **Desktop notification:** opt-in; the browser's permission question is asked only when the person
  ticks the box, never on its own. It shows only while the tab is hidden or unfocused, and only while
  a tab is open (no service worker, no push).
- **Expired sign-in:** while the socket is down the page asks `GET /me` after 3 s and every 30 s; a 401
  (or an answer that is not the session) shows a persistent "Sign in again" notice with a reload
  button, and it goes when the socket is back. A refused `/alerts/state` shows it too.
- **Dashboard highlight (FR-WEB-17, FR-SUM-13):** three kinds mark a camera's tile, strongest first. A **doorbell
  press** (`doorbell` message, or an `alert` of kind doorbell): green border (`--ok`) and a round bell top right
  with a short pulse (none under `prefers-reduced-motion`). **Immediate movement** (`motion` message): the same
  green border, the pill "Movement" and its age; no toast, no sound. A **fresh clip** (`event` with `kind` motion,
  `src` "clip", `fresh` true): a light yellow border (`--hl-yellow`, #F2E27A) and the pill "Clip · Movement"; a
  rule `alert` for it keeps the yellow and puts the label or title in the pill, and toasts and sounds as before.
  All 6 px, inside the picture, 30 s by default, or the camera's own seconds from `hl` on `GET /cameras`
  (`bell_s`, `mov_s`, `clip_s`; 0 = off), which every viewer can read, so non-admins honour them. A weaker kind
  never replaces a stronger one that is on; the same or a stronger one restarts the time. Only live WebSocket
  messages mark a tile: a page opened later shows nothing from history (`last_alert` is no longer used for it).
  The overlays take no pointer events, stay out of the middle of the picture, and the meaning is also in text
  (the bell's `aria-label`, the pill, and a visually hidden line). A click or tap on the tile (or its Events
  link) ends it, and the same event does not bring it back; a newer one shows it again. The live-view picture
  keeps the border (in the highlight's colour) while it is active. Logic: `lib/alerts.ts` (`highlightReducer`),
  wiring: `state/alerts.tsx`, drawing: `TileHighlight` in `pages/Dashboard.tsx`.
- **Doorbell press and live view (FR-WEB-28, FR-WEB-29):** live view is one overlay for the whole app
  (`components/LiveHost.tsx` in the layout; `state/alerts.tsx` holds which camera, one at a time), so it opens over
  whatever page is open. A doorbell toast has **Watch live** (the toast stays; a refusal shows in the view). The
  tile's bell takes no clicks, so a click on it reaches the picture and opens live view as before. The bell menu
  has **Open live view when the doorbell is pressed** (this browser, `localStorage` `blinkhub.alerts.autolive`,
  default off): when on, a doorbell message opens that camera's live view by itself if the page is visible
  (`document.visibilityState`), nothing is live, the press is under 30 s old and not a repeat inside the 30 s
  dedupe window (the alert for the same press included); a hidden tab gets the toast and sound only. The view
  says "Opened by the doorbell - closes in N s", counting `live_doorbell_s` (from `GET /me`, every role; 60 when an
  older hub omits it) from the first picture (or from a refusal or end shown without one), then closes and goes
  back to the address the page had when it opened. A click, tap or key inside the view shows "Staying open" and
  cancels that; Close / Stop and Escape work as before. The page only asks the hub (POST /live) like a tap would:
  the hub's open limit and rest time apply. Rules: `lib/doorbellLive.ts`; clock and texts: `LiveView` `autoClose`.
- **A press's picture** (hub `doorbell_shot.py`): the press's toast comes first, as text. When the hub has the
  picture (the doorbell's snapshot, or the clip's frame) it sends `event_updated` `stills`; a toast for that event
  that has no picture yet reads the event (`GET /events/{id}`) and shows it, without a second toast or a sound
  (toast action `still` in `lib/alerts.ts`). The event page shows it like any still; the follow-up message to an
  outside target is listed as "<target> (picture): sent" (`deliveryText`).
- **Health** (hub `health.py`, FR-WEB-31): a small shield in the header for every role (`HealthShield.tsx`): neutral
  when all is well or not known, amber or red otherwise, with a one-line tooltip, linking to the Health card at the top
  of the System page (`HealthCard.tsx`: every check with its level, sentence and since when). Both read `GET /health`
  (`state/health.ts`: again on a `health` message, a system event, a display or Blink change, a reconnect and every
  minute). A `health` message is a quiet toast (no sound, no count, no tile) that opens the card. Texts:
  `lib/health.ts`.

### Timeline

Requirements FR-WEB-18 to 27. Data: one `GET /timeline` for the range plus a quarter each side (typed in the
contract: compact rows, counts per camera, at most 5,000 rows with `truncated`), fetched again only when the range
leaves what is loaded, on a reconnect, and (debounced) when an `event`, `alert`, `doorbell` or `event_updated` for a
loaded event arrives. The pure parts are in `lib/timeline.ts` (range maths, address state, colour, ticks, clusters);
drawing and input in `components/TimelineChart.tsx`; the detail panel in `components/TimelineDetail.tsx` (it reuses
the event page's `Player` and `SeenPicture`); the page in `pages/Timeline.tsx`.

- **Colours** (`eventColour`, the only mapping): blue `--tl-blue` = a doorbell press (a tall marker with a bell),
  green `--tl-green` (= `--ok`) = an alert rule fired, yellow `--tl-yellow` (= `--hl-yellow`) = something detected
  without an alert, grey `--tl-grey` = nothing found or not analysed. Clusters take the strongest colour (doorbell >
  alert > something seen > nothing), are striped and show a count.
- **Drawing:** absolutely positioned `<button>`s in plain divs, no chart library and no canvas. Clustering keeps a row
  to a few hundred elements whatever the number of events (bars under 3 px or overlapping merge), and real buttons give
  focus, Enter and screen-reader names (`Person at Driveway, 18:03:12, 10 s`). With about 2,000 events the e2e run saw
  no long task over 400 ms while dragging and zooming.
- **Mouse:** drag across the bars = select and zoom (Esc cancels); Shift+drag or middle-drag = pan; **Ctrl+wheel**
  (and a trackpad pinch, which browsers send as Ctrl+wheel) = zoom around the pointer; sideways scrolling or Shift+wheel
  = pan; a plain wheel scrolls the page as usual (a hint says how to zoom), so the page never traps the wheel; double-click
  = zoom out; "↶ Back" = the previous range (20 kept).
- **Touch:** one finger dragging sideways selects and zooms (`touch-action: pan-y`, so vertical scrolling still works);
  two fingers pan and pinch; a tap selects (a wider tolerance than the mouse).
- **Keyboard:** on the timeline ←/→ pan (Shift: half a screen), + and − zoom; Tab reaches one bar per row, arrow keys
  go from bar to bar and row to row, Enter shows it (or zooms into a cluster).
- **Address:** `last=6h` follows now; `from=2026-11-28T06:00&to=...` (wall time in the hub's zone) is a fixed range;
  `hide`, `what`, `colour` and `ev` (the selected event) as well. Default: the last 24 h, following now.
- **Phone:** inputs stack, the name column narrows, the detail panel is a bottom sheet; no sideways page scroll at 380 px.

**Export** (`components/ExportDialog.tsx`, `lib/export.ts`; requirements FR-WEB-26, 27): the "Export…" button (admins;
`EXPORT_ROLES` mirrors the hub's single list) opens a dialog with the range and shown cameras, a still option, and the
count and size from `GET /export/plan`. Above 5 GB a box must be ticked; over `system.export.max_gb` it cannot start.
"Save to a folder…" (only where `showDirectoryPicker` exists: Chrome and Edge on a computer) writes each file into the
chosen folder as it downloads (`writeToFolder`: progress, Cancel, files already there with the same size skipped so a
second run resumes; `export.csv` and `index.html` come from the plan) and then reports to `POST /export/log`.
"Download ZIP" is a plain link to `GET /export.zip`, which the hub streams; the hub logs it itself.

### Cameras page

Edits `system.cameras` and each display's `summary_cameras` and nothing else, with the same merge
patch and `If-Match` as the editor below. Rules (`src/lib/cameras.ts`, mirrored from the hub's
`sm2.py` and `config.camera_for_clip`):

- A clip is filed under the camera whose Blink name matches the name in its file name, compared on
  letters and digits only. Two cameras with the same Blink name are refused; a new camera whose
  Blink name an existing camera already claims is refused with that camera's name.
- New ids are made the hub's way (`camera_id_for`, then `_2`, `_3`); the id is also the camera's
  folder on the share and never changes.
- A display's tiles are stored as an empty list while they are the automatic choice (the first 4
  shown cameras in order), so a new camera still gets a free tile by itself; a hand-picked set is
  stored in camera order. Hiding a camera takes its tile away.
- A newer version while editing (a new camera's first clip, or another admin): my edits stay, the
  new cameras are added, removed ones go. The page ignores the announcement of its own save, which
  can arrive before the save's answer.

### Configuration editor

A small renderer of its own (`src/components/SchemaForm.tsx`, `src/lib/schema.ts`) rather than a
JSON-Schema form library: the hub's schema is regular (objects, lists of objects, maps keyed by
display id, enums, nullable values), and plain labels, help text from the schema's descriptions,
sections that open on errors and inline checks read better than a generic form. Polygons and other
shapes it does not know are edited as JSON.

- Save sends a JSON merge patch (RFC 7396) of only what changed, with `If-Match`.
- 412 (someone else saved first): the page loads the newer version, says so, lists my changes and
  offers "Put my changes back" on top of it. A `config_changed` message while I edit says the same
  before I press Save.
- 422: the hub's errors are shown next to their fields (by `loc`) and listed at the top. The form
  checks types, ranges, patterns and required fields before sending.
- History lists the kept versions; "Show changes" compares one with the current version; "Go back
  to this" rolls back (saved as a new version).

## Phone app and notifications

`kents_plan_v02.md` section 1, requirements FR-APP-01 to 13. Built 2026-11-28 against fakes; not yet tried on
a real phone behind the real sign-in proxy.

**Installing.** `public/manifest.webmanifest` (standalone, start and scope `/`, the brand mark as icons:
`public/icons/`, drawn by `scripts/make-icons.py`) is linked with `crossorigin="use-credentials"` because it
sits behind the sign-in proxy. Chrome on Android offers "Install app" (or "Add to home screen") from its menu;
where the browser offers it to the page (`beforeinstallprompt`), the bell menu and the Notifications page show
an "Install app" button. Once installed, the app opens full screen with its own icon.

**The service worker** (`src/sw/`) is hand-written and built by the `blink-sw` plugin in `vite.config.ts` into
one file, `dist/sw.js` (about 11 KB), after the app, with the list of built files and a version made from their
contents. It is registered from `main.tsx` in a built app only.

- install: keeps `/` (the app shell) and every built file under `blink-shell-<version>`; a shell that comes
  back redirected or not as HTML (signed out) fails the install, so the old version stays;
- page loads: network first (4 s), then the kept shell when there is no answer or the proxy says the hub is
  down (502, 503, 504). A redirect (the sign-in page) passes through and is never kept;
- pictures (`/events/*/thumb`, `/cameras/*/still`, `/stills/*`): network first, a copy kept in
  `blink-thumbs-v1`, at most about 30 MB, least recently used out (`lib/offline/thumbs.ts`);
- the API's JSON is never touched by the worker; the page keeps its own copy (below);
- a new version waits until the person presses "Reload" in the strip under the header.

The decisions are plain functions (`sw/logic.ts`, `sw/handlers.ts`) tested with mocked events
(`sw/sw.test.ts`).

**Offline.** `src/lib/offline/` is a thin data layer over a small IndexedDB wrapper (`idb.ts`, no library):

- `reads.ts`: the reads in `api/endpoints.ts` for `me`, `cameras`, the first page of `events`, one `event`
  (the last 200 opened) and the Timeline's range go to the hub first; the answer is kept for the signed-in
  person; when the hub cannot be reached the kept copy is shown and the strip under the header says
  "Offline ... as of HH:MM". Clips and live view say they need the hub.
- `outbox.ts`, `actions.ts`: mark reviewed, mark all reviewed and snooze taken offline are kept and sent in
  order later ("Waiting to send (n)"); a 4xx drops one and says why.
- A sign-in that ran out (the proxy's redirect, its HTML page, or 401; `api/client.ts` uses
  `redirect: 'manual'`) shows "Sign in again", never "offline". Then, and when another person signs in on the
  device, everything kept is cleared (`store.ts`); "Forget data on this device" on the Notifications page does
  the same.

**Notifications.** The Notifications page (bell menu, or Alerts in the phone's bottom bar) shows this device's
state and asks the browser for permission only when "Turn on notifications on this device" is pressed. The app
subscribes with the hub's public key (`GET /push/key`) and gives the subscription to the hub
(`POST /push/subs`); it checks in again on every start. Each person chooses kinds, cameras and quiet hours
(`PUT /me/prefs`), and can rename, mute or remove their devices; admins see everyone's devices. A notification
has Open and Snooze 1 hour (the camera, through `POST /alerts/snooze` with the person's session; if the session
ran out the app opens instead; with no hub the snooze waits in the outbox). The worker keeps the last 50
notifications for the list on the page, readable offline.

**Privacy: what leaves the house.** Only an encrypted push message (under 3 KB: title, short text, event id,
camera id, time) goes through the browser maker's push service (Google's for Chrome on Android); the service
cannot read it. The notification's picture is fetched by the phone from the hub itself, through a signed link
that works for 10 minutes for that one thumbnail. No account with Google or anyone else is needed; the hub signs
with its own key pair (hub README, "Phone notifications").

**Phone layout.** At 640 px and narrower a bottom bar (Cameras, Timeline, Events, Alerts, More) replaces the
top navigation, within thumb reach and above the gesture area (safe-area insets); buttons are at least 44 px
high; the "Enable sound" button is hidden (the first tap enables sound anyway, and a button that vanished on
that tap moved the page under the finger); the bell menu opens across the screen. Chosen over a better top bar
because the three pages the family uses are then one tap away with the thumb. Screenshots 60 to 71 in
`_e2e/shots` (`e2e/pwa.spec.ts`).

## Develop

Needs Node 22.12 or newer (built with Node 24 and npm 12). Start the hub as in its README, with
`BLINK_HUB_TRUSTED_PROXIES=127.0.0.1/32` so it accepts the dev server as the proxy, then:

```sh
cd src/blink_controller/webapp
npm ci
npm run dev                         # http://127.0.0.1:5173, as admin
BLINK_DEV_ROLE=viewer npm run dev   # as a viewer
```

PowerShell: `$env:BLINK_DEV_ROLE = "viewer"; npm run dev`.

The dev server (Vite) proxies `/api`, HTTP and WebSocket, to the hub's web listener
(`BLINK_DEV_HUB`, default `http://127.0.0.1:8781`) and adds `Remote-User` (`BLINK_DEV_USER`,
default `dev`), `Remote-Name` and `Remote-Role` (`BLINK_DEV_ROLE`, default `admin`). This is in
`vite.config.ts` only and never reaches the build.

## Build and serve

```sh
npm run build     # contract check, type check, then dist/
```

Point the hub at the result: `BLINK_HUB_WEB_DIST=<path>/webapp/dist`. The hub serves the files,
answers deep links such as `/events/<id>` with `index.html`, and keeps `/api/...` for the API. The
build is self-contained: system fonts, no CDN, no analytics.

## Scripts

| Script | Does |
|---|---|
| `npm run dev` | Development server with the hub proxy |
| `npm run build` | `check:api`, `typecheck`, then `vite build` into `dist/` |
| `npm run gen:api` | Regenerate `src/api/generated/` from `../contract/` (web API, WebSocket messages, config schema) |
| `npm run check:api` | Fail when the generated types are older than the contract |
| `npm run typecheck` | `tsc` for the app and for the config/e2e files |
| `npm test` | Unit and component tests (Vitest, jsdom), run in the `America/New_York` zone on purpose. On Windows run it from PowerShell in a Windows-style path, not from Git Bash with a `/x/...` path (every suite fails otherwise) |
| `npm run e2e` | End-to-end tests against a real hub (below) |
| `npm run licenses` | List runtime packages and licences; fails on anything outside MIT/BSD/ISC/Apache-2.0 |

### Contract types

`src/api/generated/*.ts` come from `../contract/` through `openapi-typescript`; the two JSON
Schema files are wrapped as OpenAPI components first. `src/api/client.ts` types every call by path,
method, path and query parameters and JSON body from them, so a route the hub renames or a
parameter it changes is a type error. After the hub runs `tools/export_contract.py`, run
`npm run gen:api` and fix what `tsc` reports.

Most web responses are declared in the contract as "an object", so their shapes are written by hand
in `src/api/types.ts` (from `hub/blink_hub/api_web.py`, `events.py`, `devices.py`); see "Hub gaps".

### End-to-end tests

```sh
npm run build
npm run e2e                     # Playwright's Chromium (npx playwright install chromium once)
E2E_CHANNEL=msedge npm run e2e  # or an installed Edge / Chrome
```

`e2e/global-setup.ts` starts a hub from `../hub` with `uv run blink-hub`: both listeners on
127.0.0.1 (ports 18780/18781), fresh folders under `_e2e/run-*/` (git-ignored), a display key,
`BLINK_HUB_WEB_DIST=dist`. It builds a fake card with `tools/make_fake_card.py` and runs
`tools/sim_display.py` once. Two small reverse proxies (`e2e/proxy.ts`, ports 18791 viewer and
18792 admin) stand in for Pangolin: they drop any `Remote-*` header from the browser and add the
identity to every request, the WebSocket upgrade and downloads included. The tests cover the hub
serving the app and deep links, the dashboard, events in hub time, clip playback and download,
"reviewed", a new clip arriving live, a configuration round trip with a 412, history, adding a
display and using its key, Blink "not set up", clean-up, secrets, and viewers seeing no admin
controls, at desktop and phone sizes. `e2e/n1-alerts.spec.ts` (runs after it) covers N1a with the
real hub: a target (a raw Apprise `json://` address on a listener the test opens on 127.0.0.1, so
nothing leaves the machine) and an "any movement" rule are added through the pages, "Send test" reaches
the listener, a new clip makes the toast, the tile highlight (border width, size, note width, click
through), the unread count and title, a page opened later still shows the highlight, a second clip in the
cooldown is held back and the event page says so, "Mark all reviewed" per user, the Events filters, and
removing the rule and target again. The hub there has no detection model, so label rules are covered by
the unit tests only. `e2e/timeline.spec.ts` (runs last: it adds events) fills the hub with about nine days of made-up
events (`hub/tools/seed_timeline.py`, ~1,900 events borrowing the fake card's clips and pictures), then drags to zoom,
cancels with Esc, zooms with Ctrl+wheel, goes Back, reopens the link, hovers, clicks, plays the clip, walks earlier and
later, types dates, uses the presets and clusters, sees a new clip arrive live, exports a ZIP and checks it with Python,
and uses the phone layout with real touch input (screenshots 23 to 31). `e2e/doorbell-live.spec.ts` plays the hub's part
where Blink would be (doorbell and live messages on the page's socket, POST /live answered, a silent video socket):
press, toast, Watch live; then the bell-menu switch, a press opening live view on Events, the countdown from the
picture (`system.live.doorbell_s` set to 15 through the real config API and read by a viewer on `/me`), Back moving
the page underneath, the view closing by itself and the page back on Events, and no second open for a repeat press
(screenshots 32 to 36). `e2e/health-doorbell.spec.ts` checks `GET /health` as a viewer, the shield's colour and
tooltip, the Health card through the shield's link, a quiet health notice played on the page's socket, and a press
whose toast shows text first and then the picture once `event_updated` `stills` arrives (the press's event answered
by the test with a real still from the hub; screenshots 40 to 44). The global setup switches health alerts off
(`system.health.enabled`): their first round, a minute after the start, would otherwise land on whatever page and
target a test has open (the hub's alert logic is tested in `hub/tests/test_health.py`). `e2e/roles.spec.ts` covers the roles and the hub's defences: the security headers on every kind
of answer, a family member (snapshot, bell-menu snooze, pin, export button; delete and the audit log refused by the
hub), a viewer (none of these offered, and each refused by the hub when asked from the page), a page on another origin
whose request through the admin's proxy the hub refuses (and logs), and People plus Activity (screenshots 50 to 55).
A third proxy (port 18793) signs in as family; the proxies keep the browser's `Host`, as Pangolin does, for the Origin
rule. Every page runs under the hub's Content-Security-Policy: `e2e/hub.ts` `watch()` turns each
`securitypolicyviolation`, script error and console error into a failure.
`e2e/pwa.spec.ts` covers the installable app: the manifest and worker served right, the worker
taking control, an offline reload showing Home and Timeline from the device with the banner and the pictures, an
action taken offline waiting and replaying in order, and the Notifications page. The page's `PushManager` is
replaced by a stand-in whose subscription points at a fake push service the test starts on 127.0.0.1 (the hub
accepts it only because the e2e hub runs with `BLINK_HUB_WEBPUSH_TEST_HOSTS=127.0.0.1`), so "Send a test" reaches
that fake, and a push is simulated by handing it straight to the worker over the DevTools protocol
(`ServiceWorker.deliverPushMessage`). That does NOT prove that a browser vendor's push service delivers the hub's
message, that the browser decrypts it, that a locked phone shows it, or that its picture loads there (screenshots
60 to 71). Screenshots go to `_e2e/shots/` (or
`E2E_SHOTS`). The teardown stops the hub. Clip playback needs H.264: run with `E2E_CHANNEL=msedge` (or chrome).

## Layout

```
src/
  api/          generated/ (from the contract), client.ts (typed fetch), endpoints.ts (every call),
                live.ts (the WebSocket), types.ts
  lib/          time.ts (hub-zone formatting), events.ts (filters, list merge), mergePatch.ts,
                schema.ts (reading the config schema), format.ts
  state/        session (who am I, role, zone), live (socket context), cameras, useResource,
                alerts (unread, toasts, highlight, sound, desktop, sign-in notice), configDoc
                (merge patch with If-Match, one retry on 412)
  components/   Layout, SchemaForm, BlinkPanel, DeviceCard, ui, Toasts, BellIcon, BottomNav (phones),
                OfflineBanner (offline, waiting to send, sign in again, new version), AppMenuItems
  sw/           the service worker (sw.ts), its decisions (logic.ts, handlers.ts), register.ts (page side)
  lib/offline/  idb.ts, reads.ts (cache then network), outbox.ts, actions.ts, store.ts (clearing),
                thumbs.ts (picture cache), notes.ts (notifications received), status.ts
  state/        also push (this device's notifications, install offer) and offline (status, replay)
  pages/        Dashboard, Events, EventView, Timeline, System, Later, settings/* (Alerts among them)
  lib/          also alerts (toasts, highlight, detector record, words), chime (WebAudio, saved
                settings), alertTargets (service forms to Apprise addresses), alertRules (rule drafts)
  test/         component tests with a fake hub and a fake socket (a fake AudioContext in audio.ts)
e2e/            Playwright: global setup/teardown, proxy, spec
scripts/        gen-api-types.mjs, licenses.mjs, make-icons.py (the app icons, with the hub's Pillow)
```

## Dependencies

Exact versions, locked in `package-lock.json`.

Runtime (what is in `dist/`):

| Package | Version | Licence |
|---|---|---|
| mpegts.js (live view, its own lazily loaded chunk) | 1.8.2 | Apache-2.0 |
| es6-promise (mpegts.js) | 4.2.8 | MIT |
| react | 19.3.1 | MIT |
| react-dom | 19.3.1 | MIT |
| scheduler (react-dom) | 0.28.0 | MIT |
| react-router | 8.5.1 | MIT |
| @remix-run/route-pattern (react-router) | 0.22.1 | MIT |
| cookie-es (react-router) | 3.1.1 | MIT |

`npm ls --omit=dev` also lists `@types/react`, `@types/react-dom` and `csstype` (MIT), react-router's
type-only peers; nothing of them is bundled.

Development only: vite 8.3.6, @vitejs/plugin-react 6.2.1, vitest 5.1.0, jsdom 31.0.0,
@testing-library/react 16.3.3, /dom 10.4.2, /jest-dom 7.0.1, /user-event 14.6.8,
openapi-typescript 7.13.0, @types/node 24.19.2, fake-indexeddb 6.2.8 (the offline layer's tests) (MIT); typescript 5.9.3 and @playwright/test 1.65.0
(Apache-2.0). TypeScript stays on 5.9 because openapi-typescript 7 asks for TypeScript 5.

## Not checked by a person on a real browser

Automated tests cover the logic, the markup and a headless Chromium against the real hub. Nobody
has yet checked: that the alert sound is **audible** and pleasant (the tests see only which notes
are scheduled); the real **desktop-notification** permission prompt and a notification shown by the
operating system (headless Chromium reports "denied" whatever is granted; the tests use a stand-in
`Notification`); what **Pangolin** actually answers when a sign-in has expired (the "Sign in again"
notice reacts to a 401 or to an answer that is not the session; a cross-origin redirect would look
like "hub cannot be reached" and shows nothing); the tile highlight and toast on a **real phone** and
in **Safari**; the "Enable sound" gate on iOS; and the detector's labels and boxes on real clips (the
test hub has no model). Look at the screenshots in `_e2e/shots/` (13 to 19) after a run. The Timeline has not been
tried with a real trackpad pinch, on a real phone or in Safari, nor with Kent's real data (only with made-up events);
the export's folder writer has run only against a fake folder (the e2e test checks the ZIP path), and a ZIP over 4 GB
has not been made (ZIP64 is tested with a lowered limit). The doorbell live view (Watch live, auto-open, its countdown)
has only run against a fake POST /live and a silent video socket: never with a real press, a real camera waking, or a
real refusal from Blink. The installable app and its notifications have not been installed on a real phone, have
not run behind the real sign-in proxy, and no real push message has arrived (the tests use a fake push service and
hand pushes straight to the worker); whether the notification's picture loads on the phone, how long the proxy's
session lasts there and what Android's battery saving does to delivery are not known yet.

## Hub gaps

Things the web app would use that the hub does not offer yet (not added by the web app):

- **Highlight times for viewers.** (Fixed 2026-11-28: each camera's `hl` is on `GET /cameras`, which viewers read.)
- **`doorbell` message members.** The contract gives `doorbell` only `camera` and `ts`; the web app
  accepts `event`, `label` and `title` on it if the hub adds them, and shows the bell without a note
  until then (the note arrives with the `alert` for the same press).
- **Alerts routes are free-form in the contract** (`/alerts`, `/alerts/state`, snooze answers, the test
  answer, mark-all): their shapes are written by hand in `src/api/types.ts`.

- Most web responses are free-form in the contract (`additionalProperties: true`): cameras, events,
  event, system, devices, config, history, secrets, sweep. `response_model`s would let the web app
  generate these types too.
- Error bodies are not in the contract: it documents FastAPI's 422 `HTTPValidationError`, while the
  hub answers `{"error", "detail", "errors"}`, and 401/403/404/409/412/428/503 are not listed.
  `PATCH /config` has no request body in the contract (merge patch).
- `POST /blink/login/start` returns an untyped object; the UI looks for an `https` address under
  `url`, `auth_url`, `authorize_url`, `login_url`, `redirect_url` or `sign_in_url`.
- No arm/disarm route (FR-WEB-11 "arm/disarm"); `caps.arm` exists.
- Config history has no author or summary per version (the hub logs the actor only).
- Display command results are not pushed; the page refreshes the display list after a command and
  every 30 s on the System page.
- The hub's Docker image neither builds nor contains the web app; `BLINK_HUB_WEB_DIST` needs a
  `dist/` mounted or copied in (a multi-stage Dockerfile would do it).
- Serving: a missing `/assets/...` file answers `index.html` (200) rather than 404, and hashed
  assets get no long `Cache-Control`. Harmless with today's single bundle.
