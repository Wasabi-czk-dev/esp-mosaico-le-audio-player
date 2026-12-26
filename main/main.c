/*
 * SPDX-FileCopyrightText: 2021-2024 Nordic Semiconductor ASA
 * SPDX-FileContributor: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include "nvs_flash.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "esp_system.h"

#include "ble_transfer.h"
#include "central.h"
#include "mp3_player.h"
#include "track_store.h"
#include "player_config.h"
#include "stream_tx.h"
#include "player_state.h"
#if CONFIG_PLAYER_UI_ENABLE
#include "ui.h"
#include "screenshot.h"
#endif

/* Optional advertised-name filter (menuconfig). Empty = connect to the
 * first connectable LE Audio (ASCS/PACS) advertiser found. */
#define TARGET_DEVICE_NAME      CONFIG_PLAYER_TARGET_NAME
#define TARGET_DEVICE_NAME_LEN  (sizeof(TARGET_DEVICE_NAME) - 1)

#define CONN_HANDLE_INIT        0xFFFF

#define ASCS_RSP_NONE           (0b00)
#define ASCS_RSP_SUCCESS        (0b01)
#define ASCS_RSP_FAILURE        (0b10)
#define ASCS_RSP_CONNECT        (0b11)

static uint16_t default_conn_handle = CONN_HANDLE_INIT;
static bool sec_done;
static bool disc_completed;
static bool mtu_exchanged;

/* One preset per channel location: sink #0 = front-left, sink #1 =
 * front-right, so a stereo pair of ASEs is configured as L/R instead
 * of both claiming front-left (upstream example behaviour). */
PLAYER_PRESET_DEFINE(preset_left, ESP_BLE_AUDIO_LOCATION_FRONT_LEFT);
PLAYER_PRESET_DEFINE(preset_right, ESP_BLE_AUDIO_LOCATION_FRONT_RIGHT);

static esp_ble_audio_bap_lc3_preset_t *sink_preset(size_t index)
{
    return (index == 0) ? &preset_left : &preset_right;
}

static struct audio_sink {
    uint8_t configured : 2;
    uint8_t qos_set : 2;
    uint8_t enabled : 2;
    uint8_t connected : 2;
    esp_ble_audio_bap_stream_t stream;
    esp_ble_audio_bap_ep_t *ep;
} sinks[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT];

static struct audio_source {
    uint8_t configured : 2;
    uint8_t qos_set : 2;
    uint8_t enabled : 2;
    uint8_t connected : 2;
    esp_ble_audio_bap_stream_t stream;
    esp_ble_audio_bap_ep_t *ep;
} sources[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT];

static esp_ble_audio_bap_stream_t *streams[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT +
                                           CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT];

static esp_ble_audio_bap_unicast_group_t *unicast_group;

static size_t configured_sink_stream_count;
static size_t configured_source_stream_count;
#define configured_stream_count (configured_sink_stream_count + configured_source_stream_count)

/* Number of streams that have entered codec-configured (ops.configured).
 * CP config ACK can arrive while the EP is still idle; QoS must wait for this.
 */
static size_t codec_configured_count;
static bool all_config_acked;

static struct stream_pair_state {
    esp_ble_audio_bap_stream_t *sink_stream;
    esp_ble_audio_bap_stream_t *source_stream;
} stream_pairs[MAX(ARRAY_SIZE(sinks), ARRAY_SIZE(sources))];
static size_t stream_pair_count;

static void reset_stream_pair_state(void)
{
    stream_pair_count = 0;

    for (size_t i = 0; i < ARRAY_SIZE(stream_pairs); i++) {
        stream_pairs[i].sink_stream = NULL;
        stream_pairs[i].source_stream = NULL;
    }
}

static void update_stream_pair_state(void)
{
    stream_pair_count = MAX(configured_sink_stream_count, configured_source_stream_count);

    for (size_t i = 0; i < ARRAY_SIZE(stream_pairs); i++) {
        stream_pairs[i].sink_stream = NULL;
        stream_pairs[i].source_stream = NULL;
    }

    for (size_t i = 0; i < stream_pair_count; i++) {
        if (i < configured_sink_stream_count) {
            stream_pairs[i].sink_stream = streams[i];
        } else {
            stream_pairs[i].sink_stream = NULL;
        }

        if (i < configured_source_stream_count) {
            stream_pairs[i].source_stream = streams[i + configured_sink_stream_count];
        } else {
            stream_pairs[i].source_stream = NULL;
        }
    }
}

static int get_stream_pair_index(const esp_ble_audio_bap_stream_t *stream)
{
    if (stream == NULL) {
        return -1;
    }

    for (size_t i = 0; i < stream_pair_count; i++) {
        if (stream_pairs[i].sink_stream == stream ||
                stream_pairs[i].source_stream == stream) {
            return (int)i;
        }
    }

    return -1;
}

static esp_ble_audio_bap_stream_t *get_paired_stream(const esp_ble_audio_bap_stream_t *stream)
{
    int pair_index = get_stream_pair_index(stream);

    if (pair_index < 0) {
        return NULL;
    }

    if (stream_pairs[pair_index].sink_stream == stream) {
        return stream_pairs[pair_index].source_stream;
    }

    if (stream_pairs[pair_index].source_stream == stream) {
        return stream_pairs[pair_index].sink_stream;
    }

    return NULL;
}

static bool streams_are_same_pair(const esp_ble_audio_bap_stream_t *stream_a,
                                  const esp_ble_audio_bap_stream_t *stream_b)
{
    int pair_a = get_stream_pair_index(stream_a);
    int pair_b = get_stream_pair_index(stream_b);

    return pair_a >= 0 && pair_b >= 0 && pair_a == pair_b;
}

static void reset_stream_state(void)
{
    configured_sink_stream_count = 0;
    configured_source_stream_count = 0;
    codec_configured_count = 0;
    all_config_acked = false;

    reset_stream_pair_state();

    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        esp_ble_audio_bap_stream_ops_t *ops = sinks[i].stream.ops;

        memset(&sinks[i].stream, 0, sizeof(sinks[i].stream));
        sinks[i].stream.ops = ops;

        sinks[i].configured = ASCS_RSP_NONE;
        sinks[i].qos_set = ASCS_RSP_NONE;
        sinks[i].enabled = ASCS_RSP_NONE;
        sinks[i].connected = ASCS_RSP_NONE;
        sinks[i].ep = NULL;
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        esp_ble_audio_bap_stream_ops_t *ops = sources[i].stream.ops;

        memset(&sources[i].stream, 0, sizeof(sources[i].stream));
        sources[i].stream.ops = ops;

        sources[i].configured = ASCS_RSP_NONE;
        sources[i].qos_set = ASCS_RSP_NONE;
        sources[i].enabled = ASCS_RSP_NONE;
        sources[i].connected = ASCS_RSP_NONE;
        sources[i].ep = NULL;
    }

    for (size_t i = 0; i < ARRAY_SIZE(streams); i++) {
        streams[i] = NULL;
    }
}

