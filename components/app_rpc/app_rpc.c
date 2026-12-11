// SPDX-License-Identifier: Apache-2.0

#include "app_rpc.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_iris.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

static const char *TAG = "app_rpc";

#define RPC_MAX_PAYLOAD 1280u

struct app_rpc {
    app_rpc_cmd_cb_t cmd_cb;
    void *user_ctx;
    app_rpc_audio_pull_cb_t audio_pull_cb;
    app_rpc_audio_ack_cb_t audio_ack_cb;
    void *audio_ctx;
    SemaphoreHandle_t lock;
    app_dock_snapshot_t snapshot;
    app_rpc_hw_status_t hw_status;
};

static const char *skip_ws(const char *p)
{
    while (p && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
        p++;
    }
    return p;
}

/* Locate a top-level value pointer for @p key in a flat JSON object. */
static const char *json_find_value(const char *json, const char *key)
{
    if (!json || !key) {
        return NULL;
    }
    const char *p = skip_ws(json);
    if (*p != '{') {
        return NULL;
    }
    p++;
    const size_t key_len = strlen(key);
    while (*p) {
        p = skip_ws(p);
        if (*p == '}') {
            return NULL;
        }
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '"') {
            return NULL;
        }
        p++;
        const char *kstart = p;
        while (*p && *p != '"') {
            if (*p == '\\' && p[1]) {
                p += 2;
            } else {
                p++;
            }
        }
        if (*p != '"') {
            return NULL;
        }
        const size_t klen = (size_t)(p - kstart);
        p = skip_ws(p + 1);
        if (*p != ':') {
            return NULL;
        }
        p = skip_ws(p + 1);
        if (klen == key_len && strncmp(kstart, key, key_len) == 0) {
            return p;
        }
        /* Skip value */
        if (*p == '"') {
            p++;
            while (*p && *p != '"') {
                if (*p == '\\' && p[1]) {
                    p += 2;
                } else {
                    p++;
                }
            }
            if (*p == '"') {
                p++;
            }
        } else if (*p == '{' || *p == '[') {
            int depth = 1;
            p++;
            while (*p && depth > 0) {
                if (*p == '"') {
                    p++;
                    while (*p && *p != '"') {
                        if (*p == '\\' && p[1]) {
                            p += 2;
                        } else {
                            p++;
                        }
                    }
                } else if (*p == '{' || *p == '[') {
                    depth++;
                } else if (*p == '}' || *p == ']') {
                    depth--;
                }
                if (*p) {
                    p++;
                }
            }
        } else {
            while (*p && *p != ',' && *p != '}' && !isspace((unsigned char)*p)) {
                p++;
            }
        }
    }
    return NULL;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static void append_utf8_cp(char *out, size_t cap, size_t *idx, uint32_t cp)
{
    if (cp <= 0x7Fu) {
        if (*idx + 1 < cap) {
            out[(*idx)++] = (char)cp;
        }
    } else if (cp <= 0x7FFu) {
        if (*idx + 2 < cap) {
            out[(*idx)++] = (char)(0xC0u | (cp >> 6));
            out[(*idx)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    } else if (cp <= 0xFFFFu) {
        if (*idx + 3 < cap) {
            out[(*idx)++] = (char)(0xE0u | (cp >> 12));
            out[(*idx)++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[(*idx)++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
}

static bool json_get_str(const char *json, const char *key, char *out, size_t cap)
{
    if (!out || cap == 0) {
        return false;
    }
    const char *v = json_find_value(json, key);
    if (!v || *v != '"') {
        return false;
    }
    v++;
    size_t i = 0;
    while (*v && *v != '"') {
        char ch = *v++;
        if (ch == '\\' && *v) {
            const char esc = *v++;
            if (esc == 'u' && v[0] && v[1] && v[2] && v[3]) {
                const int d0 = hex_val(v[0]);
                const int d1 = hex_val(v[1]);
                const int d2 = hex_val(v[2]);
                const int d3 = hex_val(v[3]);
                if (d0 >= 0 && d1 >= 0 && d2 >= 0 && d3 >= 0) {
                    const uint32_t cp =
                        ((uint32_t)d0 << 12) | ((uint32_t)d1 << 8) | ((uint32_t)d2 << 4) | (uint32_t)d3;
                    v += 4;
                    append_utf8_cp(out, cap, &i, cp);
                    continue;
                }
            }
            if (esc == 'n') {
                ch = '\n';
            } else if (esc == 'r' || esc == 't') {
                ch = ' ';
            } else {
                ch = esc;
            }
        }
        if (i + 1 < cap) {
            out[i++] = ch;
        }
    }
    out[i] = '\0';
    return true;
}

static bool json_get_int(const char *json, const char *key, int32_t *out)
{
    const char *v = json_find_value(json, key);
    if (!v || (*v != '-' && !isdigit((unsigned char)*v))) {
        return false;
    }
    char *end = NULL;
    const long val = strtol(v, &end, 10);
    if (end == v) {
        return false;
    }
    *out = (int32_t)val;
    return true;
}

static bool json_get_bool(const char *json, const char *key, bool fallback)
{
    const char *v = json_find_value(json, key);
    if (!v) {
        return fallback;
    }
    if (strncmp(v, "true", 4) == 0) {
        return true;
    }
    if (strncmp(v, "false", 5) == 0) {
        return false;
    }
    return fallback;
}

static void json_escape(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    size_t di = 0;
    for (size_t si = 0; src && src[si] && di + 2 < cap; ++si) {
        const unsigned char c = (unsigned char)src[si];
        if (c == '"' || c == '\\') {
            if (di + 3 < cap) {
                dst[di++] = '\\';
                dst[di++] = (char)c;
            }
        } else if (c >= 0x20 && c != 0x7F) {
            dst[di++] = (char)c;
        }
    }
    dst[di] = '\0';
}

static bool copy_payload(const esp_iris_rpc_request_t *req, char *buf, size_t cap)
{
    if (!req || !req->payload || req->payload_size == 0 || req->payload_size >= cap) {
        return false;
    }
    memcpy(buf, req->payload, req->payload_size);
    buf[req->payload_size] = '\0';
    return skip_ws(buf)[0] == '{';
}

static esp_err_t write_reply(uint8_t *response, size_t cap, size_t *out_size,
                             const char *json_text)
{
    if (!response || !out_size || !json_text) {
        return ESP_ERR_INVALID_ARG;
    }
    const size_t len = strlen(json_text);
    if (len > cap) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(response, json_text, len);
    *out_size = len;
    return ESP_OK;
}

static esp_err_t handle_set_agent(const esp_iris_rpc_request_t *req, uint8_t *resp,
                                  size_t cap, size_t *out_size, void *ctx)
{
    struct app_rpc *rpc = ctx;
    char buf[RPC_MAX_PAYLOAD];
    if (!copy_payload(req, buf, sizeof(buf))) {
        return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"bad_json\"}");
    }

    int32_t sidx = 0;
    (void)json_get_int(buf, "slot", &sidx);
    if (sidx < 0 || sidx >= DOCK_MAX_AGENTS) {
        return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"bad_slot\"}");
    }

    app_rpc_cmd_t cmd = {.type = APP_RPC_CMD_SET_AGENT};
    cmd.u.agent.slot = (uint8_t)sidx;
    cmd.u.agent.active = json_get_bool(buf, "active", true);
    char state_str[20] = "idle";
    (void)json_get_str(buf, "state", state_str, sizeof(state_str));
    cmd.u.agent.state = app_dock_state_from_str(state_str);
    (void)json_get_str(buf, "name", cmd.u.agent.name, sizeof(cmd.u.agent.name));
    (void)json_get_str(buf, "bubble", cmd.u.agent.bubble, sizeof(cmd.u.agent.bubble));

    const bool accepted = rpc && rpc->cmd_cb && rpc->cmd_cb(&cmd, rpc->user_ctx);
    return write_reply(resp, cap, out_size,
                       accepted ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"queue_full\"}");
}

static esp_err_t handle_set_pc_stats(const esp_iris_rpc_request_t *req, uint8_t *resp,
                                     size_t cap, size_t *out_size, void *ctx)
{
    struct app_rpc *rpc = ctx;
    char buf[RPC_MAX_PAYLOAD];
    if (!copy_payload(req, buf, sizeof(buf))) {
        return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"bad_json\"}");
    }

    int32_t cpu = 0, mem = 0, bat = 100;
    (void)json_get_int(buf, "cpu", &cpu);
    (void)json_get_int(buf, "mem", &mem);
    (void)json_get_int(buf, "bat", &bat);

    app_rpc_cmd_t cmd = {.type = APP_RPC_CMD_SET_PC_STATS};
    cmd.u.pc.cpu_pct = (uint8_t)(cpu < 0 ? 0 : (cpu > 100 ? 100 : cpu));
    cmd.u.pc.mem_pct = (uint8_t)(mem < 0 ? 0 : (mem > 100 ? 100 : mem));
    cmd.u.pc.bat_pct = (uint8_t)(bat < 0 ? 0 : (bat > 100 ? 100 : bat));
    cmd.u.pc.charging = json_get_bool(buf, "chg", false);
    (void)json_get_str(buf, "clock", cmd.u.pc.clock_str, sizeof(cmd.u.pc.clock_str));
    (void)json_get_str(buf, "host", cmd.u.pc.host, sizeof(cmd.u.pc.host));

    const bool accepted = rpc && rpc->cmd_cb && rpc->cmd_cb(&cmd, rpc->user_ctx);
    return write_reply(resp, cap, out_size,
                       accepted ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"queue_full\"}");
}

static esp_err_t handle_approval_req(const esp_iris_rpc_request_t *req, uint8_t *resp,
                                     size_t cap, size_t *out_size, void *ctx)
{
    struct app_rpc *rpc = ctx;
    char buf[RPC_MAX_PAYLOAD];
    if (!copy_payload(req, buf, sizeof(buf))) {
        return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"bad_json\"}");
    }

    app_rpc_cmd_t cmd = {.type = APP_RPC_CMD_APPROVAL_REQ};
    (void)json_get_str(buf, "id", cmd.u.approval.id, sizeof(cmd.u.approval.id));
    if (!cmd.u.approval.id[0]) {
        return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"missing_id\"}");
    }
    (void)json_get_str(buf, "agent", cmd.u.approval.agent, sizeof(cmd.u.approval.agent));
    (void)json_get_str(buf, "tool", cmd.u.approval.tool, sizeof(cmd.u.approval.tool));
    (void)json_get_str(buf, "reason", cmd.u.approval.reason, sizeof(cmd.u.approval.reason));
    int32_t ttl = 30000;
    (void)json_get_int(buf, "ttl_ms", &ttl);
    cmd.u.approval.ttl_ms = ttl > 0 ? (uint32_t)ttl : 30000u;

    const bool accepted = rpc && rpc->cmd_cb && rpc->cmd_cb(&cmd, rpc->user_ctx);
    return write_reply(resp, cap, out_size,
                       accepted ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"queue_full\"}");
}

static esp_err_t handle_poll_state(const esp_iris_rpc_request_t *req, uint8_t *resp,
                                   size_t cap, size_t *out_size, void *ctx)
{
    (void)req;
    struct app_rpc *rpc = ctx;
    if (!rpc) {
        return ESP_ERR_INVALID_STATE;
    }
    app_dock_snapshot_t snap = {};
    app_rpc_hw_status_t hw = {};
    if (xSemaphoreTake(rpc->lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        snap = rpc->snapshot;
        hw = rpc->hw_status;
        xSemaphoreGive(rpc->lock);
    }

    char appr_id_esc[DOCK_APPROVAL_ID_MAX * 2];
    char last_id_esc[DOCK_APPROVAL_ID_MAX * 2];
    char wb_val_esc[DOCK_QUOTA_TEXT_MAX * 2];
    json_escape(appr_id_esc, sizeof(appr_id_esc), snap.approval_id);
    json_escape(last_id_esc, sizeof(last_id_esc), snap.last_decided_id);
    json_escape(wb_val_esc, sizeof(wb_val_esc), snap.wb_val);

    char out[RPC_MAX_PAYLOAD];
    const int n = snprintf(
        out, sizeof(out),
        "{\"ok\":true,\"page\":%u,\"slot\":%u,\"state\":\"%s\","
        "\"merit\":%lu,\"muyu_auto\":%s,\"pomo_running\":%s,\"pomo_break\":%s,"
        "\"pomo_remain_sec\":%u,\"pomo_completed\":%u,\"pc_online\":%s,"
        "\"demo\":%s,\"interact\":%s,\"pir\":%s,\"led_en\":%s,\"approval_pending\":%s,"
        "\"approval_id\":\"%s\",\"last_decided_id\":\"%s\",\"decision\":\"%s\","
        "\"frames\":%lu,\"rotation\":%u,\"auto_rotate\":%s,\"imu_ready\":%s,"
        "\"imu\":[%.2f,%.2f,%.2f],"
        "\"cam_ready\":%s,\"face\":%s,\"face_cnt\":%u,"
        "\"tof_ready\":%s,\"tof_mm\":%u,\"presence_src\":\"%s\","
        "\"bat_ready\":%s,\"bat_pct\":%u,\"bat_chg\":%s,\"bat_full\":%s,\"bat_mv\":%d,\"bat_ma\":%d,"
        "\"low_bat\":%s,\"low_bat_sec\":%u,"
        "\"cc_open\":%s,\"cc_sub\":%u,\"bright\":%u,\"vol\":%u,"
        "\"rot_locked\":%s,\"haptic_en\":%s,\"auto_bright\":%s,"
        "\"light_ready\":%s,\"light_lvl\":%u,"
        "\"wifi_en\":%s,\"wifi_conn\":%s,\"bt_en\":%s,\"bt_conn\":%s,"
        "\"agy_ok\":%s,\"agy_5h\":%u,\"agy_wk\":%u,\"wb_ok\":%s,\"wb_val\":\"%s\","
        "\"mic_ready\":%s,\"mic_en\":%s,\"mic_rec\":%s,\"mic_q\":%u,\"mic_lvl\":%u,"
        "\"presence\":\"%s\",\"sleeping\":%s,\"auto_sleep\":%s,\"pet_fullscreen\":%s,\"pet_frame\":%u}",
        (unsigned)snap.page, (unsigned)snap.active_slot,
        app_dock_state_to_str(snap.active_state), (unsigned long)snap.merit,
        snap.muyu_auto ? "true" : "false", snap.pomo_running ? "true" : "false",
        snap.pomo_break ? "true" : "false", (unsigned)snap.pomo_remain_sec,
        (unsigned)snap.pomo_completed, snap.pc_online ? "true" : "false",
        snap.demo_mode ? "true" : "false", hw.interact_present ? "true" : "false",
        hw.pir_motion ? "true" : "false", snap.led_enabled ? "true" : "false",
        snap.approval_pending ? "true" : "false", appr_id_esc, last_id_esc,
        app_dock_decision_to_str(snap.last_decision), (unsigned long)snap.frames,
        (unsigned)hw.rotation_deg, hw.auto_rotate ? "true" : "false",
        hw.imu_ready ? "true" : "false", (double)hw.ax, (double)hw.ay, (double)hw.az,
        hw.camera_ready ? "true" : "false", hw.face_detected ? "true" : "false",
        (unsigned)hw.face_count,
        hw.tof_ready ? "true" : "false",
        (unsigned)((hw.tof_ready && hw.tof_valid) ? hw.tof_mm : 0u),
        hw.presence_source ? hw.presence_source : "none",
        hw.bat_ready ? "true" : "false", (unsigned)hw.bat_pct,
        hw.bat_charging ? "true" : "false", hw.bat_full ? "true" : "false",
        (int)hw.bat_mv, (int)hw.bat_ma,
        hw.low_bat_active ? "true" : "false", (unsigned)hw.low_bat_sec,
        snap.cc_open ? "true" : "false", (unsigned)snap.cc_sub,
        (unsigned)snap.brightness_pct, (unsigned)snap.volume_pct,
        snap.rot_locked ? "true" : "false",
        snap.haptic_enabled ? "true" : "false",
        snap.auto_brightness ? "true" : "false",
        hw.light_ready ? "true" : "false",
        (unsigned)hw.light_level,
        snap.wifi_enabled ? "true" : "false", hw.wifi_connected ? "true" : "false",
        snap.bt_enabled ? "true" : "false", hw.bt_connected ? "true" : "false",
        snap.agy_quota_valid ? "true" : "false", (unsigned)snap.agy_5h_pct, (unsigned)snap.agy_wk_pct,
        snap.wb_quota_valid ? "true" : "false", wb_val_esc,
        hw.mic_ready ? "true" : "false", hw.mic_enabled ? "true" : "false",
        hw.mic_speaking ? "true" : "false", (unsigned)hw.mic_pending, (unsigned)hw.mic_level_pct,
        app_dock_presence_to_str(hw.presence_phase),
        hw.screen_sleeping ? "true" : "false", hw.auto_sleep ? "true" : "false",
        snap.pet_fullscreen ? "true" : "false", (unsigned)snap.pet_frame_idx);
    if (n <= 0 || (size_t)n >= sizeof(out)) {
        return ESP_ERR_NO_MEM;
    }
    return write_reply(resp, cap, out_size, out);
}

static esp_err_t handle_control(const esp_iris_rpc_request_t *req, uint8_t *resp,
                                size_t cap, size_t *out_size, void *ctx)
{
    struct app_rpc *rpc = ctx;
    char buf[512];
    if (!copy_payload(req, buf, sizeof(buf))) {
        return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"bad_json\"}");
    }

    int32_t page = -1;
    (void)json_get_int(buf, "page", &page);
    char action[24] = {0};
    (void)json_get_str(buf, "action", action, sizeof(action));

    if (strcmp(action, "audio_pull") == 0) {
        int32_t req_id = 0;
        int32_t offset = 0;
        (void)json_get_int(buf, "id", &req_id);
        (void)json_get_int(buf, "offset", &offset);
        if (!rpc || !rpc->audio_pull_cb) {
            return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"no_audio\"}");
        }
        const uint32_t u_id = req_id > 0 ? (uint32_t)req_id : 0u;
        const uint32_t u_off = offset > 0 ? (uint32_t)offset : 0u;
        return rpc->audio_pull_cb(u_id, u_off, resp, cap, out_size, rpc->audio_ctx);
    }
    if (strcmp(action, "audio_ack") == 0) {
        int32_t utt_id = 0;
        (void)json_get_int(buf, "id", &utt_id);
        const bool ok = rpc && rpc->audio_ack_cb && utt_id > 0 &&
                        rpc->audio_ack_cb((uint32_t)utt_id, rpc->audio_ctx);
        return write_reply(resp, cap, out_size, ok ? "{\"ok\":true}" : "{\"ok\":false}");
    }

    app_rpc_cmd_t cmd = {0};
    if (strcmp(action, "set_quota") == 0) {
        int32_t p5h = 0, pwk = 0;
        (void)json_get_int(buf, "agy_5h", &p5h);
        (void)json_get_int(buf, "agy_wk", &pwk);
        cmd.type = APP_RPC_CMD_SET_QUOTA;
        cmd.u.quota.agy_valid = json_get_bool(buf, "agy_valid", false);
        cmd.u.quota.agy_5h_pct = (uint8_t)(p5h < 0 ? 0 : (p5h > 100 ? 100 : p5h));
        cmd.u.quota.agy_wk_pct = (uint8_t)(pwk < 0 ? 0 : (pwk > 100 ? 100 : pwk));
        cmd.u.quota.wb_valid = json_get_bool(buf, "wb_valid", false);
        (void)json_get_str(buf, "wb_title", cmd.u.quota.wb_title, sizeof(cmd.u.quota.wb_title));
        (void)json_get_str(buf, "wb_val", cmd.u.quota.wb_val, sizeof(cmd.u.quota.wb_val));
        (void)json_get_str(buf, "wb_sub", cmd.u.quota.wb_sub, sizeof(cmd.u.quota.wb_sub));
    } else if (strcmp(action, "wifi_config") == 0) {
        cmd.type = APP_RPC_CMD_WIFI_CONFIG;
        (void)json_get_str(buf, "ssid", cmd.u.wifi.ssid, sizeof(cmd.u.wifi.ssid));
        (void)json_get_str(buf, "password", cmd.u.wifi.password, sizeof(cmd.u.wifi.password));
        if (!cmd.u.wifi.ssid[0]) {
            return write_reply(resp, cap, out_size, "{\"ok\":false,\"err\":\"missing_ssid\"}");
        }
    } else {
        cmd.type = APP_RPC_CMD_CONTROL;
        cmd.u.control.page = (page >= 0 && page < DOCK_PAGE_COUNT) ? (int8_t)page : -1;
        memcpy(cmd.u.control.action, action, sizeof(cmd.u.control.action));
    }

    const bool accepted = rpc && rpc->cmd_cb && rpc->cmd_cb(&cmd, rpc->user_ctx);
    return write_reply(resp, cap, out_size,
                       accepted ? "{\"ok\":true}" : "{\"ok\":false,\"err\":\"queue_full\"}");
}

