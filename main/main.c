// SPDX-License-Identifier: Apache-2.0

#include <math.h>
#include <stdatomic.h>
#include <string.h>

#include "app_audio_rec.h"
#include "app_config.h"
#include "app_connectivity.h"
#include "app_display.h"
#include "app_dock_ui.h"
#include "app_hardware.h"
#include "app_rpc.h"
#include "app_tof.h"
#include "app_vision.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_iris.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "iris_ota_support.h"
#include "iris_screen_mirror.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "ui_bundle.h"

static const char *TAG = "hachimo_dock";

#define BRAIN_PERIOD_MS 40u
#define BRAIN_STACK_BYTES 8192u
#define BRAIN_PRIORITY 4
#define CMD_QUEUE_DEPTH 24

#define FACE_APPEAR_CONFIRM_MS 250u
#define FACE_REWELCOME_ABSENT_MS 4000u
#define FACE_WELCOME_DURATION_MS 3200u
#define FACE_ABSENT_TIMEOUT_MS 12000u
#define FACE_LEAVE_DURATION_MS 3200u
#define PIR_APPEAR_CONFIRM_MS 100u
#define PIR_REWELCOME_ABSENT_MS 10000u
#define PIR_ABSENT_TIMEOUT_MS 30000u
#define TOF_PRESENCE_MIN_MM 20u
#define TOF_PRESENCE_ENTER_MM 1000u
#define TOF_PRESENCE_HOLD_MM 1050u
#define LOW_BAT_THRESHOLD_PCT 15u
#define LOW_BAT_CONFIRM_MS 2000u
#define LOW_BAT_COUNTDOWN_MS 10000u

typedef enum {
    PRESENCE_SRC_NONE = 0,
    PRESENCE_SRC_TOF = 1,
    PRESENCE_SRC_PIR = 2,
    PRESENCE_SRC_CAMERA = 3,
} presence_source_t;

typedef enum {
    MSG_RPC = 1,
    MSG_HW = 2,
} app_msg_kind_t;

typedef struct {
    app_msg_kind_t kind;
    union {
        app_rpc_cmd_t rpc;
        app_hardware_event_type_t hw;
    } u;
} app_msg_t;

static struct {
    esp_gsp_handle_t ui;
    app_dock_ui_handle_t controller;
    app_hardware_handle_t hardware;
    app_audio_rec_handle_t audio_rec;
    app_rpc_handle_t rpc;
    app_tof_handle_t tof;
    app_vision_handle_t vision;
    app_connectivity_handle_t conn;
    QueueHandle_t queue;
    bool auto_rotate;
    bool auto_sleep;
    bool led_enabled;
    uint8_t bright_pct;
    uint8_t vol_pct;
    bool wifi_enabled;
    bool bt_enabled;
    bool haptic_enabled;
    bool auto_brightness;
    bool mic_enabled;
    dock_conn_mode_t conn_mode;
    bool http_rpc_started;
    uint32_t last_bright_apply_ms;
    uint32_t last_auto_bright_ms;
    uint32_t last_touch_ms;
    float smooth_light_lvl;
    bool smooth_light_init;
    uint32_t last_conn_sync_ms;
    dock_presence_phase_t presence_phase;
    uint32_t phase_started_ms;
    bool face_present;
    bool welcomed_once;
    uint8_t face_count;
    bool tof_ready;
    bool tof_valid;
    uint16_t tof_mm;
    presence_source_t presence_source;
    uint32_t face_raw_since_ms;
    bool face_raw_prev;
    uint32_t last_presence_ms;
    uint32_t face_lost_ms;
    bool low_bat_pending;
    uint32_t low_bat_since_ms;
    bool low_bat_active;
    uint32_t low_bat_countdown_start_ms;
    uint8_t low_bat_remain_sec;
    bool low_bat_sim_mode;
    atomic_bool touch_activity;
} application;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static uint8_t load_nvs_u8(const char *key, uint8_t def_val)
{
    nvs_handle_t nvs = 0;
    uint8_t val = def_val;
    if (nvs_open("hachimo", NVS_READONLY, &nvs) == ESP_OK) {
        (void)nvs_get_u8(nvs, key, &val);
        nvs_close(nvs);
    }
    return val;
}

static void save_nvs_u8(const char *key, uint8_t val)
{
    nvs_handle_t nvs = 0;
    if (nvs_open("hachimo", NVS_READWRITE, &nvs) == ESP_OK) {
        if (nvs_set_u8(nvs, key, val) == ESP_OK) {
            (void)nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
}

static bool load_led_enabled(void)
{
    return load_nvs_u8("led_en", 1u) != 0;
}

static void save_led_enabled(bool enabled)
{
    save_nvs_u8("led_en", enabled ? 1u : 0u);
}

static esp_err_t rpc_audio_pull(uint32_t req_id, uint32_t offset, uint8_t *out,
                                size_t cap, size_t *out_len, void *ctx)
{
    (void)ctx;
    return app_audio_rec_pull_chunk(application.audio_rec, req_id, offset, out, cap, out_len);
}

static bool rpc_audio_ack(uint32_t utt_id, void *ctx)
{
    (void)ctx;
    return app_audio_rec_ack(application.audio_rec, utt_id);
}

static bool enqueue_rpc_cmd(const app_rpc_cmd_t *cmd, void *ctx)
{
    (void)ctx;
    if (!cmd || !application.queue) {
        return false;
    }
    app_msg_t msg = {.kind = MSG_RPC};
    msg.u.rpc = *cmd;
    return xQueueSend(application.queue, &msg, 0) == pdTRUE;
}

static void enqueue_hw_event(app_hardware_event_type_t ev, void *ctx)
{
    (void)ctx;
    if (!application.queue || ev == APP_HW_EV_NONE) {
        return;
    }
    app_msg_t msg = {.kind = MSG_HW};
    msg.u.hw = ev;
    (void)xQueueSend(application.queue, &msg, 0);
}

static void IRAM_ATTR on_touch_wake_isr(void *user_ctx)
{
    (void)user_ctx;
    atomic_store_explicit(&application.touch_activity, true, memory_order_release);
}

static const char *presence_source_str(presence_source_t src)
{
    switch (src) {
    case PRESENCE_SRC_TOF:
        return "tof";
    case PRESENCE_SRC_PIR:
        return "pir";
    case PRESENCE_SRC_CAMERA:
        return "camera";
    case PRESENCE_SRC_NONE:
    default:
        return "none";
    }
}

static void wake_display_if_needed(uint32_t t_ms)
{
    if (app_display_is_sleeping()) {
        app_tof_set_sleep_mode(application.tof, false);
        const bool cam_unused =
            app_tof_ready(application.tof) || app_hardware_has_interact(application.hardware);
        app_vision_set_sleep_mode(application.vision, cam_unused);
        app_vision_set_suspended(application.vision, cam_unused);
        (void)app_display_wake();
        if (!app_display_is_sleeping()) {
            app_dock_ui_set_sleeping(application.controller, false);
        }
        app_hardware_set_sleep_mode(application.hardware, false);
        app_connectivity_set_sleep_mode(application.conn, false);
        app_audio_rec_set_enabled(application.audio_rec, application.mic_enabled);
    }
    application.last_presence_ms = t_ms;
}

static void enter_welcome(uint32_t t_ms)
{
    wake_display_if_needed(t_ms);
    application.presence_phase = DOCK_PRESENCE_WELCOME;
    application.phase_started_ms = t_ms;
    application.welcomed_once = true;
    application.last_presence_ms = t_ms;
    app_dock_ui_set_presence(application.controller, DOCK_PRESENCE_WELCOME, t_ms);
}

static void enter_normal(uint32_t t_ms)
{
    wake_display_if_needed(t_ms);
    application.presence_phase = DOCK_PRESENCE_NORMAL;
    application.phase_started_ms = t_ms;
    app_dock_ui_set_presence(application.controller, DOCK_PRESENCE_NORMAL, t_ms);
}

static void enter_leaving(uint32_t t_ms)
{
    if (application.presence_phase == DOCK_PRESENCE_LEAVING ||
        application.presence_phase == DOCK_PRESENCE_SLEEPING) {
        return;
    }
    application.presence_phase = DOCK_PRESENCE_LEAVING;
    application.phase_started_ms = t_ms;
    app_dock_ui_set_presence(application.controller, DOCK_PRESENCE_LEAVING, t_ms);
}

static void enter_sleeping(uint32_t t_ms)
{
    if (application.presence_phase == DOCK_PRESENCE_SLEEPING && app_display_is_sleeping()) {
        return;
    }
    app_dock_ui_set_presence(application.controller, DOCK_PRESENCE_SLEEPING, t_ms);
    app_dock_ui_set_sleeping(application.controller, true);
    app_hardware_set_led(application.hardware, 0, 0, 0, APP_HW_LED_OFF, t_ms);
    const esp_err_t err = app_display_sleep(application.ui);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "app_display_sleep failed (%s); staying awake", esp_err_to_name(err));
        app_dock_ui_set_sleeping(application.controller, false);
        application.presence_phase = DOCK_PRESENCE_NORMAL;
        application.phase_started_ms = t_ms;
        application.last_presence_ms = t_ms;
        app_dock_ui_set_presence(application.controller, DOCK_PRESENCE_NORMAL, t_ms);
        return;
    }
    app_tof_set_sleep_mode(application.tof, true);
    app_vision_set_sleep_mode(application.vision, true);
    app_vision_set_suspended(application.vision, application.presence_source != PRESENCE_SRC_CAMERA);
    app_hardware_set_sleep_mode(application.hardware, true);
    app_connectivity_set_sleep_mode(application.conn, true);
    app_audio_rec_set_enabled(application.audio_rec, false);
    application.presence_phase = DOCK_PRESENCE_SLEEPING;
    application.phase_started_ms = t_ms;
}

