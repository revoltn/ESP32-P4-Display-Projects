# Talk uplink research, v01 (2026-11-28)

Why browser-to-doorbell talk was silent on the first real try, what other projects send, and which
uplink variants the hub now offers for the next live test. Code: `hub/blink_hub/talk.py` (module
docstring has the variant table), `webapp/src/components/TalkControl.tsx` (admin picker).

**Status (2026-11-28, evening): `pts90k` was heard at our Blink Video Doorbell**, the first doorbell
any project has reported. It is now the default. It was very quiet; the hub now boosts the microphone
by a configurable loudness and starts its encoder before the unmute (section 8).

## 1. The first try (2026-11-28)

Blink Video Doorbell on a Sync Module 2; live view with picture and downlink sound. Kent unmuted three
times and heard nothing at the door. The hub sent blinkpy PR #1303's framing: start-audio (0x17,
sequence 3), then one ADTS AAC-LC 16 kHz mono frame per 0x05 message, sequence 100001 upwards and
never reset, then stop-audio (0x17, sequence 4). FFmpeg's native AAC encoder at 32 kb/s with its
defaults. 431 frames went out; the relay took them. On the third unmute the relay closed about 2 s
after start-audio (`relay_ended`).

The same day Kent confirmed that **talk from the official Blink app plays through this doorbell**.
Speaker, volume and the two-way-audio setting are fine, and the model supports talk. Device settings
are ruled out.

Two things in the first try's log did not mean what they seemed to:

- **"the camera answered with audio config 0ca000000300000000" on each unmute.** The hub's reader
  kept the first 0x0C it saw and `talk_start` returned that cached copy every time. Cameras send 0x0C
  at session start anyway (see 3.3), so we cannot tell whether the doorbell answered start-audio at
  all. Fixed: `talk_start` now counts only a 0x0C or 0x18 that arrives *after* the start.
- **`other_message_types: {}`.** The closing log line was written after the live view had closed,
  and by then the relay object had been dropped. It would have printed `{}` whatever the relay sent,
  including a 0x08 close. Fixed: the closed relay is kept for the log, and every control message is
  now logged when it arrives (3.4).

## 2. Sources, strongest first

