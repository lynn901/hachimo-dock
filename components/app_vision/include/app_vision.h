// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Latest detector output in upright-normalised coordinates. */
typedef struct {
    bool has_face;
    uint8_t face_count;
    float x;      /**< Face centre, -1 = left, 0 = centre, 1 = right. */
    float y;      /**< Face centre, -1 = top, 0 = centre, 1 = bottom. */
    float size;   /**< Face box height relative to the frame, 0..1. */
    float box_l;  /**< Largest face box, normalised from the left edge. */
    float box_t;  /**< Largest face box, normalised from the top edge. */
    float box_w;
    float box_h;
} app_vision_result_t;

/** Opaque pipeline: camera, PPA conversion and the face detector task. */
typedef struct app_vision *app_vision_handle_t;

/** Start capture and detection. Never fails for a missing camera module: the
 * pipeline keeps retrying and reports camera_ready = false until it opens. */
esp_err_t app_vision_start(app_vision_handle_t *out);

/** Start capture and detection with an optional initial suspended state so the
 * camera remains powered down when PIR/ToF owns presence detection. */
esp_err_t app_vision_start_ex(bool start_suspended, app_vision_handle_t *out);

/** Copy the latest result (thread safe). False until the first frame ran. */
bool app_vision_peek(app_vision_handle_t handle, app_vision_result_t *out);

/** True once capture and the detector are both usable. */
bool app_vision_camera_ready(app_vision_handle_t handle);

/** Block until the pipeline is ready or timeout_ms elapses. Returns readiness.
 * Call from the startup task only, before other subsystems claim PSRAM/DMA. */
bool app_vision_wait_ready(app_vision_handle_t handle, uint32_t timeout_ms);

/** Inform vision pipeline of current display rotation (0, 90, 180, or 270 deg). */
void app_vision_set_rotation(app_vision_handle_t handle, uint16_t display_angle_deg);

/** Switch inference cadence between awake (~2.8 Hz) and screen-sleep (~1 Hz) modes. */
void app_vision_set_sleep_mode(app_vision_handle_t handle, bool sleeping);

/** Suspend or resume the camera stream + inference (e.g. when PIR/ToF owns presence). */
void app_vision_set_suspended(app_vision_handle_t handle, bool suspended);

/** Stop the task and release camera, PPA and model buffers. */
void app_vision_stop(app_vision_handle_t *handle);

#ifdef __cplusplus
}
#endif
