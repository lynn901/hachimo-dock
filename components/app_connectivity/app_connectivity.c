// SPDX-License-Identifier: Apache-2.0

#include "app_connectivity.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app_config.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#endif

static const char *TAG = "app_conn";

#define CONN_TASK_STACK 4096u
#define CONN_TASK_PRIO 3
#define CONN_CMD_QUEUE_LEN 16

typedef enum {
    CMD_WIFI_ENABLE = 1,
    CMD_WIFI_DISABLE,
    CMD_WIFI_SCAN,
    CMD_WIFI_CONNECT_ITEM,
    CMD_WIFI_CONNECT_CRED,
    CMD_WIFI_DISCONNECT,
    CMD_BT_ENABLE,
    CMD_BT_DISABLE,
    CMD_BT_SCAN,
    CMD_BT_STOP_SCAN,
    CMD_BT_CONNECT_ITEM,
    CMD_BT_DISCONNECT,
} conn_cmd_type_t;

typedef struct {
    conn_cmd_type_t type;
    uint8_t idx;
    char ssid[33];
    char password[65];
} conn_cmd_t;

struct app_connectivity {
    SemaphoreHandle_t lock;
    QueueHandle_t cmd_q;
    TaskHandle_t task;
    bool stopping;

    bool wifi_inited;
    bool wifi_started;
    bool sleep_mode;
    esp_netif_t *wifi_netif;
    esp_event_handler_instance_t wifi_ev_inst;
    esp_event_handler_instance_t ip_ev_inst;

    bool bt_inited;
    bool bt_synced;
    uint8_t bt_own_addr_type;
    uint16_t bt_conn_handle;
    app_conn_bt_item_t bt_cache[24];
    uint8_t bt_cache_count;

    app_conn_status_t st;
};

static void copy_str(char *dst, size_t cap, const char *src)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, cap, "%s", src);
}

static bool load_saved_wifi_cred(char *ssid, size_t ssid_cap, char *pass, size_t pass_cap)
{
    if (!ssid || ssid_cap == 0 || !pass || pass_cap == 0) {
        return false;
    }
    ssid[0] = '\0';
    pass[0] = '\0';
    nvs_handle_t nvs = 0;
    if (nvs_open("hachimo", NVS_READONLY, &nvs) == ESP_OK) {
        size_t slen = ssid_cap;
        size_t plen = pass_cap;
        const esp_err_t s_err = nvs_get_str(nvs, "wifi_ssid", ssid, &slen);
        const esp_err_t p_err = nvs_get_str(nvs, "wifi_pass", pass, &plen);
        nvs_close(nvs);
        if (s_err == ESP_OK && ssid[0] != '\0') {
            if (p_err != ESP_OK) {
                pass[0] = '\0';
            }
            return true;
        }
    }
    app_config_wifi_t cfg = {};
    if (app_config_load_wifi(&cfg) == ESP_OK) {
        copy_str(ssid, ssid_cap, cfg.ssid);
        copy_str(pass, pass_cap, cfg.password);
        memset(&cfg, 0, sizeof(cfg));
        return ssid[0] != '\0';
    }
    return false;
}

