// SPDX-License-Identifier: Apache-2.0

#include "app_dock_ui.h"

#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GSP_BUNDLE_ENABLE_RAW_IDS 1
#include "bundle_gsp.h"
#include "pet_frames_data.h"

#define PET_FRAME_MS 83u
#define PET_LEAVE_FRAME_MS 85u
#define PET_DOUBLE_TAP_MS 400u
#define PET_DECODE_TIMEOUT_MS 600u
#define HAPPY_BURST_MS 3200u
#define MUYU_ANIM_MS 220u
#define MUYU_AUTO_INTERVAL_MS 1000u
#define ASK_SPIN_MS 350u
#define PC_STALE_MS 25000u
#define POMO_FOCUS_SEC (25u * 60u)
#define POMO_BREAK_SEC (5u * 60u)
#define DEFAULT_APPROVAL_TTL_MS 30000u
#define SWIPE_LOCK_DX_PX 28
#define SWIPE_COMMIT_DX_PX 64
#define SWIPE_SUPPRESS_CLICK_MS 220u
#define CC_ACT_QUEUE_LEN 8u
#define CC_SCROLL_MIN_Y (-196)
#define CC_SCROLL_LOCK_DY_PX 18

typedef struct {
    const char *title;
    const char *note;
} answer_entry_t;

/* Original 16 Answer Book cards from ai-maker-lab/HachimoDock. */
static const answer_entry_t s_answers[] = {
    {"先走一小步", "把问题缩小成今天能试的一步，答案常常藏在行动之后。"},
    {"给自己一点余地", "不必一次做对所有选择。留一条可调整的路，也是一种认真。"},
    {"听听真实的需要", "如果暂时不用满足别人的期待，你最想照顾的是什么？"},
    {"先把事实写下来", "把已知和猜测分开。纸上的问题，往往比脑海里的更容易看清。"},
    {"不急着说可以", "重要的承诺值得一点时间。想清楚边界，再给出你的回答。"},
    {"找人聊聊看", "换一个视角不是交出决定权，而是让自己的地图多一点信息。"},
    {"休息也是进度", "疲惫时先照顾身体。睡一觉后，再看这个问题是否还是原来的大小。"},
    {"允许一个小实验", "如果代价可承受，就做一次可撤回的尝试，让现实给你反馈。"},
    {"珍惜已经拥有的", "把注意力从还差什么，挪一点到已经做到了什么。"},
    {"今天可以慢一点", "慢不是落后。找到适合自己的节奏，比追赶每个声音更重要。"},
    {"把边界说清楚", "温和而明确地表达需要，让对方不用猜，也让自己少一点内耗。"},
    {"给变化留扇门", "过去的答案不必永远有效。新情况出现时，你可以重新选择。"},
    {"先做最重要的一件", "如果今天只能推进一件事，哪件会让明天的你轻松一些？"},
    {"不确定也很正常", "有些问题需要时间生长。暂时不知道，不代表你做得不够好。"},
    {"留意那个小开心", "一顿好饭、一阵风、一句问候，微小的快乐也值得认真接住。"},
    {"决定仍然属于你", "这张卡只是思考的起点，不是预测。重大决定请结合事实和专业意见。"},
};

#define ANSWER_COUNT (sizeof(s_answers) / sizeof(s_answers[0]))

enum {
    VIS_PAGE_PET = 1u << 0,
    VIS_PAGE_FOCUS = 1u << 1,
    VIS_PAGE_MUYU = 1u << 2,
    VIS_PAGE_PC = 1u << 3,
    VIS_PAGE_ASK = 1u << 4,
    VIS_APPROVAL = 1u << 5,
    VIS_MUYU_PLUS = 1u << 6,
    VIS_PET_FULLSCREEN = 1u << 7,
    VIS_LOW_BAT = 1u << 8,
    VIS_CC_MAIN = 1u << 9,
    VIS_CC_SUB = 1u << 10,
    VIS_CC_ITEM_0 = 1u << 11,
    VIS_CC_ITEM_1 = 1u << 12,
    VIS_CC_ITEM_2 = 1u << 13,
    VIS_CC_ITEM_3 = 1u << 14,
    VIS_QUOTA_DUAL = 1u << 15,
    VIS_QUOTA_SINGLE = 1u << 16,
    VIS_WIFI_PWD = 1u << 17,
};

static const char *const k_wifi_kb_maps[3] = {
    "qwertyuiopasdfghjkl-zxcvbnm_.@",
    "QWERTYUIOPASDFGHJKL-ZXCVBNM_.@",
    "1234567890!@#$%^&*()-_=+[]/?.,",
};

typedef struct {
    uint32_t vis_mask;
    int16_t muyu_body_y;
    int16_t muyu_mallet_x;
    int16_t muyu_mallet_y;
    int16_t muyu_plus_y;
    int16_t pomo_arc_val;
    int16_t cpu_val;
    int16_t mem_val;
    int16_t bat_val;
    int16_t appr_ttl_val;
    int16_t low_bat_bar_val;
    uint32_t pill_col;
    uint32_t slot_btn_col[DOCK_MAX_AGENTS];
    uint32_t slot_dot_col[DOCK_MAX_AGENTS];
    uint32_t pomo_start_col;
    uint32_t muyu_auto_col;
    uint32_t cc_pwr_dot_col;
    uint32_t cc_wifi_col;
    uint32_t cc_wifi_dot_col;
    uint32_t cc_bt_col;
    uint32_t cc_bt_dot_col;
    uint32_t cc_led_col;
    uint32_t cc_led_dot_col;
    uint32_t cc_rot_col;
    uint32_t cc_rot_dot_col;
    uint32_t cc_haptic_col;
    uint32_t cc_haptic_dot_col;
    uint32_t cc_auto_bright_col;
    uint32_t cc_auto_bright_dot_col;
    uint32_t cc_mic_col;
    uint32_t cc_mic_dot_col;
    uint32_t cc_sub_toggle_col;
    uint32_t cc_item_col[DOCK_CC_MAX_ITEMS];
    int16_t cc_bright_val;
    int16_t cc_vol_val;
    int16_t cc_scroll_y;
    char slot_lbl[DOCK_MAX_AGENTS][DOCK_AGENT_NAME_MAX];
    char state_lbl[20];
    char mode_lbl[24];
    char bubble_lbl[DOCK_BUBBLE_MAX + 12];
    int16_t q1_bar_val;
    int16_t q2_bar_val;
    char q1_val[12];
    char q2_val[12];
    char qs_title[DOCK_QUOTA_TEXT_MAX];
    char qs_val[DOCK_QUOTA_TEXT_MAX];
    char qs_sub[DOCK_QUOTA_TEXT_MAX];
    char pomo_phase[24];
    char pomo_time[12];
    char pomo_done[24];
    char pomo_start[12];
    char pomo_mode[12];
    char muyu_count[24];
    char muyu_auto[20];
    char pc_conn[36];
    char pc_cpu[12];
    char pc_mem[12];
    char pc_bat[16];
    char pc_host[48];
    char ask_cat[16];
    char ask_ans[48];
    char ask_note[160];
    char appr_tool[68];
    char appr_reason[DOCK_APPROVAL_REASON_MAX + 12];
    char cc_pwr_lbl[28];
    char cc_wifi_sub[48];
    char cc_bt_sub[48];
    char cc_led_sub[16];
    char cc_rot_sub[24];
    char cc_haptic_sub[16];
    char cc_auto_bright[24];
    char cc_mic_sub[24];
    char cc_bright_lbl[12];
    char cc_vol_lbl[12];
    char cc_sub_title[24];
    char cc_sub_status[64];
    char cc_sub_toggle_txt[20];
    char cc_item_name[DOCK_CC_MAX_ITEMS][36];
    char cc_item_meta[DOCK_CC_MAX_ITEMS][48];
    char low_bat_pct[24];
    char low_bat_cd[28];
    char wifi_pwd_ssid[33];
    char wifi_pwd_val[28];
    char wifi_pwd_mode_txt[16];
} dock_render_t;

struct app_dock_ui {
    esp_gsp_handle_t ui;
    dock_page_t page;
    uint8_t active_slot;
    dock_agent_slot_t slots[DOCK_MAX_AGENTS];
    dock_pc_stats_t pc;
    dock_approval_state_t approval;

    bool demo_mode;
    bool agy_quota_valid;
    uint8_t agy_5h_pct;
    uint8_t agy_wk_pct;
    bool wb_quota_valid;
    char wb_title[DOCK_QUOTA_TEXT_MAX];
    char wb_val[DOCK_QUOTA_TEXT_MAX];
    char wb_sub[DOCK_QUOTA_TEXT_MAX];
    uint32_t happy_until_ms;
    dock_presence_phase_t presence_phase;
    bool sleeping;
    bool pet_fullscreen;
    bool pet_tap_armed;
    bool pwr_ready;
    uint8_t pwr_pct;
    bool pwr_charging;
    bool pwr_full;
    bool led_enabled;
    bool low_bat_active;
    uint8_t low_bat_pct;
    uint8_t low_bat_sec;
    uint8_t low_bat_bar;
    bool low_bat_applied;
    uint32_t pet_last_tap_ms;
    uint32_t pet_happy_before_tap_ms;
    bool ptr_down;
    int32_t ptr_start_x;
    int32_t ptr_start_y;
    int32_t ptr_last_x;
    int32_t ptr_last_y;
    bool ptr_swiped;
    bool ptr_scrolling;
    int16_t ptr_scroll_start_y;
    uint32_t swipe_suppress_until_ms;

    bool cc_open;
    dock_cc_sub_t cc_sub;
    int16_t cc_scroll_y;
    uint8_t cc_brightness;
    uint8_t cc_volume;
    bool cc_rot_locked;
    uint16_t cc_rot_angle;
    bool haptic_enabled;
    bool auto_brightness;
    bool light_ready;
    uint8_t light_level;
    bool mic_ready;
    bool mic_enabled;
    bool mic_speaking;
    uint8_t mic_pending;
    bool wifi_enabled;
    bool wifi_connected;
    bool wifi_scanning;
    char wifi_ssid[33];
    char wifi_status[48];
    uint8_t wifi_count;
    dock_cc_list_item_t wifi_items[DOCK_CC_MAX_ITEMS];
    bool bt_enabled;
    bool bt_connected;
    bool bt_scanning;
    char bt_peer[32];
    char bt_status[48];
    uint8_t bt_count;
    dock_cc_list_item_t bt_items[DOCK_CC_MAX_ITEMS];
    dock_cc_action_t cc_acts[CC_ACT_QUEUE_LEN];
    uint8_t cc_act_head;
    uint8_t cc_act_tail;
    bool cc_applied;
    bool cc_sub_applied;
    bool wifi_pwd_open;
    uint8_t wifi_pwd_mode;
    char wifi_pwd_ssid[33];
    char wifi_pwd_buf[65];
    uint8_t wifi_pwd_len;
    char pending_wifi_ssid[33];
    char pending_wifi_pass[65];
    bool pending_wifi_cred_ready;
    bool wifi_pwd_applied;
    uint8_t wifi_pwd_mode_applied;

    uint8_t pet_clip;
    uint8_t pet_frame_idx;
    int8_t pet_frame_dir;
    uint32_t pet_last_frame_ms;
    uint32_t pet_decode_started_ms;
    bool pet_last_bind_fullscreen;
    atomic_bool pet_decode_busy;

    bool pomo_running;
    bool pomo_break;
    uint16_t pomo_remain_sec;
    uint16_t pomo_completed;
    uint32_t pomo_last_sec_ms;

    uint32_t merit;
    bool muyu_auto;
    uint32_t muyu_hit_ms;
    uint32_t muyu_last_auto_ms;

    int16_t ask_index;
    bool ask_spinning;
    uint32_t ask_spin_until_ms;

    uint16_t pending_haptic_ms;
    uint8_t led_r;
    uint8_t led_g;
    uint8_t led_b;
    dock_led_mode_t led_mode;

    uint32_t rng;
    uint32_t last_now_ms;
    uint32_t frames;
    esp_gsp_err_t last_error;

    dock_render_t applied;
    bool applied_valid;
    bool page_applied[DOCK_PAGE_COUNT];
    bool appr_applied;
};

static void note_err(struct app_dock_ui *s, esp_gsp_err_t err)
{
    if (err != ESP_GSP_OK) {
        s->last_error = err;
    }
}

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

static size_t utf8_char_len(const char *p)
{
    const unsigned char c = (unsigned char)p[0];
    if (c < 0x80u) {
        return 1;
    }
    if ((c & 0xE0u) == 0xC0u && p[1]) {
        return 2;
    }
    if ((c & 0xF0u) == 0xE0u && p[1] && p[2]) {
        return 3;
    }
    if ((c & 0xF8u) == 0xF0u && p[1] && p[2] && p[3]) {
        return 4;
    }
    return 1;
}

static void wrap_utf8_text(char *dst, size_t cap, const char *src, uint8_t max_cols)
{
    if (!dst || cap == 0) {
        return;
    }
    if (!src || max_cols == 0) {
        dst[0] = '\0';
        return;
    }
    size_t di = 0;
    uint8_t cols = 0;
    const char *p = src;
    while (*p && di + 1 < cap) {
        if (*p == '\n') {
            dst[di++] = '\n';
            cols = 0;
            p++;
            continue;
        }
        if (*p == '\r') {
            p++;
            continue;
        }
        const size_t clen = utf8_char_len(p);
        const uint8_t cw = (clen == 1) ? 1u : 2u;
        if (cols > 0 && (uint16_t)cols + cw > max_cols) {
            if (di + 1 < cap) {
                dst[di++] = '\n';
            }
            cols = 0;
            if (*p == ' ') {
                p++;
                continue;
            }
        }
        if (di + clen >= cap) {
            break;
        }
        memcpy(dst + di, p, clen);
        di += clen;
        p += clen;
        cols = (uint8_t)(cols + cw);
    }
    dst[di] = '\0';
}

static int16_t clamp16(int32_t v, int16_t lo, int16_t hi)
{
    if (v < lo) {
        return lo;
    }
    if (v > hi) {
        return hi;
    }
    return (int16_t)v;
}

static uint32_t rng_next(struct app_dock_ui *s)
{
    uint32_t x = s->rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s->rng = x ? x : 0x9E3779B9u;
    return s->rng;
}

static void trigger_haptic(struct app_dock_ui *s, uint16_t ms)
{
    if (ms > s->pending_haptic_ms) {
        s->pending_haptic_ms = ms;
    }
}

static void push_cc_action(struct app_dock_ui *s, dock_cc_action_type_t type, int32_t arg)
{
    if (!s || type == DOCK_CC_ACT_NONE) {
        return;
    }
    const uint8_t next = (uint8_t)((s->cc_act_tail + 1u) % CC_ACT_QUEUE_LEN);
    if (next == s->cc_act_head) {
        s->cc_act_head = (uint8_t)((s->cc_act_head + 1u) % CC_ACT_QUEUE_LEN);
    }
    s->cc_acts[s->cc_act_tail] = (dock_cc_action_t){.type = type, .arg = arg};
    s->cc_act_tail = next;
}

