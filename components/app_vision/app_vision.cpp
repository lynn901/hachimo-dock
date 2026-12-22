// SPDX-License-Identifier: Apache-2.0

#include "app_vision.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <atomic>

#include "driver/gpio.h"
#include "driver/ppa.h"
#include "esp_cache.h"
#include "esp_cam_sensor_types.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_video_device.h"
#include "esp_video_ioctl.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "human_face_detect.hpp"
#include "linux/videodev2.h"
#include "mosaico_module_camera.h"

namespace {

constexpr const char *TAG = "app_vision";
constexpr uint16_t SC101IOT_PID = 0xDA4AU;
constexpr size_t FRAME_ALIGNMENT = 128;
constexpr uint32_t DETECT_PERIOD_AWAKE_MS = 350;
constexpr uint32_t DETECT_PERIOD_SLEEP_MS = 1000;
constexpr uint32_t SUSPEND_POLL_MS = 400;
constexpr uint32_t CAMERA_RETRY_MS = 2000;
constexpr uint32_t FRAME_TIMEOUT_MS = 1200;
constexpr int MAX_FRAME_FAILURES = 25; /* ~12 s before rebuilding the pipeline */
constexpr uint32_t FRAME_RETRY_MS = 20;
constexpr float MIN_FACE_SCORE = 0.55f;
constexpr int TASK_STACK_BYTES = 6 * 1024;

struct Pipeline {
    mosaico_camera_handle_t camera;
    ppa_client_handle_t ppa;
    uint8_t *rgb888;
    size_t rgb888_size;
    uint32_t src_width;
    uint32_t src_height;
    uint32_t dst_width;
    uint32_t dst_height;
    float scale;
};

size_t align_up(size_t value, size_t alignment)
{
    return (value + alignment - 1U) & ~(alignment - 1U);
}

}  // namespace

struct app_vision {
    TaskHandle_t task;
    SemaphoreHandle_t lock;
    std::atomic<bool> stop;
    std::atomic<bool> camera_ready;
    std::atomic<bool> sleep_mode;
    std::atomic<bool> suspended;
    std::atomic<uint16_t> display_rotation_deg;
    app_vision_result_t latest;
    bool has_result;
};