static void apply_display_rotation(uint16_t angle_deg)
{
    if (app_display_is_sleeping()) {
        return;
    }
    if (app_display_set_rotation(application.ui, angle_deg) == ESP_OK) {
        app_hardware_sync_orientation(application.hardware, angle_deg);
        app_vision_set_rotation(application.vision, angle_deg);
    }
}

static void handle_rpc_cmd(const app_rpc_cmd_t *cmd, uint32_t t_ms)
{
    switch (cmd->type) {
    case APP_RPC_CMD_SET_AGENT:
        app_dock_ui_set_agent(application.controller, cmd->u.agent.slot, cmd->u.agent.name,
                              cmd->u.agent.state, cmd->u.agent.bubble, cmd->u.agent.active, t_ms);
        break;
    case APP_RPC_CMD_SET_QUOTA:
        app_dock_ui_set_quota(application.controller,
                              cmd->u.quota.agy_valid, cmd->u.quota.agy_5h_pct, cmd->u.quota.agy_wk_pct,
                              cmd->u.quota.wb_valid, cmd->u.quota.wb_title,
                              cmd->u.quota.wb_val, cmd->u.quota.wb_sub);
        break;
    case APP_RPC_CMD_WIFI_CONFIG:
        application.wifi_enabled = true;
        save_nvs_u8("wifi_en", 1u);
        app_connectivity_wifi_connect_cred(application.conn,
                                           cmd->u.wifi.ssid, cmd->u.wifi.password);
        break;
    case APP_RPC_CMD_APPROVAL_REQ:
        enter_normal(t_ms);
        application.last_presence_ms = t_ms;
        app_dock_ui_request_approval(application.controller, cmd->u.approval.id,
                                     cmd->u.approval.agent, cmd->u.approval.tool,
                                     cmd->u.approval.reason, cmd->u.approval.ttl_ms, t_ms);
        break;
    case APP_RPC_CMD_CONTROL:
        if (strcmp(cmd->u.control.action, "face_sleep_on") == 0) {
            application.auto_sleep = true;
            application.last_presence_ms = t_ms;
            break;
        }
        if (strcmp(cmd->u.control.action, "face_sleep_off") == 0) {
            application.auto_sleep = false;
            if (application.presence_phase == DOCK_PRESENCE_SLEEPING ||
                application.presence_phase == DOCK_PRESENCE_LEAVING) {
                enter_normal(t_ms);
            }
            break;
        }
        if (strcmp(cmd->u.control.action, "wake") == 0) {
            application.last_presence_ms = t_ms;
            enter_normal(t_ms);
            break;
        }
        if (strcmp(cmd->u.control.action, "sim_face_enter") == 0) {
            application.face_present = true;
            enter_welcome(t_ms);
            break;
        }
        if (strcmp(cmd->u.control.action, "sim_face_leave") == 0) {
            application.face_present = false;
            application.face_lost_ms = t_ms;
            enter_leaving(t_ms);
            break;
        }
        if (strcmp(cmd->u.control.action, "auto_rot_on") == 0) {
            application.auto_rotate = true;
            break;
        }
        if (strcmp(cmd->u.control.action, "auto_rot_off") == 0) {
            application.auto_rotate = false;
            break;
        }

        if (application.presence_phase == DOCK_PRESENCE_SLEEPING || app_display_is_sleeping()) {
            enter_normal(t_ms);
        }
        application.last_presence_ms = t_ms;

        if (cmd->u.control.page >= 0 && cmd->u.control.page < DOCK_PAGE_COUNT) {
            app_dock_ui_set_page(application.controller, (dock_page_t)cmd->u.control.page);
        }
        if (strcmp(cmd->u.control.action, "pet") == 0) {
            app_dock_ui_pet(application.controller, t_ms);
        } else if (strcmp(cmd->u.control.action, "ask") == 0) {
            app_dock_ui_draw_answer(application.controller, t_ms);
        } else if (strcmp(cmd->u.control.action, "next_page") == 0) {
            app_dock_ui_next_page(application.controller);
        } else if (strcmp(cmd->u.control.action, "prev_page") == 0) {
            app_dock_ui_prev_page(application.controller);
        } else if (strcmp(cmd->u.control.action, "cycle_slot") == 0) {
            app_dock_ui_cycle_slot(application.controller);
        } else if (strcmp(cmd->u.control.action, "demo_on") == 0) {
            app_dock_ui_set_demo(application.controller, true, t_ms);
        } else if (strcmp(cmd->u.control.action, "demo_off") == 0) {
            app_dock_ui_set_demo(application.controller, false, t_ms);
        } else if (strcmp(cmd->u.control.action, "approve") == 0) {
            app_dock_ui_decide_approval(application.controller, true, t_ms);
        } else if (strcmp(cmd->u.control.action, "deny") == 0) {
            app_dock_ui_decide_approval(application.controller, false, t_ms);
        } else if (strcmp(cmd->u.control.action, "fullscreen_on") == 0) {
            app_dock_ui_set_pet_fullscreen(application.controller, true);
        } else if (strcmp(cmd->u.control.action, "fullscreen_off") == 0) {
            app_dock_ui_set_pet_fullscreen(application.controller, false);
        } else if (strcmp(cmd->u.control.action, "fullscreen_toggle") == 0) {
            app_dock_ui_toggle_pet_fullscreen(application.controller);
        } else if (strcmp(cmd->u.control.action, "led_on") == 0) {
            app_dock_ui_set_led_enabled(application.controller, true);
        } else if (strcmp(cmd->u.control.action, "led_off") == 0) {
            app_dock_ui_set_led_enabled(application.controller, false);
        } else if (strcmp(cmd->u.control.action, "led_toggle") == 0) {
            app_dock_ui_toggle_led_enabled(application.controller);
        } else if (strcmp(cmd->u.control.action, "cc_open") == 0) {
            app_dock_ui_set_control_center(application.controller, true, DOCK_CC_SUB_NONE);
        } else if (strcmp(cmd->u.control.action, "cc_close") == 0) {
            app_dock_ui_set_control_center(application.controller, false, DOCK_CC_SUB_NONE);
        } else if (strcmp(cmd->u.control.action, "cc_scroll_down") == 0) {
            app_dock_ui_set_cc_scroll(application.controller, -196);
        } else if (strcmp(cmd->u.control.action, "cc_scroll_up") == 0) {
            app_dock_ui_set_cc_scroll(application.controller, 0);
        } else if (strcmp(cmd->u.control.action, "cc_wifi") == 0) {
            app_dock_ui_set_control_center(application.controller, true, DOCK_CC_SUB_WIFI);
            app_connectivity_wifi_scan(application.conn);
        } else if (strcmp(cmd->u.control.action, "cc_bt") == 0) {
            app_dock_ui_set_control_center(application.controller, true, DOCK_CC_SUB_BT);
            app_connectivity_bt_scan(application.conn);
        } else if (strcmp(cmd->u.control.action, "wifi_on") == 0) {
            application.wifi_enabled = true;
            save_nvs_u8("wifi_en", 1u);
            app_connectivity_set_wifi_enabled(application.conn, true);
        } else if (strcmp(cmd->u.control.action, "wifi_off") == 0) {
            application.wifi_enabled = false;
            save_nvs_u8("wifi_en", 0u);
            app_connectivity_set_wifi_enabled(application.conn, false);
        } else if (strcmp(cmd->u.control.action, "bt_on") == 0) {
            application.bt_enabled = true;
            save_nvs_u8("bt_en", 1u);
            app_connectivity_set_bt_enabled(application.conn, true);
        } else if (strcmp(cmd->u.control.action, "bt_off") == 0) {
            application.bt_enabled = false;
            save_nvs_u8("bt_en", 0u);
            app_connectivity_set_bt_enabled(application.conn, false);
        } else if (strcmp(cmd->u.control.action, "rot_lock_on") == 0) {
            application.auto_rotate = false;
            save_nvs_u8("rot_lock", 1u);
            app_dock_ui_set_rotation_lock(application.controller, true, app_display_get_rotation());
        } else if (strcmp(cmd->u.control.action, "rot_lock_off") == 0) {
            application.auto_rotate = true;
            save_nvs_u8("rot_lock", 0u);
            app_dock_ui_set_rotation_lock(application.controller, false, app_display_get_rotation());
        } else if (strcmp(cmd->u.control.action, "haptic_on") == 0) {
            application.haptic_enabled = true;
            save_nvs_u8("haptic_en", 1u);
            app_hardware_set_haptic_enabled(application.hardware, true);
            app_dock_ui_set_haptic_enabled(application.controller, true);
        } else if (strcmp(cmd->u.control.action, "haptic_off") == 0) {
            application.haptic_enabled = false;
            save_nvs_u8("haptic_en", 0u);
            app_hardware_set_haptic_enabled(application.hardware, false);
            app_dock_ui_set_haptic_enabled(application.controller, false);
        } else if (strcmp(cmd->u.control.action, "auto_bright_on") == 0) {
            application.auto_brightness = true;
            save_nvs_u8("auto_bright", 1u);
            uint8_t lvl = 0;
            const bool lr = app_hardware_get_ambient_light(application.hardware, &lvl, NULL);
            app_dock_ui_set_auto_brightness(application.controller, true, lr, lvl);
        } else if (strcmp(cmd->u.control.action, "auto_bright_off") == 0) {
            application.auto_brightness = false;
            save_nvs_u8("auto_bright", 0u);
            uint8_t lvl = 0;
            const bool lr = app_hardware_get_ambient_light(application.hardware, &lvl, NULL);
            app_dock_ui_set_auto_brightness(application.controller, false, lr, lvl);
        } else if (strcmp(cmd->u.control.action, "mic_on") == 0) {
            application.mic_enabled = true;
            save_nvs_u8("mic_en", 1u);
            app_audio_rec_set_enabled(application.audio_rec, true);
        } else if (strcmp(cmd->u.control.action, "mic_off") == 0) {
            application.mic_enabled = false;
            save_nvs_u8("mic_en", 0u);
            app_audio_rec_set_enabled(application.audio_rec, false);
        } else if (strcmp(cmd->u.control.action, "mic_toggle") == 0) {
            application.mic_enabled = !application.mic_enabled;
            save_nvs_u8("mic_en", application.mic_enabled ? 1u : 0u);
            app_audio_rec_set_enabled(application.audio_rec, application.mic_enabled);
        } else if (strcmp(cmd->u.control.action, "conn_auto") == 0) {
            application.conn_mode = DOCK_CONN_AUTO;
            save_nvs_u8("conn_mode", (uint8_t)DOCK_CONN_AUTO);
            app_conn_status_t cst = {};
            app_connectivity_get_status(application.conn, &cst);
            app_dock_ui_set_conn_mode(application.controller, application.conn_mode,
                                      cst.wifi_connected, cst.wifi_ip);
        } else if (strcmp(cmd->u.control.action, "conn_usb") == 0) {
            application.conn_mode = DOCK_CONN_USB;
            save_nvs_u8("conn_mode", (uint8_t)DOCK_CONN_USB);
            if (application.wifi_enabled) {
                application.wifi_enabled = false;
                save_nvs_u8("wifi_en", 0u);
                app_connectivity_set_wifi_enabled(application.conn, false);
            }
            app_conn_status_t cst = {};
            app_connectivity_get_status(application.conn, &cst);
            app_dock_ui_set_conn_mode(application.controller, application.conn_mode,
                                      cst.wifi_connected, cst.wifi_ip);
        } else if (strcmp(cmd->u.control.action, "conn_wifi") == 0) {
            application.conn_mode = DOCK_CONN_WIFI;
            save_nvs_u8("conn_mode", (uint8_t)DOCK_CONN_WIFI);
            if (!application.wifi_enabled) {
                application.wifi_enabled = true;
                save_nvs_u8("wifi_en", 1u);
                app_connectivity_set_wifi_enabled(application.conn, true);
            }
            app_conn_status_t cst = {};
            app_connectivity_get_status(application.conn, &cst);
            app_dock_ui_set_conn_mode(application.controller, application.conn_mode,
                                      cst.wifi_connected, cst.wifi_ip);
        } else if (strcmp(cmd->u.control.action, "sim_low_bat") == 0) {
            application.low_bat_sim_mode = true;
            application.low_bat_active = true;
            application.low_bat_countdown_start_ms = t_ms;
            application.low_bat_remain_sec = (uint8_t)(LOW_BAT_COUNTDOWN_MS / 1000u);
            app_dock_ui_set_low_battery(application.controller, true, 12u,
                                        application.low_bat_remain_sec, 100u);
        } else if (strcmp(cmd->u.control.action, "sim_low_bat_clear") == 0) {
            application.low_bat_sim_mode = false;
            application.low_bat_pending = false;
            application.low_bat_active = false;
            application.low_bat_remain_sec = 0;
            app_dock_ui_set_low_battery(application.controller, false, 0, 0, 0);
        } else if (strcmp(cmd->u.control.action, "rot_0") == 0) {
            application.auto_rotate = false;
            apply_display_rotation(0);
        } else if (strcmp(cmd->u.control.action, "rot_90") == 0) {
            application.auto_rotate = false;
            apply_display_rotation(90);
        } else if (strcmp(cmd->u.control.action, "rot_180") == 0) {
            application.auto_rotate = false;
            apply_display_rotation(180);
        } else if (strcmp(cmd->u.control.action, "rot_270") == 0) {
            application.auto_rotate = false;
            apply_display_rotation(270);
        }
        break;
    default:
        break;
    }
}

