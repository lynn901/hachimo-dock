// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "app_dock_ui.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_RPC_SERVICE_ID 0x4844u
#define APP_RPC_HTTP_PORT 8080u

typedef enum {
    APP_RPC_METHOD_SET_AGENT = 1,
    APP_RPC_METHOD_SET_PC_STATS = 2,
    APP_RPC_METHOD_APPROVAL_REQ = 3,
    APP_RPC_METHOD_POLL_STATE = 4,
    APP_RPC_METHOD_CONTROL = 5,
} app_rpc_method_t;

typedef enum {
    APP_RPC_CMD_SET_AGENT = 1,
    APP_RPC_CMD_APPROVAL_REQ = 3,
    APP_RPC_CMD_CONTROL = 4,
    APP_RPC_CMD_SET_QUOTA = 5,
    APP_RPC_CMD_WIFI_CONFIG = 6,
} app_rpc_cmd_type_t;

typedef struct {
    app_rpc_cmd_type_t type;
    union {
        struct {
            uint8_t slot;
            dock_agent_state_t state;
            bool active;
            char name[DOCK_AGENT_NAME_MAX];
            char bubble[DOCK_BUBBLE_MAX];
        } agent;
        struct {
            char id[DOCK_APPROVAL_ID_MAX];
            char agent[DOCK_AGENT_NAME_MAX];
            char tool[DOCK_APPROVAL_TOOL_MAX];
            char reason[DOCK_APPROVAL_REASON_MAX];
            uint32_t ttl_ms;
        } approval;
        struct {
            int8_t page;
            char action[24];
        } control;
        struct {
            bool agy_valid;
            uint8_t agy_5h_pct;
            uint8_t agy_wk_pct;
            bool wb_valid;
            char wb_title[DOCK_QUOTA_TEXT_MAX];
            char wb_val[DOCK_QUOTA_TEXT_MAX];
            char wb_sub[DOCK_QUOTA_TEXT_MAX];
        } quota;
        struct {
            char ssid[33];
            char password[65];
        } wifi;
    } u;
} app_rpc_cmd_t;

typedef struct app_rpc *app_rpc_handle_t;
typedef bool (*app_rpc_cmd_cb_t)(const app_rpc_cmd_t *cmd, void *user_ctx);
typedef esp_err_t (*app_rpc_audio_pull_cb_t)(uint32_t req_id, uint32_t offset,
                                             uint8_t *out, size_t cap,
                                             size_t *out_len, void *user_ctx);
typedef bool (*app_rpc_audio_ack_cb_t)(uint32_t utt_id, void *user_ctx);

typedef struct {
    bool interact_present;
    bool pir_motion;
    bool imu_ready;
    bool auto_rotate;
    uint16_t rotation_deg;
    float ax;
    float ay;
    float az;
    bool camera_ready;
    bool face_detected;
    uint8_t face_count;
    bool tof_ready;
    bool tof_valid;
    uint16_t tof_mm;
    const char *presence_source;
    bool bat_ready;
    uint8_t bat_pct;
    bool bat_charging;
    bool bat_full;
    int16_t bat_mv;
    int16_t bat_ma;
    bool low_bat_active;
    uint8_t low_bat_sec;
    bool screen_sleeping;
    bool auto_sleep;
    dock_presence_phase_t presence_phase;
    bool wifi_connected;
    const char *wifi_ip;
    bool bt_connected;
    bool light_ready;
    uint8_t light_level;
    int light_raw;
    bool mic_ready;
    bool mic_enabled;
    bool mic_speaking;
    uint8_t mic_pending;
    uint8_t mic_level_pct;
} app_rpc_hw_status_t;

/** Register ESP-Iris RPC service 0x4844 (methods 1..5) and retain state handle. */
esp_err_t app_rpc_start(app_rpc_cmd_cb_t cmd_cb, void *user_ctx,
                        app_rpc_handle_t *out_handle);

/** Register direct audio pull/ack handlers serviced inside APP_RPC_METHOD_CONTROL. */
void app_rpc_set_audio_callbacks(app_rpc_handle_t handle,
                                 app_rpc_audio_pull_cb_t pull_cb,
                                 app_rpc_audio_ack_cb_t ack_cb,
                                 void *user_ctx);

/** Unregister all HachimoDock RPC handlers and release state; safe on NULL. */
void app_rpc_stop(app_rpc_handle_t *handle);

/** Publish the latest UI/hardware snapshot served by POLL_STATE. */
void app_rpc_publish_snapshot(app_rpc_handle_t handle, const app_dock_snapshot_t *snapshot,
                              const app_rpc_hw_status_t *hw_status);

/** Start/stop lightweight Wi-Fi HTTP RPC server (port APP_RPC_HTTP_PORT). */
esp_err_t app_rpc_http_start(app_rpc_handle_t handle);
void app_rpc_http_stop(app_rpc_handle_t handle);
bool app_rpc_http_running(app_rpc_handle_t handle);

#ifdef __cplusplus
}
#endif
