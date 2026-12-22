// SPDX-License-Identifier: Apache-2.0

#include "app_hardware.h"

#include <math.h>
#include <stdlib.h>

#include "bsp/esp_mosaico.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "iot_button.h"
#include "mosaico_module_interact.h"

static const char *TAG = "app_hw";

#define INTERACT_POLL_MS 80u
#define INTERACT_POLL_SLEEP_MS 250u
#define LED_REFRESH_MS 66u
#define HAPTIC_MAX_MS 400u
#define MOTION_COOLDOWN_MS 1500u
#define IMU_POLL_MS 150u
#define ROTATE_HOLD_MS 450u
#define BATTERY_POLL_MS 2000u
#define BATTERY_POLL_SLEEP_MS 5000u

/* Adjust IMU_MOUNT_ROTATION_DEG (0/90/180/270) if PCB mounting rotates BMI270 X/Y
 * relative to the upright CO5300 screen (+sx right, +sy up, +sz out of screen). */
#define IMU_MOUNT_ROTATION_DEG 0

struct app_hardware {
    app_hardware_event_cb_t event_cb;
    void *user_ctx;
    bool motor_ready;
    bool motor_on;
    bool haptic_enabled;
    uint32_t motor_off_ms;

    bool imu_ready;
    bool imu_seeded;
    uint32_t last_imu_poll_ms;
    float filt_ax;
    float filt_ay;
    float filt_az;
    uint16_t settled_angle_deg;
    uint16_t candidate_angle_deg;
    uint32_t candidate_since_ms;
    bool orientation_pending;
    uint16_t pending_angle_deg;

    mosaico_interact_handle_t interact;
    bool prev_left;
    bool prev_right;
    bool pir_motion;
    bool light_valid;
    uint8_t light_level;
    int light_raw;
    uint32_t last_input_poll_ms;
    uint32_t last_motion_ms;
    uint32_t last_led_ms;

    bool battery_ready;
    bool battery_valid;
    uint32_t last_battery_poll_ms;
    app_hw_battery_state_t battery;

    esp_codec_dev_handle_t speaker;
    uint8_t volume_pct;
    bool sleep_mode;
    bool led_off_applied;
};

static void emit(struct app_hardware *hw, app_hardware_event_type_t ev)
{
    if (hw && hw->event_cb && ev != APP_HW_EV_NONE) {
        hw->event_cb(ev, hw->user_ctx);
    }
}

static void on_ai_click(void *btn, void *usr)
{
    (void)btn;
    emit((struct app_hardware *)usr, APP_HW_EV_AI_CLICK);
}

static void on_ai_double(void *btn, void *usr)
{
    (void)btn;
    emit((struct app_hardware *)usr, APP_HW_EV_AI_DOUBLE);
}

static void on_ai_long(void *btn, void *usr)
{
    (void)btn;
    emit((struct app_hardware *)usr, APP_HW_EV_AI_LONG);
}

static uint8_t scale_u8(uint8_t c, float k)
{
    const int v = (int)lroundf((float)c * k);
    if (v < 0) {
        return 0;
    }
    if (v > 255) {
        return 255;
    }
    return (uint8_t)v;
}

static void map_imu_to_screen(float ax, float ay, float *sx, float *sy)
{
    switch (IMU_MOUNT_ROTATION_DEG) {
    case 90:
        *sx = ay;
        *sy = -ax;
        break;
    case 180:
        *sx = -ax;
        *sy = -ay;
        break;
    case 270:
        *sx = -ay;
        *sy = ax;
        break;
    case 0:
    default:
        *sx = ax;
        *sy = ay;
        break;
    }
}

static uint16_t classify_screen_gravity(float sx, float sy, float sz, uint16_t current_deg)
{
    static const float PRIMARY_MIN = 0.55f;
    static const float DOMINANCE_RATIO = 1.45f;

    /* Hold current orientation while flat on a desk. */
    if (fabsf(sz) > 0.80f || hypotf(sx, sy) < 0.45f) {
        return current_deg;
    }
    if (sy >= PRIMARY_MIN && fabsf(sy) > fabsf(sx) * DOMINANCE_RATIO) {
        return 0;
    }
    if (sy <= -PRIMARY_MIN && fabsf(sy) > fabsf(sx) * DOMINANCE_RATIO) {
        return 180;
    }
    if (sx >= PRIMARY_MIN && fabsf(sx) > fabsf(sy) * DOMINANCE_RATIO) {
        return 90;
    }
    if (sx <= -PRIMARY_MIN && fabsf(sx) > fabsf(sy) * DOMINANCE_RATIO) {
        return 270;
    }
    return current_deg;
}

