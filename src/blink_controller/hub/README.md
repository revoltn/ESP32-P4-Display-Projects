# blink-hub

The server side of blink_controller. The display (the Sync Module 2's USB drive) uploads each
finished motion clip here over HTTP on the LAN; the hub checks it, files it on the share, extracts
stills, records an event and tells the displays and web pages. It also owns the shared
configuration and serves the web app's API behind the reverse proxy.

Design: [technical approach](../docs/technical_approach_v01.md) sections 4 and 5;
requirements: [requirements](../docs/requirements_v01.md). The device contract generated from this
code is in [../contract/](../contract/).

Status: milestone M1 (clip pump, stills, events, device API) plus the M2 foundations (config
document, web API, proxy login, retention), and the Blink client: sign-in from the web app, camera
status and Blink's camera list every 2 minutes, on-request snapshots (`blink_cloud.py`, see "Blink"
below), live view (M3, `live.py`) and experimental talk from the browser (`talk.py`). N1a
(2026-11-28) adds object detection, alert rules and Apprise notifications: see "Detection and
alerts (N1a)" below. Blink push (spike H4, 2026-11-28) is built and tested against fakes only, off by
default, and has not run against Blink or Google: see "Blink push (spike H4)" below. Health alerts and the
firmware upload route are still to do (end of the alerts section).

## Layout

