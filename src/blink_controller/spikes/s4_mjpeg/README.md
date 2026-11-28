# Spike S4: JPEG into the rotated panel

Throwaway firmware for the Guition JC8012P4A1C 10.1" (ESP32-P4 rev v1.3 + ESP32-C6) and a PC-side
sender. It answers one question from
[technical_approach_v01.md](../../docs/technical_approach_v01.md) section 7.1: can the hardware JPEG
decoder write live video straight into a reserved band of the panel's frame buffer, at a usable
rate, next to a running LVGL control strip, without hangs?

**Status (2026-11-21): compiled, never run.** The firmware builds with ESP-IDF 5.5.5 with no errors
and no warnings in its own files (`s4_mjpeg.bin` 1,726,528 bytes, 41 % of the 4 MB app partition);
the `noppa` variant builds too. It has not been flashed: the board on the bench was in use by
another spike. The sender and its loopback checker were run against each other on the PC (results
in section 12). Everything below about what the board does is what the code is meant to do.
Section 9 lists what is most likely to need fixing on the first run.

## 1. What is here

| Path | What |
|---|---|
| `main/board_display.c` | Panel, LVGL and touch start-up with bedside_clock's values; frame-buffer access |
| `main/video_sink.c` | Hardware JPEG decode into the band; the fallbacks (blit, flip); the optional 2D-DMA arbiter |
| `main/stream_client.c` | Video WebSocket, 16-byte frame header, contract checks, credit rule, acknowledgements; the video task |
| `main/stats.c` | Decode time, rate, 95th-percentile interval, drops, timeouts, memory minimums, CPU per task |
| `main/ui_strip.c` | The 160 px LVGL strip: animation, buttons, on-screen numbers |
| `main/net_wifi.c`, `main/settings.c`, `main/console.c`, `main/app_main.c` | Wi-Fi through the C6, NVS settings, serial console, session state machine |
| `main/test_card_800x1120.jpg` | One frame of the sender's test card, built into the firmware for the `card` command |
| `sdkconfig.defaults` | bedside_clock's configuration with the 10.1" overlay folded in, minus camera, speech and USB host |
| `sdkconfig.noppa.defaults` | Variant: LVGL rotates on the CPU instead of with the PPA |
| `../tools/send_mjpeg.py` | PC sender: WebSocket server, test card or any video file through ffmpeg |
| `../tools/recv_check.py` | PC stand-in for the display: validates what the sender produces |
| Section 14 of this file | The record sheet: copy it to `docs/s4_report_<date>.md` and fill in |

Components come by path from `src/bedside_clock/components/` (the BSP fork, the patched
`esp_lvgl_port`, `esp_codec_dev`, `esp_hosted` 2.12.12), as `src/tool_c6_ota` does. Nothing is copied.
The GPL touch driver is pulled from the registry by the BSP's own manifest into
`managed_components/` (gitignored), so a binary built here is source-only like the 10.1" build of
bedside_clock.

## 2. How it works

```
landscape screen 1280 x 800                    panel 800 x 1280 (native portrait)
+-------------------------------+-------+      rows    0..159   control strip (LVGL)
|                               | strip |      rows  160..1279  video band (decoder)
|   video area 1120 x 800       | 160   |
|   (decoder writes here)       | LVGL  |      byte offset of the band: 160 x 800 x 2 = 256,000
+-------------------------------+-------+      size of the band:       1120 x 800 x 2 = 1,792,000
```

- LVGL runs rotated 90 degrees, as in bedside_clock. In that rotation landscape pixel (x, y) is panel
  pixel (y, 1279 - x), so the strip on the right is panel rows 0-159 and the video area is rows
  160-1279: one contiguous block of memory.
- The sender turns each picture 90 degrees counter-clockwise and sends it as an 800 x 1120 baseline
  4:2:0 JPEG. The video task hands the decoder a pointer to row 160 of the displayed frame buffer.
  No copy, no PPA, no LVGL image widget, no `draw_bitmap`.
- While a stream runs, everything LVGL draws is a child of the strip. The spinner and the moving
  block in the strip never stop: they keep the LVGL port's PPA rotation and the panel's 2D-DMA copy
  busy next to the decoder, which is the contention this spike is meant to soak.
- Protocol: one WebSocket to `ws://<pc>:8765/api/v1/live/s4/video` with `X-Api-Key` and
  `X-Device-Id`. Each frame is one binary message: `'B','J', ver u8, flags u8, seq u32, pts_ms u32,
  w u16, h u16` (little-endian) and the JPEG. The display answers `{"ack":seq,"dec_ms":n}` after the
  decode. The sender transmits only while fewer than two frames are unacknowledged and otherwise
  replaces the waiting frame with the newest, so the display needs exactly two 256 KB receive
  buffers.
- Tasks follow the resource plan (3.11): LVGL on core 1 priority 4 with a 12288-byte internal
  stack, `live_video` on core 1 priority 6 with a 6144-byte PSRAM stack, the WebSocket client
  `video_ws` on core 1 priority 6 with a 6144-byte internal stack.

Three places the decoder can write (console `sink ...`, default set in menuconfig):