static void pet_image_released(void *ctx)
{
    (void)ctx;
}

static void pet_image_completed(esp_gsp_handle_t ui, uint16_t bind, gsp_err_t status, void *ctx)
{
    (void)ui;
    (void)bind;
    (void)status;
    struct app_dock_ui *s = ctx;
    if (s) {
        atomic_store_explicit(&s->pet_decode_busy, false, memory_order_release);
    }
}

static uint32_t state_accent_color(dock_agent_state_t st)
{
    switch (st) {
    case DOCK_AGENT_THINKING:
        return 0x38BDF8u;
    case DOCK_AGENT_WORKING:
        return 0x2DD4BFu;
    case DOCK_AGENT_WAITING:
        return 0xFBBF24u;
    case DOCK_AGENT_DONE:
        return 0x34D399u;
    case DOCK_AGENT_ERROR:
        return 0xFB7185u;
    case DOCK_AGENT_SLEEP:
        return 0xA78BFAu;
    case DOCK_AGENT_IDLE:
    default:
        return 0xF5B971u;
    }
}

static const char *state_zh_label(dock_agent_state_t st)
{
    switch (st) {
    case DOCK_AGENT_THINKING:
        return "思考中";
    case DOCK_AGENT_WORKING:
        return "工作中";
    case DOCK_AGENT_WAITING:
        return "等待确认";
    case DOCK_AGENT_DONE:
        return "已完成";
    case DOCK_AGENT_ERROR:
        return "出现异常";
    case DOCK_AGENT_SLEEP:
        return "休息中";
    case DOCK_AGENT_IDLE:
    default:
        return "待机中";
    }
}

static uint8_t state_to_clip(dock_agent_state_t st)
{
    switch (st) {
    case DOCK_AGENT_THINKING:
        return PET_CLIP_THINKING;
    case DOCK_AGENT_WORKING:
        return PET_CLIP_WORKING;
    case DOCK_AGENT_WAITING:
        return PET_CLIP_WAITING;
    case DOCK_AGENT_DONE:
        return PET_CLIP_DONE;
    case DOCK_AGENT_ERROR:
        return PET_CLIP_ERROR;
    case DOCK_AGENT_SLEEP:
        return PET_CLIP_SLEEP;
    case DOCK_AGENT_IDLE:
    default:
        return PET_CLIP_IDLE;
    }
}

static void sync_led_feedback(struct app_dock_ui *s, uint32_t now_ms)
{
    if (!s->led_enabled) {
        s->led_r = 0;
        s->led_g = 0;
        s->led_b = 0;
        s->led_mode = DOCK_LED_OFF;
        return;
    }
    if (s->sleeping || s->presence_phase == DOCK_PRESENCE_SLEEPING) {
        s->led_r = 0;
        s->led_g = 0;
        s->led_b = 0;
        s->led_mode = DOCK_LED_OFF;
        return;
    }
    if (s->low_bat_active) {
        s->led_r = 251;
        s->led_g = 113;
        s->led_b = 133;
        s->led_mode = DOCK_LED_PULSE;
        return;
    }
    if (s->approval.pending) {
        s->led_r = 255;
        s->led_g = 176;
        s->led_b = 24;
        s->led_mode = DOCK_LED_PULSE;
        return;
    }
    if (s->presence_phase == DOCK_PRESENCE_WELCOME) {
        s->led_r = 52;
        s->led_g = 211;
        s->led_b = 153;
        s->led_mode = DOCK_LED_SOLID;
        return;
    }
    if (s->presence_phase == DOCK_PRESENCE_LEAVING) {
        s->led_r = 90;
        s->led_g = 72;
        s->led_b = 160;
        s->led_mode = DOCK_LED_BREATHE;
        return;
    }
    if (now_ms < s->happy_until_ms) {
        s->led_r = 52;
        s->led_g = 211;
        s->led_b = 153;
        s->led_mode = DOCK_LED_SOLID;
        return;
    }
    if (s->page == DOCK_PAGE_MUYU && (now_ms - s->muyu_hit_ms) < MUYU_ANIM_MS) {
        s->led_r = 245;
        s->led_g = 185;
        s->led_b = 90;
        s->led_mode = DOCK_LED_PULSE;
        return;
    }
    if (s->page == DOCK_PAGE_FOCUS && s->pomo_running) {
        if (s->pomo_break) {
            s->led_r = 52;
            s->led_g = 211;
            s->led_b = 153;
        } else {
            s->led_r = 245;
            s->led_g = 165;
            s->led_b = 85;
        }
        s->led_mode = DOCK_LED_BREATHE;
        return;
    }
    const dock_agent_state_t st = s->slots[s->active_slot].state;
    switch (st) {
    case DOCK_AGENT_THINKING:
        s->led_r = 56;
        s->led_g = 189;
        s->led_b = 248;
        s->led_mode = DOCK_LED_BREATHE;
        break;
    case DOCK_AGENT_WORKING:
        s->led_r = 45;
        s->led_g = 212;
        s->led_b = 191;
        s->led_mode = DOCK_LED_CHASE;
        break;
    case DOCK_AGENT_WAITING:
        s->led_r = 251;
        s->led_g = 191;
        s->led_b = 36;
        s->led_mode = DOCK_LED_PULSE;
        break;
    case DOCK_AGENT_DONE:
        s->led_r = 52;
        s->led_g = 211;
        s->led_b = 153;
        s->led_mode = DOCK_LED_SOLID;
        break;
    case DOCK_AGENT_ERROR:
        s->led_r = 251;
        s->led_g = 113;
        s->led_b = 133;
        s->led_mode = DOCK_LED_PULSE;
        break;
    case DOCK_AGENT_SLEEP:
        s->led_r = 120;
        s->led_g = 96;
        s->led_b = 200;
        s->led_mode = DOCK_LED_BREATHE;
        break;
    case DOCK_AGENT_IDLE:
    default:
        s->led_r = 217;
        s->led_g = 155;
        s->led_b = 82;
        s->led_mode = DOCK_LED_BREATHE;
        break;
    }
}

static void step_pet_video(struct app_dock_ui *s, uint32_t now_ms)
{
    if (s->sleeping || s->cc_open || s->page != DOCK_PAGE_PET || s->approval.pending) {
        return;
    }
    uint8_t target_clip = 0;
    uint32_t frame_period = PET_FRAME_MS;
    if (s->presence_phase == DOCK_PRESENCE_LEAVING) {
        target_clip = PET_CLIP_LEAVE;
        frame_period = PET_LEAVE_FRAME_MS;
    } else if (s->presence_phase == DOCK_PRESENCE_WELCOME) {
        target_clip = PET_CLIP_WELCOME;
    } else if (now_ms < s->happy_until_ms) {
        target_clip = PET_CLIP_LICK;
    } else {
        target_clip = state_to_clip(s->slots[s->active_slot].state);
    }
    const bool fullscreen = s->pet_fullscreen;
    const bool clip_changed =
        (target_clip != s->pet_clip) || (fullscreen != s->pet_last_bind_fullscreen);
    if (!clip_changed && (now_ms - s->pet_last_frame_ms) < frame_period) {
        return;
    }
    if (!clip_changed && s->presence_phase == DOCK_PRESENCE_LEAVING &&
        s->pet_frame_idx + 1u >= PET_FRAMES_PER_CLIP) {
        return;
    }
    if (atomic_load_explicit(&s->pet_decode_busy, memory_order_acquire)) {
        if ((now_ms - s->pet_decode_started_ms) < PET_DECODE_TIMEOUT_MS) {
            return;
        }
        atomic_store_explicit(&s->pet_decode_busy, false, memory_order_release);
    }

    if (clip_changed) {
        s->pet_clip = target_clip;
        s->pet_frame_idx = 0;
        s->pet_frame_dir = 1;
    } else if (s->presence_phase == DOCK_PRESENCE_LEAVING) {
        if (s->pet_frame_idx + 1u < PET_FRAMES_PER_CLIP) {
            s->pet_frame_idx++;
        }
    } else {
        if (s->pet_frame_dir >= 0) {
            if (s->pet_frame_idx + 1u < PET_FRAMES_PER_CLIP) {
                s->pet_frame_idx++;
            } else {
                s->pet_frame_dir = -1;
                if (s->pet_frame_idx > 0) {
                    s->pet_frame_idx--;
                }
            }
        } else {
            if (s->pet_frame_idx > 0) {
                s->pet_frame_idx--;
            } else {
                s->pet_frame_dir = 1;
                if (PET_FRAMES_PER_CLIP > 1u) {
                    s->pet_frame_idx++;
                }
            }
        }
    }

    const pet_frame_t *frame = pet_frames_get(s->pet_clip, s->pet_frame_idx);
    if (!frame || !frame->data || frame->size == 0) {
        return;
    }

    s->pet_decode_started_ms = now_ms;
    atomic_store_explicit(&s->pet_decode_busy, true, memory_order_release);
    const uint16_t target_bind =
        fullscreen ? GSP_DOCK_BIND_PET_FULL_FRAME : GSP_DOCK_BIND_PET_FRAME;
    const esp_gsp_image_options_t options = {
        .ownership = ESP_GSP_IMAGE_BORROW,
        .on_release = pet_image_released,
        .release_ctx = NULL,
        .on_complete = pet_image_completed,
        .complete_ctx = s,
        .cache_key = 0x50450000u | ((uint32_t)s->pet_clip << 8) | (uint32_t)s->pet_frame_idx,
    };
    const esp_gsp_err_t err = esp_gsp_set_image_ex(s->ui, target_bind,
                                                   frame->data, frame->size, &options);
    if (err != ESP_GSP_OK) {
        atomic_store_explicit(&s->pet_decode_busy, false, memory_order_release);
        note_err(s, err);
    } else {
        s->pet_last_bind_fullscreen = fullscreen;
        s->pet_last_frame_ms = now_ms;
    }
}

static void step_timers(struct app_dock_ui *s, uint32_t now_ms)
{
    if (s->approval.pending && s->approval.ttl_ms > 0) {
        if ((now_ms - s->approval.started_ms) >= s->approval.ttl_ms) {
            copy_str(s->approval.last_decided_id, sizeof(s->approval.last_decided_id),
                     s->approval.id);
            s->approval.last_decision = DOCK_DECISION_EXPIRED;
            s->approval.pending = false;
        }
    }

    if (s->pomo_running) {
        if (s->pomo_last_sec_ms == 0) {
            s->pomo_last_sec_ms = now_ms;
        }
        while (s->pomo_running && (now_ms - s->pomo_last_sec_ms) >= 1000u) {
            s->pomo_last_sec_ms += 1000u;
            if (s->pomo_remain_sec > 0) {
                s->pomo_remain_sec--;
            }
            if (s->pomo_remain_sec == 0) {
                trigger_haptic(s, 180);
                if (!s->pomo_break) {
                    s->pomo_completed++;
                    s->pomo_break = true;
                    s->pomo_remain_sec = POMO_BREAK_SEC;
                } else {
                    s->pomo_break = false;
                    s->pomo_remain_sec = POMO_FOCUS_SEC;
                    s->pomo_running = false;
                }
            }
        }
    }

    if (s->page == DOCK_PAGE_MUYU && s->muyu_auto) {
        if ((now_ms - s->muyu_last_auto_ms) >= MUYU_AUTO_INTERVAL_MS) {
            s->muyu_last_auto_ms = now_ms;
            s->merit++;
            s->muyu_hit_ms = now_ms;
            trigger_haptic(s, 32);
        }
    }

    if (s->ask_spinning && now_ms >= s->ask_spin_until_ms) {
        s->ask_spinning = false;
        s->ask_index = (int16_t)(rng_next(s) % ANSWER_COUNT);
        trigger_haptic(s, 45);
    }

    if (s->pc.online && !s->demo_mode && s->pc.updated_ms > 0 &&
        (now_ms - s->pc.updated_ms) > PC_STALE_MS) {
        s->pc.online = false;
    }

    if (s->pet_tap_armed && (now_ms - s->pet_last_tap_ms) > PET_DOUBLE_TAP_MS) {
        s->pet_tap_armed = false;
    }
}

