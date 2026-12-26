/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * See player_state.h. Same pattern as the receiver project's
 * app_state.c: one mutex-protected struct, setters from BT
 * callbacks, UI polls a copy.
 */

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_timer.h"

#include "player_state.h"

#define ERROR_SHOW_MS 6000

static SemaphoreHandle_t s_mutex;
static player_state_t s_state = {
    .earbud_state = PLAYER_EARBUD_SCANNING,
};

void player_state_init(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
    }
}

static void lock(void)
{
    if (s_mutex != NULL) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
    }
}

static void unlock(void)
{
    if (s_mutex != NULL) {
        xSemaphoreGive(s_mutex);
    }
}

static void copy_str(char *dst, size_t dst_len, const char *src)
{
    if (src == NULL) {
        return;
    }
    strncpy(dst, src, dst_len - 1);
    dst[dst_len - 1] = '\0';
}

void player_state_set_earbud(player_earbud_state_t state, const char *name)
{
    lock();
    s_state.earbud_state = state;
    if (state == PLAYER_EARBUD_SCANNING && name == NULL) {
        s_state.earbud_name[0] = '\0';
    } else {
        copy_str(s_state.earbud_name, sizeof(s_state.earbud_name), name);
    }
    unlock();
}

void player_state_set_phone_connected(bool connected)
{
    lock();
    s_state.phone_connected = connected;
    if (!connected) {
        s_state.transfer_active = false;
        s_state.transfer_percent = 0;
    }
    unlock();
}

void player_state_set_transfer(bool active, int percent, const char *name)
{
    lock();
    s_state.transfer_active = active;
    if (percent < 0) {
        percent = 0;
    }
    if (percent > 100) {
        percent = 100;
    }
    s_state.transfer_percent = (uint8_t)percent;
    copy_str(s_state.transfer_name, sizeof(s_state.transfer_name), name);
    unlock();
}

void player_state_set_error(const char *text)
{
    lock();
    copy_str(s_state.error, sizeof(s_state.error), text);
    s_state.error_until_ms = esp_timer_get_time() / 1000 + ERROR_SHOW_MS;
    unlock();
}

void player_state_get(player_state_t *out)
{
    lock();
    *out = s_state;
    unlock();
}