namespace {

/** Release capture resources; safe to call in any partial state. */
void close_capture(Pipeline *pipe)
{
    if (pipe->camera != nullptr) {
        (void)mosaico_camera_stop_stream(pipe->camera);
        (void)mosaico_camera_close(pipe->camera);
        (void)mosaico_camera_del(pipe->camera);
        pipe->camera = nullptr;
    }
    if (pipe->ppa != nullptr) {
        (void)ppa_unregister_client(pipe->ppa);
        pipe->ppa = nullptr;
    }
    heap_caps_free(pipe->rgb888);
    pipe->rgb888 = nullptr;
    pipe->rgb888_size = 0;
    pipe->src_width = 0;
    pipe->src_height = 0;
    pipe->dst_width = 0;
    pipe->dst_height = 0;
    pipe->scale = 1.0f;
}

/** Reset SC101IOT before open() writes format registers so stale state across
 * software reboots does not stall DVP pixel clock output. */
void reset_sc101iot_before_open()
{
    const int fd = open(ESP_VIDEO_DVP_DEVICE_NAME, O_RDWR);
    if (fd < 0) {
        return;
    }

    esp_cam_sensor_id_t sensor_id = {};
    struct v4l2_ext_control get_id_ctrl = {};
    get_id_ctrl.id = ESP_CAM_SENSOR_IOC_G_CHIP_ID;
    get_id_ctrl.size = sizeof(sensor_id);
    get_id_ctrl.p_u8 = reinterpret_cast<uint8_t *>(&sensor_id);

    struct v4l2_ext_controls ctrls = {};
    ctrls.ctrl_class = V4L2_CTRL_CLASS_ESP_CAM_IOCTL;
    ctrls.count = 1;
    ctrls.controls = &get_id_ctrl;

    if (ioctl(fd, VIDIOC_G_EXT_CTRLS, &ctrls) == 0 && sensor_id.pid == SC101IOT_PID) {
        esp_cam_sensor_format_t sensor_fmt = {};
        const bool have_fmt = (ioctl(fd, VIDIOC_G_SENSOR_FMT, &sensor_fmt) == 0);

        /* Pulse left-slot PWDN (GPIO48) and keep XSHUTDOWN/RST (GPIO53) high
         * so SC101IOT exits any latched power-down state across soft reboots. */
        gpio_config_t io_conf = {};
        io_conf.mode = GPIO_MODE_OUTPUT;
        io_conf.pin_bit_mask = (1ULL << GPIO_NUM_48) | (1ULL << GPIO_NUM_53);
        (void)gpio_config(&io_conf);
        (void)gpio_set_level(GPIO_NUM_53, 1);
        (void)gpio_set_level(GPIO_NUM_48, 0);
        vTaskDelay(pdMS_TO_TICKS(30));
        (void)gpio_set_level(GPIO_NUM_48, 1);
        vTaskDelay(pdMS_TO_TICKS(30));

        uint8_t dummy = 0;
        struct v4l2_ext_control reset_ctrl = {};
        reset_ctrl.id = ESP_CAM_SENSOR_IOC_SW_RESET;
        reset_ctrl.size = 0;
        reset_ctrl.p_u8 = &dummy;

        ctrls.controls = &reset_ctrl;
        if (ioctl(fd, VIDIOC_S_EXT_CTRLS, &ctrls) == 0) {
            ESP_LOGI(TAG, "SC101IOT software reset complete");
            vTaskDelay(pdMS_TO_TICKS(20));
            if (have_fmt) {
                if (ioctl(fd, VIDIOC_S_SENSOR_FMT, &sensor_fmt) == 0) {
                    ESP_LOGI(TAG, "SC101IOT format restored: %s",
                             sensor_fmt.name ? sensor_fmt.name : "unknown");
                } else {
                    ESP_LOGW(TAG, "SC101IOT format restore failed: errno=%d", errno);
                }
            }
        } else {
            ESP_LOGW(TAG, "SC101IOT software reset failed: errno=%d", errno);
        }
    }
    close(fd);
}

/** Open camera, PPA client and conversion buffer; false when the module is absent. */
bool open_capture(Pipeline *pipe)
{
    mosaico_camera_config_t config = MOSAICO_CAMERA_DEFAULT_CONFIG();
    config.buffer_count = 1;
    config.width = 0;
    config.height = 0;
    config.frame_timeout_ms = FRAME_TIMEOUT_MS;

    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const size_t psram_largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "opening camera: PSRAM free %u largest %u",
             (unsigned)psram_free, (unsigned)psram_largest);
    if (psram_free < 2u * 1024u * 1024u) {
        ESP_LOGW(TAG, "PSRAM free %u < 2 MB; skipping camera to protect UI",
                 (unsigned)psram_free);
        return false;
    }
    esp_err_t err = mosaico_camera_new(&config, &pipe->camera);
    if (err == ESP_OK) {
        reset_sc101iot_before_open();
        err = mosaico_camera_open(pipe->camera);
    }
    mosaico_camera_info_t info = {};
    if (err == ESP_OK) {
        err = mosaico_camera_get_info(pipe->camera, &info);
    }
    if (err == ESP_OK && info.pixel_format != V4L2_PIX_FMT_UYVY) {
        ESP_LOGE(TAG, "camera format 0x%08" PRIx32 " is not UYVY", info.pixel_format);
        err = ESP_ERR_NOT_SUPPORTED;
    }
    if (err == ESP_OK) {
        pipe->src_width = info.width;
        pipe->src_height = info.height;
        pipe->scale = (info.width >= 640u && info.height >= 480u) ? 0.25f : 1.0f;
        pipe->dst_width = (info.width >= 640u && info.height >= 480u) ? (info.width / 4u) : info.width;
        pipe->dst_height = (info.width >= 640u && info.height >= 480u) ? (info.height / 4u) : info.height;
        pipe->rgb888_size = align_up((size_t)pipe->dst_width * pipe->dst_height * 3U, FRAME_ALIGNMENT);
        pipe->rgb888 = static_cast<uint8_t *>(heap_caps_aligned_calloc(
            FRAME_ALIGNMENT, 1, pipe->rgb888_size,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA | MALLOC_CAP_8BIT));
        err = pipe->rgb888 != nullptr ? ESP_OK : ESP_ERR_NO_MEM;
    }
    if (err == ESP_OK) {
        ppa_client_config_t ppa_config = {};
        ppa_config.oper_type = PPA_OPERATION_SRM;
        ppa_config.max_pending_trans_num = 1;
        err = ppa_register_client(&ppa_config, &pipe->ppa);
    }
    if (err == ESP_OK) {
        err = mosaico_camera_start_stream(pipe->camera);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "camera unavailable (%s); retrying", esp_err_to_name(err));
        close_capture(pipe);
        return false;
    }
    ESP_LOGI(TAG, "camera %ux%u ready (BGR888 buffer %u bytes)", (unsigned)pipe->src_width,
             (unsigned)pipe->src_height, (unsigned)pipe->rgb888_size);
    return true;
}