| Sink | What | When to use |
|---|---|---|
| `inplace` | Into the displayed buffer (the design) | Default |
| `blit` | Into a PSRAM buffer, then `memcpy` into the displayed buffer | If in-place decode misbehaves; costs a 1.8 MB copy per frame |
| `flip` | Into the idle second buffer, then swap buffers; the strip is copied across at each swap | If tearing matters. **Experimental**: see section 8 |

One switch on top of `inplace` (console `vsync on|off`, off by default = the design as written):
start each decode right after the panel has finished a scan-out. The panel scans its 1280 rows top
to bottom in 16.1 ms of every 16.6 ms; the band starts at row 160, so a decode started at the end
of a scan-out begins about 2 ms ahead of the scan and, if it takes less than about 16 ms, stays
ahead: the whole new picture appears in the next scan-out and nothing tears. It costs up to one
refresh period (average about 8 ms) of extra delay, shown as `wait`. The end-of-scan-out signal is
the DPI driver's `on_frame_buf_complete` interrupt (section 10). If it works, the flip variant and
its LVGL-port patch are not needed.

## 3. Build and flash

```powershell
& $env:USERPROFILE\esp\esp-idf\export.ps1
cd U:\Dev\ESP32-P4\ESP32-P4-Function-EV-Board\src\blink_controller\spikes\s4_mjpeg
idf.py -B build set-target esp32p4   # first time only
idf.py -B build build
idf.py -B build -p COM4 flash monitor   # use the port the board shows up as
```

The top-level `CMakeLists.txt` carries bedside_clock's Windows long-path guard
(`CMAKE_OBJECT_PATH_MAX 512`); keep build folder names short (`build`, `build_noppa`).

ESP-IDF 5.5.5. After editing a `*.defaults` file delete `sdkconfig`. The partition table differs
from bedside_clock's, so the first flash must be a full `flash`, not `app-flash`; it leaves the
board without bedside_clock until that is flashed back.

Variant without the PPA (see section 7, "If something hangs"):

```powershell
idf.py -B build_noppa -D SDKCONFIG=sdkconfig.noppa -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.noppa.defaults" build
idf.py -B build_noppa -p COM4 flash monitor
```

Other build-time choices are under `idf.py menuconfig` -> "S4 MJPEG spike": default sink, arbiter on
at boot, vsync-aligned decode at boot, rotation 270, RGB/BGR order, decoder timeout, task pinning,
report periods.

## 4. First power-up

Serial is 115200 baud. The console reads **both** UART0 (the CH340 socket) and the chip's
USB-Serial/JTAG, so it does not matter which socket the cable is in. Typed characters are echoed,
including the Wi-Fi password: clear the terminal afterwards if that matters.

Work down this list; each step isolates one thing.

1. **Boot log.** Expect, in order: `S4 boot #1 ... reset reason: power-on`, the BSP's
   `Install JD9365 LCD control panel (V2 table, DPI 70 MHz)`, the touch firmware upload (about
   0.8 s), then

   ```
   board_display: panel 800x1280 RGB565, 2 frame buffer(s): fb0 0x4... fb1 0x4... (PSRAM), cache line 128 B, scan-out events on
   board_display: LVGL rotation 90: video band = panel rows 160..1279 (byte offset 256000, 1792000 bytes), strip = rows 0..159
   video_sink: fb0 band @0x... + 1792000 bytes: aligned; strip @0x... + 256000 bytes: aligned
   video_sink: decoder ready: RGB565 BGR order, timeout 100 ms, sink inplace, arbiter off, vsync off
   ```

   If a line says `NOT ALIGNED`, the design's alignment claim is wrong on this build; the firmware
   falls back to `blit` by itself. Write the addresses down. If it says `scan-out events OFF`,
   `vsync on` is unavailable and the flip sink waits a fixed 18 ms instead. The first `S4,` report
   line must show `hz=60.1` or close: that is the panel refreshing.
2. **Screen.** A dark video area with instructions and, on the right, a 160 px strip with a
   spinner, a moving block and five buttons. If the strip is on the wrong side or upside down,
   rebuild with "Landscape flipped" in menuconfig.
3. **`fill`** (no decoder, no network). Eight vertical bars across the video area, from the left:
   white, yellow, cyan, green, magenta, red, blue, black, inside a 2-pixel red frame that touches all
   four edges of the video area and does not reach into the strip. This proves the frame-buffer
   pointer, the band geometry and the RGB565 byte order. `stop` returns to the idle screen.