static void save_wifi_cred(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) {
        return;
    }
    nvs_handle_t nvs = 0;
    if (nvs_open("hachimo", NVS_READWRITE, &nvs) == ESP_OK) {
        (void)nvs_set_str(nvs, "wifi_ssid", ssid);
        (void)nvs_set_str(nvs, "wifi_pass", pass ? pass : "");
        (void)nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void refresh_wifi_scan_results(struct app_connectivity *c)
{
    uint16_t ap_count = 0;
    if (esp_wifi_scan_get_ap_num(&ap_count) != ESP_OK) {
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->st.wifi_scanning = false;
        copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "WiFi 扫描失败");
        xSemaphoreGive(c->lock);
        return;
    }

    uint16_t fetch = ap_count > 16u ? 16u : ap_count;
    wifi_ap_record_t *recs = fetch ? calloc(fetch, sizeof(wifi_ap_record_t)) : NULL;
    if (fetch && recs) {
        if (esp_wifi_scan_get_ap_records(&fetch, recs) != ESP_OK) {
            fetch = 0;
        }
    } else {
        (void)esp_wifi_clear_ap_list();
        fetch = 0;
    }

    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->st.wifi_scanning = false;
    c->st.wifi_count = 0;
    memset(c->st.wifi_items, 0, sizeof(c->st.wifi_items));

    for (uint16_t i = 0; i < fetch && c->st.wifi_count < APP_CONN_MAX_ITEMS; ++i) {
        const char *ssid = (const char *)recs[i].ssid;
        if (!ssid || !ssid[0]) {
            continue;
        }
        bool dup = false;
        for (uint8_t j = 0; j < c->st.wifi_count; ++j) {
            if (strcmp(c->st.wifi_items[j].ssid, ssid) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        app_conn_wifi_item_t *it = &c->st.wifi_items[c->st.wifi_count++];
        copy_str(it->ssid, sizeof(it->ssid), ssid);
        it->rssi = recs[i].rssi;
        it->secured = (recs[i].authmode != WIFI_AUTH_OPEN);
        it->connected = c->st.wifi_connected && (strcmp(c->st.wifi_ssid, ssid) == 0);
    }

    if (c->st.wifi_count > 0) {
        snprintf(c->st.wifi_status, sizeof(c->st.wifi_status), "发现 %u 个热点",
                 (unsigned)c->st.wifi_count);
    } else {
        copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "未扫描到热点");
    }
    xSemaphoreGive(c->lock);
    free(recs);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    struct app_connectivity *c = arg;
    if (!c) {
        return;
    }
    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            xSemaphoreTake(c->lock, portMAX_DELAY);
            if (c->st.wifi_enabled && !c->st.wifi_connected && !c->st.wifi_scanning) {
                copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "WiFi 已开启");
            }
            xSemaphoreGive(c->lock);
            break;
        case WIFI_EVENT_STA_CONNECTED: {
            const wifi_event_sta_connected_t *ev = (const wifi_event_sta_connected_t *)data;
            char ssid_buf[33] = {};
            if (ev) {
                const size_t n = ev->ssid_len < 32 ? ev->ssid_len : 32;
                memcpy(ssid_buf, ev->ssid, n);
                ssid_buf[n] = '\0';
            }
            xSemaphoreTake(c->lock, portMAX_DELAY);
            copy_str(c->st.wifi_ssid, sizeof(c->st.wifi_ssid), ssid_buf);
            copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "正在获取 IP...");
            xSemaphoreGive(c->lock);
            break;
        }
        case WIFI_EVENT_STA_DISCONNECTED:
            xSemaphoreTake(c->lock, portMAX_DELAY);
            c->st.wifi_connected = false;
            c->st.wifi_ssid[0] = '\0';
            for (uint8_t i = 0; i < c->st.wifi_count; ++i) {
                c->st.wifi_items[i].connected = false;
            }
            copy_str(c->st.wifi_status, sizeof(c->st.wifi_status),
                     c->st.wifi_enabled ? "未连接" : "已关闭");
            xSemaphoreGive(c->lock);
            break;
        case WIFI_EVENT_SCAN_DONE:
            refresh_wifi_scan_results(c);
            break;
        default:
            break;
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->st.wifi_connected = true;
        for (uint8_t i = 0; i < c->st.wifi_count; ++i) {
            c->st.wifi_items[i].connected =
                (strcmp(c->st.wifi_items[i].ssid, c->st.wifi_ssid) == 0);
        }
        if (ev) {
            snprintf(c->st.wifi_ip, sizeof(c->st.wifi_ip), IPSTR, IP2STR(&ev->ip_info.ip));
            snprintf(c->st.wifi_status, sizeof(c->st.wifi_status), "已连接 " IPSTR,
                     IP2STR(&ev->ip_info.ip));
        } else {
            c->st.wifi_ip[0] = '\0';
            copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "已连接");
        }
        const bool sleeping = c->sleep_mode;
        xSemaphoreGive(c->lock);
        (void)esp_wifi_set_ps(sleeping ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM);
    }
}

static esp_err_t ensure_wifi_init(struct app_connectivity *c)
{
    if (c->wifi_inited) {
        return ESP_OK;
    }
    const esp_err_t net_err = esp_netif_init();
    if (net_err != ESP_OK && net_err != ESP_ERR_INVALID_STATE) {
        return net_err;
    }
    const esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        return loop_err;
    }
    if (!c->wifi_netif) {
        c->wifi_netif = esp_netif_create_default_wifi_sta();
    }
    const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t int_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "WiFi init check: internal free=%u largest=%u",
             (unsigned)int_free, (unsigned)int_largest);
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed (%s)", esp_err_to_name(err));
        return err;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, c, &c->wifi_ev_inst));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, c, &c->ip_ev_inst));
    c->wifi_inited = true;
    return ESP_OK;
}

