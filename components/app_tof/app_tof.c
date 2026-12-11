// SPDX-License-Identifier: Apache-2.0

#include "app_tof.h"

#include <stdatomic.h>
#include <stdlib.h>

#include "bsp/subboard.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mosaico_module_mgr.h"
#include "mosaico_module_tof.h"

static const char *TAG = "app_tof";

#define TOF_TASK_STACK_BYTES 4096u
#define TOF_TASK_PRIORITY 4
#define TOF_PERIOD_AWAKE_MS 100u
#define TOF_PERIOD_SLEEP_MS 200u
#define TOF_CLAIM_TIMEOUT_MS 1000u
#define TOF_RETRY_DELAY_MS 1000u
#define VL53L0X_I2C_ADDR 0x29u

struct app_tof {
    TaskHandle_t task;
    SemaphoreHandle_t lock;
    atomic_bool stop;
    atomic_bool ready;
    atomic_bool sleep_mode;
    app_tof_sample_t latest;
    bool has_sample;
};

static bool tof_slot_present(mosaico_module_mgr_slot_t slot)
{
    mosaico_module_mgr_info_t info = {};
    if (mosaico_module_mgr_get_info(slot, &info) != ESP_OK) {
        return false;
    }
    return info.presence == MOSAICO_MODULE_PRESENCE_PRESENT &&
           info.descriptor_state == MOSAICO_MODULE_DESCRIPTOR_VALID &&
           info.eeprom.board_type == MOSAICO_BOARD_TYPE_TOF;
}

static bool slot_is_free_for_direct_probe(mosaico_module_mgr_slot_t slot)
{
    mosaico_module_mgr_info_t info = {};
    if (mosaico_module_mgr_get_info(slot, &info) != ESP_OK) {
        return false;
    }
    return info.presence == MOSAICO_MODULE_PRESENCE_ABSENT &&
           info.owner_state == MOSAICO_MODULE_OWNER_FREE;
}

static bool try_probe_direct_tof(mosaico_module_mgr_slot_t *out_slot)
{
    i2c_master_bus_handle_t bus = bsp_subboard_get_i2c_bus();
    if (!bus) {
        return false;
    }
    for (int s = 0; s < MOSAICO_MODULE_MGR_SLOT_COUNT; ++s) {
        const mosaico_module_mgr_slot_t slot = (mosaico_module_mgr_slot_t)s;
        if (!slot_is_free_for_direct_probe(slot)) {
            continue;
        }
        const gpio_num_t xshut = bsp_subboard_map_gpio((bsp_subboard_slot_t)slot, GPIO_NUM_48);
        const gpio_config_t io_cfg = {
            .pin_bit_mask = 1ULL << xshut,
            .mode = GPIO_MODE_OUTPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
        };
        if (gpio_config(&io_cfg) != ESP_OK) {
            continue;
        }
        (void)gpio_set_level(xshut, 0);
        vTaskDelay(pdMS_TO_TICKS(5) + 1);
        (void)gpio_set_level(xshut, 1);
        vTaskDelay(pdMS_TO_TICKS(50) + 1);

        if (i2c_master_probe(bus, VL53L0X_I2C_ADDR, 50) == ESP_OK) {
            ESP_LOGI(TAG, "Direct VL53L0X (0x%02X) detected in %s slot (no EEPROM)",
                     VL53L0X_I2C_ADDR, mosaico_module_mgr_slot_to_name(slot));
            *out_slot = slot;
            return true;
        }
        (void)gpio_reset_pin(xshut);
    }
    return false;
}

static void log_slot_snapshot(void)
{
    for (int s = 0; s < MOSAICO_MODULE_MGR_SLOT_COUNT; ++s) {
        const mosaico_module_mgr_slot_t slot = (mosaico_module_mgr_slot_t)s;
        mosaico_module_mgr_info_t info = {};
        if (mosaico_module_mgr_get_info(slot, &info) == ESP_OK) {
            ESP_LOGI(TAG, "slot=%s presence=%d desc=%d type=0x%02X owner=%d",
                     mosaico_module_mgr_slot_to_name(slot),
                     (int)info.presence, (int)info.descriptor_state,
                     (unsigned)info.eeprom.board_type, (int)info.owner_state);
        }
    }
}