static void poll_imu_orientation(struct app_hardware *hw, uint32_t now_ms)
{
    if (!hw || !hw->imu_ready || (now_ms - hw->last_imu_poll_ms) < IMU_POLL_MS) {
        return;
    }
    hw->last_imu_poll_ms = now_ms;

    float ax = 0.0f;
    float ay = 0.0f;
    float az = 0.0f;
    if (bsp_imu_get_accel(&ax, &ay, &az) != ESP_OK) {
        return;
    }

    const float mag = sqrtf(ax * ax + ay * ay + az * az);
    if (mag < 0.65f || mag > 1.45f) {
        hw->candidate_since_ms = now_ms;
        return;
    }

    if (!hw->imu_seeded) {
        hw->filt_ax = ax;
        hw->filt_ay = ay;
        hw->filt_az = az;
        hw->imu_seeded = true;
    } else {
        const float alpha = 0.25f;
        hw->filt_ax += alpha * (ax - hw->filt_ax);
        hw->filt_ay += alpha * (ay - hw->filt_ay);
        hw->filt_az += alpha * (az - hw->filt_az);
    }

    float sx = 0.0f;
    float sy = 0.0f;
    map_imu_to_screen(hw->filt_ax, hw->filt_ay, &sx, &sy);
    const uint16_t cand = classify_screen_gravity(sx, sy, hw->filt_az, hw->settled_angle_deg);

    if (cand == hw->settled_angle_deg) {
        hw->candidate_angle_deg = cand;
        hw->candidate_since_ms = now_ms;
    } else if (cand != hw->candidate_angle_deg) {
        hw->candidate_angle_deg = cand;
        hw->candidate_since_ms = now_ms;
    } else if ((now_ms - hw->candidate_since_ms) >= ROTATE_HOLD_MS) {
        hw->settled_angle_deg = cand;
        hw->pending_angle_deg = cand;
        hw->orientation_pending = true;
    }
}

static void poll_battery(struct app_hardware *hw, uint32_t now_ms)
{
    if (!hw || !hw->battery_ready) {
        return;
    }
    const uint32_t bat_period = hw->sleep_mode ? BATTERY_POLL_SLEEP_MS : BATTERY_POLL_MS;
    if (hw->battery_valid && (now_ms - hw->last_battery_poll_ms) < bat_period) {
        return;
    }
    hw->last_battery_poll_ms = now_ms;

    bsp_battery_status_t status = {};
    if (bsp_battery_read(&status) != ESP_OK || status.voltage_mv <= 0) {
        return;
    }

    const uint8_t pct = status.state_of_charge > 100u ? 100u : status.state_of_charge;
    const bool dsg = (status.status_flags & (1u << 0)) != 0;
    const bool fc = (status.status_flags & (1u << 9)) != 0;
    bool charging = false;
    bool full = false;

    if (status.current_ma < -10) {
        /* Discharging immediately clears charging/full state when unplugged. */
        charging = false;
        full = false;
    } else if (status.current_ma > 10) {
        full = (fc && pct >= 100u);
        charging = !full;
    } else {
        if (!dsg && (fc || pct >= 99u || status.voltage_mv >= 4150)) {
            full = true;
            charging = false;
        } else if (!dsg && status.current_ma > 0) {
            charging = true;
            full = false;
        }
    }

    hw->battery.ready = true;
    hw->battery.pct = pct;
    hw->battery.charging = charging;
    hw->battery.full = full;
    hw->battery.voltage_mv = status.voltage_mv;
    hw->battery.current_ma = status.current_ma;
    hw->battery_valid = true;
}