| Source | What it is | Evidence it works |
|---|---|---|
| [Teethree89/ha-blink-live-view-proxy](https://github.com/Teethree89/ha-blink-live-view-proxy) `proxy/blink_proxy/ptt.py`, `constants.py`, `docs/CONFIGURATION.md`; [PR #47](https://github.com/Teethree89/ha-blink-live-view-proxy/pull/47), [PR #29](https://github.com/Teethree89/ha-blink-live-view-proxy/pull/29) (MIT) | HA proxy with push-to-talk over IMMIS | **Heard by ear** on a Wired Floodlight (`superior`), a `catalina` and an `xt2` after one fix: `-aac_pns 0`. A Mini (`owl`) was heard in June, and again with the fix, by two people. A capture of the official app guided the fix. **Doorbell (`lotus`) never tested.** |
| [EndOfTheLine-HA/blinkbridge v0.1.0](https://github.com/EndOfTheLine-HA/blinkbridge/tree/v0.1.0) `blinkbridge/speaker.py` (MIT), used by [blink-camera-messages](https://github.com/EndOfTheLine-HA/blink-camera-messages) | Plays TTS WAVs through a live view | **Heard** on a Blink Mini, one test (release notes, 2026-11-10). |
| [zperkd/blink-plus](https://github.com/zperkd/blink-plus) `transport.py`, `microphone.py`, `docs/TWO_WAY_TALK.md` (MIT) | HA integration with talk | **Heard** on "one Mini-class camera" (test tone and voice). Doorbells are named as untested. |
| [skornehl/ha-blink-plus v0.4.0](https://github.com/skornehl/ha-blink-plus/releases/tag/v0.4.0) `immis.py`, `talk.py` (Apache-2.0), adapted from zperkd | HA integration with talk | "Verified on a Blink Mini; other models are untested." |
| [blinkpy PR #1303](https://github.com/fronzbot/blinkpy/pull/1303) (open, unmerged) | Library building blocks for talk | The author says it was tested on a real doorbell with "two-way audio frames sent without the connection dropping". **No one reports hearing sound.** There is no discussion on the PR. This is the framing the hub used. |
| akramercury/ha-blink-plus `docs/blink-api-map.md` (in `reference/ha-blink-plus/`) | Notes on the app's `libwalnut.so` | Lists the message type enum, with AUDIO=5 "two-way talk upstream" and AUDIO_CONFIG=12. Says the app encodes AAC-LC. Talk was not reverse engineered. |
| sealad886 homebridge plugin `src/blink-api/immis-proxy.ts` (in `reference/homebridge-blink-new-api/`) | Disabled scaffold | Sends LOAS/LATM in 0x18 messages, with a 1-byte payload on the session command. It is marked "not yet confirmed" and talk ships disabled. **Contradicted by every source that works; ignore it.** |
| [jakecrowley/blink-immis-proxy](https://github.com/jakecrowley/blink-immis-proxy) | mitmproxy and socat setup for capturing the app on a rooted phone | Tooling only. Use it if we need ground truth for the doorbell. |

No source anywhere reports talk heard at a **doorbell**. The blinkpy PR author tried a doorbell and
reports no sound. (Ours was heard with `pts90k` later the same day; section 8.)

## 3. What the sources agree on, and where they differ

### 3.1 Agreed by every implementation people have heard

- Talk rides the open live-view connection: no extra HTTP call and no separate socket.
- Start: message type 0x17 (SESSION_LV_CMD), **sequence field 3, no payload**. Stop: 0x17,
  sequence 4.
- Audio: message type **0x05**, **one ADTS AAC-LC frame per message**, 16 kHz, mono, 1024 samples
  (64 ms), with the 7-byte ADTS header **kept**. Teethree89 has an option to strip the header; it is
  off by default and "changes nothing".
- Frames go out paced at real time. In the hub the browser's 20 ms PCM sets the pace.
- The audio sequence field **restarts at every start-audio** and **starts at 0**. Nobody heard
  100001 upwards.

### 3.2 Where they differ

| | Teethree89 | BlinkBridge | zperkd / skornehl | blinkpy PR #1303 (= hub's first try) |
|---|---|---|---|---|
| Encoder | FFmpeg `aac`, `-aac_pns 0`, 40k | FFmpeg `aac`, `-aac_pns 0`, 40k | PyAV `aac` 24k (zperkd); FFmpeg 32k (skornehl); PNS at default (on) | (caller's choice); the hub used FFmpeg 32k, PNS on |
| 0x05 sequence | 90 kHz timestamp: 0, 5760, ... | 90 kHz timestamp: 0, 5760, ... | frame counter 0, 1, 2 ... | 100001, 100002 ..., not reset |
| Waits after start | no | no | for a fresh 0x18 (3 s) | for 0x0C |
| Live-view token | real (default) | empty (stock blinkpy) | real (required) | real |
| Keepalive | blinkpy's: 0x0A every 10 s **and 0x12 latency stats every 1 s** | same (blinkpy fork) | blinkpy's (zperkd); own 0x0A + 0x12 every 1 s, plus an initial 0x0A seq 0 (skornehl) | 0x0A every 10 s + 0x12 every 1 s |
| Heard on | Mini, Floodlight, catalina, xt2 | Mini | Mini | nothing |

The hub's relay (vendored from madmachinations) sends the initial 0x0A seq 0 and 0x0A every 10 s,
but **no 0x12 latency stats**. Every working client sends them.

Teethree89 PR #47 says the app capture showed "a per-press frame counter in place of the timestamp".
The 90 kHz timestamp still worked on four families, so the camera accepts at least both of these.

### 3.3 The 9-byte 0x0C message: not decoded

`0c a0000003 00000000` is a normal relay header: type 0x0C (AUDIO_CONFIG in the libwalnut enum),
sequence field 0xA0000003, length 0, no payload. What is known:

- The blinkpy PR #1303 author got **the same bytes** from a doorbell (the PR's test fixture).
  Teethree89 calls 0xA0000003 "the camera's own" on a Wired Floodlight. So it is not
  doorbell-specific.
- Cameras send it **at session start**, not only as an answer. Teethree89 PR #29 says that at session
  start the camera sends message types "24/24/12/19" (0x18, 0x18, 0x0C, 0x13). The answer to
  start-audio on a Floodlight is 0x18 sequence 4, "the same packet the camera sends at session start
  and again after STOP. A state report, not an ack."
- Teethree89 keeps `IMMI_AUDIO_CONFIG_SEQUENCE = 0xA0000001`, "the empty AAC-LC audio config marker
  seen in Blink sessions", which the client may send (`ptt_send_audio_config`, off by default). On the
  Floodlight, sending it as 0xA0000001 or 0xA0000003 did not help, but PNS was still on in those
  tries.
- Guesses we cannot check: 0x00A0 = 160 samples, a codec byte 0xA0, the low byte as flags (blinkpy:
  "AAC-LC format (and AEC support)"). **Not decoded.**

### 3.4 Why the hub could not see what the relay said

The vendored reader counted message types other than video and auth, but the closing log line read
those counts after the live view had closed (section 1). It now keeps the newest 64 control messages
with arrival time and first 16 bytes. Talk logs each one as it comes in, with the time relative to
start-audio (negative for those from before the talk socket opened), up to 40 lines per socket.

## 4. Hypotheses for the silence, ranked

Device settings are ruled out (section 1).

1. **PNS frames from FFmpeg's AAC encoder (strong).** FFmpeg's native `aac` encoder turns Perceptual
   Noise Substitution on by default. Teethree89 PR #47 shows the decoder in at least three Blink
   families does not handle a PNS frame. Those cameras "simply never played a sound" (catalina), or
   took 65-130 frames silently and then sent 0x08 and closed the stream (Floodlight). A replay
   harness bisected it: default output closed after 67-71 frames every run; `-aac_pns 0` held the
   whole press. A hybrid run closed 70 frames after the first PNS frame. Our try matches: silence,
   then one relay close soon after a start. The hub sent PNS-on audio at 32k.
   *Confirm:* `nopns` or `pts90k` plays at the door.
2. **The audio sequence field (medium).** Every implementation that was heard restarts it at 0 for
   each press (a 90 kHz clock or a counter). The hub sent 100001+ and never reset it. If the camera
   reads the field as a 90 kHz clock, 431 frames 1 tick apart are all "now", and a jitter buffer may
   drop them. PR #1303's claim that overlapping keepalive numbers reset the connection is unverified.
   *Confirm:* `nopns` stays silent but `pts90k` or `count0` plays.
3. **No 0x12 latency stats (weak to medium).** Every client that was heard sends 0x12 every second
   (blinkpy's `send()`, skornehl). The hub's relay does not. They describe downlink presentation, so
   gating the speaker on them would be odd, but this is a real difference from all the working
   clients. *Confirm:* `pts90k_stats` plays where `pts90k` did not.
4. **A doorbell-specific handshake (weak).** Doorbells may differ: no doorbell has been heard by any
   project, the PR #1303 author's doorbell was silent too, and the official app works on ours. The
   app might reply with its own 0x0C 0xA0000001, or doorbells might need something the cameras do
   not. *Confirm:* `pts90k_cfg` plays. If nothing plays, capture the app (jakecrowley tooling) at the
   doorbell.
5. **Raw AAC instead of ADTS (weak).** Teethree89 found stripping "changes nothing" on a Floodlight,
   and all heard implementations keep ADTS. *Confirm:* `pts90k_raw`.
6. **Real vs empty live-view token (unlikely).** BlinkBridge was heard with the empty token, and
   skornehl requires the real one. The hub uses the real one, which matches skornehl and Teethree89.

Also unlikely: codec (all agree on AAC-LC), sample rate (16 kHz in every source; the downlink is
16 kHz too), mono, frame size and bitrate (24k to 40k all worked), and pacing (real time in both).

## 5. Variants in the hub

The table is in `talk.py`'s module docstring. In short:

| name | changes from the first try |
|---|---|
| `pts90k` (default since 2026-11-28; heard at the doorbell) | `-aac_pns 0`, 40k, sequence = 90 kHz timestamp from 0 per press (the Teethree89 / BlinkBridge recipe) |
| `pr1303` | none (the first, silent, try) |
| `nopns` | `-aac_pns 0` only |
| `pts90k_stats` | `pts90k` + 0x12 latency stats (seq 1000, 24 zero bytes) every second from the unmute |
| `count0` | `-aac_pns 0`, 32k, sequence = frame counter from 0 per press (the zperkd / skornehl recipe) |
| `pts90k_raw` | `pts90k` with the ADTS header cut off |
| `pts90k_cfg` | `pts90k` + 0x0C 0xA0000001 (no payload) right after start-audio |

Choosing:

- **Per unmute, no restart (admin only):** the talk control in the live view shows a picker when the
  hub offers variants, which it does to admins only. The pick goes with the unmute as
  `{"t":"mic","on":true,"variant":"pts90k"}`. Mute, pick another, and unmute again.
- **Default for everyone:** `pts90k` in the code since it was heard. `BLINK_HUB_TALK_VARIANT=<name>` in
  the hub's environment still overrides it; the hub reads it each time a talk socket opens, so it
  needs a container restart but no rebuild. An unknown name logs a warning and uses `pts90k`.

Every unmute gets a clean encoder (warmed before it, section 8), so the timestamps and FFmpeg's
state begin together.

## 6. The test at the doorbell

Before starting: open the live view as an admin, check the picker is there, and set the phone's Blink
app aside so it does not hold the doorbell.

Order, one unmute of 5-10 s of speech each, then mute:

1. `pts90k`: the recipe heard on four families. Most likely to play.
2. If silent: `pts90k_stats`.
3. If silent: `count0`.
4. If silent: `pts90k_cfg`, then `pts90k_raw`.
5. If 1 played and there is time: `nopns`, then (optional) `pr1303`. This tells us whether PNS alone
   was the cause. It is not needed to ship.

**After a try that ends the live view, wait about three minutes before the next.** Teethree89 PR #29:
after a failed talk a Floodlight "will not rejoin a live view for roughly three minutes".

What to look for in the hub log (`talk:` lines) after each unmute:

- `unmuted the microphone; variant X (...)`: the right variant went out.
- `the camera answered start-audio after N ms with 0x18: ...`: a fresh answer. A 0x18 seq 4 within
  about 100 ms is what cameras send. `no fresh 0x0C or 0x18` means the doorbell said nothing new.
- `relay sent 0x.. +N ms after ...`: everything the relay said. Negative times are the session-start
  messages (expect 0x18, 0x0C, 0x13). A **0x08** a few seconds after start-audio is the decoder
  giving up (hypothesis 1 or 2). 0x15 is the accessory channel.
- `audio message 1/2 (variant X, N bytes): 05 ...`: the first 16 bytes on the wire. The sequence
  field is bytes 2-5 and should read 00000000, then 00001680 for `pts90k` or 00000001 for `count0`.
- On mute: `N frames in T s live (R/s, expected 15.6)`. R far below 15.6 means the encoder or
  browser starved. `microphone peak / rms dBFS`: a peak near -inf means the browser sent silence
  (an OS-level mute, for example), not a Blink problem.
- At the end: `the live view ended (relay_ended: ...)`, or `is still on`, plus the counts of every
  control message while the talk socket was open.

Report back: which variant was heard, and the `talk:` lines for that unmute and for the silent ones
before it.

## 7. Still unknown

- ~~Whether any of this works on a **doorbell**.~~ It does: `pts90k`, section 8.
- What the 0x0C word means, and whether the official app sends anything on the doorbell that the
  cameras do not need.
- Whether the sequence field matters at all once PNS is off (`nopns` and `count0` were not tried at
  the doorbell after `pts90k` played), and so whether PNS alone silenced the first try.
- Whether the doorbell answers start-audio (a fresh 0x0C or 0x18): `pts90k` waits up to 1 s for it
  before the first audio, which Teethree89 does not. If the log shows `no fresh 0x0C or 0x18`, that
  second is the largest part of the start delay left (section 8).

## 8. Result at the doorbell, loudness and start delay (2026-11-28, evening)

**Heard.** Kent unmuted in the web app with the variant `pts90k` and heard himself at the Blink Video
Doorbell. This is the first report of talk heard at a doorbell from any open project. `pts90k` is the
default from now on; the others stay in the admin's picker.

**Very quiet.** The hub's log for that press: microphone peak -5 dBFS, rms -29 dBFS. Speech has a
high crest factor and the browser's automatic gain does not lift the average, so plain gain would clip
the peaks long before the average is loud. The hub now runs, when the gain is above 0:
`highpass=f=120` (rumble), `acompressor` 4:1 above -28 dBFS (threshold 0.04) with the makeup gain,
then `alimiter` at 0.9 of full scale. Measured on a PC with FFmpeg 9.0 and a -29 dBFS tone, after
AAC encode and decode: 0 dB stays at -29 dBFS rms; 12 dB gives about -19; 18 dB about -13; 24 dB about
-7. The limiter's auto level (FFmpeg's default `level=1`) scaled its output back up by 1/0.9, so at
24 dB the peaks reached full scale and the AAC encoder clipped them; it is now off (`level=0`) and the
filtered peaks stay at 0.9. Loudness is configuration (`system.live.talk_gain_db`, default 12, and
each camera's `talk_gain_db`, Settings > Cameras), and an admin can try a value per unmute from the
talk control and save it for the camera (requirements FR-LIVE-16, FR-WEB-30). 18 dB was used live
through `BLINK_HUB_TALK_GAIN_DB`, not yet judged by ear at the door.

**The first words were lost.** The first audio frame left the hub about 4 s after the unmute. In that
time FFmpeg was started (on a PC it takes 30 ms to start and 170 ms from the first sound to the first
frame; on the hub it was not measured), the hub waited for the camera's answer to start-audio (up to
1 s for `pts90k`), and the page sent sound only after the hub said live. How the 4 s split is not
known; the new log lines will show it. Now the encoder starts when the talk socket opens,
is fed 0.2 s of silence (dropped) so it is past probing, and waits. Nothing goes to Blink before the
unmute. Each mute stops the encoder that carried sound and warms a fresh one, so nothing from before
a mute can follow the next unmute. With the fake camera (which answers at once) the first audio frame
leaves 62 ms after the unmute on a PC; the hub logs `first audio frame N ms after unmute` on every
press. On the hub the start-audio wait is still in it whenever the doorbell does not answer.
