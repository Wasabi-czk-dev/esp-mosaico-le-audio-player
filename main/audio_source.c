/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Test-tone audio source: sine wave, different frequency per channel
 * (default L=440 Hz, R=660 Hz) so left/right can be verified by ear.
 * When a transferred MP3 track is playing (or stopped into silence),
 * mp3_player_fill() handles the buffer instead; see mp3_player.h.
 */

#include <math.h>

#include "sdkconfig.h"

#include "audio_source.h"
#include "mp3_player.h"

#define MAX_CHANNELS 4
#define TWO_PI       6.283185307179586f

static uint32_t s_sample_rate_hz = 16000;
static float s_phase[MAX_CHANNELS];

void audio_source_init(uint32_t sample_rate_hz)
{
    s_sample_rate_hz = sample_rate_hz;
    for (int i = 0; i < MAX_CHANNELS; i++) {
        s_phase[i] = 0.0f;
    }
}

void audio_source_fill(int16_t *pcm, size_t frames, int channel_index)
{
    /* Stored MP3 track (or post-STOP silence) takes over once
     * playback has been requested; before that, test tone. */
    if (mp3_player_fill(pcm, frames, channel_index)) {
        return;
    }
    if (channel_index < 0 || channel_index >= MAX_CHANNELS) {
        channel_index = 0;
    }

    const float freq = (channel_index == 0)
                           ? (float)CONFIG_PLAYER_TONE_FREQ_LEFT_HZ
                           : (float)CONFIG_PLAYER_TONE_FREQ_RIGHT_HZ;
    const float step = TWO_PI * freq / (float)s_sample_rate_hz;
    const float amplitude =
        32767.0f * (float)CONFIG_PLAYER_TONE_AMPLITUDE_PERCENT / 100.0f;
    float phase = s_phase[channel_index];

    for (size_t i = 0; i < frames; i++) {
        pcm[i] = (int16_t)(sinf(phase) * amplitude);
        phase += step;
        if (phase >= TWO_PI) {
            phase -= TWO_PI;
        }
    }

    s_phase[channel_index] = phase;
}