static void compute_render(struct app_dock_ui *s, uint32_t now_ms, dock_render_t *out)
{
    memset(out, 0, sizeof(*out));

    switch (s->page) {
    case DOCK_PAGE_FOCUS:
        out->vis_mask |= VIS_PAGE_FOCUS;
        break;
    case DOCK_PAGE_MUYU:
        out->vis_mask |= VIS_PAGE_MUYU;
        break;
    case DOCK_PAGE_PC:
        out->vis_mask |= VIS_PAGE_PC;
        break;
    case DOCK_PAGE_ASK:
        out->vis_mask |= VIS_PAGE_ASK;
        break;
    case DOCK_PAGE_PET:
    default:
        out->vis_mask |= VIS_PAGE_PET;
        break;
    }
    if (s->page == DOCK_PAGE_PET && s->pet_fullscreen) {
        out->vis_mask |= VIS_PET_FULLSCREEN;
    }
    if (s->approval.pending) {
        out->vis_mask |= VIS_APPROVAL;
    }
    if (s->low_bat_active) {
        out->vis_mask |= VIS_LOW_BAT;
    }
    if (s->cc_open) {
        if (s->cc_sub == DOCK_CC_SUB_NONE) {
            out->vis_mask |= VIS_CC_MAIN;
        } else {
            out->vis_mask |= VIS_CC_SUB;
        }
    }
    if (s->wifi_pwd_open) {
        out->vis_mask |= VIS_WIFI_PWD;
    }

    const dock_agent_slot_t *active = &s->slots[s->active_slot];
    const bool pet_happy = (now_ms < s->happy_until_ms);
    const dock_agent_state_t visual_state = pet_happy ? DOCK_AGENT_DONE : active->state;

    for (int i = 0; i < DOCK_MAX_AGENTS; ++i) {
        copy_str(out->slot_lbl[i], sizeof(out->slot_lbl[i]), s->slots[i].name);
        out->slot_btn_col[i] = (i == (int)s->active_slot) ? 0x262033u : 0x16131Eu;
        out->slot_dot_col[i] =
            s->slots[i].active ? state_accent_color(s->slots[i].state) : 0x5A526Bu;
    }

    if (s->demo_mode) {
        copy_str(out->mode_lbl, sizeof(out->mode_lbl), "演示模式");
    } else if (s->pc.online) {
        copy_str(out->mode_lbl, sizeof(out->mode_lbl), "USB 实时");
    } else {
        copy_str(out->mode_lbl, sizeof(out->mode_lbl), "本地模式");
    }

    if (s->presence_phase == DOCK_PRESENCE_WELCOME) {
        out->pill_col = 0x34D399u;
        copy_str(out->state_lbl, sizeof(out->state_lbl), "欢迎回来");
        wrap_utf8_text(out->bubble_lbl, sizeof(out->bubble_lbl),
                       "欢迎回来！小狗摇尾巴迎接你～", 48);
    } else if (s->presence_phase == DOCK_PRESENCE_LEAVING) {
        out->pill_col = 0xA78BFAu;
        copy_str(out->state_lbl, sizeof(out->state_lbl), "小狗离开");
        wrap_utf8_text(out->bubble_lbl, sizeof(out->bubble_lbl),
                       "主人离开啦，小狗先去休息一会儿，屏幕即将休眠…", 48);
    } else {
        out->pill_col = state_accent_color(visual_state);
        copy_str(out->state_lbl, sizeof(out->state_lbl), state_zh_label(visual_state));
        wrap_utf8_text(out->bubble_lbl, sizeof(out->bubble_lbl),
                       pet_happy ? "摸摸头！西高地小狗开心得直舔屏幕～" : active->bubble, 48);
    }

    if (s->active_slot == 0u) {
        out->vis_mask |= VIS_QUOTA_DUAL;
        if (s->agy_quota_valid) {
            out->q1_bar_val = (int16_t)(s->agy_5h_pct > 100u ? 100u : s->agy_5h_pct);
            out->q2_bar_val = (int16_t)(s->agy_wk_pct > 100u ? 100u : s->agy_wk_pct);
            snprintf(out->q1_val, sizeof(out->q1_val), "%u%%", (unsigned)out->q1_bar_val);
            snprintf(out->q2_val, sizeof(out->q2_val), "%u%%", (unsigned)out->q2_bar_val);
        } else {
            out->q1_bar_val = 0;
            out->q2_bar_val = 0;
            copy_str(out->q1_val, sizeof(out->q1_val), "--");
            copy_str(out->q2_val, sizeof(out->q2_val), "--");
        }
    } else if (s->active_slot == 1u) {
        out->vis_mask |= VIS_QUOTA_SINGLE;
        copy_str(out->qs_title, sizeof(out->qs_title),
                 s->wb_title[0] ? s->wb_title : "WorkBuddy 积分");
        copy_str(out->qs_val, sizeof(out->qs_val),
                 s->wb_quota_valid && s->wb_val[0] ? s->wb_val : "--");
        copy_str(out->qs_sub, sizeof(out->qs_sub),
                 s->wb_quota_valid && s->wb_sub[0] ? s->wb_sub : "等待同步");
    } else {
        out->vis_mask |= VIS_QUOTA_SINGLE;
        copy_str(out->qs_title, sizeof(out->qs_title), "AGENT 3 用量");
        copy_str(out->qs_val, sizeof(out->qs_val), "--");
        copy_str(out->qs_sub, sizeof(out->qs_sub), "等待接入");
    }

    /* Pomodoro page */
    const uint16_t total_sec = s->pomo_break ? POMO_BREAK_SEC : POMO_FOCUS_SEC;
    out->pomo_arc_val = clamp16((int32_t)s->pomo_remain_sec * 1000 / (int32_t)total_sec, 0, 1000);
    snprintf(out->pomo_phase, sizeof(out->pomo_phase), "%s  #%u",
             s->pomo_break ? "休息中" : "专注中", (unsigned)(s->pomo_completed + 1u));
    snprintf(out->pomo_time, sizeof(out->pomo_time), "%02u:%02u",
             (unsigned)(s->pomo_remain_sec / 60u), (unsigned)(s->pomo_remain_sec % 60u));
    snprintf(out->pomo_done, sizeof(out->pomo_done), "已完成 %u 次", (unsigned)s->pomo_completed);
    copy_str(out->pomo_start, sizeof(out->pomo_start), s->pomo_running ? "暂停" : "开始");
    out->pomo_start_col = s->pomo_running ? 0x38BDF8u : 0xD99B52u;
    copy_str(out->pomo_mode, sizeof(out->pomo_mode), s->pomo_break ? "5分" : "25分");

    /* Wooden Fish page */
    snprintf(out->muyu_count, sizeof(out->muyu_count), "功德  %lu", (unsigned long)s->merit);
    copy_str(out->muyu_auto, sizeof(out->muyu_auto), s->muyu_auto ? "自动敲击: 开" : "自动敲击: 关");
    out->muyu_auto_col = s->muyu_auto ? 0xD99B52u : 0x241C16u;

    const uint32_t hit_dt = (s->muyu_hit_ms > 0) ? (now_ms - s->muyu_hit_ms) : MUYU_ANIM_MS;
    if (hit_dt < MUYU_ANIM_MS) {
        const float k = 1.0f - (float)hit_dt / (float)MUYU_ANIM_MS;
        out->vis_mask |= VIS_MUYU_PLUS;
        out->muyu_body_y = clamp16(36 + ((int32_t)lroundf(8.0f * k) & ~3), 28, 48);
        out->muyu_mallet_x = clamp16(248 - ((int32_t)lroundf(40.0f * k) & ~3), 188, 268);
        out->muyu_mallet_y = clamp16(8 + ((int32_t)lroundf(36.0f * k) & ~3), 4, 56);
        out->muyu_plus_y = clamp16(28 - ((int32_t)lroundf(24.0f * (1.0f - k)) & ~3), 4, 44);
    } else {
        out->muyu_body_y = 36;
        out->muyu_mallet_x = 248;
        out->muyu_mallet_y = 8;
        out->muyu_plus_y = 16;
    }

    /* PC Monitor page */
    out->cpu_val = clamp16(s->pc.cpu_pct, 0, 100);
    out->mem_val = clamp16(s->pc.mem_pct, 0, 100);
    out->bat_val = clamp16(s->pc.bat_pct, 0, 100);
    snprintf(out->pc_cpu, sizeof(out->pc_cpu), "%u%%", (unsigned)out->cpu_val);
    snprintf(out->pc_mem, sizeof(out->pc_mem), "%u%%", (unsigned)out->mem_val);
    snprintf(out->pc_bat, sizeof(out->pc_bat), "%u%%%s", (unsigned)out->bat_val,
             s->pc.charging ? " 充电中" : "");
    if (s->pc.online) {
        snprintf(out->pc_conn, sizeof(out->pc_conn), "USB 实时 - %s", s->pc.clock_str);
    } else if (s->demo_mode) {
        copy_str(out->pc_conn, sizeof(out->pc_conn), "演示模式");
    } else {
        copy_str(out->pc_conn, sizeof(out->pc_conn), "等待电脑桥接");
    }
    snprintf(out->pc_host, sizeof(out->pc_host), "主机: %s",
             s->pc.host[0] ? s->pc.host : "等待桥接");

    /* Answer Book page */
    if (s->ask_spinning) {
        const size_t spin_idx = (now_ms / 65u) % ANSWER_COUNT;
        copy_str(out->ask_cat, sizeof(out->ask_cat), "翻开这一页");
        copy_str(out->ask_ans, sizeof(out->ask_ans), s_answers[spin_idx].title);
        wrap_utf8_text(out->ask_note, sizeof(out->ask_note), "静心一刻，正在翻开答案…", 40);
    } else if (s->ask_index < 0) {
        copy_str(out->ask_cat, sizeof(out->ask_cat), "答案之书");
        copy_str(out->ask_ans, sizeof(out->ask_ans), "把问题放在心里");
        wrap_utf8_text(out->ask_note, sizeof(out->ask_note), "仅供思考，不替你作决定。", 40);
    } else {
        const answer_entry_t *ans = &s_answers[(size_t)s->ask_index % ANSWER_COUNT];
        copy_str(out->ask_cat, sizeof(out->ask_cat), "答案之书");
        copy_str(out->ask_ans, sizeof(out->ask_ans), ans->title);
        wrap_utf8_text(out->ask_note, sizeof(out->ask_note), ans->note, 40);
    }

    /* Approval modal */
    if (s->approval.pending) {
        snprintf(out->appr_tool, sizeof(out->appr_tool), "%s - %s",
                 s->approval.agent[0] ? s->approval.agent : "AGENT",
                 s->approval.tool[0] ? s->approval.tool : "tool");
        wrap_utf8_text(out->appr_reason, sizeof(out->appr_reason),
                       s->approval.reason[0] ? s->approval.reason : "确认执行请求的工具操作？", 40);
        if (s->approval.ttl_ms > 0) {
            const uint32_t elapsed = now_ms - s->approval.started_ms;
            const int32_t pct = (elapsed >= s->approval.ttl_ms)
                                    ? 0
                                    : (int32_t)(((s->approval.ttl_ms - elapsed) * 100u) /
                                                s->approval.ttl_ms);
            out->appr_ttl_val = clamp16(pct, 0, 100);
        } else {
            out->appr_ttl_val = 100;
        }
    }

    if (!s->pwr_ready) {
        out->cc_pwr_dot_col = 0x6E6582u;
        snprintf(out->cc_pwr_lbl, sizeof(out->cc_pwr_lbl), "电量 --");
    } else if (s->pwr_full) {
        out->cc_pwr_dot_col = 0x38BDF8u;
        snprintf(out->cc_pwr_lbl, sizeof(out->cc_pwr_lbl), "已满 %u%%", (unsigned)s->pwr_pct);
    } else if (s->pwr_charging) {
        out->cc_pwr_dot_col = 0x34D399u;
        snprintf(out->cc_pwr_lbl, sizeof(out->cc_pwr_lbl), "充电中 %u%%", (unsigned)s->pwr_pct);
    } else {
        out->cc_pwr_dot_col = (s->pwr_pct <= 20u) ? 0xFB7185u : 0xA7F3D0u;
        snprintf(out->cc_pwr_lbl, sizeof(out->cc_pwr_lbl), "电量 %u%%", (unsigned)s->pwr_pct);
    }

    if (s->cc_open) {
        if (s->wifi_connected) {
            out->cc_wifi_col = 0x1E293Bu;
            out->cc_wifi_dot_col = 0x38BDF8u;
            copy_str(out->cc_wifi_sub, sizeof(out->cc_wifi_sub),
                     s->wifi_ssid[0] ? s->wifi_ssid : "已连接");
        } else if (s->wifi_enabled) {
            out->cc_wifi_col = 0x1E2633u;
            out->cc_wifi_dot_col = 0xF5B971u;
            copy_str(out->cc_wifi_sub, sizeof(out->cc_wifi_sub),
                     s->wifi_scanning ? "扫描中 · 长按列表" : "已开启 · 长按列表");
        } else {
            out->cc_wifi_col = 0x171421u;
            out->cc_wifi_dot_col = 0x6E6582u;
            copy_str(out->cc_wifi_sub, sizeof(out->cc_wifi_sub), "已关闭 · 长按列表");
        }

        if (s->bt_connected) {
            out->cc_bt_col = 0x1E293Bu;
            out->cc_bt_dot_col = 0x38BDF8u;
            copy_str(out->cc_bt_sub, sizeof(out->cc_bt_sub),
                     s->bt_peer[0] ? s->bt_peer : "已连接");
        } else if (s->bt_enabled) {
            out->cc_bt_col = 0x1B2538u;
            out->cc_bt_dot_col = 0x60A5FAu;
            copy_str(out->cc_bt_sub, sizeof(out->cc_bt_sub),
                     s->bt_scanning ? "扫描中 · 长按列表" : "已开启 · 长按列表");
        } else {
            out->cc_bt_col = 0x171421u;
            out->cc_bt_dot_col = 0x6E6582u;
            copy_str(out->cc_bt_sub, sizeof(out->cc_bt_sub), "已关闭 · 长按列表");
        }

        if (s->led_enabled) {
            out->cc_led_col = 0x262033u;
            out->cc_led_dot_col = 0xF5B971u;
            copy_str(out->cc_led_sub, sizeof(out->cc_led_sub), "已开启");
        } else {
            out->cc_led_col = 0x171421u;
            out->cc_led_dot_col = 0x6E6582u;
            copy_str(out->cc_led_sub, sizeof(out->cc_led_sub), "已关闭");
        }

        if (s->cc_rot_locked) {
            out->cc_rot_col = 0x262033u;
            out->cc_rot_dot_col = 0x34D399u;
            snprintf(out->cc_rot_sub, sizeof(out->cc_rot_sub), "已锁定 %u°",
                     (unsigned)s->cc_rot_angle);
        } else {
            out->cc_rot_col = 0x171421u;
            out->cc_rot_dot_col = 0x6E6582u;
            copy_str(out->cc_rot_sub, sizeof(out->cc_rot_sub), "自动旋转");
        }

        if (s->haptic_enabled) {
            out->cc_haptic_col = 0x262033u;
            out->cc_haptic_dot_col = 0xF5B971u;
            copy_str(out->cc_haptic_sub, sizeof(out->cc_haptic_sub), "已开启");
        } else {
            out->cc_haptic_col = 0x171421u;
            out->cc_haptic_dot_col = 0x6E6582u;
            copy_str(out->cc_haptic_sub, sizeof(out->cc_haptic_sub), "已关闭");
        }

        out->cc_auto_bright_col = s->auto_brightness ? 0x262033u : 0x171421u;
        out->cc_auto_bright_dot_col = s->auto_brightness ? 0xF5B971u : 0x6E6582u;
        if (s->auto_brightness && s->light_ready) {
            snprintf(out->cc_auto_bright, sizeof(out->cc_auto_bright), "环境光 %u%%",
                     (unsigned)s->light_level);
        } else {
            copy_str(out->cc_auto_bright, sizeof(out->cc_auto_bright),
                     s->auto_brightness ? "已开启" : "已关闭");
        }
        if (!s->mic_ready) {
            out->cc_mic_col = 0x171421u;
            out->cc_mic_dot_col = 0x6E6582u;
            copy_str(out->cc_mic_sub, sizeof(out->cc_mic_sub), "未就绪");
        } else if (!s->mic_enabled) {
            out->cc_mic_col = 0x171421u;
            out->cc_mic_dot_col = 0x6E6582u;
            copy_str(out->cc_mic_sub, sizeof(out->cc_mic_sub), "已关闭");
        } else if (s->mic_speaking) {
            out->cc_mic_col = 0x331B26u;
            out->cc_mic_dot_col = 0xFB7185u;
            copy_str(out->cc_mic_sub, sizeof(out->cc_mic_sub), "录音中");
        } else {
            out->cc_mic_col = 0x262033u;
            out->cc_mic_dot_col = 0x34D399u;
            if (s->mic_pending > 0) {
                snprintf(out->cc_mic_sub, sizeof(out->cc_mic_sub), "待传 %u",
                         (unsigned)s->mic_pending);
            } else {
                copy_str(out->cc_mic_sub, sizeof(out->cc_mic_sub), "监听中");
            }
        }
        out->cc_scroll_y = (int16_t)(clamp16(s->cc_scroll_y, CC_SCROLL_MIN_Y, 0) & ~3);

        out->cc_bright_val = clamp16(s->cc_brightness, 10, 100);
        out->cc_vol_val = clamp16(s->cc_volume, 0, 100);
        snprintf(out->cc_bright_lbl, sizeof(out->cc_bright_lbl), "%u%%",
                 (unsigned)out->cc_bright_val);
        if (out->cc_vol_val == 0) {
            copy_str(out->cc_vol_lbl, sizeof(out->cc_vol_lbl), "静音");
        } else {
            snprintf(out->cc_vol_lbl, sizeof(out->cc_vol_lbl), "%u%%",
                     (unsigned)out->cc_vol_val);
        }

        if (s->cc_sub != DOCK_CC_SUB_NONE) {
            const bool is_wifi = (s->cc_sub == DOCK_CC_SUB_WIFI);
            copy_str(out->cc_sub_title, sizeof(out->cc_sub_title),
                     is_wifi ? "WiFi 网络" : "蓝牙设备");
            copy_str(out->cc_sub_status, sizeof(out->cc_sub_status),
                     is_wifi ? s->wifi_status : s->bt_status);
            const bool en = is_wifi ? s->wifi_enabled : s->bt_enabled;
            out->cc_sub_toggle_col = en ? 0x262033u : 0x171421u;
            copy_str(out->cc_sub_toggle_txt, sizeof(out->cc_sub_toggle_txt),
                     is_wifi ? (en ? "关闭 WiFi" : "开启 WiFi")
                             : (en ? "关闭蓝牙" : "开启蓝牙"));

            const dock_cc_list_item_t *src_items = is_wifi ? s->wifi_items : s->bt_items;
            const uint8_t cnt = is_wifi ? s->wifi_count : s->bt_count;
            for (int i = 0; i < DOCK_CC_MAX_ITEMS; ++i) {
                if (i < (int)cnt && src_items[i].valid) {
                    out->vis_mask |= (VIS_CC_ITEM_0 << i);
                    out->cc_item_col[i] = src_items[i].connected ? 0x1E293Bu : 0x171421u;
                    copy_str(out->cc_item_name[i], sizeof(out->cc_item_name[i]), src_items[i].name);
                    copy_str(out->cc_item_meta[i], sizeof(out->cc_item_meta[i]), src_items[i].meta);
                }
            }
        }
    }

    if (s->low_bat_active) {
        snprintf(out->low_bat_pct, sizeof(out->low_bat_pct), "当前电量 %u%%",
                 (unsigned)s->low_bat_pct);
        if (s->low_bat_sec > 0) {
            snprintf(out->low_bat_cd, sizeof(out->low_bat_cd), "%u 秒后自动关机",
                     (unsigned)s->low_bat_sec);
        } else {
            snprintf(out->low_bat_cd, sizeof(out->low_bat_cd), "即将关机");
        }
        out->low_bat_bar_val = clamp16((int32_t)s->low_bat_bar, 0, 100);
    }

    if (s->wifi_pwd_open) {
        copy_str(out->wifi_pwd_ssid, sizeof(out->wifi_pwd_ssid), s->wifi_pwd_ssid);
        if (s->wifi_pwd_len == 0) {
            copy_str(out->wifi_pwd_val, sizeof(out->wifi_pwd_val), "请输入密码");
        } else {
            const size_t show_max = 20u;
            const size_t start = (s->wifi_pwd_len > show_max) ? (s->wifi_pwd_len - show_max) : 0u;
            snprintf(out->wifi_pwd_val, sizeof(out->wifi_pwd_val), "%s_", &s->wifi_pwd_buf[start]);
        }
        static const char *const mode_names[3] = {"ABC / 123", "123 / 符号", "abc 小写"};
        copy_str(out->wifi_pwd_mode_txt, sizeof(out->wifi_pwd_mode_txt),
                 mode_names[s->wifi_pwd_mode % 3u]);
    }
}