| Module | Job |
|---|---|
| `settings.py` | Deployment settings from `BLINK_HUB_*` environment variables |
| `hub.py`, `server.py`, `__main__.py` | Wiring; two uvicorn listeners in one process |
| `api_device.py` | Device listener: what a display calls (`X-Device-Id` + `X-Api-Key`) |
| `api_web.py` | Web listener: what the web app calls (proxy identity headers) |
| `api_common.py` | Error shape, ETags, still responses, the events socket pump |
| `auth.py` | Trusted-proxy check, identity headers, the ordered roles (`viewer < family < admin`), people, break-glass |
| `access.py` | The one role dependency (`Require`, `Viewer`/`Family`/`Admin`) every web route declares, and the audit trail it fills |
| `websec.py` | The Origin rule (CSRF) and the security headers (CSP and friends) of the web listener |
| `audit.py` | The `audit` table: sign-ins, role changes and every change made through the web API |
| `devices.py` | Display registry, keys, heartbeat, health, commands |
| `ingest.py` | Clip query, resumable upload, checks, filing, crash recovery |
| `sm2.py` | Parsing the Sync Module's paths (both layouts, time from the path as UTC) |
| `media.py`, `ffmpeg.py` | Stills, thumbnails, sized and rotated renditions; ffmpeg/ffprobe calls |
| `pipeline.py` | Ordered post-ingest stages (stills here, then detection and alerts), newest clip first, one outbox of messages sent after the last stage |
| `detection.py`, `detect.py`, `detect_worker.py`, `models.py` | Labels for what moved: the stage, the pure rules, the detector's child process and the model's pinned spec |
| `zones.py` | Polygons: bottom-centre anchor, `include` and `ignore` zones |
| `alerts.py`, `notify.py` | Rule matching and holding back, the alert rows and snoozes; sending through Apprise with retries |
| `events.py`, `messages.py` | Event records (also the timeline's compact rows), the in-process bus, WebSocket message models |
| `export.py` | Export to a USB drive: the plan (files, sizes, hashes, `export.csv`, `index.html`) and the streamed ZIP; `EXPORT_ROLES` |
| `config.py`, `config_models.py` | `config.json` on the share, schema, history, hand edits; private secrets |
| `retention.py` | Pruning the share by age and size cap |
| `blink.py` | The one Blink interface, and a "not configured" implementation |
| `push.py`, `../blink_push/` | Blink push (spike H4): the hub's supervisor, event making and receipts; and the child process that talks only to Google |
| `doorbell_shot.py` | A doorbell press with a picture: the snapshot at a press, the clip-frame fallback (the pipeline's last stage), the one `picture` follow-up |
| `health.py` | The health watch: pure checks, the minute task, one alert per change of level, `push_marks` |
| `blink_cloud.py`, `blink_guard.py` | The Blink client (madmachinations' client, vendored in `_vendor/` with its licence and provenance) and the request guard in front of it |
| `db.py`, `ids.py`, `tzrule.py` | SQLite (WAL), ids, POSIX TZ rules for the displays |
| `tools/` | Fake card, display simulator (the firmware's reference), contract export, `detect_replay.py` (label report over clips on a share), `seed_timeline.py` (fills a throw-away test hub with ~9 days of made-up events for the web app's timeline tests; never for a real hub) |

## Run it natively

Needs [uv](https://docs.astral.sh/uv/) and `ffmpeg` / `ffprobe` on the `PATH`. uv fetches Python
3.12 and the exact versions in `uv.lock`.

```sh
cd src/blink_controller/hub
uv sync
# Always set both folders: the defaults (/share, /data) are the container's mounts.
export BLINK_HUB_SHARE_DIR=$PWD/_run/share BLINK_HUB_DATA_DIR=$PWD/_run/data
export BLINK_HUB_DEVICE_KEYS=display-1:change-me-123
export BLINK_HUB_TRUSTED_PROXIES=127.0.0.1/32     # lets a local browser tool act as the proxy
uv run blink-hub                                  # device listener :8780, web listener :8781
```

PowerShell: `$env:BLINK_HUB_SHARE_DIR = "$PWD\_run\share"` and so on. `uv run blink-hub --help`
lists every variable. `_run/`, `_card/` and other `_*` folders are ignored by git.

A request on the web listener needs the proxy's headers, for example
`curl -H "Remote-User: me" -H "Remote-Role: admin" http://127.0.0.1:8781/api/v1/system`.

## Tests

```sh
uv run pytest            # about 3 minutes; builds a fake card with ffmpeg once per run
uv run pytest -k ingest  # a subset
```

The suites: `test_ingest` (exactly once, resume, idempotence, corrupt clips, crash recovery, time
zones), `test_auth` (proxy trust, roles, device keys, header spellings), `test_config`,
`test_media` (stills, display-ready JPEGs, rotation), `test_web_api` (the web app's calls and the
events sockets), `test_retention`, `test_sm2_and_tz`, `test_contract`, and for N1a `test_detect` (the
pure detection rules and zones), `test_detection` (the stage with a fake detector, the child process
with a stand-in, queue and message order), `test_alerts` (rules, schedules, holding back, the service),
`test_notify` (the real Apprise against a listener on 127.0.0.1), `test_alerts_web` (routes, unread per
user, label filters), `test_detect_replay`, and `test_detect_model` (the real model; skipped unless
`BLINK_HUB_TEST_MODEL` or `BLINK_HUB_MODELS_DIR` points at the file), and for H4 `test_push_child` (the child against
loopback stand-ins for Google's services) and `test_push` (the guard with the switches off and on, which Blink client
id is used, the service with a scripted child, press and clip de-duplication), and `test_timeline` (`GET /timeline`:
range overlap, colour inputs, cap, cameras filter, roles, the index the query walks) and `test_export` (plan, the ZIP
opened and checked, ZIP64, cap, roles, the log), `test_doorbell_picture` (a press's snapshot through the real
client against `fake_blink.py`: success, refusal, sign-out, live view, timeout, late snapshot, the clip-frame fallback,
the gap, the switch, one follow-up only), `test_health` (every check table-driven, one alert per change, restart,
snooze, the drive pushes, `GET /health`) and `test_webpush` (phone notifications against a fake push service on
127.0.0.1 that decrypts what the hub sent: keys, subscriptions and ownership, preferences, who gets what, payload,
lifetime and urgency, 404/410, retries and rest, the flood guard, the signed picture link, nothing secret in the log).

## Doorbell picture and health watch (2026-11-28)

- **A press with a picture** (`system.doorbell`: `snapshot` default on, `snapshot_timeout_s` 40, `clip_window_s` 120).
  The press's text alert goes out at once. Then the hub makes ONE Blink call, the same as the Refresh button:
  `BlinkClient.snapshot` (`POST .../doorbells/{id}/thumbnail`, the command poll, home-screen re-reads until the picture
  changes, the JPEG). At most once per camera per `system.snapshots.on_request_min_gap_s` (shared with the button),
  never while Blink is not ok or a live view of that camera is open. The picture becomes the press's still and goes to
  each target that got the text as one more delivery in the same alert row (`kind: "picture"`, "<title> - picture").
  Refused or timed out: the best frame of the clip that follows within 120 s (linked both ways) instead. One follow-up
  per press at most; `data.picture` on the press and `doorbell_picture` system events say what happened.
- **Health watch** (`system.health`, each check with its own `on` and threshold): checked every minute (first run a
  minute after the start), one alert per change of level among ok, warn and bad through the normal targets (rule
  `health:<check>`), a "recovered" alert when it clears, a quiet `health` message to pages and displays. The announced
  level per check is kept in `health_state`, so a restart does not alert again; snooze `all` holds it back.
  `GET /health` (every role) lists every check. Card space is `unknown` until the display reports `sd.free_mb`.
  Blink's `local_storage_usb_removed` / `..._inserted` pushes set the drive state; motion pushes and presses are kept
  14 days in `push_marks` for the no-clips check.

## Timeline and export (2026-11-28)

| Route | Purpose |
|---|---|
| `GET /timeline?from&to&camera&order&limit` | Any role. Camera events overlapping `[from, to)` (default the last 24 h; at most 31 days): `{since, until, now, timezone, cap, truncated, counts, events}`, each event `{id, camera, start, end, kind, source, labels [{label, score}] strongest first, analysis, alert, title, thumb, clip}`. At most 5,000 rows (`events.TIMELINE_CAP`), newest kept (oldest with `order=asc`); `counts` covers the whole range. A real response model, so the contract types it. One statement walks `events_kind` (or `events_camera` with cameras); labels, the fired alert and the clip come from lookups on existing keys (`event_labels` primary key, `alerts` `UNIQUE (event_id, rule_id)`, `clips.id`), so no index was added |
| `GET /export/plan?from&to&camera&stills&meta` | Family and admin (`export.EXPORT_ROLES`). The files of an export with sizes, clip SHA-256s and the web path to fetch each, totals, `cap_bytes` (`system.export.max_gb`, default 50) and `confirm_bytes` (5 GB); `meta=true` adds the text of `export.csv` and `index.html` for a folder export |
| `GET /export.zip?from&to&camera&stills` | Family and admin; audited. The export as one ZIP, streamed: `zipfile` on a non-seekable sink (data descriptors, ZIP64 where needed), stored, read 1 MB at a time, no temporary file. 413 above the cap. Logged as a system event `export` (who, range, cameras, count, bytes) |
| `POST /export/log` | Family and admin. The web app reports a folder export it wrote, for the same log |

Layout of an export: `<camera id>/<YYYY-MM-DD>/<HH-MM-SS>_<what>.mp4` in the hub's zone (`what` = doorbell, person,
vehicle, animal or movement; `_2` for a second clip in the same second), a `.webp` thumbnail beside each clip, a `.jpg`
still when asked, `export.csv` (UTF-8 with a byte-order mark, so spreadsheet programs read it) and `index.html`.

## Security of the web listener (2026-11-28)

Threat model, in ten lines:

1. The web listener is published only to the sign-in proxy; the proxy does passwords and second factors.
2. Identity headers count only from `webapp.trusted_proxies`; from anyone else they are not even read.
3. `X-Forwarded-*`, `Forwarded`, `X-Real-IP` never change who the peer is (uvicorn's `proxy_headers` is off).
4. A signed-in person can do only what their role allows; the hub enforces it on every route and socket.
5. A hostile web page in a signed-in person's browser cannot change anything: the Origin rule refuses it.
6. A hostile page cannot frame the app, sniff types or load foreign script: the security headers.
7. Secrets are write-only: no route returns a value, and the audit log never stores one.
8. Who did what is kept for 180 days in `audit`; break-glass use is always in it.
9. The display's listener is separate: device key only, and any `Remote-*` header is refused there.
10. Out of scope: a compromised proxy or server, and the LAN-only plain-HTTP device link (NFR-SEC-01).

Roles (kents_plan_v02 2.2), ordered, each with everything of the roles before it:

| Role | May |
|---|---|
| `viewer` | See cameras, the timeline, events and the digest; play and download clips; live view; mark reviewed; own notification settings |
| `family` | Also: snooze alerts, ask for a snapshot, pin (keep) a clip, export, talk through a camera; switch mode when modes exist; where things live: `GET /system` `storage` (paths and mount sources) and `share.network_path`, the displays' `ip` (in `GET /system` and `GET /devices`; null for a viewer), and `GET /devices/{id}/log` |
| `admin` | Everything: delete, rules, zones, cameras, people, displays, secrets, configuration, Blink sign-in, retention sweep, `GET /audit`, the talk variant and loudness overrides |

Where a role comes from, highest found wins: the proxy's `Remote-Role` mapped through `webapp.roles` (`admin`,
`family`, `viewer`, each a name or a list; the defaults are the same words), `webapp.users` (sign-in name or e-mail to
role), and `system.people`. Nothing found: `webapp.default_role` (`none` = 403, or `viewer`).

**Declaring a route's role.** Every route and WebSocket takes exactly one `access.Require`, normally through an alias
(`api_web.py`):

```python
@app.post(f"{P}/thing/{{thing_id}}/poke")
async def thing_poke(thing_id: str, user: Family) -> dict:   # Viewer (= User), Family or Admin
    note(reason="...")                                         # optional: extra audit fields, never a secret
```

For a GET that must be audited, or another action name or error word:
`Annotated[WebUser, Depends(Require("family", action="export_zip", audit=True))]`. A part of a request that needs
more than its route uses `demand(user, "family", "pinning")`. `create_web_app` ends with `check_routes`, which stops
the hub when a route has no `Require`; `tests/test_access.py` holds `EXPECTED_ROLES`, the table every route must match
(add a new route there), runs every route for every role, and checks that every POST, PUT, PATCH and DELETE leaves an
audit row. Audit rows are written by the gate (`ProxyAuth`) from what `Require` recorded: action = the route's function
name unless given, target = the path parameters, status = the answer's.

**People** (optional; readable names and roles in one place, edited on Settings, People):

```json
"system": { "people": [
  { "id": "parent1", "name": "Parent One", "logins": ["parent1", "parent1@example.org"], "role": "admin" },
  { "id": "kid1", "name": "Kid One", "logins": ["kid1@example.org"], "role": "family" }
] }
```

A sign-in name belongs to one person only (case does not matter). The display name is shown in the header, for the
reviewers of an event, the snoozes and the audit log; the sign-in name stays the identity everything is keyed by.

**Origins.** POST, PUT, PATCH, DELETE and WebSocket upgrades must come from the app's own address: the origin of
`webapp.public_url`, or the address the browser used (its `Origin` equals the request's `Host`, which the proxy keeps),
or `webapp.allowed_origins` (a list of `scheme://host[:port]`, for development). Otherwise 403 `bad_origin`, logged once
per origin. Programs that send neither `Origin` nor `Referer` (and no `Sec-Fetch-*`), such as curl with the break-glass
token, are not affected.

**Headers** on every answer: `Content-Security-Policy: default-src 'self'; script-src 'self' blob:; style-src 'self';
img-src 'self' data: blob:; media-src 'self' blob:; font-src 'self'; worker-src 'self'; manifest-src 'self'; frame-src
'none'; frame-ancestors 'none'; base-uri 'self'; form-action 'self'; object-src 'none'; connect-src 'self' ws://<host>
wss://<host>`, `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`, `Referrer-Policy: same-origin`,
`Permissions-Policy` (microphone for self; camera, location, payment, USB and the rest off),
`Cross-Origin-Opener-Policy` and `Cross-Origin-Resource-Policy: same-origin`. `Cache-Control`: `no-store` for API
answers that set none, the media routes' own `private, max-age=...`, `private, max-age=31536000, immutable` for
`/assets/`, `no-cache` for pages; `public` is never sent. (`blob:` in `script-src` is the talk microphone's
AudioWorklet; in `media-src`, live view's Media Source.)

**Audit.** `GET /audit?user&action&from&to&before&limit` (admin): newest first, `next` for the older page. Actions:
`sign_in` (a person's first request of the day in the hub's zone), `role_changed`, and each route's name
(`event_patch`, `event_delete`, `config_patch` with the changed `sections`, `secret_put` with the name only,
`alerts_snooze`, `export_zip`, `live_start`, `talk_start`, `device_cmd`, `retention_sweep`, ...). `ip` is the last
`X-Forwarded-For` entry the trusted proxy added, for reading only. Kept 180 days (`audit.KEEP_DAYS`).

**Break-glass** (`BLINK_HUB_BREAK_GLASS_TOKEN`, 16+ characters, empty = off): `Authorization: Bearer <token>` straight
to the web listener from an address that is NOT a trusted proxy and with no `Remote-*` header makes the caller the
admin `break-glass`. Through the proxy the token is ignored; with an identity header it is refused (401
`break_glass_refused`). Every break-glass request is audited and the hub warns at start while the variable is set.

## The display simulator

`tools/make_fake_card.py` builds a folder shaped like the Sync Module's drive: both folder layouts,
small H.264 + AAC clips made by ffmpeg, a `.tmp/` recording in progress, a `blink_backup/` folder,
a clip under 64 KiB and a truncated one. `tools/sim_display.py` behaves like the display: register,
fetch the config, open the events socket with the heartbeat, scan twice, apply the readiness rules,
ask the hub what it lacks, upload newest first with resume, then fetch the summary tiles.

```sh
uv run python tools/make_fake_card.py _card                       # 10 clips to upload, 4 to skip
uv run python tools/sim_display.py --key change-me-123 --card _card/volume --tiles _card/tiles
uv run python tools/sim_display.py --key change-me-123 --card _card/volume   # again: all held, 0 bytes
```

Faults: `--cut-after 150000 --cut-clips 3` drops the connection mid-upload (the hub's
`Upload-Offset` says where to resume); `--corrupt 2 --corrupt-mode flip|torn` sends damaged copies
first (the hub answers 422 and the clip is sent again). The JSON summary on stdout counts what
happened; `--settle` sets the gap between the two scans (default 10 s, as on the display).

`tools/display_protocol.py` (the HTTP and WebSocket calls) and `tools/card_scan.py` (the readiness
rules) are the executable reference for the firmware's uploader. They use only what the firmware
has: one request at a time with a streamed body, and one WebSocket.

## The contract

```sh
uv run python tools/export_contract.py          # rewrite ../contract/
uv run python tools/export_contract.py --check  # exit 1 when ../contract/ is out of date
```

`device-hub.openapi.yaml` (device listener), `ws-messages.schema.json` (all WebSocket messages),
`config.schema.json` (config.json) and `web-api.openapi.yaml` (web listener) are generated from the
code. `test_contract.py` fails when they drift.

## Deploy with Compose

The image holds the hub and the built web app (served from `/app/web`). Its build context is the
parent folder `src/blink_controller/`, so the web app and `contract/` are available;
`Dockerfile.dockerignore` lets only `hub/`, `webapp/` and `contract/` in. Built and run with
Docker Desktop on 2026-11-21: healthy, the display simulator filed 10 clips through it, and the web
app and its API answered on the web listener. Running on the home server since the same day: see
"Running on an Unraid server" below.

1. `cp .env.example .env` and set `BLINK_SHARE_DIR` to the folder on the host that the network
   share exposes (the container mounts it at `/share`), `BLINK_UID` / `BLINK_GID` to the owner of
   the share's files, and `BLINK_DATA_DIR` to a private folder.
2. Create the data folder owned by that user: `mkdir -p data && sudo chown 1000:1000 data`.
3. `docker compose up -d --build`, then `docker compose logs -f hub`.
4. First login. Either set `BLINK_HUB_BREAK_GLASS_TOKEN` (16+ characters) and call the web listener
   with `Authorization: Bearer <token>`, or set `BLINK_HUB_TRUSTED_PROXIES`. Put the proxy's
   address in `webapp.trusted_proxies` (web app, or edit `config/config.json` on the share), then
   remove the break-glass token and restart. The hub logs each refused untrusted address once,
   which shows the address the proxy really arrives from.
5. Point the reverse proxy at the web listener: `http://127.0.0.1:8781` from the host, or
   `http://172.20.0.10:8781` from a container on the `blink` network.
6. Add a display: `POST /api/v1/devices {"id": "display-1"}` returns its key once. Enter the hub
   address (`http://<server>:8780`), the id and the key on the display.

| Variable | Meaning |
|---|---|
| `BLINK_SHARE_DIR` | Host folder mounted at `/share` (Compose only) |
| `BLINK_DATA_DIR` | Host folder mounted at `/data`, private (Compose only) |
| `BLINK_HUB_SHARE_DIR`, `BLINK_HUB_DATA_DIR` | The same inside the hub process (container: `/share`, `/data`) |
| `BLINK_HUB_DEVICE_HOST` / `_PORT`, `BLINK_HUB_WEB_HOST` / `_PORT` | Listeners (`0.0.0.0`, 8780 and 8781) |
| `BLINK_HUB_DEFAULT_TIMEZONE` | Zone of the first `config.json`; then `system.timezone` rules |
| `BLINK_HUB_DEVICE_KEYS` | `id:key,...` created at start when missing; never overwrites a key |
| `BLINK_HUB_TRUSTED_PROXIES` | Extra trusted proxy networks, added to `webapp.trusted_proxies` |
| `BLINK_HUB_BREAK_GLASS_TOKEN` | Local admin for first setup; empty = off |
| `BLINK_HUB_FFMPEG`, `BLINK_HUB_FFPROBE` | Program names or paths |
| `BLINK_HUB_WEB_DIST` | Folder of the built web app to serve; empty = API only (the image sets `/app/web`) |
| `BLINK_HUB_MODELS_DIR` | Folder holding the detector's model file (the image sets `/app/models`); without the file clips are not labelled |
| `BLINK_HUB_DETECT_TIMEOUT_S` | Limit for one detector call, 30 s by default |
| `BLINK_HUB_PUSH` | `1` = one of the two Blink push switches (the other is `system.push_events`); off by default |
| `BLINK_HUB_PUSH_CLIENT_ID` | `auto` (default), `header` or `account`: which Blink client id the push calls use |
| `BLINK_HUB_LOG_LEVEL` | `INFO` by default |
| `BLINK_HUB_TALK_VARIANT` | Talk uplink variant for every talk socket; unset = `pts90k` (the one heard at the doorbell) |
| `BLINK_HUB_TALK_GAIN_DB` | Last-resort talk loudness (0 to 24 dB); replaces `system.live.talk_gain_db` only. Leave unset |

## Running on an Unraid server

Deployed this way on the owner's server (2026-11-21); the server-specific values (addresses, host
name, paths) are kept in the owner's private server notes, not in this public repository.

- An Unraid template container (autostart on) on an ipvlan network that the reverse proxy can
  reach, with a fixed address and no port mapping.
- Hardening as for the server's other own apps: `--user 99:100` (Unraid's `nobody:users`, the owner
  of files on the share), `--cap-drop=ALL --security-opt=no-new-privileges`, a memory ceiling, and
  `--dns` set when the network cannot reach the LAN's resolver.
- `/share` is the folder behind the network share; `/data` is a private appdata folder owned by
  99:100, mode 700.
- The device listener (8780) is reachable from the home network only; the web listener (8781) is
  published only through Pangolin with SSO on, and `webapp.trusted_proxies` holds the proxy's
  (Traefik's) address alone. Check: an anonymous request to the public name gives 401 (a browser is
  redirected to Pangolin's sign-in), and so does a request carrying forged `Remote-*` headers.
- The image is built on a PC and copied, not built on the server:

  ```sh
  cd src/blink_controller
  docker build -f hub/Dockerfile -t blink-hub:0.1.0 .
  docker save blink-hub:0.1.0 | gzip -1 | ssh <server> 'gunzip -c | docker load && docker tag blink-hub:0.1.0 blink-hub:latest'
  ssh <server> /usr/local/emhttp/plugins/dynamix.docker.manager/scripts/rebuild_container blink-hub
  ```

  Stop/Start is not enough: a container stays on the image it was created from.
- The first display key is passed once through `BLINK_HUB_DEVICE_KEYS` in the template, which is
  then removed again; the key lives only in `/data` and on the display. Further displays are added
  with `POST /api/v1/devices` from the web app.

## Blink

`BLINK_HUB_BLINK_ENABLED` (default `true`) turns the client on; `BLINK_HUB_BLINK_POLL_S` (60-300,
default 120) is the status interval. An admin signs in on the web app's System page: the hub gives
an address on Blink's own sign-in page, the person signs in there (with Blink's code), pastes back
the address the page ends on (`https://applinks.blink.com/signin/callback?...`), and types the PIN
if Blink asks for one. The hub never sees the password and never signs in by itself; a refused
session waits for a person. Sign-ins are braked at 4 an hour and 8 a day.

The session is kept in `<data>/blink/session.json` (owner-only). Every home-screen read updates
each camera's online and battery state and the camera list: a Blink camera the configuration lacks
is added; one that matches by name is linked by Blink's id (`blink_id`), so a rename in the Blink
app is followed. Snapshots run in the background and become the camera's latest still
(`stills/<camera>/snapshots/`; housekeeping keeps only the newest).

**Live view** (`live.py`, M3): one Blink session per camera, shared by every viewer, one per Sync
Module (opening another camera on it ends the first). Blink's relay stream (H.264 + AAC MPEG-TS)
goes through one FFmpeg normaliser (madmachinations' arguments: video copied, sound to AAC, headers
every 0.1 s) to a fan-out of whole 188-byte packets. Browsers get the TS as is on
`WS /api/v1/live/{sid}/ts` and play it with mpegts.js. Each display gets its own FFmpeg pair: JPEG
frames of exactly the size and turn it asks for, sent with the credit rule (S4's protocol), and
20 ms PCM frames. Limits: 5-minute cap then 60 s rest, 8 s linger after the last viewer, first video
within 30 s, 25 s stall, 120 s cooldown after a failure and no automatic retries, 40 opens per
camera an hour, 4 viewers. The teardown always sends the relay's STOP and marks Blink's command
done; no status reads or snapshots run while a live view is open. Costs and the motion-triggered
variant: [docs/live_view_costs_and_next_features_v01.md](../docs/live_view_costs_and_next_features_v01.md).

**Doorbell press and live view** (2026-11-28, FR-LIVE-13 to 15): the hub never starts a live view on a press; a
display (`device.live.auto_open_doorbell`) or a browser (its own "Open live view when the doorbell is pressed")
asks with `POST /live` like a tap, under the same open limit and rest time. `system.live.doorbell_s` (default 60,
15 to 300) is how long such a doorbell-opened view runs from its first picture before the display or page closes
it, unless someone touches it. Displays read it in `GET /device/config` (`system.live`); every web role reads it on
`GET /me` as `live_doorbell_s` (`GET /config` is admin-only). The hub itself does not time these views: its own
cap (`cap_s`) still applies to every session.

**Talk** (`talk.py`, experimental, ahead of M5): inside a live view a browser opens
`WS /api/v1/live/{sid}/talk` (one talker per session) and sends 16 kHz mono PCM in 20 ms frames. The
microphone starts muted and nothing goes to Blink until the page sends `{"t":"mic","on":true}` while
the picture is streaming. The hub encodes AAC-LC ADTS with FFmpeg and writes it on the live view's
own relay connection with the uplink variant `pts90k` (session command 3 to start audio, one 0x05
message per ADTS frame with a 90 kHz timestamp from 0, session command 4 on mute), which was **heard
at the Blink Video Doorbell on 2026-11-28**. Admins can pick another variant per unmute
(`docs/talk_uplink_research_v01.md`; `BLINK_HUB_TALK_VARIANT` overrides the default). Every step logs
a `talk:` line (`docker logs blink-hub | grep talk:`), including `first audio frame N ms after
unmute` and the loudness with where it came from. The vendored `immis.py` reads the 0x0C
audio-config message as 9 bytes without a payload (see its PROVENANCE.md).

Talk loudness: the encoder boosts the microphone (rumble cut, compressor, makeup gain, limiter) by
`system.live.talk_gain_db` (default 12 dB, 0 to 24) or the camera's own `talk_gain_db` (Settings >
Cameras), read at each unmute, so a change needs no restart. An admin may send `"gain"` with one
unmute to try a value (the talk control's Loudness slider). `BLINK_HUB_TALK_GAIN_DB`, only if set,
replaces the system value but never a camera's or an unmute's; leave it unset so the web app's
settings apply. The encoder is started when the talk socket opens and kept warm while muted
(nothing goes to Blink until the unmute); each mute replaces it with a clean one.

`blink_guard.py` refuses, before anything leaves: hosts other than Blink's REST and OAuth services,
plain HTTP, any DELETE, a scripted sign-in, the USB clip list (B15), formatting the drive and deleting
devices; and push registration and receipts (`POST /clients/{id}/update`, `POST /api/v*/notification`)
unless both push switches are on (checked at every request; see "Blink push"). Tests run against `tests/fake_blink.py` on 127.0.0.1 and
fail if anything else is contacted.

## Blink push (spike H4)

Procedure and pass/fail: [../docs/push_test_procedure_v01.md](../docs/push_test_procedure_v01.md); requirements
FR-PUSH-01 to 07. **Built and tested against fakes only (about 50 tests); never run against Blink or Google.**

**Two switches, both needed, off by default:** `system.push_events` in the configuration and
`BLINK_HUB_PUSH=1` in the environment. With either off no push process runs and the guard refuses the two
paths; the web app's System page card "Blink push" says which switch is missing.

**Parts.** `blink_push/` (a separate top-level package, MIT, adapted from madmachinations/blink, see its
`NOTICE`) is run by the hub as a child, `python -m blink_push --state-dir <data>/push`. It imports nothing from
the hub and connects only to Google (Firebase installation, Android check-in, FCM registration, the MCS push
connection with heartbeats and back-off); its endpoints are one object and a request to any other host is
refused. It writes length-prefixed JSON on its stdout (`blink_push/wire.py`, the detector worker's framing):
`status`, `token`, and each `push` in a reduced, whitelisted form (class, camera ids, times, the receipt
fields; never the raw payload). Its credentials are in `<data>/push/state.json`, owner-only.
`blink_hub/push.py` supervises it (restart with back-off, killed within a second of a switch going off),
makes the **one** Blink call itself (`blink.push_register`: `POST /clients/{id}/update` with the token as
`notification_key`, once per token and sign-in; hashes in `bound.json`, the token never stored by the hub),
sends receipts (`push_acknowledge`), and turns pushes into events.

**Quiet movement marker (2026-11-28).** A motion push also becomes a short `motion` message (`camera`, `ts`) to displays
and web pages: the tile gets a quiet green border and the note "Movement" for the camera's movement highlight seconds
(`system.cameras[].highlights.motion`, default 30 s). No event record, banner, chime or wake. The hub sends one per
camera per 5 s at most (`MOTION_GAP_S`), none within 30 s of a doorbell press at the same camera (`MOTION_PRESS_S`) and none
for a camera whose movement highlight is off; the System page card counts them (`motion_sent`, `motion_rate_limited`,
`motion_after_press`, `motion_off`). Separately, every `event` message gains `src` (clip or push) and, for a motion clip
that ended within 3 minutes of being filed, `fresh: true` (`events.FRESH_CLIP_S`): the quiet light yellow clip highlight.

**Library.** Hand-adapted code from madmachinations (about 500 lines: protobuf/MCS codec, registration,
receiver) rather than a PyPI FCM receiver such as `firebase-messaging`: that project is the one reference
whose flow, with the Blink Android app's package and certificate identity, is known to yield tokens Blink
accepts, while a library that registers as a web or Chrome client has no evidence behind it for Blink; it adds
no dependency (`uv.lock` is unchanged: no `protobuf`, `cryptography` or `http_ece`), keeps the child small
enough to read and to fake, and its failure modes are all in code we run in tests. The cost is that
Google-side protocol changes are ours to follow.

**Which Blink client id.** The home screen's `Client-Id` header is not a plain number on this account (the
hub logged "not a plain number; ignored" every two minutes). The vendored client now keeps the header in a
conservative form (`[A-Za-z0-9_-]{1,64}`) as well, and logs its SHAPE (character classes, length, group
lengths; never the value) and whether it equals the account's `client_id`, at most once an hour. The push call
uses, in `auto` order, the header form if it is conservative, else the account's `client_id` from
`/api/v2/users/info`; `BLINK_HUB_PUSH_CLIENT_ID=header|account` forces one. The numeric check stays for the PIN
paths. If neither exists the push state is `error: push: no usable Blink client id (home-screen header: <shape>;
account: <shape>; ...)` and nothing is sent. Whether Blink accepts the non-numeric form is **unknown until the
live test**; a refusal is reported with its HTTP status, tried once (never replayed), retried after 5 and 15
minutes and then hourly.

**What a push does.** Classified as in madmachinations (`media` + `button_press` = a doorbell press; `pir`,
`media`+`cv_motion`, `motion`+`cloud_motion|cam2sm_motion` = motion). Rejected, with the reason counted:
older than 120 s, no time, 30 s in the future, another account or region, another sender, no camera or an
ambiguous one, a camera not in the configuration. A press for a camera within 90 s of an accepted one is
`deduped`; Google redeliveries (the child keeps the last 1000 ids) are `redelivered` and get no receipt.
An accepted **press** becomes an event (kind `doorbell`, source `push`, no clip), is announced as `event` and
as a `doorbell` message that now carries the event id (displays and the web app already highlight on it: green
border and bell; the display's alert path also gives a banner and a ding-dong; no firmware change, the display
parser already reads `event` on any message), and is then given to the alert rules like any event (a rule with
labels cannot match it; an any-movement rule can, and may send to its targets). **Motion** is counted, timed and
listed on the System page, but not announced: the display's alert path always banners and chimes, which for raw
motion would happen hundreds of times a day. A quiet tile marker needs a display flag (later).

**A press and its clip.** The clip arrives 30-45 s later as an ordinary motion event (never a second doorbell).
When its camera had a press within 90 s, an any-movement alert for it is held back as `press_dedupe`; one whose
detector found a person, vehicle or animal still announces, because that is new information.

**Failure.** Nothing in push can affect clip filing, detection or alerts: the supervisor catches everything,
the state is `off | registering | connected | reconnecting | error` (+ reason) in `GET /system` `push` and the
web System page, each error is journaled once, and a child that dies is restarted with back-off.

## Detection and alerts (N1a)

Design: [n1_alerts_design_v01.md](../docs/n1_alerts_design_v01.md). Every filed clip now goes through
`stills -> detection -> alerts`, newest clip first, and the messages of all three stages are sent
afterwards in the order `still`, `event_updated`, `alert`.

**Detection.** A long-lived child process (`python -m blink_hub.detect_worker --serve`, a fresh
interpreter talking length-prefixed JSON over its stdin and stdout) runs YOLOX-S through OpenCV on the
CPU; the hub itself never imports OpenCV or NumPy. One ffmpeg run samples `clamp(ceil(2 x duration), 6,
max_frames)` frames at 640 px; the detector sees them one at a time under a wall budget
(`detection.objects.budget_s`, 20 s; what was seen stands and `analysis.partial` is set). A call that
crashes the child or takes over 30 s kills it, fails only the detection stage of that clip
(`pipeline` = `failed`, stills and the rest are kept) and the next call starts a new child. Before each
call `analysis = {"state": "running"}` is written: a clip found in that state at the next start is
skipped as `{"skipped": "crashed"}` and never retried in a loop. The aggregation rules are in
`detect.py`. The result is `events.data.analysis` (per-frame detections, counted hits, best frame), one
`event_labels` row per kind, and the best frame re-cut at the normal still width as the event's `best`
still (also its thumbnail and, if the event held it, the camera's latest still).

**The model** is not in the repository. `blink_hub/models.py` pins name, URL, size and SHA-256 (YOLOX-S,
Apache-2.0, from the OpenCV model zoo; the file `vidette` uses, hash verified 2026-11-28). The Docker
build fetches it in its own stage, fails on a mismatch, copies it to `/app/models` and runs
`python -m blink_hub.detect_worker --selftest`. Nothing downloads at run time. Without the file or without
OpenCV the stage records `analysis = {"skipped": "no_model"}` (or `no_opencv`, `bad_model`), raises one
`detector_unavailable` system event per start, and `GET /system` and `GET /alerts/state` show
`detector.state = "unavailable"`; rules that need labels then do **not** fire (fail closed).

**Rules** (`system.alert_rules`, see `contract/config.schema.json`): match by camera, kind, labels
(`person`, `vehicle`, `animal`; empty = any movement), required zones (a counted detection's
bottom-centre inside an `include` polygon), schedule (windows may run past midnight) and Blink's armed
state (unknown passes). Any match sets the event's severity to `alert`. A matched rule is held back, with
a stored reason, when the event is older than `system.alerts.max_age_s` (`backlog`), snoozed (`snoozed`),
inside the per-camera or global cooldown, measured by event time so out-of-order clips behave (`cooldown`,
`cooldown_global`), or over `system.alerts.max_per_hour` external sends (`rate_limit`; a rule that is also
`in_app` still announces and only its external sends are held, and one notice per hour goes to every
target). One row per (event, rule) in `alerts` makes a re-run harmless; several rules on one event give one
`alert` message and one send per target. Titles and bodies are templates over
`{what} {label} {camera} {camera_id} {zones} {time} {date} {event_id} {base_url} {rule}`, substituted by
name (never `str.format`), validated on save, titles cut at 96 characters. No rule exists until someone
adds one.

**Notifications** (`notify.py`): Apprise 2.2.0 in-process (`Apprise`, `AppriseAsset`, `notify(...)` returning
an `AppriseResult`), one instance per send, from the address stored under the target's secret name
(`PUT /secrets/alert_<name>`, then add the target in `system.alert_targets`). Sends run one at a time with a
30 s limit; the error kept on the alert is scrubbed of the address. The attachment is the best still at
1280 px with the detection box drawn, on a cache copy. Retries at +30 s, +2 min, +10 min, then
`gave_up`, driven by `alerts.next_retry_at` (checked every 15 s, so a restart loses nothing; open
deliveries older than 30 minutes are dropped at start). Apprise's own loggers are held at WARNING and kept
out of the hub's log, because at debug level they print the whole address. Apprise's storage is under
`<data>/apprise`.

**Routes** (web listener unless noted; full shapes in `contract/`):

| Route | Purpose |
|---|---|
| `GET /alerts` | Alert records, newest first, fired or held back with `reason` and each target's delivery; filters `camera`, `fired`, `event`; `before` pages |
| `GET /alerts/state` | The caller's `unread` (alert events) and `unread_events`, `read_before`, `snoozes`, `detector`, `targets` (`secret_set`), `rate` |
| `POST /alerts/snooze`, `DELETE /alerts/snooze/{scope}` | Body `scope` (`all`, `camera:<id>` or `rule:<id>`) and `minutes` or `until`; any role |
| `POST /alerts/targets/{name}/test` | Admin. Sends a sample; always 200 `{ok, error}`; 409 when the secret is missing |
| `POST /events/mark-all-reviewed` | Sets the caller's `read_before` (now, or `{"before": epoch}`; never moves back); answers the new unread counts |
| `GET /events` | New filters `label` (any of, comma or repeated) and `unread` (true / false, for the caller); each event gains `labels` and `unread` |
| `GET /cameras` (both listeners) | New `last_alert {event, ts, label, title}` (alerts fired in the last 24 h) and `armed`; `hl {bell_s, mov_s, clip_s}` (tile-highlight seconds, 0 = off; from `system.cameras[].highlights`) |
| `GET /events/{event_id}/still` (device listener) | The event's own picture, sized and turned like the camera still (defaults 320x180 `cover`) |

Unread is per user: `ts > read_before` and the user is not in `reviewed_by`; `camera.unreviewed` is the
caller's own count. WebSocket: `alert` gains `label, title, still, etag, rule` (short keys, under about 600
bytes), and `event_updated.change` gains `analysis` (it also announces a severity change).

Database: four new tables (`event_labels`, `alerts`, `user_state`, `snoozes`) are created with
`CREATE TABLE IF NOT EXISTS`; `SCHEMA_VERSION` stays 1, so the previous image still opens the data folder.
Deleting an event removes its labels and alert rows.

**Replay before any rule is on:**

```sh
uv run python tools/detect_replay.py --share /path/to/share --data /path/to/data --limit 300 --json report.json
```

runs the detector over clips already on the share (read only) and prints counts per camera and label,
example events, and how the night infrared frames fared.

Not done yet: health alerts (`health:<code>`), the dry-run of a rule against stored analysis, the zone
editor (zones are edited in the configuration), the firmware upload route. The Docker build
with the model stage and self-test has not been run (no Docker daemon was running on the development PC);
the Python side is tested, and the real model through the real child process was run by hand.

## Phone notifications (Web Push)

`kents_plan_v02.md` section 1, requirements FR-APP-07 to 11; the web app's side is in its README, "Phone app and
notifications". Built 2026-11-28, tested against a fake push service on 127.0.0.1 only.

**How it works.** A person presses "Turn on notifications on this device" in the web app; the browser makes a
push subscription with the hub's public key and the app gives it to the hub (`POST /api/v1/push/subs`). When an
alert rule fires (in-app or external), a doorbell press arrives through Blink push, or the health watch
announces a change (`health.py` calls `webpush.health`, tag `health:<check>`, so the recovery replaces the problem;
not while snoozed or with `system.health.enabled` off; only to people who chose the `health` kind), `webpush.py` asks each subscribed person's preferences (`prefs.py`: kinds,
cameras, quiet hours, muted devices) and sends one encrypted message per device. It is the notifier's second
delivery kind, beside the Apprise targets (`notify.Notifier.people`): addressed to people, not to a secret.

- Records: table `push_sends` (one row per notification and person, a delivery per device, the same words and
  retry delays as the alerts' deliveries: +30 s, +2 min, +10 min, never past the message's lifetime), kept 30
  days; `GET /push/log` shows them (yours; admins everyone's).
- Lifetime and urgency (`system.webpush.ttl_s`): doorbell 60 s high, alert 600 s normal, health 3600 s low.
- 404 or 410 from the push service: the device unsubscribed, its row in `push_subs` is deleted. Other failures
  count on the device; from three in a row it rests (5 min, doubling, at most 6 h).
- Flood guard: `system.webpush.max_per_user_hour` (default 30) per person; above it the rest are held
  (`reason = flood_cap`) and one notice says so.
- A person told about an event is not told again for 10 minutes (a press and the alert for the same press). A
  press is not sent while its camera, or everything, is snoozed. The exception: when a press's picture is ready
  (`doorbell_shot.py`), `webpush.press_picture` sends the people who were told about the press the same
  notification again with the same tag, the picture link and `update: true`; the worker replaces the press's
  notification with it without ringing or vibrating again (past the de-duplication and the hourly cap, once).
- Subscriptions must be https on a known browser push service (Google, Mozilla, Microsoft, Apple), so a
  signed-in user cannot make the hub post somewhere else. `BLINK_HUB_WEBPUSH_TEST_HOSTS` lets the web app's
  end-to-end tests use a plain-http fake on 127.0.0.1; leave it empty in a real deployment.

**Configuration** (`system.webpush`): `enabled` (default true), `contact` (the VAPID `sub` claim: a `mailto:`
address or an `https://` site without a path; the default `https://blink-hub.invalid` is a placeholder: set your
own), `ttl_s` (`doorbell`, `alert`, `health`), `pictures` (default true), `max_per_user_hour`.

**Keys.** One VAPID key pair, made on first use and kept in `<data>/secrets.json` as `webpush_vapid_key`
(PEM), plus `webpush_picture_key` for the picture links. Never logged, never in the configuration or the
repository. They appear by name on the Secrets page; deleting `webpush_vapid_key` makes a new pair and every
device has to turn notifications on again (the app replaces a subscription made with an old key by itself).

**Tables** (additive, created by `webpush.py` and `prefs.py` at start): `push_subs(id, user, endpoint UNIQUE,
p256dh, auth, ua, label, created_at, seen_at, last_ok_at, fails, rest_until, muted)`, `push_sends(...)`,
`user_prefs(user PRIMARY KEY, data_json, updated_at)`.

**Picture in the notification.** The thumbnail is behind the sign-in proxy. With `pictures` on, each message
carries `/api/v1/push/pic/<event>?e=<expiry>&s=<signature>`: HMAC-SHA256 with `webpush_picture_key` over the
event id and the expiry, the 320 px thumbnail of that one event only, valid for 10 minutes, no listing, no other
file. The route is in `api_web.OPEN_PATHS` (declared with no role, on purpose; `tests/test_access.py`
`EXPECTED_OPEN`), and `ProxyAuth` lets only a GET of `/api/v1/push/pic/<one segment>` through without an identity,
still only from the trusted proxy, with no sign-in record or audit row; the route checks the signature. The phone's service worker fetches it (with the session if it has one) and shows it
as a data URL. Without a session it works only if the proxy also lets `/api/v1/push/pic/` through; otherwise
the notification simply has no picture.

**Privacy: what leaves the house.** The encrypted message (under 3 KB) goes through the browser maker's push
service (for Chrome on Android, Google's); that service sees the device's endpoint and the message's size and
time, not its text. The text holds a title ("Person at Driveway"), a short line, the event and camera ids and a
time. Optionally the phone fetches the signed thumbnail link from the hub, through the proxy. Nothing else is
sent, and the hub needs no account with Google or anyone.

**Routes** (any signed-in user, `access.Require` through `User` like every route): `GET /push/key`, `POST /push/subs`, `GET /push/subs`, `PATCH /push/subs/{id}`,
`DELETE /push/subs/{id}` (own; admins any), `POST /push/test`, `GET /push/log`, `GET`/`PUT /me/prefs`, and
`GET /push/pic/{event}` (by signed link only).

## Where things are stored

The hub writes only to `BLINK_HUB_SHARE_DIR` (`/share` in the image: config, clips, stills, thumbs)
and `BLINK_HUB_DATA_DIR` (`/data`: database, keys, secrets, the Blink session). Both must be
folders on the server mapped into the container. The image sets `BLINK_HUB_REQUIRE_MOUNTS=true`:
at start the hub reads `/proc/self/mountinfo`, and if either folder is on the container's own
filesystem (a missing mapping) it refuses to start and says which one. Nothing is written before
that check. The log's first lines and the web app's System page say where both folders come from
(for example `fuse.shfs /media_share/Blink at /share`). Natively the check is off by default.

## The share

```
<share>/
  config/config.json                    the shared configuration (hand edits are validated)
  config/history/config-NNNNNN.json     every saved version (last 50)
  config/config.error.txt               only while a hand edit is refused, saying why
  clips/<camera>/YYYY/MM/DD/<camera>_YYYY-MM-DD_HH-MM-SS[_n].mp4     local date and time
  stills/<camera>/latest.jpg
  stills/<camera>/YYYY/MM/DD/<clip name>_<n>.jpg
  thumbs/<event id>.webp
  incoming/                             partial uploads; incoming/rejected/ keeps given-up files
```

The private folder also holds `push/` (only while push has been on: the child's Google credentials in
`state.json` and hashes in `bound.json`, owner-only). It holds `hub.sqlite` (ledger, events, displays, labels, alert records, snoozes),
`secrets.json` (display keys, named secrets such as Apprise addresses; owner-readable only), `apprise/`
(Apprise's storage) and `cache/` (renditions, including the alert pictures).
