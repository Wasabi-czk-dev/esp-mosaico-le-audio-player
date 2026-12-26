/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * MP3 decode (esp_audio_codec esp_mp3_dec_*) -> resample -> stereo
 * ring buffer -> audio_source_fill().
 *
 * Resampling is deliberately simple: a one-pole low-pass on the input
 * (cutoff ~0.45 * min(in, out) rate) followed by linear interpolation.
 * There is no polyphase anti-alias filter, so 44.1 kHz -> 16 kHz
 * (16_2_1 preset) will alias audibly on bright material; the 48 kHz
 * presets only upsample typical MP3 rates and sound much cleaner.
 * See README "制限".
 */

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mp3_dec.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mp3_player.h"
#include "track_store.h"

#define TAG "MP3_PLAYER"

/* Ring capacity in stereo frames: 1 s at 16 kHz, ~0.34 s at 48 kHz. */
#define RING_FRAMES        16384
#define DEC_IN_BYTES       8192
/* One MP3 frame is at most 1152 samples/ch; stereo s16 = 4608 bytes. */
#define DEC_OUT_BYTES      8192
/* Resampled block: worst case 1152 in-frames at 8 kHz -> 48 kHz = x6. */
#define RESAMPLE_MAX_FRAMES 8192

typedef enum {
    MODE_TONE = 0,
    MODE_PLAYING,
    MODE_SILENCE,
} player_mode_t;

typedef enum {
    CMD_PLAY,
    CMD_STOP,
} player_cmd_t;

static uint32_t s_out_rate;
static atomic_int s_mode = MODE_TONE;
static atomic_bool s_abort_decode;   /* stop/restart requested */
static atomic_bool s_finished;       /* consumer drained EOF */
static void (*s_finished_cb)(bool error);

/* Ring buffer, guarded by s_ring_lock. Positions are absolute frame
 * counters (wrap-safe via int32 differences at these magnitudes). */
static int16_t *s_ring;              /* RING_FRAMES * 2 (L,R interleaved) */
static SemaphoreHandle_t s_ring_lock;
static uint32_t s_write_pos;
static uint32_t s_read_pos[2];
static bool s_chan_active[2];
static TickType_t s_chan_last_fill[2];
static bool s_prebuffered;
static bool s_eof;
static uint32_t s_eof_pos;

static QueueHandle_t s_cmd_queue;
static SemaphoreHandle_t s_ack_sem;
static esp_err_t s_ack_result;

/* ------------------------------------------------------------------ */
/* Ring buffer                                                        */
/* ------------------------------------------------------------------ */

/* Frames the producer may still write. Caller holds s_ring_lock. */
static int32_t ring_free_locked(void)
{
    uint32_t min_read = s_write_pos;
    bool any_active = false;
    TickType_t now = xTaskGetTickCount();

    for (int ch = 0; ch < 2; ch++) {
        /* A channel counts only while it is actually being filled
         * (one sink ASE = mono earbud must not stall the producer,
         * and a stream that went away must release its claim). */
        if (s_chan_active[ch] &&
                (now - s_chan_last_fill[ch]) < pdMS_TO_TICKS(200)) {
            any_active = true;
            if ((int32_t)(s_read_pos[ch] - min_read) < 0) {
                min_read = s_read_pos[ch];
            }
        }
    }
    if (!any_active) {
        /* Nobody consuming (earbuds not connected yet): let the ring
         * fill once, then the decoder waits. Playback effectively
         * starts when the TX path starts pulling. */
        min_read = s_read_pos[0];
        if ((int32_t)(s_read_pos[1] - min_read) < 0) {
            min_read = s_read_pos[1];
        }
    }
    if ((int32_t)(s_write_pos - min_read) < 0) {
        /* Consumer raced past the producer during an underrun; the
         * gap is dropped so late audio is skipped, not delayed. */
        s_write_pos = min_read;
    }
    return (int32_t)RING_FRAMES - (int32_t)(s_write_pos - min_read);
}

