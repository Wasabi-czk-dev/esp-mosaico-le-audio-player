/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * iPhone -> Mosaico MP3 transfer over a custom GATT service, while the
 * LE Audio central link to the earbuds stays up (dual role).
 *
 * Protocol (fixed, see README for the full table):
 *   Service 9E5A0001-1B2C-4D3E-8F40-4D4F53414943
 *   CTRL    9E5A0002-...  Write / Write Without Response
 *   DATA    9E5A0003-...  Write Without Response, raw MP3 bytes
 *   STATUS  9E5A0004-...  Read + Notify (CCCD)
 *
 * Threading: GATTS/GAP callbacks run on the BTC task and must stay
 * short, so CTRL/DATA writes are copied into a queue and processed by
 * a writer task that owns the temp file, CRC and all STATUS
 * notifications. Queue depth covers the app's 64 KiB un-ACKed window
 * with margin; ACKs are sent once bytes are written to SPIFFS.
 */

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_crc.h"
#include "esp_gatt_common_api.h"
#include "esp_gatts_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "ble_transfer.h"
#include "central.h"
#include "mp3_player.h"
#include "track_store.h"
#include "player_state.h"

#undef TAG /* central.h defines the player-wide LE_PLAYER tag */
#define TAG "BLE_XFER"

/* UUIDs in little-endian wire order (reverse of the canonical text). */
#define UUID128_LE(_last) { 0x43, 0x49, 0x41, 0x53, 0x4F, 0x4D, 0x40, 0x8F, \
                            0x3E, 0x4D, 0x2C, 0x1B, (_last), 0x00, 0x5A, 0x9E }
static const uint8_t s_svc_uuid[16]    = UUID128_LE(0x01);
static const uint8_t s_ctrl_uuid[16]   = UUID128_LE(0x02);
static const uint8_t s_data_uuid[16]   = UUID128_LE(0x03);
static const uint8_t s_status_uuid[16] = UUID128_LE(0x04);

#define GATTS_APP_ID     0x4D50 /* "MP" */
#define ADV_INSTANCE     0
#define CONN_ID_NONE     0xFFFF

/* CTRL commands */
#define CMD_BEGIN 0x01
#define CMD_END   0x02
#define CMD_ABORT 0x03
#define CMD_PLAY  0x04
#define CMD_STOP  0x05
#define CMD_QUERY 0x06

/* STATUS notifications */
#define NTF_ACK    0x10
#define NTF_RESULT 0x11
#define NTF_STATE  0x12
#define NTF_ERROR  0x1F

/* Error codes (NTF_ERROR payload) */
#define ERR_TOO_LARGE   1 /* BEGIN total_size exceeds capacity */
#define ERR_NO_BEGIN    2 /* DATA/END without BEGIN */
#define ERR_STORAGE     3 /* SPIFFS write/commit failure */
#define ERR_NOT_PLAYABLE 4 /* PLAY with no track / undecodable / receiving */
#define ERR_BAD_CMD     5 /* malformed or unknown CTRL command */

#define ACK_EVERY_BYTES   (16u * 1024u)
#define BEGIN_HEADER_LEN  9 /* cmd + u32 size + u32 crc32 */
#define CTRL_MAX_LEN      (BEGIN_HEADER_LEN + TRACK_NAME_MAX)
#define DATA_MAX_LEN      514 /* MTU 517 - 3 */
#define QUEUE_DEPTH       160
#define STORAGE_RESERVE   (64u * 1024u)

typedef enum {
    ITEM_CTRL,
    ITEM_DATA,
    ITEM_DISCONNECT,
} item_kind_t;

typedef struct {
    item_kind_t kind;
    uint16_t len;
    uint8_t data[DATA_MAX_LEN];
} queue_item_t;

/* GATT server state (BTC task + writer task reads). */
static esp_gatt_if_t s_gatts_if = ESP_GATT_IF_NONE;
static uint16_t s_svc_handle;
static uint16_t s_ctrl_handle;
static uint16_t s_data_handle;
static uint16_t s_status_handle;
static uint16_t s_cccd_handle;
static atomic_uint s_phone_conn_id = CONN_ID_NONE;
static atomic_bool s_notify_enabled;
static atomic_bool s_receiving;

/* Advertising state machine (GAP events via central.c hook). */
typedef enum {
    ADV_IDLE,
    ADV_SET_PARAMS,
    ADV_SET_DATA,
    ADV_SET_RSP,
    ADV_STARTING,
    ADV_RUNNING,
} adv_state_t;
static atomic_int s_adv_state = ADV_IDLE;
static bool s_service_started;

