/* Live view: sound (technical approach 3.9).
 * SPDX-License-Identifier: MIT
 *
 * The ES8311 codec and the built-in speaker are brought up the way src/bedside_clock does it on
 * this board (its bsp_extra_codec_init(): the BSP fork's bsp_audio_codec_speaker_init(), then
 * esp_codec_dev_open() and the output volume), without bsp_extra itself, which would pull in an
 * MP3 player this firmware does not use, and never its usb_audio.c (that claims the high-speed USB
 * controller, which here is the Sync Module's drive). The codec's format is set once, 16 kHz,
 * 16-bit, stereo, at boot step 8 (after the drive, the UI and the hub link are up), and never
 * changed: a format change reallocates I2S DMA memory in internal RAM, which crashed
 * bedside_clock when that was low. Since 2026-11-22 the codec is closed between sessions
 * (amplifier off, I2S clocks stopped) and reopened at that same format by the speaker task; only
 * the speaker task touches the codec, never the LVGL task.
 *
 * Playback: the hub's 20 ms frames of 16 kHz mono s16le (audio socket, 4-byte header) go through
 * a jitter buffer in PSRAM (start at 60 ms, aim 60-120 ms, drop the oldest above 200 ms, silence
 * on underrun: bc_jitter_t) and are written duplicated to both channels (the ES8311's DAC is
 * mono and latches one slot). Mute writes silence; the volume is the codec's output volume,
 * stored in NVS. A session without audio (no socket, or nothing ever arrives) is normal: video
 * never waits for it.
 *
 * The microphone is not opened (talk is a later milestone). When it is, opening the record
 * device at the same 16 kHz / 16-bit / stereo leaves the playback side as it is (esp_codec_dev's
 * I2S layer sees the same format and only sets up the RX channel). */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Boot step 8 (worker, internal stack): jitter buffer, the speaker task, the codec. ESP_OK even
 * when the codec does not answer (live view then runs without sound; live_audio_ready() false). */
esp_err_t live_audio_init(void);
bool live_audio_ready(void);

/* Session task. Start playing (the jitter buffer starts empty) and open the audio socket.
 * Events go to live_session_post() tagged with gen. */
esp_err_t live_audio_open(const char *uri, const char *headers, uint32_t gen);
/* Session task: stop feeding the speaker and empty the buffer. */
void live_audio_stop(void);
/* Session task: close and destroy the socket. */
void live_audio_close(void);
bool live_audio_connected(void);
/* At least one frame arrived in this session. */
bool live_audio_heard(void);

/* Any task, LVGL callbacks included: never blocks, never touches the codec. */
int live_audio_volume(void);            /* 0..100 */
void live_audio_set_volume(int volume); /* applied by the speaker task, stored by the worker */
bool live_audio_muted(void);
void live_audio_set_muted(bool muted);

typedef struct {
    bool     codec_ok;
    bool     amp_on, amp_hold;
    uint32_t amp_opens, amp_fails;
    uint32_t frames, bad, underruns, dropped_full, dropped_trim, dropped_late, gaps;
    unsigned level_ms;
} live_audio_stats_t;

/* Amplifier power (any task, never blocks). The codec and amplifier are powered only while a
 * session plays and for 3 s after; hold keeps them on (console "live amp hold on", for the
 * Wi-Fi A/B test of 2026-11-22). Not stored: a restart forgets the hold. */
bool live_audio_amp_on(void);
void live_audio_set_amp_hold(bool hold);
bool live_audio_amp_hold(void);

void live_audio_get_stats(live_audio_stats_t *out);

/* An alert chime (blink_core bc_chime; 1 = two rising notes, 2 = ding-dong) at codec volume
 * 0..100. Any task, never blocks, never touches the codec: the speaker task plays it, and only when
 * no live session is playing. The codec is opened at the same fixed format (16 kHz, 16-bit,
 * stereo), two silent frames, the tone on both channels, two silent frames, closed ~250 ms later
 * (the amplifier is on about 1.3 s), and the live volume is restored. A chime asked for while one
 * is pending replaces it. */
void live_audio_chime(int pattern, int volume);

#ifdef __cplusplus
}
#endif
