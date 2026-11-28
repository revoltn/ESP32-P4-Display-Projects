# s1_usb_sd: firmware and bench procedure for spikes S1 and S2

Spike S1 (socket, cable, SD) and spike S2 (Sync Module acceptance) of
[`technical_approach_v01.md`](../../docs/technical_approach_v01.md), section 7.1, on the Guition
JC8012P4A1C 10.1" (ESP32-P4 rev v1.3, ESP32-C6 Wi-Fi coprocessor). This file is the S1 procedure;
S2 uses the same firmware and is in [`../s2_sm2_trace/README.md`](../s2_sm2_trace/README.md).
Record results in a copy of the [recording sheet](#recording-sheet) at the end of this file.

The firmware is driven entirely from a serial console. The display stays dark: it is not
initialised. **Nothing starts by itself**: after boot the card is unpowered, USB is off and the
Wi-Fi link to the C6 is down, until you type the commands below.

## What the firmware does

| Part | Source | What it is |
|---|---|---|
| SD card | `main/sd_card.c` | Technical approach 2.3, step by step: LDO channel 4 at 3.3 V (`sd_pwr_ctrl_new_on_chip_ldo`), `sdmmc_host_init()`, `sdmmc_host_init_slot(SDMMC_HOST_SLOT_0)`, `sdmmc_card_init()`. No VFS, no FAT, no `bsp_sdcard_mount()`. 20 or 40 MHz, 4-bit or 1-bit. A failed init lists every command sent and explains the failure (0x107 in particular). Read-only `sd layout` decodes MBR/GPT, exFAT and FAT boot sectors. |
| RAM disk | `main/sd_card.c` | `ram on [mb]`: up to 24 MB of PSRAM presented through the same `sdmmc_card_t` interface, so USB can be tested without a card. Off by default. |
| USB drive | `main/usb_drive.c` | esp_tinyusb `==3.0.1` mass storage on `TINYUSB_PORT_HIGH_SPEED_0`. Starts only with `usb start`. Safety settings of technical approach 3.6 asserted at boot and again at every `usb start` (see "Safety settings"). Bus events, SCSI command counters, sense data, soft disconnect/connect, a "medium not present" / "medium may have changed" test hook, three USB identities. |
| Trace wrapper | `main/sd_trace.c` | Replaces `card->host.do_transaction`. For every card command: opcode, block address, block count, start time, duration, result, which task sent it. Keeps a 65,536-entry ring in PSRAM, counters, latency maxima, a histogram of gaps between host writes, the time of the last host write (idle timer), and the **write gate**: a write, erase or lock command reaches the card only from the USB storage task or from the one task holding the "device exclusive" grant (the scratch-card write test). Anything else is refused before it reaches the bus. |
| Card tests | `main/sd_test.c` | Sequential read, pattern verify, and the destructive write-verify (needs the word `ERASE-THIS-CARD`, refuses while USB is started). The write-verify test is the only code in the firmware that writes to the card. |
| Wi-Fi | `main/wifi_link.c` | Adapted from `src/bedside_clock/main/wifi_mgr.c` (recursive lock around every esp_hosted RPC). Credentials in NVS namespace `s1spike`, never in a file. `wifi up` brings up the C6 link alone, so SD and Wi-Fi can be started in either order. |
| Throughput | `main/net_test.c` | TCP to [`../tools/net_peer.py`](../tools/net_peer.py) on a PC, either direction, in the background, so card traffic can run at the same time. |
| Journal | `main/evt.c`, `main/diag.c` | Event ring (USB, SCSI, sense, Wi-Fi, operator marks), heap and task statistics, and a boot journal that survives a restart and names the task that called `esp_restart()` (an esp_hosted transport failure restarts the chip from an esp_hosted task). |
| Console | `main/console_io.c` | Commands are accepted on **both** serial ports: the CH340 UART (socket USB1, 115200 baud) and the USB-Serial/JTAG port (COM4 on Kent's PC). Output goes to both. |

Components: esp_tinyusb 3.0.1 (registry, TinyUSB 0.21.0 inside), esp_hosted 2.12.12 from
`src/bedside_clock/components/espressif__esp_hosted` (by path, with that tree's
`hosted_malloc_align` patch; matches the C6 firmware), esp_wifi_remote 1.6.5. No BSP: nothing on the
board needs it except the LDO, which is driven directly. `src/bedside_clock/main/usb_audio.c` is
not used (it claims the high-speed controller as a USB host).

## Build, flash, restore

From PowerShell (each block is one fresh shell):

```powershell
& $env:USERPROFILE\esp\esp-idf\export.ps1
cd U:\Dev\ESP32-P4\ESP32-P4-Function-EV-Board\src\blink_controller\spikes\s1_usb_sd
idf.py set-target esp32p4          # first time only; creates sdkconfig from sdkconfig.defaults
idf.py build
idf.py -p COM4 flash               # COM4 = the board's USB-Serial/JTAG port on Kent's PC
```

After editing `sdkconfig.defaults`, delete `sdkconfig` (it is generated) before building again.
The two fallback builds have their own build directories; the overlay files show the commands:
`sdkconfig.syncio.defaults` (S1 fallback "async I/O off") and `sdkconfig.usbdebug.defaults`
(TinyUSB's own protocol log for S2).

`flash` writes the bootloader, the partition table and the app. It does not erase NVS: the
partition table is bedside_clock's, bedside_clock's settings stay where they are, and this firmware
keeps its own settings in the NVS namespace `s1spike`. **Never run `idf.py erase-flash`.**

**Back to the previous firmware** (the full 16 MB image taken on 2026-11-21 before the first
spike flash; [`backup/README.md`](backup/README.md)), from the repository root with the ESP-IDF
environment loaded:

```
python -m esptool --chip esp32p4 -p COM4 -b 921600 write_flash 0 src/blink_controller/spikes/s1_usb_sd/backup/flash_dump_10in_before_s1.bin
```

## The console

Either port works; use whichever cable is free:

- **USB-Serial/JTAG** (no driver; "USB Serial Device", `VID_303A&PID_1001`, COM4 on Kent's PC).
- **CH340** on socket USB1 (needs the WCH driver; 115200 baud).

Recommended: log everything to a file with PC timestamps, which `../tools/trace_analyze.py` reads:

```powershell
python ..\tools\console_log.py COM4 --log s1_2026-11-22.txt
```

Type commands and press Enter; `!quit` ends. `--reset` restarts the board first so the log
starts with the boot. `idf.py -p COM4 monitor` also works, but it **restarts the board when it
opens the port**; during S2 that drops the USB drive, so prefer `console_log.py` (which does not
reset unless asked) or `idf.py monitor --no-reset`.

All output also goes through the UART at 115200 baud, which limits it to about 11 KB/s even when
you read it on COM4. A full trace ring (65,536 records) takes about 6 minutes to print; use
`trace csv 5000` or `trace live on` instead of `trace csv all` when you can.

Line editing: Backspace, Ctrl+U (clear the line), Ctrl+C (drop the line). Arguments with spaces
go in double quotes.

### Commands

| Command | What it does |
|---|---|
| `status` | One-screen summary: backing store, USB, Wi-Fi, card counters, jobs, free internal RAM |
| `sd init [khz] [width] [phase] [nopull]` | Bring the card up. `khz` 400..40000 (`20`/`40` also accepted as MHz), `width` 4 or 1, `phase` 0..3 input delay phase, `nopull` = internal pull-ups off. Default `20000 4` |
| `sd deinit` | Release slot 0 and switch the card supply off (the C6's slot 1 stays up) |
| `sd power on` / `sd power off` | LDO channel 4 only, to measure the supply at the socket |
| `sd info` | Card identity (CID, CSD, SCR, OCR), bus speed and width in use |
| `sd layout` | Read-only: partition scheme, filesystem, cluster size, volume serial; prints an `L,` line for the analyser |
| `sd read <lba> [count]` | Hex dump of up to 8 sectors |
| `sd readtest <mb> [start_mb] [chunk_kb]` | Sequential read, counts errors and MB/s (changes nothing) |
| `sd verifytest <mb> [start_mb] [chunk_kb]` | Read and compare with the pattern an earlier write test left (changes nothing) |
| `sd writetest ERASE-THIS-CARD <mb> [start_mb] [chunk_kb]` | **Destroys the data in that range.** Write a pattern, read it back, compare. 8 s countdown; refused while USB is started. Chunk default 8 KB (the USB path's size) |
| `sd stop` | Stop a running card test |
| `ram on [mb]` / `ram off` | PSRAM RAM disk as the backing store (1..24 MB, default 16), zeroed, unformatted |
| `usb start` | Expose the backing store (card or RAM disk) on the high-speed port |
| `usb stop` | Soft-disconnect, then remove the USB stack. If it reports "not clean", reboot |
| `usb status` | Configured or not, bus speed, attach/detach/suspend counts, enumeration time, first host read/write after attach, storage owner, tripwire, write gate |
| `usb disconnect` / `usb connect` | `tud_disconnect()` / `tud_connect()` |
| `usb cycle <s>` | Disconnect, wait `s` seconds, connect, report how long the host took to configure the drive again |
| `usb medium off` | Answer "not ready, medium not present" (card untouched) |
| `usb medium on [ua]` | Medium back; with `ua`, one "not ready to ready change, medium may have changed" unit attention first |
| `usb id default\|sandisk\|stock` | Identity for the next `usb start` (stored in NVS). `default`: Espressif VID 303A, self-powered, INQUIRY "ESP32-P4 USB SD Drive", serial = chip MAC. `sandisk`: 0781:5571 "SanDisk Cruzer Fit", bus-powered 200 mA. `stock`: esp_tinyusb's own defaults |
| `usb debug on\|off` | esp_tinyusb's DEBUG log (one line per storage request) and every TEST UNIT READY in the journal. Slows the USB path down: for enumeration and short captures only |
| `usb scsi` | SCSI command counts since boot; marks commands esp_tinyusb does not support |
| `trace dump [n]` | Newest `n` card commands, readable (default 40) |
| `trace csv [n\|all]` | Event journal, then card commands as CSV (`E,` and `T,` lines) for `trace_analyze.py` |
| `trace live on\|off` | Print each new trace record and event as it happens |
| `trace all on\|off` | Also record status polls and other non-data commands |
| `trace clear` | Empty the ring |
| `stats [reset]` | Card counters, MB/s inside transactions, I/O errors by kind, write-gate counters, host write idle time, histogram of gaps between host writes |
| `gate` | Write gate: which tasks may write, refusals |
| `events [n]` / `mark <text>` | Show the event journal / put a note into it (use marks to tie bench actions to the trace) |
| `wifi set "<ssid>" ["<password>"]` | Store credentials in NVS |
| `wifi up [hold]` | Start the C6 link only (`esp_wifi_init` + start, no association). `hold` keeps card commands off the shared SDMMC controller meanwhile |
| `wifi join` / `leave` / `status` / `scan` / `forget` | Associate with the stored network (brings the link up if needed), and so on |
| `net tx <pc-ip> [port] [s]` / `net rx ...` / `net stop` | TCP throughput to `net_peer.py`: device sends / device receives. Default port 5201, 30 s |
| `heap`, `tasks` | Free memory per kind; tasks with priority, core, stack head-room, CPU share |
| `boot` | Reset reason, how long the previous run lasted, which task restarted the chip, unexpected restarts since power-on |
| `autorun set "<cmd>; <cmd>; ..."` / `autorun clear` | Commands to run at every boot (stored in NVS, empty by default, skipped after a crash, never the write test). The only way USB starts without being typed at that moment |
| `wait <ms>` | Pause, for autorun lists (`sd init; wait 3000; usb start`) |
| `reboot` | Restart (journalled as an ordered restart) |

### Safety settings

Printed at every boot; any FAIL stops the firmware. The same check runs on the real structures
at every `usb start`, and after the storage is created the firmware reads its mount point back
from esp_tinyusb.

```
USB drive safety settings (technical approach 3.6), esp_tinyusb 3.0.1 with TinyUSB 0.21.0:
  PASS  st->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB
  PASS  st->fat_fs.do_not_format == true
  PASS  st->fat_fs.config.format_if_mount_failed == false
  PASS  drv->user_flags.auto_mount_off == 1
  PASS  CONFIG_TINYUSB_MSC_BUFSIZE == 8192
  PASS  CONFIG_TINYUSB_MSC_ASYNC_IO == 1
  PASS  tusb->port == TINYUSB_PORT_HIGH_SPEED_0
```

The MSC driver is installed explicitly with `auto_mount_off = 1` **before** the storage is
created: `tinyusb_msc_new_storage_sdmmc()` would otherwise install it itself with
`auto_mount_off = 0`. esp_tinyusb's storage event callback is a tripwire: with the application
mount disabled it can never run, and if it does, `usb status` says `TRIPWIRE`.

What esp_tinyusb 3.0.1 does that the design documents do not mention: with async I/O on, a
WRITE(10) chunk of up to 8 KB is copied and **acknowledged to the host before it is on the card**
("write-behind"); a failed card write is reported on the host's next command (sense "medium
error, write error"). All card reads and writes run in the task `msc_async_io`, which is the one
the write gate lets through.

## Before you start

Parts (technical approach 2.2): a USB-A plug to USB-C plug cable with the 5 V conductor open (or
a data-only inline adapter), a **scratch** microSD card for the destructive tests (anything from
16 GB; its contents will be lost), the 64 GB high-endurance card for S2, a multimeter, and a
second USB cable to the PC.

Power rules that apply to every step:

- All three USB-C sockets share one 5 V net with no switch or diode.
- Two cables from the **same PC** into two sockets is acceptable for these tests.
- **Never** connect the Sync Module (or anything with its own supply) to the board with a
  standard cable. Only the power-open cable goes to the Sync Module.

## S1 procedure

Write every reading into the report. Each step says what to record.

### S1-0. Flash and first contact

1. Build and flash as above. Open the console with `console_log.py --reset`.
2. Check the boot log: `PASS` x7 under "USB drive safety settings", `SDMMC host at app start:
   initialised, 1 slot(s)` (esp_hosted claims slot 1 at start-up), `Ready at ... ms`, a prompt
   `s1> `, no `E (` lines. Benign: `W spi_flash: Detected boya flash chip`, and
   `Found core dump 31140 bytes in flash` (an old dump left by bedside_clock; this firmware
   neither reads nor erases it). `sd init`/`sd power on` later print the expected
   `W ldo: The voltage value 0 is out of the recommended range`.
3. `status`, `heap`, `tasks`, `boot`.

Record: firmware compile time (first banner line), free internal RAM, any warnings.

### S1-1. Which socket is which, and which enumerates at high speed

The design (2.1) expects USB1 = CH340, USB2 = "Full Speed USB" = USB-Serial/JTAG, USB3 =
"High speed USB". The board's bring-up notes say COM4 (USB-Serial/JTAG) was USB3. This step
settles it. Uses the RAM disk, so no card is needed.

**Result, 2026-11-21:** the labels are swapped. "Full Speed USB" is the high-speed port (drive
enumerated at HIGH); "High speed USB" is USB-Serial/JTAG (COM4); "USB-TTL" is the CH340. The Sync
Module goes in **"Full Speed USB"**. Details: `docs/spike_s1_s2_results_v01.md`.

1. Note which socket the console cable is in now (the one that gives COM4).
2. Console: `ram on 16`, then `usb start`, then `usb status` (expect "no host has configured the
   drive yet").
3. Plug the second cable from the PC into each of the other two sockets in turn. For each:
   - Windows: does a new disk appear ("ESP32-P4 USB SD Drive", unformatted; Windows offers to
     format it: you may, it is the RAM disk), a COM port, or nothing?
     `Get-PnpDevice -PresentOnly | Where-Object InstanceId -match 'VID_303A|VID_1A86|USBSTOR'`
   - Console: `usb status`. The line `bus now : configured=yes ... speed=HIGH (480 Mbit/s)` is
     what you want. `events 10` shows the `ATTACHED` event with the speed and the enumeration
     time.
4. For speed on the PC side, USB Device Tree Viewer (UsbTreeView) shows "Speed: High".
5. `usb stop`, `ram off`.

One-cable alternative: `autorun set "ram on 16; usb start"`, `reboot`, then move the single cable
from socket to socket; the drive appears only on the high-speed socket. `autorun clear` afterwards.

Record: for each socket (USB1, USB2, USB3 by silk-screen or schematic name and by position):
what Windows shows, the speed `usb status` reports, the enumeration time from `events`.
**Pass: one socket gives the drive at HIGH speed.** If the drive only enumerates at FULL speed:
try another cable and a port directly on the PC (no hub), then write it down; it is a finding.

### S1-2. The power-open cable

1. Multimeter, cable unplugged: continuity USB-A pin 1 (VBUS) to USB-C VBUS: must be **open**.
   GND, D+, D- each continuous end to end. Record the readings.
2. Power the board from the console cable. Connect the power-open cable from a PC USB-A port to
   the high-speed socket found in S1-1.
3. `ram on 16`, `usb start`, `usb status`: the drive must enumerate at HIGH speed with no 5 V on
   the cable (the high-speed port does not sense VBUS; attach is inferred from bus events).
4. `usb stop`, `ram off`.

Record: readings, enumeration speed and time through the power-open cable.

### S1-3. SD card bring-up at 20 MHz (scratch card)

1. Insert the scratch card. Console: `sd init`. Expected: `SD card ready in ... ms` and the card
   identity.
2. `sd info`, `sd layout`, `sd read 0`.
3. `sd readtest 1024` (1 GB sequential read; read-only).
4. `stats`.

If init fails with 0x107, follow the steps the firmware prints: check the card is latched; with
the supply left on, measure between the socket's VDD contact and GND (3.3 V expected); then
`sd deinit` and `sd init 20000 1` (1-bit); `sd init 20000 4 0 nopull`; another card. Copy the
printed command list into the report.

Record: init time, card CID/CSD lines, `L,` layout line, read MB/s, I/O error counts.

### S1-4. 40 MHz

1. `sd deinit`, `sd init 40000`, `sd info` (check "in use: 40000 kHz").
2. `sd readtest 1024`, then `stats`: CRC errors must be 0.
3. If CRC errors appear: `sd deinit`, `sd init 40000 4 1` (delay phase 1), and 2, 3; note which
   phase is clean, if any.

Record: errors per phase; MB/s. **Pass for 40 MHz: zero CRC errors over 1 GB.** Otherwise the
fallback is "SD at 20 MHz".

### S1-5. 10 GB raw write-verify on the scratch card (card and controller)

1. `usb stop` if USB is started (the test refuses otherwise).
2. `sd init 20000` (or `40000` if S1-4 passed and you want to test that speed too).
3. `sd writetest ERASE-THIS-CARD 10240` (10 GB from sector 0, 8 KB per command). There is an 8 s
   countdown; `sd stop` cancels. Progress every 5 s.
4. At the end: `RESULT: PASS` or `FAIL`, MB/s for write and verify, `stats`.

This overwrites the start of the card including its partition table: the card needs formatting
before S1-6.

Record: write MB/s, verify MB/s, errors, bad sectors, maximum write latency from `stats`.

### S1-6. 10 GB write-verify through USB (the async I/O decision)

This is the test the design means by "S1 integrity test": data goes PC -> USB high speed ->
esp_tinyusb -> card and back.

1. `sd init`, `usb start`, PC on the high-speed socket. Windows offers to format the drive:
   format it **exFAT** (it is the scratch card).
2. `mark usb write-verify start`
3. PC: `python ..\tools\usb_write_verify.py write E:\ --mb 10240` (your drive letter).
4. When it finishes: eject the drive in Windows ("Safely Remove"). Then on the console:
   `events 20` (look for `START STOP UNIT ... = EJECT`), `usb status` (`TRIPWIRE` must not
   appear; storage owner must still be USB). This is also the **Windows eject** measurement:
   note whether Windows brings the drive back by itself (expected: no).
5. `usb cycle 5` (prints how long Windows took to configure the drive again), wait for the
   drive letter.
6. PC: `python ..\tools\usb_write_verify.py verify E:\`
7. Console: `stats`, `gate`, `trace csv 2000` (optional, for the gap histogram).
8. PC: `python ..\tools\usb_write_verify.py clean E:\`

Record: write MB/s, verify MB/s, `VERIFY PASS/FAIL`, bad sectors, card I/O errors from `stats`,
what eject did. **Pass: zero verify errors.**

If it fails, in this order (design 7.1 fallbacks):
1. Async I/O off: build and flash the `sdkconfig.syncio.defaults` variant (commands in that
   file), repeat S1-6. The boot self-check then prints `NOTE CONFIG_TINYUSB_MSC_ASYNC_IO = n`.
2. SD at 20 MHz if you were at 40.
3. esp_tinyusb 2.4.0: **not prepared**. Its storage API differs from 3.x; `main/usb_drive.c`
   would need porting before `main/idf_component.yml` can be switched to `==2.4.0`.
4. Card in SPI mode: **not implemented** in this firmware (it frees the shared SDMMC controller;
   technical approach 2.4).

### S1-7. Soft disconnect and reconnect

PC on the high-speed socket, drive mounted.

1. `usb cycle 10` three times. Each prints `host re-attached N ms after tud_connect()` or
   `NO re-attach within 60 s`.
2. `usb disconnect`, wait, `usb connect` by hand once, watching Windows.

Record: the three re-attach times; whether Windows showed the drive again without help.

### S1-8. Wi-Fi throughput, alone and against card traffic, in both init orders

PC: `python ..\tools\net_peer.py` (allow it through the Windows firewall, private network). It
prints the PC's address. Store the Wi-Fi credentials once: `wifi set "<ssid>" "<password>"`.

**Order A, SD first:**
1. `reboot`; `sd init`; `wifi join` (record `coprocessor link up in ... ms`).
2. Baseline: `net tx <pc-ip> 5201 30`, then `net rx <pc-ip> 5201 30`.
3. Card load + Wi-Fi: `sd readtest 4096` and immediately `net tx <pc-ip> 5201 30`. Record both
   rates. Then with writes on the scratch card: `sd writetest ERASE-THIS-CARD 2048` (after its
   countdown) together with `net tx <pc-ip> 5201 30`.
4. USB load + Wi-Fi: `usb start`, copy a large file to the drive from the PC, and during the copy
   `net tx <pc-ip> 5201 30`. `usb stop` after.

**Order B, Wi-Fi first:**
1. `reboot`; `wifi join`; then `sd init`.
2. Repeat 2-4.

**Variant:** `reboot`; `sd init`; `wifi up hold` (card commands held while the C6 link starts);
`wifi join`; one `net tx`.

After each order: `wifi status` (transport failures must be 0), `boot` (no unexpected restart),
`stats` (no I/O errors).

Record: a table of Mbit/s (TX and RX) and card MB/s for: alone, with card reads, with card
writes, with USB writes; for both orders. Any `TRANSPORT FAILURE`, any restart.

### S1-9. One hour of mixed load

1. `reboot`; `sd init`; `wifi join`; `usb start`; PC on the high-speed socket.
2. `net tx <pc-ip> 5201 3600` (one hour).
3. PC, during that hour, in a loop: `usb_write_verify.py write E:\ --mb 2048`, eject, `usb cycle 5`,
   `verify`, `clean`.
4. At the end: `boot`, `wifi status`, `stats`, `usb status`, `events 50`, `heap`, `tasks`.

**Pass: no esp_hosted errors** (`esp_hosted transport failures 0`, `unexpected restarts since
power-on: 0`, no `TRANSPORT FAILURE` event), every verify PASS, card I/O errors 0.

If esp_hosted fails: the default `CONFIG_ESP_HOSTED_TRANSPORT_RESTART_ON_FAILURE=y` restarts the
whole chip; `boot` afterwards names the esp_hosted task that did it. That restart is the finding.

### S1 verdict

| Criterion (design 7.1) | Where it comes from |
|---|---|
| High-speed socket found | S1-1 |
| Zero verify errors | S1-5 and S1-6 |
| No esp_hosted errors in 1 h mixed load | S1-9 |

Fallbacks used, in the design's order: async I/O off; esp_tinyusb 2.4.0; SD at 20 MHz; card in
SPI mode.

## Analysing a capture

```powershell
python ..\tools\trace_analyze.py s1_2026-11-22.txt --gap 5 --bursts-csv bursts.csv
```

It reads the `T,` (card command), `E,` (event) and `L,` (layout) lines anywhere in a console
capture, splits the capture at each boot, removes repeated records, and reports totals and
latency percentiles, write bursts (one per clip, with the time from the last data write to the
last metadata write), gaps between host writes, idle reads, what the host did after each attach,
and the event timeline. `--detail N` lists the runs of one burst.

## Files

| File | Purpose |
|---|---|
| `CMakeLists.txt` | Project; Windows long-path guard as in bedside_clock |
| `sdkconfig.defaults` | P4 rev v1.x, flash, PSRAM, console, esp_hosted (20 MHz SDIO), TinyUSB MSC with the mandatory values, esp_hosted CLI off |
| `sdkconfig.syncio.defaults`, `sdkconfig.usbdebug.defaults` | Overlays: S1 fallback "async I/O off"; TinyUSB protocol log for S2 |
| `partitions.csv` | Same layout as bedside_clock's, so flashing back and forth moves nothing |
| `main/idf_component.yml`, `dependencies.lock` | esp_tinyusb `==3.0.1`; esp_hosted by path from bedside_clock; esp_wifi_remote |
| `main/Kconfig.projbuild` | `CONFIG_S1_ALLOW_SYNC_MSC_IO`, set only by the syncio overlay |
| `backup/` | The pre-spike flash image (gitignored) and how to restore it |

## Recording sheet

Copy this section into a new file under `src/blink_controller/docs/` (for example
`spike_s1_s2_results_v01.md`) and fill it in. Keep the console captures next to it and name them
in each section.

### Set-up

| Item | Value |
|---|---|
| Firmware | s1_usb_sd, compiled `<banner line>`, variant: standard / syncio / usbdebug |
| Board | JC8012P4A1C, MAC e8:f6:0a:e6:f4:3c, rev v1.3, panel label |
| C6 firmware | esp_hosted `<from "wifi status">` |
| Scratch card | make, model, size, speed class |
| S2 card | make, model, size (64 GB high-endurance per design) |
| SM2 cable | type, length, how the 5 V conductor is opened |
| PC | OS, USB port used (front, rear, hub?) |
| Console | port and socket used |

### S1-1 Sockets

| Socket (schematic name / position) | Windows shows | `usb status` speed | Enumeration ms |
|---|---|---|---|
| USB1 | | | |
| USB2 | | | |
| USB3 | | | |

High-speed socket: ______. COM4 (USB-Serial/JTAG) is socket ______. Pass: yes / no.

### S1-2 Power-open cable

| Check | Reading |
|---|---|
| VBUS A to C (must be open) | |
| GND, D+, D- continuity | |
| Enumeration through it (speed, ms) | |

### S1-3 / S1-4 SD bring-up

| Setting | Init result, ms | `in use` kHz / width | Readtest 1 GB MB/s | CRC / timeout / other errors |
|---|---|---|---|---|
| 20 MHz 4-bit | | | | |
| 40 MHz 4-bit phase 0 | | | | |
| 40 MHz phase 1..3 (if needed) | | | | |
| 1-bit (if needed) | | | | |

Card identity (`sd info`) and layout (`L,` line): paste. If 0x107: LDO voltage at the socket
______ V; what fixed it ______.

### S1-5 Raw 10 GB write-verify (scratch card)

| Speed | Write MB/s | Verify MB/s | Write errors | Read errors | Bad sectors | Max write latency us |
|---|---|---|---|---|---|---|
| 20 MHz | | | | | | |
| 40 MHz (optional) | | | | | | |

### S1-6 10 GB write-verify through USB

| Build | Write MB/s (PC) | Verify MB/s (PC) | Result | Bad sectors | Card I/O errors |
|---|---|---|---|---|---|
| async I/O (standard) | | | | | |
| sync I/O (fallback, if needed) | | | | | |

Windows eject: SCSI seen ______; tripwire 0: yes / no; drive came back by itself: yes / no.

### S1-7 Soft disconnect / reconnect

| Try | `usb cycle 10` re-attach ms | Windows behaviour |
|---|---|---|
| 1 | | |
| 2 | | |
| 3 | | |

### S1-8 Wi-Fi (Mbit/s) and card (MB/s)

C6 link-up time: order A ______ ms, order B ______ ms, with `hold` ______ ms.

| Load | Order A TX | Order A RX | Order B TX | Order B RX | Card MB/s meanwhile |
|---|---|---|---|---|---|
| Wi-Fi alone | | | | | - |
| + card reads | | | | | |
| + card writes | | | | | |
| + USB writes from the PC | | | | | |

esp_hosted transport failures ______; unexpected restarts ______.

### S1-9 One hour mixed load

| Item | Value |
|---|---|
| Duration; `net tx` average and slowest 5 s (Mbit/s) | |
| Write-verify cycles, all PASS? | |
| esp_hosted transport failures / unexpected restarts | |
| Card I/O errors; minimum free internal RAM | |

### S1 verdict

| Criterion | Result |
|---|---|
| High-speed socket found | |
| Zero verify errors | |
| No esp_hosted errors in 1 h mixed load | |

Fallbacks used ______. Anything unexpected ______.

### S2-1 Enumeration

| Item | Value |
|---|---|
| Identity (`usb id`), speed, enumeration ms | |
| SCSI commands seen (`usb scsi`), unsupported ones | |
| TEST UNIT READY interval min / max ms | |
| PREVENT ALLOW MEDIUM REMOVAL seen? value | |
| What the Blink app showed | |

### S2-2 What the app formats

| Item | Value |
|---|---|
| `L,` line after the format | |
| Partition scheme, first partition start sector | |
| Filesystem, cluster size, volume serial | |
| Skeleton folders (seen later on a PC) | |
| Writes during the format (count, MB, duration) | |

### S2-3 Clips

| Clip (mark) | Writes | MB | Runs | Last data -> final metadata s |
|---|---|---|---|---|
| | | | | |

Longest gap inside a burst ______ s. `.tmp` then rename confirmed: yes / no, how ______.

### S2-4 Idle behaviour

| Item | Value |
|---|---|
| Reads while write-idle, per minute; most-read addresses and region | |
| Clip read-back from the app: what was read | |

### S2-5 Reactions

| Test | Re-attach ms | App status | Recording resumed within 60 s, no user action? |
|---|---|---|---|
| `usb cycle 10` | | | |
| 3 s reboot (autorun) | | | |
| `usb medium off` ___ s, `on` | | | |
| `usb medium off`, `on ua` | | | |
| App "Safely Eject", then ______ | | | |

### S2-6 24 hour run

| Item | Value |
|---|---|
| Duration, clips recorded, clips valid (`ffprobe`) | |
| Codec, profile, resolution, frame rate, audio | |
| Card I/O errors, unexpected restarts | |

### S2 verdict

| Criterion | Result |
|---|---|
| The SM2 formats and records | |
| 24 h with 20+ clips, all valid on a PC | |
| Recording resumes within 60 s of a soft disconnect with no user action | |

Fallbacks tried (descriptor changes, SanDisk identity, full speed, media-changed signal) ______.
