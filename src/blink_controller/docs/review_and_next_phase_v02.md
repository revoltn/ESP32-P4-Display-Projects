# Blink Controller: review and next phase, version 2

Date: 2026-11-28 (evening). Replaces the proposal part of `review_and_next_phase_v01.md`, written the
same morning. Since then the alert pipeline, the display alerts and Blink push were built, deployed
and tried on the real system. The Blink feature comparison and its sources in v01 section 4 still
stand and are not repeated here.

How this review was made:

- **Live system:** figures read from the hub's database and logs on 2026-11-28, covering the nine
  days since the first clip (2026-11-19).
- **Code:** every requirement in `requirements_v01.md` was checked against the code, not against
  documents.
- **Not done:** no new outside research. The only new outside fact is the result of the push test.

## 1. What the system does today

| Area | Today |
|---|---|
| Recording | The display is the Sync Module's USB drive. Every clip is uploaded to the hub, checked and filed |
| Pictures | Stills and thumbnails per clip; the best frame chosen by the detector |
| Detection | Every clip is labelled person, vehicle or animal on the hub, about 2 s per clip. Nothing leaves the server |
| Alerts | Rules with cooldown, hourly cap, snooze, backlog guard; delivery to the display, the web app and any Apprise service |
| Doorbell press | Heard through Blink push about 0.1 s after Blink stamps it. Green border and bell on the display and the web app |
| Movement, immediate | Motion pushes arrive for both cameras. Counted today; a quiet green border is being built |
| Movement, from the clip | Alert from a rule, a median of 77 s after the clip starts |
| Live view | On the display (with sound) and in the web app |
| Web app | Cameras, events with playback, filters, unread count, toasts, sound, alert settings, system page, config with history |
| Display | Four tiles, live view, status and diagnostics screens, banner, chime, wake from dim |

## 2. What works well (measured)