static QueueHandle_t s_queue;
static StaticQueue_t s_queue_struct;
static uint8_t *s_queue_storage;

/* Writer-task-owned transfer state. */
static FILE *s_tmp_file;
static uint32_t s_total_size;
static uint32_t s_expected_crc;
static uint32_t s_received;      /* bytes accepted (written, capped) */
static uint32_t s_received_all;  /* bytes seen, including overflow */
static uint32_t s_crc;
static uint32_t s_next_ack;
static char s_incoming_name[TRACK_NAME_MAX + 1];
static bool s_error_sent;        /* throttle repeated DATA errors */

/* ------------------------------------------------------------------ */
/* STATUS notifications                                               */
/* ------------------------------------------------------------------ */

static void send_status(const uint8_t *buf, size_t len, bool retry)
{
    uint16_t conn_id = atomic_load(&s_phone_conn_id);

    if (conn_id == CONN_ID_NONE || !atomic_load(&s_notify_enabled) ||
            s_gatts_if == ESP_GATT_IF_NONE || s_status_handle == 0) {
        return;
    }
    for (int attempt = 0; attempt < (retry ? 20 : 1); attempt++) {
        esp_err_t err = esp_ble_gatts_send_indicate(
            s_gatts_if, conn_id, s_status_handle, len, (uint8_t *)buf,
            false /* notification, no confirmation */);
        if (err == ESP_OK) {
            return;
        }
        /* Congested TX queue: the app's flow control depends on ACKs
         * arriving, so retry briefly instead of dropping them. */
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "STATUS notify dropped (type 0x%02x)", buf[0]);
}

static void notify_ack(uint32_t received)
{
    uint8_t buf[5] = { NTF_ACK,
                       (uint8_t)received, (uint8_t)(received >> 8),
                       (uint8_t)(received >> 16), (uint8_t)(received >> 24) };
    send_status(buf, sizeof(buf), true);
}

static void notify_result(uint8_t result)
{
    uint8_t buf[2] = { NTF_RESULT, result };
    send_status(buf, sizeof(buf), true);
}

static void notify_error(uint8_t code)
{
    uint8_t buf[2] = { NTF_ERROR, code };
    ESP_LOGW(TAG, "Error notify %u", code);
    send_status(buf, sizeof(buf), false);
}

/* Build the [0x12][state][name] packet; returns length. */
static size_t build_state_packet(uint8_t *buf, size_t buf_len)
{
    uint8_t state;
    size_t name_len;

    if (atomic_load(&s_receiving)) {
        state = 2;
    } else if (mp3_player_is_playing()) {
        state = 1;
    } else {
        state = 0;
    }
    buf[0] = NTF_STATE;
    buf[1] = state;
    name_len = track_store_get_name((char *)&buf[2], buf_len - 2);
    return 2 + name_len;
}

static void notify_state_retry(bool retry)
{
    uint8_t buf[2 + TRACK_NAME_MAX + 1];
    size_t len = build_state_packet(buf, sizeof(buf));

    send_status(buf, len, retry);
}

static void notify_state(void)
{
    notify_state_retry(true);
}

static void on_playback_finished(bool error)
{
    if (error) {
        player_state_set_error("MP3を再生できません");
        notify_error(ERR_NOT_PLAYABLE);
    }
    notify_state();
}

/* ------------------------------------------------------------------ */
/* Advertising (legacy PDUs so iOS CoreBluetooth sees us; the service
 * UUID rides in the adv packet, the complete local name in the scan
 * response because both together exceed the 31-byte legacy limit)   */
/* ------------------------------------------------------------------ */

static const uint8_t s_adv_data[] = {
    0x02, 0x01, 0x06,                         /* flags: LE general, no BR/EDR */
    0x11, 0x07,                               /* complete 128-bit UUID list */
    0x43, 0x49, 0x41, 0x53, 0x4F, 0x4D, 0x40, 0x8F,
    0x3E, 0x4D, 0x2C, 0x1B, 0x01, 0x00, 0x5A, 0x9E,
};
static const uint8_t s_scan_rsp_data[] = {
    0x12, 0x09,                               /* complete local name (17) */
    'M', 'o', 's', 'a', 'i', 'c', 'o', ' ',
    'L', 'E', ' ', 'P', 'l', 'a', 'y', 'e', 'r',
};