static void trigger_page_primary(dock_page_t page, uint32_t t_ms)
{
    switch (page) {
    case DOCK_PAGE_PET:
        app_dock_ui_pet(application.controller, t_ms);
        break;
    case DOCK_PAGE_ASK:
        app_dock_ui_draw_answer(application.controller, t_ms);
        break;
    default:
        app_hardware_haptic(application.hardware, 25, t_ms);
        break;
    }
}

static void handle_hw_event(app_hardware_event_type_t ev, uint32_t t_ms)
{
    if (ev == APP_HW_EV_MOTION) {
        if (application.presence_phase == DOCK_PRESENCE_SLEEPING || app_display_is_sleeping()) {
            return;
        }
        app_dock_snapshot_t snap = {};
        if (app_dock_ui_get_snapshot(application.controller, &snap) == ESP_OK &&
            !snap.approval_pending && snap.page == DOCK_PAGE_PET &&
            snap.active_state == DOCK_AGENT_SLEEP) {
            app_dock_ui_pet(application.controller, t_ms);
        }
        return;
    }

    application.last_presence_ms = t_ms;
    if (application.presence_phase == DOCK_PRESENCE_SLEEPING || app_display_is_sleeping()) {
        enter_normal(t_ms);
        return;
    }
    if (application.presence_phase == DOCK_PRESENCE_LEAVING) {
        enter_normal(t_ms);
    }

    app_dock_snapshot_t snap = {};
    if (app_dock_ui_get_snapshot(application.controller, &snap) != ESP_OK) {
        return;
    }

    if (snap.approval_pending) {
        if (ev == APP_HW_EV_AI_CLICK || ev == APP_HW_EV_LEFT_PRESS) {
            app_dock_ui_decide_approval(application.controller, true, t_ms);
        } else if (ev == APP_HW_EV_AI_DOUBLE || ev == APP_HW_EV_AI_LONG ||
                   ev == APP_HW_EV_RIGHT_PRESS) {
            app_dock_ui_decide_approval(application.controller, false, t_ms);
        }
        return;
    }

    switch (ev) {
    case APP_HW_EV_AI_CLICK:
        trigger_page_primary(snap.page, t_ms);
        break;
    case APP_HW_EV_AI_DOUBLE:
        app_dock_ui_cycle_slot(application.controller);
        break;
    case APP_HW_EV_AI_LONG:
    case APP_HW_EV_LEFT_PRESS:
        app_dock_ui_next_page(application.controller);
        break;
    case APP_HW_EV_RIGHT_PRESS:
        if (snap.page == DOCK_PAGE_PET) {
            app_dock_ui_cycle_slot(application.controller);
        } else {
            trigger_page_primary(snap.page, t_ms);
        }
        break;
    case APP_HW_EV_MOTION:
        if (snap.page == DOCK_PAGE_PET && snap.active_state == DOCK_AGENT_SLEEP) {
            app_dock_ui_pet(application.controller, t_ms);
        }
        break;
    default:
        break;
    }
}