esp_err_t app_rpc_start(app_rpc_cmd_cb_t cmd_cb, void *user_ctx,
                        app_rpc_handle_t *out_handle)
{
    if (!out_handle || !cmd_cb) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    struct app_rpc *rpc = calloc(1, sizeof(*rpc));
    if (!rpc) {
        return ESP_ERR_NO_MEM;
    }
    rpc->cmd_cb = cmd_cb;
    rpc->user_ctx = user_ctx;
    rpc->lock = xSemaphoreCreateMutex();
    if (!rpc->lock) {
        free(rpc);
        return ESP_ERR_NO_MEM;
    }

    esp_err_t err = esp_iris_rpc_register(APP_RPC_SERVICE_ID, APP_RPC_METHOD_SET_AGENT,
                                          handle_set_agent, rpc);
    if (err == ESP_OK) {
        err = esp_iris_rpc_register(APP_RPC_SERVICE_ID, APP_RPC_METHOD_SET_PC_STATS,
                                    handle_set_pc_stats, rpc);
    }
    if (err == ESP_OK) {
        err = esp_iris_rpc_register(APP_RPC_SERVICE_ID, APP_RPC_METHOD_APPROVAL_REQ,
                                    handle_approval_req, rpc);
    }
    if (err == ESP_OK) {
        err = esp_iris_rpc_register(APP_RPC_SERVICE_ID, APP_RPC_METHOD_POLL_STATE,
                                    handle_poll_state, rpc);
    }
    if (err == ESP_OK) {
        err = esp_iris_rpc_register(APP_RPC_SERVICE_ID, APP_RPC_METHOD_CONTROL,
                                    handle_control, rpc);
    }
    if (err != ESP_OK) {
        app_rpc_stop(&rpc);
        return err;
    }

    ESP_LOGI(TAG, "registered ESP-Iris RPC service 0x%04x (methods 1..5)", APP_RPC_SERVICE_ID);
    *out_handle = rpc;
    return ESP_OK;
}