static void adv_kick(void)
{
    static const esp_ble_gap_ext_adv_params_t params = {
        .type = ESP_BLE_GAP_SET_EXT_ADV_PROP_LEGACY_IND,
        .interval_min = 160,  /* 100 ms */
        .interval_max = 240,  /* 150 ms */
        .channel_map = ADV_CHNL_ALL,
        .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
        .peer_addr_type = BLE_ADDR_TYPE_PUBLIC,
        .filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
        .tx_power = EXT_ADV_TX_PWR_NO_PREFERENCE,
        .primary_phy = ESP_BLE_GAP_PRI_PHY_1M,
        .secondary_phy = ESP_BLE_GAP_PHY_1M,
        .sid = 0,
        .scan_req_notif = false,
    };
    esp_err_t err;

    if (!s_service_started ||
            atomic_load(&s_phone_conn_id) != CONN_ID_NONE) {
        return;
    }
    int expected = ADV_IDLE;
    if (!atomic_compare_exchange_strong(&s_adv_state, &expected,
                                        ADV_SET_PARAMS)) {
        return;
    }
    err = esp_ble_gap_ext_adv_set_params(ADV_INSTANCE, &params);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ext_adv_set_params failed: %s (retrying)",
                 esp_err_to_name(err));
        atomic_store(&s_adv_state, ADV_IDLE);
    }
}

void ble_transfer_gap_event(esp_gap_ble_cb_event_t event,
                            esp_ble_gap_cb_param_t *param)
{
    esp_err_t err;

    switch (event) {
    case ESP_GAP_BLE_EXT_ADV_SET_PARAMS_COMPLETE_EVT:
        if (param->ext_adv_set_params.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGW(TAG, "Adv set params status %d",
                     param->ext_adv_set_params.status);
            atomic_store(&s_adv_state, ADV_IDLE);
            break;
        }
        atomic_store(&s_adv_state, ADV_SET_DATA);
        err = esp_ble_gap_config_ext_adv_data_raw(
            ADV_INSTANCE, sizeof(s_adv_data), s_adv_data);
        if (err != ESP_OK) {
            atomic_store(&s_adv_state, ADV_IDLE);
        }
        break;

    case ESP_GAP_BLE_EXT_ADV_DATA_SET_COMPLETE_EVT:
        if (param->ext_adv_data_set.status != ESP_BT_STATUS_SUCCESS) {
            atomic_store(&s_adv_state, ADV_IDLE);
            break;
        }
        atomic_store(&s_adv_state, ADV_SET_RSP);
        err = esp_ble_gap_config_ext_scan_rsp_data_raw(
            ADV_INSTANCE, sizeof(s_scan_rsp_data), s_scan_rsp_data);
        if (err != ESP_OK) {
            atomic_store(&s_adv_state, ADV_IDLE);
        }
        break;

    case ESP_GAP_BLE_EXT_SCAN_RSP_DATA_SET_COMPLETE_EVT: {
        esp_ble_gap_ext_adv_t adv = { .instance = ADV_INSTANCE,
                                      .duration = 0, .max_events = 0 };
        if (param->scan_rsp_set.status != ESP_BT_STATUS_SUCCESS) {
            atomic_store(&s_adv_state, ADV_IDLE);
            break;
        }
        atomic_store(&s_adv_state, ADV_STARTING);
        err = esp_ble_gap_ext_adv_start(1, &adv);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "ext_adv_start failed: %s (retrying)",
                     esp_err_to_name(err));
            atomic_store(&s_adv_state, ADV_IDLE);
        }
        break;
    }

    case ESP_GAP_BLE_EXT_ADV_START_COMPLETE_EVT:
        if (param->ext_adv_start.status == ESP_BT_STATUS_SUCCESS) {
            atomic_store(&s_adv_state, ADV_RUNNING);
            ESP_LOGI(TAG, "Advertising \"" LOCAL_DEVICE_NAME
                          "\" (transfer service)");
        } else {
            ESP_LOGW(TAG, "Adv start status %d (retrying)",
                     param->ext_adv_start.status);
            atomic_store(&s_adv_state, ADV_IDLE);
        }
        break;

    case ESP_GAP_BLE_EXT_ADV_STOP_COMPLETE_EVT:
        atomic_store(&s_adv_state, ADV_IDLE);
        break;

    case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
        ESP_LOGI(TAG, "Phone conn params: interval %u latency %u timeout %u",
                 param->update_conn_params.conn_int,
                 param->update_conn_params.latency,
                 param->update_conn_params.timeout);
        break;

    case ESP_GAP_BLE_PHY_UPDATE_COMPLETE_EVT:
        ESP_LOGI(TAG, "Phone PHY update: status %d tx %u rx %u",
                 param->phy_update.status, param->phy_update.tx_phy,
                 param->phy_update.rx_phy);
        break;

    default:
        break;
    }
}

