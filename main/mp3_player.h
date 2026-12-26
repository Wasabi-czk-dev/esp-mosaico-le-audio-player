/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * MP3 playback for the stored track (track_store), feeding the LE
 * Audio TX path through audio_source_fill().
 *
 * A dedicated decoder task decodes + resamples into a stereo ring
 * buffer; audio_source_fill() (10 ms TX scheduler) only copies out of
 * the ring, so decoding never blocks the ISO TX tick.
 *
 * Output modes:
 *   TONE    no playback requested yet -> audio_source_fill() falls
 *           through to the test tone (boot state, track or not)
 *   PLAYING ring buffer audio (silence while prebuffering/underrun)
 *   SILENCE explicit STOP, track finished, or receiving a transfer;
 *           never falls back to the tone
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Create the decoder task and ring buffer. Call once from app_main,
 * after track_store_init(). @p sample_rate_hz is PLAYER_SAMPLE_RATE_HZ
 * (16 kHz or 48 kHz depending on the LC3 preset). */
void mp3_player_init(uint32_t sample_rate_hz);

/*
 * Fill @p frames mono s16 samples for channel @p channel_index
 * (0 = left, 1 = right). Returns true when the player handled the
 * buffer (playing or silence); false means "use the test tone".
 * Called from the TX scheduler task; never blocks.
 */
bool mp3_player_fill(int16_t *pcm, size_t frames, int channel_index);

/*
 * Play the stored track from the beginning (restarting if already
 * playing). Blocks until the decoder has opened the file and armed
 * playback (or failed). ESP_ERR_NOT_FOUND when no track is stored.
 * Single-caller: only the BLE transfer writer task calls play/stop.
 */
esp_err_t mp3_player_play(void);

/*
 * Stop playback -> silence (not the tone). Blocks until the decoder
 * has closed the track file, so the caller may rename/delete it.
 */
void mp3_player_stop(void);

bool mp3_player_is_playing(void);

/* Callback invoked from the decoder task when playback ends on its
 * own: track finished (@p error false) or undecodable (@p error
 * true). Play/stop initiated by the caller are not reported here. */
void mp3_player_set_finished_cb(void (*cb)(bool error));
