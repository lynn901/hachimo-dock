// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_CONN_MAX_ITEMS 4

typedef struct app_connectivity *app_connectivity_handle_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    bool secured;
    bool connected;
} app_conn_wifi_item_t;

typedef struct {
    char name[32];
    char addr_str[18];
    uint8_t addr[6];
    uint8_t addr_type;
    int8_t rssi;
    bool has_name;
    bool connected;
} app_conn_bt_item_t;

typedef struct {
    bool wifi_enabled;
    bool wifi_connected;
    bool wifi_scanning;
    char wifi_ssid[33];
    char wifi_ip[16];
    char wifi_status[48];
    uint8_t wifi_count;
    app_conn_wifi_item_t wifi_items[APP_CONN_MAX_ITEMS];

    bool bt_enabled;
    bool bt_connected;
    bool bt_scanning;
    char bt_peer[32];
    char bt_status[48];
    uint8_t bt_count;
    app_conn_bt_item_t bt_items[APP_CONN_MAX_ITEMS];
} app_conn_status_t;

esp_err_t app_connectivity_start(bool wifi_init_en, bool bt_init_en,
                                 app_connectivity_handle_t *out_handle);
void app_connectivity_stop(app_connectivity_handle_t *handle);
void app_connectivity_get_status(app_connectivity_handle_t handle, app_conn_status_t *out);

void app_connectivity_set_wifi_enabled(app_connectivity_handle_t handle, bool enabled);
void app_connectivity_set_sleep_mode(app_connectivity_handle_t handle, bool sleeping);
void app_connectivity_wifi_scan(app_connectivity_handle_t handle);
void app_connectivity_wifi_connect_item(app_connectivity_handle_t handle, uint8_t idx);
void app_connectivity_wifi_connect_cred(app_connectivity_handle_t handle,
                                        const char *ssid, const char *password);
bool app_connectivity_has_saved_wifi(const char *ssid);
void app_connectivity_wifi_disconnect(app_connectivity_handle_t handle);

void app_connectivity_set_bt_enabled(app_connectivity_handle_t handle, bool enabled);
void app_connectivity_bt_scan(app_connectivity_handle_t handle);
void app_connectivity_bt_stop_scan(app_connectivity_handle_t handle);
void app_connectivity_bt_connect_item(app_connectivity_handle_t handle, uint8_t idx);
void app_connectivity_bt_disconnect(app_connectivity_handle_t handle);

#ifdef __cplusplus
}
#endif