static void set_vis(struct app_dock_ui *s, gsp_component_key_t key, bool vis)
{
    note_err(s, esp_gsp_component_set_visible(s->ui, key, vis));
}

static void set_col(struct app_dock_ui *s, gsp_component_key_t key, uint32_t rgb888)
{
    note_err(s, esp_gsp_component_set_color_rgb888(s->ui, key, rgb888));
}

static void apply_render(struct app_dock_ui *s, const dock_render_t *n)
{
    const dock_render_t *p = &s->applied;
    const bool first = !s->applied_valid;
    const uint32_t diff = first ? 0xFFFFFFFFu : (p->vis_mask ^ n->vis_mask);

    if (first || (diff & VIS_PAGE_PET)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_PAGE_PET, (n->vis_mask & VIS_PAGE_PET) != 0);
    }
    if (first || (diff & VIS_PAGE_FOCUS)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_PAGE_FOCUS, (n->vis_mask & VIS_PAGE_FOCUS) != 0);
    }
    if (first || (diff & VIS_PAGE_MUYU)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_PAGE_MUYU, (n->vis_mask & VIS_PAGE_MUYU) != 0);
    }
    if (first || (diff & VIS_PAGE_PC)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_PAGE_PC, (n->vis_mask & VIS_PAGE_PC) != 0);
    }
    if (first || (diff & VIS_PAGE_ASK)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_PAGE_ASK, (n->vis_mask & VIS_PAGE_ASK) != 0);
    }
    if (first || (diff & VIS_APPROVAL)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_APPROVAL_MODAL, (n->vis_mask & VIS_APPROVAL) != 0);
    }
    if (first || (diff & VIS_PET_FULLSCREEN)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_PET_FULL_OVERLAY, (n->vis_mask & VIS_PET_FULLSCREEN) != 0);
    }
    if (first || (diff & VIS_LOW_BAT)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_LOW_BAT_MODAL, (n->vis_mask & VIS_LOW_BAT) != 0);
    }
    if (first || (diff & VIS_CC_MAIN)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_CC_OVERLAY, (n->vis_mask & VIS_CC_MAIN) != 0);
    }
    if (first || (diff & VIS_CC_SUB)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_CC_SUB_OVERLAY, (n->vis_mask & VIS_CC_SUB) != 0);
    }
    if (first || (diff & VIS_WIFI_PWD)) {
        set_vis(s, GSP_DOCK_OBJ_KEY_WIFI_PWD_OVERLAY, (n->vis_mask & VIS_WIFI_PWD) != 0);
    }

    if (n->vis_mask & VIS_PAGE_PET) {
        const bool pfirst = !s->page_applied[DOCK_PAGE_PET] || ((diff & VIS_PAGE_PET) != 0);
        static const gsp_component_key_t slot_btn_keys[DOCK_MAX_AGENTS] = {
            GSP_DOCK_OBJ_KEY_SLOT_BTN_0,
            GSP_DOCK_OBJ_KEY_SLOT_BTN_1,
            GSP_DOCK_OBJ_KEY_SLOT_BTN_2,
        };
        static const gsp_component_key_t slot_dot_keys[DOCK_MAX_AGENTS] = {
            GSP_DOCK_OBJ_KEY_SLOT_DOT_0,
            GSP_DOCK_OBJ_KEY_SLOT_DOT_1,
            GSP_DOCK_OBJ_KEY_SLOT_DOT_2,
        };
        typedef esp_gsp_err_t (*slot_txt_fn_t)(esp_gsp_handle_t, const char *);
        static const slot_txt_fn_t slot_txt_fns[DOCK_MAX_AGENTS] = {
            gsp_dock_slot_lbl_0_set_text,
            gsp_dock_slot_lbl_1_set_text,
            gsp_dock_slot_lbl_2_set_text,
        };
        for (int i = 0; i < DOCK_MAX_AGENTS; ++i) {
            if (pfirst || p->slot_btn_col[i] != n->slot_btn_col[i]) {
                set_col(s, slot_btn_keys[i], n->slot_btn_col[i]);
            }
            if (pfirst || p->slot_dot_col[i] != n->slot_dot_col[i]) {
                set_col(s, slot_dot_keys[i], n->slot_dot_col[i]);
            }
            if (pfirst || strcmp(p->slot_lbl[i], n->slot_lbl[i]) != 0) {
                note_err(s, slot_txt_fns[i](s->ui, n->slot_lbl[i]));
            }
        }
        if (pfirst || p->pill_col != n->pill_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_STATE_PILL, n->pill_col);
        }
        if (pfirst || strcmp(p->state_lbl, n->state_lbl) != 0) {
            note_err(s, gsp_dock_state_lbl_set_text(s->ui, n->state_lbl));
        }
        if (pfirst || strcmp(p->mode_lbl, n->mode_lbl) != 0) {
            note_err(s, gsp_dock_mode_lbl_set_text(s->ui, n->mode_lbl));
        }
        if (pfirst || strcmp(p->bubble_lbl, n->bubble_lbl) != 0) {
            note_err(s, gsp_dock_bubble_lbl_set_text(s->ui, n->bubble_lbl));
        }
        if (pfirst || (diff & VIS_QUOTA_DUAL)) {
            set_vis(s, GSP_DOCK_OBJ_KEY_QUOTA_DUAL_BOX, (n->vis_mask & VIS_QUOTA_DUAL) != 0);
        }
        if (pfirst || (diff & VIS_QUOTA_SINGLE)) {
            set_vis(s, GSP_DOCK_OBJ_KEY_QUOTA_SINGLE_BOX, (n->vis_mask & VIS_QUOTA_SINGLE) != 0);
        }
        if (n->vis_mask & VIS_QUOTA_DUAL) {
            const bool qfirst = pfirst || ((diff & VIS_QUOTA_DUAL) != 0);
            if (qfirst || p->q1_bar_val != n->q1_bar_val) {
                note_err(s, gsp_dock_q1_bar_set_value(s->ui, n->q1_bar_val));
            }
            if (qfirst || p->q2_bar_val != n->q2_bar_val) {
                note_err(s, gsp_dock_q2_bar_set_value(s->ui, n->q2_bar_val));
            }
            if (qfirst || strcmp(p->q1_val, n->q1_val) != 0) {
                note_err(s, gsp_dock_q1_val_lbl_set_text(s->ui, n->q1_val));
            }
            if (qfirst || strcmp(p->q2_val, n->q2_val) != 0) {
                note_err(s, gsp_dock_q2_val_lbl_set_text(s->ui, n->q2_val));
            }
        }
        if (n->vis_mask & VIS_QUOTA_SINGLE) {
            const bool qfirst = pfirst || ((diff & VIS_QUOTA_SINGLE) != 0);
            if (qfirst || strcmp(p->qs_title, n->qs_title) != 0) {
                note_err(s, gsp_dock_qs_title_lbl_set_text(s->ui, n->qs_title));
            }
            if (qfirst || strcmp(p->qs_val, n->qs_val) != 0) {
                note_err(s, gsp_dock_qs_val_lbl_set_text(s->ui, n->qs_val));
            }
            if (qfirst || strcmp(p->qs_sub, n->qs_sub) != 0) {
                note_err(s, gsp_dock_qs_sub_lbl_set_text(s->ui, n->qs_sub));
            }
        }
        s->page_applied[DOCK_PAGE_PET] = true;
    }

    if (n->vis_mask & VIS_PAGE_FOCUS) {
        const bool pfirst = !s->page_applied[DOCK_PAGE_FOCUS] || ((diff & VIS_PAGE_FOCUS) != 0);
        if (pfirst || p->pomo_arc_val != n->pomo_arc_val) {
            note_err(s, gsp_dock_pomo_arc_set_value(s->ui, n->pomo_arc_val));
        }
        if (pfirst || strcmp(p->pomo_phase, n->pomo_phase) != 0) {
            note_err(s, gsp_dock_pomo_phase_lbl_set_text(s->ui, n->pomo_phase));
        }
        if (pfirst || strcmp(p->pomo_time, n->pomo_time) != 0) {
            note_err(s, gsp_dock_pomo_time_lbl_set_text(s->ui, n->pomo_time));
        }
        if (pfirst || strcmp(p->pomo_done, n->pomo_done) != 0) {
            note_err(s, gsp_dock_pomo_done_lbl_set_text(s->ui, n->pomo_done));
        }
        if (pfirst || strcmp(p->pomo_start, n->pomo_start) != 0) {
            note_err(s, gsp_dock_pomo_start_lbl_set_text(s->ui, n->pomo_start));
        }
        if (pfirst || p->pomo_start_col != n->pomo_start_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_POMO_START_BTN, n->pomo_start_col);
        }
        if (pfirst || strcmp(p->pomo_mode, n->pomo_mode) != 0) {
            note_err(s, gsp_dock_pomo_mode_lbl_set_text(s->ui, n->pomo_mode));
        }
        s->page_applied[DOCK_PAGE_FOCUS] = true;
    }

    if (n->vis_mask & VIS_PAGE_MUYU) {
        const bool pfirst = !s->page_applied[DOCK_PAGE_MUYU] || ((diff & VIS_PAGE_MUYU) != 0);
        if (pfirst || strcmp(p->muyu_count, n->muyu_count) != 0) {
            note_err(s, gsp_dock_muyu_count_lbl_set_text(s->ui, n->muyu_count));
        }
        if (pfirst || strcmp(p->muyu_auto, n->muyu_auto) != 0) {
            note_err(s, gsp_dock_muyu_auto_lbl_set_text(s->ui, n->muyu_auto));
        }
        if (pfirst || p->muyu_auto_col != n->muyu_auto_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_MUYU_AUTO_BTN, n->muyu_auto_col);
        }
        if (pfirst || (diff & VIS_MUYU_PLUS)) {
            set_vis(s, GSP_DOCK_OBJ_KEY_MUYU_PLUS_BOX, (n->vis_mask & VIS_MUYU_PLUS) != 0);
        }
        if (pfirst || p->muyu_plus_y != n->muyu_plus_y) {
            note_err(s, gsp_dock_muyu_plus_box_set_y(s->ui, n->muyu_plus_y));
        }
        if (pfirst || p->muyu_body_y != n->muyu_body_y) {
            note_err(s, gsp_dock_muyu_body_set_y(s->ui, n->muyu_body_y));
        }
        if (pfirst || p->muyu_mallet_x != n->muyu_mallet_x || p->muyu_mallet_y != n->muyu_mallet_y) {
            note_err(s, gsp_dock_muyu_mallet_set_x(s->ui, n->muyu_mallet_x));
            note_err(s, gsp_dock_muyu_mallet_set_y(s->ui, n->muyu_mallet_y));
        }
        s->page_applied[DOCK_PAGE_MUYU] = true;
    }

    if (n->vis_mask & VIS_PAGE_PC) {
        const bool pfirst = !s->page_applied[DOCK_PAGE_PC] || ((diff & VIS_PAGE_PC) != 0);
        if (pfirst || strcmp(p->pc_conn, n->pc_conn) != 0) {
            note_err(s, gsp_dock_pc_conn_lbl_set_text(s->ui, n->pc_conn));
        }
        if (pfirst || strcmp(p->pc_cpu, n->pc_cpu) != 0) {
            note_err(s, gsp_dock_pc_cpu_lbl_set_text(s->ui, n->pc_cpu));
        }
        if (pfirst || strcmp(p->pc_mem, n->pc_mem) != 0) {
            note_err(s, gsp_dock_pc_mem_lbl_set_text(s->ui, n->pc_mem));
        }
        if (pfirst || strcmp(p->pc_bat, n->pc_bat) != 0) {
            note_err(s, gsp_dock_pc_bat_lbl_set_text(s->ui, n->pc_bat));
        }
        if (pfirst || strcmp(p->pc_host, n->pc_host) != 0) {
            note_err(s, gsp_dock_pc_host_lbl_set_text(s->ui, n->pc_host));
        }
        if (pfirst || p->cpu_val != n->cpu_val) {
            note_err(s, gsp_dock_pc_cpu_bar_set_value(s->ui, n->cpu_val));
        }
        if (pfirst || p->mem_val != n->mem_val) {
            note_err(s, gsp_dock_pc_mem_bar_set_value(s->ui, n->mem_val));
        }
        if (pfirst || p->bat_val != n->bat_val) {
            note_err(s, gsp_dock_pc_bat_bar_set_value(s->ui, n->bat_val));
        }
        s->page_applied[DOCK_PAGE_PC] = true;
    }

    if (n->vis_mask & VIS_PAGE_ASK) {
        const bool pfirst = !s->page_applied[DOCK_PAGE_ASK] || ((diff & VIS_PAGE_ASK) != 0);
        if (pfirst || strcmp(p->ask_cat, n->ask_cat) != 0) {
            note_err(s, gsp_dock_ask_cat_lbl_set_text(s->ui, n->ask_cat));
        }
        if (pfirst || strcmp(p->ask_ans, n->ask_ans) != 0) {
            note_err(s, gsp_dock_ask_ans_lbl_set_text(s->ui, n->ask_ans));
        }
        if (pfirst || strcmp(p->ask_note, n->ask_note) != 0) {
            note_err(s, gsp_dock_ask_note_lbl_set_text(s->ui, n->ask_note));
        }
        s->page_applied[DOCK_PAGE_ASK] = true;
    }

    if (n->vis_mask & VIS_APPROVAL) {
        const bool afirst = !s->appr_applied || ((diff & VIS_APPROVAL) != 0);
        if (afirst || strcmp(p->appr_tool, n->appr_tool) != 0) {
            note_err(s, gsp_dock_appr_tool_lbl_set_text(s->ui, n->appr_tool));
        }
        if (afirst || strcmp(p->appr_reason, n->appr_reason) != 0) {
            note_err(s, gsp_dock_appr_reason_lbl_set_text(s->ui, n->appr_reason));
        }
        if (afirst || p->appr_ttl_val != n->appr_ttl_val) {
            note_err(s, gsp_dock_appr_ttl_bar_set_value(s->ui, n->appr_ttl_val));
        }
        s->appr_applied = true;
    }

    if (n->vis_mask & VIS_LOW_BAT) {
        const bool lfirst = !s->low_bat_applied || ((diff & VIS_LOW_BAT) != 0);
        if (lfirst || strcmp(p->low_bat_pct, n->low_bat_pct) != 0) {
            note_err(s, gsp_dock_low_bat_pct_lbl_set_text(s->ui, n->low_bat_pct));
        }
        if (lfirst || strcmp(p->low_bat_cd, n->low_bat_cd) != 0) {
            note_err(s, gsp_dock_low_bat_cd_lbl_set_text(s->ui, n->low_bat_cd));
        }
        if (lfirst || p->low_bat_bar_val != n->low_bat_bar_val) {
            note_err(s, gsp_dock_low_bat_bar_set_value(s->ui, n->low_bat_bar_val));
        }
        s->low_bat_applied = true;
    }

    if (n->vis_mask & VIS_CC_MAIN) {
        const bool cfirst = !s->cc_applied || ((diff & VIS_CC_MAIN) != 0);
        if (cfirst || p->cc_pwr_dot_col != n->cc_pwr_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_PWR_DOT, n->cc_pwr_dot_col);
        }
        if (cfirst || strcmp(p->cc_pwr_lbl, n->cc_pwr_lbl) != 0) {
            note_err(s, gsp_dock_cc_pwr_lbl_set_text(s->ui, n->cc_pwr_lbl));
        }
        if (cfirst || p->cc_wifi_col != n->cc_wifi_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_WIFI_BTN, n->cc_wifi_col);
        }
        if (cfirst || p->cc_wifi_dot_col != n->cc_wifi_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_WIFI_DOT, n->cc_wifi_dot_col);
        }
        if (cfirst || strcmp(p->cc_wifi_sub, n->cc_wifi_sub) != 0) {
            note_err(s, gsp_dock_cc_wifi_sub_set_text(s->ui, n->cc_wifi_sub));
        }
        if (cfirst || p->cc_bt_col != n->cc_bt_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_BT_BTN, n->cc_bt_col);
        }
        if (cfirst || p->cc_bt_dot_col != n->cc_bt_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_BT_DOT, n->cc_bt_dot_col);
        }
        if (cfirst || strcmp(p->cc_bt_sub, n->cc_bt_sub) != 0) {
            note_err(s, gsp_dock_cc_bt_sub_set_text(s->ui, n->cc_bt_sub));
        }
        if (cfirst || p->cc_led_col != n->cc_led_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_LED_BTN, n->cc_led_col);
        }
        if (cfirst || p->cc_led_dot_col != n->cc_led_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_LED_DOT, n->cc_led_dot_col);
        }
        if (cfirst || strcmp(p->cc_led_sub, n->cc_led_sub) != 0) {
            note_err(s, gsp_dock_cc_led_sub_set_text(s->ui, n->cc_led_sub));
        }
        if (cfirst || p->cc_rot_col != n->cc_rot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_ROT_BTN, n->cc_rot_col);
        }
        if (cfirst || p->cc_rot_dot_col != n->cc_rot_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_ROT_DOT, n->cc_rot_dot_col);
        }
        if (cfirst || strcmp(p->cc_rot_sub, n->cc_rot_sub) != 0) {
            note_err(s, gsp_dock_cc_rot_sub_set_text(s->ui, n->cc_rot_sub));
        }
        if (cfirst || p->cc_haptic_col != n->cc_haptic_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_HAPTIC_BTN, n->cc_haptic_col);
        }
        if (cfirst || p->cc_haptic_dot_col != n->cc_haptic_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_HAPTIC_DOT, n->cc_haptic_dot_col);
        }
        if (cfirst || strcmp(p->cc_haptic_sub, n->cc_haptic_sub) != 0) {
            note_err(s, gsp_dock_cc_haptic_sub_set_text(s->ui, n->cc_haptic_sub));
        }
        if (cfirst || p->cc_auto_bright_col != n->cc_auto_bright_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_AUTO_BRIGHT_BTN, n->cc_auto_bright_col);
        }
        if (cfirst || p->cc_auto_bright_dot_col != n->cc_auto_bright_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_AUTO_BRIGHT_DOT, n->cc_auto_bright_dot_col);
        }
        if (cfirst || strcmp(p->cc_auto_bright, n->cc_auto_bright) != 0) {
            note_err(s, gsp_dock_cc_auto_bright_lbl_set_text(s->ui, n->cc_auto_bright));
        }
        if (cfirst || p->cc_mic_col != n->cc_mic_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_MIC_BTN, n->cc_mic_col);
        }
        if (cfirst || p->cc_mic_dot_col != n->cc_mic_dot_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_MIC_DOT, n->cc_mic_dot_col);
        }
        if (cfirst || strcmp(p->cc_mic_sub, n->cc_mic_sub) != 0) {
            note_err(s, gsp_dock_cc_mic_sub_set_text(s->ui, n->cc_mic_sub));
        }
        if (cfirst || p->cc_scroll_y != n->cc_scroll_y) {
            note_err(s, gsp_dock_cc_content_set_y(s->ui, n->cc_scroll_y));
        }
        if (cfirst || strcmp(p->cc_bright_lbl, n->cc_bright_lbl) != 0) {
            note_err(s, gsp_dock_cc_bright_lbl_set_text(s->ui, n->cc_bright_lbl));
        }
        if (cfirst || p->cc_bright_val != n->cc_bright_val) {
            note_err(s, gsp_dock_cc_bright_slider_set_value(s->ui, n->cc_bright_val));
        }
        if (cfirst || strcmp(p->cc_vol_lbl, n->cc_vol_lbl) != 0) {
            note_err(s, gsp_dock_cc_vol_lbl_set_text(s->ui, n->cc_vol_lbl));
        }
        if (cfirst || p->cc_vol_val != n->cc_vol_val) {
            note_err(s, gsp_dock_cc_vol_slider_set_value(s->ui, n->cc_vol_val));
        }
        s->cc_applied = true;
    }

    if (n->vis_mask & VIS_CC_SUB) {
        const bool sfirst = !s->cc_sub_applied || ((diff & VIS_CC_SUB) != 0);
        if (sfirst || strcmp(p->cc_sub_title, n->cc_sub_title) != 0) {
            note_err(s, gsp_dock_cc_sub_title_lbl_set_text(s->ui, n->cc_sub_title));
        }
        if (sfirst || strcmp(p->cc_sub_status, n->cc_sub_status) != 0) {
            note_err(s, gsp_dock_cc_sub_status_lbl_set_text(s->ui, n->cc_sub_status));
        }
        if (sfirst || p->cc_sub_toggle_col != n->cc_sub_toggle_col) {
            set_col(s, GSP_DOCK_OBJ_KEY_CC_SUB_TOGGLE_BTN, n->cc_sub_toggle_col);
        }
        if (sfirst || strcmp(p->cc_sub_toggle_txt, n->cc_sub_toggle_txt) != 0) {
            note_err(s, gsp_dock_cc_sub_toggle_lbl_set_text(s->ui, n->cc_sub_toggle_txt));
        }

        static const gsp_component_key_t item_keys[DOCK_CC_MAX_ITEMS] = {
            GSP_DOCK_OBJ_KEY_CC_ITEM_0,
            GSP_DOCK_OBJ_KEY_CC_ITEM_1,
            GSP_DOCK_OBJ_KEY_CC_ITEM_2,
            GSP_DOCK_OBJ_KEY_CC_ITEM_3,
        };
        typedef esp_gsp_err_t (*item_txt_fn_t)(esp_gsp_handle_t, const char *);
        static const item_txt_fn_t name_fns[DOCK_CC_MAX_ITEMS] = {
            gsp_dock_cc_item_0_name_set_text,
            gsp_dock_cc_item_1_name_set_text,
            gsp_dock_cc_item_2_name_set_text,
            gsp_dock_cc_item_3_name_set_text,
        };
        static const item_txt_fn_t meta_fns[DOCK_CC_MAX_ITEMS] = {
            gsp_dock_cc_item_0_meta_set_text,
            gsp_dock_cc_item_1_meta_set_text,
            gsp_dock_cc_item_2_meta_set_text,
            gsp_dock_cc_item_3_meta_set_text,
        };
        for (int i = 0; i < DOCK_CC_MAX_ITEMS; ++i) {
            const uint32_t vbit = (VIS_CC_ITEM_0 << i);
            const bool vis = (n->vis_mask & vbit) != 0;
            if (sfirst || (diff & vbit)) {
                set_vis(s, item_keys[i], vis);
            }
            if (vis) {
                if (sfirst || (diff & vbit) || p->cc_item_col[i] != n->cc_item_col[i]) {
                    set_col(s, item_keys[i], n->cc_item_col[i]);
                }
                if (sfirst || (diff & vbit) || strcmp(p->cc_item_name[i], n->cc_item_name[i]) != 0) {
                    note_err(s, name_fns[i](s->ui, n->cc_item_name[i]));
                }
                if (sfirst || (diff & vbit) || strcmp(p->cc_item_meta[i], n->cc_item_meta[i]) != 0) {
                    note_err(s, meta_fns[i](s->ui, n->cc_item_meta[i]));
                }
            } else if (sfirst || (diff & vbit)) {
                note_err(s, name_fns[i](s->ui, ""));
                note_err(s, meta_fns[i](s->ui, ""));
            }
        }
        s->cc_sub_applied = true;
    }

    if (n->vis_mask & VIS_WIFI_PWD) {
        const bool wfirst = !s->wifi_pwd_applied || ((diff & VIS_WIFI_PWD) != 0);
        if (wfirst || strcmp(p->wifi_pwd_ssid, n->wifi_pwd_ssid) != 0) {
            note_err(s, gsp_dock_wifi_pwd_ssid_lbl_set_text(s->ui, n->wifi_pwd_ssid));
        }
        if (wfirst || strcmp(p->wifi_pwd_val, n->wifi_pwd_val) != 0) {
            note_err(s, gsp_dock_wifi_pwd_val_lbl_set_text(s->ui, n->wifi_pwd_val));
        }
        if (wfirst || strcmp(p->wifi_pwd_mode_txt, n->wifi_pwd_mode_txt) != 0) {
            note_err(s, gsp_dock_wifi_pwd_mode_lbl_set_text(s->ui, n->wifi_pwd_mode_txt));
        }
        const uint8_t mode = s->wifi_pwd_mode % 3u;
        if (wfirst || s->wifi_pwd_mode_applied != mode) {
            typedef esp_gsp_err_t (*kb_txt_fn_t)(esp_gsp_handle_t, const char *);
            static const kb_txt_fn_t kb_fns[30] = {
                gsp_dock_kb_k0_set_text,  gsp_dock_kb_k1_set_text,  gsp_dock_kb_k2_set_text,
                gsp_dock_kb_k3_set_text,  gsp_dock_kb_k4_set_text,  gsp_dock_kb_k5_set_text,
                gsp_dock_kb_k6_set_text,  gsp_dock_kb_k7_set_text,  gsp_dock_kb_k8_set_text,
                gsp_dock_kb_k9_set_text,  gsp_dock_kb_k10_set_text, gsp_dock_kb_k11_set_text,
                gsp_dock_kb_k12_set_text, gsp_dock_kb_k13_set_text, gsp_dock_kb_k14_set_text,
                gsp_dock_kb_k15_set_text, gsp_dock_kb_k16_set_text, gsp_dock_kb_k17_set_text,
                gsp_dock_kb_k18_set_text, gsp_dock_kb_k19_set_text, gsp_dock_kb_k20_set_text,
                gsp_dock_kb_k21_set_text, gsp_dock_kb_k22_set_text, gsp_dock_kb_k23_set_text,
                gsp_dock_kb_k24_set_text, gsp_dock_kb_k25_set_text, gsp_dock_kb_k26_set_text,
                gsp_dock_kb_k27_set_text, gsp_dock_kb_k28_set_text, gsp_dock_kb_k29_set_text,
            };
            const char *map = k_wifi_kb_maps[mode];
            for (int i = 0; i < 30; ++i) {
                char key_str[2] = {map[i], '\0'};
                note_err(s, kb_fns[i](s->ui, key_str));
            }
            s->wifi_pwd_mode_applied = mode;
        }
        s->wifi_pwd_applied = true;
    }

    s->applied = *n;
    s->applied_valid = true;
}

