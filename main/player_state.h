/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared player state for the display UI. The LE Audio central code
 * (main.c), the BLE transfer service (bluedroid/ble_transfer.c) and
 * the MP3 player publish real events here; ui.c polls it. All
 * functions are thread-safe and cheap (short mutex), so they can be
 * called from Bluetooth callbacks.
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    PLAYER_EARBUD_SCANNING = 0, /* looking for LE Audio earbuds */
    PLAYER_EARBUD_FOUND,        /* advertiser matched, connecting */
    PLAYER_EARBUD_CONNECTING,   /* ACL up, pairing/discovery/config */
    PLAYER_EARBUD_CONNECTED,    /* connected, stream not started yet */
    PLAYER_EARBUD_STREAMING,    /* ISO stream started, TX running */
} player_earbud_state_t;

typedef struct {
    player_earbud_state_t earbud_state;
    char earbud_name[32];     /* advertised name, "" when unknown */
    bool phone_connected;     /* iPhone transfer link up */
    bool transfer_active;     /* MP3 receive in progress */
    uint8_t transfer_percent; /* 0..100 while transfer_active */
    char transfer_name[65];   /* incoming track name */
    char error[64];           /* last error text, "" when none */
    int64_t error_until_ms;   /* esp_timer time when error display ends */
} player_state_t;

/** Create the state store. Call once, early in app_main. */
void player_state_init(void);

/** Set earbud link state; name may be NULL to keep the previous one. */
void player_state_set_earbud(player_earbud_state_t state, const char *name);

void player_state_set_phone_connected(bool connected);

/** Transfer progress. percent is clamped to 0..100. */
void player_state_set_transfer(bool active, int percent, const char *name);

/** Show an error on the UI for a few seconds (also kept in the log). */
void player_state_set_error(const char *text);

/** Copy the current state into *out. */
void player_state_get(player_state_t *out);

#ifdef __cplusplus
}
#endif
