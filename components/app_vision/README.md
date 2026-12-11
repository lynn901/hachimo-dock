# app_vision

摄像头到人脸坐标的采集与在场检测管线，仅运行在 ESP-Mosaico 设备端。

## 职责

- 认领左扩展槽的 Camera 子板（`mosaico_module_camera`，OV3640 / SC101IOT），并在开启前对 SC101IOT 执行软/硬件复位保护。
- 使用 ESP32-S31 PPA（SRM）将 UYVY 帧转为 BGR888，并根据当前屏幕旋转角度（`0°/90°/180°/270°`）自适应旋转为正向画面。
- 运行 ESP-DL `HumanFaceDetect`（MSRMNP S8，模型位于 Flash rodata），发布最大人脸归一化结果及人数；唤醒期 ~5.5 Hz，屏幕休眠期降至 ~4 Hz。
- 相机缺失或断流时保持非阻塞重试并报告 `camera_ready = false`，绝不阻塞主启动流程。

## 依赖

- `mosaico_module_camera`：DVP 采集与帧生命周期管理。
- `espressif__human_face_detect`、`espressif__esp-dl`：人脸检测模型与推理引擎。
- `esp_driver_ppa`、`esp_mm`：色彩空间转换、硬件旋转与缓存同步。

## 线程安全与使用契约

- 采集与推理在独立 FreeRTOS 任务（12 KiB 栈）中执行。
- `app_vision_peek()`、`app_vision_camera_ready()`、`app_vision_set_rotation()` 与 `app_vision_set_sleep_mode()` 均可从任意任务线程安全调用。
- `app_vision_start()` 应在显示/GSP 启动前调用（配合 `app_vision_wait_ready()`），确保 DVP 优先获得连续 PSRAM/DMA 资源。