/* Push resampled stereo frames; waits for space. Returns false when
 * the decode session was aborted (stop/restart). Decoder task only. */
static bool ring_push(const int16_t *frames, size_t count)
{
    size_t done = 0;

    while (done < count) {
        int32_t free_frames;
        size_t chunk, slot, first;

        if (atomic_load(&s_abort_decode)) {
            return false;
        }
        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        free_frames = ring_free_locked();
        if (free_frames <= 0) {
            xSemaphoreGive(s_ring_lock);
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        chunk = count - done;
        if (chunk > (size_t)free_frames) {
            chunk = (size_t)free_frames;
        }
        slot = s_write_pos % RING_FRAMES;
        first = RING_FRAMES - slot;
        if (first > chunk) {
            first = chunk;
        }
        memcpy(&s_ring[slot * 2], &frames[done * 2], first * 2 * sizeof(int16_t));
        if (chunk > first) {
            memcpy(&s_ring[0], &frames[(done + first) * 2],
                   (chunk - first) * 2 * sizeof(int16_t));
        }
        s_write_pos += chunk;
        if (!s_prebuffered &&
                (int32_t)(s_write_pos - s_read_pos[0]) >=
                    (int32_t)(s_out_rate / 2)) {
            s_prebuffered = true; /* ~0.5 s buffered: start consuming */
        }
        xSemaphoreGive(s_ring_lock);
        done += chunk;
    }
    return true;
}

bool mp3_player_fill(int16_t *pcm, size_t frames, int channel_index)
{
    int mode = atomic_load(&s_mode);

    if (mode == MODE_TONE) {
        return false;
    }
    if (mode != MODE_PLAYING || s_ring == NULL) {
        memset(pcm, 0, frames * sizeof(int16_t));
        return true;
    }
    if (channel_index < 0 || channel_index > 1) {
        channel_index = 0;
    }

    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    if (!s_chan_active[channel_index] ||
            (xTaskGetTickCount() - s_chan_last_fill[channel_index]) >=
                pdMS_TO_TICKS(200)) {
        /* Join (or rejoin after a stall, during which the producer
         * stopped honouring this channel's read position) in sync
         * with the other channel instead of replaying stale audio
         * and drifting out of L/R sync. */
        if (s_chan_active[channel_index ^ 1]) {
            s_read_pos[channel_index] = s_read_pos[channel_index ^ 1];
        }
        s_chan_active[channel_index] = true;
    }
    s_chan_last_fill[channel_index] = xTaskGetTickCount();

    if (!s_prebuffered && !s_eof) {
        /* Still filling the prebuffer: silence, do not advance, so
         * the track start is not skipped while the decoder spins up. */
        memset(pcm, 0, frames * sizeof(int16_t));
        xSemaphoreGive(s_ring_lock);
        return true;
    }

    {
        uint32_t avail_end = s_eof ? s_eof_pos : s_write_pos;
        int32_t avail = (int32_t)(avail_end - s_read_pos[channel_index]);
        size_t copy = 0;

        if (avail > 0) {
            copy = (size_t)avail < frames ? (size_t)avail : frames;
            for (size_t i = 0; i < copy; i++) {
                size_t slot = (s_read_pos[channel_index] + i) % RING_FRAMES;
                pcm[i] = s_ring[slot * 2 + channel_index];
            }
        }
        if (copy < frames) {
            memset(&pcm[copy], 0, (frames - copy) * sizeof(int16_t));
        }
        /* Advance by the full tick even on underrun (silence padded):
         * L/R stay in sync and late data is dropped, keeping real
         * time instead of drifting behind the ISO clock. */
        s_read_pos[channel_index] += frames;

        if (s_eof && (int32_t)(s_read_pos[channel_index] - s_eof_pos) >= 0) {
            atomic_store(&s_finished, true);
        }
    }
    xSemaphoreGive(s_ring_lock);
    return true;
}

/* ------------------------------------------------------------------ */
/* Resampler: one-pole low-pass + linear interpolation                */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t in_rate;
    double step;        /* input frames per output frame */
    double next_src;    /* source position in extended-block coords */
    float lp[2];        /* one-pole state */
    float alpha;
    int16_t prev[2];    /* last input frame of previous block (ext[0]) */
} resampler_t;

