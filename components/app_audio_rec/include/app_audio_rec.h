// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_audio_rec *app_audio_rec_handle_t;

typedef struct {
    bool ready;
    bool enabled;
    bool speaking;
    uint8_t level_pct;
    uint8_t pending_count;
    uint32_t next_utt_id;
    uint32_t dropped_count;
} app_audio_rec_status_t;

/** Start background ES8311 microphone capture with VAD + IMA-ADPCM queue in PSRAM. */
esp_err_t app_audio_rec_start(bool initial_enabled, app_audio_rec_handle_t *out_handle);

/** Stop capture task and release PSRAM buffers; safe on NULL. */
void app_audio_rec_stop(app_audio_rec_handle_t *handle);

/** Enable or pause voice activity recording (disabling clears active in-flight speech). */
void app_audio_rec_set_enabled(app_audio_rec_handle_t handle, bool enabled);

/** Thread-safe snapshot of recorder state and pending queue depth. */
void app_audio_rec_get_status(app_audio_rec_handle_t handle, app_audio_rec_status_t *out);

/**
 * Pull one binary chunk ("ADPC" 20-byte header + IMA-ADPCM payload) from the oldest
 * queued utterance (when req_id == 0) or matching req_id at byte offset.
 */
esp_err_t app_audio_rec_pull_chunk(app_audio_rec_handle_t handle, uint32_t req_id,
                                   uint32_t offset, uint8_t *out, size_t cap,
                                   size_t *out_len);

/** Acknowledge and pop a queued utterance by utt_id (returns true if matched). */
bool app_audio_rec_ack(app_audio_rec_handle_t handle, uint32_t utt_id);

#ifdef __cplusplus
}
#endif