static void step_presence(uint32_t t_ms, bool approval_pending)
{
    const bool tof_ready = app_tof_ready(application.tof);
    const bool interact_ready = app_hardware_has_interact(application.hardware);
    const bool cam_ready = app_vision_camera_ready(application.vision);
    const presence_source_t next_source =
        tof_ready ? PRESENCE_SRC_TOF
                  : (interact_ready ? PRESENCE_SRC_PIR
                                    : (cam_ready ? PRESENCE_SRC_CAMERA : PRESENCE_SRC_NONE));

    if (next_source != application.presence_source) {
        ESP_LOGI(TAG, "presence source switched: %s -> %s",
                 presence_source_str(application.presence_source),
                 presence_source_str(next_source));
        application.presence_source = next_source;
        application.face_raw_prev = false;
        application.last_presence_ms = t_ms;
    }

    if (!app_display_is_sleeping()) {
        const bool cam_unused = tof_ready || interact_ready;
        app_vision_set_sleep_mode(application.vision, cam_unused);
        app_vision_set_suspended(application.vision, cam_unused);
    }

    application.tof_ready = tof_ready;
    bool has_sample = false;
    bool raw_present = false;

    if (next_source == PRESENCE_SRC_TOF) {
        app_tof_sample_t tsample = {};
        if (app_tof_peek(application.tof, &tsample)) {
            has_sample = true;
            application.tof_valid = tsample.valid;
            application.tof_mm = tsample.valid ? tsample.distance_mm : 0;
            const uint16_t max_mm =
                application.face_present ? TOF_PRESENCE_HOLD_MM : TOF_PRESENCE_ENTER_MM;
            raw_present = tsample.valid &&
                          tsample.distance_mm >= TOF_PRESENCE_MIN_MM &&
                          tsample.distance_mm <= max_mm;
        } else {
            application.tof_valid = false;
            application.tof_mm = 0;
        }
        application.face_count = 0;
    } else if (next_source == PRESENCE_SRC_PIR) {
        application.tof_valid = false;
        application.tof_mm = 0;
        application.face_count = 0;
        has_sample = true;
        raw_present = app_hardware_get_pir_motion(application.hardware);
    } else {
        application.tof_valid = false;
        application.tof_mm = 0;
        if (next_source == PRESENCE_SRC_CAMERA) {
            app_vision_result_t vres = {};
            if (app_vision_peek(application.vision, &vres)) {
                has_sample = true;
                raw_present = vres.has_face;
                application.face_count = vres.has_face ? vres.face_count : 0;
            }
        } else {
            application.face_count = 0;
        }
    }

    const uint32_t confirm_ms =
        (next_source == PRESENCE_SRC_PIR) ? PIR_APPEAR_CONFIRM_MS : FACE_APPEAR_CONFIRM_MS;
    const uint32_t rewelcome_ms =
        (next_source == PRESENCE_SRC_PIR) ? PIR_REWELCOME_ABSENT_MS : FACE_REWELCOME_ABSENT_MS;
    const uint32_t absent_timeout_ms =
        (next_source == PRESENCE_SRC_PIR) ? PIR_ABSENT_TIMEOUT_MS : FACE_ABSENT_TIMEOUT_MS;

    if (has_sample) {
        if (raw_present) {
            if (!application.face_raw_prev) {
                application.face_raw_prev = true;
                application.face_raw_since_ms = t_ms;
            }
            if (!application.face_present &&
                (t_ms - application.face_raw_since_ms) >= confirm_ms) {
                application.face_present = true;
                const bool should_welcome =
                    (application.presence_phase == DOCK_PRESENCE_SLEEPING ||
                     application.presence_phase == DOCK_PRESENCE_LEAVING ||
                     !application.welcomed_once ||
                     (t_ms - application.face_lost_ms) >= rewelcome_ms);
                if (should_welcome) {
                    enter_welcome(t_ms);
                }
            }
            if (application.face_present) {
                application.last_presence_ms = t_ms;
            }
        } else {
            application.face_raw_prev = false;
            if (application.face_present) {
                application.face_present = false;
                application.face_lost_ms = t_ms;
            }
        }
    } else if (next_source == PRESENCE_SRC_NONE) {
        application.face_raw_prev = false;
    }

    switch (application.presence_phase) {
    case DOCK_PRESENCE_WELCOME:
        if ((t_ms - application.phase_started_ms) >= FACE_WELCOME_DURATION_MS) {
            enter_normal(t_ms);
        }
        break;
    case DOCK_PRESENCE_NORMAL:
        if (application.presence_source != PRESENCE_SRC_NONE && application.auto_sleep &&
            !approval_pending && !application.low_bat_active && !application.face_present &&
            (t_ms - application.last_presence_ms) >= absent_timeout_ms) {
            enter_leaving(t_ms);
        }
        break;
    case DOCK_PRESENCE_LEAVING:
        if (approval_pending) {
            enter_normal(t_ms);
        } else if ((t_ms - application.phase_started_ms) >= FACE_LEAVE_DURATION_MS) {
            enter_sleeping(t_ms);
        }
        break;
    case DOCK_PRESENCE_SLEEPING:
    default:
        if (approval_pending) {
            enter_normal(t_ms);
        }
        break;
    }
}

