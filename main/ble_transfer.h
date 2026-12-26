/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * BLE MP3 transfer from the iPhone app (GATT server / peripheral
 * role), running alongside the LE Audio central connection to the
 * earbuds. Protocol is fixed; see README "BLE MP3転送".
 *
 * Bluedroid only: the NimBLE build links a stub that logs and does
 * nothing (stored-track playback still works there, but there is no
 * way to transfer a track in).
 */

#pragma once

#include "esp_err.h"
#include "sdkconfig.h"

#if CONFIG_BT_BLUEDROID_ENABLED
#include "esp_gap_ble_api.h"
#endif

/*
 * Register the GATT service, set local MTU 517 and start advertising
 * (service UUID + "Mosaico LE Player"). Call once from app_main after
 * the BLE host and LE Audio stack are up, before scanning starts.
 */
esp_err_t ble_transfer_init(void);

#if CONFIG_BT_BLUEDROID_ENABLED
/*
 * GAP event hook. The single GAP callback is owned by
 * bluedroid/central.c, which forwards every event it does not handle
 * itself (advertising set/start completion etc.) here.
 */
void ble_transfer_gap_event(esp_gap_ble_cb_event_t event,
                            esp_ble_gap_cb_param_t *param);
#endif