static bool stream_is_sink(const esp_ble_audio_bap_stream_t *stream)
{
    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (&sinks[i].stream == stream) {
            return true;
        }
    }

    return false;
}

static const char *dir_str(esp_ble_audio_dir_t dir)
{
    return dir == ESP_BLE_AUDIO_DIR_SINK ? "SNK" : "SRC";
}

static const char *stream_dir_str(const esp_ble_audio_bap_stream_t *stream)
{
    return stream_is_sink(stream) ? "SNK" : "SRC";
}

static int stream_index(const esp_ble_audio_bap_stream_t *stream)
{
    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (&sinks[i].stream == stream) {
            return (int)i;
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (&sources[i].stream == stream) {
            return (int)i;
        }
    }
    return -1;
}

static int discover_sinks(void)
{
    int err;

    err = esp_ble_audio_bap_unicast_client_discover(default_conn_handle, ESP_BLE_AUDIO_DIR_SINK);
    if (err) {
        ESP_LOGE(TAG, "[SNK] Discover failed, err %d", err);
        return err;
    }

    ESP_LOGI(TAG, "[SNK] Discovering...");

    return 0;
}

static int discover_sources(void)
{
    int err;

    err = esp_ble_audio_bap_unicast_client_discover(default_conn_handle, ESP_BLE_AUDIO_DIR_SOURCE);
    if (err) {
        ESP_LOGE(TAG, "[SRC] Discover failed, err %d", err);
        return err;
    }

    ESP_LOGI(TAG, "[SRC] Discovering...");

    return 0;
}

static bool configure_stream(void)
{
    int err;

    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].ep == NULL || sinks[i].configured != ASCS_RSP_NONE) {
            continue;
        }

        err = esp_ble_audio_bap_stream_config(default_conn_handle,
                                              &sinks[i].stream, sinks[i].ep,
                                              &sink_preset(i)->codec_cfg);
        if (err) {
            ESP_LOGE(TAG, "[SNK #%zu] Config request failed, err %d", i, err);

            sinks[i].configured = ASCS_RSP_FAILURE;
            /* Try to configure the next sink stream */
            continue;
        }

        return false;
    }

#if CONFIG_PLAYER_CONFIGURE_SOURCE
    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].ep == NULL || sources[i].configured != ASCS_RSP_NONE) {
            continue;
        }

        err = esp_ble_audio_bap_stream_config(default_conn_handle,
                                              &sources[i].stream, sources[i].ep,
                                              &preset_left.codec_cfg);
        if (err) {
            ESP_LOGE(TAG, "[SRC #%zu] Config request failed, err %d", i, err);

            sources[i].configured = ASCS_RSP_FAILURE;
            /* Try to configure the next source stream */
            continue;
        }

        return false;
    }
#endif /* CONFIG_PLAYER_CONFIGURE_SOURCE */

    return true;
}

static void stream_configured(esp_ble_audio_bap_stream_t *stream, bool success)
{
    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].configured == ASCS_RSP_NONE &&
                &sinks[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SNK #%zu] Configured", i);
                sinks[i].configured = ASCS_RSP_SUCCESS;
                configured_sink_stream_count++;
            } else {
                ESP_LOGE(TAG, "[SNK #%zu] Configure failed", i);
                sinks[i].configured = ASCS_RSP_FAILURE;
            }
            return;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_NONE &&
                &sources[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SRC #%zu] Configured", i);
                sources[i].configured = ASCS_RSP_SUCCESS;
                configured_source_stream_count++;
            } else {
                ESP_LOGE(TAG, "[SRC #%zu] Configure failed", i);
                sources[i].configured = ASCS_RSP_FAILURE;
            }
            return;
        }
    }

    ESP_LOGW(TAG, "No matching stream for configured callback");
}

static int create_group(void)
{
    const size_t params_count = MAX(configured_sink_stream_count, configured_source_stream_count);
    esp_ble_audio_bap_unicast_group_stream_param_t stream_params[configured_stream_count];
    esp_ble_audio_bap_unicast_group_stream_pair_param_t pair_params[params_count];
    esp_ble_audio_bap_unicast_group_param_t group_param = {0};
    int err;

    for (size_t i = 0; i < configured_stream_count; i++) {
        stream_params[i].stream = streams[i];
        stream_params[i].qos = &preset_left.qos; /* same QoS for L/R */
    }

    update_stream_pair_state();

    for (size_t i = 0; i < params_count; i++) {
        if (i < configured_sink_stream_count) {
            pair_params[i].tx_param = &stream_params[i];
        } else {
            pair_params[i].tx_param = NULL;
        }

        if (i < configured_source_stream_count) {
            pair_params[i].rx_param = &stream_params[i + configured_sink_stream_count];
        } else {
            pair_params[i].rx_param = NULL;
        }

        ESP_LOGI(TAG, "Pair[%zu]: SNK=%s SRC=%s", i,
                 stream_pairs[i].sink_stream ? "yes" : "-",
                 stream_pairs[i].source_stream ? "yes" : "-");
    }

    group_param.params = pair_params;
    group_param.params_count = params_count;
    group_param.packing = ESP_BLE_ISO_PACKING_SEQUENTIAL;

    err = esp_ble_audio_bap_unicast_group_create(&group_param, &unicast_group);
    if (err) {
        ESP_LOGE(TAG, "Failed to create unicast group, err %d", err);
        return err;
    }

    ESP_LOGI(TAG, "Unicast group created (%zu pair(s))", params_count);

    return 0;
}

static int set_stream_qos(void)
{
    int err;

    err = esp_ble_audio_bap_stream_qos(default_conn_handle, unicast_group);
    if (err) {
        ESP_LOGE(TAG, "Failed to setup QoS, err %d", err);
        return err;
    }

    return 0;
}

static void try_create_group_and_qos(void)
{
    uint8_t stream_count = 0;
    int err;

    /* Wait until every successful Config CP has a matching ASE state
     * notification (ops.configured → EP codec-configured). Calling
     * qos from config_cb alone races the last stream still in idle.
     */
    if (!all_config_acked || unicast_group != NULL) {
        return;
    }

    if (configured_stream_count == 0) {
        ESP_LOGW(TAG, "No streams were configured");
        return;
    }

    if (codec_configured_count < configured_stream_count) {
        return;
    }

    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].configured == ASCS_RSP_SUCCESS) {
            streams[stream_count++] = &sinks[i].stream;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_SUCCESS) {
            streams[stream_count++] = &sources[i].stream;
        }
    }

    err = create_group();
    if (err) {
        return;
    }

    err = set_stream_qos();
    if (err) {
        return;
    }
}