/* Retry advertising while it is down (e.g. the controller rejected a
 * start while scanning/connecting to the earbuds). Runs regardless of
 * earbud state: dual-role advertising is the whole point. */
static void adv_retry_cb(void *arg)
{
    (void)arg;
    adv_kick();
}

/* ------------------------------------------------------------------ */
/* Transfer protocol (writer task)                                    */
/* ------------------------------------------------------------------ */

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void abort_receive(bool discard)
{
    if (s_tmp_file != NULL) {
        fclose(s_tmp_file);
        s_tmp_file = NULL;
    }
    if (discard) {
        track_store_discard_tmp();
    }
    atomic_store(&s_receiving, false);
    player_state_set_transfer(false, 0, NULL);
}

static void handle_begin(const uint8_t *data, uint16_t len)
{
    uint32_t total, crc;
    size_t name_len;
    uint32_t free_bytes, limit;

    if (len < BEGIN_HEADER_LEN) {
        notify_error(ERR_BAD_CMD);
        return;
    }
    total = get_le32(&data[1]);
    crc = get_le32(&data[5]);
    name_len = len - BEGIN_HEADER_LEN;
    if (name_len > TRACK_NAME_MAX) {
        name_len = TRACK_NAME_MAX;
    }

    if (!track_store_ready()) {
        notify_error(ERR_STORAGE);
        return;
    }

    /* A re-BEGIN restarts the transfer: drop the partial temp file
     * first so its bytes do not count against the capacity check. */
    if (atomic_load(&s_receiving)) {
        abort_receive(true);
    }

    /* Capacity: hard cap, and what actually fits. The old track is
     * kept during the transfer when it fits alongside; only when it
     * does not is it deleted up front (otherwise a large track could
     * never be replaced by another large track). */
    free_bytes = track_store_free_bytes();
    limit = free_bytes > STORAGE_RESERVE ? free_bytes - STORAGE_RESERVE : 0;
    if (total == 0 || total > TRACK_MAX_BYTES) {
        ESP_LOGW(TAG, "BEGIN rejected: size %lu over cap %lu",
                 (unsigned long)total, (unsigned long)TRACK_MAX_BYTES);
        notify_error(ERR_TOO_LARGE);
        return;
    }
    if (total > limit) {
        uint32_t old_size = track_store_track_size();
        uint32_t limit_after_delete = limit + old_size;

        if (!track_store_has_track() || total > limit_after_delete) {
            ESP_LOGW(TAG, "BEGIN rejected: size %lu, free %lu",
                     (unsigned long)total, (unsigned long)free_bytes);
            notify_error(ERR_TOO_LARGE);
            return;
        }
        ESP_LOGI(TAG, "Deleting old track (%lu bytes) to fit %lu-byte transfer",
                 (unsigned long)old_size, (unsigned long)total);
        mp3_player_stop(); /* closes the file before deletion */
        track_store_delete_track();
    }

    /* New transfer takes priority over playback. */
    mp3_player_stop();
    abort_receive(true); /* discard any previous partial transfer */

    s_tmp_file = fopen(TRACK_TMP_PATH, "wb");
    if (s_tmp_file == NULL) {
        ESP_LOGE(TAG, "Cannot create %s", TRACK_TMP_PATH);
        notify_error(ERR_STORAGE);
        return;
    }

    s_total_size = total;
    s_expected_crc = crc;
    s_received = 0;
    s_received_all = 0;
    s_crc = 0;
    s_next_ack = ACK_EVERY_BYTES;
    s_error_sent = false;
    memcpy(s_incoming_name, &data[BEGIN_HEADER_LEN], name_len);
    s_incoming_name[name_len] = '\0';
    atomic_store(&s_receiving, true);

    player_state_set_transfer(true, 0, s_incoming_name);
    ESP_LOGI(TAG, "BEGIN \"%s\": %lu bytes, crc32 0x%08lx",
             s_incoming_name, (unsigned long)total, (unsigned long)crc);
    notify_ack(0);
    notify_state();
}

