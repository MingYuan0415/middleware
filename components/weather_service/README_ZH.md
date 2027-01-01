[English](README.md) | **简体中文**

# weather_service

后台天气获取、缓存与不可变快照服务，覆盖位置、当前、逐小时、逐日与预警数据集。

## 对外 API

公共头 `include/weather_service.h`：

- `weather_service_init()` / `deinit()` / `suspend()` / `resume()`：生命周期与待机。
- `weather_service_set_network_ready()` 通知路由就绪状态与代次。首次就绪或代次变化时启动定位会话并使过期工作失效。定位和各数据集请求的单次预算为 12 秒。`network_service` 选择传输路径。手机共享要求 HTTPS 与可信时钟，私有 HTTP 端点仅限 Wi-Fi。
- `weather_service_request_refresh()`：请求一次用户发起的刷新，受本地与上游 Retry-After 限制。待机已暂停 Wi-Fi 且手机路由不可用时，定时刷新到期或手动刷新获准后会请求 Wi-Fi 重连，路由就绪后才发起 HTTP 请求。
- `weather_service_notify_time_changed()`：时间同步后通知 worker 重新评估快照新鲜度。
- `weather_service_get_status()`：小型状态快照。
- `weather_service_set_phone_location()` 持久化或清除手机坐标。
- `weather_service_snapshot_acquire()` / `snapshot_release()`：引用计数获取或释放不可变完整快照。
- `weather_service_display_acquire()` 可同时返回上次位置标记。每次成功获取快照后，
  均需调用 `weather_service_snapshot_release()` 释放引用。
- `weather_service_is_available()`：公开 API 是否可用。
- `weather_service_alert_window()` 按 UTC 秒判断预警阶段。预警在开始时刻生效，
  到期时立即失效。缺少开始时间时使用发布时间。
- `weather_service_alert_summary()` 按数据集顺序返回各条预警的阶段、生效数量、
  首条生效预警的借用指针与下次变化时间（`next_change`，未知时为零）。
  已解除或过期的预警，以及不可用、陈旧或已过期的数据集均不计入生效数量。
- 发布 `WEATHER_SERVICE_MSG` 的 SNAPSHOT 子类型（可合并 UI 通知）。

## 手机位置

`weather_service_set_phone_location()` 将百分之一度精度的 WGS84 坐标提交到 NVS 的
`weather.point`。位置长期有效，断连和重启均保留，相同坐标不重复写入。CLEAR、
解除绑定和恢复出厂时清除。启动时在首次 HTTP 请求前恢复。

定位与四类天气请求使用相同的 `X-MT-Location-Latitude`、`X-MT-Location-Longitude`
和 `X-MT-Location-Provider` 头，来源为 `android`。无坐标时由服务器根据 IP 推断位置。
天气响应的非空地点键与当前会话一致时，可补全缺失的城市、区县和地区名称。手机位置
已有城市名和地点键后，后续天气请求附带 `X-MT-Known-Location-Key`。服务端仅在地点键
完全一致时跳过反查。定位请求、IP 来源请求和缺少城市名的请求均省略此请求头。

切换坐标会取消在途请求，自动刷新在最多五分钟内合并连续变化。手动刷新仍受本地
最小间隔和上游 Retry-After 限制。请求获准后立即使用最新坐标定位，并清除待执行的合并期限。

等待新地点实况期间，界面可向
`weather_service_display_acquire()` 传入非空标记指针。返回的标记为真时，只展示上次
位置的地名和实况并明确标注。预报和预警只使用新地点。手机位置的天气快照只保存在
RAM 中。CLEAR、新实况替换或距 `current.meta.fetched_at` 超过六小时时，服务释放
上次实况的引用并通知界面，离线时也生效。接收时间无效或晚于当前时间时，上次实况
也会过期。调用方已获取的引用在释放前仍然有效。

v3 A/B 磁盘缓存只保存 IP 快照。启动时有手机坐标就跳过读取，首次写入 IP 快照时
按需恢复序号。读取按文件头序号从新到旧逐个校验、解码，失败时尝试另一槽。
缓存不可用时仍可在线刷新。

## 配置与依赖

- Kconfig：`WEATHER_SERVICE_TASK_STACK_SIZE`（默认 8192）、`WEATHER_SERVICE_MAX_RESPONSE_BYTES`（默认 262144）。
- `idf_component.yml`：`idf: ">=5.5"`、`espressif/cjson: "^1.7.19"`。
- CMake：`REQUIRES event_bus`；`PRIV_REQUIRES nv_storage nvs_flash mt_log esp_http_client esp_timer mbedtls espressif__cjson freertos heap`。
- 运行时由 `weather_service_config_t`（server URL、device token、缓存目录、刷新周期、`allow_private_http`）提供。

## 状态与并发

- 单例；worker 任务、生命周期互斥锁、状态互斥锁与事件组。
- 公开调用只在生命周期就绪时准入；销毁先关闭准入并等待在途调用，清理完成前拒绝新调用。`deinit(timeout_ms)` 的同一个总截止时间覆盖生命周期锁获取、状态锁获取、调用方静默和 worker 退出。deinit 超时会保留 cleanup-pending 所有权，下次 deinit 重试最终释放，而不是在存活资源上重新初始化。
- 快照通过 acquire/release 引用计数共享；状态机覆盖未配置、等网、定位、更新、就绪、降级、鉴权错误、限流、挂起与错误。
- 每轮网络周期携带生命周期 epoch 与会话身份；旧周期的响应、解析结果、缓存完成、状态写入或事件会被丢弃，不能提交到已恢复或重新初始化的服务。
- `fetched_at` 记录设备接收时间。本地过期截止时间不依赖网络刷新，断网时仍会生效。
- worker 等待通知或最近的定位、刷新、重试或过期截止时间。读取状态时根据单调时钟的
  截止时间计算 `retry_after_seconds`，倒计时变化本身不发布事件。空闲唤醒和等待合并
  手机坐标期间无需分配快照。

## 测试边界

- `tests/host` 覆盖手机坐标持久化与清除、地名补全、可选地点键、合并期间手动刷新、
  上次实况过期与引用管理、worker 等待时间、空闲时的内存分配、A/B 槽损坏和缓存故障时的在线刷新。
- 宿主覆盖 async HTTPS 轮询与取消、私有 HTTP 模式选择、响应/解析生命周期竞态、离线过期与设备接收时间。取消会中断已连接的活动 client；DNS/TCP/TLS 连接完成前的 IDF 阶段无法取消，由 generation 失效丢弃其结果。
- 宿主不覆盖真实 HTTPS/TLS、DNS、定位与上游 API 行为。