void resolve_srm_orientation(uint16_t display_angle_deg, bool horiz_alt, const Pipeline &pipe,
                             ppa_srm_rotation_angle_t *out_rot, uint32_t *out_w, uint32_t *out_h)
{
    switch (display_angle_deg) {
    case 180:
        *out_rot = PPA_SRM_ROTATION_ANGLE_270;
        *out_w = pipe.dst_height;
        *out_h = pipe.dst_width;
        break;
    case 90:
    case 270:
        *out_rot = horiz_alt ? PPA_SRM_ROTATION_ANGLE_180 : PPA_SRM_ROTATION_ANGLE_0;
        *out_w = pipe.dst_width;
        *out_h = pipe.dst_height;
        break;
    case 0:
    default:
        *out_rot = PPA_SRM_ROTATION_ANGLE_90;
        *out_w = pipe.dst_height;
        *out_h = pipe.dst_width;
        break;
    }
}

/** Convert one UYVY frame into the BGR888 detector buffer, rotated to match display orientation. */
bool convert_frame(Pipeline *pipe, const mosaico_camera_frame_t &frame, uint16_t display_angle_deg,
                   bool horiz_alt, dl::image::img_t *out)
{
    if (frame.pixel_format != V4L2_PIX_FMT_UYVY || frame.data == nullptr) {
        return false;
    }
    const uint32_t bytes_per_line = frame.bytes_per_line ? frame.bytes_per_line : frame.width * 2U;
    if ((bytes_per_line % 2U) != 0 || bytes_per_line / 2U < frame.width) {
        return false;
    }

    ppa_srm_rotation_angle_t rot = PPA_SRM_ROTATION_ANGLE_90;
    uint32_t out_w = pipe->src_height;
    uint32_t out_h = pipe->src_width;
    resolve_srm_orientation(display_angle_deg, horiz_alt, *pipe, &rot, &out_w, &out_h);

    if ((size_t)out_w * out_h * 3U > pipe->rgb888_size) {
        return false;
    }
    if (esp_cache_msync(const_cast<void *>(frame.data), frame.size,
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE) != ESP_OK) {
        return false;
    }

    ppa_srm_oper_config_t operation = {};
    operation.in.buffer = frame.data;
    operation.in.pic_w = bytes_per_line / 2U;
    operation.in.pic_h = frame.height;
    operation.in.block_w = frame.width;
    operation.in.block_h = frame.height;
    operation.in.srm_cm = PPA_SRM_COLOR_MODE_YUV422_UYVY;
    operation.in.yuv_range = PPA_COLOR_RANGE_LIMIT;
    operation.in.yuv_std = PPA_COLOR_CONV_STD_RGB_YUV_BT601;
    operation.out.buffer = pipe->rgb888;
    operation.out.buffer_size = pipe->rgb888_size;
    operation.out.pic_w = out_w;
    operation.out.pic_h = out_h;
    operation.out.srm_cm = PPA_SRM_COLOR_MODE_RGB888;
    operation.rotation_angle = rot;
    operation.scale_x = pipe->scale;
    operation.scale_y = pipe->scale;
    operation.mode = PPA_TRANS_MODE_BLOCKING;
    if (ppa_do_scale_rotate_mirror(pipe->ppa, &operation) != ESP_OK) {
        return false;
    }
    if (esp_cache_msync(pipe->rgb888, pipe->rgb888_size,
                        ESP_CACHE_MSYNC_FLAG_DIR_M2C | ESP_CACHE_MSYNC_FLAG_INVALIDATE) != ESP_OK) {
        return false;
    }

    *out = {
        .data = pipe->rgb888,
        .width = static_cast<uint16_t>(out_w),
        .height = static_cast<uint16_t>(out_h),
        .pix_type = dl::image::DL_IMAGE_PIX_TYPE_BGR888,
    };
    return true;
}

