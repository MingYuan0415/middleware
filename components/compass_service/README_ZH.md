[English](README.md) | **简体中文**

# compass_service

本组件配对磁力计与 IMU 的缓存样本，分别拟合两个磁力计的校准参数，计算经过倾角补偿的磁方位角。

## 公共接口与状态归属

- 调用方通过 `power_service` 启用前台磁力计采样，每个会话持有一份清零的
  `compass_reader_t`。更换校准参数、开始或结束校准时重置读取状态。
- `compass_service_poll()` 同步读取 `power_service` 和 `imu_service` 的缓存，
  用 `esp_timer` 核对时间戳。仅在返回 `COMPASS_READING_READY` 且方位解算状态为
  `COMPASS_OK` 时使用方位角。传感器或时间戳异常时，等待新样本再试。
- `compass_sweep_create()` 在设备的 PSRAM 中申请定长工作区，分配失败返回 `NULL`。
  校准时向轮询接口传入工作区和候选参数，用 `compass_sweep_faces()` 查看采集进度。
  仅在返回 `COMPASS_READING_CALIBRATED` 时取得新参数。调用方负责持久化，
  并用 `compass_sweep_destroy()` 释放工作区。
- 每份读取状态和校准工作区由同一调用方串行访问。轮询在调用方任务中执行，
  服务不持有全局校准或采样状态。

## 验证

在主工程根目录运行 `python3 tools/agent/mt.py test compass-service`，
检查样本时效、校准、干扰识别和方位角计算。整机坐标方向与测量精度需在实机验证。
集成方式见[中间件概览](../../README_ZH.md)。
