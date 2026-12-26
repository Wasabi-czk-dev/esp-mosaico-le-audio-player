/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * See screenshot.h for the framing protocol.
 *
 * Capture uses LVGL's snapshot (lv_snapshot_take_to_buf) on the
 * active screen under the esp_lvgl_port lock, so the frame is
 * exactly what the UI drew (RGB565, LV_COLOR_DEPTH=16), rendered
 * off-screen without disturbing the panel. The pixel buffer lives
 * in PSRAM (480*480*2 = 460800 bytes).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_console.h"
#include "esp_crc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

#include "lvgl.h"
#include "esp_lvgl_port.h"

#include "screenshot.h"

static const char *TAG = "SHOT";

#define SHOT_W 480
#define SHOT_H 480

static uint16_t *s_frame_buf; /* PSRAM, SHOT_W*SHOT_H pixels */

static const char s_b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* Write base64 of data[0..len) to stdout, 76 columns. */
static void write_base64(const uint8_t *data, size_t len)
{
    char line[77];
    int col = 0;

    for (size_t i = 0; i < len; i += 3) {
        size_t rem = len - i;
        uint32_t v = (uint32_t)data[i] << 16;
        if (rem > 1) {
            v |= (uint32_t)data[i + 1] << 8;
        }
        if (rem > 2) {
            v |= data[i + 2];
        }
        char out[4];
        out[0] = s_b64[(v >> 18) & 0x3F];
        out[1] = s_b64[(v >> 12) & 0x3F];
        out[2] = rem > 1 ? s_b64[(v >> 6) & 0x3F] : '=';
        out[3] = rem > 2 ? s_b64[v & 0x3F] : '=';
        for (int k = 0; k < 4; k++) {
            line[col++] = out[k];
            if (col == 76) {
                line[col] = '\0';
                printf("%s\n", line);
                col = 0;
            }
        }
    }
    if (col > 0) {
        line[col] = '\0';
        printf("%s\n", line);
    }
}

/* Capture one frame and send it framed. scale is 1 or 2. */
static esp_err_t send_frame(int seq, int scale)
{
    if (s_frame_buf == NULL) {
        s_frame_buf = heap_caps_malloc(SHOT_W * SHOT_H * sizeof(uint16_t),
                                       MALLOC_CAP_SPIRAM);
        if (s_frame_buf == NULL) {
            ESP_LOGE(TAG, "No PSRAM for frame buffer");
            return ESP_ERR_NO_MEM;
        }
    }

    lv_img_dsc_t dsc;
    if (!lvgl_port_lock(1000)) {
        ESP_LOGE(TAG, "lvgl_port_lock timeout");
        return ESP_ERR_TIMEOUT;
    }
    lv_res_t res = lv_snapshot_take_to_buf(
        lv_scr_act(), LV_IMG_CF_TRUE_COLOR, &dsc, s_frame_buf,
        SHOT_W * SHOT_H * sizeof(uint16_t));
    lvgl_port_unlock();
    if (res != LV_RES_OK || dsc.header.w != SHOT_W || dsc.header.h != SHOT_H) {
        ESP_LOGE(TAG, "Snapshot failed (res %d, %ux%u)", res,
                 dsc.header.w, dsc.header.h);
        return ESP_FAIL;
    }

    int w = SHOT_W / scale;
    int h = SHOT_H / scale;
    if (scale == 2) {
        /* In-place 2x2 box downscale (top-left quadrant is written
         * only after its source pixels were read: dst index is
         * always <= src index). */
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++) {
                uint32_t sum_r = 0, sum_g = 0, sum_b = 0;
                for (int dy = 0; dy < 2; dy++) {
                    for (int dx = 0; dx < 2; dx++) {
                        uint16_t px = s_frame_buf[(2 * y + dy) * SHOT_W +
                                                  (2 * x + dx)];
                        sum_r += (px >> 11) & 0x1F;
                        sum_g += (px >> 5) & 0x3F;
                        sum_b += px & 0x1F;
                    }
                }
                s_frame_buf[y * w + x] =
                    (uint16_t)(((sum_r / 4) << 11) | ((sum_g / 4) << 5) |
                               (sum_b / 4));
            }
        }
    }

    size_t bytes = (size_t)w * h * sizeof(uint16_t);
    uint32_t crc = esp_crc32_le(0, (const uint8_t *)s_frame_buf, bytes);

    /* Mute logs while the frame goes out so nothing interleaves
     * into the base64 block; restore afterwards. */
    esp_log_level_set("*", ESP_LOG_NONE);
    printf("\n<<<MOSAICO_SHOT_BEGIN seq=%d w=%d h=%d fmt=rgb565le "
           "bytes=%u crc32=%08lx>>>\n",
           seq, w, h, (unsigned)bytes, (unsigned long)crc);
    write_base64((const uint8_t *)s_frame_buf, bytes);
    printf("<<<MOSAICO_SHOT_END seq=%d>>>\n", seq);
    fflush(stdout);
    esp_log_level_set("*", ESP_LOG_INFO); /* project default level */

    ESP_LOGI(TAG, "Sent frame seq=%d %dx%d (%u bytes)", seq, w, h,
             (unsigned)bytes);
    return ESP_OK;
}

static int parse_scale(const char *arg)
{
    if (arg == NULL) {
        return 1;
    }
    int scale = atoi(arg);
    return (scale == 2) ? 2 : 1;
}

static int cmd_shot(int argc, char **argv)
{
    int scale = parse_scale(argc > 1 ? argv[1] : NULL);
    return send_frame(0, scale) == ESP_OK ? 0 : 1;
}

static int cmd_shotseq(int argc, char **argv)
{
    if (argc < 3) {
        printf("usage: shotseq <count> <interval_ms> [scale]\n");
        return 1;
    }
    int count = atoi(argv[1]);
    int interval_ms = atoi(argv[2]);
    int scale = parse_scale(argc > 3 ? argv[3] : NULL);
    if (count < 1 || count > 600 || interval_ms < 0 || interval_ms > 60000) {
        printf("count 1..600, interval_ms 0..60000\n");
        return 1;
    }
    for (int i = 0; i < count; i++) {
        if (send_frame(i, scale) != ESP_OK) {
            return 1;
        }
        if (i + 1 < count && interval_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(interval_ms));
        }
    }
    return 0;
}

esp_err_t screenshot_console_init(void)
{
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    repl_config.prompt = "mosaico>";
    repl_config.max_cmdline_length = 128;

    esp_console_register_help_command();

    const esp_console_cmd_t shot_cmd = {
        .command = "shot",
        .help = "Send one screenshot frame (base64 RGB565). "
                "Usage: shot [scale 1|2]",
        .func = cmd_shot,
    };
    esp_err_t err = esp_console_cmd_register(&shot_cmd);
    if (err != ESP_OK) {
        return err;
    }
    const esp_console_cmd_t shotseq_cmd = {
        .command = "shotseq",
        .help = "Send N screenshot frames for GIF material. "
                "Usage: shotseq <count> <interval_ms> [scale 1|2]",
        .func = cmd_shotseq,
    };
    err = esp_console_cmd_register(&shotseq_cmd);
    if (err != ESP_OK) {
        return err;
    }

    esp_console_repl_t *repl = NULL;
    err = esp_console_new_repl_stdio(&repl_config, &repl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_console_new_repl_stdio failed: %d", err);
        return err;
    }
    err = esp_console_start_repl(repl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_console_start_repl failed: %d", err);
        return err;
    }
    ESP_LOGI(TAG, "Screenshot console ready: 'shot' / 'shotseq <n> <ms>'");
    return ESP_OK;
}