static void exec_wifi_connect(struct app_connectivity *c, const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) {
        return;
    }
    wifi_config_t wcfg = {};
    copy_str((char *)wcfg.sta.ssid, sizeof(wcfg.sta.ssid), ssid);
    if (pass && pass[0]) {
        copy_str((char *)wcfg.sta.password, sizeof(wcfg.sta.password), pass);
        wcfg.sta.threshold.authmode = WIFI_AUTH_WPA_WPA2_PSK;
        wcfg.sta.pmf_cfg.capable = true;
        wcfg.sta.pmf_cfg.required = false;
    } else {
        wcfg.sta.threshold.authmode = WIFI_AUTH_OPEN;
    }
    xSemaphoreTake(c->lock, portMAX_DELAY);
    copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "正在连接...");
    xSemaphoreGive(c->lock);
    (void)esp_wifi_disconnect();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wcfg);
    if (err == ESP_OK) {
        err = esp_wifi_connect();
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WiFi connect failed (%s)", esp_err_to_name(err));
        xSemaphoreTake(c->lock, portMAX_DELAY);
        copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "WiFi 连接发起失败");
        xSemaphoreGive(c->lock);
    }
}

static void exec_wifi_enable(struct app_connectivity *c, bool auto_connect)
{
    if (ensure_wifi_init(c) != ESP_OK) {
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->st.wifi_enabled = false;
        copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "WiFi 初始化失败");
        xSemaphoreGive(c->lock);
        return;
    }
    if (!c->wifi_started) {
        if (esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK && esp_wifi_start() == ESP_OK) {
            c->wifi_started = true;
            xSemaphoreTake(c->lock, portMAX_DELAY);
            const bool sleeping = c->sleep_mode;
            xSemaphoreGive(c->lock);
            (void)esp_wifi_set_ps(sleeping ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM);
        }
    }
    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->st.wifi_enabled = c->wifi_started;
    copy_str(c->st.wifi_status, sizeof(c->st.wifi_status),
             c->wifi_started ? "WiFi 已开启" : "WiFi 启动失败");
    xSemaphoreGive(c->lock);

    if (c->wifi_started && auto_connect) {
        char ssid[33] = {};
        char pass[65] = {};
        if (load_saved_wifi_cred(ssid, sizeof(ssid), pass, sizeof(pass))) {
            exec_wifi_connect(c, ssid, pass);
        }
    }
}

static void exec_wifi_disable(struct app_connectivity *c)
{
    if (c->wifi_started) {
        (void)esp_wifi_scan_stop();
        (void)esp_wifi_disconnect();
        (void)esp_wifi_stop();
        c->wifi_started = false;
    }
    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->st.wifi_enabled = false;
    c->st.wifi_connected = false;
    c->st.wifi_scanning = false;
    c->st.wifi_ssid[0] = '\0';
    for (uint8_t i = 0; i < c->st.wifi_count; ++i) {
        c->st.wifi_items[i].connected = false;
    }
    copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "已关闭");
    xSemaphoreGive(c->lock);
}

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
static struct app_connectivity *s_bt_ctx = NULL;

static void bt_start_advertising(struct app_connectivity *c);
static int ble_gap_event(struct ble_gap_event *event, void *arg);

static void ble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void bt_on_sync(void)
{
    struct app_connectivity *c = s_bt_ctx;
    if (!c) {
        return;
    }
    if (ble_hs_id_infer_auto(0, &c->bt_own_addr_type) == 0) {
        c->bt_synced = true;
        if (c->st.bt_enabled) {
            bt_start_advertising(c);
        }
    }
}

static void bt_start_advertising(struct app_connectivity *c)
{
    if (!c->bt_synced || !c->st.bt_enabled) {
        return;
    }
    struct ble_hs_adv_fields fields = {};
    const char *name = ble_svc_gap_device_name();
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (const uint8_t *)name;
    fields.name_len = (uint8_t)strlen(name);
    fields.name_is_complete = 1;
    (void)ble_gap_adv_set_fields(&fields);

    struct ble_gap_adv_params adv = {};
    adv.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv.disc_mode = BLE_GAP_DISC_MODE_GEN;
    (void)ble_gap_adv_start(c->bt_own_addr_type, NULL, BLE_HS_FOREVER, &adv, ble_gap_event, c);
}