static uint32_t event_now_ms(const struct app_dock_ui *s)
{
    return s->last_now_ms;
}

static void handle_pet_stage_tap(struct app_dock_ui *s, uint32_t now_ms)
{
    if (s->pet_tap_armed && (now_ms - s->pet_last_tap_ms) <= PET_DOUBLE_TAP_MS) {
        s->pet_tap_armed = false;
        s->happy_until_ms = s->pet_happy_before_tap_ms;
        app_dock_ui_set_pet_fullscreen(s, !s->pet_fullscreen);
        return;
    }
    s->pet_tap_armed = true;
    s->pet_last_tap_ms = now_ms;
    s->pet_happy_before_tap_ms = s->happy_until_ms;
    app_dock_ui_pet(s, now_ms);
}

static void on_gsp_pointer(esp_gsp_handle_t ui, int32_t x, int32_t y, bool pressed, void *ctx)
{
    (void)ui;
    struct app_dock_ui *s = ctx;
    if (!s) {
        return;
    }
    if (s->low_bat_active || s->approval.pending || s->sleeping) {
        s->ptr_down = false;
        s->ptr_swiped = false;
        s->ptr_scrolling = false;
        return;
    }
    const uint32_t now_ms = event_now_ms(s);
    if (pressed) {
        if (!s->ptr_down) {
            s->ptr_down = true;
            s->ptr_swiped = false;
            s->ptr_scrolling = false;
            s->ptr_start_x = x;
            s->ptr_start_y = y;
            s->ptr_last_x = x;
            s->ptr_last_y = y;
            s->ptr_scroll_start_y = s->cc_scroll_y;
        } else {
            s->ptr_last_x = x;
            s->ptr_last_y = y;
            const int32_t dx = x - s->ptr_start_x;
            const int32_t dy = y - s->ptr_start_y;
            const int32_t adx = (dx < 0) ? -dx : dx;
            const int32_t ady = (dy < 0) ? -dy : dy;
            if (s->cc_open && s->cc_sub == DOCK_CC_SUB_NONE) {
                if (s->ptr_start_y >= 420) {
                    if (dy <= -SWIPE_LOCK_DX_PX && ady > adx) {
                        s->ptr_swiped = true;
                        s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
                    }
                } else if (s->ptr_start_y >= 64) {
                    if (!s->ptr_scrolling && ady >= CC_SCROLL_LOCK_DY_PX && ady * 5 > adx * 6) {
                        s->ptr_scrolling = true;
                        s->ptr_swiped = true;
                    }
                    if (s->ptr_scrolling) {
                        s->cc_scroll_y = clamp16((int32_t)s->ptr_scroll_start_y + dy,
                                                 CC_SCROLL_MIN_Y, 0);
                        s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
                    }
                }
            } else {
                const bool horiz_lock = (!s->cc_open || s->cc_sub != DOCK_CC_SUB_NONE) &&
                                        (adx >= SWIPE_LOCK_DX_PX && adx * 2 > ady * 3);
                const bool vert_lock = (ady >= SWIPE_LOCK_DX_PX && ady * 2 > adx * 3);
                if (horiz_lock || vert_lock) {
                    s->ptr_swiped = true;
                    s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
                }
            }
        }
        return;
    }

    if (!s->ptr_down) {
        return;
    }
    s->ptr_down = false;
    const int32_t dx = s->ptr_last_x - s->ptr_start_x;
    const int32_t dy = s->ptr_last_y - s->ptr_start_y;
    const int32_t adx = (dx < 0) ? -dx : dx;
    const int32_t ady = (dy < 0) ? -dy : dy;

    if (s->wifi_pwd_open) {
        if (adx < 24 && ady < 24 &&
            y >= 134 && y <= 362 && x >= 8 && x <= 472) {
            const int32_t rel_y = y - 138;
            const int32_t row = (rel_y < 0) ? 0 : (rel_y / 76);
            const int32_t in_row = (rel_y < 0) ? 0 : (rel_y % 76);
            int32_t col = (x - 12) / 46;
            if (col < 0) {
                col = 0;
            } else if (col > 9) {
                col = 9;
            }
            if (row >= 0 && row < 3 && in_row <= 70) {
                const char ch = k_wifi_kb_maps[s->wifi_pwd_mode % 3u][row * 10 + col];
                if (ch != '\0' && s->wifi_pwd_len < 63u) {
                    s->wifi_pwd_buf[s->wifi_pwd_len++] = ch;
                    s->wifi_pwd_buf[s->wifi_pwd_len] = '\0';
                    trigger_haptic(s, 15);
                }
            }
        }
        s->ptr_scrolling = false;
        s->ptr_swiped = false;
        return;
    }

    if (s->cc_open) {
        if (s->cc_sub == DOCK_CC_SUB_NONE) {
            if (s->ptr_start_y >= 420 && dy <= -48 && ady > adx) {
                s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
                app_dock_ui_set_control_center(s, false, DOCK_CC_SUB_NONE);
            } else if (s->ptr_scrolling) {
                s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
                if (s->ptr_scroll_start_y <= CC_SCROLL_MIN_Y + 4 && dy <= -72 && ady > adx) {
                    app_dock_ui_set_control_center(s, false, DOCK_CC_SUB_NONE);
                }
            } else if (s->ptr_swiped) {
                s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
            }
        } else if (ady >= SWIPE_COMMIT_DX_PX && ady * 2 > adx * 3 && dy < 0) {
            s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
            app_dock_ui_set_control_center(s, false, DOCK_CC_SUB_NONE);
        } else if (adx >= SWIPE_COMMIT_DX_PX && adx * 2 > ady * 3 && dx > 0) {
            s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
            app_dock_ui_set_control_center(s, true, DOCK_CC_SUB_NONE);
        } else if (s->ptr_swiped) {
            s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
        }
    } else if (!s->pet_fullscreen) {
        if (ady >= SWIPE_COMMIT_DX_PX && ady * 2 > adx * 3 && dy > 0) {
            s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
            s->pet_tap_armed = false;
            app_dock_ui_set_control_center(s, true, DOCK_CC_SUB_NONE);
        } else if (adx >= SWIPE_COMMIT_DX_PX && adx * 2 > ady * 3) {
            s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
            s->pet_tap_armed = false;
            if (dx < 0) {
                app_dock_ui_next_page(s);
            } else {
                app_dock_ui_prev_page(s);
            }
        } else if (s->ptr_swiped) {
            s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
        } else if (adx < 16 && ady < 16 && now_ms >= s->swipe_suppress_until_ms &&
                   s->page == DOCK_PAGE_PET && s->ptr_start_y >= 48 && s->ptr_start_y <= 324) {
            handle_pet_stage_tap(s, now_ms);
        }
    } else if (s->ptr_swiped) {
        s->swipe_suppress_until_ms = now_ms + SWIPE_SUPPRESS_CLICK_MS;
    } else if (adx < 16 && ady < 16 && now_ms >= s->swipe_suppress_until_ms) {
        handle_pet_stage_tap(s, now_ms);
    }
    s->ptr_scrolling = false;
    s->ptr_swiped = false;
}

