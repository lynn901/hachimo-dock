// SPDX-License-Identifier: Apache-2.0

#include "app_display.h"

#include <stdbool.h>

#include "bsp/esp_mosaico.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define CO5300_QSPI_WRITE_CMD(cmd) ((0x02ULL << 24) | (((uint32_t)(cmd) & 0xFFu) << 8))
#define CO5300_CMD_SLPIN  0x10u
#define CO5300_CMD_SLPOUT 0x11u
#define CO5300_SLEEP_SETTLE_MS 120u
#define APP_DISPLAY_WAKE_BRIGHTNESS_PCT 70

static const char *TAG = "gsp_board";
static esp_gsp_esp_lcd_pause_t *s_sleep_pause = NULL;
static bool s_sleeping = false;
static uint8_t s_brightness_pct = APP_DISPLAY_WAKE_BRIGHTNESS_PCT;

static esp_err_t board_display_init(esp_display_present_target_config_t *out_target)
{
    ESP_RETURN_ON_FALSE(out_target != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "present target is null");

    const bsp_display_config_t config = BSP_DISPLAY_DEFAULT_CONFIG();
    esp_lcd_panel_handle_t panel = NULL;
    ESP_RETURN_ON_ERROR(bsp_display_new(&config, &panel), TAG,
                        "initialize CO5300");
    ESP_RETURN_ON_FALSE(panel != NULL && bsp_display_get_panel_io() != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "panel/io missing");

    *out_target = (esp_display_present_target_config_t) {
        .hw = {
            .panel = panel,
            .io = bsp_display_get_panel_io(),
            .panel_type = ESP_DISPLAY_PRESENT_PANEL_IO,
            .input_pixel_format = ESP_DISPLAY_PRESENT_PIXEL_FORMAT_RGB565,
            .rotation = ESP_DISPLAY_PRESENT_ROTATE_0,
            .swap_bytes = true,
#if CONFIG_BSP_CO5300_ENABLE_TE
            .te_enabled = true,
            .te_sync = {
                .gpio_num = BSP_LCD_TE,
                .bus_freq_hz = BSP_LCD_PIXEL_CLOCK_HZ,
                .data_lines = BSP_LCD_DATA_WIDTH,
            },
#endif
        },
        .fb = {
            .mode = ESP_DISPLAY_PRESENT_MODE_AUTO,
        },
    };
    const char *te_mode = "off";
    int te_gpio = -1;
#if CONFIG_BSP_CO5300_ENABLE_TE
    te_mode = "on";
    te_gpio = BSP_LCD_TE;
#endif
    ESP_LOGI(TAG, "GSP present target %dx%d RGB565 TE=%s GPIO=%d",
             BSP_LCD_H_RES, BSP_LCD_V_RES, te_mode, te_gpio);
    return ESP_OK;
}

static esp_err_t board_touch_init(esp_lcd_touch_handle_t *out_touch)
{
    ESP_RETURN_ON_FALSE(out_touch != NULL, ESP_ERR_INVALID_ARG, TAG,
                        "touch output is null");
    const esp_err_t err = bsp_touch_new(BSP_LCD_ROTATION_DEFAULT, out_touch);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "touch unavailable (%s); continuing without it",
                 esp_err_to_name(err));
        *out_touch = NULL;
        return ESP_OK;
    }
    return ESP_OK;
}

esp_err_t app_display_init(esp_gsp_esp_lcd_config_t *out_config)
{
    ESP_RETURN_ON_FALSE(out_config != NULL, ESP_ERR_INVALID_ARG, TAG, "output is null");
    esp_gsp_esp_lcd_config_t config = ESP_GSP_ESP_LCD_CONFIG_INIT();
    /* CO5300 QSPI/AMOLED requires window origins and dimensions aligned for
     * partial GRAM updates; enforce 4px X/Y origin & size alignment so
     * partitioned strips never split on odd scanlines. */
    config.render_alignment = (esp_display_present_render_alignment_t) {
        .x_pixels = 4,
        .y_pixels = 4,
        .width_pixels = 4,
        .height_pixels = 4,
    };
    ESP_RETURN_ON_ERROR(board_display_init(&config.display), TAG, "display initialization");
    ESP_RETURN_ON_ERROR(board_touch_init(&config.touch), TAG, "touch initialization");
    *out_config = config;
    return ESP_OK;
}

