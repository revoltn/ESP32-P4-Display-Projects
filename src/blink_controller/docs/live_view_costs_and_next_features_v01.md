# Live view: costs, motion-triggered live view, and next features (v01, 2026-11-22)

Written after live view (M3) went into the hub and the web app. Figures marked **measured** come
from the hub's database or from runs of the hub's own pipelines; **published** ones are Blink's;
**estimate** means arithmetic on those two, not a measurement.

## 1. What live view costs now (on tap)

| Cost | Size | Basis |
|---|---|---|
| Camera battery | One live view = the camera streaming for as long as it is open (up to 5 min). Blink's two-year battery claim assumes about 5,900 s of live view, 43,200 s of motion recording and 4,800 s of live talk **per year**, about 150 s of camera activity a day | published ([Best Buy Q&A quoting Blink](https://www.bestbuy.com/site/questions/blink-outdoor-3rd-gen-wireless-1080p-security-camera-with-up-to-two-year-battery-life-black/6427069/question/79312ba7-2278-34c6-9ea8-bbc9d32ebd10); [Blink: battery life](https://support.blinkforhome.com/en_US/how-long-do-the-indoor-and-xt-camera-batteries-last)) |
| Hub CPU, per camera being watched | Normaliser (copy video, re-encode sound): about 4 % of one core. Each display watching: about 12 % of one core (H.264 decode, scale, JPEG at 15 fps). Browsers: no transcoding | measured in the image: 6 s of 1080p in 0.22 s and 0.69 s |
| Hub CPU, on the home server | Under 2 % of the 12 threads for one camera on one display plus browsers | estimate |
| Internet | Blink's relay sends 1-2 Mbit/s: 4-8 MB per 30 s | published (research findings 4) |
| LAN / display Wi-Fi | 15 fps of 40-100 KB frames = 5-12 Mbit/s to the display. At the display's current -91 dBm this will not hold; the display steps quality and rate down | measured frame sizes on a test picture; Wi-Fi from the display's heartbeat |
| Storage | Nothing: live view is not recorded | |
| Display CPU | Hardware JPEG decode about 11 ms a frame; the limit is Wi-Fi, not the chip | S4 spike |

## 2. Motion-triggered live view in the home view

The idea: when there is major movement, the camera's tile on the web page (and the display's
screen) starts playing live video by itself.

### 2.1 The first problem is timing, not cost

Without a Blink subscription the hub learns about motion only when the clip arrives through the USB
drive: **29-45 s after the motion** (measured 2026-11-21). A live view then needs 5-10 s more for
the camera to wake, so the picture would appear **35-55 s after the motion**. By then the person
has usually left. The 30-second camera clip is already on screen by then (stills, and the clip in
Events).

Faster signals:

| Signal | Delay | What it costs | Status |
|---|---|---|---|
| Clip arrives at the hub | 29-45 s | Nothing extra | Works today |
| Blink push notification (motion, doorbell press) | Seconds | No battery (the camera is awake anyway); the hub registers with Blink as an extra phone (spike H4) | **Needs your yes**; not tested on Outdoor 4 by anyone |
| The display seeing the Sync Module write | Same as the clip, as far as measured | Nothing | Not useful |

### 2.2 What it would cost, per day

"Key movement" has to be decided from pictures. Blink's own person detection needs a subscription,
so the hub would decide from the clip's frames (or from the first seconds of live video).

**Your cameras record far more than Blink's battery budget already.** On 21 November the front
camera recorded about 1,000 s of motion clips (201 clips) and the doorbell about 1,380 s (140 clips).
Blink's two-year figure assumes about 150 s a day of all activity. The part of a camera's drain that
is standby is not published, so the battery effect cannot be scaled exactly. Treat the figures
below as relative.

| Policy | Extra camera time a day | Extra vs Blink's 150 s/day budget | Hub CPU | Storage |
|---|---|---|---|---|
| Live view on every motion event, 30 s each | 100 events × 30 s = 3,000 s per camera | About 20 times the budget | Under 2 % while it plays | None (not recorded) |
| Live view only for "key" motion (person seen in the clip), 30 s each | About 5-10 events × 30 s = 150-300 s | 1-2 times the budget: roughly halves battery life | Person detection: about 1-2.5 s of CPU a clip, 3-7 min a day | Detection data only |
| Live view 10 s on every event to check for a person, then stop | 100 × 10 s = 1,000 s | About 7 times the budget | As above | None |
| **Doorbell press only (via push)** | A few × 30-60 s | Small | Negligible | None |
| **No live view; person filter on clips, still pushed to the tile and to Slack** | 0 | 0 | 3-7 min a day | Nothing extra |

Estimates: event counts from 21-22 November; person detection from vidette (YOLOX-S on the CPU,
about 0.1 s a frame, 8-24 frames a clip); 100 events a day is the front camera's rate.