esp_err_t app_hardware_start(app_hardware_event_cb_t event_cb, void *user_ctx,
                             app_hardware_handle_t *out_handle)
{
    if (!out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    struct app_hardware *hw = calloc(1, sizeof(*hw));
    if (!hw) {
        return ESP_ERR_NO_MEM;
    }
    hw->event_cb = event_cb;
    hw->user_ctx = user_ctx;
    hw->haptic_enabled = true;

    if (bsp_motor_init() == ESP_OK) {
        (void)bsp_motor_set_strength(70);
        (void)bsp_motor_set(false);
        hw->motor_ready = true;
        ESP_LOGI(TAG, "haptic motor ready");
    } else {
        ESP_LOGW(TAG, "haptic motor unavailable");
    }

    button_handle_t buttons[BSP_BUTTON_NUM] = {};
    int btn_count = 0;
    if (bsp_iot_button_create(buttons, &btn_count, BSP_BUTTON_NUM) == ESP_OK && btn_count > 0) {
        (void)iot_button_register_cb(buttons[0], BUTTON_SINGLE_CLICK, NULL, on_ai_click, hw);
        (void)iot_button_register_cb(buttons[0], BUTTON_DOUBLE_CLICK, NULL, on_ai_double, hw);
        (void)iot_button_register_cb(buttons[0], BUTTON_LONG_PRESS_START, NULL, on_ai_long, hw);
        ESP_LOGI(TAG, "AI button ready (%d)", btn_count);
    } else {
        ESP_LOGW(TAG, "AI button unavailable");
    }

    mosaico_interact_config_t icfg = MOSAICO_INTERACT_DEFAULT_CONFIG();
    icfg.led_brightness = 42;
    const esp_err_t ierr = mosaico_interact_open(&icfg, &hw->interact);
    if (ierr == ESP_OK && hw->interact) {
        mosaico_interact_info_t info = {};
        (void)mosaico_interact_get_info(hw->interact, &info);
        ESP_LOGI(TAG, "InteractionBoard ready (slot=%d mode=%d leds=%u)",
                 (int)info.slot, (int)info.button_mode, (unsigned)info.led_count);
        (void)mosaico_interact_led_clear(hw->interact);
    } else {
        ESP_LOGW(TAG, "InteractionBoard absent (%s); continuing without it", esp_err_to_name(ierr));
        hw->interact = NULL;
    }

    const bsp_imu_config_t imu_cfg = BSP_IMU_CONFIG_DEFAULT();
    esp_err_t imu_err = bsp_imu_init();
    if (imu_err == ESP_OK) {
        imu_err = bsp_imu_start(&imu_cfg);
    }
    if (imu_err == ESP_OK) {
        hw->imu_ready = true;
        ESP_LOGI(TAG, "BMI270 IMU ready for auto-rotation");
    } else {
        ESP_LOGW(TAG, "BMI270 IMU unavailable (%s); auto-rotation disabled",
                 esp_err_to_name(imu_err));
    }

    const esp_err_t bat_err = bsp_battery_init();
    if (bat_err == ESP_OK) {
        hw->battery_ready = true;
        poll_battery(hw, 0);
        ESP_LOGI(TAG, "BQ27220 battery gauge ready");
    } else {
        ESP_LOGW(TAG, "BQ27220 battery gauge unavailable (%s)", esp_err_to_name(bat_err));
    }

    hw->volume_pct = 70;
    hw->speaker = bsp_audio_codec_speaker_init();
    if (hw->speaker) {
        esp_codec_dev_sample_info_t fs = {
            .bits_per_sample = BSP_AUDIO_DEFAULT_BITS_PER_SAMPLE,
            .channel = BSP_AUDIO_DEFAULT_CHANNELS,
            .sample_rate = BSP_AUDIO_DEFAULT_SAMPLE_RATE,
        };
        if (esp_codec_dev_open(hw->speaker, &fs) == ESP_OK) {
            (void)esp_codec_dev_set_out_mute(hw->speaker, false);
            (void)esp_codec_dev_set_out_vol(hw->speaker, hw->volume_pct);
            ESP_LOGI(TAG, "ES8311 speaker codec ready (vol=%u%%)", (unsigned)hw->volume_pct);
        } else {
            ESP_LOGW(TAG, "ES8311 speaker open failed; continuing with cached volume");
        }
    } else {
        ESP_LOGW(TAG, "ES8311 speaker unavailable; continuing with cached volume");
    }

    *out_handle = hw;
    return ESP_OK;
}

void app_hardware_stop(app_hardware_handle_t *handle)
{
    if (!handle || !*handle) {
        return;
    }
    struct app_hardware *hw = *handle;
    if (hw->motor_ready && hw->motor_on) {
        (void)bsp_motor_set(false);
    }
    if (hw->interact) {
        (void)mosaico_interact_led_clear(hw->interact);
        (void)mosaico_interact_close(hw->interact);
        hw->interact = NULL;
    }
    if (hw->imu_ready) {
        (void)bsp_imu_deinit();
        hw->imu_ready = false;
    }
    if (hw->battery_ready) {
        (void)bsp_battery_deinit();
        hw->battery_ready = false;
    }
    if (hw->speaker) {
        (void)esp_codec_dev_close(hw->speaker);
        hw->speaker = NULL;
    }
    free(hw);
    *handle = NULL;
}

void app_hardware_tick(app_hardware_handle_t handle, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    if (handle->motor_ready && handle->motor_on && now_ms >= handle->motor_off_ms) {
        (void)bsp_motor_set(false);
        handle->motor_on = false;
    }
    if (!handle->sleep_mode) {
        poll_imu_orientation(handle, now_ms);
    }
    poll_battery(handle, now_ms);
    const uint32_t interact_period =
        handle->sleep_mode ? INTERACT_POLL_SLEEP_MS : INTERACT_POLL_MS;
    if (!handle->interact || (now_ms - handle->last_input_poll_ms) < interact_period) {
        return;
    }
    handle->last_input_poll_ms = now_ms;

    mosaico_interact_inputs_t inputs = {};
    if (mosaico_interact_read_inputs(handle->interact, &inputs) != ESP_OK) {
        return;
    }
    if (inputs.left_pressed && !handle->prev_left) {
        emit(handle, APP_HW_EV_LEFT_PRESS);
    }
    if (inputs.right_pressed && !handle->prev_right) {
        emit(handle, APP_HW_EV_RIGHT_PRESS);
    }
    if (inputs.motion_detected && (now_ms - handle->last_motion_ms) >= MOTION_COOLDOWN_MS) {
        handle->last_motion_ms = now_ms;
        emit(handle, APP_HW_EV_MOTION);
    }
    handle->prev_left = inputs.left_pressed;
    handle->prev_right = inputs.right_pressed;
    handle->pir_motion = inputs.motion_detected;
    handle->light_valid = true;
    handle->light_level = inputs.light_level;
    handle->light_raw = inputs.light_raw;
}

void app_hardware_set_sleep_mode(app_hardware_handle_t handle, bool sleeping)
{
    if (!handle) {
        return;
    }
    handle->sleep_mode = sleeping;
}

void app_hardware_haptic(app_hardware_handle_t handle, uint16_t duration_ms, uint32_t now_ms)
{
    if (!handle || !handle->motor_ready || !handle->haptic_enabled || duration_ms == 0) {
        return;
    }
    const uint16_t clamped = duration_ms > HAPTIC_MAX_MS ? HAPTIC_MAX_MS : duration_ms;
    (void)bsp_motor_set(true);
    handle->motor_on = true;
    handle->motor_off_ms = now_ms + clamped;
}

void app_hardware_set_led(app_hardware_handle_t handle, uint8_t r, uint8_t g, uint8_t b,
                          app_hw_led_mode_t mode, uint32_t now_ms)
{
    if (!handle || !handle->interact) {
        return;
    }
    if (mode == APP_HW_LED_OFF && handle->led_off_applied) {
        return;
    }
    if ((now_ms - handle->last_led_ms) < LED_REFRESH_MS) {
        return;
    }
    handle->last_led_ms = now_ms;

    mosaico_interact_rgb_t frame[MOSAICO_INTERACT_LED_COUNT] = {};
    const float t = (float)now_ms * 0.001f;

    switch (mode) {
    case APP_HW_LED_OFF:
        handle->led_off_applied = true;
        break;
    case APP_HW_LED_BREATHE: {
        handle->led_off_applied = false;
        const float k = 0.25f + 0.75f * (0.5f + 0.5f * sinf(t * 2.2f));
        for (size_t i = 0; i < MOSAICO_INTERACT_LED_COUNT; ++i) {
            frame[i] = (mosaico_interact_rgb_t){scale_u8(r, k), scale_u8(g, k), scale_u8(b, k)};
        }
        break;
    }
    case APP_HW_LED_PULSE: {
        handle->led_off_applied = false;
        const float k = 0.15f + 0.85f * (0.5f + 0.5f * sinf(t * 6.5f));
        for (size_t i = 0; i < MOSAICO_INTERACT_LED_COUNT; ++i) {
            frame[i] = (mosaico_interact_rgb_t){scale_u8(r, k), scale_u8(g, k), scale_u8(b, k)};
        }
        break;
    }
    case APP_HW_LED_CHASE: {
        handle->led_off_applied = false;
        const uint32_t head = (now_ms / 110u) % MOSAICO_INTERACT_LED_COUNT;
        for (size_t i = 0; i < MOSAICO_INTERACT_LED_COUNT; ++i) {
            const uint32_t dist = (uint32_t)((i + MOSAICO_INTERACT_LED_COUNT - head) %
                                             MOSAICO_INTERACT_LED_COUNT);
            const float k = (dist == 0) ? 1.0f : (dist == 1 ? 0.45f : 0.12f);
            frame[i] = (mosaico_interact_rgb_t){scale_u8(r, k), scale_u8(g, k), scale_u8(b, k)};
        }
        break;
    }
    case APP_HW_LED_SOLID:
    default:
        handle->led_off_applied = false;
        for (size_t i = 0; i < MOSAICO_INTERACT_LED_COUNT; ++i) {
            frame[i] = (mosaico_interact_rgb_t){r, g, b};
        }
        break;
    }

    (void)mosaico_interact_led_write(handle->interact, frame, MOSAICO_INTERACT_LED_COUNT);
}

bool app_hardware_has_interact(app_hardware_handle_t handle)
{
    return handle && handle->interact != NULL;
}

bool app_hardware_take_orientation(app_hardware_handle_t handle, uint16_t *out_angle_deg)
{
    if (!handle || !out_angle_deg || !handle->orientation_pending) {
        return false;
    }
    *out_angle_deg = handle->pending_angle_deg;
    handle->orientation_pending = false;
    return true;
}

void app_hardware_get_imu(app_hardware_handle_t handle, app_hw_imu_state_t *out_state)
{
    if (!out_state) {
        return;
    }
    *out_state = (app_hw_imu_state_t){};
    if (!handle) {
        return;
    }
    out_state->ready = handle->imu_ready;
    out_state->ax = handle->filt_ax;
    out_state->ay = handle->filt_ay;
    out_state->az = handle->filt_az;
    out_state->angle_deg = handle->settled_angle_deg;
}

void app_hardware_sync_orientation(app_hardware_handle_t handle, uint16_t angle_deg)
{
    if (!handle) {
        return;
    }
    if (angle_deg != 0 && angle_deg != 90 && angle_deg != 180 && angle_deg != 270) {
        return;
    }
    handle->settled_angle_deg = angle_deg;
    handle->candidate_angle_deg = angle_deg;
    handle->orientation_pending = false;
}

void app_hardware_get_battery(app_hardware_handle_t handle, app_hw_battery_state_t *out_state)
{
    if (!out_state) {
        return;
    }
    *out_state = (app_hw_battery_state_t){};
    if (!handle || !handle->battery_ready || !handle->battery_valid) {
        return;
    }
    *out_state = handle->battery;
}

bool app_hardware_get_pir_motion(app_hardware_handle_t handle)
{
    return handle && handle->interact != NULL && handle->pir_motion;
}

void app_hardware_shutdown(app_hardware_handle_t handle)
{
    if (handle) {
        if (handle->motor_ready) {
            (void)bsp_motor_set(false);
            handle->motor_on = false;
        }
        if (handle->interact) {
            (void)mosaico_interact_led_clear(handle->interact);
        }
    }
    (void)bsp_power_prepare_sleep();
    (void)bsp_power_set_codec_3v3(false);
    (void)bsp_power_set_vcc_3v3(false);
    (void)bsp_power_set_shutdown(true);
    vTaskDelay(pdMS_TO_TICKS(200));
    bsp_power_enter_deep_sleep();
}

esp_err_t app_hardware_set_volume(app_hardware_handle_t handle, uint8_t vol_pct)
{
    if (!handle) {
        return ESP_ERR_INVALID_ARG;
    }
    if (vol_pct > 100u) {
        vol_pct = 100u;
    }
    handle->volume_pct = vol_pct;
    if (!handle->speaker) {
        return ESP_OK;
    }
    const esp_err_t m_err = esp_codec_dev_set_out_mute(handle->speaker, vol_pct == 0);
    const esp_err_t v_err = esp_codec_dev_set_out_vol(handle->speaker, (int)vol_pct);
    return (m_err != ESP_OK) ? m_err : v_err;
}

uint8_t app_hardware_get_volume(app_hardware_handle_t handle)
{
    return handle ? handle->volume_pct : 70u;
}

bool app_hardware_audio_ready(app_hardware_handle_t handle)
{
    return handle != NULL && handle->speaker != NULL;
}

void app_hardware_set_haptic_enabled(app_hardware_handle_t handle, bool enabled)
{
    if (!handle) {
        return;
    }
    handle->haptic_enabled = enabled;
    if (!enabled && handle->motor_ready && handle->motor_on) {
        (void)bsp_motor_set(false);
        handle->motor_on = false;
    }
}

bool app_hardware_get_haptic_enabled(app_hardware_handle_t handle)
{
    return handle ? handle->haptic_enabled : true;
}

bool app_hardware_get_ambient_light(app_hardware_handle_t handle, uint8_t *out_level, int *out_raw)
{
    if (!handle || !handle->interact || !handle->light_valid) {
        return false;
    }
    if (out_level) {
        *out_level = handle->light_level;
    }
    if (out_raw) {
        *out_raw = handle->light_raw;
    }
    return true;
}