static void step_low_battery(const app_hw_battery_state_t *bat, uint32_t t_ms)
{
    if (application.low_bat_sim_mode) {
        const uint32_t elapsed = t_ms - application.low_bat_countdown_start_ms;
        if (elapsed >= LOW_BAT_COUNTDOWN_MS) {
            application.low_bat_sim_mode = false;
            application.low_bat_active = false;
            application.low_bat_remain_sec = 0;
            app_dock_ui_set_low_battery(application.controller, false, 0, 0, 0);
            return;
        }
        const uint32_t rem_ms = LOW_BAT_COUNTDOWN_MS - elapsed;
        const uint8_t rem_sec = (uint8_t)((rem_ms + 999u) / 1000u);
        const uint8_t prog = (uint8_t)((rem_ms * 100u) / LOW_BAT_COUNTDOWN_MS);
        application.low_bat_remain_sec = rem_sec;
        app_dock_ui_set_low_battery(application.controller, true, 12u, rem_sec, prog);
        return;
    }

    const bool is_low = bat && bat->ready && !bat->charging && !bat->full &&
                        bat->pct < LOW_BAT_THRESHOLD_PCT;
    if (!is_low) {
        if (application.low_bat_active || application.low_bat_pending) {
            application.low_bat_pending = false;
            application.low_bat_active = false;
            application.low_bat_remain_sec = 0;
            app_dock_ui_set_low_battery(application.controller, false, 0, 0, 0);
        }
        return;
    }

    if (!application.low_bat_active) {
        if (!application.low_bat_pending) {
            application.low_bat_pending = true;
            application.low_bat_since_ms = t_ms;
            return;
        }
        if ((t_ms - application.low_bat_since_ms) < LOW_BAT_CONFIRM_MS) {
            return;
        }
        application.low_bat_active = true;
        application.low_bat_countdown_start_ms = t_ms;
        application.low_bat_remain_sec = (uint8_t)(LOW_BAT_COUNTDOWN_MS / 1000u);
        if (application.presence_phase != DOCK_PRESENCE_NORMAL || app_display_is_sleeping()) {
            enter_normal(t_ms);
        }
        app_hardware_haptic(application.hardware, 120, t_ms);
        ESP_LOGW(TAG, "Low battery detected (%u%%); starting %u s shutdown countdown",
                 (unsigned)bat->pct, (unsigned)application.low_bat_remain_sec);
    }

    const uint32_t elapsed = t_ms - application.low_bat_countdown_start_ms;
    if (elapsed >= LOW_BAT_COUNTDOWN_MS) {
        application.low_bat_remain_sec = 0;
        app_dock_ui_set_low_battery(application.controller, true, bat->pct, 0, 0);
        (void)app_dock_ui_tick(application.controller, t_ms);
        ESP_LOGW(TAG, "Low battery countdown expired (%u%%); shutting down", (unsigned)bat->pct);
        vTaskDelay(pdMS_TO_TICKS(150));
        (void)app_display_sleep(application.ui);
        app_hardware_shutdown(application.hardware);
        return;
    }

    const uint32_t rem_ms = LOW_BAT_COUNTDOWN_MS - elapsed;
    const uint8_t rem_sec = (uint8_t)((rem_ms + 999u) / 1000u);
    const uint8_t prog = (uint8_t)((rem_ms * 100u) / LOW_BAT_COUNTDOWN_MS);
    application.low_bat_remain_sec = rem_sec;
    app_dock_ui_set_low_battery(application.controller, true, bat->pct, rem_sec, prog);
}