static void on_gsp_event(esp_gsp_handle_t ui, const esp_gsp_event_t *event, void *ctx)
{
    (void)ui;
    struct app_dock_ui *s = ctx;
    if (!s || !event) {
        return;
    }
    const uint32_t now_ms = event_now_ms(s);

    if (s->low_bat_active) {
        return;
    }
    if (s->approval.pending) {
        if (gsp_dock_event_is_appr_allow(event)) {
            app_dock_ui_decide_approval(s, true, now_ms);
        } else if (gsp_dock_event_is_appr_deny(event)) {
            app_dock_ui_decide_approval(s, false, now_ms);
        }
        return;
    }
    if (s->ptr_swiped ||
        (s->swipe_suppress_until_ms != 0 &&
         (int32_t)(s->swipe_suppress_until_ms - now_ms) > 0)) {
        return;
    }

    if (s->wifi_pwd_open) {
        if (gsp_dock_event_is_wifi_pwd_cancel(event)) {
            s->wifi_pwd_open = false;
            trigger_haptic(s, 20);
        } else if (gsp_dock_event_is_wifi_pwd_bksp(event)) {
            if (s->wifi_pwd_len > 0) {
                s->wifi_pwd_buf[--s->wifi_pwd_len] = '\0';
                trigger_haptic(s, 15);
            }
        } else if (gsp_dock_event_is_wifi_pwd_clear(event)) {
            s->wifi_pwd_len = 0;
            s->wifi_pwd_buf[0] = '\0';
            trigger_haptic(s, 20);
        } else if (gsp_dock_event_is_wifi_pwd_mode(event)) {
            s->wifi_pwd_mode = (uint8_t)((s->wifi_pwd_mode + 1u) % 3u);
            trigger_haptic(s, 20);
        } else if (gsp_dock_event_is_wifi_pwd_space(event)) {
            if (s->wifi_pwd_len < 63u) {
                s->wifi_pwd_buf[s->wifi_pwd_len++] = ' ';
                s->wifi_pwd_buf[s->wifi_pwd_len] = '\0';
                trigger_haptic(s, 15);
            }
        } else if (gsp_dock_event_is_wifi_pwd_ok(event)) {
            copy_str(s->pending_wifi_ssid, sizeof(s->pending_wifi_ssid), s->wifi_pwd_ssid);
            copy_str(s->pending_wifi_pass, sizeof(s->pending_wifi_pass), s->wifi_pwd_buf);
            s->pending_wifi_cred_ready = true;
            s->wifi_pwd_open = false;
            push_cc_action(s, DOCK_CC_ACT_WIFI_CONNECT_CRED, 0);
            trigger_haptic(s, 30);
        }
        return;
    }

    if (s->cc_open) {
        if (gsp_dock_event_is_cc_close(event)) {
            app_dock_ui_set_control_center(s, false, DOCK_CC_SUB_NONE);
        } else if (gsp_dock_event_is_cc_wifi_toggle(event)) {
            push_cc_action(s, DOCK_CC_ACT_WIFI_TOGGLE, s->wifi_enabled ? 0 : 1);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_wifi_detail(event)) {
            app_dock_ui_set_control_center(s, true, DOCK_CC_SUB_WIFI);
            push_cc_action(s, DOCK_CC_ACT_WIFI_SCAN, 0);
            trigger_haptic(s, 35);
        } else if (gsp_dock_event_is_cc_bt_toggle(event)) {
            push_cc_action(s, DOCK_CC_ACT_BT_TOGGLE, s->bt_enabled ? 0 : 1);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_bt_detail(event)) {
            app_dock_ui_set_control_center(s, true, DOCK_CC_SUB_BT);
            push_cc_action(s, DOCK_CC_ACT_BT_SCAN, 0);
            trigger_haptic(s, 35);
        } else if (gsp_dock_event_is_led_toggle(event)) {
            app_dock_ui_toggle_led_enabled(s);
        } else if (gsp_dock_event_is_cc_rot_toggle(event)) {
            const bool next_lock = !s->cc_rot_locked;
            s->cc_rot_locked = next_lock;
            push_cc_action(s, DOCK_CC_ACT_ROT_LOCK, next_lock ? 1 : 0);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_haptic_toggle(event)) {
            s->haptic_enabled = !s->haptic_enabled;
            push_cc_action(s, DOCK_CC_ACT_HAPTIC_TOGGLE, s->haptic_enabled ? 1 : 0);
            if (s->haptic_enabled) {
                trigger_haptic(s, 25);
            }
        } else if (gsp_dock_event_is_cc_auto_bright_toggle(event)) {
            s->auto_brightness = !s->auto_brightness;
            push_cc_action(s, DOCK_CC_ACT_AUTO_BRIGHT_TOGGLE, s->auto_brightness ? 1 : 0);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_mic_toggle(event)) {
            s->mic_enabled = !s->mic_enabled;
            push_cc_action(s, DOCK_CC_ACT_MIC_TOGGLE, s->mic_enabled ? 1 : 0);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_bright_val(event)) {
            const uint8_t v = (uint8_t)clamp16((int32_t)event->arg, 10, 100);
            s->cc_brightness = v;
            s->auto_brightness = false;
            push_cc_action(s, DOCK_CC_ACT_BRIGHTNESS, v);
        } else if (gsp_dock_event_is_cc_bright_rel(event)) {
            const uint8_t v = (uint8_t)clamp16((int32_t)event->arg, 10, 100);
            s->cc_brightness = v;
            s->auto_brightness = false;
            push_cc_action(s, DOCK_CC_ACT_BRIGHTNESS_COMMIT, v);
        } else if (gsp_dock_event_is_cc_vol_val(event)) {
            const uint8_t v = (uint8_t)clamp16((int32_t)event->arg, 0, 100);
            s->cc_volume = v;
            push_cc_action(s, DOCK_CC_ACT_VOLUME, v);
        } else if (gsp_dock_event_is_cc_vol_rel(event)) {
            const uint8_t v = (uint8_t)clamp16((int32_t)event->arg, 0, 100);
            s->cc_volume = v;
            push_cc_action(s, DOCK_CC_ACT_VOLUME_COMMIT, v);
        } else if (gsp_dock_event_is_cc_sub_back(event)) {
            app_dock_ui_set_control_center(s, true, DOCK_CC_SUB_NONE);
            trigger_haptic(s, 20);
        } else if (gsp_dock_event_is_cc_sub_scan(event)) {
            push_cc_action(s, (s->cc_sub == DOCK_CC_SUB_WIFI) ? DOCK_CC_ACT_WIFI_SCAN
                                                              : DOCK_CC_ACT_BT_SCAN, 0);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_sub_toggle(event)) {
            if (s->cc_sub == DOCK_CC_SUB_WIFI) {
                push_cc_action(s, DOCK_CC_ACT_WIFI_TOGGLE, s->wifi_enabled ? 0 : 1);
            } else if (s->cc_sub == DOCK_CC_SUB_BT) {
                push_cc_action(s, DOCK_CC_ACT_BT_TOGGLE, s->bt_enabled ? 0 : 1);
            }
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_sub_disc(event)) {
            if (s->cc_sub == DOCK_CC_SUB_WIFI) {
                push_cc_action(s, DOCK_CC_ACT_WIFI_DISCONNECT, 0);
            } else if (s->cc_sub == DOCK_CC_SUB_BT) {
                push_cc_action(s, DOCK_CC_ACT_BT_DISCONNECT, 0);
            }
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_item_0(event)) {
            push_cc_action(s, (s->cc_sub == DOCK_CC_SUB_WIFI) ? DOCK_CC_ACT_WIFI_CONNECT_ITEM
                                                              : DOCK_CC_ACT_BT_CONNECT_ITEM, 0);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_item_1(event)) {
            push_cc_action(s, (s->cc_sub == DOCK_CC_SUB_WIFI) ? DOCK_CC_ACT_WIFI_CONNECT_ITEM
                                                              : DOCK_CC_ACT_BT_CONNECT_ITEM, 1);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_item_2(event)) {
            push_cc_action(s, (s->cc_sub == DOCK_CC_SUB_WIFI) ? DOCK_CC_ACT_WIFI_CONNECT_ITEM
                                                              : DOCK_CC_ACT_BT_CONNECT_ITEM, 2);
            trigger_haptic(s, 25);
        } else if (gsp_dock_event_is_cc_item_3(event)) {
            push_cc_action(s, (s->cc_sub == DOCK_CC_SUB_WIFI) ? DOCK_CC_ACT_WIFI_CONNECT_ITEM
                                                              : DOCK_CC_ACT_BT_CONNECT_ITEM, 3);
            trigger_haptic(s, 25);
        }
        return;
    }

    if (gsp_dock_event_is_slot_0(event)) {
        app_dock_ui_set_active_slot(s, 0);
    } else if (gsp_dock_event_is_slot_1(event)) {
        app_dock_ui_set_active_slot(s, 1);
    } else if (gsp_dock_event_is_slot_2(event)) {
        app_dock_ui_set_active_slot(s, 2);
    } else if (gsp_dock_event_is_pet_bubble_tap(event)) {
        s->pet_tap_armed = false;
        app_dock_ui_pet(s, now_ms);
    } else if (gsp_dock_event_is_led_toggle(event)) {
        app_dock_ui_toggle_led_enabled(s);
    } else if (gsp_dock_event_is_pomo_toggle(event)) {
        app_dock_ui_toggle_pomo(s, now_ms);
    } else if (gsp_dock_event_is_pomo_reset(event)) {
        s->pomo_running = false;
        s->pomo_remain_sec = s->pomo_break ? POMO_BREAK_SEC : POMO_FOCUS_SEC;
        trigger_haptic(s, 30);
    } else if (gsp_dock_event_is_pomo_mode(event)) {
        s->pomo_running = false;
        s->pomo_break = !s->pomo_break;
        s->pomo_remain_sec = s->pomo_break ? POMO_BREAK_SEC : POMO_FOCUS_SEC;
        trigger_haptic(s, 25);
    } else if (gsp_dock_event_is_muyu_tap(event)) {
        app_dock_ui_tap_muyu(s, now_ms);
    } else if (gsp_dock_event_is_muyu_auto(event)) {
        s->muyu_auto = !s->muyu_auto;
        s->muyu_last_auto_ms = now_ms;
        trigger_haptic(s, 25);
    } else if (gsp_dock_event_is_muyu_reset(event)) {
        s->merit = 0;
        trigger_haptic(s, 30);
    } else if (gsp_dock_event_is_pc_demo(event)) {
        s->pc.cpu_pct = (uint8_t)(18u + (rng_next(s) % 68u));
        s->pc.mem_pct = (uint8_t)(42u + (rng_next(s) % 44u));
        s->pc.bat_pct = (uint8_t)(55u + (rng_next(s) % 44u));
        s->pc.charging = (rng_next(s) & 1u) != 0;
        trigger_haptic(s, 25);
    } else if (gsp_dock_event_is_ask_draw(event)) {
        app_dock_ui_draw_answer(s, now_ms);
    }
}

