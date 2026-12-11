// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_gsp.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DOCK_MAX_AGENTS 3
#define DOCK_AGENT_NAME_MAX 16
#define DOCK_BUBBLE_MAX 96
#define DOCK_APPROVAL_ID_MAX 64
#define DOCK_APPROVAL_TOOL_MAX 48
#define DOCK_APPROVAL_REASON_MAX 128
#define DOCK_ANSWER_MAX 80
#define DOCK_HOST_MAX 32
#define DOCK_QUOTA_TEXT_MAX 32

typedef struct app_dock_ui *app_dock_ui_handle_t;

typedef enum {
    DOCK_PAGE_PET = 0,
    DOCK_PAGE_FOCUS = 1,
    DOCK_PAGE_MUYU = 2,
    DOCK_PAGE_PC = 3,
    DOCK_PAGE_ASK = 4,
    DOCK_PAGE_COUNT = 5,
} dock_page_t;

typedef enum {
    DOCK_AGENT_IDLE = 0,
    DOCK_AGENT_THINKING = 1,
    DOCK_AGENT_WORKING = 2,
    DOCK_AGENT_WAITING = 3,
    DOCK_AGENT_DONE = 4,
    DOCK_AGENT_ERROR = 5,
    DOCK_AGENT_SLEEP = 6,
} dock_agent_state_t;

typedef enum {
    DOCK_DECISION_NONE = 0,
    DOCK_DECISION_ALLOW = 1,
    DOCK_DECISION_DENY = 2,
    DOCK_DECISION_EXPIRED = 3,
} dock_decision_t;

typedef enum {
    DOCK_LED_OFF = 0,
    DOCK_LED_SOLID = 1,
    DOCK_LED_BREATHE = 2,
    DOCK_LED_CHASE = 3,
    DOCK_LED_PULSE = 4,
} dock_led_mode_t;

typedef enum {
    DOCK_PRESENCE_NORMAL = 0,
    DOCK_PRESENCE_WELCOME = 1,
    DOCK_PRESENCE_LEAVING = 2,
    DOCK_PRESENCE_SLEEPING = 3,
} dock_presence_phase_t;

typedef enum {
    DOCK_CC_SUB_NONE = 0,
    DOCK_CC_SUB_WIFI = 1,
    DOCK_CC_SUB_BT = 2,
} dock_cc_sub_t;

typedef enum {
    DOCK_CC_ACT_NONE = 0,
    DOCK_CC_ACT_BRIGHTNESS,
    DOCK_CC_ACT_BRIGHTNESS_COMMIT,
    DOCK_CC_ACT_VOLUME,
    DOCK_CC_ACT_VOLUME_COMMIT,
    DOCK_CC_ACT_ROT_LOCK,
    DOCK_CC_ACT_WIFI_TOGGLE,
    DOCK_CC_ACT_WIFI_SCAN,
    DOCK_CC_ACT_WIFI_CONNECT_ITEM,
    DOCK_CC_ACT_WIFI_CONNECT_CRED,
    DOCK_CC_ACT_WIFI_DISCONNECT,
    DOCK_CC_ACT_BT_TOGGLE,
    DOCK_CC_ACT_BT_SCAN,
    DOCK_CC_ACT_BT_CONNECT_ITEM,
    DOCK_CC_ACT_BT_DISCONNECT,
    DOCK_CC_ACT_HAPTIC_TOGGLE,
    DOCK_CC_ACT_AUTO_BRIGHT_TOGGLE,
    DOCK_CC_ACT_MIC_TOGGLE,
} dock_cc_action_type_t;

typedef struct {
    dock_cc_action_type_t type;
    int32_t arg;
} dock_cc_action_t;

#define DOCK_CC_MAX_ITEMS 4

typedef struct {
    bool valid;
    bool connected;
    char name[36];
    char meta[48];
} dock_cc_list_item_t;

typedef struct {
    bool active;
    dock_agent_state_t state;
    char name[DOCK_AGENT_NAME_MAX];
    char bubble[DOCK_BUBBLE_MAX];
} dock_agent_slot_t;

typedef struct {
    uint8_t cpu_pct;
    uint8_t mem_pct;
    uint8_t bat_pct;
    bool charging;
    bool online;
    char clock_str[8];
    char host[DOCK_HOST_MAX];
    uint32_t updated_ms;
} dock_pc_stats_t;