static void handle_cc_actions(uint32_t t_ms)
{
    dock_cc_action_t act = {};
    while (app_dock_ui_take_cc_action(application.controller, &act)) {
        switch (act.type) {
        case DOCK_CC_ACT_BRIGHTNESS:
            application.bright_pct = (uint8_t)act.arg;
            if (application.auto_brightness) {
                application.auto_brightness = false;
                save_nvs_u8("auto_bright", 0u);
            }
            if ((t_ms - application.last_bright_apply_ms) >= 120u) {
                application.last_bright_apply_ms = t_ms;
                (void)app_display_set_brightness(application.ui, application.bright_pct);
            }
            break;
        case DOCK_CC_ACT_BRIGHTNESS_COMMIT:
            application.bright_pct = (uint8_t)act.arg;
            if (application.auto_brightness) {
                application.auto_brightness = false;
                save_nvs_u8("auto_bright", 0u);
            }
            application.last_bright_apply_ms = t_ms;
            (void)app_display_set_brightness(application.ui, application.bright_pct);
            save_nvs_u8("bright_pct", application.bright_pct);
            break;
        case DOCK_CC_ACT_VOLUME:
            application.vol_pct = (uint8_t)act.arg;
            (void)app_hardware_set_volume(application.hardware, application.vol_pct);
            break;
        case DOCK_CC_ACT_VOLUME_COMMIT:
            application.vol_pct = (uint8_t)act.arg;
            (void)app_hardware_set_volume(application.hardware, application.vol_pct);
            save_nvs_u8("vol_pct", application.vol_pct);
            break;
        case DOCK_CC_ACT_ROT_LOCK: {
            const bool locked = (act.arg != 0);
            application.auto_rotate = !locked;
            save_nvs_u8("rot_lock", locked ? 1u : 0u);
            app_dock_ui_set_rotation_lock(application.controller, locked,
                                          app_display_get_rotation());
            break;
        }
        case DOCK_CC_ACT_WIFI_TOGGLE:
            application.wifi_enabled = (act.arg != 0);
            save_nvs_u8("wifi_en", application.wifi_enabled ? 1u : 0u);
            app_connectivity_set_wifi_enabled(application.conn, application.wifi_enabled);
            break;
        case DOCK_CC_ACT_WIFI_SCAN:
            application.wifi_enabled = true;
            save_nvs_u8("wifi_en", 1u);
            app_connectivity_wifi_scan(application.conn);
            break;
        case DOCK_CC_ACT_WIFI_CONNECT_ITEM: {
            const uint8_t idx = (uint8_t)act.arg;
            app_conn_status_t st = {};
            app_connectivity_get_status(application.conn, &st);
            if (idx < st.wifi_count) {
                const app_conn_wifi_item_t *it = &st.wifi_items[idx];
                if (!it->secured || app_connectivity_has_saved_wifi(it->ssid)) {
                    app_connectivity_wifi_connect_item(application.conn, idx);
                } else {
                    app_dock_ui_open_wifi_pwd(application.controller, it->ssid);
                }
            }
            break;
        }
        case DOCK_CC_ACT_WIFI_CONNECT_CRED: {
            char ssid[33] = {};
            char pass[65] = {};
            if (app_dock_ui_take_wifi_cred(application.controller, ssid, sizeof(ssid),
                                           pass, sizeof(pass))) {
                application.wifi_enabled = true;
                save_nvs_u8("wifi_en", 1u);
                app_connectivity_wifi_connect_cred(application.conn, ssid, pass);
            }
            memset(pass, 0, sizeof(pass));
            break;
        }
        case DOCK_CC_ACT_WIFI_DISCONNECT:
            app_connectivity_wifi_disconnect(application.conn);
            break;
        case DOCK_CC_ACT_BT_TOGGLE:
            application.bt_enabled = (act.arg != 0);
            save_nvs_u8("bt_en", application.bt_enabled ? 1u : 0u);
            app_connectivity_set_bt_enabled(application.conn, application.bt_enabled);
            break;
        case DOCK_CC_ACT_BT_SCAN:
            application.bt_enabled = true;
            save_nvs_u8("bt_en", 1u);
            app_connectivity_bt_scan(application.conn);
            break;
        case DOCK_CC_ACT_BT_CONNECT_ITEM:
            app_connectivity_bt_connect_item(application.conn, (uint8_t)act.arg);
            break;
        case DOCK_CC_ACT_BT_DISCONNECT:
            app_connectivity_bt_disconnect(application.conn);
            break;
        case DOCK_CC_ACT_HAPTIC_TOGGLE:
            application.haptic_enabled = (act.arg != 0);
            save_nvs_u8("haptic_en", application.haptic_enabled ? 1u : 0u);
            app_hardware_set_haptic_enabled(application.hardware, application.haptic_enabled);
            break;
        case DOCK_CC_ACT_AUTO_BRIGHT_TOGGLE:
            application.auto_brightness = (act.arg != 0);
            save_nvs_u8("auto_bright", application.auto_brightness ? 1u : 0u);
            application.last_auto_bright_ms = 0;
            break;
        case DOCK_CC_ACT_MIC_TOGGLE:
            application.mic_enabled = (act.arg != 0);
            save_nvs_u8("mic_en", application.mic_enabled ? 1u : 0u);
            app_audio_rec_set_enabled(application.audio_rec, application.mic_enabled);
            break;
        case DOCK_CC_ACT_CONN_MODE: {
            dock_conn_mode_t next_mode = (dock_conn_mode_t)act.arg;
            if (next_mode > DOCK_CONN_WIFI) {
                next_mode = DOCK_CONN_AUTO;
            }
            application.conn_mode = next_mode;
            save_nvs_u8("conn_mode", (uint8_t)next_mode);
            if (next_mode == DOCK_CONN_WIFI && !application.wifi_enabled) {
                application.wifi_enabled = true;
                save_nvs_u8("wifi_en", 1u);
                app_connectivity_set_wifi_enabled(application.conn, true);
            } else if (next_mode == DOCK_CONN_USB && application.wifi_enabled) {
                application.wifi_enabled = false;
                save_nvs_u8("wifi_en", 0u);
                app_connectivity_set_wifi_enabled(application.conn, false);
            }
            break;
        }
        default:
            break;
        }
    }
}

static void step_auto_brightness(uint32_t t_ms)
{
    if (!application.auto_brightness || app_display_is_sleeping()) {
        return;
    }
    if (application.last_touch_ms != 0 && (t_ms - application.last_touch_ms) < 2500u) {
        return;
    }
    if (application.last_auto_bright_ms != 0 &&
        (t_ms - application.last_auto_bright_ms) < 1000u) {
        return;
    }
    uint8_t light_lvl = 0;
    if (!app_hardware_get_ambient_light(application.hardware, &light_lvl, NULL)) {
        return;
    }
    application.last_auto_bright_ms = t_ms;

    if (!application.smooth_light_init) {
        application.smooth_light_lvl = (float)light_lvl;
        application.smooth_light_init = true;
    } else {
        application.smooth_light_lvl =
            application.smooth_light_lvl * 0.75f + (float)light_lvl * 0.25f;
    }

    if (application.last_bright_apply_ms != 0 &&
        (t_ms - application.last_bright_apply_ms) < 3000u) {
        return;
    }

    float clamped = application.smooth_light_lvl;
    if (clamped < 0.0f) {
        clamped = 0.0f;
    } else if (clamped > 100.0f) {
        clamped = 100.0f;
    }
    const float norm = powf(clamped / 100.0f, 1.15f);
    int computed = (int)lroundf(12.0f + norm * 76.0f);
    if (computed < 12) {
        computed = 12;
    } else if (computed > 88) {
        computed = 88;
    }

    const int cur = (int)application.bright_pct;
    const int diff = computed - cur;
    const int adiff = (diff < 0) ? -diff : diff;
    if (adiff < 10) {
        return;
    }

    application.bright_pct = (uint8_t)computed;
    application.last_bright_apply_ms = t_ms;
    (void)app_display_set_brightness(application.ui, application.bright_pct);
    app_dock_ui_set_brightness(application.controller, application.bright_pct);
}