static esp_err_t angle_to_bsp_rotation(uint16_t angle_deg, bsp_display_rotation_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    switch (angle_deg) {
    case 0:
        *out = BSP_DISPLAY_ROTATE_0;
        return ESP_OK;
    case 90:
        *out = BSP_DISPLAY_ROTATE_90;
        return ESP_OK;
    case 180:
        *out = BSP_DISPLAY_ROTATE_180;
        return ESP_OK;
    case 270:
        *out = BSP_DISPLAY_ROTATE_270;
        return ESP_OK;
    default:
        return ESP_ERR_INVALID_ARG;
    }
}

uint16_t app_display_get_rotation(void)
{
    return (uint16_t)bsp_display_get_rotation();
}

esp_err_t app_display_set_rotation(esp_gsp_handle_t ui, uint16_t angle_deg)
{
    ESP_RETURN_ON_FALSE(ui != NULL, ESP_ERR_INVALID_ARG, TAG, "GSP handle is null");
    if (s_sleeping) {
        return ESP_ERR_INVALID_STATE;
    }

    bsp_display_rotation_t target = BSP_DISPLAY_ROTATE_0;
    ESP_RETURN_ON_ERROR(angle_to_bsp_rotation(angle_deg, &target), TAG,
                        "unsupported rotation angle: %u", (unsigned)angle_deg);

    if (target == bsp_display_get_rotation()) {
        return ESP_OK;
    }

    esp_gsp_esp_lcd_pause_t *pause = NULL;
    const esp_err_t pause_err = esp_gsp_esp_lcd_pause(ui, 1000u, &pause);
    if (pause_err != ESP_OK) {
        ESP_LOGE(TAG, "pause GSP before rotation failed (%s)", esp_err_to_name(pause_err));
        return pause_err;
    }

    const esp_err_t rot_err = bsp_display_set_rotation(target);
    if (rot_err != ESP_OK) {
        ESP_LOGE(TAG, "bsp_display_set_rotation(%u) failed (%s)",
                 (unsigned)angle_deg, esp_err_to_name(rot_err));
    }

    esp_gsp_handle_t resumed_ui = NULL;
    const esp_err_t res_err = esp_gsp_esp_lcd_resume_paused(pause, &resumed_ui);
    if (res_err != ESP_OK) {
        ESP_LOGE(TAG, "resume GSP after rotation failed (%s)", esp_err_to_name(res_err));
    }

    if (rot_err == ESP_OK && res_err == ESP_OK) {
        ESP_LOGI(TAG, "display rotated to %u deg", (unsigned)angle_deg);
    }
    return res_err != ESP_OK ? res_err : rot_err;
}

esp_err_t app_display_sleep(esp_gsp_handle_t ui)
{
    if (s_sleeping) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(ui != NULL, ESP_ERR_INVALID_ARG, TAG, "GSP handle is null");

    esp_gsp_esp_lcd_pause_t *pause = NULL;
    ESP_RETURN_ON_ERROR(esp_gsp_esp_lcd_pause(ui, 1000u, &pause), TAG,
                        "pause GSP before sleep failed");

    esp_lcd_panel_handle_t panel = bsp_display_get_panel();
    esp_lcd_panel_io_handle_t io = bsp_display_get_panel_io();
    if (!panel || !io) {
        ESP_LOGE(TAG, "panel/io missing during sleep; resuming GSP");
        esp_gsp_handle_t resumed_ui = NULL;
        (void)esp_gsp_esp_lcd_resume_paused(pause, &resumed_ui);
        return ESP_ERR_INVALID_STATE;
    }

    (void)bsp_display_brightness_set(0);
    esp_err_t err = esp_lcd_panel_disp_on_off(panel, false);
    if (err == ESP_OK) {
        err = esp_lcd_panel_io_tx_param(io, CO5300_QSPI_WRITE_CMD(CO5300_CMD_SLPIN), NULL, 0);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "CO5300 sleep sequence failed (%s); restoring display",
                 esp_err_to_name(err));
        (void)esp_lcd_panel_disp_on_off(panel, true);
        (void)bsp_display_brightness_set(APP_DISPLAY_WAKE_BRIGHTNESS_PCT);
        esp_gsp_handle_t resumed_ui = NULL;
        (void)esp_gsp_esp_lcd_resume_paused(pause, &resumed_ui);
        return err;
    }

    vTaskDelay(pdMS_TO_TICKS(CO5300_SLEEP_SETTLE_MS));
    s_sleep_pause = pause;
    s_sleeping = true;
    ESP_LOGI(TAG, "display entered sleep mode");
    return ESP_OK;
}

