/*
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_log.h"
#include "esp_spiffs.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "track_store.h"

#define TAG "TRACK_STORE"

static SemaphoreHandle_t s_lock;
static bool s_ready;
static bool s_has_track;
static uint32_t s_track_size;
static char s_name[TRACK_NAME_MAX + 1];

static void load_meta_locked(void)
{
    FILE *f = fopen(TRACK_META_PATH, "rb");

    s_name[0] = '\0';
    if (f == NULL) {
        return;
    }
    size_t n = fread(s_name, 1, TRACK_NAME_MAX, f);
    fclose(f);
    s_name[n] = '\0';
}

esp_err_t track_store_init(void)
{
    esp_vfs_spiffs_conf_t conf = {
        .base_path = TRACK_BASE_PATH,
        .partition_label = TRACK_PARTITION,
        .max_files = 4,
        /* First boot on a blank partition (or a partition-layout
         * change) formats instead of failing forever. This erases any
         * previous track, which is acceptable: the layout is ours. */
        .format_if_mount_failed = true,
    };
    esp_err_t err;
    struct stat st;

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS mount failed: %s", esp_err_to_name(err));
        return err;
    }
    s_ready = true;

    /* A leftover temp file is a transfer that never verified; it must
     * never become the played track, so drop it at boot. */
    remove(TRACK_TMP_PATH);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (stat(TRACK_PATH, &st) == 0 && st.st_size > 0) {
        s_has_track = true;
        s_track_size = (uint32_t)st.st_size;
        load_meta_locked();
    }
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "SPIFFS mounted: total %lu free %lu, track %s (%lu bytes) \"%s\"",
             (unsigned long)track_store_total_bytes(),
             (unsigned long)track_store_free_bytes(),
             s_has_track ? "present" : "none",
             (unsigned long)s_track_size, s_name);
    return ESP_OK;
}

bool track_store_ready(void)
{
    return s_ready;
}

bool track_store_has_track(void)
{
    bool has;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    has = s_has_track;
    xSemaphoreGive(s_lock);
    return has;
}

uint32_t track_store_track_size(void)
{
    uint32_t size;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    size = s_track_size;
    xSemaphoreGive(s_lock);
    return size;
}

size_t track_store_get_name(char *buf, size_t buf_len)
{
    size_t len;

    if (buf_len == 0) {
        return 0;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    len = strlen(s_name);
    if (len >= buf_len) {
        len = buf_len - 1;
    }
    memcpy(buf, s_name, len);
    buf[len] = '\0';
    xSemaphoreGive(s_lock);
    return len;
}

uint32_t track_store_total_bytes(void)
{
    size_t total = 0, used = 0;

    if (!s_ready || esp_spiffs_info(TRACK_PARTITION, &total, &used) != ESP_OK) {
        return 0;
    }
    return (uint32_t)total;
}

uint32_t track_store_free_bytes(void)
{
    size_t total = 0, used = 0;

    if (!s_ready || esp_spiffs_info(TRACK_PARTITION, &total, &used) != ESP_OK) {
        return 0;
    }
    return (uint32_t)(total - used);
}

esp_err_t track_store_commit(const char *name, uint32_t size)
{
    FILE *f;

    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    /* SPIFFS rename does not reliably replace an existing object on
     * every version, so remove the old track first. The window where
     * no track exists is tiny and only reached after CRC verification. */
    remove(TRACK_PATH);
    if (rename(TRACK_TMP_PATH, TRACK_PATH) != 0) {
        ESP_LOGE(TAG, "rename %s -> %s failed", TRACK_TMP_PATH, TRACK_PATH);
        return ESP_FAIL;
    }

    f = fopen(TRACK_META_PATH, "wb");
    if (f != NULL) {
        fwrite(name, 1, strlen(name), f);
        fclose(f);
    } else {
        ESP_LOGW(TAG, "meta write failed; track kept without name");
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_has_track = true;
    s_track_size = size;
    strlcpy(s_name, name, sizeof(s_name));
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "Track stored: \"%s\" %lu bytes (free %lu)",
             name, (unsigned long)size,
             (unsigned long)track_store_free_bytes());
    return ESP_OK;
}

void track_store_discard_tmp(void)
{
    if (s_ready) {
        remove(TRACK_TMP_PATH);
    }
}

void track_store_delete_track(void)
{
    if (!s_ready) {
        return;
    }
    remove(TRACK_PATH);
    remove(TRACK_META_PATH);

    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_has_track = false;
    s_track_size = 0;
    s_name[0] = '\0';
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Stored track deleted to make room for transfer");
}
