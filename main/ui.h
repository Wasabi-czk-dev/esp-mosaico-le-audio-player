/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Display UI (CO5300 QSPI AMOLED + CST9220 touch + LVGL), ported
 * from the receiver project (esp-mosaico-le-audio). Shows the live
 * player state from player_state / mp3_player / track_store.
 * Display-only for now (no touch controls); touch is initialised
 * optionally so a dead touch chip never blacks the screen.
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Power the display rail, initialize the CO5300 panel, the
 *        CST9220 touch controller (optional) and LVGL, and build
 *        the UI. Runs its own LVGL task (via esp_lvgl_port); never
 *        blocks the audio/BLE paths. Returns an error if the
 *        display cannot be brought up — the rest of the firmware
 *        keeps running.
 */
esp_err_t ui_init(void);

#ifdef __cplusplus
}
#endif