static bool extract_ble_name(const uint8_t *data, uint8_t len, char *out, size_t cap)
{
    if (!data || len == 0 || !out || cap == 0) {
        return false;
    }
    struct ble_hs_adv_fields fields = {};
    if (ble_hs_adv_parse_fields(&fields, data, len) == 0 &&
        fields.name != NULL && fields.name_len > 0) {
        size_t o = 0;
        for (uint8_t i = 0; i < fields.name_len && o + 1 < cap; ++i) {
            const uint8_t ch = fields.name[i];
            if (ch >= 0x20u && ch != 0x7Fu) {
                out[o++] = (char)ch;
            }
        }
        out[o] = '\0';
        if (o > 0) {
            return true;
        }
    }
    /* Fallback raw AD scan for AD Type 0x09 (Complete) / 0x08 (Shortened) */
    uint8_t pos = 0;
    while (pos < len) {
        const uint8_t flen = data[pos++];
        if (flen == 0 || (uint16_t)pos + flen > len) {
            break;
        }
        const uint8_t ad_type = data[pos];
        if ((ad_type == 0x09u || ad_type == 0x08u) && flen > 1u) {
            size_t o = 0;
            for (uint8_t i = 1; i < flen && o + 1 < cap; ++i) {
                const uint8_t ch = data[pos + i];
                if (ch >= 0x20u && ch != 0x7Fu) {
                    out[o++] = (char)ch;
                }
            }
            out[o] = '\0';
            if (o > 0) {
                return true;
            }
        }
        pos = (uint8_t)(pos + flen);
    }
    return false;
}

static void sync_bt_top_items_locked(struct app_connectivity *c)
{
    bool used[24] = {};
    c->st.bt_count = 0;
    memset(c->st.bt_items, 0, sizeof(c->st.bt_items));

    for (uint8_t out_i = 0; out_i < APP_CONN_MAX_ITEMS; ++out_i) {
        int best = -1;
        for (uint8_t i = 0; i < c->bt_cache_count; ++i) {
            if (used[i]) {
                continue;
            }
            if (best < 0) {
                best = (int)i;
                continue;
            }
            const app_conn_bt_item_t *cand = &c->bt_cache[i];
            const app_conn_bt_item_t *cur = &c->bt_cache[best];
            if ((cand->has_name && !cur->has_name) ||
                (cand->has_name == cur->has_name && cand->rssi > cur->rssi)) {
                best = (int)i;
            }
        }
        if (best < 0) {
            break;
        }
        used[best] = true;
        c->st.bt_items[c->st.bt_count++] = c->bt_cache[best];
    }
}