static void stream_qos_set(esp_ble_audio_bap_stream_t *stream, bool success)
{
    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].configured == ASCS_RSP_SUCCESS &&
                sinks[i].qos_set == ASCS_RSP_NONE &&
                &sinks[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SNK #%zu] QoS set", i);
                sinks[i].qos_set = ASCS_RSP_SUCCESS;
            } else {
                ESP_LOGE(TAG, "[SNK #%zu] QoS set failed", i);
                sinks[i].qos_set = ASCS_RSP_FAILURE;
            }
            return;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_SUCCESS &&
                sources[i].qos_set == ASCS_RSP_NONE &&
                &sources[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SRC #%zu] QoS set", i);
                sources[i].qos_set = ASCS_RSP_SUCCESS;
            } else {
                ESP_LOGE(TAG, "[SRC #%zu] QoS set failed", i);
                sources[i].qos_set = ASCS_RSP_FAILURE;
            }
            return;
        }
    }

    ESP_LOGW(TAG, "No matching stream for QoS callback");
}

static bool is_all_stream_qos_set(void)
{
    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].configured == ASCS_RSP_SUCCESS &&
                sinks[i].qos_set == ASCS_RSP_NONE) {
            return false;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_SUCCESS &&
                sources[i].qos_set == ASCS_RSP_NONE) {
            return false;
        }
    }

    return true;
}

static bool enable_stream(void)
{
    int err;

    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].configured == ASCS_RSP_SUCCESS &&
                sinks[i].qos_set == ASCS_RSP_SUCCESS &&
                sinks[i].enabled == ASCS_RSP_NONE) {
            err = esp_ble_audio_bap_stream_enable(&sinks[i].stream,
                                                  sink_preset(i)->codec_cfg.meta,
                                                  sink_preset(i)->codec_cfg.meta_len);
            if (err) {
                ESP_LOGE(TAG, "[SNK #%zu] Enable request failed, err %d", i, err);

                sinks[i].enabled = ASCS_RSP_FAILURE;
                /* Try to enable the next sink stream */
                continue;
            }

            return false;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_SUCCESS &&
                sources[i].qos_set == ASCS_RSP_SUCCESS &&
                sources[i].enabled == ASCS_RSP_NONE) {
            err = esp_ble_audio_bap_stream_enable(&sources[i].stream,
                                                  preset_left.codec_cfg.meta,
                                                  preset_left.codec_cfg.meta_len);
            if (err) {
                ESP_LOGE(TAG, "[SRC #%zu] Enable request failed, err %d", i, err);

                sources[i].enabled = ASCS_RSP_FAILURE;
                /* Try to enable the next source stream */
                continue;
            }

            return false;
        }
    }

    return true;
}

static void stream_enabled(esp_ble_audio_bap_stream_t *stream, bool success)
{
    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].configured == ASCS_RSP_SUCCESS &&
                sinks[i].qos_set == ASCS_RSP_SUCCESS &&
                sinks[i].enabled == ASCS_RSP_NONE &&
                &sinks[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SNK #%zu] Enabled", i);
                sinks[i].enabled = ASCS_RSP_SUCCESS;
            } else {
                ESP_LOGE(TAG, "[SNK #%zu] Enable failed", i);
                sinks[i].enabled = ASCS_RSP_FAILURE;
            }
            return;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_SUCCESS &&
                sources[i].qos_set == ASCS_RSP_SUCCESS &&
                sources[i].enabled == ASCS_RSP_NONE &&
                &sources[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SRC #%zu] Enabled", i);
                sources[i].enabled = ASCS_RSP_SUCCESS;
            } else {
                ESP_LOGE(TAG, "[SRC #%zu] Enable failed", i);
                sources[i].enabled = ASCS_RSP_FAILURE;
            }
            return;
        }
    }

    ESP_LOGW(TAG, "No matching stream for enable callback");
}

static int connect_stream(void)
{
    int err;

    for (size_t i = 0; i < stream_pair_count; i++) {
        esp_ble_audio_bap_stream_t *sink_stream = stream_pairs[i].sink_stream;
        esp_ble_audio_bap_stream_t *source_stream = stream_pairs[i].source_stream;
        esp_ble_audio_bap_stream_t *stream = NULL;
        bool sink_ready = false;
        bool source_ready = false;
        int sink_index = -1;
        int source_index = -1;

        for (size_t j = 0; j < ARRAY_SIZE(sinks); j++) {
            if (&sinks[j].stream == sink_stream) {
                sink_index = (int)j;
                sink_ready = (sinks[j].configured == ASCS_RSP_SUCCESS &&
                              sinks[j].qos_set == ASCS_RSP_SUCCESS &&
                              sinks[j].enabled == ASCS_RSP_SUCCESS &&
                              sinks[j].connected == ASCS_RSP_NONE);
                break;
            }
        }

        for (size_t j = 0; j < ARRAY_SIZE(sources); j++) {
            if (&sources[j].stream == source_stream) {
                source_index = (int)j;
                source_ready = (sources[j].configured == ASCS_RSP_SUCCESS &&
                                sources[j].qos_set == ASCS_RSP_SUCCESS &&
                                sources[j].enabled == ASCS_RSP_SUCCESS &&
                                sources[j].connected == ASCS_RSP_NONE);
                break;
            }
        }

        if (!sink_ready && !source_ready) {
            continue;
        }

        stream = sink_ready ? sink_stream : source_stream;

        err = esp_ble_audio_bap_stream_connect(stream);
        if (err) {
            ESP_LOGE(TAG, "Pair[%zu] connect failed, err %d", i, err);

            if (sink_ready) {
                sinks[sink_index].connected = ASCS_RSP_FAILURE;
            }
            if (source_ready) {
                sources[source_index].connected = ASCS_RSP_FAILURE;
            }
            continue;
        }

        if (sink_ready) {
            sinks[sink_index].connected = ASCS_RSP_CONNECT;
        }
        if (source_ready) {
            sources[source_index].connected = ASCS_RSP_CONNECT;
        }

        ESP_LOGI(TAG, "Pair[%zu] connecting (%s)", i,
                 sink_ready ? "SNK first" : "SRC first");
        return false;
    }

    return true;
}

static bool stream_is_connecting(const esp_ble_audio_bap_stream_t *stream)
{
    if (stream == NULL) {
        return false;
    }

    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (&sinks[i].stream == stream) {
            return sinks[i].connected == ASCS_RSP_CONNECT;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (&sources[i].stream == stream) {
            return sources[i].connected == ASCS_RSP_CONNECT;
        }
    }

    return false;
}