Notes:

- The display can show live video full screen but not inside one of its 4 tiles: the fast path
  decodes straight into one band of the panel (technical approach 3.8). A tile-sized picture on the
  display would go through the slower path (3-7 fps).
- One live view per Sync Module at a time: a motion-triggered live view would interrupt anyone
  already watching another camera.

### 2.3 Recommendation

1. Build the **person filter on clips** (M4) and push the result to the tile, the display and Slack
   (with the still). This costs no battery, and the clip already shows the event from its start.
2. If you want live video to come up by itself, do it **for the doorbell press only**. That needs
   Blink push (spike H4, your yes). The display already has a setting for it
   (`esp_devices.<id>.live.auto_open_doorbell`).
3. Do not start live views automatically on general motion. Battery and the Sync Module's
   one-live-view limit make it a poor trade.
4. Add a **camera wake ledger** (snapshots, live seconds, clip seconds per camera per day) next to
   the battery voltage, so these estimates become measurements within a few weeks.

## 3. Feature suggestions

From a review of the 13 reference projects (code study, research findings, upstream READMEs) against
what exists and what is already planned (notifications, display Wi-Fi from the web app, retention
per camera, zones and detection, push, talk).

### 3.1 Recommended, in order

| # | Feature | Why for this setup | Prior art | Blink / battery | Effort |
|---|---|---|---|---|---|
| 1 | **Camera and Sync Module health history**: battery voltage, temperature, Wi-Fi and sub-GHz signal, online, with trends and alerts | Battery cameras in Brisbane heat; predict battery swaps. The home-screen read the hub already does every 2 min carries all of it | blinkpy `camera.py`; ha-blink-plus API map; teslausb temperature monitor | No camera wake | S |
| 2 | **Person / vehicle / animal filter** on every clip, before alerts go live | Makes Slack alerts worth reading; skips trees, headlights, cats | vidette `triage/detector.py` (YOLOX-S, Apache-2.0, OpenCV on CPU) | None | M |
| 3 | **Offsite copy** of alerted and pinned clips (rclone, check before delete) | The home server is the NAS and the only copy, inside the house | watchman `docs/storage.md`; BlinkPi `destinations.py` | None | S-M |
| 4 | **Daily digest** (one Slack message: counts, best stills, health warnings) | Shows the clip pipeline still works without opening anything | vidette Telegram digest | None | S |
| 5 | **Visit grouping**: front camera and doorbell clips of one caller become one event and one alert | Your two cameras overlap; avoids double alerts | vidette `linked.py`, `stitch.py` | None | M |
| 6 | **Camera wake ledger** | Turns section 2 into measurements | ha-blink-plus diagnostics | None | S |
| 7 | **Learned "usual movement" mask** | Ignores places that always move without drawing zones | vidette `UsualMovement`; Motion | None | S after M4 |
| 8 | **Burn-in guard and night screen** on the display | The 2x2 grid is static day and night | HomeTiles screensaver, FAQ | None | S |

### 3.2 Worth having later

Arm/disarm and per-camera motion switches with schedules (Blink cloud); expiring share link for a
clip (police, insurer); installable web app with phone push (needs checking behind Pangolin's
sign-in); day view with a scrubber over the day's stills; hub-to-display Wi-Fi speed test on the
Diagnostics screen; remote screenshot and diagnostics bundle; user audit log (who watched, who
changed what); MQTT or signed webhooks (only if a home automation system appears); RTSP re-stream
(each open wakes a camera; ha-blink-plus warns that running Frigate on one "drains a Blink battery
in hours").

### 3.3 Lessons from the other projects to act on

1. **No alerts for old clips.** After a card swap or an outage the display uploads a backlog; those
   clips must not fire alerts (madmachinations treats existing clips as a "historical baseline").
   Needed before alerts go live.
2. **Repair damaged clips.** The homebridge project found Sync Module 2 USB clips with timestamp
   gaps or broken audio and salvages them; the hub only probes today.
3. **Wi-Fi power save.** watchman's Pi dropped Wi-Fi every 5 minutes after power save came back on;
   check the display's setting while working on its weak signal.
4. **Start-up current.** HomeTiles dims the screen until Wi-Fi connects; on this board a brownout is
   a drive unplug for the Sync Module.
5. **Same board, SD reboot report.** HomeTiles issue #55 reports an SD-related reboot on a
   JC8012P4A1 V2; read it before the 7-day test.
6. **Close idle players.** An open player keeps the Sync Module busy; the web app's live view now
   stops when the tab is hidden, and the hub ends a session 8 s after its last viewer.
7. **One Blink client at a time.** Another program polling the same Blink account (Home Assistant's
   Blink integration, a blinkpy script) causes "system busy" in the Blink app.

Effort: S = days, M = 1-2 weeks.