static void handle_data(const uint8_t *data, uint16_t len)
{
    uint32_t writable;

    if (!atomic_load(&s_receiving) || s_tmp_file == NULL) {
        if (!s_error_sent) {
            s_error_sent = true;
            notify_error(ERR_NO_BEGIN);
        }
        return;
    }

    s_received_all += len;
    /* Bytes past the announced total are counted (END will report a
     * size mismatch) but not written, so a buggy/hostile sender
     * cannot fill the filesystem. */
    writable = len;
    if (s_received + writable > s_total_size) {
        writable = s_total_size > s_received ? s_total_size - s_received : 0;
    }
    if (writable > 0) {
        if (fwrite(data, 1, writable, s_tmp_file) != writable) {
            ESP_LOGE(TAG, "SPIFFS write failed at %lu bytes",
                     (unsigned long)s_received);
            abort_receive(true);
            notify_error(ERR_STORAGE);
            notify_state();
            return;
        }
        s_crc = esp_crc32_le(s_crc, data, writable);
        s_received += writable;
    }

    if (s_received >= s_next_ack) {
        s_next_ack = (s_received / ACK_EVERY_BYTES + 1) * ACK_EVERY_BYTES;
        notify_ack(s_received);
        if (s_total_size > 0) {
            player_state_set_transfer(
                true, (int)((uint64_t)s_received * 100 / s_total_size),
                s_incoming_name);
        }
    }
}

static void handle_end(void)
{
    if (!atomic_load(&s_receiving) || s_tmp_file == NULL) {
        notify_error(ERR_NO_BEGIN);
        return;
    }

    fclose(s_tmp_file);
    s_tmp_file = NULL;
    atomic_store(&s_receiving, false);
    player_state_set_transfer(false, 100, s_incoming_name);

    if (s_received_all != s_total_size || s_received != s_total_size) {
        player_state_set_error("転送サイズ不一致");
        ESP_LOGW(TAG, "END size mismatch: got %lu (written %lu), want %lu",
                 (unsigned long)s_received_all, (unsigned long)s_received,
                 (unsigned long)s_total_size);
        track_store_discard_tmp();
        notify_result(2);
        notify_state();
        return;
    }
    if (s_crc != s_expected_crc) {
        player_state_set_error("転送CRC不一致");
        ESP_LOGW(TAG, "END CRC mismatch: got 0x%08lx, want 0x%08lx",
                 (unsigned long)s_crc, (unsigned long)s_expected_crc);
        track_store_discard_tmp();
        notify_result(1);
        notify_state();
        return;
    }

    if (track_store_commit(s_incoming_name, s_total_size) != ESP_OK) {
        track_store_discard_tmp();
        notify_error(ERR_STORAGE);
        notify_state();
        return;
    }

    notify_result(0);
    /* Auto-play the fresh track. */
    if (mp3_player_play() != ESP_OK) {
        notify_error(ERR_NOT_PLAYABLE);
    }
    notify_state();
}

static void handle_ctrl(const uint8_t *data, uint16_t len)
{
    if (len == 0) {
        notify_error(ERR_BAD_CMD);
        return;
    }
    switch (data[0]) {
    case CMD_BEGIN:
        handle_begin(data, len);
        break;
    case CMD_END:
        handle_end();
        break;
    case CMD_ABORT:
        if (atomic_load(&s_receiving)) {
            ESP_LOGI(TAG, "Transfer aborted by app at %lu/%lu bytes",
                     (unsigned long)s_received,
                     (unsigned long)s_total_size);
            abort_receive(true);
        }
        notify_state();
        break;
    case CMD_PLAY:
        if (atomic_load(&s_receiving)) {
            notify_error(ERR_NOT_PLAYABLE);
        } else if (mp3_player_play() != ESP_OK) {
            notify_error(ERR_NOT_PLAYABLE);
        }
        notify_state();
        break;
    case CMD_STOP:
        /* During a receive, playback is already stopped; STOP must
         * not cancel the transfer (that is ABORT's job). */
        if (!atomic_load(&s_receiving)) {
            mp3_player_stop();
        }
        notify_state();
        break;
    case CMD_QUERY:
        notify_state();
        break;
    default:
        ESP_LOGW(TAG, "Unknown CTRL command 0x%02x", data[0]);
        notify_error(ERR_BAD_CMD);
        break;
    }
}