static void stream_connected(esp_ble_audio_bap_stream_t *stream, bool success)
{
    uint8_t state = success ? ASCS_RSP_SUCCESS : ASCS_RSP_FAILURE;

    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (sinks[i].configured == ASCS_RSP_SUCCESS &&
                sinks[i].qos_set == ASCS_RSP_SUCCESS &&
                sinks[i].enabled == ASCS_RSP_SUCCESS &&
                sinks[i].connected == ASCS_RSP_CONNECT &&
                &sinks[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SNK #%zu] Connected", i);
            } else {
                ESP_LOGE(TAG, "[SNK #%zu] Connect failed", i);
            }
            sinks[i].connected = state;
            return;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_SUCCESS &&
                sources[i].qos_set == ASCS_RSP_SUCCESS &&
                sources[i].enabled == ASCS_RSP_SUCCESS &&
                sources[i].connected == ASCS_RSP_CONNECT &&
                &sources[i].stream == stream) {
            if (success) {
                ESP_LOGI(TAG, "[SRC #%zu] Connected", i);
            } else {
                ESP_LOGE(TAG, "[SRC #%zu] Connect failed", i);
            }
            sources[i].connected = state;
            return;
        }
    }

    ESP_LOGW(TAG, "No matching stream for connected callback");
}

static int start_stream(void)
{
    esp_err_t err;

    /* Note: sink streams are started by the unicast server */

    ESP_LOGI(TAG, "[SRC] Starting all source streams");

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (sources[i].configured == ASCS_RSP_SUCCESS &&
                sources[i].qos_set == ASCS_RSP_SUCCESS &&
                sources[i].enabled == ASCS_RSP_SUCCESS &&
                sources[i].connected == ASCS_RSP_SUCCESS) {
            err = esp_ble_audio_bap_stream_start(&sources[i].stream);
            if (err) {
                ESP_LOGE(TAG, "[SRC #%zu] Start failed, err %d", i, err);
            }
        }
    }

    return 0;
}

static void stream_configured_cb(esp_ble_audio_bap_stream_t *stream,
                                 const esp_ble_audio_bap_qos_cfg_pref_t *pref)
{
    ESP_LOGI(TAG, "[%s #%d] Stream configured, QoS preference:",
             stream_dir_str(stream), stream_index(stream));
    example_print_qos_pref(TAG, pref);

    codec_configured_count++;

    try_create_group_and_qos();
}

static void stream_qos_set_cb(esp_ble_audio_bap_stream_t *stream)
{
    /* ASE entered qos-configured — safe to enable. */
    stream_qos_set(stream, true);

    if (is_all_stream_qos_set()) {
        enable_stream();
    }
}

static void stream_enabled_cb(esp_ble_audio_bap_stream_t *stream)
{
    bool ret;

    /* ASE entered enabling — safe to connect after all enables complete. */
    stream_enabled(stream, true);

    ret = enable_stream();
    if (ret == false) {
        return;
    }

    connect_stream();
}

static void stream_connected_cb(esp_ble_audio_bap_stream_t *stream)
{
    esp_ble_audio_bap_stream_t *paired_stream;
    int pair_index;
    bool ret;

    pair_index = get_stream_pair_index(stream);
    paired_stream = get_paired_stream(stream);

    ESP_LOGI(TAG, "[%s #%d] ISO connected (pair[%d])",
             stream_dir_str(stream), stream_index(stream), pair_index);

    stream_connected(stream, true);

    if (streams_are_same_pair(stream, paired_stream) &&
            stream_is_connecting(paired_stream)) {
        /* Wait for the paired stream before moving on */
        return;
    }

    ret = connect_stream();
    if (ret == false) {
        return;
    }

    start_stream();
}

static void stream_disconnected_cb(esp_ble_audio_bap_stream_t *stream, uint8_t reason)
{
    ESP_LOGI(TAG, "[%s #%d] ISO disconnected, reason 0x%02x",
             stream_dir_str(stream), stream_index(stream), reason);

    /* Reset the connected state to allow reconnection */
    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        if (&sinks[i].stream == stream) {
            (void)stream_tx_unregister(stream);
            sinks[i].connected = ASCS_RSP_NONE;
            return;
        }
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        if (&sources[i].stream == stream) {
            sources[i].connected = ASCS_RSP_NONE;
            return;
        }
    }

    ESP_LOGW(TAG, "No matching stream for disconnected callback");
}

static void stream_started_cb(esp_ble_audio_bap_stream_t *stream)
{
    int err;

    ESP_LOGI(TAG, "[%s #%d] Stream started",
             stream_dir_str(stream), stream_index(stream));

    if (stream_is_sink(stream)) {
        player_state_set_earbud(PLAYER_EARBUD_STREAMING, NULL);
        err = stream_tx_register(stream);
        if (err) {
            ESP_LOGE(TAG, "[SNK #%d] Failed to register TX, err %d",
                     stream_index(stream), err);
        }
    }
}

static void stream_metadata_updated_cb(esp_ble_audio_bap_stream_t *stream)
{
    ESP_LOGI(TAG, "[%s #%d] Metadata updated",
             stream_dir_str(stream), stream_index(stream));
}

static void stream_disabled_cb(esp_ble_audio_bap_stream_t *stream)
{
    ESP_LOGI(TAG, "[%s #%d] Stream disabled",
             stream_dir_str(stream), stream_index(stream));
}

static void stream_stopped_cb(esp_ble_audio_bap_stream_t *stream, uint8_t reason)
{
    ESP_LOGI(TAG, "[%s #%d] Stream stopped, reason 0x%02x",
             stream_dir_str(stream), stream_index(stream), reason);

    if (stream_is_sink(stream)) {
        (void)stream_tx_unregister(stream);
        if (default_conn_handle != CONN_HANDLE_INIT) {
            player_state_set_earbud(PLAYER_EARBUD_CONNECTED, NULL);
        }
    }
}

static void stream_released_cb(esp_ble_audio_bap_stream_t *stream)
{
    ESP_LOGI(TAG, "[%s #%d] Stream released",
             stream_dir_str(stream), stream_index(stream));
}

static void stream_sent_cb(esp_ble_audio_bap_stream_t *stream, void *user_data)
{
    stream_tx_sent(stream, user_data);
}

static esp_ble_audio_bap_stream_ops_t stream_ops = {
    .configured       = stream_configured_cb,
    .qos_set          = stream_qos_set_cb,
    .enabled          = stream_enabled_cb,
    .started          = stream_started_cb,
    .metadata_updated = stream_metadata_updated_cb,
    .disabled         = stream_disabled_cb,
    .stopped          = stream_stopped_cb,
    .released         = stream_released_cb,
    .sent             = stream_sent_cb,
    .connected        = stream_connected_cb,
    .disconnected     = stream_disconnected_cb,
};

