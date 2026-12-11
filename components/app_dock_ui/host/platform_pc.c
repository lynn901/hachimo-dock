// SPDX-License-Identifier: Apache-2.0

#include <stdio.h>

#include "app_dock_ui.h"
#include "gsp_sim_bridge.h"

#define TICK_MS 33u

static struct {
    app_dock_ui_handle_t controller;
    void *timer;
    uint32_t now_ms;
    uint32_t phase;
} backend;

static void pc_tick(esp_gsp_handle_t ui, void *ctx)
{
    (void)ui;
    (void)ctx;
    if (!backend.controller) {
        return;
    }
    backend.now_ms += TICK_MS;

    const uint32_t step = backend.now_ms / 450u;
    if (step != backend.phase) {
        backend.phase = step;
        switch (step % 7u) {
        case 0:
            app_dock_ui_set_presence(backend.controller, DOCK_PRESENCE_WELCOME, backend.now_ms);
            break;
        case 1:
            app_dock_ui_set_presence(backend.controller, DOCK_PRESENCE_NORMAL, backend.now_ms);
            app_dock_ui_set_agent(backend.controller, 0, "AGY", DOCK_AGENT_THINKING,
                                  "正在阅读代码并整理思路…", true, backend.now_ms);
            break;
        case 2:
            app_dock_ui_set_agent(backend.controller, 0, "AGY", DOCK_AGENT_WORKING,
                                  "编写修改与测试中…", true, backend.now_ms);
            break;
        case 3:
            app_dock_ui_set_agent(backend.controller, 1, "WorkBuddy", DOCK_AGENT_DONE,
                                  "所有检查已通过！", true, backend.now_ms);
            break;
        case 4:
            app_dock_ui_set_agent(backend.controller, 1, "WorkBuddy", DOCK_AGENT_WAITING,
                                  "等待你的授权或确认", true, backend.now_ms);
            break;
        case 5:
            app_dock_ui_set_presence(backend.controller, DOCK_PRESENCE_LEAVING, backend.now_ms);
            break;
        case 6:
        default:
            app_dock_ui_set_presence(backend.controller, DOCK_PRESENCE_NORMAL, backend.now_ms);
            app_dock_ui_set_agent(backend.controller, 0, "AGY", DOCK_AGENT_IDLE,
                                  "准备就绪，在桌旁陪你。", true, backend.now_ms);
            break;
        }
    }
    (void)app_dock_ui_tick(backend.controller, backend.now_ms);
}

esp_gsp_err_t gsp_bridge_app_init(esp_gsp_handle_t ui)
{
    backend.now_ms = 0;
    backend.phase = 0xFFFFFFFFu;
    const esp_gsp_err_t err = app_dock_ui_create(ui, &backend.controller);
    if (err != ESP_GSP_OK) {
        return err;
    }
    app_dock_ui_set_demo(backend.controller, true, 0);
    app_dock_ui_set_agent(backend.controller, 0, "AGY", DOCK_AGENT_THINKING,
                          "Reviewing your ESP-Mosaico workspace...", true, 0);
    app_dock_ui_set_pc_stats(backend.controller, 32, 61, 88, true, "09:55", "macbook-sim", 0);
    (void)app_dock_ui_tick(backend.controller, 0);

    backend.timer = esp_gsp_timer_create(ui, TICK_MS, pc_tick, NULL);
    if (!backend.timer) {
        (void)app_dock_ui_destroy(&backend.controller);
        return ESP_GSP_ERR_NO_MEM;
    }
    return ESP_GSP_OK;
}

void gsp_bridge_app_deinit(esp_gsp_handle_t ui)
{
    if (backend.timer) {
        (void)esp_gsp_timer_delete(ui, backend.timer);
        backend.timer = NULL;
    }
    app_dock_snapshot_t snap;
    if (app_dock_ui_get_snapshot(backend.controller, &snap) == ESP_GSP_OK) {
        fprintf(stderr, "dock_backend: frames=%u page=%u last_error=%d\n",
                (unsigned)snap.frames, (unsigned)snap.page, (int)snap.last_error);
    }
    const esp_gsp_err_t err = app_dock_ui_destroy(&backend.controller);
    if (err != ESP_GSP_OK) {
        fprintf(stderr, "dock_backend: cleanup failed (%d)\n", err);
    }
}
