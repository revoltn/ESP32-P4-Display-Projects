# s2_sm2_trace: Sync Module 2 acceptance (spike S2)

Spike S2 of [`technical_approach_v01.md`](../../docs/technical_approach_v01.md), section 7.1: does
the Blink Sync Module 2 accept the ESP32-P4 as its USB drive, and what exactly does it do to the
drive? There is no separate firmware: S2 runs the **s1_usb_sd** firmware
([`../s1_usb_sd/README.md`](../s1_usb_sd/README.md): build, flash, restore, the console, every
command). Record results in the S2 part of the recording sheet at the end of that README.

| | |
|---|---|
| Measure | Enumeration; what the Blink app formats (partition scheme, filesystem, cluster size, skeleton); writes per clip and the delay to final metadata; whether `.tmp` then rename holds; idle polling; clip read-back; reaction to a 10 s soft disconnect, a 3 s reboot, "medium not present" and Safe Eject; codec of the clips (`ffprobe`) |
| Pass | The SM2 formats and records; 24 h with 20+ clips all valid on a PC; recording resumes within 60 s of a soft disconnect with no user action |
| If it fails | Descriptor changes; SanDisk identity; full speed; raw TinyUSB with a media-changed signal. If the SM2 refuses the P4 outright, stop and decide with Kent (Pi Zero fallback) |

## Before you start

- **S1 done**: the high-speed socket is known (S1-1), the power-open cable is checked (S1-2), the
  card works at the chosen speed (S1-3/S1-4), and the standard build passed the USB
  write-verify (S1-6). If S1-6 needed the sync-I/O fallback, flash that variant for S2 too.
- The 64 GB high-endurance card in the slot. Its contents do not matter: the app will format it.
- A Blink account **without** a subscription or trial on this Sync Module (with one, the module
  writes only a daily backup; research findings 2.3).
- Wiring:
  - Sync Module on its own 5 V / 1 A supply.
  - **Power-open cable** from the Sync Module's USB-A port to the board's high-speed socket.
    Never a standard cable.
  - Board powered and console connected through one of the other two sockets, from the PC.
- Console capture for the whole session, without resetting the board when it opens:

  ```powershell
  cd U:\Dev\ESP32-P4\ESP32-P4-Function-EV-Board\src\blink_controller\spikes\s1_usb_sd
  python ..\tools\console_log.py COM4 --log s2_2026-11-23.txt
  ```

  The PC clock in front of every line lets you match app actions to the trace. Use `mark <text>`
  on the console every time you do something in the app or at the bench.

## S2-0. Prepare

```
sd init                 (or "sd init 40000" if S1-4 passed and you chose 40 MHz)
sd layout               the card as it is now
usb id                  shows the identity; "default" for the first run
trace clear
stats reset
trace live on           every card command and event is printed as it happens
```

`trace live on` keeps the capture complete. If the console falls behind (a format writes
thousands of records quickly) it prints `# N trace records lost`; the records are still in the
ring and `trace csv 20000` afterwards fills the gap (the analyser removes duplicates).

## S2-1. Enumeration

1. Optional, for the full USB protocol of the first enumeration: flash the
   `sdkconfig.usbdebug.defaults` variant (commands in that file). Otherwise `usb debug on` gives
   esp_tinyusb's own lines and journals every TEST UNIT READY.
2. `mark S2-1 usb start`, then `usb start`.
3. Watch for `ATTACHED configured speed=HIGH ... ms after connect`. Then `usb status`, `usb scsi`.
4. In the Blink app: Local Storage. Note exactly what it shows (drive detected? size? "format"?).
5. `usb debug off` once enumeration is done.

Record: speed, enumeration time, the SCSI commands and their counts, any `UNSUPPORTED` command
(esp_tinyusb fails those, with an endpoint stall when a data phase was expected; the Linux gadget
projects run with `stall=0` because "the SM2 mishandles" stalls), TEST UNIT READY interval,
whether PREVENT ALLOW MEDIUM REMOVAL was sent, what the app shows.

## S2-2. The format

1. `mark S2-2 format tap`, then tap "Format USB Drive" in the app.
2. When the app reports success: `mark S2-2 format done`, `stats`, `sd layout`.
   (`sd layout` only reads two sectors; reading while the module is attached is safe.)
3. `trace csv 20000` if live printing lost records.

Record: the `L,` line (partition scheme, start sector, filesystem, cluster size, volume serial),
how many writes and megabytes the format took and how long. The folder skeleton is checked on a
PC at the end (S2-7).

## S2-3. Clips: writes per clip and time to final metadata

1. Arm the system in the app. Trigger motion in front of one camera; at the same moment type
   `mark clip 1 <camera>`. Wait at least 60 s between triggers.
2. Do this for at least 5 clips, on more than one camera if possible.
3. Analyse the capture so far (on the PC, in another window):

   ```powershell
   python ..\tools\trace_analyze.py s2_2026-11-23.txt --gap 5 --bursts-csv s2_bursts.csv
   ```

   The WRITE BURSTS table should show one burst per clip: commands, megabytes, contiguous runs,
   file-data megabytes, metadata writes and "last data -> last write s" (the delay from the last
   file-data write to the final metadata write). `--detail N` lists every run of burst N with its
   region (FAT, allocation bitmap, root directory, cluster heap).