typedef struct {
    bool pending;
    char id[DOCK_APPROVAL_ID_MAX];
    char agent[DOCK_AGENT_NAME_MAX];
    char tool[DOCK_APPROVAL_TOOL_MAX];
    char reason[DOCK_APPROVAL_REASON_MAX];
    uint32_t ttl_ms;
    uint32_t started_ms;
    char last_decided_id[DOCK_APPROVAL_ID_MAX];
    dock_decision_t last_decision;
} dock_approval_state_t;

typedef struct {
    dock_page_t page;
    uint8_t active_slot;
    dock_agent_state_t active_state;
    uint32_t merit;
    bool muyu_auto;
    bool pomo_running;
    bool pomo_break;
    uint16_t pomo_remain_sec;
    uint16_t pomo_completed;
    bool pc_online;
    bool demo_mode;
    bool approval_pending;
    char approval_id[DOCK_APPROVAL_ID_MAX];
    char last_decided_id[DOCK_APPROVAL_ID_MAX];
    dock_decision_t last_decision;
    uint8_t led_r;
    uint8_t led_g;
    uint8_t led_b;
    dock_led_mode_t led_mode;
    bool led_enabled;
    dock_presence_phase_t presence_phase;
    bool sleeping;
    bool pet_fullscreen;
    uint8_t pet_frame_idx;
    bool cc_open;
    dock_cc_sub_t cc_sub;
    uint8_t brightness_pct;
    uint8_t volume_pct;
    bool rot_locked;
    bool wifi_enabled;
    bool bt_enabled;
    bool haptic_enabled;
    bool auto_brightness;
    bool mic_enabled;
    bool mic_speaking;
    bool agy_quota_valid;
    uint8_t agy_5h_pct;
    uint8_t agy_wk_pct;
    bool wb_quota_valid;
    char wb_val[DOCK_QUOTA_TEXT_MAX];
    uint32_t frames;
    esp_gsp_err_t last_error;
} app_dock_snapshot_t;

/** Create the portable HachimoDock UI controller for an active GSP instance. */
esp_gsp_err_t app_dock_ui_create(esp_gsp_handle_t ui, app_dock_ui_handle_t *out_handle);

/** Destroy the controller and detach GSP callbacks; safe on NULL. */
esp_gsp_err_t app_dock_ui_destroy(app_dock_ui_handle_t *handle);

/** Advance animations, timers and state sync; call periodically at ~30 Hz. */
esp_gsp_err_t app_dock_ui_tick(app_dock_ui_handle_t handle, uint32_t now_ms);

/** Read an immutable UI and feedback snapshot for hardware/RPC callers. */
esp_gsp_err_t app_dock_ui_get_snapshot(app_dock_ui_handle_t handle, app_dock_snapshot_t *out_snapshot);

/** Check and consume a pending haptic trigger duration in milliseconds (0 if none). */
uint16_t app_dock_ui_take_haptic_ms(app_dock_ui_handle_t handle);

/** Switch the active screen page (or step relatively via next/prev). */
void app_dock_ui_set_page(app_dock_ui_handle_t handle, dock_page_t page);
void app_dock_ui_next_page(app_dock_ui_handle_t handle);
void app_dock_ui_prev_page(app_dock_ui_handle_t handle);

/** Select or cycle the active AI agent slot (0..2). */
void app_dock_ui_set_active_slot(app_dock_ui_handle_t handle, uint8_t slot);
void app_dock_ui_cycle_slot(app_dock_ui_handle_t handle);

/** Update an AI agent slot from desktop bridge or demo mode. */
void app_dock_ui_set_agent(app_dock_ui_handle_t handle, uint8_t slot,
                           const char *name, dock_agent_state_t state,
                           const char *bubble, bool active, uint32_t now_ms);

/** Update AGY 5h/weekly quota percentages and WorkBuddy credit metrics. */
void app_dock_ui_set_quota(app_dock_ui_handle_t handle,
                           bool agy_valid, uint8_t agy_5h_pct, uint8_t agy_wk_pct,
                           bool wb_valid, const char *wb_title,
                           const char *wb_val, const char *wb_sub);

/** Update PC telemetry snapshot from the host bridge. */
void app_dock_ui_set_pc_stats(app_dock_ui_handle_t handle, uint8_t cpu_pct,
                              uint8_t mem_pct, uint8_t bat_pct, bool charging,
                              const char *clock_str, const char *host, uint32_t now_ms);

/** Present an interactive tool approval modal (ignored if duplicate/empty). */
void app_dock_ui_request_approval(app_dock_ui_handle_t handle, const char *id,
                                  const char *agent, const char *tool,
                                  const char *reason, uint32_t ttl_ms, uint32_t now_ms);

