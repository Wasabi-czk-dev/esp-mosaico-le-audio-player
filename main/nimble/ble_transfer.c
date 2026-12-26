/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * NimBLE stub: the iPhone MP3 transfer service is Bluedroid-only.
 * Stored-track playback (mp3_player) is host-independent, but with
 * NimBLE there is no way to transfer a track in or control playback.
 */

#include "esp_log.h"

#include "ble_transfer.h"
#include "central.h"

esp_err_t ble_transfer_init(void)
{
    ESP_LOGW(TAG, "BLE MP3 transfer is Bluedroid-only; "
                  "disabled in this NimBLE build");
    return ESP_ERR_NOT_SUPPORTED;
}
