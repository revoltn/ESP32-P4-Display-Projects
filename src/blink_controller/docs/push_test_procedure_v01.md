# Push test procedure (spike H4), v01

A supervised, one-off live test of Blink push events. The code is built and tested against fakes only
(`hub/tests/test_push*.py`); **nothing has yet run against Blink or Google.** Requirements:
FR-PUSH-01 to 07 in [requirements_v01.md](requirements_v01.md); the hub's side is `hub/blink_hub/push.py`,
the child process is `hub/blink_push/`.

## What the test shows

1. Whether Google's push service accepts the hub's registration and delivers pushes.
2. Whether Blink accepts the one binding call (`POST /clients/{id}/update`), and **which client id form
   works**: the home screen's `Client-Id` header is not a plain number on this account, so the form the
   reference project expects may not apply.
3. Whether a doorbell press and the Outdoor 4's movement arrive, how many seconds after Blink stamped them,
   and what other kinds of push appear.
4. Whether the phone app keeps its own notifications (open question 2 in the review).

## Who and when

Kent present, phone in hand with the Blink app's notifications on. The hub's Blink state must be "ok"
(signed in). Pick a quiet hour; someone stands at the door.

## Switch on

Both switches, nothing else:

1. Web app, configuration, `system.push_events`: on (or edit `config.json`).
2. The hub's environment: `BLINK_HUB_PUSH=1`, then recreate the container (it is read at start).

Optional, for a retry only: `BLINK_HUB_PUSH_CLIENT_ID=auto|header|account` (default `auto`: the home
screen's header when it matches `[A-Za-z0-9_-]{1,64}`, else the account's client id).

One switch alone does nothing: the System page card "Blink push" says `off` and names the missing one.

## Expected, in order

Hub log (`docker logs blink-hub 2>&1 | grep -i push`), within a minute or two:

```
push: registering
blink: push token registered with Blink (client id from the header|account, <shape>)
push: connected
```

The System page card shows state `connected` and a "Blink client id" line with the two shapes (for example
`header: digits+hex letters+hyphen, 36 chars, groups 8-4-4-4-12; account: digits, 6 chars; used the header`).
The hub log also carries `Blink home screen: Client-Id header is <shape> ...` at most once an hour (shape only,
never the value).

Then, with the phone's app still on:

| Step | Do | Pass |
|---|---|---|
| A | Wait 5 minutes idle | State stays `connected`; no error line; no extra Blink requests beyond the 2-minute status reads |
| B | Press the doorbell once | Within **10 s**: the display's doorbell tile has the green border and bell and plays a ding-dong (the highlight ends after 30 s, or a tap), the web Dashboard tile too (page open), the Events page has a "Doorbell" event with no clip; log line `push: doorbell press at <camera>, N s after Blink stamped it`; card shows "Doorbell presses 1" |
| C | Wait for the clip (30-45 s) | Filed as an ordinary motion event with **no second doorbell banner**; an any-movement alert for it is held back as `press_dedupe` (a person alert, if a rule exists, still announces with its picture) |
| D | Press again within 90 s | "Repeats ignored: 1 close presses"; no new event |
| E | Walk in front of the Outdoor 4 | "Motion pushes" rises; the recent list shows seconds after Blink stamped it; no banner, no chime, no wake (by design); the Outdoor 4's tile, on the display and the web Dashboard, gets a quiet green border and the note "Movement - now" for 30 s; walking again restarts the 30 s; the card shows "Movement on tiles: N sent"; later, the clip that follows arrives (45 to 90 s) and, if it ended within 3 minutes, the same tile turns light yellow with "Clip - Movement" for 30 s (unless the green is still on) |
| F | Phone | The Blink app was notified for B and E as before |
| G | System page | Note "Not used" and "Other kinds" (what else Blink sends) |

**Pass overall:** B within 10 s, no second banner in C, F true, and `docker logs blink-hub 2>&1 | grep -i "fcm\|token"`
shows nothing but the `push token registered` line (no token, no id value).

### Highlights, in short (2026-11-28)

| Event | Tile | Lasts |
|---|---|---|
| Doorbell press (push) | green border and bell | 30 s, or a tap |
| Movement (push) | quiet green border, "Movement" | 30 s, restarted by the next push (hub sends at most one per camera per 5 s; none within 30 s of a press there) |
| Fresh clip (queue, ended within 3 minutes) | quiet light yellow border, "Clip - Movement" | 30 s |

Doorbell green beats movement green beats clip yellow on one tile; a weaker one never replaces a stronger one that is on. Seconds
and on/off are per camera (Settings, Cameras, "Highlights on the tile"; 5 to 300 s). The display firmware must be 0.3.1-hl-dev or
newer to draw movement and the yellow; older firmware (0.3.0-n1b-dev) ignores the `motion` message and the new `event` members and
keeps showing its own highlight for a press and a rule alert. Pages opened later show nothing from history.

## Fail and what it means

| Seen | Meaning | Next |
|---|---|---|
| State `error`: `push: no usable Blink client id (home-screen header: <shape>; account: <shape>; ...)` | Neither id form is usable. Nothing was sent to Blink | Send the two shapes to the developer |
| State `error`: `Blink answered HTTP 4xx to the token registration (client id from the header)` | Blink refused this id form. One attempt, then a retry after 5 min, 15 min, then hourly | Set `BLINK_HUB_PUSH_CLIENT_ID=account` (or `header`), recreate, try once more |
| `registering` for minutes, child errors in the log | Google refused the registration | Switch off, report |
| `connected`, but no push for B | Binding accepted, Blink sends nothing to this client | Switch off, report with the "Other kinds" list |
| Phone app silent after the binding | The binding replaced the phone's registration | **Switch off at once**; check the Blink app's notification settings |
| A clip not filed, display or web not updating | Push must never do that | Switch off, report (a bug) |

## Switch off

Either is enough: set `system.push_events` off in the web app (the child stops within seconds and the card
shows `off`), or remove `BLINK_HUB_PUSH` and recreate the container. The request guard then refuses the two
Blink paths again. Blink keeps the binding it was given until the hub registers another token. To forget the
hub's push identity entirely, stop the hub and delete `<data>/push/`.

## Privacy

The FCM token and Google identifiers are in `<data>/push/state.json` (owner-only, never in git, never in logs);
`<data>/push/bound.json` holds only hashes. The System page and `GET /system` show no token and no id, only the
shapes of the client ids.