float normalise(int value, int extent)
{
    if (extent <= 0) {
        return 0.0f;
    }
    const float ratio = static_cast<float>(value) / static_cast<float>(extent);
    return ratio < 0.0f ? 0.0f : (ratio > 1.0f ? 1.0f : ratio);
}

/** Pick the largest confident face and express it in -1..1 display coordinates. */
app_vision_result_t to_result(const std::list<dl::detect::result_t> &faces,
                              const dl::image::img_t &img)
{
    app_vision_result_t result = {};
    const dl::detect::result_t *best = nullptr;
    int best_area = 0;
    int count = 0;
    for (const auto &face : faces) {
        if (face.score < MIN_FACE_SCORE) {
            continue;
        }
        const int w = face.box[2] - face.box[0];
        const int h = face.box[3] - face.box[1];
        if (w <= 0 || h <= 0) {
            continue;
        }
        count++;
        if (w * h > best_area) {
            best_area = w * h;
            best = &face;
        }
    }
    if (best == nullptr) {
        return result;
    }
    const float left = normalise(best->box[0], img.width);
    const float right = normalise(best->box[2], img.width);
    const float top = normalise(best->box[1], img.height);
    const float bottom = normalise(best->box[3], img.height);

    result.has_face = true;
    result.face_count = static_cast<uint8_t>(count > 255 ? 255 : count);
    result.box_l = left;
    result.box_t = top;
    result.box_w = right - left;
    result.box_h = bottom - top;
    result.x = (left + right) * 0.5f * 2.0f - 1.0f;
    result.y = (top + bottom) * 0.5f * 2.0f - 1.0f;
    result.size = result.box_h;
    return result;
}

