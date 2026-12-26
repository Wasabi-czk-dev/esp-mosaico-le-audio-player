/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Player-wide constants derived from the Kconfig LC3 preset choice.
 * Keep the preset macro, sample rate and frame size in one place so
 * main.c (ASCS Config/QoS) and stream_tx.c (LC3 encoder) cannot drift.
 */

#pragma once

#include "sdkconfig.h"

#if CONFIG_PLAYER_PRESET_48_2_1
#define PLAYER_SAMPLE_RATE_HZ   48000
#define PLAYER_FRAME_OCTETS     100
#define PLAYER_PRESET_DEFINE(_name, _loc) \
    ESP_BLE_AUDIO_BAP_LC3_UNICAST_PRESET_48_2_1_DEFINE( \
        _name, _loc, ESP_BLE_AUDIO_CONTEXT_TYPE_UNSPECIFIED)
#elif CONFIG_PLAYER_PRESET_48_4_1
#define PLAYER_SAMPLE_RATE_HZ   48000
#define PLAYER_FRAME_OCTETS     120
#define PLAYER_PRESET_DEFINE(_name, _loc) \
    ESP_BLE_AUDIO_BAP_LC3_UNICAST_PRESET_48_4_1_DEFINE( \
        _name, _loc, ESP_BLE_AUDIO_CONTEXT_TYPE_UNSPECIFIED)
#else /* CONFIG_PLAYER_PRESET_16_2_1 */
#define PLAYER_SAMPLE_RATE_HZ   16000
#define PLAYER_FRAME_OCTETS     40
#define PLAYER_PRESET_DEFINE(_name, _loc) \
    ESP_BLE_AUDIO_BAP_LC3_UNICAST_PRESET_16_2_1_DEFINE( \
        _name, _loc, ESP_BLE_AUDIO_CONTEXT_TYPE_UNSPECIFIED)
#endif

/* All supported presets use 10 ms frames, one frame per SDU. */
#define PLAYER_FRAME_DUR_US     10000
#define PLAYER_SAMPLES_PER_FRAME (PLAYER_SAMPLE_RATE_HZ / 100)
