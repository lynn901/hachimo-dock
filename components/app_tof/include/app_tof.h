// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_tof *app_tof_handle_t;

typedef struct {
    bool ready;
    bool valid;
    uint16_t distance_mm;
    uint8_t range_status;
    int8_t slot;
} app_tof_sample_t;

/** Start the background VL53L0X ToF hot-plug ranging task. */
esp_err_t app_tof_start(app_tof_handle_t *out);

/** Stop the background ToF task and release any claimed slot; safe on NULL. */
void app_tof_stop(app_tof_handle_t *handle);

/** Return true once a ToF board is claimed, initialized, and actively ranging. */
bool app_tof_ready(app_tof_handle_t handle);

/** Copy the latest ToF measurement sample; returns false if no sample is ready. */
bool app_tof_peek(app_tof_handle_t handle, app_tof_sample_t *out);

/** Adjust measurement cadence between awake (100 ms) and sleep (200 ms) modes. */
void app_tof_set_sleep_mode(app_tof_handle_t handle, bool sleeping);

#ifdef __cplusplus
}
#endif