4. "GAPS BETWEEN HOST WRITES" gives the longest gap **inside** a burst: the idle threshold of the
   product's drive state machine (5 s to start with) must stay above it (rule A22). If two clips
   merge into one burst or one clip splits into several, re-run with a different `--gap`.

`.tmp` then rename: the trace alone cannot name files. Evidence, strongest first:
- At the end of the run (S2-7) the card on a PC: `blink/.tmp/` empty or holding only a clip that
  was in progress; every file in a dated folder complete and playable.
- Optional mid-run check: right after a trigger, while the burst is still running, `usb stop`,
  `sd deinit`, take the card out and look at `blink/.tmp/` on a PC; card back, `sd init`,
  `usb start`. (This also tests how the module copes with a vanished drive.)
- In `--detail`, two directory-entry updates per clip in different directory clusters (one in
  `.tmp`, one in the dated folder) point the same way.

## S2-4. Idle polling and clip read-back

1. `mark S2-4 idle`; leave everything alone for 30 minutes.
2. `mark S2-4 playback <clip>`; play one local clip in the app (the module reads it and uploads
   it to the cloud for the app; research findings 2.4).
3. Analyse: "HOST READS WHILE WRITE-IDLE" (count per minute, most-read addresses and their
   region) and the reads after the playback mark.

## S2-5. Reactions

For each test: `mark` before, note the app's storage status during and after, then trigger
motion within 60 s of the drive coming back and see whether a clip is recorded without touching
the app. `events 20` shows the `ATTACHED` time; `usb status` shows the enumeration time.

1. **10 s soft disconnect:** `usb cycle 10`. It prints how long the module took to configure the
   drive again.
2. **3 s reboot:** store a boot list that brings the drive back by itself, about 3 s after the
   reset, and keeps the trace running:

   ```
   autorun set "trace live on; sd init; wait 2000; usb start"
   reboot
   ```

   The console is ready roughly 1 s after the reset (ROM, bootloader and start-up included);
   `sd init` takes a few hundred ms; so the drive returns about 3 s after `reboot`, plus the
   module's own enumeration time. Afterwards `boot` (it must name `(the "reboot" command)` and
   must not say `UNEXPECTED RESTART`) and `events 20`. Remove the list with `autorun clear` when
   S2 is over.
3. **Medium not present:** `usb medium off`, wait 30 s (the module's TEST UNIT READY polls get
   "not ready, medium not present"; the card is not touched), then `usb medium on`. Repeat with
   `usb medium on ua` (one "medium may have changed" unit attention first, as a Linux gadget
   sends on reattach).
4. **Safe Eject in the app:** Local Storage -> Safely Eject. Watch `events` (a START STOP UNIT
   eject, or the module simply stops polling?) and `usb status` (no `TRIPWIRE`; storage owner
   stays USB: with `auto_mount_off` the eject does not hand the card to the firmware). Then find
   what brings the drive back: waiting, `usb cycle 5`, or the app.

Record for each: re-attach time, app status, whether recording resumed within 60 s with no user
action. **Pass (design): recording resumes within 60 s of a soft disconnect with no user action.**

## S2-6. 24 hours

1. Leave the system armed for 24 hours with at least 20 clips (trigger some by hand if the
   cameras are quiet). Keep the console capture running.
2. Every few hours: `status`, `stats`, `boot`, `heap`. Any unexpected restart, card I/O error or
   `TRIPWIRE` is a finding.
3. At the end: `trace live off`, `usb stop`, `sd deinit`, card out.

## S2-7. The clips on a PC

Windows writes a `System Volume Information` folder to drives it mounts; the module probably
ignores it, but note it in the report. A Linux or macOS machine, or a write-blocking card reader,
avoids it.

1. Skeleton: list the root, `blink/`, `blink/.tmp/`, `blink_backup/` and a dated folder.
2. Copy the clips off, then check every one:

   ```powershell
   Get-ChildItem -Recurse F:\blink -Filter *.mp4 | ForEach-Object {
     $info = ffprobe -v error -show_entries format=duration:stream=codec_type,codec_name,profile,width,height,r_frame_rate,sample_rate -of compact=p=0 $_.FullName
     "{0}`t{1}`t{2}" -f $LASTEXITCODE, $_.FullName, ($info -join ' | ')
   }
   ```

   A clip is valid when ffprobe exits with 0 and reports a duration above 0.

Record: number of clips, all valid or not, codec, profile, resolution, frame rate, audio.

## Fallbacks, in the design's order

| Fallback | How with this firmware |
|---|---|
| Descriptor changes | `usb stop`, `usb id stock` (esp_tinyusb's own descriptors and INQUIRY "TinyUSB / TEST MSC Storage"), `usb start`. The default identity already differs from stock: self-powered, own INQUIRY strings, MAC serial |
| SanDisk identity | `usb stop`, `usb id sandisk` (0781:5571 "SanDisk Cruzer Fit", bus-powered 200 mA, rule A37), `usb start` |
| Full speed | **Not available** in this firmware: esp_tinyusb 3.0.1 always runs the high-speed port at high speed. Needs a code change |
| Raw TinyUSB with a media-changed signal | Partly covered: `usb medium off` then `usb medium on ua` raises "not ready to ready change, medium may have changed" once. A raw-TinyUSB build is not prepared |
| The SM2 refuses the P4 outright | Stop and decide with Kent (Pi Zero fallback) |