static void publish_sample(struct app_tof *tof, bool has_sample, const app_tof_sample_t *sample)
{
    if (xSemaphoreTake(tof->lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        tof->has_sample = has_sample;
        if (has_sample && sample) {
            tof->latest = *sample;
        } else {
            tof->latest = (app_tof_sample_t){.slot = -1};
        }
        xSemaphoreGive(tof->lock);
    }
}

static void close_tof_module(vl53l0x_handle_t sensor, mosaico_module_mgr_slot_t slot,
                             const mosaico_module_lease_t *lease)
{
    esp_err_t ret = ESP_OK;
    while (sensor && (ret = vl53l0x_destroy(sensor)) != ESP_OK) {
        ESP_LOGW(TAG, "vl53l0x_destroy failed: %s", esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(TOF_RETRY_DELAY_MS));
    }
    const gpio_num_t xshut = bsp_subboard_map_gpio((bsp_subboard_slot_t)slot, GPIO_NUM_48);
    while ((ret = gpio_reset_pin(xshut)) != ESP_OK) {
        ESP_LOGW(TAG, "gpio_reset_pin(XSHUT=%d) failed: %s", (int)xshut, esp_err_to_name(ret));
        vTaskDelay(pdMS_TO_TICKS(TOF_RETRY_DELAY_MS));
    }
    if (lease) {
        while ((ret = mosaico_module_mgr_release(lease)) != ESP_OK) {
            ESP_LOGW(TAG, "mosaico_module_mgr_release failed: %s", esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(TOF_RETRY_DELAY_MS));
        }
    }
}

static void tof_task(void *arg)
{
    struct app_tof *tof = (struct app_tof *)arg;

    esp_err_t mgr_err = mosaico_module_mgr_init(NULL);
    if (mgr_err != ESP_OK && mgr_err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "mosaico_module_mgr_init failed: %s", esp_err_to_name(mgr_err));
    }
    log_slot_snapshot();

    const mosaico_module_mgr_claim_config_t claim_cfg = {
        .expected_type = MOSAICO_BOARD_TYPE_TOF,
        .slot = MOSAICO_MODULE_MGR_SLOT_AUTO,
        .timeout_ms = TOF_CLAIM_TIMEOUT_MS,
    };

    bool logged_missing = false;
    while (!atomic_load_explicit(&tof->stop, memory_order_acquire)) {
        mosaico_module_lease_t lease = {0};
        mosaico_module_mgr_slot_t active_slot = MOSAICO_MODULE_MGR_SLOT_COUNT;
        bool has_lease = false;

        const esp_err_t claim_err = mosaico_module_mgr_claim(&claim_cfg, &lease);
        if (claim_err == ESP_OK) {
            active_slot = lease.slot;
            has_lease = true;
        } else {
            if (claim_err != ESP_ERR_TIMEOUT && claim_err != ESP_ERR_NOT_FOUND) {
                ESP_LOGW(TAG, "claim ToF slot failed: %s", esp_err_to_name(claim_err));
                vTaskDelay(pdMS_TO_TICKS(TOF_RETRY_DELAY_MS));
                continue;
            }
            if (!try_probe_direct_tof(&active_slot)) {
                if (!logged_missing) {
                    ESP_LOGW(TAG, "No ToF module found via EEPROM or direct I2C 0x%02X probe",
                             VL53L0X_I2C_ADDR);
                    log_slot_snapshot();
                    logged_missing = true;
                }
                vTaskDelay(pdMS_TO_TICKS(TOF_RETRY_DELAY_MS));
                continue;
            }
        }
        logged_missing = false;

        vl53l0x_handle_t sensor = NULL;
        const esp_err_t new_err = mosaico_tof_new((bsp_subboard_slot_t)active_slot, &sensor);
        if (new_err != ESP_OK || !sensor) {
            ESP_LOGW(TAG, "mosaico_tof_new(slot=%s) failed: %s",
                     mosaico_module_mgr_slot_to_name(active_slot), esp_err_to_name(new_err));
            close_tof_module(sensor, active_slot, has_lease ? &lease : NULL);
            vTaskDelay(pdMS_TO_TICKS(TOF_RETRY_DELAY_MS));
            continue;
        }

        ESP_LOGI(TAG, "ToF module ready in %s slot (%s)",
                 mosaico_module_mgr_slot_to_name(active_slot),
                 has_lease ? "EEPROM" : "direct-I2C");
        atomic_store_explicit(&tof->ready, true, memory_order_release);

        while (!atomic_load_explicit(&tof->stop, memory_order_acquire) &&
               (has_lease ? tof_slot_present(active_slot) : slot_is_free_for_direct_probe(active_slot))) {
            vl53l0x_data_t data = {0};
            const esp_err_t meas_err = vl53l0x_single_measure(sensor, &data);
            if (meas_err != ESP_OK) {
                ESP_LOGW(TAG, "ToF measurement interrupted (slot=%s): %s",
                         mosaico_module_mgr_slot_to_name(active_slot), esp_err_to_name(meas_err));
                break;
            }
            if (has_lease ? !tof_slot_present(active_slot) : !slot_is_free_for_direct_probe(active_slot)) {
                break;
            }

            const app_tof_sample_t sample = {
                .ready = true,
                .valid = data.valid,
                .distance_mm = data.distance_mm,
                .range_status = data.range_status,
                .slot = (int8_t)active_slot,
            };
            publish_sample(tof, true, &sample);

            const uint32_t period_ms =
                atomic_load_explicit(&tof->sleep_mode, memory_order_acquire)
                    ? TOF_PERIOD_SLEEP_MS
                    : TOF_PERIOD_AWAKE_MS;
            vTaskDelay(pdMS_TO_TICKS(period_ms));
        }

        atomic_store_explicit(&tof->ready, false, memory_order_release);
        publish_sample(tof, false, NULL);
        close_tof_module(sensor, active_slot, has_lease ? &lease : NULL);
        ESP_LOGI(TAG, "ToF module disconnected; waiting for reinsertion");
        vTaskDelay(pdMS_TO_TICKS(TOF_RETRY_DELAY_MS));
    }

    atomic_store_explicit(&tof->ready, false, memory_order_release);
    publish_sample(tof, false, NULL);
    vTaskDelete(NULL);
}