/** Resolve a pending approval modal cleanly via button or RPC control. */
void app_dock_ui_decide_approval(app_dock_ui_handle_t handle, bool allow, uint32_t now_ms);

/** Trigger user actions (pet, wooden fish tap, pomodoro toggle, answer draw). */
void app_dock_ui_pet(app_dock_ui_handle_t handle, uint32_t now_ms);
void app_dock_ui_tap_muyu(app_dock_ui_handle_t handle, uint32_t now_ms);
void app_dock_ui_toggle_pomo(app_dock_ui_handle_t handle, uint32_t now_ms);
void app_dock_ui_draw_answer(app_dock_ui_handle_t handle, uint32_t now_ms);
void app_dock_ui_set_demo(app_dock_ui_handle_t handle, bool enabled, uint32_t now_ms);

/** Set human-presence animation phase (normal / welcome / leaving / sleeping). */
void app_dock_ui_set_presence(app_dock_ui_handle_t handle, dock_presence_phase_t phase, uint32_t now_ms);

/** Notify UI controller whether display is paused/sleeping to skip GSP setters and force resync on wake. */
void app_dock_ui_set_sleeping(app_dock_ui_handle_t handle, bool sleeping);

/** Enter or exit full-screen pet view on the pet page. */
void app_dock_ui_set_pet_fullscreen(app_dock_ui_handle_t handle, bool enabled);
void app_dock_ui_toggle_pet_fullscreen(app_dock_ui_handle_t handle);

/** Update onboard device battery percentage and charging status badge. */
void app_dock_ui_set_device_power(app_dock_ui_handle_t handle, bool ready,
                                  uint8_t bat_pct, bool charging, bool full);

/** Enable or disable InteractionBoard ambient RGB LED output. */
void app_dock_ui_set_led_enabled(app_dock_ui_handle_t handle, bool enabled);
void app_dock_ui_toggle_led_enabled(app_dock_ui_handle_t handle);

/** Show or hide the top-level low-battery auto-shutdown countdown modal. */
void app_dock_ui_set_low_battery(app_dock_ui_handle_t handle, bool active,
                                 uint8_t bat_pct, uint8_t remain_sec, uint8_t progress_pct);

/** Control Center visibility, settings state, and WiFi/BT list synchronization. */
void app_dock_ui_set_control_center(app_dock_ui_handle_t handle, bool open, dock_cc_sub_t sub);
void app_dock_ui_set_cc_scroll(app_dock_ui_handle_t handle, int16_t scroll_y);
void app_dock_ui_set_brightness(app_dock_ui_handle_t handle, uint8_t pct);
void app_dock_ui_set_auto_brightness(app_dock_ui_handle_t handle, bool enabled,
                                     bool light_ready, uint8_t light_level);
void app_dock_ui_set_volume(app_dock_ui_handle_t handle, uint8_t pct);
void app_dock_ui_set_haptic_enabled(app_dock_ui_handle_t handle, bool enabled);
void app_dock_ui_set_rotation_lock(app_dock_ui_handle_t handle, bool locked, uint16_t angle_deg);
void app_dock_ui_set_mic_state(app_dock_ui_handle_t handle, bool ready, bool enabled,
                               bool speaking, uint8_t pending);
void app_dock_ui_set_wifi_state(app_dock_ui_handle_t handle, bool enabled, bool connected,
                                bool scanning, const char *ssid, const char *status,
                                const dock_cc_list_item_t *items, uint8_t count);
void app_dock_ui_set_bt_state(app_dock_ui_handle_t handle, bool enabled, bool connected,
                              bool scanning, const char *peer, const char *status,
                              const dock_cc_list_item_t *items, uint8_t count);
bool app_dock_ui_take_cc_action(app_dock_ui_handle_t handle, dock_cc_action_t *out_action);
void app_dock_ui_open_wifi_pwd(app_dock_ui_handle_t handle, const char *ssid);
bool app_dock_ui_take_wifi_cred(app_dock_ui_handle_t handle,
                                char *ssid_out, size_t ssid_cap,
                                char *pass_out, size_t pass_cap);

/** Map a state string ("idle", "thinking", "working", "waiting", "done", "error", "sleep"). */
dock_agent_state_t app_dock_state_from_str(const char *str);
const char *app_dock_state_to_str(dock_agent_state_t state);
const char *app_dock_decision_to_str(dock_decision_t decision);
const char *app_dock_presence_to_str(dock_presence_phase_t phase);

#ifdef __cplusplus
}
#endif
