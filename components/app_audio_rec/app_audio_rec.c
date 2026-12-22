// SPDX-License-Identifier: Apache-2.0

#include "app_audio_rec.h"

#include <math.h>
#include <string.h>

#include "bsp/esp_mosaico.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "app_audio_rec";

#define RAW_SAMPLE_RATE 48000u
#define RAW_CHANNELS 2u
#define FRAME_MS 20u
#define RAW_FRAMES_PER_CHUNK ((RAW_SAMPLE_RATE * FRAME_MS) / 1000u)          /* 960 stereo frames */
#define RAW_CHUNK_BYTES (RAW_FRAMES_PER_CHUNK * RAW_CHANNELS * sizeof(int16_t)) /* 3840 bytes */
#define DS_RATIO 3u                                                         /* 48k -> 16k */
#define PCM16_SAMPLES_PER_FRAME (RAW_FRAMES_PER_CHUNK / DS_RATIO)           /* 320 samples (20ms @16kHz) */
#define ADPCM_BYTES_PER_FRAME (PCM16_SAMPLES_PER_FRAME / 2u)                /* 160 bytes */

#define PREROLL_FRAMES 30u                                                  /* 0.6s */
#define MAX_UTT_FRAMES 750u                                                 /* 15.0s */
#define MAX_UTT_ADPCM_BYTES (MAX_UTT_FRAMES * ADPCM_BYTES_PER_FRAME)        /* 120000 bytes */
#define QUEUE_SLOTS 4u

#define VAD_START_FRAMES 3u                                                 /* 60ms */
#define VAD_HANGOVER_FRAMES 55u                                             /* 1.1s */
#define VAD_MIN_UTT_FRAMES 20u                                              /* 0.4s */
#define NOISE_FLOOR_MIN 120.0f
#define NOISE_FLOOR_MAX 1800.0f
#define VAD_THRESH_MULT 2.6f
#define VAD_THRESH_MIN 320.0f

#define ADPC_HEADER_BYTES 20u

static const int8_t k_ima_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static const int16_t k_ima_step_table[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17,
    19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118,
    130, 143, 157, 173, 190, 209, 230, 253, 279, 307,
    337, 371, 408, 449, 494, 544, 598, 658, 724, 796,
    876, 963, 1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066,
    2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358,
    5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
    15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767,
};

typedef struct {
    int32_t predictor;
    int8_t step_index;
} ima_state_t;

typedef struct {
    uint32_t utt_id;
    uint32_t total_bytes;
    uint32_t duration_ms;
    uint8_t *data;
} utt_slot_t;

struct app_audio_rec {
    SemaphoreHandle_t lock;
    TaskHandle_t task;
    esp_codec_dev_handle_t mic;
    volatile bool stop_req;

    bool ready;
    bool enabled;
    bool codec_open;
    bool speaking;
    uint8_t level_pct;
    uint32_t next_utt_seq;
    uint32_t dropped_count;

    int16_t *raw_io_buf;
    int16_t *preroll_pcm; /* PREROLL_FRAMES * PCM16_SAMPLES_PER_FRAME */
    uint8_t *active_adpcm; /* MAX_UTT_ADPCM_BYTES */
    utt_slot_t queue[QUEUE_SLOTS];
    uint8_t q_head;
    uint8_t q_count;
};