static void resampler_reset(resampler_t *rs, uint32_t in_rate)
{
    double fc = 0.45 * (double)(in_rate < s_out_rate ? in_rate : s_out_rate);

    rs->in_rate = in_rate;
    rs->step = (double)in_rate / (double)s_out_rate;
    rs->next_src = 1.0; /* ext[1] = first real frame */
    rs->lp[0] = rs->lp[1] = 0.0f;
    rs->alpha = (float)(1.0 - exp(-2.0 * M_PI * fc / (double)in_rate));
    if (rs->alpha > 1.0f) {
        rs->alpha = 1.0f;
    }
    rs->prev[0] = rs->prev[1] = 0;
}

/*
 * Resample @p in_frames stereo frames from @p in (interleaved, after
 * mono duplication) into @p out. Returns output frame count. When
 * @p flush is false the tail that would need the next block's first
 * frame is carried over; when true (EOF) it is emitted with clamping.
 */
static size_t resampler_process(resampler_t *rs, const int16_t *in,
                                size_t in_frames, int16_t *out, bool flush,
                                int16_t *ext)
{
    /* Extended block: ext[0] = prev, ext[1..in_frames] = in, built in
     * the caller's scratch (2049 stereo frames) so the low-pass can
     * run in place. Max MP3 frame is 1152 frames; DEC_OUT_BYTES
     * bounds in_frames to 2048. */
    size_t n_out = 0;
    double pos = rs->next_src;
    double limit = flush ? (double)in_frames + 0.999 : (double)in_frames;

    ext[0] = rs->prev[0];
    ext[1] = rs->prev[1];
    for (size_t i = 0; i < in_frames; i++) {
        for (int ch = 0; ch < 2; ch++) {
            float x = (float)in[i * 2 + ch];
            rs->lp[ch] += rs->alpha * (x - rs->lp[ch]);
            ext[(i + 1) * 2 + ch] = (int16_t)rs->lp[ch];
        }
    }

    while (pos < limit && n_out < RESAMPLE_MAX_FRAMES) {
        size_t i = (size_t)pos;
        float frac = (float)(pos - (double)i);
        size_t j = i + 1;

        if (j > in_frames) {
            j = in_frames; /* flush clamp */
        }
        for (int ch = 0; ch < 2; ch++) {
            float a = (float)ext[i * 2 + ch];
            float b = (float)ext[j * 2 + ch];
            out[n_out * 2 + ch] = (int16_t)(a + (b - a) * frac);
        }
        n_out++;
        pos += rs->step;
    }

    if (in_frames > 0) {
        rs->prev[0] = ext[in_frames * 2];
        rs->prev[1] = ext[in_frames * 2 + 1];
    }
    /* Rebase: old ext[in_frames] becomes the new ext[0]. */
    rs->next_src = pos - (double)in_frames;
    return n_out;
}

/* ------------------------------------------------------------------ */
/* Decoder task                                                       */
/* ------------------------------------------------------------------ */

static void ring_reset_session(void)
{
    xSemaphoreTake(s_ring_lock, portMAX_DELAY);
    s_write_pos = 0;
    s_read_pos[0] = s_read_pos[1] = 0;
    s_chan_active[0] = s_chan_active[1] = false;
    s_prebuffered = false;
    s_eof = false;
    s_eof_pos = 0;
    xSemaphoreGive(s_ring_lock);
    atomic_store(&s_finished, false);
}