static void writer_task(void *arg)
{
    queue_item_t item;

    (void)arg;
    for (;;) {
        if (xQueueReceive(s_queue, &item, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (item.kind) {
        case ITEM_CTRL:
            handle_ctrl(item.data, item.len);
            break;
        case ITEM_DATA:
            handle_data(item.data, item.len);
            break;
        case ITEM_DISCONNECT:
            /* Partial file is discarded; the app restarts from BEGIN
             * after reconnecting. Queued DATA ahead of this item was
             * already written and is thrown away with the file. */
            if (atomic_load(&s_receiving)) {
                ESP_LOGW(TAG, "Phone disconnected mid-transfer at %lu/%lu; "
                              "discarding partial file",
                         (unsigned long)s_received,
                         (unsigned long)s_total_size);
                abort_receive(true);
            }
            break;
        }
    }
}

static void enqueue(item_kind_t kind, const uint8_t *data, uint16_t len)
{
    queue_item_t item;

    if (s_queue == NULL || len > DATA_MAX_LEN) {
        return;
    }
    item.kind = kind;
    item.len = len;
    if (len > 0) {
        memcpy(item.data, data, len);
    }
    if (xQueueSend(s_queue, &item, 0) != pdTRUE) {
        /* Should not happen within the app's 64 KiB window; a dropped
         * DATA chunk surfaces as CRC/size mismatch at END and the app
         * retries the transfer. */
        ESP_LOGW(TAG, "Transfer queue full, dropping item kind %d len %u",
                 kind, len);
    }
}

/* ------------------------------------------------------------------ */
/* GATT server callbacks (BTC task)                                   */
/* ------------------------------------------------------------------ */

static void add_char(uint16_t svc_handle, const uint8_t uuid[16],
                     esp_gatt_char_prop_t prop, esp_gatt_perm_t perm)
{
    esp_bt_uuid_t char_uuid = { .len = ESP_UUID_LEN_128 };
    esp_attr_value_t val = { .attr_max_len = DATA_MAX_LEN,
                             .attr_len = 0, .attr_value = NULL };
    esp_attr_control_t ctrl = { .auto_rsp = ESP_GATT_RSP_BY_APP };

    memcpy(char_uuid.uuid.uuid128, uuid, 16);
    esp_err_t err = esp_ble_gatts_add_char(svc_handle, &char_uuid, perm,
                                           prop, &val, &ctrl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "add_char failed: %s", esp_err_to_name(err));
    }
}

static void gatts_event_handler(esp_gatts_cb_event_t event,
                                esp_gatt_if_t gatts_if,
                                esp_ble_gatts_cb_param_t *param)
{
    switch (event) {
    case ESP_GATTS_REG_EVT: {
        esp_gatt_srvc_id_t svc_id = { .is_primary = true,
                                      .id = { .inst_id = 0,
                                              .uuid = { .len = ESP_UUID_LEN_128 } } };
        if (param->reg.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "GATTS register failed, status %d", param->reg.status);
            return;
        }
        s_gatts_if = gatts_if;
        memcpy(svc_id.id.uuid.uuid.uuid128, s_svc_uuid, 16);
        /* svc + 3*(decl+value) + CCCD = 8 handles; ask for 10. */
        esp_ble_gatts_create_service(gatts_if, &svc_id, 10);
        break;
    }

    case ESP_GATTS_CREATE_EVT:
        if (param->create.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Create service failed, status %d",
                     param->create.status);
            return;
        }
        s_svc_handle = param->create.service_handle;
        add_char(s_svc_handle, s_ctrl_uuid,
                 ESP_GATT_CHAR_PROP_BIT_WRITE |
                     ESP_GATT_CHAR_PROP_BIT_WRITE_NR,
                 ESP_GATT_PERM_WRITE);
        break;

    case ESP_GATTS_ADD_CHAR_EVT: {
        const uint8_t *uuid = param->add_char.char_uuid.uuid.uuid128;

        if (param->add_char.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Add char failed, status %d", param->add_char.status);
            return;
        }
        if (memcmp(uuid, s_ctrl_uuid, 16) == 0) {
            s_ctrl_handle = param->add_char.attr_handle;
            add_char(s_svc_handle, s_data_uuid,
                     ESP_GATT_CHAR_PROP_BIT_WRITE_NR, ESP_GATT_PERM_WRITE);
        } else if (memcmp(uuid, s_data_uuid, 16) == 0) {
            s_data_handle = param->add_char.attr_handle;
            add_char(s_svc_handle, s_status_uuid,
                     ESP_GATT_CHAR_PROP_BIT_READ |
                         ESP_GATT_CHAR_PROP_BIT_NOTIFY,
                     ESP_GATT_PERM_READ);
        } else if (memcmp(uuid, s_status_uuid, 16) == 0) {
            esp_bt_uuid_t cccd_uuid = { .len = ESP_UUID_LEN_16,
                                        .uuid = { .uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG } };
            static uint8_t cccd_value[2] = { 0x00, 0x00 };
            esp_attr_value_t val = { .attr_max_len = 2, .attr_len = 2,
                                     .attr_value = cccd_value };
            esp_attr_control_t ctrl = { .auto_rsp = ESP_GATT_RSP_BY_APP };

            s_status_handle = param->add_char.attr_handle;
            esp_ble_gatts_add_char_descr(s_svc_handle, &cccd_uuid,
                                         ESP_GATT_PERM_READ |
                                             ESP_GATT_PERM_WRITE,
                                         &val, &ctrl);
        }
        break;
    }

    case ESP_GATTS_ADD_CHAR_DESCR_EVT:
        if (param->add_char_descr.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Add CCCD failed, status %d",
                     param->add_char_descr.status);
            return;
        }
        s_cccd_handle = param->add_char_descr.attr_handle;
        esp_ble_gatts_start_service(s_svc_handle);
        break;

    case ESP_GATTS_START_EVT:
        if (param->start.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Start service failed, status %d",
                     param->start.status);
            return;
        }
        s_service_started = true;
        ESP_LOGI(TAG, "Transfer service started (ctrl %u data %u status %u)",
                 s_ctrl_handle, s_data_handle, s_status_handle);
        adv_kick();
        break;

    case ESP_GATTS_CONNECT_EVT: {
        esp_ble_conn_update_params_t conn_params;
        uint16_t existing = atomic_load(&s_phone_conn_id);

        /* link_role 0 = master: that is the earbuds ACL, which every
         * GATTS app observes. Only slave-role links are the phone. */
        if (param->connect.link_role != 1) {
            break;
        }
        if (existing != CONN_ID_NONE && existing != param->connect.conn_id) {
            ESP_LOGW(TAG, "Second phone connection; disconnecting it");
            esp_ble_gap_disconnect(param->connect.remote_bda);
            break;
        }
        atomic_store(&s_phone_conn_id, param->connect.conn_id);
        atomic_store(&s_notify_enabled, false);
        /* Advertising stops by itself on a legacy connectable set. */
        atomic_store(&s_adv_state, ADV_IDLE);
        player_state_set_phone_connected(true);
        ESP_LOGI(TAG, "Phone connected: conn_id %u handle %u",
                 param->connect.conn_id, param->connect.conn_handle);

        /* Prefer 2M PHY and a short connection interval for transfer
         * throughput; iOS decides what it actually grants. */
        esp_ble_gap_set_preferred_phy(param->connect.remote_bda, 0,
                                      ESP_BLE_GAP_PHY_2M_PREF_MASK,
                                      ESP_BLE_GAP_PHY_2M_PREF_MASK, 0);
        memcpy(conn_params.bda, param->connect.remote_bda,
               sizeof(esp_bd_addr_t));
        conn_params.min_int = 12;  /* 15 ms */
        conn_params.max_int = 24;  /* 30 ms */
        conn_params.latency = 0;
        conn_params.timeout = 400; /* 4 s */
        esp_ble_gap_update_conn_params(&conn_params);
        break;
    }

    case ESP_GATTS_DISCONNECT_EVT:
        if (param->disconnect.conn_id != atomic_load(&s_phone_conn_id)) {
            break; /* earbuds or stray link: not ours */
        }
        player_state_set_phone_connected(false);
        ESP_LOGI(TAG, "Phone disconnected, reason 0x%02x",
                 param->disconnect.reason);
        atomic_store(&s_phone_conn_id, CONN_ID_NONE);
        atomic_store(&s_notify_enabled, false);
        /* The adv set stopped when the phone connected, whatever the
         * state machine last recorded; force a fresh start. */
        atomic_store(&s_adv_state, ADV_IDLE);
        enqueue(ITEM_DISCONNECT, NULL, 0);
        adv_kick();
        break;

    case ESP_GATTS_MTU_EVT:
        if (param->mtu.conn_id == atomic_load(&s_phone_conn_id)) {
            ESP_LOGI(TAG, "Phone MTU %u", param->mtu.mtu);
        }
        break;

    case ESP_GATTS_READ_EVT: {
        esp_gatt_rsp_t rsp = {0};

        if (param->read.handle == s_status_handle &&
                param->read.conn_id == atomic_load(&s_phone_conn_id)) {
            uint8_t packet[2 + TRACK_NAME_MAX + 1];
            size_t packet_len = build_state_packet(packet, sizeof(packet));
            uint16_t offset = param->read.offset;

            if (offset > packet_len) {
                offset = packet_len;
            }
            rsp.attr_value.len = packet_len - offset;
            memcpy(rsp.attr_value.value, &packet[offset],
                   rsp.attr_value.len);
            rsp.attr_value.handle = s_status_handle;
            rsp.attr_value.offset = offset;
            esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                                        param->read.trans_id, ESP_GATT_OK,
                                        &rsp);
        } else if (param->read.need_rsp) {
            esp_ble_gatts_send_response(gatts_if, param->read.conn_id,
                                        param->read.trans_id,
                                        ESP_GATT_READ_NOT_PERMIT, NULL);
        }
        break;
    }

    case ESP_GATTS_WRITE_EVT: {
        uint16_t handle = param->write.handle;

        if (param->write.conn_id == atomic_load(&s_phone_conn_id) &&
                !param->write.is_prep) {
            if (handle == s_ctrl_handle) {
                enqueue(ITEM_CTRL, param->write.value, param->write.len);
            } else if (handle == s_data_handle) {
                enqueue(ITEM_DATA, param->write.value, param->write.len);
            } else if (handle == s_cccd_handle && param->write.len >= 2) {
                bool enable = (param->write.value[0] & 0x01) != 0;
                atomic_store(&s_notify_enabled, enable);
                ESP_LOGI(TAG, "STATUS notifications %s",
                         enable ? "enabled" : "disabled");
                if (enable) {
                    /* "On connect" state notification: the earliest
                     * it can actually be delivered is CCCD enable.
                     * No retry loop here: this is the BTC task. */
                    notify_state_retry(false);
                }
            }
        }
        if (param->write.need_rsp) {
            esp_ble_gatts_send_response(gatts_if, param->write.conn_id,
                                        param->write.trans_id, ESP_GATT_OK,
                                        NULL);
        }
        break;
    }

    case ESP_GATTS_EXEC_WRITE_EVT:
        /* Prepared (long) writes are not part of the protocol; the
         * app writes CTRL/DATA within one MTU. Acknowledge so the
         * peer is not left hanging. */
        esp_ble_gatts_send_response(gatts_if, param->exec_write.conn_id,
                                    param->exec_write.trans_id,
                                    ESP_GATT_OK, NULL);
        break;

    default:
        break;
    }
}

