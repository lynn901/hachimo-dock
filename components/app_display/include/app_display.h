// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "esp_gsp_esp_lcd.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Initialize the BSP display and optional touch; fill non-NULL out_config.
 * Call once at boot before GSP; hardware ownership and timing: ../README.md.
 * Returns ESP_OK or an initialization error; output unchanged on failure. */
esp_err_t app_display_init(esp_gsp_esp_lcd_config_t *out_config);

/** Rotate the CO5300 display and CST9220 touch coordinates safely while pausing GSP. */
esp_err_t app_display_set_rotation(esp_gsp_handle_t ui, uint16_t angle_deg);

/** Query the current display and touch rotation in degrees (0, 90, 180, or 270). */
uint16_t app_display_get_rotation(void);

/** Pause GSP rendering and put the CO5300 panel into Display Off + Sleep In. */
esp_err_t app_display_sleep(esp_gsp_handle_t ui);

/** Turn the CO5300 panel back on and resume GSP rendering with a full-frame redraw. */
esp_err_t app_display_wake(void);

/** Return true while the display is paused in sleep mode. */
bool app_display_is_sleeping(void);

/** Set and persist CO5300 panel brightness percentage (10..100), pausing GSP safely if awake. */
esp_err_t app_display_set_brightness(esp_gsp_handle_t ui, uint8_t pct);

/** Query the current display brightness percentage (10..100). */
uint8_t app_display_get_brightness(void);

#ifdef __cplusplus
}
#endif