static void location_cb(esp_ble_conn_t *conn,
                        esp_ble_audio_dir_t dir,
                        esp_ble_audio_location_t loc)
{
    ESP_LOGI(TAG, "[%s] Location: 0x%08lx", dir_str(dir), loc);
}

static void available_contexts_cb(esp_ble_conn_t *conn,
                                  esp_ble_audio_context_t snk_ctx,
                                  esp_ble_audio_context_t src_ctx)
{
    ESP_LOGI(TAG, "Available contexts: SNK=0x%04x SRC=0x%04x", snk_ctx, src_ctx);
}

static void log_rsp(const char *op, esp_ble_audio_bap_stream_t *stream,
                    esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                    esp_ble_audio_bap_ascs_reason_t reason)
{
    if (rsp_code == ESP_BLE_AUDIO_BAP_ASCS_RSP_CODE_SUCCESS) {
        ESP_LOGI(TAG, "[%s #%d] %s ACK'd",
                 stream_dir_str(stream), stream_index(stream), op);
    } else {
        ESP_LOGW(TAG, "[%s #%d] %s rejected (rsp 0x%02x reason 0x%02x)",
                 stream_dir_str(stream), stream_index(stream), op,
                 rsp_code, reason);
    }
}

static void config_cb(esp_ble_audio_bap_stream_t *stream,
                      esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                      esp_ble_audio_bap_ascs_reason_t reason)
{
    bool ret;

    log_rsp("Config", stream, rsp_code, reason);

    stream_configured(stream, rsp_code == ESP_BLE_AUDIO_BAP_ASCS_RSP_CODE_SUCCESS);

    ret = configure_stream();
    if (ret == false) {
        return;
    }

    all_config_acked = true;

    try_create_group_and_qos();
}

static void qos_cb(esp_ble_audio_bap_stream_t *stream,
                   esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                   esp_ble_audio_bap_ascs_reason_t reason)
{
    log_rsp("QoS", stream, rsp_code, reason);

    /* Mark failure from CP reject. Success waits for ops.qos_set (ASE
     * qos-configured) — enabling on CP ACK alone races codec-configured.
     */
    if (rsp_code != ESP_BLE_AUDIO_BAP_ASCS_RSP_CODE_SUCCESS) {
        stream_qos_set(stream, false);
        if (is_all_stream_qos_set()) {
            enable_stream();
        }
    }
}

static void enable_cb(esp_ble_audio_bap_stream_t *stream,
                      esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                      esp_ble_audio_bap_ascs_reason_t reason)
{
    log_rsp("Enable", stream, rsp_code, reason);

    /* Same as QoS: connect needs ENABLING from ASE state ntf (ops.enabled). */
    if (rsp_code != ESP_BLE_AUDIO_BAP_ASCS_RSP_CODE_SUCCESS) {
        bool ret;

        stream_enabled(stream, false);

        ret = enable_stream();
        if (ret) {
            connect_stream();
        }
    }
}

static void start_cb(esp_ble_audio_bap_stream_t *stream,
                     esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                     esp_ble_audio_bap_ascs_reason_t reason)
{
    log_rsp("Start", stream, rsp_code, reason);
}

static void stop_cb(esp_ble_audio_bap_stream_t *stream,
                    esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                    esp_ble_audio_bap_ascs_reason_t reason)
{
    log_rsp("Stop", stream, rsp_code, reason);
}

static void disable_cb(esp_ble_audio_bap_stream_t *stream,
                       esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                       esp_ble_audio_bap_ascs_reason_t reason)
{
    log_rsp("Disable", stream, rsp_code, reason);
}

static void metadata_cb(esp_ble_audio_bap_stream_t *stream,
                        esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                        esp_ble_audio_bap_ascs_reason_t reason)
{
    log_rsp("Metadata", stream, rsp_code, reason);
}

static void release_cb(esp_ble_audio_bap_stream_t *stream,
                       esp_ble_audio_bap_ascs_rsp_code_t rsp_code,
                       esp_ble_audio_bap_ascs_reason_t reason)
{
    log_rsp("Release", stream, rsp_code, reason);
}

static void pac_record_cb(esp_ble_conn_t *conn,
                          esp_ble_audio_dir_t dir,
                          const esp_ble_audio_codec_cap_t *codec_cap)
{
    if (codec_cap == NULL) {
        return;
    }

    example_print_codec_cap(TAG, codec_cap);
}

static void endpoint_cb(esp_ble_conn_t *conn,
                        esp_ble_audio_dir_t dir,
                        esp_ble_audio_bap_ep_t *ep)
{
    if (dir == ESP_BLE_AUDIO_DIR_SOURCE) {
        for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
            if (sources[i].ep == NULL) {
                ESP_LOGI(TAG, "[SRC #%zu] Endpoint discovered", i);
                sources[i].ep = ep;
                return;
            }
        }

        ESP_LOGW(TAG, "[SRC] Endpoint dropped (no free slot)");
    } else if (dir == ESP_BLE_AUDIO_DIR_SINK) {
        for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
            if (sinks[i].ep == NULL) {
                ESP_LOGI(TAG, "[SNK #%zu] Endpoint discovered", i);
                sinks[i].ep = ep;
                return;
            }
        }

        ESP_LOGW(TAG, "[SNK] Endpoint dropped (no free slot)");
    }
}

static void discover_cb(esp_ble_conn_t *conn, int err, esp_ble_audio_dir_t dir)
{
    if (conn->handle != default_conn_handle) {
        return;
    }

    if (dir == ESP_BLE_AUDIO_DIR_SINK) {
        if (err) {
            ESP_LOGE(TAG, "[SNK] Discovery failed, err %d", err);
        } else {
            ESP_LOGI(TAG, "[SNK] Discovery complete");

            discover_sources();
        }
    } else if (dir == ESP_BLE_AUDIO_DIR_SOURCE) {
        if (err) {
            ESP_LOGE(TAG, "[SRC] Discovery failed, err %d", err);
        } else {
            size_t sink_eps = 0;

            ESP_LOGI(TAG, "[SRC] Discovery complete");

            for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
                if (sinks[i].ep != NULL) {
                    sink_eps++;
                }
            }

            if (sink_eps == 0) {
                /* Advertised ASCS/PACS but exposes no sink ASE (e.g. a
                 * microphone-only device): drop the link so scanning
                 * resumes for the next candidate. */
                ESP_LOGW(TAG, "Peer has no sink ASE; disconnecting to rescan");
                player_state_set_error("再生用ASEがありません");
                conn_disconnect(default_conn_handle);
                return;
            }

            player_state_set_earbud(PLAYER_EARBUD_CONNECTED, NULL);
            ESP_LOGI(TAG, "Configuring %zu sink ASE(s) with preset "
                          "%u Hz / %u octets", sink_eps,
                     PLAYER_SAMPLE_RATE_HZ, PLAYER_FRAME_OCTETS);
            if (configure_stream()) {
                /* Nothing was configurable (all requests failed). */
                ESP_LOGW(TAG, "No stream could be configured; disconnecting");
                player_state_set_error("ストリーム設定に失敗");
                conn_disconnect(default_conn_handle);
            }
        }
    }
}

