/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Audio source for the LE Audio player.
 *
 * v1 generates a test tone. To play a file or capture the microphone
 * later, replace the implementation of audio_source_fill() (or add a
 * second source and switch in stream_tx.c); the TX path only depends
 * on this interface.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

/* Prepare the source for the given PCM sample rate. Call once. */
void audio_source_init(uint32_t sample_rate_hz);

/*
 * Fill @p frames mono s16 samples for sink stream @p channel_index
 * (0 = first/left, 1 = second/right). Phase is continuous across
 * calls per channel, so consecutive 10 ms frames join seamlessly.
 */
void audio_source_fill(int16_t *pcm, size_t frames, int channel_index);