void vision_task(void *argument)
{
    app_vision *handle = static_cast<app_vision *>(argument);
    Pipeline pipe = {};
    std::atomic<HumanFaceDetect *> detector{nullptr};
    int failures = 0;
    bool horiz_alt = false;
    int horiz_miss_count = 0;

    bool stream_active = false;
    bool pwdn_pulled = false;

    while (!handle->stop.load()) {
        if (handle->suspended.load()) {
            if (pipe.camera != nullptr || stream_active) {
                close_capture(&pipe);
                stream_active = false;
                handle->camera_ready.store(false);
                if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                    handle->latest = {};
                    xSemaphoreGive(handle->lock);
                }
                ESP_LOGI(TAG, "camera closed and suspended for power saving");
            }
            if (!pwdn_pulled) {
                gpio_config_t io_conf = {};
                io_conf.mode = GPIO_MODE_OUTPUT;
                io_conf.pin_bit_mask = (1ULL << GPIO_NUM_48);
                (void)gpio_config(&io_conf);
                (void)gpio_set_level(GPIO_NUM_48, 0);
                pwdn_pulled = true;
            }
            vTaskDelay(pdMS_TO_TICKS(SUSPEND_POLL_MS));
            continue;
        }
        pwdn_pulled = false;

        if (pipe.camera == nullptr) {
            if (!open_capture(&pipe)) {
                handle->camera_ready.store(false);
                vTaskDelay(pdMS_TO_TICKS(CAMERA_RETRY_MS));
                continue;
            }
            if (detector.load() == nullptr) {
                auto *model = new (std::nothrow) HumanFaceDetect(
                    static_cast<HumanFaceDetect::model_type_t>(
                        CONFIG_DEFAULT_HUMAN_FACE_DETECT_MODEL),
                    false);
                detector.store(model);
                if (model == nullptr) {
                    ESP_LOGE(TAG, "face detector allocation failed");
                    close_capture(&pipe);
                    vTaskDelay(pdMS_TO_TICKS(CAMERA_RETRY_MS));
                    continue;
                }
            }
            stream_active = true;
            handle->camera_ready.store(true);
            ESP_LOGI(TAG, "face detection active, PSRAM free %u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }
        if (!stream_active) {
            if (mosaico_camera_start_stream(pipe.camera) != ESP_OK) {
                ESP_LOGW(TAG, "camera stream resume failed; reopening capture");
                close_capture(&pipe);
                handle->camera_ready.store(false);
                vTaskDelay(pdMS_TO_TICKS(CAMERA_RETRY_MS));
                continue;
            }
            stream_active = true;
            failures = 0;
            ESP_LOGI(TAG, "camera stream resumed");
        }

        mosaico_camera_frame_t frame = {};
        if (mosaico_camera_get_frame(pipe.camera, &frame) != ESP_OK) {
            /* Sensors need several hundred milliseconds before the first frame;
             * only rebuild the pipeline after a sustained failure. */
            if (++failures >= MAX_FRAME_FAILURES) {
                ESP_LOGW(TAG, "no frames after %d attempts; reopening capture", failures);
                close_capture(&pipe);
                handle->camera_ready.store(false);
                failures = 0;
            } else {
                vTaskDelay(pdMS_TO_TICKS(FRAME_RETRY_MS));
            }
            continue;
        }
        failures = 0;

        const uint16_t angle = handle->display_rotation_deg.load();
        const bool is_horizontal = (angle == 90 || angle == 270);
        if (angle == 90 && horiz_miss_count == 0 && !horiz_alt) {
            /* Default 90 deg mapping uses 0 deg; 270 uses 180 deg, flipping on misses. */
        }

        dl::image::img_t image = {};
        app_vision_result_t result = {};
        HumanFaceDetect *model = detector.load();
        if (model != nullptr && convert_frame(&pipe, frame, angle, horiz_alt, &image)) {
            result = to_result(model->run(image), image);
        } else {
            handle->camera_ready.store(false);
        }
        (void)mosaico_camera_return_frame(pipe.camera, &frame);

        if (is_horizontal) {
            if (result.has_face) {
                horiz_miss_count = 0;
            } else if (++horiz_miss_count >= 2) {
                horiz_alt = !horiz_alt;
                horiz_miss_count = 0;
            }
        } else {
            horiz_miss_count = 0;
            horiz_alt = (angle == 270);
        }

        if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            handle->latest = result;
            handle->has_result = true;
            xSemaphoreGive(handle->lock);
        }

        static uint32_t logged_at = 0;
        const TickType_t now_ticks = xTaskGetTickCount();
        if (result.has_face && (now_ticks - logged_at) > pdMS_TO_TICKS(1500)) {
            logged_at = now_ticks;
            ESP_LOGI(TAG, "faces=%u rot=%u box=(%.2f,%.2f %.2fx%.2f)",
                     (unsigned)result.face_count, (unsigned)angle,
                     result.box_l, result.box_t, result.box_w, result.box_h);
        }
        const uint32_t period_ms =
            handle->sleep_mode.load() ? DETECT_PERIOD_SLEEP_MS : DETECT_PERIOD_AWAKE_MS;
        vTaskDelay(pdMS_TO_TICKS(period_ms));
    }

    HumanFaceDetect *model = detector.exchange(nullptr);
    delete model;
    close_capture(&pipe);
    handle->camera_ready.store(false);
    vTaskDelete(nullptr);
}

}  // namespace