/* Skip an ID3v2 tag if present; the MP3 decoder is fed raw frames. */
static void skip_id3v2(FILE *f)
{
    uint8_t hdr[10];

    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fseek(f, 0, SEEK_SET);
        return;
    }
    if (memcmp(hdr, "ID3", 3) != 0) {
        fseek(f, 0, SEEK_SET);
        return;
    }
    uint32_t size = ((uint32_t)(hdr[6] & 0x7F) << 21) |
                    ((uint32_t)(hdr[7] & 0x7F) << 14) |
                    ((uint32_t)(hdr[8] & 0x7F) << 7) |
                    (uint32_t)(hdr[9] & 0x7F);
    long skip = 10 + (long)size + ((hdr[5] & 0x10) ? 10 : 0); /* footer */
    ESP_LOGI(TAG, "Skipping ID3v2 tag (%ld bytes)", skip);
    fseek(f, skip, SEEK_SET);
}

/*
 * Decode the whole track into the ring. Returns when EOF is reached
 * (ring marked EOF; caller drains), when aborted, or on error.
 * The file is opened/closed by the caller.
 */
static esp_err_t decode_track(FILE *f)
{
    void *dec = NULL;
    uint8_t *in_buf = NULL;
    uint8_t *pcm_buf = NULL;
    int16_t *stereo = NULL;
    int16_t *resampled = NULL;
    int16_t *ext = NULL;
    resampler_t rs = {0};
    size_t in_len = 0;
    bool file_eof = false;
    bool any_frame = false;
    int err_streak = 0;
    int zero_consumed_streak = 0;
    esp_err_t result = ESP_OK;

    in_buf = heap_caps_malloc(DEC_IN_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    pcm_buf = heap_caps_malloc(DEC_OUT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    stereo = heap_caps_malloc(2048 * 2 * sizeof(int16_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    resampled = heap_caps_malloc(RESAMPLE_MAX_FRAMES * 2 * sizeof(int16_t),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ext = heap_caps_malloc(2049 * 2 * sizeof(int16_t),
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!in_buf || !pcm_buf || !stereo || !resampled || !ext) {
        result = ESP_ERR_NO_MEM;
        goto out;
    }
    if (esp_mp3_dec_open(NULL, 0, &dec) != ESP_AUDIO_ERR_OK) {
        ESP_LOGE(TAG, "esp_mp3_dec_open failed");
        result = ESP_FAIL;
        goto out;
    }

    skip_id3v2(f);

    while (!atomic_load(&s_abort_decode)) {
        esp_audio_dec_in_raw_t raw;
        esp_audio_dec_out_frame_t frame;
        esp_audio_dec_info_t info = {0};
        esp_audio_err_t dret;

        if (!file_eof && in_len < DEC_IN_BYTES) {
            size_t n = fread(&in_buf[in_len], 1, DEC_IN_BYTES - in_len, f);
            if (n == 0) {
                file_eof = true;
            } else {
                in_len += n;
            }
        }
        if (in_len == 0) {
            break; /* EOF, everything consumed */
        }

        raw = (esp_audio_dec_in_raw_t){ .buffer = in_buf, .len = in_len };
        frame = (esp_audio_dec_out_frame_t){ .buffer = pcm_buf,
                                             .len = DEC_OUT_BYTES };
        dret = esp_mp3_dec_decode(dec, &raw, &frame, &info);

        if (raw.consumed > 0 && raw.consumed <= in_len) {
            memmove(in_buf, &in_buf[raw.consumed], in_len - raw.consumed);
            in_len -= raw.consumed;
        }

        if (dret == ESP_AUDIO_ERR_OK && frame.decoded_size > 0 &&
                raw.consumed == 0 && ++zero_consumed_streak > 4) {
            /* Decoder producing output without consuming input would
             * loop forever on the same bytes. */
            ESP_LOGW(TAG, "MP3 decoder not consuming input; giving up");
            result = any_frame ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
            break;
        }
        if (raw.consumed > 0) {
            zero_consumed_streak = 0;
        }

        if (dret == ESP_AUDIO_ERR_OK && frame.decoded_size > 0) {
            size_t frames;
            size_t out_frames;

            err_streak = 0;
            if (info.sample_rate == 0 || info.channel == 0 ||
                    info.channel > 2 || info.bits_per_sample != 16) {
                ESP_LOGW(TAG, "Unsupported MP3 stream: %lu Hz ch %u bits %u",
                         (unsigned long)info.sample_rate, info.channel,
                         info.bits_per_sample);
                result = ESP_ERR_NOT_SUPPORTED;
                break;
            }
            if (!any_frame) {
                char name[TRACK_NAME_MAX + 1];
                track_store_get_name(name, sizeof(name));
                ESP_LOGI(TAG, "Playing \"%s\": %lu Hz, %u ch, %lu bps -> %lu Hz",
                         name, (unsigned long)info.sample_rate, info.channel,
                         (unsigned long)info.bitrate,
                         (unsigned long)s_out_rate);
            }
            any_frame = true;
            if (rs.in_rate != info.sample_rate) {
                resampler_reset(&rs, info.sample_rate);
            }

            frames = frame.decoded_size / (sizeof(int16_t) * info.channel);
            if (frames > 2048) {
                frames = 2048;
            }
            {
                const int16_t *pcm = (const int16_t *)pcm_buf;
                if (info.channel == 2) {
                    memcpy(stereo, pcm, frames * 2 * sizeof(int16_t));
                } else {
                    for (size_t i = 0; i < frames; i++) {
                        stereo[i * 2] = pcm[i];
                        stereo[i * 2 + 1] = pcm[i];
                    }
                }
            }
            out_frames = resampler_process(&rs, stereo, frames, resampled,
                                           false, ext);
            if (out_frames > 0 && !ring_push(resampled, out_frames)) {
                result = ESP_ERR_INVALID_STATE; /* aborted */
                break;
            }
            continue;
        }

        /* No PCM produced. */
        if (raw.consumed == 0) {
            if (!file_eof && in_len < DEC_IN_BYTES) {
                continue; /* pull more input and retry */
            }
            /* Garbage / tag / truncated tail: resync byte by byte,
             * but do not spin forever on a non-MP3 file. */
            if (++err_streak > 4096) {
                ESP_LOGW(TAG, "MP3 decode stuck; giving up");
                result = any_frame ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
                break;
            }
            memmove(in_buf, &in_buf[1], in_len - 1);
            in_len -= 1;
            if (file_eof && in_len == 0) {
                break;
            }
        }
    }

    if (result == ESP_OK && !atomic_load(&s_abort_decode)) {
        /* Flush the resampler tail and mark EOF for the consumer. */
        if (any_frame) {
            size_t out_frames = resampler_process(&rs, stereo, 0,
                                                  resampled, true, ext);
            if (out_frames > 0) {
                (void)ring_push(resampled, out_frames);
            }
        }
        xSemaphoreTake(s_ring_lock, portMAX_DELAY);
        s_eof = true;
        s_eof_pos = s_write_pos;
        s_prebuffered = true; /* short tracks still play */
        xSemaphoreGive(s_ring_lock);
        if (!any_frame) {
            result = ESP_ERR_NOT_SUPPORTED;
        }
    }

out:
    if (dec != NULL) {
        esp_mp3_dec_close(dec);
    }
    free(in_buf);
    free(pcm_buf);
    free(stereo);
    free(resampled);
    free(ext);
    return result;
}

static void decoder_task(void *arg)
{
    (void)arg;

    for (;;) {
        player_cmd_t cmd;

        if (xQueueReceive(s_cmd_queue, &cmd, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        if (cmd == CMD_STOP) {
            atomic_store(&s_mode, MODE_SILENCE);
            s_ack_result = ESP_OK;
            xSemaphoreGive(s_ack_sem);
            continue;
        }

        /* CMD_PLAY */
        atomic_store(&s_abort_decode, false);
        ring_reset_session();

        FILE *f = fopen(TRACK_PATH, "rb");
        if (f == NULL) {
            ESP_LOGE(TAG, "Cannot open %s", TRACK_PATH);
            atomic_store(&s_mode, MODE_SILENCE);
            s_ack_result = ESP_ERR_NOT_FOUND;
            xSemaphoreGive(s_ack_sem);
            continue;
        }

        atomic_store(&s_mode, MODE_PLAYING);
        s_ack_result = ESP_OK;
        xSemaphoreGive(s_ack_sem);

        esp_err_t err = decode_track(f);

        if (err == ESP_OK && !atomic_load(&s_abort_decode)) {
            /* Drain: wait until the consumer passes EOF, or a new
             * command arrives (peeked, then handled by the outer
             * loop after we close the file). */
            while (!atomic_load(&s_finished) &&
                   !atomic_load(&s_abort_decode)) {
                if (uxQueueMessagesWaiting(s_cmd_queue) > 0) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            fclose(f);
            if (atomic_load(&s_finished) &&
                    !atomic_load(&s_abort_decode)) {
                ESP_LOGI(TAG, "Track finished");
                atomic_store(&s_mode, MODE_SILENCE);
                if (s_finished_cb != NULL) {
                    s_finished_cb(false);
                }
            }
            continue;
        }

        fclose(f);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE &&
                !atomic_load(&s_abort_decode)) {
            /* Undecodable track: drop to silence and tell the app via
             * the finished hook (state becomes stopped). */
            ESP_LOGE(TAG, "Playback failed: %s", esp_err_to_name(err));
            atomic_store(&s_mode, MODE_SILENCE);
            if (s_finished_cb != NULL) {
                s_finished_cb(true);
            }
        }
        /* Aborted: the queued STOP/PLAY command sets the next mode. */
    }
}

void mp3_player_init(uint32_t sample_rate_hz)
{
    s_out_rate = sample_rate_hz;
    s_ring_lock = xSemaphoreCreateMutex();
    s_cmd_queue = xQueueCreate(4, sizeof(player_cmd_t));
    s_ack_sem = xSemaphoreCreateBinary();
    s_ring = heap_caps_malloc(RING_FRAMES * 2 * sizeof(int16_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ring == NULL) {
        s_ring = heap_caps_malloc(RING_FRAMES * 2 * sizeof(int16_t),
                                   MALLOC_CAP_8BIT);
    }
    if (s_ring_lock == NULL || s_cmd_queue == NULL || s_ack_sem == NULL ||
            s_ring == NULL) {
        ESP_LOGE(TAG, "Player init failed (alloc)");
        return;
    }
    if (xTaskCreate(decoder_task, "mp3_dec", 10240, NULL, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Decoder task create failed");
        return;
    }
    ESP_LOGI(TAG, "MP3 player ready: out %lu Hz, ring %d frames",
             (unsigned long)s_out_rate, RING_FRAMES);
}

static esp_err_t send_cmd(player_cmd_t cmd)
{
    if (s_cmd_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    /* Wake the decoder out of ring_push / drain waits first. */
    atomic_store(&s_abort_decode, true);
    if (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    if (xSemaphoreTake(s_ack_sem, pdMS_TO_TICKS(5000)) != pdTRUE) {
        ESP_LOGE(TAG, "Decoder ack timeout (cmd %d)", cmd);
        return ESP_ERR_TIMEOUT;
    }
    return s_ack_result;
}

esp_err_t mp3_player_play(void)
{
    if (!track_store_has_track()) {
        return ESP_ERR_NOT_FOUND;
    }
    return send_cmd(CMD_PLAY);
}

void mp3_player_stop(void)
{
    /* Silence immediately, even before the decoder acks. */
    if (atomic_load(&s_mode) == MODE_PLAYING) {
        atomic_store(&s_mode, MODE_SILENCE);
    } else if (atomic_load(&s_mode) == MODE_TONE) {
        atomic_store(&s_mode, MODE_SILENCE);
    }
    (void)send_cmd(CMD_STOP);
}

bool mp3_player_is_playing(void)
{
    return atomic_load(&s_mode) == MODE_PLAYING;
}

void mp3_player_set_finished_cb(void (*cb)(bool error))
{
    s_finished_cb = cb;
}