esp_gsp_err_t app_dock_ui_create(esp_gsp_handle_t ui, app_dock_ui_handle_t *out_handle)
{
    if (!out_handle || !ui) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_handle = NULL;
    struct app_dock_ui *s = calloc(1, sizeof(*s));
    if (!s) {
        return ESP_GSP_ERR_NO_MEM;
    }
    s->ui = ui;
    s->page = DOCK_PAGE_PET;
    s->active_slot = 0;
    s->ask_index = -1;
    s->rng = 0x51A7F31Bu;
    s->pomo_remain_sec = POMO_FOCUS_SEC;
    s->pet_frame_dir = 1;
    s->led_enabled = true;
    s->cc_brightness = 70;
    s->cc_volume = 70;
    s->haptic_enabled = true;
    s->auto_brightness = true;
    copy_str(s->wifi_status, sizeof(s->wifi_status), "已关闭");
    copy_str(s->bt_status, sizeof(s->bt_status), "已关闭");
    copy_str(s->wb_title, sizeof(s->wb_title), "WorkBuddy 积分");
    copy_str(s->wb_val, sizeof(s->wb_val), "--");
    copy_str(s->wb_sub, sizeof(s->wb_sub), "等待同步");
    atomic_init(&s->pet_decode_busy, false);

    copy_str(s->slots[0].name, sizeof(s->slots[0].name), "AGY");
    copy_str(s->slots[0].bubble, sizeof(s->slots[0].bubble), "准备就绪，在桌旁陪你。");
    s->slots[0].active = true;
    s->slots[0].state = DOCK_AGENT_IDLE;

    copy_str(s->slots[1].name, sizeof(s->slots[1].name), "WorkBuddy");
    copy_str(s->slots[1].bubble, sizeof(s->slots[1].bubble), "等待工作指令或桥接推送…");
    s->slots[1].active = true;
    s->slots[1].state = DOCK_AGENT_IDLE;

    copy_str(s->slots[2].name, sizeof(s->slots[2].name), "AGENT 3");
    copy_str(s->slots[2].bubble, sizeof(s->slots[2].bubble), "休息小憩中…");
    s->slots[2].active = false;
    s->slots[2].state = DOCK_AGENT_SLEEP;

    s->pc.cpu_pct = 24;
    s->pc.mem_pct = 58;
    s->pc.bat_pct = 86;
    s->pc.charging = true;
    copy_str(s->pc.clock_str, sizeof(s->pc.clock_str), "--:--");
    copy_str(s->pc.host, sizeof(s->pc.host), "等待桥接");

    const esp_gsp_err_t ev_err = esp_gsp_on_event(ui, on_gsp_event, s);
    if (ev_err != ESP_GSP_OK) {
        free(s);
        return ev_err;
    }
    const esp_gsp_err_t ptr_err = esp_gsp_set_pointer_observer(ui, on_gsp_pointer, s);
    if (ptr_err != ESP_GSP_OK) {
        (void)esp_gsp_on_event(ui, NULL, NULL);
        free(s);
        return ptr_err;
    }

    (void)app_dock_ui_tick(s, 0);
    if (s->last_error != ESP_GSP_OK) {
        const esp_gsp_err_t err = s->last_error;
        (void)esp_gsp_set_pointer_observer(ui, NULL, NULL);
        (void)esp_gsp_on_event(ui, NULL, NULL);
        free(s);
        return err;
    }

    *out_handle = s;
    return ESP_GSP_OK;
}

esp_gsp_err_t app_dock_ui_destroy(app_dock_ui_handle_t *handle)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    struct app_dock_ui *s = *handle;
    if (!s) {
        return ESP_GSP_OK;
    }
    (void)esp_gsp_set_pointer_observer(s->ui, NULL, NULL);
    const esp_gsp_err_t err = esp_gsp_on_event(s->ui, NULL, NULL);
    free(s);
    *handle = NULL;
    return err;
}

esp_gsp_err_t app_dock_ui_tick(app_dock_ui_handle_t handle, uint32_t now_ms)
{
    if (!handle) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    handle->last_now_ms = now_ms;
    step_timers(handle, now_ms);
    sync_led_feedback(handle, now_ms);
    if (!handle->sleeping) {
        dock_render_t next;
        compute_render(handle, now_ms, &next);
        apply_render(handle, &next);
        step_pet_video(handle, now_ms);
        handle->frames++;
    }
    return handle->last_error;
}

esp_gsp_err_t app_dock_ui_get_snapshot(app_dock_ui_handle_t handle, app_dock_snapshot_t *out_snapshot)
{
    if (!handle || !out_snapshot) {
        return ESP_GSP_ERR_INVALID_ARG;
    }
    *out_snapshot = (app_dock_snapshot_t){
        .page = handle->page,
        .active_slot = handle->active_slot,
        .active_state = handle->slots[handle->active_slot].state,
        .merit = handle->merit,
        .muyu_auto = handle->muyu_auto,
        .pomo_running = handle->pomo_running,
        .pomo_break = handle->pomo_break,
        .pomo_remain_sec = handle->pomo_remain_sec,
        .pomo_completed = handle->pomo_completed,
        .pc_online = handle->pc.online,
        .demo_mode = handle->demo_mode,
        .approval_pending = handle->approval.pending,
        .last_decision = handle->approval.last_decision,
        .led_r = handle->led_r,
        .led_g = handle->led_g,
        .led_b = handle->led_b,
        .led_mode = handle->led_mode,
        .led_enabled = handle->led_enabled,
        .presence_phase = handle->presence_phase,
        .sleeping = handle->sleeping,
        .pet_fullscreen = handle->pet_fullscreen,
        .pet_frame_idx = handle->pet_frame_idx,
        .cc_open = handle->cc_open,
        .cc_sub = handle->cc_sub,
        .brightness_pct = handle->cc_brightness,
        .volume_pct = handle->cc_volume,
        .rot_locked = handle->cc_rot_locked,
        .wifi_enabled = handle->wifi_enabled,
        .bt_enabled = handle->bt_enabled,
        .haptic_enabled = handle->haptic_enabled,
        .auto_brightness = handle->auto_brightness,
        .mic_enabled = handle->mic_enabled,
        .mic_speaking = handle->mic_speaking,
        .agy_quota_valid = handle->agy_quota_valid,
        .agy_5h_pct = handle->agy_5h_pct,
        .agy_wk_pct = handle->agy_wk_pct,
        .wb_quota_valid = handle->wb_quota_valid,
        .frames = handle->frames,
        .last_error = handle->last_error,
    };
    copy_str(out_snapshot->wb_val, sizeof(out_snapshot->wb_val), handle->wb_val);
    copy_str(out_snapshot->approval_id, sizeof(out_snapshot->approval_id), handle->approval.id);
    copy_str(out_snapshot->last_decided_id, sizeof(out_snapshot->last_decided_id),
             handle->approval.last_decided_id);
    return ESP_GSP_OK;
}

uint16_t app_dock_ui_take_haptic_ms(app_dock_ui_handle_t handle)
{
    if (!handle) {
        return 0;
    }
    const uint16_t ms = handle->pending_haptic_ms;
    handle->pending_haptic_ms = 0;
    return ms;
}

void app_dock_ui_set_page(app_dock_ui_handle_t handle, dock_page_t page)
{
    if (!handle || page >= DOCK_PAGE_COUNT) {
        return;
    }
    if (page != DOCK_PAGE_PET) {
        handle->pet_fullscreen = false;
        handle->pet_tap_armed = false;
    }
    handle->page = page;
    trigger_haptic(handle, 20);
}

void app_dock_ui_next_page(app_dock_ui_handle_t handle)
{
    if (!handle) {
        return;
    }
    app_dock_ui_set_page(handle, (dock_page_t)((handle->page + 1u) % DOCK_PAGE_COUNT));
}

void app_dock_ui_prev_page(app_dock_ui_handle_t handle)
{
    if (!handle) {
        return;
    }
    app_dock_ui_set_page(handle, (dock_page_t)((handle->page + DOCK_PAGE_COUNT - 1u) % DOCK_PAGE_COUNT));
}

void app_dock_ui_set_active_slot(app_dock_ui_handle_t handle, uint8_t slot)
{
    if (!handle || slot >= DOCK_MAX_AGENTS) {
        return;
    }
    handle->active_slot = slot;
    trigger_haptic(handle, 20);
}

void app_dock_ui_cycle_slot(app_dock_ui_handle_t handle)
{
    if (!handle) {
        return;
    }
    app_dock_ui_set_active_slot(handle, (uint8_t)((handle->active_slot + 1u) % DOCK_MAX_AGENTS));
}

void app_dock_ui_set_agent(app_dock_ui_handle_t handle, uint8_t slot,
                           const char *name, dock_agent_state_t state,
                           const char *bubble, bool active, uint32_t now_ms)
{
    if (!handle || slot >= DOCK_MAX_AGENTS) {
        return;
    }
    dock_agent_slot_t *dst = &handle->slots[slot];
    if (name && name[0]) {
        copy_str(dst->name, sizeof(dst->name), name);
    }
    dst->state = state;
    dst->active = active;
    if (bubble && bubble[0]) {
        copy_str(dst->bubble, sizeof(dst->bubble), bubble);
    }
    if (active) {
        handle->active_slot = slot;
    }
    if (state == DOCK_AGENT_WAITING || state == DOCK_AGENT_ERROR) {
        trigger_haptic(handle, 65);
    } else if (state == DOCK_AGENT_DONE) {
        trigger_haptic(handle, 45);
    }
    (void)now_ms;
}

void app_dock_ui_set_quota(app_dock_ui_handle_t handle,
                           bool agy_valid, uint8_t agy_5h_pct, uint8_t agy_wk_pct,
                           bool wb_valid, const char *wb_title,
                           const char *wb_val, const char *wb_sub)
{
    if (!handle) {
        return;
    }
    if (agy_valid) {
        handle->agy_quota_valid = true;
        handle->agy_5h_pct = agy_5h_pct > 100u ? 100u : agy_5h_pct;
        handle->agy_wk_pct = agy_wk_pct > 100u ? 100u : agy_wk_pct;
    }
    if (wb_valid) {
        handle->wb_quota_valid = true;
        if (wb_title && wb_title[0]) {
            copy_str(handle->wb_title, sizeof(handle->wb_title), wb_title);
        }
        if (wb_val && wb_val[0]) {
            copy_str(handle->wb_val, sizeof(handle->wb_val), wb_val);
        }
        if (wb_sub) {
            copy_str(handle->wb_sub, sizeof(handle->wb_sub), wb_sub);
        }
    }
}

void app_dock_ui_set_pc_stats(app_dock_ui_handle_t handle, uint8_t cpu_pct,
                              uint8_t mem_pct, uint8_t bat_pct, bool charging,
                              const char *clock_str, const char *host, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    handle->pc.cpu_pct = cpu_pct > 100u ? 100u : cpu_pct;
    handle->pc.mem_pct = mem_pct > 100u ? 100u : mem_pct;
    handle->pc.bat_pct = bat_pct > 100u ? 100u : bat_pct;
    handle->pc.charging = charging;
    handle->pc.online = true;
    handle->pc.updated_ms = now_ms > 0 ? now_ms : 1u;
    if (clock_str && clock_str[0]) {
        copy_str(handle->pc.clock_str, sizeof(handle->pc.clock_str), clock_str);
    }
    if (host && host[0]) {
        copy_str(handle->pc.host, sizeof(handle->pc.host), host);
    }
}