esp_err_t app_display_wake(void)
{
    if (!s_sleeping) {
        return ESP_OK;
    }
    ESP_RETURN_ON_FALSE(s_sleep_pause != NULL, ESP_ERR_INVALID_STATE, TAG,
                        "sleep pause token missing");

    esp_lcd_panel_handle_t panel = bsp_display_get_panel();
    esp_lcd_panel_io_handle_t io = bsp_display_get_panel_io();
    esp_err_t wake_err = ESP_ERR_INVALID_STATE;
    if (panel && io) {
        wake_err = esp_lcd_panel_io_tx_param(io, CO5300_QSPI_WRITE_CMD(CO5300_CMD_SLPOUT), NULL, 0);
        if (wake_err == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(CO5300_SLEEP_SETTLE_MS));
            wake_err = esp_lcd_panel_disp_on_off(panel, true);
        }
        if (wake_err == ESP_OK) {
            wake_err = bsp_display_brightness_set(s_brightness_pct);
        }
    }
    if (wake_err != ESP_OK) {
        ESP_LOGE(TAG, "CO5300 wake sequence failed (%s)", esp_err_to_name(wake_err));
    }

    esp_gsp_esp_lcd_pause_t *pause = s_sleep_pause;
    s_sleep_pause = NULL;
    esp_gsp_handle_t resumed_ui = NULL;
    const esp_err_t res_err = esp_gsp_esp_lcd_resume_paused(pause, &resumed_ui);
    if (res_err != ESP_OK) {
        ESP_LOGE(TAG, "resume GSP after sleep failed (%s)", esp_err_to_name(res_err));
    }
    if (res_err == ESP_OK) {
        s_sleeping = false;
    } else {
        s_sleep_pause = pause;
    }
    if (wake_err == ESP_OK && res_err == ESP_OK) {
        ESP_LOGI(TAG, "display woke from sleep mode");
    }
    return wake_err != ESP_OK ? wake_err : res_err;
}

bool app_display_is_sleeping(void)
{
    return s_sleeping;
}

esp_err_t app_display_set_brightness(esp_gsp_handle_t ui, uint8_t pct)
{
    if (pct < 10u) {
        pct = 10u;
    } else if (pct > 100u) {
        pct = 100u;
    }
    s_brightness_pct = pct;
    if (s_sleeping || !ui) {
        return ESP_OK;
    }

    esp_gsp_esp_lcd_pause_t *pause = NULL;
    const esp_err_t pause_err = esp_gsp_esp_lcd_pause(ui, 300u, &pause);
    if (pause_err != ESP_OK) {
        ESP_LOGW(TAG, "pause GSP for brightness failed (%s)", esp_err_to_name(pause_err));
        return pause_err;
    }

    const esp_err_t br_err = bsp_display_brightness_set(s_brightness_pct);
    esp_gsp_handle_t resumed_ui = NULL;
    const esp_err_t res_err = esp_gsp_esp_lcd_resume_paused(pause, &resumed_ui);
    if (res_err != ESP_OK) {
        ESP_LOGW(TAG, "resume GSP after brightness failed (%s)", esp_err_to_name(res_err));
    }
    return br_err != ESP_OK ? br_err : res_err;
}

uint8_t app_display_get_brightness(void)
{
    return s_brightness_pct;
}