static esp_ble_audio_bap_unicast_client_cb_t unicast_client_cbs = {
    .location           = location_cb,
    .available_contexts = available_contexts_cb,
    .config             = config_cb,
    .qos                = qos_cb,
    .enable             = enable_cb,
    .start              = start_cb,
    .stop               = stop_cb,
    .disable            = disable_cb,
    .metadata           = metadata_cb,
    .release            = release_cb,
    .pac_record         = pac_record_cb,
    .endpoint           = endpoint_cb,
    .discover           = discover_cb,
};

struct le_audio_adv_data {
    bool name_matched;    /* advertised name equals the optional filter */
    bool ascs_found;      /* ASCS service data or ASCS/PACS/CAS UUID seen */
    bool has_ascs_data;   /* ASCS service-data AD (announcement) present */
    uint8_t announcement_type;
    uint32_t audio_contexts;
    char name[32];
};

static bool scan_data_cb(uint8_t type, const uint8_t *data,
                         uint8_t data_len, void *user_data)
{
    struct le_audio_adv_data *adv = user_data;

    switch (type) {
    case EXAMPLE_AD_TYPE_NAME_COMPLETE:
    case EXAMPLE_AD_TYPE_NAME_SHORTENED: {
        size_t copy_len = MIN((size_t)data_len, sizeof(adv->name) - 1);

        memcpy(adv->name, data, copy_len);
        adv->name[copy_len] = '\0';
        if (TARGET_DEVICE_NAME_LEN == 0) {
            adv->name_matched = true;
        } else {
            adv->name_matched =
                (data_len == TARGET_DEVICE_NAME_LEN) &&
                !memcmp(data, TARGET_DEVICE_NAME, TARGET_DEVICE_NAME_LEN);
        }
        return true;
    }
    case EXAMPLE_AD_TYPE_UUID16_SOME:
    case EXAMPLE_AD_TYPE_UUID16_ALL:
        /* Earbuds do not always include ASCS service data; the service
         * UUID list (ASCS 0x184E / PACS 0x1850 / CAS 0x1853) is the
         * other LE Audio marker. */
        for (size_t i = 0; i + 1 < data_len; i += 2) {
            uint16_t uuid_val = sys_get_le16(data + i);

            if (uuid_val == ESP_BLE_AUDIO_UUID_ASCS_VAL ||
                    uuid_val == ESP_BLE_AUDIO_UUID_PACS_VAL ||
                    uuid_val == ESP_BLE_AUDIO_UUID_CAS_VAL) {
                adv->ascs_found = true;
            }
        }
        return true;
    case EXAMPLE_AD_TYPE_SERVICE_DATA16:
        break;
    default:
        return true;
    }

    if (data_len < 2) {
        return true;
    }

    if (sys_get_le16(data) != ESP_BLE_AUDIO_UUID_ASCS_VAL) {
        return true;
    }

    /* ASCS announcement: UUID(2) + announcement type(1) +
     * available sink contexts(2) + available source contexts(2) +
     * metadata length(1) + metadata. The upstream example read the
     * two context fields as one 32-bit value; keep that for the log. */
    if (data_len < 8) {
        ESP_LOGW(TAG, "ASCS AD invalid size %u", data_len);
        return true;
    }

    adv->announcement_type = data[2];
    adv->audio_contexts = sys_get_le32(data + 3);
    adv->has_ascs_data = true;
    adv->ascs_found = true;

    return true;
}

static void ext_scan_recv(esp_ble_audio_gap_app_event_t *event)
{
    struct le_audio_adv_data adv = {0};
    int err;

    if (default_conn_handle != CONN_HANDLE_INIT) {
        return;
    }

    /* Only connectable advertisers can be earbuds we connect to. */
    if (!(event->ext_scan_recv.event_type & EXAMPLE_ADV_PROP_CONNECTABLE)) {
        return;
    }

    esp_ble_audio_data_parse(event->ext_scan_recv.data,
                             event->ext_scan_recv.data_len,
                             scan_data_cb, &adv);

    if (!adv.ascs_found) {
        return;
    }

    if (TARGET_DEVICE_NAME_LEN > 0 && !adv.name_matched) {
        ESP_LOGI(TAG, "LE Audio device ignored (name \"%s\" != \"%s\")",
                 adv.name, TARGET_DEVICE_NAME);
        return;
    }

    player_state_set_earbud(PLAYER_EARBUD_FOUND, adv.name);
    ESP_LOGI(TAG, "LE Audio earbuds found: name \"%s\" addr "
                  "%02x:%02x:%02x:%02x:%02x:%02x type %u announcement %u "
                  "contexts 0x%08x%s",
             adv.name,
             EXAMPLE_BT_ADDR_PRINT_ARGS(event->ext_scan_recv.addr.val),
             event->ext_scan_recv.addr.type, adv.announcement_type,
             adv.audio_contexts,
             adv.has_ascs_data ? "" : " (UUID only, no ASCS data)");

    /* Stop scanning before connect — NimBLE rejects ble_gap_connect while
     * a discovery procedure is running; Bluedroid prefers the same ordering
     * even though it accepts both. On failure, restart scanning so we don't
     * stall in a no-scan no-conn state. */
    err = ext_scan_stop();
    if (err) {
        ESP_LOGE(TAG, "Failed to stop scanning, err %d", err);
        return;
    }

    err = conn_create(event->ext_scan_recv.addr.type,
                      event->ext_scan_recv.addr.val);
    if (err) {
        ESP_LOGE(TAG, "Failed to create conn, err %d", err);
        player_state_set_error("接続開始に失敗");
        player_state_set_earbud(PLAYER_EARBUD_SCANNING, NULL);
        ext_scan_start();
    }
}

/* While scanning with no connection, log a heartbeat so "nothing found"
 * is distinguishable from "firmware stuck" in the serial log. */
static void scan_heartbeat_cb(void *arg)
{
    if (default_conn_handle == CONN_HANDLE_INIT) {
        ESP_LOGI(TAG, "Still scanning for LE Audio earbuds...");
    }
}