static void sync_connectivity_to_ui(uint32_t t_ms, app_conn_status_t *out_conn)
{
    app_conn_status_t st = {};
    app_connectivity_get_status(application.conn, &st);
    if (out_conn) {
        *out_conn = st;
    }
    if ((t_ms - application.last_conn_sync_ms) < 250u) {
        return;
    }
    application.last_conn_sync_ms = t_ms;

    dock_cc_list_item_t wifi_items[DOCK_CC_MAX_ITEMS] = {};
    for (uint8_t i = 0; i < st.wifi_count && i < DOCK_CC_MAX_ITEMS; ++i) {
        wifi_items[i].valid = true;
        wifi_items[i].connected = st.wifi_items[i].connected;
        snprintf(wifi_items[i].name, sizeof(wifi_items[i].name), "%s", st.wifi_items[i].ssid);
        snprintf(wifi_items[i].meta, sizeof(wifi_items[i].meta), "%d dBm · %s%s",
                 (int)st.wifi_items[i].rssi,
                 st.wifi_items[i].secured ? "加密" : "开放",
                 st.wifi_items[i].connected ? " · 已连接" : "");
    }
    app_dock_ui_set_wifi_state(application.controller, st.wifi_enabled, st.wifi_connected,
                               st.wifi_scanning, st.wifi_ssid, st.wifi_status,
                               wifi_items, st.wifi_count);

    dock_cc_list_item_t bt_items[DOCK_CC_MAX_ITEMS] = {};
    for (uint8_t i = 0; i < st.bt_count && i < DOCK_CC_MAX_ITEMS; ++i) {
        bt_items[i].valid = true;
        bt_items[i].connected = st.bt_items[i].connected;
        snprintf(bt_items[i].name, sizeof(bt_items[i].name), "%s", st.bt_items[i].name);
        snprintf(bt_items[i].meta, sizeof(bt_items[i].meta), "%s · %d dBm%s",
                 st.bt_items[i].addr_str, (int)st.bt_items[i].rssi,
                 st.bt_items[i].connected ? " · 已连接" : "");
    }
    app_dock_ui_set_bt_state(application.controller, st.bt_enabled, st.bt_connected,
                             st.bt_scanning, st.bt_peer, st.bt_status,
                             bt_items, st.bt_count);
    app_dock_ui_set_rotation_lock(application.controller, !application.auto_rotate,
                                  app_display_get_rotation());
}

static void brain_task(void *arg)
{
    (void)arg;
    app_msg_t msg;
    while (true) {
        const uint32_t t_ms = now_ms();
        while (xQueueReceive(application.queue, &msg, 0) == pdTRUE) {
            if (msg.kind == MSG_RPC) {
                handle_rpc_cmd(&msg.u.rpc, t_ms);
            } else if (msg.kind == MSG_HW) {
                handle_hw_event(msg.u.hw, t_ms);
            }
        }

        if (atomic_exchange_explicit(&application.touch_activity, false, memory_order_acq_rel)) {
            application.last_touch_ms = t_ms;
            application.last_presence_ms = t_ms;
            if (application.presence_phase == DOCK_PRESENCE_SLEEPING ||
                application.presence_phase == DOCK_PRESENCE_LEAVING ||
                app_display_is_sleeping()) {
                enter_normal(t_ms);
            }
        }

        app_hardware_tick(application.hardware, t_ms);
        if (application.auto_rotate && !app_display_is_sleeping()) {
            uint16_t target_angle = 0;
            if (app_hardware_take_orientation(application.hardware, &target_angle)) {
                apply_display_rotation(target_angle);
            }
        }

        app_dock_snapshot_t pre_snap = {};
        const bool approval_pending =
            (app_dock_ui_get_snapshot(application.controller, &pre_snap) == ESP_OK) &&
            pre_snap.approval_pending;
        step_presence(t_ms, approval_pending);

        app_hw_battery_state_t bat = {};
        app_hardware_get_battery(application.hardware, &bat);
        app_dock_ui_set_device_power(application.controller, bat.ready, bat.pct,
                                     bat.charging, bat.full);
        step_low_battery(&bat, t_ms);

        handle_cc_actions(t_ms);
        step_auto_brightness(t_ms);
        app_conn_status_t conn_st = {};
        sync_connectivity_to_ui(t_ms, &conn_st);

        (void)app_dock_ui_tick(application.controller, t_ms);

        const uint16_t haptic_ms = app_dock_ui_take_haptic_ms(application.controller);
        if (haptic_ms > 0) {
            app_hardware_haptic(application.hardware, haptic_ms, t_ms);
        }

        app_dock_snapshot_t snap = {};
        if (app_dock_ui_get_snapshot(application.controller, &snap) == ESP_OK) {
            if (snap.led_enabled != application.led_enabled) {
                application.led_enabled = snap.led_enabled;
                save_led_enabled(snap.led_enabled);
            }
            app_hardware_set_led(application.hardware, snap.led_r, snap.led_g, snap.led_b,
                                 (app_hw_led_mode_t)snap.led_mode, t_ms);
            app_hw_imu_state_t imu = {};
            app_hardware_get_imu(application.hardware, &imu);
            uint8_t light_lvl = 0;
            int light_raw = 0;
            const bool light_ready =
                app_hardware_get_ambient_light(application.hardware, &light_lvl, &light_raw);
            app_dock_ui_set_auto_brightness(application.controller, application.auto_brightness,
                                            light_ready, light_lvl);
            app_audio_rec_status_t mic_st = {};
            app_audio_rec_get_status(application.audio_rec, &mic_st);
            app_dock_ui_set_mic_state(application.controller, mic_st.ready,
                                      mic_st.enabled, mic_st.speaking, mic_st.pending_count);
            const bool wifi_up = conn_st.wifi_connected && conn_st.wifi_ip[0] != '\0';
            if (wifi_up && !application.http_rpc_started) {
                if (app_rpc_http_start(application.rpc) == ESP_OK) {
                    application.http_rpc_started = true;
                }
            } else if (!wifi_up && application.http_rpc_started) {
                app_rpc_http_stop(application.rpc);
                application.http_rpc_started = false;
            }
            app_dock_ui_set_conn_mode(application.controller, application.conn_mode,
                                      conn_st.wifi_connected, conn_st.wifi_ip);
            const app_rpc_hw_status_t hw_status = {
                .interact_present = app_hardware_has_interact(application.hardware),
                .pir_motion = app_hardware_get_pir_motion(application.hardware),
                .imu_ready = imu.ready,
                .auto_rotate = application.auto_rotate,
                .rotation_deg = app_display_get_rotation(),
                .ax = imu.ax,
                .ay = imu.ay,
                .az = imu.az,
                .camera_ready = app_vision_camera_ready(application.vision),
                .face_detected = application.face_present,
                .face_count = application.face_count,
                .tof_ready = application.tof_ready,
                .tof_valid = application.tof_valid,
                .tof_mm = application.tof_mm,
                .presence_source = presence_source_str(application.presence_source),
                .bat_ready = bat.ready,
                .bat_pct = bat.pct,
                .bat_charging = bat.charging,
                .bat_full = bat.full,
                .bat_mv = bat.voltage_mv,
                .bat_ma = bat.current_ma,
                .low_bat_active = application.low_bat_active,
                .low_bat_sec = application.low_bat_remain_sec,
                .screen_sleeping = app_display_is_sleeping(),
                .auto_sleep = application.auto_sleep,
                .presence_phase = application.presence_phase,
                .wifi_connected = conn_st.wifi_connected,
                .wifi_ip = conn_st.wifi_ip,
                .bt_connected = conn_st.bt_connected,
                .light_ready = light_ready,
                .light_level = light_lvl,
                .light_raw = light_raw,
                .mic_ready = mic_st.ready,
                .mic_enabled = mic_st.enabled,
                .mic_speaking = mic_st.speaking,
                .mic_pending = mic_st.pending_count,
                .mic_level_pct = mic_st.level_pct,
            };
            app_rpc_publish_snapshot(application.rpc, &snap, &hw_status);
        }

        const uint32_t period_ms = app_display_is_sleeping() ? 250u : BRAIN_PERIOD_MS;
        vTaskDelay(pdMS_TO_TICKS(period_ms));
    }
}