- **Clip transport:** 1,771 clips filed in nine days. On 2026-11-28, 148 of 148 uploaded with no failure.
- **Detection speed:** median 2.2 s per clip, worst 5.5 s. The hub uses about 290 MB of its 1 GB limit with the detector loaded.
- **Noise control:** on the first day of rules, 25 alerts were raised and 46 held back (41 by cooldown, 5 as duplicates of a doorbell press).
- **Push:** registration worked on the second attempt (Blink wants the account's numeric client id, not the id in its response header). The phone app keeps its own notifications.
- **Safety of the drive:** no card error, no failed upload and no format in the whole period.

## 3. What is weak or unproven

| Finding | Evidence | Consequence |
|---|---|---|
| Wi-Fi at the display is poor | 24 drops in 7 days at about -91 dBm; the router is still on channel 12 | Clips arrive late (90 % within 184 s, the rest later); live view and alerts stall during a drop |
| Nobody is told when something breaks | Health events are recorded but never sent | A display that is offline, clips that stop, or a lost Blink sign-in go unnoticed |
| Card free space is not measured | The display never reports it; the hub's warning is built and waits for data | The Sync Module stops recording below 375 MB free. At today's rate (about 85 MB a day) the 123 GB card lasts years, so this is a slow risk, not an urgent one |
| Every display change needs a cable | Slots and rollback exist; download does not | Each flash unplugs the Sync Module's drive |
| No alert leaves the house | No Apprise target is configured | Alerts show only on the display and in an open web page |
| Detector is unproven outdoors | The cameras are still on a desk indoors | Person rules cannot be trusted until a label report is run on outdoor and night clips |
| Nothing is in git | The whole `blink_controller` tree is untracked | No roll-back, no history of nine days of work |
| Display look and sound | Only the green border and bell were confirmed by eye | Banner layout and chime loudness are unconfirmed |
| Talk | Built as experimental; nobody has heard audio at a camera | Cannot be offered as a feature yet |

## 4. Not built yet

From the requirement-by-requirement check. "Partial" means some of it works.

| Group | Item | State |
|---|---|---|
| Upkeep | Firmware update over Wi-Fi, with an upload page | Not built |
| Upkeep | Health alerts to the alert services; "no clips for N hours" | Not built |
| Upkeep | Card free space on the display and the hub | Not built (hub side ready) |
| Upkeep | Card clean-up of confirmed clips | Not built; the web app offers a command the display refuses |
| Upkeep | Display log and Wi-Fi history page | Hub routes exist, no page |
| Review | Day timeline, bulk delete, grouped visits, digest | Not built |
| Review | Events list and clip playback on the display | Not built |
| Review | Alert history page | Hub route exists, no page |
| Control | Arm and disarm, motion on or off, schedules | Not built; armed state is shown read-only |
| Control | Snooze from the display | Web only |
| Tuning | Zone drawing editor; rule dry-run | Zones only as raw config; dry-run only as a command-line tool |
| Tuning | Scheduled snapshots (photo capture) | Config exists, nothing reads it |
| Display | Settings screen, Wi-Fi setup, reboot and update buttons | Serial console only |
| Display | Snapshot by long press; age of the picture on a tile | Not built |
| Display | Layouts other than 2 x 2 | Not built |
| Live view | "Continue?" at the time limit; take-over prompt | Ends or pre-empts without asking |
| Quality | Typed web contract | 28 web routes return free-form objects; the web app hand-writes their shapes |

## 5. Useful features nobody has asked for yet

Each is possible with what is already running.

| Idea | What it gives | Cost or risk |
|---|---|---|
| Picture with a doorbell press | A press has no picture. The hub asks the doorbell for a snapshot at the press and sends "Doorbell" with the picture to the phone in about 10 s | One snapshot per press (battery) |
| Live view opens on a press | The display switches to the doorbell's live view by itself. The firmware code exists and is switched off | One live session per press (battery) |
| Visits | A press, the movement push and the clips that follow become one "visit" with one alert and one entry | Hub and web work |
| Different sounds | Ding-dong for a press, a short note for a person, silence for other movement | Small firmware change |
| Battery and signal history | A graph per camera, and an alert on low battery | The hub already reads these values |
| Doorbell on the bedside clock | The 4.3" bedside clock shows and sounds a press | A small client in the other project |
| Weekly health report | One message: clips per camera, drops, card space, battery | Needs health alerts first |
| Backup of the hub's database and config | Nightly copy, kept for N days | Small |

## 6. Proposal: the next phase

The first phase made the system tell you things. The next one should make it dependable without
attention, then finish the doorbell, then catch up with Blink's review features.

| Step | What you get | Kent needed for |
|---|---|---|
| **P0** Finish and save | Highlight colours and per-camera settings (in progress); baseline commit | Say yes to the commit |
| **P1** Hands-off upkeep | Firmware update over Wi-Fi (the next cable flash is the last); health alerts (display offline, no clips for N hours, Blink sign-in lost, push disconnected, card space low, detector missing); card free space measured; display log and Wi-Fi history page | One alert service (Telegram or Slack); router channel 1 |
| **P2** Doorbell, complete | Press with a picture to the phone; optional live view on the display; visits; separate sounds | Decide on the two battery-costing options |
| **P3** Review like Blink | Day timeline, filters, bulk delete, visits in the list, daily digest, alert history; recent events on the display | Review |
| **P4** Control | Arm and disarm, motion on or off, schedules run by the hub; rules by armed state; battery and signal history | One supervised arm and disarm on the real account |
| **P5** Outdoor tuning | Label report on outdoor clips, zone editor, rule dry-run | Mount the cameras; draw the zones |
| **P6** Display upkeep | Card clean-up, on-screen Wi-Fi setup and settings, reboot and update buttons | Present for the clean-up test on a spare card |
| Later | Photo capture, known faces, AI descriptions (local only), talk from the display, bedside clock, typed web contract | |

Reasons for this order:

- **P1 before features:** every later display feature needs a flash, and each flash unplugs the
  Sync Module's drive. Wi-Fi drops are common, and today nothing reports a silent failure.
- **P2 next:** push is now live, so the doorbell is the one place where a small amount of work
  gives a result that Blink's own app does not (a picture on any service, within seconds).
- **P5 waits for the cameras:** zones and person rules can only be tuned on real outdoor footage.
- **P6 last:** the card will not fill for years at the present rate, and clean-up is the only
  feature that writes to the card the Sync Module owns.

## 7. Decisions needed

1. Is the order P1, P2, P3, P4 right, or should review (P3) or control (P4) come before the doorbell work?
2. On a doorbell press: take a snapshot for the notification (yes or no), and open live view on the display (yes or no)? Both cost doorbell battery per press.
3. Which service receives alerts first: Telegram or Slack?
4. Baseline commit of the tree now?