static void acl_connect(esp_ble_audio_gap_app_event_t *event)
{
    int err;

    /* Dual role: the iPhone connects to our GATT transfer service as
     * central, so we are the slave (HCI role 1; master = 0). That
     * link belongs to ble_transfer.c and must not touch the earbuds
     * state machine (pairing_start() would even use the earbuds'
     * cached address). Earbuds are always role 0: we initiate. */
    if (event->acl_connect.role != 0) {
        ESP_LOGI(TAG, "Peripheral-role connection (phone): handle %u "
                      "status %d; handled by transfer service",
                 event->acl_connect.conn_handle, event->acl_connect.status);
        return;
    }

    if (event->acl_connect.status) {
        ESP_LOGE(TAG, "Connection failed, status %d", event->acl_connect.status);
        player_state_set_error("イヤホン接続に失敗");
        player_state_set_earbud(PLAYER_EARBUD_SCANNING, NULL);
        /* ext_scan_recv stopped scanning before conn_create. acl_disconnect
         * (which restarts scan) only fires on an established connection, so
         * we must resume here to avoid a no-scan / no-conn dead state.
         * Only when no earbuds link is up: a failed extra attempt must
         * not restart scanning mid-stream. */
        if (default_conn_handle == CONN_HANDLE_INIT) {
            ext_scan_start();
        }
        return;
    }

    if (default_conn_handle != CONN_HANDLE_INIT) {
        ESP_LOGW(TAG, "Extra central-role connection handle %u ignored "
                      "(earbuds already on handle %u)",
                 event->acl_connect.conn_handle, default_conn_handle);
        return;
    }

    ESP_LOGI(TAG, "Connected: handle %u role %u peer %02x:%02x:%02x:%02x:%02x:%02x",
             event->acl_connect.conn_handle, event->acl_connect.role,
             EXAMPLE_BT_ADDR_PRINT_ARGS(event->acl_connect.dst.val));

    default_conn_handle = event->acl_connect.conn_handle;
    player_state_set_earbud(PLAYER_EARBUD_CONNECTING, NULL);

    err = pairing_start(event->acl_connect.conn_handle);
    if (err) {
        ESP_LOGE(TAG, "Failed to initiate security, err %d", err);
        return;
    }
}

static void acl_disconnect(esp_ble_audio_gap_app_event_t *event)
{
    /* Phone disconnect (or any non-earbuds link): ble_transfer.c
     * handles it via GATTS events. Resetting the earbuds state or
     * restarting the scan here would kill a live stream. */
    if (event->acl_disconnect.conn_handle != default_conn_handle) {
        ESP_LOGI(TAG, "Non-earbuds disconnect: handle %u reason 0x%02x",
                 event->acl_disconnect.conn_handle,
                 event->acl_disconnect.reason);
        return;
    }

    ESP_LOGI(TAG, "Disconnected: handle %u reason 0x%02x",
             event->acl_disconnect.conn_handle, event->acl_disconnect.reason);
    player_state_set_earbud(PLAYER_EARBUD_SCANNING, NULL);

    default_conn_handle = CONN_HANDLE_INIT;
    sec_done = false;
    disc_completed = false;
    mtu_exchanged = false;

    /* Delete the group before reset_stream_state() memsets the streams:
     * the library walks stream->iso / stream->group to return ISO slots
     * to the pool, and zeroing them first leaks the slot.
     */
    if (unicast_group != NULL) {
        esp_ble_audio_bap_unicast_group_delete(unicast_group);
        unicast_group = NULL;
    }

    reset_stream_state();

    ext_scan_start();
}

static void security_change(esp_ble_audio_gap_app_event_t *event)
{
    int err;

    /* Phone pairing/encryption must not drive earbuds discovery or
     * trigger the bond-clearing recovery (which uses the earbuds'
     * cached address). */
    if (event->security_change.conn_handle != default_conn_handle) {
        ESP_LOGI(TAG, "Security change on non-earbuds handle %u "
                      "(status %d level %u); ignored here",
                 event->security_change.conn_handle,
                 event->security_change.status,
                 event->security_change.sec_level);
        return;
    }

    if (event->security_change.status) {
        security_failed_recover(event->security_change.conn_handle,
                                event->security_change.status);
        return;
    }

    ESP_LOGI(TAG, "Security: handle %u level %u bonded %u",
             event->security_change.conn_handle,
             event->security_change.sec_level,
             event->security_change.bonded);

    /* A cached peer DB completes discovery before a bonded link is re-encrypted,
     * so profile discovery also waits for encryption. */
    if (!sec_done) {
        sec_done = true;

        if (mtu_exchanged && disc_completed) {
            (void)discover_sinks();
        }
    }

    err = exchange_mtu(event->security_change.conn_handle);
    if (err) {
        ESP_LOGE(TAG, "Failed to exchange MTU, err %d", err);
        return;
    }
}

static void iso_gap_app_cb(esp_ble_audio_gap_app_event_t *event)
{
    switch (event->type) {
    case ESP_BLE_AUDIO_GAP_EVENT_EXT_SCAN_RECV:
        ext_scan_recv(event);
        break;
    case ESP_BLE_AUDIO_GAP_EVENT_ACL_CONNECT:
        acl_connect(event);
        break;
    case ESP_BLE_AUDIO_GAP_EVENT_ACL_DISCONNECT:
        acl_disconnect(event);
        break;
    case ESP_BLE_AUDIO_GAP_EVENT_SECURITY_CHANGE:
        security_change(event);
        break;
    default:
        break;
    }
}

static void gatt_mtu_change(esp_ble_audio_gatt_app_event_t *event)
{
    int err;

    /* The phone's MTU exchange must not start GATTC service
     * discovery against the phone or mark the earbuds MTU done. */
    if (event->gatt_mtu_change.conn_handle != default_conn_handle) {
        ESP_LOGI(TAG, "MTU updated on non-earbuds handle %u mtu %u",
                 event->gatt_mtu_change.conn_handle,
                 event->gatt_mtu_change.mtu);
        return;
    }

    ESP_LOGI(TAG, "MTU updated: handle %u mtu %u",
             event->gatt_mtu_change.conn_handle, event->gatt_mtu_change.mtu);

    if (event->gatt_mtu_change.mtu < ESP_BLE_AUDIO_ATT_MTU_MIN) {
        ESP_LOGW(TAG, "MTU %u below minimum %u",
                 event->gatt_mtu_change.mtu, ESP_BLE_AUDIO_ATT_MTU_MIN);
        return;
    }

    err = esp_ble_audio_gattc_disc_start(event->gatt_mtu_change.conn_handle);
    if (err) {
        ESP_LOGE(TAG, "Failed to start service discovery, err %d", err);
        return;
    }

    ESP_LOGI(TAG, "Service discovery started: handle %u",
             event->gatt_mtu_change.conn_handle);

    /* Note:
     * MTU exchanged event may arrived after discover completed event.
     */
    mtu_exchanged = true;

    if (sec_done && disc_completed) {
        (void)discover_sinks();
    }
}

