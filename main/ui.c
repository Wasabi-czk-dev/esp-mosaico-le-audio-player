/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * ESP-Mosaico LE Audio Player: display UI.
 *
 * Board bring-up, palette and Japanese fonts are ported from the
 * receiver project (esp-mosaico-le-audio/main/ui.c):
 *   Display: CO5300 AMOLED, 480x480, QSPI
 *     SCL=GPIO42, CS=GPIO50, DATA0=GPIO36, DATA1=GPIO51,
 *     DATA2=GPIO35, DATA3=GPIO9, RST=GPIO44 (CoreBoard V1.2)
 *   Display power: VCC_3V3_CTRL=GPIO60, active-low
 *   Touch: CST9220 on I2C0 (SDA=GPIO56/SCL=GPIO3), address 0x5A,
 *     INT=GPIO6, no reset GPIO in the V1.2 pin table.
 *
 * The UI runs in the esp_lvgl_port task and only polls
 * player_state / mp3_player / track_store; it never touches the
 * audio or BLE data paths. Display-only (no touch controls yet).
 *
 * Design: same bright pop look as the receiver — coral-to-pink
 * gradient, big white rounded cards, color-coded status dot
 * (amber = scanning/connecting, blue = connected, green =
 * streaming, red = error), mode badges and a bottom card that
 * shows the track / transfer progress.
 */

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "driver/i2c_master.h"

#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_co5300.h"
#include "esp_lcd_touch.h"
#include "esp_lcd_touch_cst9220.h"

#include "lvgl.h"
#include "esp_lvgl_port.h"

#include "sdkconfig.h"
#include "ui.h"
#include "font_jp.h"
#include "player_state.h"
#include "mp3_player.h"
#include "track_store.h"

static const char *TAG = "PLAYER_UI";

#define LCD_HOST            SPI2_HOST
#define LCD_H_RES           480
#define LCD_V_RES           480

/* Pop palette (same as the receiver project) */
#define COL_BG_TOP          0xFF8A5C
#define COL_BG_BOTTOM       0xFF3D77
#define COL_CARD            0xFFFFFF
#define COL_TEXT_DARK       0x263238
#define COL_TEXT_SUB        0x607D8B
#define COL_IDLE            0x90A4AE
#define COL_BUSY            0xFFB300
#define COL_CONNECTED       0x2979FF
#define COL_PLAYING         0x00C853
#define COL_ERROR           0xE53935
#define COL_EARBUD          0x1565C0
#define COL_PHONE           0x6A1B9A
#define COL_BAR             0x00B0FF
#define COL_BAR_BG          0xECEFF1

static lv_obj_t *s_dot;
static lv_obj_t *s_status_label;
static lv_obj_t *s_sub_label;
static lv_obj_t *s_badge_earbud;
static lv_obj_t *s_badge_earbud_label;
static lv_obj_t *s_badge_phone;
static lv_obj_t *s_badge_phone_label;
static lv_obj_t *s_bottom_title;
static lv_obj_t *s_bottom_value;
static lv_obj_t *s_bottom_bar;
static lv_obj_t *s_bottom_sub;

static char s_last_status[32];
static char s_last_sub[96];
static char s_last_bottom_title[32];
static char s_last_bottom_value[96];
static char s_last_bottom_sub[96];
static int s_last_bar = -2; /* -1 = hidden */
static uint32_t s_last_dot_color;
static bool s_last_earbud_active;
static bool s_last_phone_active;