static void record_bt_disc(struct app_connectivity *c, const struct ble_gap_disc_desc *disc)
{
    if (!c || !disc) {
        return;
    }
    char addr_str[18] = {};
    snprintf(addr_str, sizeof(addr_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             disc->addr.val[5], disc->addr.val[4], disc->addr.val[3],
             disc->addr.val[2], disc->addr.val[1], disc->addr.val[0]);

    char parsed_name[32] = {};
    const bool got_name = extract_ble_name(disc->data, disc->length_data,
                                           parsed_name, sizeof(parsed_name));

    xSemaphoreTake(c->lock, portMAX_DELAY);
    int idx = -1;
    for (uint8_t i = 0; i < c->bt_cache_count; ++i) {
        if (strcmp(c->bt_cache[i].addr_str, addr_str) == 0) {
            idx = (int)i;
            break;
        }
    }

    if (idx >= 0) {
        app_conn_bt_item_t *it = &c->bt_cache[idx];
        it->rssi = disc->rssi;
        if (got_name) {
            copy_str(it->name, sizeof(it->name), parsed_name);
            it->has_name = true;
        }
    } else {
        uint8_t slot = c->bt_cache_count;
        if (slot < 24u) {
            c->bt_cache_count++;
        } else {
            uint8_t weakest = 0;
            for (uint8_t i = 1; i < 24u; ++i) {
                const app_conn_bt_item_t *a = &c->bt_cache[i];
                const app_conn_bt_item_t *b = &c->bt_cache[weakest];
                if ((!a->has_name && b->has_name) ||
                    (a->has_name == b->has_name && a->rssi < b->rssi)) {
                    weakest = i;
                }
            }
            if ((got_name && !c->bt_cache[weakest].has_name) ||
                (got_name == c->bt_cache[weakest].has_name &&
                 disc->rssi > c->bt_cache[weakest].rssi)) {
                slot = weakest;
            } else {
                xSemaphoreGive(c->lock);
                return;
            }
        }
        app_conn_bt_item_t *it = &c->bt_cache[slot];
        if (got_name) {
            copy_str(it->name, sizeof(it->name), parsed_name);
            it->has_name = true;
        } else {
            snprintf(it->name, sizeof(it->name), "未知设备 (%02X:%02X)",
                     disc->addr.val[1], disc->addr.val[0]);
            it->has_name = false;
        }
        copy_str(it->addr_str, sizeof(it->addr_str), addr_str);
        memcpy(it->addr, disc->addr.val, 6);
        it->addr_type = disc->addr.type;
        it->rssi = disc->rssi;
        it->connected = false;
    }

    sync_bt_top_items_locked(c);
    snprintf(c->st.bt_status, sizeof(c->st.bt_status), "发现 %u 个 BLE 设备",
             (unsigned)c->bt_cache_count);
    xSemaphoreGive(c->lock);
}

static int ble_gap_event(struct ble_gap_event *event, void *arg)
{
    struct app_connectivity *c = arg ? (struct app_connectivity *)arg : s_bt_ctx;
    if (!c || !event) {
        return 0;
    }
    switch (event->type) {
    case BLE_GAP_EVENT_DISC:
        record_bt_disc(c, &event->disc);
        break;
    case BLE_GAP_EVENT_DISC_COMPLETE:
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->st.bt_scanning = false;
        if (c->bt_cache_count > 0) {
            snprintf(c->st.bt_status, sizeof(c->st.bt_status), "发现 %u 个 BLE 设备",
                     (unsigned)c->bt_cache_count);
        } else {
            copy_str(c->st.bt_status, sizeof(c->st.bt_status), "未扫描到蓝牙设备");
        }
        xSemaphoreGive(c->lock);
        if (c->st.bt_enabled && !c->st.bt_connected) {
            bt_start_advertising(c);
        }
        break;
    case BLE_GAP_EVENT_CONNECT:
        xSemaphoreTake(c->lock, portMAX_DELAY);
        if (event->connect.status == 0) {
            c->bt_conn_handle = event->connect.conn_handle;
            c->st.bt_connected = true;
            if (!c->st.bt_peer[0]) {
                copy_str(c->st.bt_peer, sizeof(c->st.bt_peer), "BLE 设备");
            }
            snprintf(c->st.bt_status, sizeof(c->st.bt_status), "已连接 %s", c->st.bt_peer);
        } else {
            c->st.bt_connected = false;
            c->st.bt_peer[0] = '\0';
            copy_str(c->st.bt_status, sizeof(c->st.bt_status), "BLE 连接失败");
        }
        xSemaphoreGive(c->lock);
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->bt_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        c->st.bt_connected = false;
        c->st.bt_peer[0] = '\0';
        for (uint8_t i = 0; i < c->st.bt_count; ++i) {
            c->st.bt_items[i].connected = false;
        }
        copy_str(c->st.bt_status, sizeof(c->st.bt_status),
                 c->st.bt_enabled ? "蓝牙已开启" : "已关闭");
        xSemaphoreGive(c->lock);
        if (c->st.bt_enabled) {
            bt_start_advertising(c);
        }
        break;
    default:
        break;
    }
    return 0;
}

static esp_err_t ensure_bt_init(struct app_connectivity *c)
{
    if (c->bt_inited) {
        return ESP_OK;
    }
    const size_t int_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t int_largest =
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "BLE init check: internal free=%u largest=%u",
             (unsigned)int_free, (unsigned)int_largest);
    if (int_free < 48u * 1024u) {
        ESP_LOGW(TAG, "internal RAM too low for BLE (%u B < 48 KiB); skipping nimble_port_init",
                 (unsigned)int_free);
        return ESP_ERR_NO_MEM;
    }
    s_bt_ctx = c;
    c->bt_conn_handle = BLE_HS_CONN_HANDLE_NONE;
    const esp_err_t err = nimble_port_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nimble_port_init failed (%s)", esp_err_to_name(err));
        return err;
    }
    ble_hs_cfg.sync_cb = bt_on_sync;
    ble_svc_gap_init();
    (void)ble_svc_gap_device_name_set("HachimoDock");
    nimble_port_freertos_init(ble_host_task);
    c->bt_inited = true;
    for (int i = 0; i < 40 && !c->bt_synced; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    return ESP_OK;
}
#endif

static void exec_bt_enable(struct app_connectivity *c)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    const esp_err_t bt_err = ensure_bt_init(c);
    if (bt_err != ESP_OK) {
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->st.bt_enabled = false;
        copy_str(c->st.bt_status, sizeof(c->st.bt_status),
                 bt_err == ESP_ERR_NO_MEM ? "内存不足，蓝牙不可用" : "蓝牙初始化失败");
        xSemaphoreGive(c->lock);
        return;
    }
    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->st.bt_enabled = true;
    copy_str(c->st.bt_status, sizeof(c->st.bt_status), "蓝牙已开启");
    xSemaphoreGive(c->lock);
    bt_start_advertising(c);
