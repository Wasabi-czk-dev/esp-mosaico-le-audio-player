/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Single-track MP3 storage on the SPIFFS "storage" partition.
 *
 * Layout (base path /storage):
 *   track.mp3   the stored track (only ever replaced by rename of a
 *               CRC-verified temp file, see track_store_commit())
 *   track.tmp   in-progress BLE transfer; never played
 *   track.meta  raw UTF-8 track name (<= TRACK_NAME_MAX bytes, no NUL)
 *
 * One track only: a new transfer overwrites the previous track.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define TRACK_NAME_MAX   64
#define TRACK_BASE_PATH  "/storage"
#define TRACK_PARTITION  "storage"
#define TRACK_PATH       TRACK_BASE_PATH "/track.mp3"
#define TRACK_TMP_PATH   TRACK_BASE_PATH "/track.tmp"
#define TRACK_META_PATH  TRACK_BASE_PATH "/track.meta"

/*
 * Hard cap on one track. The storage partition is 8 MiB; SPIFFS
 * metadata/index overhead plus the meta file and GC headroom eat into
 * that, so the usable limit is min(TRACK_MAX_BYTES, free - reserve)
 * evaluated at BEGIN time (see ble_transfer.c). 7.5 MiB leaves margin
 * even on an empty filesystem.
 */
#define TRACK_MAX_BYTES  (7u * 1024u * 1024u + 512u * 1024u) /* 7.5 MiB */

/* Mount SPIFFS (formatting on first use) and load track metadata.
 * Safe to call once from app_main. On failure the player still works
 * as a test-tone source; transfers report a storage error. */
esp_err_t track_store_init(void);

bool track_store_ready(void);
bool track_store_has_track(void);
uint32_t track_store_track_size(void);

/* Copy the stored track name ("" when none) into @p buf, NUL-terminated.
 * Returns the name length in bytes (excluding NUL). */
size_t track_store_get_name(char *buf, size_t buf_len);

/* Filesystem capacity from esp_spiffs_info(). 0 when not mounted. */
uint32_t track_store_total_bytes(void);
uint32_t track_store_free_bytes(void);

/*
 * Replace the stored track with the verified temp file: remove the old
 * track, rename track.tmp -> track.mp3 (SPIFFS supports rename via
 * SPIFFS_rename), write the meta file and update the in-RAM state.
 * The caller must have stopped playback and waited for the decoder to
 * close track.mp3 first.
 */
esp_err_t track_store_commit(const char *name, uint32_t size);

/* Delete the in-progress temp file (abort / disconnect / bad CRC). */
void track_store_discard_tmp(void);

/*
 * Delete the stored track and its meta. Used at BEGIN time only when
 * the incoming file cannot fit next to the old track; playback must
 * already be stopped with the file closed.
 */
void track_store_delete_track(void);