esp_err_t ble_transfer_init(void)
{
    esp_err_t err;
    esp_timer_handle_t retry_timer;
    const esp_timer_create_args_t retry_args = {
        .callback = adv_retry_cb,
        .name = "xfer_adv_retry",
    };

    s_queue_storage = heap_caps_malloc(
        QUEUE_DEPTH * sizeof(queue_item_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_queue_storage == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_queue = xQueueCreateStatic(QUEUE_DEPTH, sizeof(queue_item_t),
                                 s_queue_storage, &s_queue_struct);
    if (s_queue == NULL) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(writer_task, "ble_xfer_wr", 6144, NULL, 6, NULL) !=
            pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    mp3_player_set_finished_cb(on_playback_finished);

    /* Largest ATT MTU; also applies to the earbuds GATTC link, which
     * is fine (LE Audio requires >= 64 and negotiates down). */
    err = esp_ble_gatt_set_local_mtu(517);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_local_mtu(517) failed: %s", esp_err_to_name(err));
    }

    err = esp_ble_gatts_register_callback(gatts_event_handler);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GATTS callback register failed: %s",
                 esp_err_to_name(err));
        return err;
    }
    err = esp_ble_gatts_app_register(GATTS_APP_ID);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GATTS app register failed: %s", esp_err_to_name(err));
        return err;
    }

    if (esp_timer_create(&retry_args, &retry_timer) == ESP_OK) {
        esp_timer_start_periodic(retry_timer, 3 * 1000 * 1000);
    }
    return ESP_OK;
}