esp_err_t app_tof_start(app_tof_handle_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    struct app_tof *tof = calloc(1, sizeof(*tof));
    if (!tof) {
        return ESP_ERR_NO_MEM;
    }
    tof->lock = xSemaphoreCreateMutex();
    if (!tof->lock) {
        free(tof);
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&tof->stop, false);
    atomic_init(&tof->ready, false);
    atomic_init(&tof->sleep_mode, false);
    tof->latest.slot = -1;

    if (xTaskCreateWithCaps(tof_task, "app_tof", TOF_TASK_STACK_BYTES, tof, TOF_TASK_PRIORITY,
                            &tof->task, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        vSemaphoreDelete(tof->lock);
        free(tof);
        return ESP_ERR_NO_MEM;
    }

    *out = tof;
    return ESP_OK;
}

void app_tof_stop(app_tof_handle_t *handle)
{
    if (!handle || !*handle) {
        return;
    }
    struct app_tof *tof = *handle;
    atomic_store_explicit(&tof->stop, true, memory_order_release);
    if (tof->task) {
        for (int i = 0; i < 60 && eTaskGetState(tof->task) != eDeleted; ++i) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    vSemaphoreDelete(tof->lock);
    free(tof);
    *handle = NULL;
}

bool app_tof_ready(app_tof_handle_t handle)
{
    return handle && atomic_load_explicit(&handle->ready, memory_order_acquire);
}

bool app_tof_peek(app_tof_handle_t handle, app_tof_sample_t *out)
{
    if (!handle || !out) {
        return false;
    }
    bool ok = false;
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (handle->has_sample) {
            *out = handle->latest;
            ok = true;
        }
        xSemaphoreGive(handle->lock);
    }
    return ok;
}

void app_tof_set_sleep_mode(app_tof_handle_t handle, bool sleeping)
{
    if (!handle) {
        return;
    }
    atomic_store_explicit(&handle->sleep_mode, sleeping, memory_order_release);
}