static void style_card(lv_obj_t *card)
{
    lv_obj_set_style_bg_color(card, lv_color_hex(COL_CARD), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(card, 28, 0);
    lv_obj_set_style_border_width(card, 0, 0);
    lv_obj_set_style_pad_all(card, 0, 0);
    lv_obj_set_style_shadow_width(card, 18, 0);
    lv_obj_set_style_shadow_color(card, lv_color_hex(0x000000), 0);
    lv_obj_set_style_shadow_opa(card, LV_OPA_20, 0);
    lv_obj_set_style_shadow_ofs_y(card, 6, 0);
    lv_obj_clear_flag(card, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t *make_badge(lv_obj_t *parent, int x, const char *text,
                            lv_obj_t **label_out)
{
    lv_obj_t *badge = lv_obj_create(parent);
    lv_obj_set_pos(badge, x, 84);
    lv_obj_set_size(badge, 176, 42);
    lv_obj_set_style_radius(badge, 21, 0);
    lv_obj_set_style_border_width(badge, 0, 0);
    lv_obj_set_style_pad_all(badge, 0, 0);
    lv_obj_set_style_bg_color(badge, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(badge, LV_OPA_30, 0);
    lv_obj_clear_flag(badge, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    lv_obj_t *label = lv_label_create(badge);
    lv_label_set_text(label, text);
    lv_obj_set_style_text_font(label, &font_jp_20, 0);
    lv_obj_set_style_text_color(label, lv_color_white(), 0);
    lv_obj_center(label);

    *label_out = label;
    return badge;
}

static void set_label_if_changed(lv_obj_t *label, char *cache,
                                 size_t cache_len, const char *text)
{
    if (strcmp(cache, text) != 0) {
        strncpy(cache, text, cache_len - 1);
        cache[cache_len - 1] = '\0';
        lv_label_set_text(label, text);
    }
}

static void refresh_cb(lv_timer_t *timer)
{
    (void)timer;
    player_state_t st;
    player_state_get(&st);
    bool playing = mp3_player_is_playing();
    int64_t now_ms = esp_timer_get_time() / 1000;
    bool show_error = st.error[0] != '\0' && now_ms < st.error_until_ms;

    const char *status_text;
    uint32_t dot_color;
    char sub[96];

    if (show_error) {
        status_text = "エラー";
        dot_color = COL_ERROR;
        snprintf(sub, sizeof(sub), "%s", st.error);
    } else if (st.transfer_active) {
        status_text = "転送中";
        dot_color = COL_BUSY;
        snprintf(sub, sizeof(sub), "%s を受信中 %u%%",
                 st.transfer_name[0] ? st.transfer_name : "MP3",
                 st.transfer_percent);
    } else {
        switch (st.earbud_state) {
        case PLAYER_EARBUD_STREAMING:
            status_text = "再生中";
            dot_color = COL_PLAYING;
            if (playing) {
                char name[65];
                track_store_get_name(name, sizeof(name));
                snprintf(sub, sizeof(sub), "%s",
                         name[0] ? name : "MP3再生中");
            } else {
                snprintf(sub, sizeof(sub), "テストトーン送信中");
            }
            break;
        case PLAYER_EARBUD_CONNECTED:
            status_text = "接続済み";
            dot_color = COL_CONNECTED;
            snprintf(sub, sizeof(sub), "%s",
                     st.earbud_name[0] ? st.earbud_name
                                       : "イヤホン接続済み");
            break;
        case PLAYER_EARBUD_CONNECTING:
            status_text = "接続中";
            dot_color = COL_BUSY;
            snprintf(sub, sizeof(sub), "%s",
                     st.earbud_name[0] ? st.earbud_name
                                       : "イヤホンと接続中…");
            break;
        case PLAYER_EARBUD_FOUND:
            status_text = "発見";
            dot_color = COL_BUSY;
            snprintf(sub, sizeof(sub), "%s",
                     st.earbud_name[0] ? st.earbud_name
                                       : "イヤホンを発見");
            break;
        case PLAYER_EARBUD_SCANNING:
        default:
            status_text = "検索中";
            dot_color = COL_BUSY;
            snprintf(sub, sizeof(sub), "LE Audioイヤホンを検索中…");
            break;
        }
    }

    if (dot_color != s_last_dot_color) {
        s_last_dot_color = dot_color;
        lv_obj_set_style_bg_color(s_dot, lv_color_hex(dot_color), 0);
    }
    set_label_if_changed(s_status_label, s_last_status,
                         sizeof(s_last_status), status_text);
    set_label_if_changed(s_sub_label, s_last_sub, sizeof(s_last_sub), sub);

    bool earbud_active = st.earbud_state == PLAYER_EARBUD_CONNECTED ||
                         st.earbud_state == PLAYER_EARBUD_STREAMING;
    if (earbud_active != s_last_earbud_active) {
        s_last_earbud_active = earbud_active;
        lv_obj_set_style_bg_opa(s_badge_earbud,
                                earbud_active ? LV_OPA_COVER : LV_OPA_30, 0);
        lv_obj_set_style_text_color(s_badge_earbud_label,
                                    earbud_active ? lv_color_hex(COL_EARBUD)
                                                  : lv_color_white(), 0);
    }
    bool phone_active = st.phone_connected || st.transfer_active;
    if (phone_active != s_last_phone_active) {
        s_last_phone_active = phone_active;
        lv_obj_set_style_bg_opa(s_badge_phone,
                                phone_active ? LV_OPA_COVER : LV_OPA_30, 0);
        lv_obj_set_style_text_color(s_badge_phone_label,
                                    phone_active ? lv_color_hex(COL_PHONE)
                                                 : lv_color_white(), 0);
    }

    /* Bottom card: transfer progress, else stored track / tone. */
    char bottom_title[32];
    char bottom_value[96];
    char bottom_sub[96];
    int bar = -1;
    if (st.transfer_active) {
        snprintf(bottom_title, sizeof(bottom_title), "BLE転送");
        snprintf(bottom_value, sizeof(bottom_value), "%u%%",
                 st.transfer_percent);
        snprintf(bottom_sub, sizeof(bottom_sub), "%s",
                 st.transfer_name[0] ? st.transfer_name : "MP3受信中");
        bar = st.transfer_percent;
    } else if (track_store_has_track()) {
        char name[65];
        track_store_get_name(name, sizeof(name));
        snprintf(bottom_title, sizeof(bottom_title), "保存済みの曲");
        snprintf(bottom_value, sizeof(bottom_value), "%s",
                 playing ? "再生中" : "停止中");
        snprintf(bottom_sub, sizeof(bottom_sub), "%s",
                 name[0] ? name : "(曲名なし)");
    } else {
        snprintf(bottom_title, sizeof(bottom_title), "音源");
        snprintf(bottom_value, sizeof(bottom_value), "テストトーン");
        snprintf(bottom_sub, sizeof(bottom_sub),
                 "iPhoneアプリからMP3を転送できます");
    }
    set_label_if_changed(s_bottom_title, s_last_bottom_title,
                         sizeof(s_last_bottom_title), bottom_title);
    set_label_if_changed(s_bottom_value, s_last_bottom_value,
                         sizeof(s_last_bottom_value), bottom_value);
    set_label_if_changed(s_bottom_sub, s_last_bottom_sub,
                         sizeof(s_last_bottom_sub), bottom_sub);
    if (bar != s_last_bar) {
        s_last_bar = bar;
        if (bar < 0) {
            lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);
        } else {
            lv_obj_clear_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);
            lv_bar_set_value(s_bottom_bar, bar, LV_ANIM_OFF);
        }
    }
}

static void build_ui(void)
{
    lv_obj_t *scr = lv_scr_act();

    lv_obj_set_style_bg_color(scr, lv_color_hex(COL_BG_TOP), 0);
    lv_obj_set_style_bg_grad_color(scr, lv_color_hex(COL_BG_BOTTOM), 0);
    lv_obj_set_style_bg_grad_dir(scr, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    lv_obj_t *title = lv_label_create(scr);
    lv_label_set_text(title, "モザイコ LEプレイヤー");
    lv_obj_set_style_text_font(title, &font_jp_32, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 28);

    s_badge_earbud = make_badge(scr, 56, "イヤホン", &s_badge_earbud_label);
    s_badge_phone = make_badge(scr, 248, "iPhone転送", &s_badge_phone_label);

    /* Status card */
    lv_obj_t *card = lv_obj_create(scr);
    lv_obj_set_pos(card, 36, 148);
    lv_obj_set_size(card, 408, 168);
    style_card(card);

    s_dot = lv_obj_create(card);
    lv_obj_set_pos(s_dot, 30, 38);
    lv_obj_set_size(s_dot, 92, 92);
    lv_obj_set_style_radius(s_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_dot, lv_color_hex(COL_BUSY), 0);
    lv_obj_set_style_bg_opa(s_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(s_dot, lv_color_hex(0xECEFF1), 0);
    lv_obj_set_style_border_width(s_dot, 3, 0);
    lv_obj_clear_flag(s_dot, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);

    s_status_label = lv_label_create(card);
    lv_label_set_text(s_status_label, "検索中");
    lv_obj_set_style_text_font(s_status_label, &font_jp_32, 0);
    lv_obj_set_style_text_color(s_status_label, lv_color_hex(COL_TEXT_DARK), 0);
    lv_obj_set_pos(s_status_label, 146, 36);

    s_sub_label = lv_label_create(card);
    lv_label_set_text(s_sub_label, "LE Audioイヤホンを検索中…");
    lv_obj_set_style_text_font(s_sub_label, &font_jp_20, 0);
    lv_obj_set_style_text_color(s_sub_label, lv_color_hex(COL_TEXT_SUB), 0);
    lv_obj_set_pos(s_sub_label, 146, 84);
    lv_obj_set_width(s_sub_label, 240);
    lv_label_set_long_mode(s_sub_label, LV_LABEL_LONG_WRAP);

    /* Bottom card: track / transfer */
    lv_obj_t *bottom = lv_obj_create(scr);
    lv_obj_set_pos(bottom, 36, 336);
    lv_obj_set_size(bottom, 408, 112);
    style_card(bottom);

    s_bottom_title = lv_label_create(bottom);
    lv_label_set_text(s_bottom_title, "音源");
    lv_obj_set_style_text_font(s_bottom_title, &font_jp_20, 0);
    lv_obj_set_style_text_color(s_bottom_title, lv_color_hex(COL_TEXT_DARK), 0);
    lv_obj_set_pos(s_bottom_title, 24, 12);

    s_bottom_value = lv_label_create(bottom);
    lv_label_set_text(s_bottom_value, "テストトーン");
    lv_obj_set_style_text_font(s_bottom_value, &font_jp_20, 0);
    lv_obj_set_style_text_color(s_bottom_value, lv_color_hex(COL_TEXT_DARK), 0);
    lv_obj_set_pos(s_bottom_value, 204, 12);
    lv_obj_set_width(s_bottom_value, 180);
    lv_obj_set_style_text_align(s_bottom_value, LV_TEXT_ALIGN_RIGHT, 0);

    s_bottom_sub = lv_label_create(bottom);
    lv_label_set_text(s_bottom_sub, "iPhoneアプリからMP3を転送できます");
    lv_obj_set_style_text_font(s_bottom_sub, &font_jp_20, 0);
    lv_obj_set_style_text_color(s_bottom_sub, lv_color_hex(COL_TEXT_SUB), 0);
    lv_obj_set_pos(s_bottom_sub, 24, 48);
    lv_obj_set_width(s_bottom_sub, 360);
    lv_label_set_long_mode(s_bottom_sub, LV_LABEL_LONG_WRAP);

    s_bottom_bar = lv_bar_create(bottom);
    lv_obj_set_pos(s_bottom_bar, 24, 84);
    lv_obj_set_size(s_bottom_bar, 360, 16);
    lv_bar_set_range(s_bottom_bar, 0, 100);
    lv_obj_set_style_bg_color(s_bottom_bar, lv_color_hex(COL_BAR_BG), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bottom_bar, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bottom_bar, 8, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bottom_bar, lv_color_hex(COL_BAR), LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_bottom_bar, LV_OPA_COVER, LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bottom_bar, 8, LV_PART_INDICATOR);
    lv_obj_add_flag(s_bottom_bar, LV_OBJ_FLAG_HIDDEN);

    lv_timer_create(refresh_cb, 200, NULL);
}

static esp_err_t panel_brightness(esp_lcd_panel_io_handle_t io, int percent)
{
    uint8_t ctrl = 0x20; /* enable brightness control (cmd 0x53) */
    uint8_t value = (uint8_t)((percent * 255) / 100);
    esp_err_t err = esp_lcd_panel_io_tx_param(io, 0x53, &ctrl, 1);
    if (err == ESP_OK) {
        err = esp_lcd_panel_io_tx_param(io, 0x51, &value, 1);
    }
    return err;
}

esp_err_t ui_init(void)
{
    esp_err_t err;

#if CONFIG_PLAYER_LCD_PWR_GPIO >= 0
    gpio_config_t pwr_cfg = {
        .pin_bit_mask = 1ULL << CONFIG_PLAYER_LCD_PWR_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&pwr_cfg);
    gpio_set_level(CONFIG_PLAYER_LCD_PWR_GPIO, 0); /* active-low */
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_LOGI(TAG, "Display power enabled (GPIO%d, active-low)",
             CONFIG_PLAYER_LCD_PWR_GPIO);
#endif

    const spi_bus_config_t bus_cfg = CO5300_PANEL_BUS_QSPI_CONFIG(
        CONFIG_PLAYER_LCD_SCL_GPIO,
        CONFIG_PLAYER_LCD_DATA0_GPIO,
        CONFIG_PLAYER_LCD_DATA1_GPIO,
        CONFIG_PLAYER_LCD_DATA2_GPIO,
        CONFIG_PLAYER_LCD_DATA3_GPIO,
        LCD_H_RES * LCD_V_RES * sizeof(uint16_t));
    err = spi_bus_initialize(LCD_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize failed: %d", err);
        return err;
    }

    esp_lcd_panel_io_handle_t io_handle = NULL;
    const esp_lcd_panel_io_spi_config_t io_cfg =
        CO5300_PANEL_IO_QSPI_CONFIG(CONFIG_PLAYER_LCD_CS_GPIO, NULL, NULL);
    err = esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST,
                                   &io_cfg, &io_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_io_spi failed: %d", err);
        return err;
    }

    const co5300_vendor_config_t vendor_cfg = {
        .flags = {
            .use_qspi_interface = 1,
        },
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = CONFIG_PLAYER_LCD_RST_GPIO,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
        .vendor_config = (void *)&vendor_cfg,
    };
    esp_lcd_panel_handle_t panel_handle = NULL;
    err = esp_lcd_new_panel_co5300(io_handle, &panel_cfg, &panel_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_lcd_new_panel_co5300 failed: %d", err);
        return err;
    }

    esp_lcd_panel_reset(panel_handle);
    esp_lcd_panel_init(panel_handle);
    esp_lcd_panel_disp_on_off(panel_handle, true);
    err = panel_brightness(io_handle, CONFIG_PLAYER_LCD_BRIGHTNESS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to set brightness, err %d", err);
    }

    /* Touch is OPTIONAL (display-only UI): any failure leaves
     * tp == NULL and the screen still comes up. The player has no
     * codec on I2C0, so create the bus here if needed. */
    esp_lcd_touch_handle_t tp = NULL;
    {
        i2c_master_bus_handle_t i2c_bus = NULL;
        err = i2c_master_get_bus_handle(I2C_NUM_0, &i2c_bus);
        if (err != ESP_OK) {
            i2c_master_bus_config_t bus_cfg_i2c = {
                .i2c_port = I2C_NUM_0,
                .sda_io_num = CONFIG_PLAYER_I2C_SDA_GPIO,
                .scl_io_num = CONFIG_PLAYER_I2C_SCL_GPIO,
                .clk_source = I2C_CLK_SRC_DEFAULT,
                .glitch_ignore_cnt = 7,
                .flags.enable_internal_pullup = true,
            };
            err = i2c_new_master_bus(&bus_cfg_i2c, &i2c_bus);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "i2c bus for touch failed: %d (continuing without touch)", err);
                i2c_bus = NULL;
            }
        }

        if (i2c_bus != NULL) {
            esp_lcd_panel_io_handle_t tp_io = NULL;
            esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_CST9220_CONFIG();
            err = esp_lcd_new_panel_io_i2c(i2c_bus, &tp_io_cfg, &tp_io);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "esp_lcd_new_panel_io_i2c (touch) failed: %d (continuing without touch)", err);
            } else {
                const esp_lcd_touch_config_t tp_cfg = {
                    .x_max = LCD_H_RES,
                    .y_max = LCD_V_RES,
                    .rst_gpio_num = GPIO_NUM_NC,
                    .int_gpio_num = CONFIG_PLAYER_TOUCH_INT_GPIO,
                    .levels = {
                        .reset = 0,
                        .interrupt = 0,
                    },
                    .flags = {
                        .swap_xy = 0,
                        .mirror_x = 0,
                        .mirror_y = 0,
                    },
                };
                err = esp_lcd_touch_new_i2c_cst9220(tp_io, &tp_cfg, &tp);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "esp_lcd_touch_new_i2c_cst9220 failed: %d (continuing without touch)", err);
                    tp = NULL;
                }
            }
        }
    }

    /* LVGL port: own task (default priority/stack from
     * ESP_LVGL_PORT_INIT_CONFIG), tick and locking; audio/BLE are
     * never blocked by the UI. */
    const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    err = lvgl_port_init(&port_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "lvgl_port_init failed: %d", err);
        return err;
    }

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io_handle,
        .panel_handle = panel_handle,
        .buffer_size = LCD_H_RES * LCD_V_RES,
        .double_buffer = true,
        .hres = LCD_H_RES,
        .vres = LCD_V_RES,
        .monochrome = false,
        .rotation = {
            .swap_xy = false,
            .mirror_x = false,
            .mirror_y = false,
        },
        .flags = {
            .buff_spiram = true,
            .buff_dma = false,
        },
    };
    lv_disp_t *disp = lvgl_port_add_disp(&disp_cfg);
    if (disp == NULL) {
        ESP_LOGE(TAG, "lvgl_port_add_disp failed");
        return ESP_FAIL;
    }

    if (tp != NULL) {
        const lvgl_port_touch_cfg_t touch_cfg = {
            .disp = disp,
            .handle = tp,
        };
        if (lvgl_port_add_touch(&touch_cfg) == NULL) {
            ESP_LOGW(TAG, "lvgl_port_add_touch failed (display-only UI)");
        }
    } else {
        ESP_LOGW(TAG, "Touch unavailable; display-only UI");
    }

    if (!lvgl_port_lock(0)) {
        ESP_LOGE(TAG, "lvgl_port_lock failed");
        return ESP_FAIL;
    }
    build_ui();
    lvgl_port_unlock();

    ESP_LOGI(TAG, "UI ready (CO5300 QSPI 480x480, CST9220 touch)");
    return ESP_OK;
}