4. **`card`** (decoder, no network). The built-in test card must be upright: `TOP` at the top, the
   red `TL` square top left, green `TR` top right, blue `BL` bottom left, yellow `BR` bottom right.
   Colour bars left to right: white, yellow, cyan, green, magenta, red, blue, black. If the colours
   look like noise while the `fill` bars were right, set "Decoder element order RGB" in menuconfig
   (for RGB565 the driver's "element order" is a byte swap, not a red/blue swap). If red and blue
   are swapped in both `fill` and `card`, it is the panel's colour order, not the decoder's. If the
   picture is sheared or garbled, stop here and note what it looks like.
5. **`card 300`**. 300 decodes back to back; the log line gives decodes per second and the minimum,
   average and maximum decode time. This is the decoder's ceiling without a network. Then
   `stop`, `vsync on`, `card 300` again: now every decode waits for a scan-out, so expect at most
   60 per second, and the decode time must stay under 16 ms for the tear-free argument to hold.
   `vsync off` afterwards (the design's default for the runs below).
6. **Wi-Fi and the PC.**

   ```
   s4> wifi <ssid> <password>          (quote names with spaces: wifi "My Net" secret)
   s4> host 192.168.1.100:8765         (the address send_mjpeg.py prints at start)
   s4> status
   ```

   Both are stored in NVS and used again after a reboot. Nothing is written to a file.
7. **Stream.** On the PC, in `spikes/tools`:

   ```powershell
   uv run send_mjpeg.py
   ```

   Allow Python through the Windows firewall on the private network when asked. Then `start` on
   the console or the Start button. The test card appears with a running frame counter.

## 5. Console and buttons

| Command | Does |
|---|---|
| `status` | State, addresses, sink, frame-buffer addresses, memory |
| `wifi <ssid> [password]` | Store in NVS and connect |
| `host <pc-ip>[:port]` | Where `send_mjpeg.py` runs (port default 8765) |
| `key <value>` | Sent as `X-Api-Key` (default `s4-spike`; the sender only checks it with `--key`) |
| `start`, `stop` | Open or end the session; `stop` also leaves a test picture |
| `q <50\|55\|60\|65\|70>` | Ask the sender for this JPEG quality (takes effect at once) |
| `fps <10..25>` | Ask the sender for this rate |
| `sink <inplace\|blit\|flip>` | Where the decoder writes; only while stopped |
| `arb <on\|off>` | Serialise JPEG decode against LVGL's flush (section 7) |
| `vsync <on\|off>` | In-place sink: start each decode right after a panel scan-out (section 2); may be changed while streaming |
| `ps <on\|off>` | Wi-Fi modem power save; off at boot |
| `auto <on\|off>` | Start again 5 s after a session ends by itself. A bench aid for the soak test; the product must not do this (contract 4.4) |
| `card [count] [fps]` | Decode the built-in test card; `fps` 0 = back to back |
| `fill` | CPU-drawn colour bars in the video band |
| `stats` | Full report with the per-task CPU table |
| `reset` | Zero the counters (heap minimums are since boot) |
| `bright <0..100>`, `reboot` | Backlight; restart |

Buttons in the strip: Start/Stop, quality (50 -> 60 -> 70), rate (10 -> 15 -> 20 -> 25), which
numbers the strip shows (last period or totals; this also prints the full report on the serial
port), Reset.

## 6. What it prints

Every 5 s one line, easy to cut into a spreadsheet:

```
S4,t=125,state=STREAMING,sink=inplace,arb=0,vs=0,fps=14.9,p95=71,imax=96,dec=11.2/12.9/15.1,wait=0.0,show=11.4,kb=61.2,mbit=7.31,lag=3/14,nobuf=0,bad=0,err=0,tmo=0,notshown=0,gap=0,int=153412,int_min=141200,dma=96000,psram=21300000,psram_min=21100000,ui=41,hz=60.1,rssi=-52
```

(The numbers are an illustration of the format, not a measurement.)

| Field | Meaning |
|---|---|
| `arb`, `vs` | Arbiter and vsync alignment on (1) or off (0) during this period |
| `fps` | Frames put on the panel per second in this period |
| `p95`, `imax` | 95th percentile and maximum of the interval between shown frames, ms |
| `dec=a/b/c` | Time inside `jpeg_decoder_process()`: average / 95th percentile / maximum, ms |
| `wait` | Average wait for a scan-out before the decode (vsync on; flip sink), ms |
| `show` | Average from "frame handed to the sink" to "on its way out": scan-out wait, arbiter wait, decode, copy or flip, ms |
| `kb`, `mbit` | Average JPEG size and the stream's bit rate |
| `lag=a/b` | Delay above the best frame of the last minute, average / maximum, ms. It shows queueing and Wi-Fi stalls. It is not the absolute latency (the two clocks are not synchronised) |
| `nobuf` | Frames that arrived with both receive buffers busy: the sender broke the credit rule |
| `bad` | Frames refused before decoding (header or JPEG not as the contract says) |
| `err`, `tmo` | Decoder errors; decoder timeouts (each timeout re-creates the decoder) |
| `notshown` | Flip sink only: decoded but not swapped in because LVGL held its lock |
| `gap` | Holes in `seq`: frames the sender replaced before sending. Not a display fault; it means the display or the network was slower than the source |
| `int`, `int_min` | Internal RAM free now; minimum since boot, bytes |
| `dma` | Largest free DMA-capable internal block, bytes |
| `psram`, `psram_min` | PSRAM free now; minimum since boot |
| `ui` | Longest pause between two steps of the strip animation in this period, ms. About 35-45 is normal (LVGL refreshes every 33 ms) |
| `hz` | Panel scan-outs per second, from the DPI driver's end-of-frame interrupt. About 60.1 with the V2 timing; 0 means the DSI refresh has stopped (a frozen picture) |
| `rssi` | dBm |

Every 60 s, and on `stats`, the per-task table: percent of one core over the last period (two
cores = 200), priority and never-used stack bytes for each task. `IDLE0` and `IDLE1` are the spare
capacity of each core. `stats` also prints the totals since boot or the last `reset`, the decoder
and arbiter counters, the scan-out count and "scan-out waits timed out" (no end-of-frame interrupt
within 40 ms while waiting for one), and a "log watch" count of two messages that other components
only log:
`PPA rotation failed` (the patched LVGL port gave up on the PPA) and `previous draw operation is
not finished` (two panel draws collided).

Other lines worth searching the log for:

| Line | Meaning |
|---|---|
| `DECODER TIMEOUT #n` | The decoder did not finish in 100 ms. A hang by the S4 definition |
| `PPA: SRM rotate did not complete within 500 ms` | The PPA hang this board is known for; LVGL then rotates on the CPU until reboot |
| `UI STALLED` | No animation step for 3 s: the LVGL task is stuck. The task watchdog reboots the board after 60 s and leaves a core dump |
| `can't fetch data from external memory fast enough, underrun happens` | The DSI link starved; the picture may turn blue or shift |
| `S4 boot #2 ...` | The board restarted without a power cycle during the test |

The sender writes two files per session into `spikes/s4_mjpeg/logs/` (gitignored):

- `s4_frames_<time>.csv`: one row per frame in the order things finished: `seq, pts_ms, bytes,
  quality, status (ok / replaced / dev_drop / dev_err:... / unacked / unsent), t_send_ms,
  t_flushed_ms, t_ack_ms, rtt_ms, dec_ms, unacked_at_send`. Times are milliseconds since the session
  started on the PC clock.
- `s4_device_stats_<time>.jsonl`: the display's 5-second numbers as it reported them, so one folder
  holds both sides.

## 7. Bench procedure

Record the results in the sheet of section 14. Keep the serial log of every run (`idf.py monitor`
prints to the terminal; in PowerShell `idf.py -p COM4 monitor | Tee-Object s4_run1.log`).

**A. Decoder and panel alone.** Section 4 steps 3-5. Record the `card 300` line.

**B. Rate and quality matrix.** For each quality 50, 60, 70 and each rate 10, 15, 20, 25:
`reset`, run 2 minutes, `stats`. The sender can stay up; change with `q` and `fps` on the console
or the buttons. Record fps, p95, decode average and p95, KB per frame, `gap`, `ui`, `int_min`.
The test card is an easy picture (about 60 KB at quality 60). Repeat the quality-60 row with real
footage, which is what the pass criterion is about:

```powershell
uv run send_mjpeg.py --source C:\path\to\a_blink_clip.mp4
```

**C. Latency.** `uv run send_mjpeg.py --clock` opens a window with the PC's clock in milliseconds;
the same clock is burnt into every frame. Put the PC monitor next to the display and photograph
both in one shot with a short exposure (1/500 s or shorter; a phone in "pro" mode does it). Latency
= clock window minus the time shown on the display. Take ten photos and note minimum, median and
maximum. The PC monitor's own delay (one to two refresh periods) is inside the figure, so the true
value is slightly lower than what you read.

**D. Tearing.** `uv run send_mjpeg.py --pattern flash` alternates the whole picture between two
greys every frame; a torn frame shows as a vertical edge between the two greys. With the default
card, a torn frame shows as a step in the orange horizontal bar. Look for a minute at 15 fps, then
photograph. The panel scans the band (landscape right to left) in about 14 ms and the decoder
writes the same rows in the same direction in about the same time, so with `vsync off` expect at
most one edge per frame, drifting sideways. Then `vsync on` (no need to stop) and look again: the
edge should be gone as long as `dec` stays under about 16 ms. Then `sink blit` and `sink flip`
(stop first). Judge on real footage too: what matters is whether it is visible on a camera
picture, not on a test pattern.

**E. Soak, 2 hours.** Quality 60, 15 fps, real footage if possible, default sink (and `vsync on` if
run D showed that it removes tearing; note which), `auto on`, `reset`, start. Leave the strip
animating. At the end: `stats`. Pass needs zero in decoder timeouts, zero in the PPA log watch, no
`UI STALLED`, `hz` never 0, and still `S4 boot #1`. Note `int_min`.

**F. Touch while streaming.** Press the quality and rate buttons during a stream. They must react
and the video must not stop. Watch `ui` and `p95` in the next report line.

**G. Not covered here.** "Frame rate while a PC writes to the card over USB" needs the USB drive
of spike S1 in the same firmware. Redo run B's quality-60 row once S1 and S4 are merged.

**If something hangs** (decoder timeouts, PPA failures, a stalled UI), in this order:

1. `arb on` and repeat. The arbiter makes the JPEG decode and LVGL's flush take turns on the 2D-DMA
   engine. If the hang goes away, the cause is the overlap, and the product needs the same lock (a
   deviation from 3.8's "no lock").
2. The `noppa` build. If the hang goes away only there, the PPA is the cause on its own.
3. `sink blit`, to see whether the write into the displayed buffer matters.

## 8. Pass criteria and fallbacks (from the design)

| Criterion | Where to read it |
|---|---|
| At least 12 fps at quality 60 | `fps` in run B (real footage) |
| 95th-percentile frame interval under 150 ms | `p95` |
| Added latency under 250 ms | Run C |
| Zero hangs | Run E: `tmo`, log watch, `UI STALLED`, boot counter |
| At least 80 KB internal RAM free | `int_min` after run E |

Fallbacks, in the design's order, and what exists for each:

| Fallback | In this spike |
|---|---|
| Lower quality | `q 50` |
| The buffer-flip variant | `sink flip`, experimental: the design's version patches the LVGL port so strip updates reach both buffers; this one copies the 256 KB strip across under the LVGL lock at every swap and uses `esp_lcd_panel_draw_bitmap()` with a frame-buffer pointer to swap. It answers "does flipping remove the tearing"; its frame rate is a lower bound for the real thing. `vsync on` (not in the design) may make it unnecessary |
| Decode to a buffer and blit | `sink blit` |
| Stills only | Nothing to build: `fps 10` is the lowest rate the console takes; `uv run send_mjpeg.py --fps 1` on the sender shows a 1 fps slideshow |

## 9. What is most likely to need fixing on the first run

1. **Console input.** Typing is the only way in before Wi-Fi works. UART0 is read through its driver
   while the console's output still goes through the VFS, and the USB-Serial/JTAG receive FIFO is
   polled directly; neither has been tried on this board. If typing does nothing on one socket, use
   the other; if neither works, hard-code the credentials in a local, uncommitted change for the
   first run.
2. **Colour order or orientation.** BGR and rotation 90 are taken from the vendor demo and from
   reading the LVGL port; neither has been seen on this panel through this code. Both are one
   menuconfig switch.
3. **The strip after the callback swap.** `board_display.c` replaces the LVGL port's DPI callbacks
   with its own copy plus the frame counter. If the strip stops updating right after boot, or
   `hz` is 0, that swap is the first suspect (comment out `frame_events_install()`).
4. **The DSI link under in-place decode.** The decoder writes 1.8 MB into the buffer the panel is
   reading, 15 times a second, over the same PSRAM bus. Watch for the `underrun` line or a blue or
   shifted picture. `sink blit` changes the write pattern; a lower rate reduces the load.
5. **Decoder timeouts or PPA failures from the shared 2D-DMA engine.** See "If something hangs" and
   section 10: a decoder timeout can take an LVGL transfer down with it.
6. **Wi-Fi throughput.** 15 fps of 100 KB frames is 12 Mbit/s through the C6 at 20 MHz SDIO. If
   `gap` climbs while `dec` stays small, the network is the limit, not the decoder: try `q 50`.
7. **The flip sink.** The least certain code here; do not judge the design by it if it misbehaves.

## 10. What the sources showed

Read in ESP-IDF v5.5.5, esp_lcd_jd9365 1.0.4, the repo's patched esp_lvgl_port 2.9.0, LVGL 9.5.0 and
esp_websocket_client 1.8.0. Where this differs from the design documents it is marked.

- **Frame-buffer access.** `bsp_display_start_with_config()` does not return the panel handle, and
  the handle is the only public way to the buffers. The spike repeats the BSP's steps with public
  functions to keep it. *The product's `media_jpeg.c` needs the same, or a one-line accessor in the
  BSP fork.*
- **Rotation.** Confirmed by reading both paths of the port (PPA and CPU): rotation 90 puts
  landscape (x, y) at panel (y, 1279 - x). Strip = rows 0-159, band = rows 160-1279, picture turned
  90 degrees counter-clockwise, as 3.8 expects. Not yet seen on glass.
- **Alignment.** The decoder checks that both the address and the size it is given are multiples of
  the PSRAM cache line (128 bytes here) and then invalidates that range in the cache with asserts.
  256,000 and 1,792,000 are multiples of 128, and the frame buffer is cache-line aligned by its
  allocation flags, so 3.8's claim holds on paper; the firmware checks it at boot.
- **Output size.** The decoder writes the picture rounded up to whole 16 x 16 blocks. 800 x 1120 is
  exact. Any other height would overrun the band, so the display refuses frames that are not
  exactly 800 x 1120 4:2:0 before the decoder sees them.
- **The panel copy is 2D-DMA too.** *Not in the design.* The JD9365 driver enables `use_dma2d`, so
  every LVGL flush is an asynchronous 2D-DMA copy after the PPA rotation. Three users share that
  engine: PPA, panel copy, JPEG decoder. On this silicon only receive channel 0 can do the JPEG's
  colour conversion; the other two users take channel 1 first, so they normally run side by side.
- **Prior art on that overlap.** *Not in the design.* HomeTiles (`reference/hometiles`,
  `src/core/display/dma2d_arbiter.h`) reports lost PPA transactions on IDF 5.5 when a JPEG decode and
  a PPA operation overlap, and serialises them with a mutex. The same PPA symptom is this board's
  known hazard. The spike's `arb on` is that mutex, built from LVGL's flush events so the port is
  not touched.
- **Decoder timeout.** On a timeout `jpeg_decoder_process()` calls `dma2d_force_end()`. For a decode
  that has started and hung, that stops and frees its channels, and re-creating the decoder is safe.
  For a decode still *queued* (receive channel 0 busy with someone else for the whole 100 ms) it is
  not: the transaction element is reused, so `force_end` judges "in flight" by the channel the
  *previous* decode used, finds it busy, and stops the other client's transfer (the PPA rotation or
  LVGL's panel copy, whose completion interrupt then never arrives; LVGL then spins for ever, see
  below). Without that, the queue would keep an entry pointing into the returned function's stack.
  *3.8's "re-created on timeout" is safe only for the started case; the queued case cannot be fixed
  from outside the driver.* It needs channel 0 to be held by someone else for 100 ms, which does not
  happen in normal operation. The spike waits two timeout periods before deleting the decoder, and
  `arb on` removes the overlap altogether.
- **Panel scan-out events.** The DPI driver re-arms its DW-GDMA link list in the end-of-transfer
  interrupt and takes the buffer for the next scan-out from `cur_fb_index` there; that interrupt is
  exported as `on_frame_buf_complete`. The LVGL port registers only `on_color_trans_done` (tear
  avoidance off), and `esp_lcd_dpi_panel_register_event_callbacks()` replaces the whole set, so the
  spike registers both: an exact copy of the port's one-line "flush ready" callback and a frame
  counter. *Not in the design.* It gives a start-of-scan signal (vsync-aligned decode, exact flip
  settle) and the `hz` health figure. The product could use the same instead of the flip patch.
- **Element order.** For RGB565 output the decoder's `rgb_order` is a byte order (`BGR` = little
  endian, `RGB` = each pixel's two bytes swapped), not a red/blue swap. The frame buffer is
  little-endian RGB565; `BGR` is right, as in the vendor demo.
- **LVGL waits by spinning.** With one draw buffer LVGL 9.5 waits for each flush in
  `while (disp->flushing);`. A lost copy interrupt therefore freezes the LVGL task with its mutex
  held; nothing times out. The spike reports it (`UI STALLED`) and the task watchdog reboots.
- **Tearing.** With tear avoidance off the driver always displays buffer 0 and the second buffer
  is idle, as 3.8 says. The only public way to swap is `esp_lcd_panel_draw_bitmap()` with a pointer
  inside a frame buffer, which also fires the LVGL port's "flush ready" callback: the hazard 3.8
  describes, confirmed. The swap takes effect at the end of the current scan-out. Timing of the V2
  panel: 70 MHz pixel clock, 880 x 1324 total = 16.6 ms per refresh, of which 16.1 ms are active
  rows; the 1120-row band takes 14.1 ms to scan.
- **WebSocket client.** It holds its lock while a frame arrives, so an acknowledgement sent from
  another task waits for the next frame unless `CONFIG_ESP_WS_CLIENT_SEPARATE_TX_LOCK` is set. It
  does not set `TCP_NODELAY` and does not expose its socket. *Both matter for the credit scheme and
  are not in the design.*

## 11. Deviations from the design

| Deviation | Why |
|---|---|
| Display start-up repeats the BSP's steps instead of calling `bsp_display_start_with_config()` | The panel handle is needed; same functions, same values |
| LVGL pinned to core 1 | Resource plan 3.11; bedside_clock leaves it unpinned. Menuconfig switch |
| `hello`, `set` and `stat` text messages; `drop` and `err` in the acknowledgement | No REST side in a spike: `hello` carries what `POST /live` would (size, rotation, quality, rate); `set` changes quality and rate on the fly; `stat` copies the display's numbers into the sender's log |
| `auto on` restarts a session | Contract 4.4 forbids reconnect loops; this is off by default and only for the soak |
| Session ends after 10 s without a frame | 4.4 gives 10 s for the first message; the hub's own 10 s acknowledgement timeout is on the sender |
| Arbiter (off by default) | 3.8 says "no lock"; prior art says the overlap can hang |
| `vsync on` option (off by default) | Not in the design. A cheap way to avoid tearing in place, without the flip patch; S4 should say whether it works |
| The DPI panel's callbacks are re-registered by the app | The only way to get the end-of-scan-out event without editing the LVGL port; the port's own callback is reproduced exactly |
| Fallbacks are run-time switches with menuconfig defaults, not compile-time only | One image covers every run of the bench procedure; the alternatives cost no RAM until selected (blit allocates its 1.8 MB PSRAM buffer on first use) |
| Flip sink without the port patch | `src/bedside_clock` must not be edited from here |
| Wi-Fi modem power save off | Lower latency; `ps on` restores the IDF default |
| `TCP_NODELAY` set by searching for the session's socket | The client library offers no other way |
| Frames with a restart interval or without Huffman tables are refused | 3.8 lists both as requirements; the driver itself would accept them |
| Partition table: one 4 MB factory app | A spike needs no update slots |
| No USB-write concurrency test | Needs spike S1's USB drive; listed as run G |
| `esp_wifi_remote` pinned to 1.6.4, `esp_websocket_client` to 1.8.0 | The first is what bedside_clock's lock file holds; the second is what the registry served on 2026-11-21 |

## 12. The PC tools

Both are single files with their dependencies declared inline; `uv run` installs `websockets` and
`pillow` on first use. ffmpeg is needed only for `--source <file>`.

```powershell
uv run send_mjpeg.py --help
uv run send_mjpeg.py --quality 70 --fps 25
uv run send_mjpeg.py --source clip.mp4 --fit cover     # fill the area, cropping; default is contain
uv run send_mjpeg.py --pattern flash                   # tearing test
uv run send_mjpeg.py --clock                           # with the millisecond clock window
uv run send_mjpeg.py --dump-frame card.jpg             # one frame to a file

# check the sender without a board (two terminals)
uv run send_mjpeg.py --once --max-frames 200
uv run recv_check.py --frames 200
uv run recv_check.py --frames 120 --decode-ms 90 --expect-gaps   # slow display: frames get replaced
```

The quality and rate on the sender's command line are only the starting values: the display's
`hello` and `set` messages override them, and the display also reports its rotation, which decides
the direction the sender turns the picture.

Loopback results on the development PC (2026-11-21, Windows 11, Python 3.12 via `uv`, both ends on
127.0.0.1). `recv_check.py` validated every header and every JPEG (baseline SOF0, 8-bit, 800 x 1120,
2x2/1x1/1x1, all four Huffman tables, no DRI, no EXIF, no RST markers, at most 256 KB) and, for the
test card, decoded it and found the four corner markers where the rotation puts them. All runs
PASS.

| Run | Sender | Receiver | Result |
|---|---|---|---|
| Baseline | card, q60, 15 fps, 200 frames | 12 ms per frame | 15.0 fps, 60.9 KB/frame, ack round trip 20.7 ms avg / 27.7 ms p95, no replacements, at most 1 unacknowledged |
| Slow display | card, q60, 15 fps, 150 frames | 90 ms per frame, `--expect-gaps` | 9.3 fps delivered, 55 frames replaced before sending, never more than 2 unacknowledged (credit rule holds) |
| Quality switch | card, q50, 25 fps, 150 frames | asks for q70 after 50 frames | 24.8 fps; 56.8 KB/frame before, 67.1 KB/frame after the `set` |
| Rotation 270 | flash pattern, 60 frames | hello with `rot` 270 | sender followed the hello; corners correct for 270 |
| Video file | ffmpeg `testsrc2` 1280x720 H.264, `--fit cover`, 20 fps, 400 frames | `--not-card` | 19.8 fps sustained (first 5 s 19.4 while ffmpeg starts), 45.9 KB/frame |
| Wrong key | `--key secret` | `--key wrong` | HTTP 401, as intended |

The embedded `main/test_card_800x1120.jpg` passes the same checks. These runs prove the sender and
the contract checks, not the firmware: the PC's ack round trip contains no Wi-Fi and no hardware
decode.

## 13. Licence and provenance

MIT, like the rest of the project's own code. Ideas taken from MIT-licensed references, no code
copied: the "let LVGL finish its repaint before the first frame" step and the width rule from
`reference/esphome-p4-mjpeg-video`; the 2D-DMA arbiter idea, the 256 KB cap and the marker check
from `reference/hometiles`. The decoder is used as the vendor's `usb_extend_screen` demo for this
board uses it (same output format and element order).

## 14. Record sheet

Copy everything below this line to `src/blink_controller/docs/s4_report_<yyyy-mm-dd>.md` and fill
in (or start from `REPORT_TEMPLATE.md` where it exists; it is the same sheet). Leave a cell empty
rather than guess; write "not run" where a run was skipped.

### 14.0 Setup

| Item | Value |
|---|---|
| Date, who | |
| Board (rear label, panel revision) | JC8012P4A1C, |
| Firmware commit / build date | |
| Build variant | default / `noppa` / other menuconfig changes: |
| C6 firmware (boot log `C6 co-processor: esp_hosted x.y.z`) | |
| Power supply | |
| Serial socket used | CH340 / USB-Serial/JTAG |
| Access point, band, channel, distance | |
| RSSI at the bench (`status`) | dBm |
| PC, OS, wired or Wi-Fi | |
| Sender command line | |
| Footage used for the "real footage" rows (resolution, source) | |

### 14.1 Boot facts

Copy the lines from the boot log.

| Line | Value |
|---|---|
| `S4 build: ...` | |
| `board_display: panel ... fb0 ... fb1 ... cache line ..., scan-out events ...` | |
| `board_display: LVGL rotation ... video band = panel rows ...` | |
| `video_sink: fb0 band ...` aligned? | |
| `video_sink: fb1 band ...` aligned? | |
| `video_sink: decoder ready: ...` | |
| Panel refresh rate (`hz=` in the first `S4,` line; expect about 60.1) | Hz |
| Internal RAM free at idle before the first stream (`status`) | |

### 14.2 Decoder and panel alone (run A)

| Check | Result |
|---|---|
| `fill`: eight bars in the right order, red frame on all four edges, strip untouched | yes / no: |
| `card`: upright, corners TL red / TR green / BL blue / BR yellow | yes / no: |
| `card`: colours right (red is red) | yes / no: |
| Rotation the picture needed | 90 (counter-clockwise) / 270 |
| Element order that gave right colours | BGR / RGB |
| `card 300` line: decodes per second; decode min / avg / max ms | |
| `card 300` with `vsync on`: decodes per second; decode avg ms | |

### 14.3 Rate and quality matrix (run B)

Test card, 2 minutes each, sink `inplace`, arbiter off, vsync off. From `stats` after each run.

| Quality | Asked fps | Shown fps | Interval p95 ms | Interval max ms | Decode avg ms | Decode p95 ms | KB/frame | Mbit/s | `gap` | `ui` max ms | `int_min` |
|---|---|---|---|---|---|---|---|---|---|---|---|
| 50 | 10 | | | | | | | | | | |
| 50 | 15 | | | | | | | | | | |
| 50 | 20 | | | | | | | | | | |
| 50 | 25 | | | | | | | | | | |
| 60 | 10 | | | | | | | | | | |
| 60 | 15 | | | | | | | | | | |
| 60 | 20 | | | | | | | | | | |
| 60 | 25 | | | | | | | | | | |
| 70 | 10 | | | | | | | | | | |
| 70 | 15 | | | | | | | | | | |
| 70 | 20 | | | | | | | | | | |
| 70 | 25 | | | | | | | | | | |

Real footage, quality 60:

| Asked fps | vsync | Shown fps | Interval p95 ms | Decode avg ms | KB/frame (avg / max) | Mbit/s | `gap` | Ack round trip avg / p95 ms (sender) |
|---|---|---|---|---|---|---|---|---|
| 15 | off | | | | | | | |
| 15 | on | | | | | | | |
| 25 | off | | | | | | | |

Highest rate the display kept up with at quality 60 (no growth in `gap`): ____ fps.
What limited it (decode time, network, sender): ____

### 14.4 CPU per task (from `stats` during the quality 60, 15 fps run)

| Task | Core | Priority | CPU % of one core | Stack never used, bytes |
|---|---|---|---|---|
| IDLE0 | | | | |
| IDLE1 | | | | |
| taskLVGL | | | | |
| live_video | | | | |
| video_ws | | | | |
| esp_hosted and SDIO tasks | | | | |
| tiT (lwIP) | | | | |
| s4_ctrl, s4_stats, s4_console | | | | |

### 14.5 Latency (run C)

Ten photographs, quality 60, 15 fps. Latency = PC clock window minus the time on the display.

| Photo | PC clock | Display | Difference ms |
|---|---|---|---|
| 1 | | | |
| 2 | | | |
| 3 | | | |
| 4 | | | |
| 5 | | | |
| 6 | | | |
| 7 | | | |
| 8 | | | |
| 9 | | | |
| 10 | | | |

Minimum ____ ms, median ____ ms, maximum ____ ms. PC monitor refresh rate: ____ Hz. vsync: off.
`lag` in the same period (average / maximum): ____ / ____ ms.
Same with `vsync on` (five photos are enough): minimum ____ ms, median ____ ms; `wait` ____ ms.

### 14.6 Tearing (run D)

| Sink | vsync | Pattern | Visible by eye at arm's length? | On a photograph? | What it looks like |
|---|---|---|---|---|---|
| inplace | off | card | | | |
| inplace | off | flash | | | |
| inplace | off | real footage | | | |
| inplace | on | flash | | | |
| inplace | on | real footage | | | |
| blit | off | flash | | | |
| flip | - | flash | | | |

Frame rate and frame-to-panel time (`show`) with each sink at quality 60, 15 fps:

| Sink | vsync | Shown fps | `wait` avg ms | `show` avg ms | `notshown` | `ui` max ms |
|---|---|---|---|---|---|---|
| inplace | off | | | | | |
| inplace | on | | | | | |
| blit | off | | | | | |
| flip | - | | | | | |

Does tearing matter for a camera picture? ____
Does `vsync on` remove it without the flip variant? ____

### 14.7 Soak (run E)

| Item | Value |
|---|---|
| Duration | h min |
| Settings (quality, fps, source, sink, arbiter, vsync, build) | |
| Frames shown | |
| Shown fps over the whole run | |
| Interval p95 / max ms | |
| Decode avg / p95 / max ms | |
| Decoder timeouts | |
| Decoder re-created | |
| Decoder errors | |
| Scan-out waits timed out | |
| Lowest `hz` seen in a report line | |
| Log watch: PPA failures | |
| Log watch: panel draw collisions | |
| `UI STALLED` lines | |
| `underrun` lines | |
| Boot counter at the end (`S4 boot #`) | |
| Sessions started / ended without a stop | |
| Minimum internal RAM (`int_min`) | bytes |
| Largest DMA block at the end (`dma`) | bytes |
| Minimum PSRAM | bytes |
| Longest animation pause (`ui` since reset) | ms |
| Wi-Fi drops (lines `net_wifi: disconnected`) | |

If anything hung: which of `arb on`, the `noppa` build and `sink blit` removed it?

### 14.8 Touch while streaming (run F)

Buttons reacted: yes / no. Video stopped or stuttered: yes / no. Notes:

### 14.9 Verdict against the pass criteria

| Criterion | Measured | Pass? |
|---|---|---|
| At least 12 fps at quality 60 | | |
| 95th-percentile frame interval under 150 ms | | |
| Added latency under 250 ms | | |
| Zero hangs in 2 h | | |
| At least 80 KB internal RAM free | | |
| Frame rate while a PC writes to the card over USB | not measurable in this spike (needs S1) | - |

### 14.10 Decisions for the design

| Question | Answer |
|---|---|
| Keep in-place decode? | |
| Start decodes at the end of a scan-out (vsync) in the product? | |
| Which fallback, if any (lower quality / flip / blit / stills only)? | |
| Is a lock between JPEG decode and LVGL's flush needed (3.8 says none)? | |
| Keep the PPA in the LVGL port? | |
| Rotation and element order to write into the contract and `media_jpeg.c` | |
| Quality and rate cap to write into 3.8 (now 55-65, 15 fps) | |
| Decoder timeout value and what to do on a timeout | |
| Internal RAM this path costs (idle minus streaming) | |

### 14.11 What had to be changed in the spike to make it run

List every code or configuration change, with the reason. This is what the product code must not
get wrong.

### 14.12 Attachments

Serial logs, the sender's `logs/s4_frames_*.csv` and `logs/s4_device_stats_*.jsonl`, photographs.