void app_main(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_iris_boot_probe());
    ESP_ERROR_CHECK(nvs_flash_init());
    /* Recovery must remain reachable even when the UI bundle cannot be loaded. */
    iris_ota_support_start();

    app_config_wifi_t wifi;
    const esp_err_t wifi_err = app_config_load_wifi(&wifi);
    if (wifi_err == ESP_OK) {
        ESP_LOGI(TAG, "Shared Wi-Fi configuration available");
    } else if (wifi_err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "Wi-Fi unconfigured; set it up in Vibe Mode");
    } else {
        ESP_LOGW(TAG, "Shared Wi-Fi configuration unavailable (%s)", esp_err_to_name(wifi_err));
    }
    mbedtls_platform_zeroize(&wifi, sizeof(wifi));

    ESP_LOGI(TAG, "boot memory before display: PSRAM free %u largest %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

    esp_gsp_config_t config;
    const esp_err_t err = ui_bundle_open(&config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "GSP UI unavailable (0x%x); Recovery RPC remains active", err);
        return;
    }
    esp_gsp_esp_lcd_config_t display;
    const esp_err_t display_err = app_display_init(&display);
    if (display_err != ESP_OK) {
        ESP_LOGE(TAG, "Display unavailable (0x%x); Recovery RPC remains active", display_err);
        return;
    }
    display.touch_wake_from_isr = on_touch_wake_isr;
    display.touch_wake_user_ctx = NULL;

    ESP_ERROR_CHECK(iris_screen_mirror_init());
    ESP_ERROR_CHECK(esp_gsp_esp_lcd_start(&config, &display, &application.ui));
    ESP_ERROR_CHECK(iris_screen_mirror_attach(application.ui));
    const esp_err_t ui_err = app_dock_ui_create(application.ui, &application.controller);
    if (ui_err != ESP_OK) {
        ESP_LOGE(TAG, "app_dock_ui_create failed: %d (0x%x)", (int)ui_err, (unsigned)ui_err);
        ESP_ERROR_CHECK(ui_err);
    }

    const bool rot_locked = (load_nvs_u8("rot_lock", 0u) != 0);
    application.auto_rotate = !rot_locked;
    application.auto_sleep = true;
    application.led_enabled = load_led_enabled();
    application.bright_pct = load_nvs_u8("bright_pct", 70u);
    if (application.bright_pct < 10u || application.bright_pct > 100u) {
        application.bright_pct = 70u;
    }
    application.vol_pct = load_nvs_u8("vol_pct", 70u);
    if (application.vol_pct > 100u) {
        application.vol_pct = 70u;
    }
    application.wifi_enabled = (load_nvs_u8("wifi_en", 0u) != 0);
    application.bt_enabled = (load_nvs_u8("bt_en", 0u) != 0);
    application.haptic_enabled = (load_nvs_u8("haptic_en", 1u) != 0);
    application.auto_brightness = (load_nvs_u8("auto_bright", 1u) != 0);
    application.mic_enabled = (load_nvs_u8("mic_en", 1u) != 0);
    const uint8_t saved_conn_mode = load_nvs_u8("conn_mode", 0u);
    application.conn_mode = (saved_conn_mode <= (uint8_t)DOCK_CONN_WIFI)
                                ? (dock_conn_mode_t)saved_conn_mode
                                : DOCK_CONN_AUTO;
    if (application.conn_mode == DOCK_CONN_WIFI && !application.wifi_enabled) {
        application.wifi_enabled = true;
    }

    app_dock_ui_set_led_enabled(application.controller, application.led_enabled);
    app_dock_ui_set_brightness(application.controller, application.bright_pct);
    app_dock_ui_set_auto_brightness(application.controller, application.auto_brightness, false, 0);
    app_dock_ui_set_volume(application.controller, application.vol_pct);
    app_dock_ui_set_haptic_enabled(application.controller, application.haptic_enabled);
    app_dock_ui_set_rotation_lock(application.controller, rot_locked, app_display_get_rotation());
    app_dock_ui_set_mic_state(application.controller, false, application.mic_enabled, false, 0);
    app_dock_ui_set_conn_mode(application.controller, application.conn_mode, false, "");
    (void)app_display_set_brightness(application.ui, application.bright_pct);

    application.presence_phase = DOCK_PRESENCE_NORMAL;
    application.last_presence_ms = now_ms();
    atomic_init(&application.touch_activity, false);
    application.queue = xQueueCreate(CMD_QUEUE_DEPTH, sizeof(app_msg_t));
    ESP_ERROR_CHECK(application.queue != NULL ? ESP_OK : ESP_ERR_NO_MEM);
    if (app_audio_rec_start(application.mic_enabled, &application.audio_rec) != ESP_OK) {
        ESP_LOGW(TAG, "microphone recorder unavailable; DayTalk disabled");
        application.audio_rec = NULL;
    }
    ESP_LOGI(TAG, "PSRAM after UI+audio: free %u largest %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    ESP_ERROR_CHECK(app_hardware_start(enqueue_hw_event, NULL, &application.hardware));
    app_hardware_set_haptic_enabled(application.hardware, application.haptic_enabled);
    (void)app_hardware_set_volume(application.hardware, application.vol_pct);
    if (app_tof_start(&application.tof) != ESP_OK) {
        ESP_LOGW(TAG, "ToF pipeline unavailable; using camera fallback");
        application.tof = NULL;
    }
    const bool vision_start_suspended =
        app_hardware_has_interact(application.hardware) || app_tof_ready(application.tof);
    if (app_vision_start_ex(vision_start_suspended, &application.vision) != ESP_OK) {
        ESP_LOGW(TAG, "vision pipeline unavailable; running without face detection");
        application.vision = NULL;
    }
    ESP_ERROR_CHECK(app_connectivity_start(application.wifi_enabled, application.bt_enabled,
                                           &application.conn));
    ESP_ERROR_CHECK(app_rpc_start(enqueue_rpc_cmd, NULL, &application.rpc));
    app_rpc_set_audio_callbacks(application.rpc, rpc_audio_pull, rpc_audio_ack, NULL);

    if (xTaskCreate(brain_task, "dock_brain", BRAIN_STACK_BYTES, NULL, BRAIN_PRIORITY, NULL) != pdPASS) {
        ESP_LOGE(TAG, "failed to create dock_brain task");
        return;
    }

    ESP_LOGI(TAG, "HachimoDock ready");
}