void app_dock_ui_request_approval(app_dock_ui_handle_t handle, const char *id,
                                  const char *agent, const char *tool,
                                  const char *reason, uint32_t ttl_ms, uint32_t now_ms)
{
    if (!handle || !id || !id[0]) {
        return;
    }
    if (strcmp(handle->approval.last_decided_id, id) == 0) {
        return;
    }
    handle->approval.pending = true;
    copy_str(handle->approval.id, sizeof(handle->approval.id), id);
    copy_str(handle->approval.agent, sizeof(handle->approval.agent),
             (agent && agent[0]) ? agent : handle->slots[handle->active_slot].name);
    copy_str(handle->approval.tool, sizeof(handle->approval.tool),
             (tool && tool[0]) ? tool : "tool");
    copy_str(handle->approval.reason, sizeof(handle->approval.reason),
             (reason && reason[0]) ? reason : "确认执行请求的工具操作？");
    handle->approval.ttl_ms = ttl_ms > 0 ? ttl_ms : DEFAULT_APPROVAL_TTL_MS;
    handle->approval.started_ms = now_ms;
    trigger_haptic(handle, 120);
}

void app_dock_ui_decide_approval(app_dock_ui_handle_t handle, bool allow, uint32_t now_ms)
{
    if (!handle || !handle->approval.pending) {
        return;
    }
    copy_str(handle->approval.last_decided_id, sizeof(handle->approval.last_decided_id),
             handle->approval.id);
    handle->approval.last_decision = allow ? DOCK_DECISION_ALLOW : DOCK_DECISION_DENY;
    handle->approval.pending = false;
    if (allow) {
        handle->happy_until_ms = now_ms + 1400u;
    }
    trigger_haptic(handle, allow ? 45 : 70);
}

void app_dock_ui_pet(app_dock_ui_handle_t handle, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    handle->happy_until_ms = now_ms + HAPPY_BURST_MS;
    trigger_haptic(handle, 55);
}

void app_dock_ui_tap_muyu(app_dock_ui_handle_t handle, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    handle->merit++;
    handle->muyu_hit_ms = now_ms > 0 ? now_ms : 1u;
    trigger_haptic(handle, 35);
}

void app_dock_ui_toggle_pomo(app_dock_ui_handle_t handle, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    handle->pomo_running = !handle->pomo_running;
    handle->pomo_last_sec_ms = now_ms;
    trigger_haptic(handle, 30);
}

void app_dock_ui_draw_answer(app_dock_ui_handle_t handle, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    handle->ask_spinning = true;
    handle->ask_spin_until_ms = now_ms + ASK_SPIN_MS;
    trigger_haptic(handle, 25);
}

void app_dock_ui_set_demo(app_dock_ui_handle_t handle, bool enabled, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    handle->demo_mode = enabled;
    (void)now_ms;
}

void app_dock_ui_set_presence(app_dock_ui_handle_t handle, dock_presence_phase_t phase, uint32_t now_ms)
{
    if (!handle) {
        return;
    }
    const dock_presence_phase_t prev = handle->presence_phase;
    if (phase == prev) {
        return;
    }
    handle->presence_phase = phase;
    if (phase == DOCK_PRESENCE_WELCOME) {
        if (!handle->approval.pending) {
            handle->page = DOCK_PAGE_PET;
        }
        handle->pet_clip = 0xFFu;
        handle->pet_frame_idx = 0;
        handle->pet_last_frame_ms = 0;
        trigger_haptic(handle, 45);
    } else if (phase == DOCK_PRESENCE_LEAVING) {
        if (!handle->approval.pending) {
            handle->page = DOCK_PAGE_PET;
        }
        handle->pet_clip = 0xFFu;
        handle->pet_frame_idx = 0;
        handle->pet_last_frame_ms = 0;
    } else if (phase == DOCK_PRESENCE_NORMAL) {
        if (prev == DOCK_PRESENCE_WELCOME || prev == DOCK_PRESENCE_LEAVING || prev == DOCK_PRESENCE_SLEEPING) {
            handle->pet_clip = 0xFFu;
            handle->pet_last_frame_ms = 0;
        }
    }
    (void)now_ms;
}

void app_dock_ui_set_sleeping(app_dock_ui_handle_t handle, bool sleeping)
{
    if (!handle || handle->sleeping == sleeping) {
        return;
    }
    handle->sleeping = sleeping;
    if (!sleeping) {
        atomic_store_explicit(&handle->pet_decode_busy, false, memory_order_release);
        handle->applied_valid = false;
        memset(handle->page_applied, 0, sizeof(handle->page_applied));
        handle->appr_applied = false;
        handle->low_bat_applied = false;
        handle->cc_applied = false;
        handle->cc_sub_applied = false;
        handle->pet_clip = 0xFFu;
        handle->pet_last_frame_ms = 0;
    }
}

void app_dock_ui_set_pet_fullscreen(app_dock_ui_handle_t handle, bool enabled)
{
    if (!handle) {
        return;
    }
    if (enabled && handle->page != DOCK_PAGE_PET) {
        handle->page = DOCK_PAGE_PET;
    }
    if (handle->pet_fullscreen == enabled) {
        handle->pet_tap_armed = false;
        return;
    }
    handle->pet_fullscreen = enabled;
    handle->pet_tap_armed = false;
    handle->pet_clip = 0xFFu;
    handle->pet_last_frame_ms = 0;
    trigger_haptic(handle, 35);
}

void app_dock_ui_toggle_pet_fullscreen(app_dock_ui_handle_t handle)
{
    if (!handle) {
        return;
    }
    app_dock_ui_set_pet_fullscreen(handle, !handle->pet_fullscreen);
}

void app_dock_ui_set_device_power(app_dock_ui_handle_t handle, bool ready,
                                  uint8_t bat_pct, bool charging, bool full)
{
    if (!handle) {
        return;
    }
    handle->pwr_ready = ready;
    handle->pwr_pct = bat_pct > 100u ? 100u : bat_pct;
    handle->pwr_charging = charging;
    handle->pwr_full = full;
}

void app_dock_ui_set_led_enabled(app_dock_ui_handle_t handle, bool enabled)
{
    if (!handle) {
        return;
    }
    handle->led_enabled = enabled;
}

void app_dock_ui_toggle_led_enabled(app_dock_ui_handle_t handle)
{
    if (!handle) {
        return;
    }
    handle->led_enabled = !handle->led_enabled;
    trigger_haptic(handle, 25);
}

void app_dock_ui_set_low_battery(app_dock_ui_handle_t handle, bool active,
                                 uint8_t bat_pct, uint8_t remain_sec, uint8_t progress_pct)
{
    if (!handle) {
        return;
    }
    handle->low_bat_active = active;
    handle->low_bat_pct = bat_pct > 100u ? 100u : bat_pct;
    handle->low_bat_sec = remain_sec;
    handle->low_bat_bar = progress_pct > 100u ? 100u : progress_pct;
}

void app_dock_ui_set_control_center(app_dock_ui_handle_t handle, bool open, dock_cc_sub_t sub)
{
    if (!handle) {
        return;
    }
    if (!open) {
        handle->cc_open = false;
        handle->cc_sub = DOCK_CC_SUB_NONE;
        handle->wifi_pwd_open = false;
        handle->pet_clip = 0xFFu;
        handle->pet_last_frame_ms = 0;
    } else {
        if (!handle->cc_open) {
            handle->cc_scroll_y = 0;
        }
        if (handle->cc_sub != sub) {
            handle->cc_sub_applied = false;
            handle->wifi_pwd_open = false;
        }
        handle->cc_open = true;
        handle->cc_sub = sub;
        handle->pet_fullscreen = false;
        handle->pet_tap_armed = false;
    }
    trigger_haptic(handle, 20);
}

void app_dock_ui_set_cc_scroll(app_dock_ui_handle_t handle, int16_t scroll_y)
{
    if (!handle) {
        return;
    }
    handle->cc_scroll_y = clamp16(scroll_y, CC_SCROLL_MIN_Y, 0);
}

void app_dock_ui_set_brightness(app_dock_ui_handle_t handle, uint8_t pct)
{
    if (!handle) {
        return;
    }
    handle->cc_brightness = (uint8_t)clamp16(pct, 10, 100);
}

void app_dock_ui_set_auto_brightness(app_dock_ui_handle_t handle, bool enabled,
                                     bool light_ready, uint8_t light_level)
{
    if (!handle) {
        return;
    }
    handle->auto_brightness = enabled;
    handle->light_ready = light_ready;
    handle->light_level = light_level > 100u ? 100u : light_level;
}

void app_dock_ui_set_volume(app_dock_ui_handle_t handle, uint8_t pct)
{
    if (!handle) {
        return;
    }
    handle->cc_volume = (uint8_t)clamp16(pct, 0, 100);
}

void app_dock_ui_set_haptic_enabled(app_dock_ui_handle_t handle, bool enabled)
{
    if (!handle) {
        return;
    }
    handle->haptic_enabled = enabled;
}

void app_dock_ui_set_rotation_lock(app_dock_ui_handle_t handle, bool locked, uint16_t angle_deg)
{
    if (!handle) {
        return;
    }
    handle->cc_rot_locked = locked;
    handle->cc_rot_angle = angle_deg;
}

void app_dock_ui_set_mic_state(app_dock_ui_handle_t handle, bool ready, bool enabled,
                               bool speaking, uint8_t pending)
{
    if (!handle) {
        return;
    }
    handle->mic_ready = ready;
    handle->mic_enabled = enabled;
    handle->mic_speaking = speaking;
    handle->mic_pending = pending;
}

void app_dock_ui_set_wifi_state(app_dock_ui_handle_t handle, bool enabled, bool connected,
                                bool scanning, const char *ssid, const char *status,
                                const dock_cc_list_item_t *items, uint8_t count)
{
    if (!handle) {
        return;
    }
    handle->wifi_enabled = enabled;
    handle->wifi_connected = connected;
    handle->wifi_scanning = scanning;
    copy_str(handle->wifi_ssid, sizeof(handle->wifi_ssid), ssid);
    copy_str(handle->wifi_status, sizeof(handle->wifi_status), status);
    const uint8_t n = count > DOCK_CC_MAX_ITEMS ? DOCK_CC_MAX_ITEMS : count;
    handle->wifi_count = n;
    memset(handle->wifi_items, 0, sizeof(handle->wifi_items));
    if (items && n > 0) {
        memcpy(handle->wifi_items, items, sizeof(dock_cc_list_item_t) * n);
    }
}

void app_dock_ui_set_bt_state(app_dock_ui_handle_t handle, bool enabled, bool connected,
                              bool scanning, const char *peer, const char *status,
                              const dock_cc_list_item_t *items, uint8_t count)
{
    if (!handle) {
        return;
    }
    handle->bt_enabled = enabled;
    handle->bt_connected = connected;
    handle->bt_scanning = scanning;
    copy_str(handle->bt_peer, sizeof(handle->bt_peer), peer);
    copy_str(handle->bt_status, sizeof(handle->bt_status), status);
    const uint8_t n = count > DOCK_CC_MAX_ITEMS ? DOCK_CC_MAX_ITEMS : count;
    handle->bt_count = n;
    memset(handle->bt_items, 0, sizeof(handle->bt_items));
    if (items && n > 0) {
        memcpy(handle->bt_items, items, sizeof(dock_cc_list_item_t) * n);
    }
}

bool app_dock_ui_take_cc_action(app_dock_ui_handle_t handle, dock_cc_action_t *out_action)
{
    if (!handle || !out_action || handle->cc_act_head == handle->cc_act_tail) {
        return false;
    }
    *out_action = handle->cc_acts[handle->cc_act_head];
    handle->cc_act_head = (uint8_t)((handle->cc_act_head + 1u) % CC_ACT_QUEUE_LEN);
    return true;
}

dock_agent_state_t app_dock_state_from_str(const char *str)
{
    if (!str) {
        return DOCK_AGENT_IDLE;
    }
    if (strcmp(str, "thinking") == 0) {
        return DOCK_AGENT_THINKING;
    }
    if (strcmp(str, "working") == 0) {
        return DOCK_AGENT_WORKING;
    }
    if (strcmp(str, "waiting") == 0) {
        return DOCK_AGENT_WAITING;
    }
    if (strcmp(str, "done") == 0) {
        return DOCK_AGENT_DONE;
    }
    if (strcmp(str, "error") == 0) {
        return DOCK_AGENT_ERROR;
    }
    if (strcmp(str, "sleep") == 0) {
        return DOCK_AGENT_SLEEP;
    }
    return DOCK_AGENT_IDLE;
}

const char *app_dock_state_to_str(dock_agent_state_t state)
{
    switch (state) {
    case DOCK_AGENT_THINKING:
        return "THINKING";
    case DOCK_AGENT_WORKING:
        return "WORKING";
    case DOCK_AGENT_WAITING:
        return "WAITING";
    case DOCK_AGENT_DONE:
        return "DONE";
    case DOCK_AGENT_ERROR:
        return "ERROR";
    case DOCK_AGENT_SLEEP:
        return "SLEEP";
    case DOCK_AGENT_IDLE:
    default:
        return "IDLE";
    }
}

const char *app_dock_decision_to_str(dock_decision_t decision)
{
    switch (decision) {
    case DOCK_DECISION_ALLOW:
        return "allow";
    case DOCK_DECISION_DENY:
        return "deny";
    case DOCK_DECISION_EXPIRED:
        return "expired";
    case DOCK_DECISION_NONE:
    default:
        return "none";
    }
}

const char *app_dock_presence_to_str(dock_presence_phase_t phase)
{
    switch (phase) {
    case DOCK_PRESENCE_WELCOME:
        return "welcome";
    case DOCK_PRESENCE_LEAVING:
        return "leaving";
    case DOCK_PRESENCE_SLEEPING:
        return "sleeping";
    case DOCK_PRESENCE_NORMAL:
    default:
        return "normal";
    }
}

void app_dock_ui_open_wifi_pwd(app_dock_ui_handle_t handle, const char *ssid)
{
    if (!handle || !ssid || !ssid[0]) {
        return;
    }
    copy_str(handle->wifi_pwd_ssid, sizeof(handle->wifi_pwd_ssid), ssid);
    handle->wifi_pwd_buf[0] = '\0';
    handle->wifi_pwd_len = 0;
    handle->wifi_pwd_mode = 0;
    handle->wifi_pwd_applied = false;
    handle->wifi_pwd_open = true;
}

bool app_dock_ui_take_wifi_cred(app_dock_ui_handle_t handle,
                                char *ssid_out, size_t ssid_cap,
                                char *pass_out, size_t pass_cap)
{
    if (!handle || !handle->pending_wifi_cred_ready) {
        return false;
    }
    copy_str(ssid_out, ssid_cap, handle->pending_wifi_ssid);
    copy_str(pass_out, pass_cap, handle->pending_wifi_pass);
    memset(handle->pending_wifi_pass, 0, sizeof(handle->pending_wifi_pass));
    handle->pending_wifi_cred_ready = false;
    return ssid_out && ssid_out[0] != '\0';
}
