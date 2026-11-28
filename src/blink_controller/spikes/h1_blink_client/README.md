# Spike H1: which Blink cloud client the hub uses

This folder is the throwaway program for spike H1 in
[technical_approach_v01.md](../../docs/technical_approach_v01.md), section 7.2:

> Both candidate clients: sign in, home screen, snapshot, live view to a file, on an Outdoor 4, an
> Outdoor 3rd gen and the doorbell. **Pass:** a playable MPEG-TS from each camera type; status fields
> present; choose the client.

It puts the two candidates behind the one interface of section 5.5 and runs the same steps with
each:

| Name on the command line | Library | How it is carried |
|---|---|---|
| `blinkpy` (`bp`) | [blinkpy](https://github.com/fronzbot/blinkpy) 0.25.9 from PyPI, exact pin | Local patches P1-P6 in `h1_blink/backends/blinkpy_patches.py` and `blinkpy_backend.py`; site-packages is never edited |
| `madmachinations` (`mm`) | [madmachinations/blink](https://github.com/madmachinations/blink) client at `ef2a7fd` | Vendored in `h1_blink/_vendor/blink_live_client/` with its licence and `PROVENANCE.md`; two marked changes |

## Read this first: what has and has not been tested

**None of this has ever talked to Blink's servers.** It was written without a Blink account, and no
request was sent to any Blink host while building it. Every test runs against stand-ins on
127.0.0.1: a fake REST and token service (`tests/fake_blink.py`) and a fake live-view relay with TLS
(`tests/fake_relay.py`). A test fixture fails any test that tries to reach another address.

The stand-ins were built from the decompiled-app API contract shipped by
homebridge-blink-cameras-new-api and from the two libraries' own test fixtures. They prove that the
tool does what it means to do with the replies those sources describe. They do not prove that Blink
answers that way. In particular, none of these has been seen working for real:

- the sign-in page address and the token exchange for either library (they send different forms; see
  "Differences" below);
- the blinkpy backend's sign-in, token refresh and PIN calls, which are written for this spike
  because blinkpy's own sign-in is broken (blinkpy issue 1329);
- the live-view token in the relay's auth header (blinkpy pull request 1309, and a two-line change to
  the madmachinations client), and the MPEG-TS resync (from blinkpy pull request 1303);
- the storage status, eject and mount calls, which no open project uses;
- the "command done" call for the madmachinations backend, which the library does not have;
- which status fields the real home screen carries for your camera models.

That is what running H1 finds out.

## What you need

- Windows with **PowerShell or Windows Terminal**. Git Bash's terminal (mintty) cannot do the hidden
  paste the sign-in uses.
- `uv` (already used in this repository) and `ffmpeg` with `ffprobe` on the PATH. `uv run h1 status`
  shows whether they are found; `winget install Gyan.FFmpeg` installs them.
- A desktop browser, and your phone (Blink sends a sign-in code by text message or e-mail).
- About an hour, the cameras charged, and the Blink app **not** in a live view meanwhile: the sync
  module does one job at a time.
- A note of which camera name is which model (Outdoor 4, Outdoor 3rd gen, Video Doorbell). The report
  asks for it.

## Setup, once

From the repository root:

```powershell
cd src\blink_controller\spikes\h1_blink_client
uv sync --locked
uv run pytest -q          # optional: the offline tests, about a minute, no network
uv run h1 status
```

`status` sends nothing anywhere. On a fresh setup it prints
`blinkpy: no session saved`, `madmachinations: no session saved`, the sign-in count and the ffprobe
and ffmpeg versions. `NOT FOUND` beside ffprobe means the live-view verdict cannot be made: install
FFmpeg first.

## The run, step by step

Run every step with the madmachinations client first (`-b mm`), then repeat steps 1 to 5 with
blinkpy (`-b bp`). Each client keeps its own session, so each signs in once.

Every step is a separate command and does its job once. Nothing loops, signs in by itself, or works
around a limit. Exit codes: `0` done, `1` the step failed, `2` wrong usage, `3` refused by a limit
(nothing was sent), `4` a person has to sign in or enter a PIN.

If you prefer to be walked through it, `uv run h1 run -b mm` does steps 1 to 5 and the report with an
Enter between steps (`s` skips a step, `q` stops). It records 20 s per camera unless you add
`--seconds N`.

### 1. Sign in: `uv run h1 login -b mm`

It prints an address on `api.oauth.blink.com` and waits:

```
1. Open this address in a desktop browser (a private window is best):

https://api.oauth.blink.com/oauth/v2/authorize?client_id=android&redirect_uri=https%3A%2F%2Fapplinks.blink.com%2Fsignin%2Fcallback&response_type=code&scope=client&state=...

2. Sign in to Blink there, including the code Blink sends you.
3. The browser ends on a page that fails or says the browser is not supported.
   That is expected. Copy the whole address from the address bar; it starts with
   https://applinks.blink.com/signin/callback
4. Paste it here within 15 minutes. It is used once and not stored.

Callback address (hidden):
```

1. Open the address in a private browser window. You type your e-mail address and password into
   **Blink's own page**; this tool never sees them.
2. Enter the code Blink sends you. That is the two-factor step, and it happens in the browser.
3. The browser lands on `https://applinks.blink.com/signin/callback?code=...&state=...`, usually an
   error or "not supported" page. Copy the whole address from the address bar.
4. Paste it at the prompt and press Enter. Nothing is shown while you paste (`--show-input` shows
   it). A paste that is plainly wrong is caught locally and you get three tries in all; nothing has
   been sent to Blink at that point.

Expected ending:

```
Signed in with the madmachinations backend; region host 'u011'.
The session is saved in state/ (readable by you only). No password was seen.
```

The region host is whatever Blink says for your account. If Blink then asks for a
**verification PIN**, the tool says `Signed in, but Blink asks for a client verification PIN` and asks
`Ask Blink to send the PIN now? [y/N]`. Answer `y`, then type the PIN from the text message or
e-mail. Answering `n` keeps the session; finish later with `uv run h1 verify-pin -b mm`.

The Blink app may now list a new signed-in device: "Blink Live" for the madmachinations client
(the library's own name) or "H1 spike" for the blinkpy client.

### 2. Home screen: `uv run h1 home -b mm`

One read of Blink's home screen. Example from the test stand-in (names and values invented):

```
Read with: GET /api/v4/accounts/<id>/homescreen
System net-1 "Home": armed, time zone Australia/Brisbane
Sync module sm-1 "Hallway Module": type sm2, firmware 4.5.11, status online, wifi 5, local storage active (enabled True, compatible True)

alias   kind      type        firmware  status   battery  volts  wifi  link  temp  name
cam-1   camera    catalina    -         done     ok       -      4     5     71    Driveway
cam-2   camera    catalina    -         done     ok       -      4     5     71    Back Yard
bell-1  doorbell  lotus       12.80     done     ok       -      4     5     71    Front Door

cam-1: not in the home screen: firmware, battery_voltage
Saved (redacted): out/home_madmachinations_2026-11-21_00-40-35.redacted.json
```

- The **alias** (`cam-1`, `bell-1`, `sm-1`) is how every later step and every saved file names a
  device. Aliases are kept in `state/` and stay the same across runs and both clients.
- A `-` means the home screen did not carry that field. That is a result, not an error. With
  `--details`, the blinkpy client also reads each battery camera's own record (one GET per camera)
  and says which fields that adds.
- Camera names appear on your screen only. Saved files replace them, and all identifiers, serial
  numbers, addresses and tokens, with placeholders. `--keep-names` keeps the names in the saved JSON.

### 3. Snapshots: `uv run h1 snapshot cam-1 -b mm`, then each other alias

Asks the camera for a new picture (this wakes it), waits for Blink's command, then re-reads the
home screen up to 6 times, 2 s apart, until the picture reference changes (rule B12).

```
Asking cam-1 (camera, type catalina) for a new picture ...
New picture after 9.4 s (reference changed at 8.1 s, re-read 2x).
Saved: out/snapshot_madmachinations_cam-1_2026-11-21_00-40-34.jpg
```

Open the picture. One snapshot per camera per 60 s; a quicker repeat is refused before anything is
sent (`Refused; no command was sent to any camera: ... wait 58 s`, exit 3).

### 4. Live views: `uv run h1 live cam-1 --seconds 20 -b mm`, then each other alias

Opens a live view, writes the video to a file for 20 s after the first video arrives, then ends the
session cleanly: STOP frame, 0.3 s, close, and the command marked done.

```
Opening a live view on cam-1 (camera, type catalina) for 20 s. Ctrl+C once ends it cleanly.
Time to first byte: 7.8 s (request answered at 1.2 s, relay ready at 1.9 s)
Received: 4,512,330 bytes in 3,104 pieces over 20.0 s
Ended: completed
Teardown: STOP sent, command done ok
ffprobe: video h264 High 1920x1080 @ 15.0 fps, 300 packets; audio aac 16000 Hz 1 ch, 312 packets; duration 20.1 s; 300 frames decoded by ffmpeg
Playable: yes
Saved: out/live_madmachinations_cam-1_2026-11-21_00-40-35.ts
```

(The numbers above are invented; the test stand-in sends a 3-second 320x180 clip.)

- Do one camera at a time and wait at least 15 s between live views. Only one live view per sync
  module is allowed at once; a second is refused.
- Open each `.ts` file in VLC and check that it shows picture and sound. The report asks.
- The limits from section 5.6 are enforced from a file in `state/`, across runs and across both
  clients: at most 300 s per session, then 60 s rest; after a failed session the camera rests 120 s;
  at most 40 opens per camera per hour. A refused step says how long to wait and sends nothing.
- A failed live view is never retried by the tool. It prints why and the camera rests 120 s.

### 5. Storage status: `uv run h1 storage-status -b mm`

One read-only call: how the sync module sees its USB drive (`usb_state`, `usb_storage_used`,
`usb_storage_full`, `storage_warning`, `usb_format_compatible`, ...). `(not in reply)` beside a field
is a result too.

### 6. The same with blinkpy

Steps 1 to 5 again with `-b bp`. The ledger remembers the madmachinations run, so if a camera is
still resting, the step says so and you wait.

### 7. The report: `uv run h1 report`

Writes `out\H1_RESULTS.md` from the results saved by every step, for both clients. Fill in section 10
(which alias is which model, whether VLC played the files, anything the Blink app showed). Then paste
that one file back, or send it. It contains aliases, product type codes, firmware versions, field
names, timings and request counts. It contains no names, ids, serial numbers, tokens or addresses.
Read it before you send it anyway.

Do **not** send anything from `state\`. The pictures and videos in `out\` show your property; send
them only if you want to.

`REPORT_TEMPLATE.md` is the empty form of the H1 result that will be written into `docs/` from what
you send.

## Optional extras

**Empty-token check (rule B27), one camera, once per client.** The design wants the relay's real
live-view token first and an empty token only as a fallback. Upstream madmachinations always sends an
empty one; two blinkpy pull requests say the relay now refuses that. One run settles it:

```powershell
uv run h1 live cam-1 --seconds 10 -b mm --token empty
```

If a normal live view fails with `relay_closed_before_video`, wait out the 120 s rest and try this
once on that camera.

**Spike H3, eject and mount.** Not part of H1. They change what the sync module does: after an eject
no clips are saved on the USB drive until it is mounted again. Each needs the confirmation word:

```powershell
uv run h1 storage-eject -b mm --confirm EJECT
uv run h1 storage-status -b mm
uv run h1 storage-mount -b mm --confirm MOUNT
uv run h1 storage-status -b mm
```

Always finish with the mount, then check in the Blink app that local storage is active. Without
`--confirm WORD` nothing is sent. There is no format command, and the tool refuses that call even if
asked.

## When a step fails

Do not repeat a failing step in a loop. Read the message, wait as it says, and try once more at
most. If the same step fails twice, leave it, finish the others, and send the report: a failure is
an H1 result too.

| What you see | What it means | What to do |
|---|---|---|
| `Not signed in ... A person has to sign in` (exit 4) | No session for that client, or Blink refused the saved one | `uv run h1 login -b mm --again`, once |
| `Sign-in failed:` with HTTP 400 (blinkpy may add `invalid_grant`) | The pasted code was already used, expired (it lasts minutes) or belonged to another sign-in | Start `login` again; paste straight after signing in |
| `That does not look right: that is not Blink's sign-in callback address` | The paste was not the callback address, or was cut short | Paste the whole address bar again; nothing was sent yet |
| The browser shows another page and the `code=` address is gone | The callback page forwarded the browser | Start `login` again. Before signing in, open the developer tools (F12), Network tab, tick "Preserve log". Afterwards, find the request to `applinks.blink.com/signin/callback` and copy its address |
| `... sign-in attempts in the last hour. Blink locks an account for 24 h ...` (exit 3) | This tool's own brake: 4 sign-ins per hour, 8 per day, both clients together. Starting `login` counts, even if you then abandon it | Wait. Repeated codes are what earned another user a 24 h lockout |
| `Blink asks for a client verification PIN` | Blink wants a one-time PIN for this new client | `y`, then the PIN; or later `uv run h1 verify-pin -b mm` |
| `Blink did not accept that PIN` | Wrong or old PIN | `uv run h1 verify-pin -b mm` asks Blink for a new one (`--no-send` reuses the one you have) |
| `... Blink answered HTTP 406 ...` at sign-in | Blink refused the client or the region host | Stop and report; for blinkpy only, `login -b bp --again --oauth-profile ios` is the fallback (below) |
| `... HTTP 409 (the sync module is busy ...)` | The sync module is doing something else (the app, a clip upload) | Close the Blink app, wait 2 minutes, try once more |
| `... HTTP 429 (rate limited ...)` | Blink is throttling the account | Stop for at least an hour |
| `Refused; no command was sent ...` (exit 3) | A limit from section 5.4 or 5.6; the line says how long | Wait that long. `uv run h1 status` lists rests and counts |
| Snapshot: `The thumbnail reference did not change in 6 re-reads` | Blink did not produce a new picture in time | The old picture is saved as `..._UNCHANGED.jpg` for you to look at. Try once more after 60 s |
| Live: `Ended: no_video (no video within 30 s (B20))` | The camera did not start streaming in time; cameras can take 30 s or more to wake | After the 120 s rest, try once more |
| Live: `Ended: relay_closed_before_video` | The relay hung up after the sign-in header | Try the empty-token check above, once |
| Live: `relay_connect_failed (IMMIS TLS connection failed (certificate_...))` (madmachinations) | The relay's certificate does not match the CA bundle the library pins | Report it; carry on with blinkpy |
| Live: `Ended: relay_closed_early (Unsupported IMMIS video framing)` (madmachinations) | A video payload did not start on an MPEG-TS packet; this library stops there (blinkpy's patch resyncs instead) | Report it; that is a finding about the library |
| `Playable: NO` | ffprobe or ffmpeg could not read video from the file | Keep the `.ts` file, try it in VLC, report |
| `Failed: unexpected KeyError inside the library` | The library met a reply it did not expect | Run the step once more with `--verbose` and add the last lines to the report (they are scrubbed of known secrets, but read them first) |
| `folder is not private` / `this drive refused an owner-only access list` | The drive cannot hold an owner-only file (FAT, exFAT, some network drives) | Point the state folder at an NTFS drive: `$env:H1_STATE_DIR = "$env:LOCALAPPDATA\h1_state"` |

**blinkpy's iOS profile (fallback only).** `uv run h1 login -b bp --again --oauth-profile ios` signs in
with blinkpy's own iOS client settings instead of the Android app's. Its callback address starts with
`immedia-blink://`, which a browser cannot open, so it never appears in the address bar: open the
developer tools (F12), Network tab, tick "Preserve log" before signing in, then copy the address of
the last request. Use it only if the normal sign-in is refused with 406 or `invalid_client`.

## Afterwards

- `uv run h1 status` shows what is saved. Deleting `state\tokens.blinkpy.json` and
  `state\tokens.madmachinations.json` forgets the sessions on this PC. Blink still lists the
  signed-in devices until you remove them in the app's device list, if it shows one.
- `state\` and `out\` are ignored by git (see `.gitignore`).

## What the tool guarantees, and how

| Rule | Where it is enforced |
|---|---|
| The password never passes through the tool | Sign-in happens on Blink's page. The token file refuses any key containing "password" |
| One sign-in attempt; never an automatic one (B5) | `login` exchanges the code once. A refused refresh raises "a person has to sign in". blinkpy's own scripted sign-in functions are replaced by ones that raise (P1). The request guard refuses Blink's sign-in form and two-factor calls at the transport level |
| Tokens saved after every refresh, readable by you only (B3, B4) | `tokenstore.py` and `fsperm.py`: on Windows the access list is replaced by one entry for your account, then read back and checked |
| Nothing secret printed or logged | Every console line and log record passes a scrubber that knows every token, id, serial and address seen so far, plus patterns for the rest. Library logs stay at WARNING, or INFO with `--verbose`; never DEBUG, because blinkpy's debug output includes tokens |
| Saved JSON redacted | `redact.py`: by key name (ids, serials, secrets, addresses, names) and by shape (URLs, e-mail, IPs, MACs, UUIDs, long opaque strings) |
| Commands one at a time, 300 ms apart (B7); polled 1 s steps, 90 s cap (B9) | `interface.py` |
| Snapshot only counts when the reference changes (B12) | `interface.py` |
| Live-view caps and teardown (B19-B26) | `live.py`, `ledger.py` |
| No push registration (H4), no USB clip list (B15), no format, no DELETE | Not written; the push methods are removed from the vendored client; and `reqlog.py` refuses those paths before a request leaves the machine |
| Only Blink's hosts, only https | `reqlog.py` |

## Differences found between the libraries, the API contract and the design

Found while building this, from code only:

- **Paths.** blinkpy uses the older `/network/{n}/camera/{c}/thumbnail`, `/network/{n}/command/{c}`
  and `/network/{n}/command/{c}/done/` and the v3 home screen. madmachinations and homebridge use
  `/accounts/{a}/networks/{n}/cameras/{c}/thumbnail`, `/accounts/{a}/networks/{n}/commands/{c}` and
  the v4 home screen. The contract lists those under the `/api/` base, but both TypeScript and Python
  clients send them to the host root; the madmachinations backend follows the clients.
- **Command replies.** blinkpy reads `status_code` 908 and a child command's `state_condition`;
  madmachinations reads `complete` and `status == "failed"`; the contract types `status` as a number.
  `interface.read_command_status` reads each library's style.
- **Token form.** The homebridge dossier says the Android app sends exactly five fields to exchange a
  code and four to refresh; the blinkpy backend sends those. madmachinations also sends `app_brand`
  and `hardware_id` (and `scope` on the exchange). Which one Blink prefers is unknown.
- **Live-view token.** Released blinkpy and upstream madmachinations both send 64 zero bytes;
  blinkpy pull request 1309 and ha-blink-plus send the real token. The research notes say the relay
  now refuses an empty one, but madmachinations reports working live views. `--token empty` tests it.
- **MPEG-TS framing.** madmachinations ends the stream on the first payload that does not start with
  0x47; released blinkpy silently drops such payloads; pull request 1303 resyncs. Released blinkpy
  also reads frames with `read(n)`, which can return short reads; its `dev` branch uses
  `readexactly`.
- **Relay TLS.** blinkpy switches certificate checks off; madmachinations pins a CA bundle (B29).
- **Snapshot acceptance.** madmachinations' own `capture_snapshot()` accepts an unchanged picture
  reference once a command id came back, looser than B12. This tool does not call it.
- **Retries.** madmachinations retries GETs on 429 and 5xx three times (B6); blinkpy retries nothing
  and returns error bodies as if they were results (the backend checks the status of every reply).
- **Missing calls.** madmachinations has no "command done"; neither library has storage
  status/eject/mount. They are made with each library's generic request call and the contract's paths.
- **Status fields.** Neither the contract's camera record nor the libraries' fixtures carry firmware
  or battery voltage for battery cameras in the home screen; blinkpy reads them from a per-camera
  config call (`home --details`). The doorbell's config call is an unreleased blinkpy pull request
  (1342) and is not attempted.

## Deviations from the design

| Design | This spike | Why |
|---|---|---|
| A new camera pre-empts the live view on its sync module (B19) | A second live view is refused until the first ends | One viewer, one process; pre-emption belongs to the hub's session manager |
| Wait up to 45 s for another sync-module job (5.6) | Not done; Blink's 409 is reported | Same |
| Token "real first, empty on hang-up" (B27) | Real only by default; `--token empty` is a separate, manual run | The rule "never auto-retry" wins: every retry is a new command to the camera |
| "Continue" / extended live view, linger, 4 viewers (5.6) | Not written; `live_start` refuses any intent other than `liveview` | Live-session manager work (M3) |
| `arm()` (B8), `push_register()` (H4) | Declared, raise "not in this spike" | M2 and H4; H4 needs the owner's consent |
| Snapshot: a faster repeat is answered from the cache (5.4) | Refused locally with the time to wait | No cache in a command-line tool |
| Not in the design | A local sign-in brake: 4 per hour, 8 per day, both clients together | Protects the account while a person is trying things out |
| Not in the design | Extra interface methods: `login_expected_state`, `verification_send/submit/check`, `session_summary`, `camera_config`, `wait_command`, `open_relay`, `close` | PIN verification, the report, and running the relay with each library's own code need them |
| Design names PR 1309 and the resync of PR 1303 for blinkpy | Also P1 no automatic sign-in, P2 refresh with the Android client under a lock, P3 hosted sign-in and region lookup over the four start hosts, P6 no command wait on the live-view request, and `dev`'s `readexactly` reads | Without them blinkpy cannot sign in at all, or would sign in by itself. P6 is a guard: blinkpy would block for up to 120 s if a live-view reply ever carried `id` and `network_id` (the contract's reply has `command_id`) |
| Tokens in the hub's private `/data` volume | `state\` in this folder, owner-only, gitignored; `H1_STATE_DIR` moves it | A spike on a PC |
| madmachinations installed as a package | Vendored | Its packaging requires Python 3.13; the hub is pinned to 3.12 |

## Weak points to watch in the results

**blinkpy backend**

- Sign-in, refresh and PIN calls are this spike's code on top of blinkpy, not blinkpy's. If Blink
  wants something else in the token form, sign-in fails at step 1.
- The relay connection does not verify Blink's certificate.
- blinkpy waits for the snapshot command itself (up to 120 polls) when the reply carries both `id`
  and `network_id`; the "request" timing then includes that wait. The contract's reply has only `id`
  and `code`, in which case blinkpy returns at once and this tool's own wait (90 s cap) applies.
- REST errors arrive as ordinary replies; the backend reads the HTTP status from the request log.
  Connection errors become "no reply" inside blinkpy.

**madmachinations backend**

- One month old. Upstream sends an empty relay token; with the real token this is the spike's change.
- Any misaligned video payload ends the stream (no resync).
- The relay's CA bundle is pinned. If Blink changes its certificates, the live view fails with a
  certificate error.
- "Command done" and the storage calls are not library features.
- An unexpected home-screen row (for example a device without a name) raises an error inside the
  library's discovery.

## Files

| Path | What |
|---|---|
| `h1_blink/interface.py` | The 5.5 interface and the rules every backend shares |
| `h1_blink/backends/` | The two backends, blinkpy's patches, the hosted sign-in for blinkpy |
| `h1_blink/_vendor/blink_live_client/` | The vendored madmachinations client (`LICENSE`, `NOTICE`, `PROVENANCE.md`) |
| `h1_blink/cli.py` | The command line |
| `h1_blink/live.py`, `ledger.py`, `rules.py` | Live session, caps and the design's numbers |
| `h1_blink/redact.py`, `reqlog.py`, `tokenstore.py`, `fsperm.py` | Redaction, request guard and log, token file, owner-only files |
| `h1_blink/model.py`, `probe.py`, `report.py`, `workspace.py` | Home-screen reading, ffprobe, the report, folders and aliases |
| `tests/` | Offline tests and the two stand-ins |
| `REPORT_TEMPLATE.md` | The H1 result form |
| `state/`, `out/` | Created at run time, gitignored |

## Tests

```powershell
uv run pytest -q
```

They need no account and no network. They cover both backends against the stand-ins: sign-in,
refresh and the "no automatic sign-in" rule, the snapshot wait, command polling and spacing, the live
view with each library's relay client (token, serial, STOP, teardown, timeouts, Ctrl+C, framing,
pinned certificate), the caps, redaction of every saved file and console line, the request guard,
the command-line parsing and every step end to end. The tests that judge a recording playable make a
real H.264 and AAC stream with ffmpeg and are skipped if it is not installed.

## Licence

MIT, like the repository. The vendored client is MIT (see its `LICENSE`, `NOTICE` and
`PROVENANCE.md`). Code adapted from blinkpy (MIT) and ha-blink-plus (Apache-2.0) is marked where it
is used.