esp_err_t app_vision_start_ex(bool start_suspended, app_vision_handle_t *out)
{
    if (out == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *out = nullptr;
    auto *handle = new (std::nothrow) app_vision();
    if (handle == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    handle->task = nullptr;
    handle->lock = xSemaphoreCreateMutex();
    handle->stop.store(false);
    handle->camera_ready.store(false);
    handle->sleep_mode.store(false);
    handle->suspended.store(start_suspended);
    handle->display_rotation_deg.store(0);
    handle->latest = {};
    handle->has_result = false;
    if (handle->lock == nullptr) {
        delete handle;
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreateWithCaps(vision_task, "app_vision", TASK_STACK_BYTES, handle, 5,
                            &handle->task, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        vSemaphoreDelete(handle->lock);
        delete handle;
        return ESP_ERR_NO_MEM;
    }
    *out = handle;
    return ESP_OK;
}

esp_err_t app_vision_start(app_vision_handle_t *out)
{
    return app_vision_start_ex(false, out);
}

bool app_vision_peek(app_vision_handle_t handle, app_vision_result_t *out)
{
    if (handle == nullptr || out == nullptr) {
        return false;
    }
    bool ok = false;
    if (xSemaphoreTake(handle->lock, pdMS_TO_TICKS(20)) == pdTRUE) {
        if (handle->has_result) {
            *out = handle->latest;
            ok = true;
        }
        xSemaphoreGive(handle->lock);
    }
    return ok;
}

bool app_vision_camera_ready(app_vision_handle_t handle)
{
    return handle != nullptr && handle->camera_ready.load();
}

bool app_vision_wait_ready(app_vision_handle_t handle, uint32_t timeout_ms)
{
    if (handle == nullptr) {
        return false;
    }
    for (uint32_t waited = 0; waited < timeout_ms; waited += 50) {
        if (handle->camera_ready.load()) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return handle->camera_ready.load();
}

void app_vision_set_rotation(app_vision_handle_t handle, uint16_t display_angle_deg)
{
    if (handle == nullptr) {
        return;
    }
    if (display_angle_deg == 0 || display_angle_deg == 90 ||
        display_angle_deg == 180 || display_angle_deg == 270) {
        handle->display_rotation_deg.store(display_angle_deg);
    }
}

void app_vision_set_sleep_mode(app_vision_handle_t handle, bool sleeping)
{
    if (handle == nullptr) {
        return;
    }
    handle->sleep_mode.store(sleeping);
}

void app_vision_set_suspended(app_vision_handle_t handle, bool suspended)
{
    if (handle == nullptr) {
        return;
    }
    handle->suspended.store(suspended);
}

void app_vision_stop(app_vision_handle_t *handle)
{
    if (handle == nullptr || *handle == nullptr) {
        return;
    }
    app_vision *state = *handle;
    state->stop.store(true);
    if (state->task != nullptr) {
        /* The task deletes itself; give the camera enough time to stop. */
        for (int i = 0; i < 200 && eTaskGetState(state->task) != eDeleted; ++i) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    vSemaphoreDelete(state->lock);
    delete state;
    *handle = nullptr;
}
