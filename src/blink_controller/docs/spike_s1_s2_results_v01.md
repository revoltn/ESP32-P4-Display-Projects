# Spikes S1 and S2: first bench results (2026-11-21)

First session with the 10.1" board, the Blink Sync Module 2 and a card. Procedures:
[S1](../spikes/s1_usb_sd/README.md), [S2](../spikes/s2_sm2_trace/README.md). Raw console logs and
the trace are in `spikes/s1_usb_sd/logs/` (kept locally, not in git).

**Headline: the Sync Module accepts the ESP32-P4 as its USB drive, at high speed, and takes it
back by itself after a disconnect.** While the Blink trial ran, only the daily backup reached the
drive; once it was cancelled, per-event clips reached the hub 30-45 s after each motion.

## Setup

| Item | Value |
|---|---|
| Board | JC8012P4A1C 10.1", ESP32-P4 rev v1.3, S1 spike firmware (build of 2026-11-21) |
| Console | CH340 socket ("USB-TTL"), COM6 on Kent's PC, 115200 baud |
| Sync Module | Powered from a PC USB port |
| Cable | Kent's home-made USB-A to USB-C, 5 V wire open |
| Card | 128 GB, CID manufacturer 0xFE, OEM 0x3432, made 2024-04, 4 MB allocation unit |
| Blink account | Free trial active (found during S2-3) |

## S1: sockets, cable, card

| Step | Result |
|---|---|
| S1-1 sockets | **The board's labels are swapped for the two native ports.** "USB-TTL" = CH340 (COM6). "High speed USB" = USB-Serial/JTAG (COM4). **"Full Speed USB" = the high-speed port**: the drive enumerated there at HIGH (480 Mbit/s), from the PC and from the Sync Module. Nothing enumerated as a drive on "High speed USB" |
| S1-2 cable | Data good at high speed. 5 V open: with the data-only cable still in a PC port, pulling the board's own PC cable powered the board off (power-on reset afterwards) |
| S1-3 card | Ready in 98 ms at 20 MHz, 4-bit, LDO channel 4 at 3.3 V. The factory firmware's 0x107 failure did not occur. 64 MB read: 0 errors, 7.1 MB/s. 17 MB write + verify (the wipe below): PASS, 3.9 MB/s write, 6.4 MB/s read |
| Not done yet | 40 MHz; the 10 GB write-verify through USB (S1-6, the async I/O decision); Wi-Fi against card traffic (S1-8); a full-capacity check of this card |

## S2: what the Sync Module does

### Enumeration (S2-1)

| | Result |
|---|---|
| Speed | HIGH (480 Mbit/s) every time (four attaches) |
| Time from connect to configured | 676 ms (first), 475-494 ms after |
| Commands | INQUIRY, TEST UNIT READY, READ CAPACITY(10), MODE SENSE(6) (page 0x3F), PREVENT ALLOW MEDIUM REMOVAL (toggled several times, ends with prevent = 1), READ(10), WRITE(10). **No unsupported command** |
| First read | About 1.1 s after attach: sectors 0-7 |
| Idle polling | None seen: after its start-up burst the module sends no TEST UNIT READY or reads while idle (one read in 10 minutes) |
| App | Sees the drive; on a blank drive it offers Format |

### Format (S2-2)

The module only formats a drive it cannot use. A card a PC had formatted as FAT32 was **accepted as
it was** (no Format offered; the module wrote to it). To get the module's own format, the card's
first 17 MB were overwritten with the firmware's guarded write test (Kent asked for a format), after
which the app offered Format.

| | 24 MB RAM disk | 128 GB card |
|---|---|---|
| Partition table | MBR, one entry, type 0x07 | MBR, one entry, type 0x07, disk signature 32BD7984 |
| Partition start | Sector 48 | **Sector 63** (not 4 KB aligned) |
| Filesystem | exFAT 1.0, 1 FAT | exFAT 1.0, 1 FAT |
| Cluster | 4 KB | **128 KB** (983,968 clusters) |
| Volume label | "Blink" | (not read) |
| Format cost | 8 writes, 92 KB | 519 writes, 4.0 MB, about 4 s; then 0.6 MB 37 s later (folders) |
| App afterwards | "too full" (below the 375 MB rule) | Formatted OK |