static void gattc_disc_cmpl(esp_ble_audio_gatt_app_event_t *event)
{
    if (event->gattc_disc_cmpl.conn_handle != default_conn_handle) {
        return;
    }

    if (event->gattc_disc_cmpl.status) {
        ESP_LOGE(TAG, "Service discovery failed, status %u",
                 event->gattc_disc_cmpl.status);
        return;
    }

    ESP_LOGI(TAG, "Service discovery complete: handle %u",
             event->gattc_disc_cmpl.conn_handle);

    /* Note:
     * Discover completed event may arrived before MTU exchanged event.
     */
    disc_completed = true;

    if (sec_done && mtu_exchanged) {
        (void)discover_sinks();
    }
}

static void iso_gatt_app_cb(esp_ble_audio_gatt_app_event_t *event)
{
    switch (event->type) {
    case ESP_BLE_AUDIO_GATT_EVENT_GATT_MTU_CHANGE:
        gatt_mtu_change(event);
        break;
    case ESP_BLE_AUDIO_GATT_EVENT_GATTC_DISC_CMPL:
        gattc_disc_cmpl(event);
        break;
    default:
        break;
    }
}

void app_main(void)
{
    esp_ble_audio_init_info_t info = {
        .gap_cb  = iso_gap_app_cb,
        .gatt_cb = iso_gatt_app_cb,
    };
    esp_err_t err;

    /* Boot marker first: distinguishes "app never started" from
     * "crashed later" in the serial log, and shows the reset cause
     * (panic/brownout/watchdog) on the next boot. */
    ESP_LOGI(TAG, "=== ESP-Mosaico LE Audio Player boot, reset reason %d ===",
             (int)esp_reset_reason());

#if !CONFIG_PLAYER_DIAG_FULL
    /* Diagnostic bisect modes: prove the app reaches app_main and
     * stays alive (heartbeat log + display-rail toggle as a visible
     * sign when no serial log is available), optionally after UI
     * init. BT_ONLY falls through to the normal path below with
     * UI/SPIFFS/MP3 skipped. */
    ESP_LOGW(TAG, "DIAG mode: %s",
#if CONFIG_PLAYER_DIAG_MINIMAL
             "MINIMAL"
#elif CONFIG_PLAYER_DIAG_UI_ONLY
             "UI_ONLY"
#else
             "BT_ONLY"
#endif
    );
#if CONFIG_PLAYER_DIAG_UI_ONLY
    player_state_init();
    err = ui_init();
    ESP_LOGW(TAG, "DIAG ui_init err %d", (int)err);
#endif
#if CONFIG_PLAYER_DIAG_MINIMAL || CONFIG_PLAYER_DIAG_UI_ONLY
    gpio_config_t pwr = {
        .pin_bit_mask = 1ULL << CONFIG_PLAYER_LCD_PWR_GPIO,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&pwr);
    for (int i = 0;; i++) {
        ESP_LOGW(TAG, "DIAG heartbeat %d, free heap %u", i,
                 (unsigned)esp_get_free_heap_size());
        gpio_set_level(CONFIG_PLAYER_LCD_PWR_GPIO, i & 1);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif
#endif

    /* Initialize NVS — it is used to store PHY calibration data */
    err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    player_state_init();

    /* Stored-track storage + MP3 player. Failure only disables the
     * transfer/playback feature; the test-tone path still runs. */
#if !CONFIG_PLAYER_DIAG_BT_ONLY
    err = track_store_init();
    if (err) {
        ESP_LOGE(TAG, "Track store init failed, err %d "
                      "(MP3 transfer/playback unavailable)", err);
    }
    mp3_player_init(PLAYER_SAMPLE_RATE_HZ);
#endif

#if CONFIG_PLAYER_UI_ENABLE && !CONFIG_PLAYER_DIAG_BT_ONLY
    /* Display UI + serial screenshot console. Neither is fatal:
     * the player keeps working headless if the panel fails. */
    err = ui_init();
    if (err) {
        ESP_LOGE(TAG, "UI init failed, err %d (continuing headless)", err);
    } else if (screenshot_console_init() != ESP_OK) {
        ESP_LOGE(TAG, "Screenshot console init failed");
    }
#endif

    err = bluetooth_init();
    if (err) {
        ESP_LOGE(TAG, "Failed to initialize BLE, err %d", err);
        return;
    }

    err = app_host_init();
    if (err) {
        ESP_LOGE(TAG, "Failed to init host, err %d", err);
        return;
    }

    err = esp_ble_audio_common_init(&info);
    if (err) {
        ESP_LOGE(TAG, "Failed to initialize audio, err %d", err);
        return;
    }

    for (size_t i = 0; i < ARRAY_SIZE(sinks); i++) {
        sinks[i].stream.ops = &stream_ops;
    }

    for (size_t i = 0; i < ARRAY_SIZE(sources); i++) {
        sources[i].stream.ops = &stream_ops;
    }

    reset_stream_state();

    stream_tx_init();

    err = esp_ble_audio_bap_unicast_client_register_cb(&unicast_client_cbs);
    if (err) {
        ESP_LOGE(TAG, "Failed to register client callbacks, err %d", err);
        return;
    }

    err = esp_ble_audio_common_start(NULL);
    if (err) {
        ESP_LOGE(TAG, "Failed to start audio, err %d", err);
        return;
    }

    err = set_device_name();
    if (err) {
        ESP_LOGE(TAG, "Failed to set device name, err %d", err);
        return;
    }

    /* iPhone MP3 transfer GATT service + advertising (dual role with
     * the earbuds central link). Not fatal if it fails. */
    err = ble_transfer_init();
    if (err) {
        ESP_LOGE(TAG, "BLE transfer init failed, err %d", err);
    }

    {
        const esp_timer_create_args_t heartbeat_args = {
            .callback = scan_heartbeat_cb,
            .name = "scan_heartbeat",
        };
        esp_timer_handle_t heartbeat_timer;

        if (esp_timer_create(&heartbeat_args, &heartbeat_timer) == ESP_OK) {
            esp_timer_start_periodic(heartbeat_timer, 10 * 1000 * 1000);
        }
    }

    ESP_LOGI(TAG, "ESP-Mosaico LE Audio Player: preset %u Hz / %u octets, "
                  "tone L=%d Hz R=%d Hz, target name '%s'",
             PLAYER_SAMPLE_RATE_HZ, PLAYER_FRAME_OCTETS,
             CONFIG_PLAYER_TONE_FREQ_LEFT_HZ,
             CONFIG_PLAYER_TONE_FREQ_RIGHT_HZ,
             TARGET_DEVICE_NAME_LEN ? TARGET_DEVICE_NAME : "(any)");

    ext_scan_start();
}