#else
    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->st.bt_enabled = false;
    copy_str(c->st.bt_status, sizeof(c->st.bt_status), "蓝牙未启用");
    xSemaphoreGive(c->lock);
#endif
}

static void exec_bt_disable(struct app_connectivity *c)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    if (c->bt_inited) {
        (void)ble_gap_disc_cancel();
        (void)ble_gap_adv_stop();
        if (c->bt_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
            (void)ble_gap_terminate(c->bt_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        }
    }
#endif
    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->st.bt_enabled = false;
    c->st.bt_connected = false;
    c->st.bt_scanning = false;
    c->st.bt_peer[0] = '\0';
    for (uint8_t i = 0; i < c->st.bt_count; ++i) {
        c->st.bt_items[i].connected = false;
    }
    copy_str(c->st.bt_status, sizeof(c->st.bt_status), "已关闭");
    xSemaphoreGive(c->lock);
}

static void exec_bt_scan(struct app_connectivity *c)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    if (!c->st.bt_enabled) {
        exec_bt_enable(c);
    }
    if (!c->bt_synced) {
        return;
    }
    (void)ble_gap_adv_stop();
    (void)ble_gap_disc_cancel();

    xSemaphoreTake(c->lock, portMAX_DELAY);
    c->st.bt_scanning = true;
    c->st.bt_count = 0;
    c->bt_cache_count = 0;
    memset(c->bt_cache, 0, sizeof(c->bt_cache));
    memset(c->st.bt_items, 0, sizeof(c->st.bt_items));
    copy_str(c->st.bt_status, sizeof(c->st.bt_status), "正在扫描蓝牙设备...");
    xSemaphoreGive(c->lock);

    struct ble_gap_disc_params disc = {};
    disc.filter_duplicates = 0;
    disc.passive = 0;
    const int rc = ble_gap_disc(c->bt_own_addr_type, 5000, &disc, ble_gap_event, c);
    if (rc != 0) {
        xSemaphoreTake(c->lock, portMAX_DELAY);
        c->st.bt_scanning = false;
        copy_str(c->st.bt_status, sizeof(c->st.bt_status), "蓝牙扫描启动失败");
        xSemaphoreGive(c->lock);
    }
#else
    (void)c;
#endif
}

