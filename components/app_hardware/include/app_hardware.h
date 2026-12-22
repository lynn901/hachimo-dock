// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct app_hardware *app_hardware_handle_t;

typedef enum {
    APP_HW_EV_NONE = 0,
    APP_HW_EV_AI_CLICK = 1,
    APP_HW_EV_AI_DOUBLE = 2,
    APP_HW_EV_AI_LONG = 3,
    APP_HW_EV_LEFT_PRESS = 4,
    APP_HW_EV_RIGHT_PRESS = 5,
    APP_HW_EV_MOTION = 6,
} app_hardware_event_type_t;

typedef enum {
    APP_HW_LED_OFF = 0,
    APP_HW_LED_SOLID = 1,
    APP_HW_LED_BREATHE = 2,
    APP_HW_LED_CHASE = 3,
    APP_HW_LED_PULSE = 4,
} app_hw_led_mode_t;

typedef void (*app_hardware_event_cb_t)(app_hardware_event_type_t event, void *user_ctx);

typedef struct {
    bool ready;
    float ax;
    float ay;
    float az;
    uint16_t angle_deg;
} app_hw_imu_state_t;

typedef struct {
    bool ready;
    uint8_t pct;
    bool charging;
    bool full;
    int16_t voltage_mv;
    int16_t current_ma;
} app_hw_battery_state_t;

/** Initialize motor, AI button, BMI270 IMU, and optional InteractionBoard (right/auto slot). */
esp_err_t app_hardware_start(app_hardware_event_cb_t event_cb, void *user_ctx,
                             app_hardware_handle_t *out_handle);

/** Stop hardware handles and release the InteractionBoard lease; safe on NULL. */
void app_hardware_stop(app_hardware_handle_t *handle);

/** Poll IMU orientation, InteractionBoard edges, and timed haptic shutoff. */
void app_hardware_tick(app_hardware_handle_t handle, uint32_t now_ms);

/** Enable or disable sleep-mode polling throttling (pauses IMU, slows I2C polls). */
void app_hardware_set_sleep_mode(app_hardware_handle_t handle, bool sleeping);

/** Trigger a non-blocking haptic pulse for @p duration_ms (clamped to 400 ms). */
void app_hardware_haptic(app_hardware_handle_t handle, uint16_t duration_ms, uint32_t now_ms);

/** Update the 6-LED InteractionBoard ambient strip from UI feedback state. */
void app_hardware_set_led(app_hardware_handle_t handle, uint8_t r, uint8_t g, uint8_t b,
                          app_hw_led_mode_t mode, uint32_t now_ms);

/** Query whether an InteractionBoard was discovered and claimed. */
bool app_hardware_has_interact(app_hardware_handle_t handle);

/** Consume a debounced gravity-driven orientation change (0/90/180/270 deg). */
bool app_hardware_take_orientation(app_hardware_handle_t handle, uint16_t *out_angle_deg);

/** Read the latest filtered IMU acceleration (in g) and settled orientation angle. */
void app_hardware_get_imu(app_hardware_handle_t handle, app_hw_imu_state_t *out_state);

/** Sync the hardware tracker's current angle after a manual/RPC rotation. */
void app_hardware_sync_orientation(app_hardware_handle_t handle, uint16_t angle_deg);

/** Read the latest onboard BQ27220 battery percentage, voltage, current, and charging state. */
void app_hardware_get_battery(app_hardware_handle_t handle, app_hw_battery_state_t *out_state);

/** Read the latest PIR human-motion state from InteractionBoard (false if absent). */
bool app_hardware_get_pir_motion(app_hardware_handle_t handle);

/** Perform safe board shutdown (or deep sleep fallback) for low-battery protection. */
void app_hardware_shutdown(app_hardware_handle_t handle);

/** Set ES8311 speaker output volume percentage (0..100; 0 mutes). */
esp_err_t app_hardware_set_volume(app_hardware_handle_t handle, uint8_t vol_pct);

/** Query current speaker volume percentage (0..100). */
uint8_t app_hardware_get_volume(app_hardware_handle_t handle);

/** Return true when the ES8311 speaker codec initialized successfully. */
bool app_hardware_audio_ready(app_hardware_handle_t handle);

/** Enable or disable haptic motor feedback globally. */
void app_hardware_set_haptic_enabled(app_hardware_handle_t handle, bool enabled);

/** Query whether haptic motor feedback is enabled. */
bool app_hardware_get_haptic_enabled(app_hardware_handle_t handle);

/** Read the latest InteractionBoard LDR ambient light level (0..100). */
bool app_hardware_get_ambient_light(app_hardware_handle_t handle, uint8_t *out_level, int *out_raw);

#ifdef __cplusplus
}
#endif