static inline void put_le16(uint8_t *dst, uint16_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static inline void put_le32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t)(v & 0xFFu);
    dst[1] = (uint8_t)((v >> 8) & 0xFFu);
    dst[2] = (uint8_t)((v >> 16) & 0xFFu);
    dst[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint8_t ima_encode_sample(ima_state_t *st, int16_t sample)
{
    int32_t diff = (int32_t)sample - st->predictor;
    int32_t step = k_ima_step_table[st->step_index];
    uint8_t nibble = 0;

    if (diff < 0) {
        nibble = 8u;
        diff = -diff;
    }

    int32_t delta = step >> 3;
    if (diff >= step) {
        nibble |= 4u;
        diff -= step;
        delta += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 2u;
        diff -= step;
        delta += step;
    }
    step >>= 1;
    if (diff >= step) {
        nibble |= 1u;
        delta += step;
    }

    if (nibble & 8u) {
        st->predictor -= delta;
    } else {
        st->predictor += delta;
    }
    if (st->predictor > 32767) {
        st->predictor = 32767;
    } else if (st->predictor < -32768) {
        st->predictor = -32768;
    }

    int32_t idx = (int32_t)st->step_index + k_ima_index_table[nibble];
    if (idx < 0) {
        idx = 0;
    } else if (idx > 88) {
        idx = 88;
    }
    st->step_index = (int8_t)idx;
    return nibble;
}

static void ima_encode_frame(ima_state_t *st, const int16_t *pcm, size_t n_samples, uint8_t *out)
{
    /* Even sample -> low nibble, odd sample -> high nibble (n_samples must be even). */
    for (size_t i = 0; i < n_samples; i += 2) {
        const uint8_t lo = ima_encode_sample(st, pcm[i]);
        const uint8_t hi = ima_encode_sample(st, pcm[i + 1]);
        out[i >> 1] = (uint8_t)((hi << 4) | (lo & 0x0Fu));
    }
}

static void enqueue_utterance(struct app_audio_rec *rec, const uint8_t *adpcm, uint32_t total_bytes,
                              uint32_t duration_ms)
{
    if (!rec || !adpcm || total_bytes == 0 || total_bytes > MAX_UTT_ADPCM_BYTES) {
        return;
    }
    if (xSemaphoreTake(rec->lock, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    uint8_t slot_idx = 0;
    if (rec->q_count >= QUEUE_SLOTS) {
        slot_idx = rec->q_head;
        rec->q_head = (uint8_t)((rec->q_head + 1u) % QUEUE_SLOTS);
        rec->q_count--;
        rec->dropped_count++;
    } else {
        slot_idx = (uint8_t)((rec->q_head + rec->q_count) % QUEUE_SLOTS);
    }

    utt_slot_t *slot = &rec->queue[slot_idx];
    memcpy(slot->data, adpcm, total_bytes);
    slot->utt_id = ++rec->next_utt_seq;
    slot->total_bytes = total_bytes;
    slot->duration_ms = duration_ms;
    rec->q_count++;
    ESP_LOGI(TAG, "queued utt #%lu (%lu bytes, %lu ms, q=%u)",
             (unsigned long)slot->utt_id, (unsigned long)total_bytes,
             (unsigned long)duration_ms, (unsigned)rec->q_count);
    xSemaphoreGive(rec->lock);
}

static void audio_rec_task(void *arg)
{
    struct app_audio_rec *rec = (struct app_audio_rec *)arg;

    int16_t frame_pcm[PCM16_SAMPLES_PER_FRAME];
    uint32_t preroll_head = 0;
    uint32_t preroll_fill = 0;

    bool in_speech = false;
    uint32_t start_hits = 0;
    uint32_t silence_frames = 0;
    uint32_t active_frames = 0;
    uint32_t voiced_frames = 0;
    uint32_t active_bytes = 0;
    float noise_floor = 240.0f;
    ima_state_t ima = {0};
    bool logged_first_rms = false;
    const esp_codec_dev_sample_info_t fs = {
        .sample_rate = RAW_SAMPLE_RATE,
        .bits_per_sample = BSP_AUDIO_DEFAULT_BITS_PER_SAMPLE,
        .channel = RAW_CHANNELS,
        .channel_mask = 0,
    };

    while (!rec->stop_req) {
        bool enabled_now = true;
        if (xSemaphoreTake(rec->lock, pdMS_TO_TICKS(5)) == pdTRUE) {
            enabled_now = rec->enabled;
            if (!enabled_now) {
                rec->level_pct = 0u;
            }
            xSemaphoreGive(rec->lock);
        }

        if (!enabled_now && !in_speech) {
            preroll_head = 0;
            preroll_fill = 0;
            if (rec->codec_open && rec->mic) {
                (void)esp_codec_dev_close(rec->mic);
                rec->codec_open = false;
            }
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        if (enabled_now && !rec->codec_open) {
            if (!rec->mic || esp_codec_dev_open(rec->mic, (esp_codec_dev_sample_info_t *)&fs) != ESP_CODEC_DEV_OK) {
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            (void)esp_codec_dev_set_in_gain(rec->mic, 30.0f);
            rec->codec_open = true;
        }

        const int r = esp_codec_dev_read(rec->mic, rec->raw_io_buf, RAW_CHUNK_BYTES);
        if (r != ESP_CODEC_DEV_OK) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        double sum_sq = 0.0;
        for (size_t i = 0; i < PCM16_SAMPLES_PER_FRAME; ++i) {
            const size_t base = i * DS_RATIO * RAW_CHANNELS;
            const int32_t l = rec->raw_io_buf[base];
            const int32_t rch = rec->raw_io_buf[base + 1];
            const int16_t s = (int16_t)((l + rch) >> 1);
            frame_pcm[i] = s;
            sum_sq += (double)s * (double)s;
        }
        const float rms = sqrtf((float)(sum_sq / (double)PCM16_SAMPLES_PER_FRAME));
        if (!logged_first_rms) {
            logged_first_rms = true;
            ESP_LOGI(TAG, "ES8311 mic first frame RMS=%.1f", rms);
        }

        int lvl = (int)lroundf((rms / 4000.0f) * 100.0f);
        if (lvl < 0) {
            lvl = 0;
        } else if (lvl > 100) {
            lvl = 100;
        }

        if (xSemaphoreTake(rec->lock, pdMS_TO_TICKS(5)) == pdTRUE) {
            enabled_now = rec->enabled;
            rec->level_pct = enabled_now ? (uint8_t)lvl : 0u;
            xSemaphoreGive(rec->lock);
        }

        if (!enabled_now) {
            if (in_speech) {
                in_speech = false;
                start_hits = 0;
                silence_frames = 0;
                active_frames = 0;
                voiced_frames = 0;
                active_bytes = 0;
                if (xSemaphoreTake(rec->lock, pdMS_TO_TICKS(10)) == pdTRUE) {
                    rec->speaking = false;
                    xSemaphoreGive(rec->lock);
                }
            }
            preroll_head = 0;
            preroll_fill = 0;
            continue;
        }

        const float thresh = fmaxf(noise_floor * VAD_THRESH_MULT, VAD_THRESH_MIN);
        const bool voiced = (rms > thresh);

        if (!in_speech) {
            /* Update preroll ring buffer. */
            memcpy(&rec->preroll_pcm[preroll_head * PCM16_SAMPLES_PER_FRAME],
                   frame_pcm, PCM16_SAMPLES_PER_FRAME * sizeof(int16_t));
            preroll_head = (preroll_head + 1u) % PREROLL_FRAMES;
            if (preroll_fill < PREROLL_FRAMES) {
                preroll_fill++;
            }

            if (voiced) {
                start_hits++;
            } else {
                start_hits = 0;
                noise_floor = noise_floor * 0.98f + rms * 0.02f;
                if (noise_floor < NOISE_FLOOR_MIN) {
                    noise_floor = NOISE_FLOOR_MIN;
                } else if (noise_floor > NOISE_FLOOR_MAX) {
                    noise_floor = NOISE_FLOOR_MAX;
                }
            }

            if (start_hits >= VAD_START_FRAMES) {
                in_speech = true;
                start_hits = 0;
                silence_frames = 0;
                active_frames = 0;
                voiced_frames = VAD_START_FRAMES;
                active_bytes = 0;
                ima.predictor = 0;
                ima.step_index = 0;

                const uint32_t oldest = (preroll_fill == PREROLL_FRAMES) ? preroll_head : 0u;
                for (uint32_t p = 0; p < preroll_fill && active_frames < MAX_UTT_FRAMES; ++p) {
                    const uint32_t idx = (oldest + p) % PREROLL_FRAMES;
                    ima_encode_frame(&ima,
                                     &rec->preroll_pcm[idx * PCM16_SAMPLES_PER_FRAME],
                                     PCM16_SAMPLES_PER_FRAME,
                                     &rec->active_adpcm[active_bytes]);
                    active_bytes += ADPCM_BYTES_PER_FRAME;
                    active_frames++;
                }
                preroll_head = 0;
                preroll_fill = 0;

                if (xSemaphoreTake(rec->lock, pdMS_TO_TICKS(10)) == pdTRUE) {
                    rec->speaking = true;
                    xSemaphoreGive(rec->lock);
                }
            }
        } else {
            if (active_frames < MAX_UTT_FRAMES) {
                ima_encode_frame(&ima, frame_pcm, PCM16_SAMPLES_PER_FRAME,
                                 &rec->active_adpcm[active_bytes]);
                active_bytes += ADPCM_BYTES_PER_FRAME;
                active_frames++;
            }
            if (voiced) {
                voiced_frames++;
                silence_frames = 0;
            } else {
                silence_frames++;
            }

            if (silence_frames >= VAD_HANGOVER_FRAMES || active_frames >= MAX_UTT_FRAMES) {
                if (voiced_frames >= VAD_MIN_UTT_FRAMES && active_bytes > 0) {
                    enqueue_utterance(rec, rec->active_adpcm, active_bytes,
                                      active_frames * FRAME_MS);
                }
                in_speech = false;
                start_hits = 0;
                silence_frames = 0;
                active_frames = 0;
                voiced_frames = 0;
                active_bytes = 0;
                if (xSemaphoreTake(rec->lock, pdMS_TO_TICKS(10)) == pdTRUE) {
                    rec->speaking = false;
                    xSemaphoreGive(rec->lock);
                }
            }
        }
    }

    vTaskDelete(NULL);
}

esp_err_t app_audio_rec_start(bool initial_enabled, app_audio_rec_handle_t *out_handle)
{
    if (!out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;

    struct app_audio_rec *rec = calloc(1, sizeof(*rec));
    if (!rec) {
        return ESP_ERR_NO_MEM;
    }
    rec->enabled = initial_enabled;
    rec->lock = xSemaphoreCreateMutex();
    if (!rec->lock) {
        free(rec);
        return ESP_ERR_NO_MEM;
    }

    rec->raw_io_buf = heap_caps_malloc(RAW_CHUNK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    rec->preroll_pcm = heap_caps_malloc(PREROLL_FRAMES * PCM16_SAMPLES_PER_FRAME * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    rec->active_adpcm = heap_caps_malloc(MAX_UTT_ADPCM_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    bool alloc_ok = (rec->raw_io_buf && rec->preroll_pcm && rec->active_adpcm);
    for (size_t i = 0; alloc_ok && i < QUEUE_SLOTS; ++i) {
        rec->queue[i].data = heap_caps_malloc(MAX_UTT_ADPCM_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!rec->queue[i].data) {
            alloc_ok = false;
        }
    }
    if (!alloc_ok) {
        ESP_LOGE(TAG, "PSRAM/DMA buffer allocation failed");
        app_audio_rec_stop(&rec);
        return ESP_ERR_NO_MEM;
    }

    rec->mic = bsp_audio_codec_microphone_init();
    if (!rec->mic) {
        ESP_LOGW(TAG, "ES8311 microphone codec unavailable");
        app_audio_rec_stop(&rec);
        return ESP_ERR_NOT_FOUND;
    }

    if (initial_enabled) {
        esp_codec_dev_sample_info_t fs = {
            .sample_rate = RAW_SAMPLE_RATE,
            .bits_per_sample = BSP_AUDIO_DEFAULT_BITS_PER_SAMPLE,
            .channel = RAW_CHANNELS,
            .channel_mask = 0,
        };
        if (esp_codec_dev_open(rec->mic, &fs) != ESP_CODEC_DEV_OK) {
            ESP_LOGW(TAG, "ES8311 microphone open failed");
            app_audio_rec_stop(&rec);
            return ESP_FAIL;
        }
        (void)esp_codec_dev_set_in_gain(rec->mic, 30.0f);
        rec->codec_open = true;
    } else {
        rec->codec_open = false;
    }
    rec->ready = true;

    if (xTaskCreateWithCaps(audio_rec_task, "audio_rec", 4096, rec, 4, &rec->task,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        ESP_LOGE(TAG, "create audio_rec task failed");
        app_audio_rec_stop(&rec);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "ES8311 microphone recorder ready (enabled=%s, slots=%u)",
             initial_enabled ? "true" : "false", (unsigned)QUEUE_SLOTS);
    *out_handle = rec;
    return ESP_OK;
}

void app_audio_rec_stop(app_audio_rec_handle_t *handle)
{
    if (!handle || !*handle) {
        return;
    }
    struct app_audio_rec *rec = *handle;
    rec->stop_req = true;
    if (rec->task) {
        vTaskDelay(pdMS_TO_TICKS(60));
        rec->task = NULL;
    }
    if (rec->mic) {
        if (rec->codec_open) {
            (void)esp_codec_dev_close(rec->mic);
            rec->codec_open = false;
        }
        rec->mic = NULL;
    }
    for (size_t i = 0; i < QUEUE_SLOTS; ++i) {
        free(rec->queue[i].data);
    }
    free(rec->active_adpcm);
    free(rec->preroll_pcm);
    free(rec->raw_io_buf);
    if (rec->lock) {
        vSemaphoreDelete(rec->lock);
    }
    free(rec);
    *handle = NULL;
}

void app_audio_rec_set_enabled(app_audio_rec_handle_t handle, bool enabled)
{
    if (!handle) {
        return;
    }
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        handle->enabled = enabled;
        if (!enabled) {
            handle->speaking = false;
            handle->level_pct = 0;
        }
        xSemaphoreGive(handle->lock);
    }
}

void app_audio_rec_get_status(app_audio_rec_handle_t handle, app_audio_rec_status_t *out)
{
    if (!out) {
        return;
    }
    *out = (app_audio_rec_status_t){0};
    if (!handle) {
        return;
    }
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(10)) == pdTRUE) {
        out->ready = handle->ready;
        out->enabled = handle->enabled;
        out->speaking = handle->speaking;
        out->level_pct = handle->level_pct;
        out->pending_count = handle->q_count;
        out->dropped_count = handle->dropped_count;
        if (handle->q_count > 0) {
            out->next_utt_id = handle->queue[handle->q_head].utt_id;
        }
        xSemaphoreGive(handle->lock);
    }
}

esp_err_t app_audio_rec_pull_chunk(app_audio_rec_handle_t handle, uint32_t req_id,
                                   uint32_t offset, uint8_t *out, size_t cap,
                                   size_t *out_len)
{
    if (!out || !out_len || cap < ADPC_HEADER_BYTES) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, ADPC_HEADER_BYTES);
    out[0] = 'A';
    out[1] = 'D';
    out[2] = 'P';
    out[3] = 'C';
    *out_len = ADPC_HEADER_BYTES;

    if (!handle) {
        return ESP_OK;
    }
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(30)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint16_t flags = 0;
    if (handle->enabled) {
        flags |= (1u << 1);
    }
    if (handle->speaking) {
        flags |= (1u << 2);
    }
    if (handle->ready) {
        flags |= (1u << 3);
    }
    flags |= (uint16_t)((uint16_t)handle->q_count << 8);

    const utt_slot_t *slot = NULL;
    if (handle->q_count > 0) {
        if (req_id == 0) {
            slot = &handle->queue[handle->q_head];
        } else {
            for (uint8_t i = 0; i < handle->q_count; ++i) {
                const uint8_t idx = (uint8_t)((handle->q_head + i) % QUEUE_SLOTS);
                if (handle->queue[idx].utt_id == req_id) {
                    slot = &handle->queue[idx];
                    break;
                }
            }
        }
    }

    if (!slot || offset >= slot->total_bytes) {
        put_le16(out + 18u, flags);
        xSemaphoreGive(handle->lock);
        return ESP_OK;
    }

    const uint32_t remain = slot->total_bytes - offset;
    const size_t max_payload = cap - ADPC_HEADER_BYTES;
    const uint16_t chunk_len = (uint16_t)((remain < max_payload) ? remain : max_payload);
    if (offset + chunk_len < slot->total_bytes) {
        flags |= (1u << 0);
    }

    put_le32(out + 4u, slot->utt_id);
    put_le32(out + 8u, slot->total_bytes);
    put_le32(out + 12u, offset);
    put_le16(out + 16u, chunk_len);
    put_le16(out + 18u, flags);
    if (chunk_len > 0) {
        memcpy(out + ADPC_HEADER_BYTES, slot->data + offset, chunk_len);
    }
    *out_len = ADPC_HEADER_BYTES + chunk_len;

    xSemaphoreGive(handle->lock);
    return ESP_OK;
}

bool app_audio_rec_ack(app_audio_rec_handle_t handle, uint32_t utt_id)
{
    if (!handle || utt_id == 0) {
        return false;
    }
    bool popped = false;
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(30)) == pdTRUE) {
        if (handle->q_count > 0 && handle->queue[handle->q_head].utt_id == utt_id) {
            handle->queue[handle->q_head].utt_id = 0;
            handle->queue[handle->q_head].total_bytes = 0;
            handle->q_head = (uint8_t)((handle->q_head + 1u) % QUEUE_SLOTS);
            handle->q_count--;
            popped = true;
        }
        xSemaphoreGive(handle->lock);
    }
    return popped;
}