void app_rpc_stop(app_rpc_handle_t *handle)
{
    if (!handle || !*handle) {
        return;
    }
    struct app_rpc *rpc = *handle;
    for (uint16_t m = 1; m <= 5; ++m) {
        (void)esp_iris_rpc_unregister(APP_RPC_SERVICE_ID, m);
    }
    if (rpc->lock) {
        vSemaphoreDelete(rpc->lock);
    }
    free(rpc);
    *handle = NULL;
}

void app_rpc_publish_snapshot(app_rpc_handle_t handle, const app_dock_snapshot_t *snapshot,
                              const app_rpc_hw_status_t *hw_status)
{
    if (!handle || !snapshot) {
        return;
    }
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(10)) == pdTRUE) {
        handle->snapshot = *snapshot;
        if (hw_status) {
            handle->hw_status = *hw_status;
        }
        xSemaphoreGive(handle->lock);
    }
}

void app_rpc_set_audio_callbacks(app_rpc_handle_t handle,
                                 app_rpc_audio_pull_cb_t pull_cb,
                                 app_rpc_audio_ack_cb_t ack_cb,
                                 void *user_ctx)
{
    if (!handle) {
        return;
    }
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        handle->audio_pull_cb = pull_cb;
        handle->audio_ack_cb = ack_cb;
        handle->audio_ctx = user_ctx;
        xSemaphoreGive(handle->lock);
    }
}