Folder skeleton (read on the RAM disk): `blink/.tmp/`, **`blink/.recs/`**, `blink_backup/`, all
empty. `.recs/` is in no prior-art project. Timestamps are UTC with no offset recorded.

### Every mount writes the boot region

Each time the module mounts the volume it writes 8 sectors at the partition start (volume flags
0x0002, "volume dirty"). That is about 1.3 s after attach.

### Soft disconnect (S2-5.1, RAM disk)

`usb cycle 10`: the module configured the drive again **475 ms after reconnect**, read it after
1.1 s and wrote the boot region after 1.3 s, with no action in the app. Whether recording resumes
could not be checked (no recordings, see below).

### Clips (S2-3): blocked by the free trial

3-5 motion clips were triggered with the system armed. **The card saw no writes at all in the
following 10 minutes**; the clips appeared in the app's cloud list. A Blink plan or trial makes the
module write to USB only in its daily backup (research findings 2.3); the account has a trial
running. The drive was left attached with the trace running to catch the daily backup.

### The daily backup (same evening, M1 firmware)

By 18:00 the module had written its daily backup: **275 clips** in `blink_backup/26-11/26-11-21/`,
named exactly like `blink/` clips (`HH-MM-SS_<camera>_<seq>.mp4`; cameras "front" and "FrontDoor").
**The times in these names are local time, not UTC:** a clip named 16:45 was on the card at
18:00 AEST (08:00 UTC), so read as UTC it would lie 9 hours in the future. The hub first filed nine
clips 10 hours late; it was stopped, fixed (`system.card.backup_name_times`, default `local`;
`clip_name_times` for `blink/` stays `utc` until per-clip recordings are measured; a
`clip_time_in_future` event flags a wrong setting), its database cleared, and the backup sent
again. The display archived the backup through the new `blink_backup/` support at about
170 KB/s over the weak Wi-Fi.

### Per-clip recording (S2-3), after the plan was cancelled (22:30, same evening)

The trial was cancelled at about 22:30 AEST. **The module wrote per-event clips into `blink/` at
once**: six in the first 12 minutes, numbered from 001 (`blink/26-11/26-11-21/12-31-08_FrontDoor_001.mp4`
and on). Unlike the backup, **these names are UTC** (12:31 in the name = 22:31 AEST), so the hub's
`clip_name_times=utc` default was right and `backup_name_times=local` differs from it. From the
start of the motion to the clip filed on the hub took **29-45 s** (clip length, the module's write,
the display's settle and scan, the upload over weak Wi-Fi). No `clip_time_in_future` event. The
report that cancelling a trial does not change things at once (research findings 2.3) did not hold
here.

## What this changes in the design

| Finding | Change |
|---|---|
| Socket labels swapped | Technical approach 2.1 and the S1/S2 procedures now name the socket by its label: the Sync Module goes in **"Full Speed USB"** |
| `blink/.recs/` exists | Cleanup must never touch it (added to the protected list). The scanner reads only dated folders, so it ignores it |
| Partition start varies (48, 63) | Always taken from the partition table; blink_core already does |
| A PC-formatted FAT32 card is used as is | Both FAT32 and exFAT stay supported. The spike's `sd layout` missed this card because its type text is "FAT32" padded with NUL bytes; blink_core decides from the numeric fields, and a test with this card's real boot sector now proves it (`test_basics.c`, suite `volume`) |
| Boot region written on every mount | The first scan after any attach sees a host write and waits; harmless |
| No idle polling | Matches "attach and detach come from bus events"; nothing in the design relied on polling |
| A trial or plan stops per-clip writes | Already a stated limitation; the "no clips for N hours" health alert matters more than thought, because Blink starts a trial by itself. The display now archives `blink_backup/` when the hub's `archive_backup_folder` is on |
| Backup file names use local time | The "times in paths are UTC" rule (from prior art) is wrong for `blink_backup/`; the clock is now a per-root setting. Measured the same evening: `blink/` names are UTC, as prior art says |

## Next

1. Trial cancelled; S2-3 passed. Still to do: S2-4 (idle and read-back), S2-5 (reactions with
   recording) and the 24-hour run (S2-6).
2. S1-6: the 10 GB write-verify through USB from the PC, and a full-capacity check of this no-name
   card (manufacturer 0xFE is not a registered maker; fake-capacity cards lose data silently).
3. Then flash the M1 firmware (the board shows nothing on screen while the spike firmware runs).
