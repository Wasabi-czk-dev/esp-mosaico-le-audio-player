/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Serial screenshot for README/GIF material: esp_console commands
 * on the USB serial console.
 *
 *   shot [scale]                 one frame (scale 1=480x480,
 *                                2=240x240; default 1)
 *   shotseq <count> <ms> [scale] count frames, ms apart
 *
 * Each frame is framed so a host script can extract it from the
 * log stream:
 *
 *   <<<MOSAICO_SHOT_BEGIN seq=<i> w=<w> h=<h> fmt=rgb565le
 *       bytes=<n> crc32=<8 hex digits>>>>
 *   <base64 of the raw RGB565 little-endian pixels, 76 cols>
 *   <<<MOSAICO_SHOT_END seq=<i>>>>
 *
 * (the BEGIN line is a single line; wrapped here for the comment)
 * crc32 is esp_crc32_le(0, pixels, bytes). Normal logs are muted
 * while a frame is being sent so they cannot interleave.
 */

#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register the shot/shotseq console commands and start the
 *        esp_console REPL on stdio (USB serial). Call once from
 *        app_main after ui_init(). Failure only disables the
 *        screenshot feature.
 */
esp_err_t screenshot_console_init(void);

#ifdef __cplusplus
}
#endif