static void conn_task(void *arg)
{
    struct app_connectivity *c = arg;
    conn_cmd_t cmd;
    while (!c->stopping) {
        if (xQueueReceive(c->cmd_q, &cmd, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }
        switch (cmd.type) {
        case CMD_WIFI_ENABLE:
            exec_wifi_enable(c, true);
            break;
        case CMD_WIFI_DISABLE:
            exec_wifi_disable(c);
            break;
        case CMD_WIFI_SCAN: {
            if (!c->wifi_started) {
                exec_wifi_enable(c, false);
            }
            if (c->wifi_started) {
                xSemaphoreTake(c->lock, portMAX_DELAY);
                c->st.wifi_scanning = true;
                copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "正在扫描 WiFi...");
                xSemaphoreGive(c->lock);
                const wifi_scan_config_t sc = {.show_hidden = false};
                if (esp_wifi_scan_start(&sc, false) != ESP_OK) {
                    xSemaphoreTake(c->lock, portMAX_DELAY);
                    c->st.wifi_scanning = false;
                    copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "WiFi 扫描失败");
                    xSemaphoreGive(c->lock);
                }
            }
            break;
        }
        case CMD_WIFI_CONNECT_ITEM: {
            app_conn_wifi_item_t item = {};
            bool valid = false;
            xSemaphoreTake(c->lock, portMAX_DELAY);
            if (cmd.idx < c->st.wifi_count) {
                item = c->st.wifi_items[cmd.idx];
                valid = true;
            }
            xSemaphoreGive(c->lock);
            if (!valid) {
                break;
            }
            char saved_ssid[33] = {};
            char saved_pass[65] = {};
            const bool has_saved = load_saved_wifi_cred(saved_ssid, sizeof(saved_ssid),
                                                        saved_pass, sizeof(saved_pass));
            if (!item.secured) {
                exec_wifi_connect(c, item.ssid, "");
            } else if (has_saved && strcmp(saved_ssid, item.ssid) == 0) {
                exec_wifi_connect(c, item.ssid, saved_pass);
            } else {
                xSemaphoreTake(c->lock, portMAX_DELAY);
                copy_str(c->st.wifi_status, sizeof(c->st.wifi_status),
                         "加密网络，请用电脑端配网");
                xSemaphoreGive(c->lock);
            }
            break;
        }
        case CMD_WIFI_CONNECT_CRED:
            save_wifi_cred(cmd.ssid, cmd.password);
            if (!c->wifi_started) {
                exec_wifi_enable(c, false);
            }
            if (c->wifi_started) {
                exec_wifi_connect(c, cmd.ssid, cmd.password);
            }
            break;
        case CMD_WIFI_DISCONNECT:
            if (c->wifi_started) {
                (void)esp_wifi_disconnect();
            }
            break;
        case CMD_BT_ENABLE:
            exec_bt_enable(c);
            break;
        case CMD_BT_DISABLE:
            exec_bt_disable(c);
            break;
        case CMD_BT_SCAN:
            exec_bt_scan(c);
            break;
        case CMD_BT_STOP_SCAN:
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
            if (c->bt_inited) {
                (void)ble_gap_disc_cancel();
            }
#endif
            xSemaphoreTake(c->lock, portMAX_DELAY);
            c->st.bt_scanning = false;
            xSemaphoreGive(c->lock);
            break;
        case CMD_BT_CONNECT_ITEM: {
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
            app_conn_bt_item_t item = {};
            bool valid = false;
            xSemaphoreTake(c->lock, portMAX_DELAY);
            if (cmd.idx < c->st.bt_count) {
                item = c->st.bt_items[cmd.idx];
                valid = true;
            }
            xSemaphoreGive(c->lock);
            if (!valid || !c->bt_synced) {
                break;
            }
            (void)ble_gap_disc_cancel();
            (void)ble_gap_adv_stop();
            if (c->bt_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
                (void)ble_gap_terminate(c->bt_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
                vTaskDelay(pdMS_TO_TICKS(80));
            }
            xSemaphoreTake(c->lock, portMAX_DELAY);
            c->st.bt_scanning = false;
            copy_str(c->st.bt_peer, sizeof(c->st.bt_peer), item.name);
            snprintf(c->st.bt_status, sizeof(c->st.bt_status), "正在连接 %s...", item.name);
            xSemaphoreGive(c->lock);

            ble_addr_t peer_addr = {.type = item.addr_type};
            memcpy(peer_addr.val, item.addr, 6);
            const int rc = ble_gap_connect(c->bt_own_addr_type, &peer_addr, 5000,
                                           NULL, ble_gap_event, c);
            if (rc != 0) {
                xSemaphoreTake(c->lock, portMAX_DELAY);
                c->st.bt_peer[0] = '\0';
                copy_str(c->st.bt_status, sizeof(c->st.bt_status), "BLE 连接发起失败");
                xSemaphoreGive(c->lock);
            }
#endif
            break;
        }
        case CMD_BT_DISCONNECT:
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
            if (c->bt_inited && c->bt_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
                (void)ble_gap_terminate(c->bt_conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            }
#endif
            break;
        default:
            break;
        }
    }
    vTaskDelete(NULL);
}

static void post_cmd(app_connectivity_handle_t handle, const conn_cmd_t *cmd)
{
    if (!handle || !handle->cmd_q || !cmd) {
        return;
    }
    (void)xQueueSend(handle->cmd_q, cmd, 0);
}

esp_err_t app_connectivity_start(bool wifi_init_en, bool bt_init_en,
                                 app_connectivity_handle_t *out_handle)
{
    if (!out_handle) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    struct app_connectivity *c = calloc(1, sizeof(*c));
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->lock = xSemaphoreCreateMutex();
    c->cmd_q = xQueueCreate(CONN_CMD_QUEUE_LEN, sizeof(conn_cmd_t));
    if (!c->lock || !c->cmd_q) {
        if (c->lock) {
            vSemaphoreDelete(c->lock);
        }
        if (c->cmd_q) {
            vQueueDelete(c->cmd_q);
        }
        free(c);
        return ESP_ERR_NO_MEM;
    }
    copy_str(c->st.wifi_status, sizeof(c->st.wifi_status), "已关闭");
    copy_str(c->st.bt_status, sizeof(c->st.bt_status), "已关闭");
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    c->bt_conn_handle = BLE_HS_CONN_HANDLE_NONE;
#endif

    if (xTaskCreate(conn_task, "app_conn", CONN_TASK_STACK, c, CONN_TASK_PRIO, &c->task) != pdPASS) {
        vSemaphoreDelete(c->lock);
        vQueueDelete(c->cmd_q);
        free(c);
        return ESP_ERR_NO_MEM;
    }

    if (wifi_init_en) {
        app_connectivity_set_wifi_enabled(c, true);
    }
    if (bt_init_en) {
        app_connectivity_set_bt_enabled(c, true);
    }
    *out_handle = c;
    return ESP_OK;
}

void app_connectivity_stop(app_connectivity_handle_t *handle)
{
    if (!handle || !*handle) {
        return;
    }
    struct app_connectivity *c = *handle;
    c->stopping = true;
    vTaskDelay(pdMS_TO_TICKS(120));
    if (c->lock) {
        vSemaphoreDelete(c->lock);
    }
    if (c->cmd_q) {
        vQueueDelete(c->cmd_q);
    }
    free(c);
    *handle = NULL;
}

void app_connectivity_get_status(app_connectivity_handle_t handle, app_conn_status_t *out)
{
    if (!handle || !out) {
        return;
    }
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    *out = handle->st;
    xSemaphoreGive(handle->lock);
}

void app_connectivity_set_wifi_enabled(app_connectivity_handle_t handle, bool enabled)
{
    const conn_cmd_t cmd = {.type = enabled ? CMD_WIFI_ENABLE : CMD_WIFI_DISABLE};
    post_cmd(handle, &cmd);
}

void app_connectivity_set_sleep_mode(app_connectivity_handle_t handle, bool sleeping)
{
    if (!handle) {
        return;
    }
    xSemaphoreTake(handle->lock, portMAX_DELAY);
    const bool changed = (handle->sleep_mode != sleeping);
    handle->sleep_mode = sleeping;
    const bool started = handle->wifi_started;
    xSemaphoreGive(handle->lock);
    if (changed && started) {
        (void)esp_wifi_set_ps(sleeping ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM);
    }
}

void app_connectivity_wifi_scan(app_connectivity_handle_t handle)
{
    const conn_cmd_t cmd = {.type = CMD_WIFI_SCAN};
    post_cmd(handle, &cmd);
}

void app_connectivity_wifi_connect_item(app_connectivity_handle_t handle, uint8_t idx)
{
    const conn_cmd_t cmd = {.type = CMD_WIFI_CONNECT_ITEM, .idx = idx};
    post_cmd(handle, &cmd);
}

void app_connectivity_wifi_connect_cred(app_connectivity_handle_t handle,
                                        const char *ssid, const char *password)
{
    conn_cmd_t cmd = {.type = CMD_WIFI_CONNECT_CRED};
    copy_str(cmd.ssid, sizeof(cmd.ssid), ssid);
    copy_str(cmd.password, sizeof(cmd.password), password);
    post_cmd(handle, &cmd);
}

bool app_connectivity_has_saved_wifi(const char *ssid)
{
    if (!ssid || !ssid[0]) {
        return false;
    }
    char saved_ssid[33] = {};
    char saved_pass[65] = {};
    const bool ok = load_saved_wifi_cred(saved_ssid, sizeof(saved_ssid),
                                         saved_pass, sizeof(saved_pass));
    memset(saved_pass, 0, sizeof(saved_pass));
    return ok && strcmp(saved_ssid, ssid) == 0;
}

void app_connectivity_wifi_disconnect(app_connectivity_handle_t handle)
{
    const conn_cmd_t cmd = {.type = CMD_WIFI_DISCONNECT};
    post_cmd(handle, &cmd);
}

void app_connectivity_set_bt_enabled(app_connectivity_handle_t handle, bool enabled)
{
    const conn_cmd_t cmd = {.type = enabled ? CMD_BT_ENABLE : CMD_BT_DISABLE};
    post_cmd(handle, &cmd);
}

void app_connectivity_bt_scan(app_connectivity_handle_t handle)
{
    const conn_cmd_t cmd = {.type = CMD_BT_SCAN};
    post_cmd(handle, &cmd);
}

void app_connectivity_bt_stop_scan(app_connectivity_handle_t handle)
{
    const conn_cmd_t cmd = {.type = CMD_BT_STOP_SCAN};
    post_cmd(handle, &cmd);
}

void app_connectivity_bt_connect_item(app_connectivity_handle_t handle, uint8_t idx)
{
    const conn_cmd_t cmd = {.type = CMD_BT_CONNECT_ITEM, .idx = idx};
    post_cmd(handle, &cmd);
}

void app_connectivity_bt_disconnect(app_connectivity_handle_t handle)
{
    const conn_cmd_t cmd = {.type = CMD_BT_DISCONNECT};
    post_cmd(handle, &cmd);
}
