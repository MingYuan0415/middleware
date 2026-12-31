[English](README.md) | **简体中文**

# MicroTech Middleware

本仓库提供 MicroTech 固件的通用 ESP-IDF 服务组件。组件以单例服务为主，覆盖日志、事件分发、NVS、时间/RTC alarm、Wi-Fi、天气、电源采样与 IRQ、IMU、音频、板级存储和系统轻睡眠。各组件在 `idf_component.yml` 中声明自己的最低 ESP-IDF 版本；本项目使用 ESP-IDF 6.1.x 构建。

## 组件

| 组件 | 职责与当前状态 | 关键依赖 |
| --- | --- | --- |
| `mt_log` | 按文件 `DBG_LVL`（未定义时用 Kconfig 全局上限 `MT_LOG_DEFAULT_LEVEL`）在编译期封装 ESP-IDF 日志级别 | 无 |
| `event_bus` | 固定容量、线程安全的发布/订阅总线，支持发布者任务和 UI worker 两种分发上下文 | `mt_log`（私有） |
| `nv_storage` | 管理默认 NVS 分区，提供标量 K-V API 和固定池 Blob 注册/校验/默认值回退 | `freertos`、`nvs_flash`、`mt_log`（私有） |
| `app_storage` | 在注入根目录下提供按应用隔离的文件存储：严格名称校验、带 CRC 信封、`fsync`+`rename` 原子替换与临时文件恢复 | `freertos`、`vfs`（私有） |
| `power_service` | 通过板级 ops 表采样电源后端，轮询可选中断，缓存快照并发布状态/IRQ 事件，并提供两路磁传感器、电机和 V1.0 LED 的可选诊断 | `event_bus`；`mt_log`、`esp_timer`（私有） |
| `imu_service` | 周期采样 QMI8658C 适配器，缓存带 sequence 的三轴快照并发布状态/中断事件 | `event_bus`；`mt_log`、`esp_timer`（私有） |
| [`battery_service`](components/battery_service/README_ZH.md) | 执行省电与提醒策略，保存 24 小时趋势及近 7 天的屏幕状态与应用使用时长 | `power_service`，私有依赖包含存储、后台任务、计时、时间和平台服务 |
| [`compass_service`](components/compass_service/README_ZH.md) | 配对 IMU 与磁力计缓存样本，完成六面校准、倾角补偿与双磁力计方位角计算 | `esp_timer`、`heap`、`imu_service`、`power_service`（私有） |
| `audio_service` | 以独占租约管理板载 PCM 和外部播放、音量、静音和 PA 生命周期 | `bsp`；`freertos`、`mt_log`（私有） |
| `camera_service` | 三缓冲预览，P4 为 320x480 RGB565，ESP32-S31 ESP-Mosaico 为 480x480 RGB565 | `bsp`、`freertos`、`heap`、`esp_driver_ppa`（私有） |
| `photo_service` | 照片索引、图像解码与 PNG 保存（P4 存至 SD，ESP32-S31 存至内置 MicroTech 介质的 `DCIM`） | `freertos`、`heap`、`sd_storage_service`、`vfs`、`espressif__libpng`、`espressif__esp_new_jpeg`（私有） |
| `sd_storage_service` | 通过板级适配器管理单个存储卷的生命周期，不绑定 SDSPI/SDMMC 实现。公开阶段/代际快照、容量查询、格式化，并以代际校验的 ACCESS/SESSION/MAINTENANCE 使用权协调消费者 | `freertos`、`mt_log`（私有） |
| `file_service` | 专属 worker 执行异步存储控制与 UTF-8 文件浏览；4 个会话、16 项批次、初始化时 PSRAM 优先有界池、槽引用队列、复制结果、带代次/修订号的删除与维护确认 | `sd_storage_service`；`fatfs`、`freertos`、`heap`、`mt_log`（私有） |
| `timer_service` | 以单调时间维护倒计时、秒表分段和专注阶段，提供线程安全快照和完成回调 | `esp_common`、`freertos` |
| `recorder_service` | 独占录音音频会话和 SD WAV 文件；专属 worker 执行录音、播放、删除和 finalize；扫描持 ACCESS，录音/播放持 SESSION，容量、代次及内容修订均来自 SD owner，UI 只读缓存 | `audio_service`、`sd_storage_service`；`esp_timer`、`mt_log`（私有） |
| `system_pm` | 串行执行外设休眠钩子、ESP32 轻睡眠与唤醒恢复，并管理 CPU 最高频率锁 | `mt_log` 和 ESP-IDF PM/GPIO/硬件支持组件（私有） |
| `time_service` | 维护配置的本地时区（产品默认 `CST-8`）、RTC/日历 alarm 桥接、时钟可信度和系统级异步 SNTP 同步 | `event_bus`、`nv_storage`、网络栈等（私有） |
| `connectivity_manager` | 管理 Wi-Fi 策略、已保存网络、限时自动恢复、手动单目标连接、前台抢占与待机协调。射频按需初始化，空闲与恢复窗口限制未连接时的开启时长 | `event_bus`；`nv_storage`、`wifi_service`（私有） |
| `wifi_service` | 单射频异步执行层；串行处理扫描、连接、断开和射频挂起，不持久化 STA 凭据 | `event_bus`；ESP-IDF Wi-Fi/网络组件（私有） |
| `ble_runtime` | BLE 主机（S31 使用 Bluedroid，S3/P4 使用 NimBLE）、静态 GATT、GAP/ADV、Device Link 1.1 transport、不可变异步身份和 TX/deadline 调度的唯一底层 owner | `bt`、`device_link`；`nvs_flash`、`nv_storage`、`freertos`、`mt_log`（私有）；P4 使用 `esp_hosted`，S31 使用 `bt_headset_service` |
| [`bt_headset_service`](components/bt_headset_service/README_ZH.md) | 管理 S31 耳机搜索与连接记录，通过 A2DP Source 输出音乐并通过 AVRCP Target 接收控制 | `event_bus`、蓝牙、音频、音乐、存储和音频效果库 |
| `device_link_service` | 串行拥有绑定窗口、Numeric Comparison 确认、应用状态和 factory-reset startup gate | `ble_runtime`、`device_link`、`connectivity_manager`、`wifi_service`、`event_bus`、`nv_storage`；`nvs_flash`、`freertos`、`mt_log`（私有） |
| `factory_reset_service` | 持有版本化恢复出厂 journal；marker 持久化后才重启，并在全部 reset domain 与广告前置条件收敛后清除 marker | `nv_storage`；`mt_log`（私有） |
| `onboarding_service` | 通过 `nv_storage` 持久化首次引导状态（PENDING / DEFERRED / COMPLETED） | `nv_storage`、`nvs_flash` |
| [`device_link_network`](components/device_link_network/README_ZH.md) | 在已认证的 Stream 上复用手机 TCP 连接，管理接收窗口和通道请求 | `ble_runtime`、FreeRTOS |
| [`network_http`](components/network_http/README_ZH.md) | 管理 ESP HTTP 客户端和手机出口的设备端 TLS 传输 | `device_link_network`、ESP HTTP 客户端、mbedTLS |
| [`network_service`](components/network_service/README_ZH.md) | 为每次 HTTP 请求选择 Wi-Fi 或已授权的手机共享，跟踪路由代次 | `network_http`、`time_service`、ESP HTTP 客户端 |
| `weather_service` | 从 NVS 恢复手机位置或使用 IP 定位，发布不可变快照，计算预警阶段并对 IP 结果执行 A/B 缓存。 | `event_bus`、NVS、HTTP、cJSON、FreeRTOS、heap |
| `music_service` | 负责 QQ 音乐扫码登录、个人/推荐/收藏歌单、歌曲 URL/歌词/封面获取，以及有界可编辑播放队列与通过 `audio_service` 独占租约播放 MP3/AAC/FLAC 流；发布不可变快照与小体积播放状态 | `event_bus`；HTTP、cJSON、esp_audio_codec、esp_new_jpeg、NVS、audio_service、time_service 与 FreeRTOS（私有） |
| `chore_service` | 单一后台杂活 worker：任意任务可提交一次性或周期 job（固定槽位池、协作式取消、挂起后不追补），用于不便在 GUI worker 或调用上下文执行的短时有界工作；禁止 LVGL 调用与长阻塞 | `mt_log`、`esp_timer`、`freertos`、`heap`（私有） |
| `device_link` | Device Link 1.1 fixed-binary 编解码与单 slot 操作引擎；独立于蓝牙主机 | 无 |

## 目录结构

每个 `components/<name>/` 都是独立 ESP-IDF 组件：`include/` 是公开 API，`src/` 是内部实现，`CMakeLists.txt` 声明构建依赖，`idf_component.yml` 声明最低 IDF 版本。可调服务带有 `Kconfig`；存在独立宿主测试的组件，其入口位于该组件的 `tests/host/`。

## 集成与初始化

在应用顶层 `CMakeLists.txt` 的 `project()` 之前加入组件目录：

```cmake
list(APPEND EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/path/to/middleware/components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
```

消费组件通过 `REQUIRES` 或 `PRIV_REQUIRES` 声明所需服务，例如：

```cmake
idf_component_register(SRCS "app.c" REQUIRES connectivity_manager event_bus)
```

构建依赖不会初始化运行时。应在单线程启动阶段初始化 `mt_log`、`nv_storage` 和 `event_bus`；在服务启动前分别调用 `power_service_register_power_ops()`、`imu_service_register_imu_ops()`、`time_service_register_rtc_ops()` 和 `sd_storage_service_register_mount_ops()`。Audio、SD、IMU、Power、Time、Connectivity 和 System PM 的 init 都接收类型化配置；`audio_service_init()` 直接取得已提交的 `bsp_audio_ops_t`，因此必须在 `bsp_init()` 成功后调用。启动 Wi-Fi 前先准备 ESP-NETIF 和默认事件循环，再调用 `connectivity_manager_init()`；manager 内部长期持有唯一的 `wifi_service` session。生产代码不得自行初始化或控制 `wifi_service`。相同配置重复初始化幂等，活动状态下不同配置返回 `ESP_ERR_INVALID_STATE`。停止发布者并等待已接纳工作完成后，再按逆序反初始化。`event_bus` 是进程生命周期单例；只有所有发布者与 UI dispatcher 停止后，其 deinit 才安全。

## 新增服务 API 与事件

- `imu_service` 的板级表要求 `read`，并可提供 `is_available`、`configure`、`set_enabled` 和 `poll_interrupt`。初始化会把运行时 `sample_rate_hz` 同时用于硬件 ODR 和 worker 周期。公共 API 支持 init/start、stop/deinit、suspend/resume、缓存 `get_snapshot` 和同步 `read`。
- `audio_service_init_config_t` 同时提供 PCM、初始音量、mute 和 PA；`audio_service_get_config()` 返回当前有效 PCM 格式。消费者先 `audio_service_acquire()` 取得 RECORD/PLAYBACK/MAINTENANCE 租约，再用带租约的 read/write；释放只接受当前 token，失配不会停止 DMA。租约跨 suspend 保留，存在租约时 deinit 返回 `ESP_ERR_INVALID_STATE`。服务不发布 event bus 消息。
- `sd_storage_service` 为 `file_service` 管理单个存储卷。Waveshare S3/P4 在 `/sdcard` 挂载可移除 SD 卡，
  Mosaico 在 `/media` 挂载独立的 MicroTech NAND 卷。应用数据分区 `/data` 单独管理。
  存储适配器提供 mount/unmount/is_mounted。普通 `init/start(config)` 从不格式化。
  破坏性恢复只能由显式 `sd_storage_service_recover_and_mount(config, expected_generation)` 发起。
- 介质故障按「确认」处理，而非一次失败即卸载：`sd_storage_service_usage_report_fault()` 先累计计数，只有连续两次上报之间没有任何成功的介质访问（容量查询、内容变更、格式化、重新挂载）才置 `faulted` 并推进代际。单次瞬时超时（抢占、接触不良、时钟变化）因此不会升级成「存储卡未挂载」，用户无需手动重新挂载。
- `power_service` 的板级 ops 要求 `get_info`，并可提供 availability、IRQ 轮询和诊断。提供 IRQ 轮询时，
  `poll_irq` 返回已消费的 latched status。非零状态以 `POWER_SERVICE_MSG_SUB_TYPE_IRQ` 和
  `power_service_irq_event_t` 发布。该边沿事件使用 flags `0`，不会被 `EVENT_BUS_PUBLISH_FLAG_UI_LATEST` 覆盖。
  遥测快照仍按独立周期更新。AXP2101 使用该 IRQ 路径，ESP-Mosaico 使用 BQ27220，没有 AXP IRQ。
  可选诊断覆盖两路磁传感器、电机和 V1.0 LED。详见 [power_service](components/power_service/README_ZH.md)。
- `time_service` 的 RTC 表要求 alarm 功能要么全部不提供，要么完整提供 configure/disable/get_status/clear/poll_interrupt。`time_service_alarm_*` 管理重复 UTC 日历 alarm；worker 以固定 100 ms 周期轮询低有效 RTC_INT，并用 flags `0` 发布 `TIME_SERVICE_MSG_SUB_TYPE_RTC_ALARM` sequence 事件。
- `connectivity_manager` 管理 Wi-Fi 档案与扫描优先的有界连接周期。无线电按需启动。Device Link 通过 `request_save_profile()` 保存网络，CONNECT 单独发起连接。
- `device_link_service` worker 是 ACL、Numeric Comparison 确认、`command_rx`/`server_tx` 投递和清理义务的逻辑 owner。生产队列和 TX completion 通过 task notification 唤醒；worker 按最近绝对 deadline 等待并在每个循环出口 sweep。所有迟到事件以 `{generation, flow_id, token, kind, conn_handle}` 过滤。本地撤销入队不代表完成；worker 在 revoke journal 消失前保持广告暂停并按 100 ms 周期继续推进。
- provisional/orphan/replacement cleanup 由 owner 按 100/200/400/800/1000 ms 退避保留，port 以固定 `4 + 1 overflow` 容量和物理目标合并避免队列满丢失。pending cleanup 拒绝新 ACL；live terminal cleanup 保留 命令写入限制并在 host 串行重试终止操作，广告仅在所有 cleanup 清空后恢复。peer-store 删除采用单次 explicit delete、逐类型 readback 和完整 host-run sticky error，持久化失败不能被同 run 的 RAM absence 冒充成功；deinit 通过双 host barrier 的 fixed-point drain 保留 revoke/cleanup 义务。
- `ble_runtime` 的 TX scheduler 以固定 `queue_depth + 1` credit 覆盖 queued、in-flight 和待投递 completion，每个成功提交只产生一个终态。ADV START/STOP 失败保留 generation-scoped obligation，并按 100/200/400/800/1000 ms 退避；普通窗口取消使用不受 ADV 队列容量影响的通知唤醒。pairing gate 的 requested-open 与 cleanup/rejected/revoke/drain hold 独立，effective open 仅在 hold mask 为空时成立；被拒绝 ACL 在 CONNECT host callback 内先关 gate 再保留终止义务。
- Device Link 1.1 使用 LE Secure Connections Numeric Comparison；绑定替换为本地清 bond 后再配对。`SET_CREDENTIALS` 只持久化不连接。
- `time_service_set_network_ready()` 是非阻塞电平通知。每个首选 Wi-Fi 联网周期只启动一次系统 SNTP，首次成功更新后立即停止；掉线和待机也会停止，唤醒后等待 Wi-Fi 重连取得新 IPv4 再同步。应用的“立即校时”可在在线时另行发起一次请求，页面关闭不取消系统请求。
- `weather_service` 在路由代次或位置变化时发起定位会话。服务端 `location_key` 标识查询范围。切换范围时先刷新实况，再刷新其他数据集。仅 IP 定位快照写入磁盘，保留策略见 [weather_service](components/weather_service/README_ZH.md)。
- `chore_service` 的 job 是短时有界回调：运行在单 worker 上，串行执行；`run` 须主动轮询取消令牌并及时返回，不得调用 LVGL、发起同步 HTTP 或无限等待。`submit` 成功后参数所有权转移给服务，`release` 在完成、取消或关闭后于 worker 上恰好执行一次；`cancel` 是协作式静默等待（返回即保证 `release` 已执行），拒绝 worker 自身调用。周期 job 从完成时刻固定延迟调度，挂起期间到期不追补，唤醒后最多立即补一次。`suspend`/`resume` 遵循仓库 PAUSE/RESUME 握手（超时回滚），整笔事务由独立生命周期锁串行，杜绝相反命令合并与 ack 互擦；停机会用 STOPPED 位唤醒在途挂起/恢复等待者，不会死锁。job 类 API 可在任意任务调用且与 `deinit` 并发安全：进程生命周期的接纳门先原子关闭、排空在途调用，新实例以新 epoch 重开接纳并沿用单调槽位代际，旧句柄永不指向新实例；仅 init 与并发 deinit 要求调用方串行化。休眠协调中该服务最先挂起、最后恢复。
- 运行时调用 `camera_service_init(ops)` 和 `camera_service_deinit()`，BSP 操作表必须在此期间保持有效。
  UI 调用 `camera_service_start()` 和 `camera_service_stop()`，与初始化和反初始化错开执行。
  `camera_service_get_capabilities()` 返回扩展插槽、镜像和补光能力以及轮询间隔。
  服务按采集帧率选择轮询间隔。UYVY 转换支持镜像，补光取决于 BSP 的 `set_light` 操作。
  P4 从 1280x960 RGB565 帧中央裁出 640x960 区域，对每个 2x2 像素块按通道求平均，生成 320x480 预览。
  ESP-Mosaico 从 640x480 UYVY 帧中央裁出 480x480 区域，逆时针旋转 270 度后垂直翻转，按 BT.601 有限范围转换为 RGB565。
  两款产品都使用阻塞式 PPA，行尾有填充或硬件不可用时由 CPU 处理。
  三个 PSRAM 缓冲区分别供 UI 借阅、最新就绪帧和处理输出使用。
  S31 通过 `camera_service_set_mirror` 切换水平镜像。
  `camera_service_request_flash` 让采集线程打开补光灯，跳过两帧并保留补光帧，直到 UI 借阅。此时 `view.flash` 为真。
  关机或重启前，`camera_service_suspend` 停止采集并保留已借出的预览。取消或超时回滚时，`camera_service_resume` 恢复暂停的采集线程。若补光拍摄被中断，采集会话结束，需重新启动，以免回滚时重复点亮补光灯。
  在 LVGL 定时器内，首次以 `camera_preview_t view = {0}` 调用 `camera_service_acquire_preview(session, &view)`。
  后续传回同一个 `view` 交换帧，返回 `ESP_ERR_NOT_FOUND` 时原 `view` 仍然有效。
  用 `camera_service_release_preview(session, &view)` 归还帧。停流失败或仍有借帧时，反初始化会保留会话并返回错误，运行时在释放 BSP 前重试。
- `photo_service_relative_path()` 校验可见图片文件名，生成 `PHOTO_DIRECTORY` 下相对于挂载点的路径。
  照片服务同时只接收一个后台任务。保存时获取 SESSION 租约并复制预览帧，加载时获取 ACCESS 租约。
`photo_service_retain()` 为已完成任务增加一次引用，轮询结果在最后一个引用释放前有效。后台任务在发布结果前释放存储卷租约。
已接收的保存任务在调用方释放后继续执行。编码器逐行将 RGB565 展开为 RGB888。后台任务将无损 PNG
写入独占临时文件，同步并关闭后以空闲文件名发布（如 `DCIM/IMG00001.PNG`），再递增内容修订号。
编号超过 99999 后从头寻找空号。ESP-Mosaico 将 480x480 PNG 写入内置 MicroTech 卷的 `DCIM` 目录。相册仅扫描 `DCIM` 下的第一层可见文件，按修改时间降序排列，
时间相同时按文件名字节序降序排列。加载时校验索引的挂载代次和内容修订号，按文件名直接读取，
适配请求尺寸。`photo_service_load_exact()` 同样校验挂载代次和内容修订号，并在解码像素前检查原图尺寸。
尺寸不符时，任务结果返回 `ESP_ERR_INVALID_SIZE` 和宽高字段可表示的原图尺寸。
保存成功后返回实际文件名及存储版本。
支持 PNG 与基线 JPEG（`.jpg`、`.jpeg`、`.png` 扩展名不区分大小写），文件名最长 255 字节。
解码限制为每个文件 4 MiB、单边 2048 像素、总计 2,097,152 像素。大图等比缩小，小图保持原尺寸。
非隔行、无透明度的 8 位 RGB PNG 在宽高恰好各缩小一半时，采用与相机预览相同的 2x2 RGB565 均值算法。
- `recorder_service` 异步受理录音、播放和删除命令。专属 worker 在同一维护租约下
  完成批量删除，每次删除前核对原始挂载代次和内容修订号。不得把录音或播放主循环提交到 `chore_service`；Chore 仅用于短时、有明确上限的索引、容量和元数据任务。

显示 TE 同步不属于 middleware 服务 API。BSP 通过 `bsp_display_port_t.te` 导出 GPIO13 上升沿、所选 SPI 频率（项目经验默认 40 MHz；80 MHz 为超规格实验）、4 data lines 和当前 16 bpp 物理参数；`layers/app_manager` 仅在 `te.enabled` 为 true 时启用 TE sync，并补充 adapter 默认 13/1 ms、66% 刷新窗口；当前 S3 profile 关闭 TE。

## 配置

Kconfig 只保留静态资源预算：Event Bus 24 个订阅、8 个待处理 UI 批次、320 B payload，NVS blob pool 16，
IMU/Power stack 3072，Time stack 3072，Connectivity stack 8192 和 queue 8，Wi-Fi
stack 4096 和 queue 16，System PM stack 4096，Weather stack 8192 和最大临时响应
256 KiB，Chore stack 4096 和 job 容量 8。采样率、轮询周期、任务优先级、PCM、挂载点、时区和 SNTP server 都由根
`app_product_config_t` 在运行时传入。恢复出厂启动先清 Wi-Fi profile、引导状态、App
Manager 偏好和内置 App 状态，data 挂载后由 `fs_storage_wipe_data()` 清空 `/data`
下全部应用数据文件（天气缓存等；不清外置 SD 卡），再以 gated 模式
清 Device Link 授权、bond/CCCD 和易失状态，并在广告暂停时预取得 slow lease；全局 marker
清除后仅解除广告 pause，再允许平台及网络继续启动。marker 清除前任一持久化、擦除或广告
前置步骤失败均中止本次启动；清除后的物理 START 失败由 ADV owner 有界退避重试。`SYSTEM_PM_DEVELOPMENT_MODE` 是根产品开发 gate，
定义于 `main/Kconfig.projbuild`。修改 Kconfig 后运行
`idf.py reconfigure && idf.py save-defconfig && idf.py build`。

## 并发与资源边界

- `event_bus` API 仅限任务上下文，不支持 ISR。最多 24 个订阅、8 个待处理 UI 批次、每批 payload 最大 320 字节。发布者回调同步执行，UI 回调异步执行；取消订阅不是静默屏障，销毁 `user_data` 前仍需停止发布者并排空 UI 工作。
- `EVENT_BUS_PUBLISH_FLAG_UI_LATEST` 只用于可覆盖的状态快照，不得用于边沿、命令、审计或计数事件。事件 payload 只在回调期间有效。
- `nv_storage` 成功初始化后独占默认 NVS 分区生命周期。键最长 15 字节，Blob 注册池为 16 项；注册数据缓冲和回调必须存活到成功反初始化。Blob 加载会冻结注册表，但回调执行时不持锁。
- Connectivity 公共请求是非阻塞接纳操作，扫描快照最多保存 5 条记录；SSID 上限 32 字节；个人网络密码上限 64 字节（契约边界，1..64 均接受，物理关联失败留作操作结果）。`wifi_service` 公共接口仅保留给 manager 和底层测试。Connectivity、Wi-Fi、天气、时间、电源、IMU、音频、SD、Chore 和系统 PM 的挂起、等待、I/O 或反初始化接口可能阻塞，生命周期调用必须由上层串行化。`chore_service` 的 job 回调本身运行在 worker 上，可在其中调用其他服务 API，但必须短时返回并遵守各服务的上下文限制。
- `system_pm` 接受 1 至 4 个唯一 GPIO 唤醒源，有效电平必须一致。最多一个输入可使用数字 GPIO 唤醒，其余使用 RTC EXT1。唤醒回调应只通知其他 worker；外设准备和恢复钩子运行在 PM worker 中，可以阻塞但必须遵守配置超时。
- Light sleep 停止 APB/SPI 时钟，ESP32-S3 板级 SD 走 SPI 且不持有 PM lock，因此在途的卡传输会超时为 `0x107`，并被存储层判为介质故障而卸载。`recorder_service` 的录音/播放会话持有 SESSION 使用权，宿主 app 的 standby 准入必须在 prepare 之前和最后一次 commit 之前都用 `recorder_service_is_busy()` 拒绝，不能只在 PM tick 的 admission 检查一次。
- `SYSTEM_PM_DEVELOPMENT_MODE=y` 不是让 USB Serial/JTAG 在 light sleep 中继续工作；ESP32-S3 硬件不支持这一点。该模式在 USB 主机连接时跳过 app standby（显示仍可熄灭），并启用 IDF 的自动睡眠连接保护；拔出 USB 后恢复正常 light sleep。
- ESP32-S3 板级的 EXIO3/5/6 经过 TCA9554，只能由 time/power/IMU worker 轮询，不能成为 RTC GPIO 唤醒源。触摸唤醒尚未实现，GPIO21 未注册；实际 wake descriptor 仍只有 GPIO0 低电平。

## 宿主测试

需要 CMake 3.22+、Ninja、C11 编译器和 pthread。按根仓库
`doc/verification.md` 的影响面表选择对应组件的 `tests/host` 套件。以下保留一个
普通 profile 示例；ASan/TSan 只在内存所有权或并发改动时按风险追加。

从本 middleware 子模块根目录运行 NVS 套件：

```sh
cmake -S components/nv_storage/tests/host -B /tmp/mt-nv -G Ninja \
    -DNV_STORAGE_SANITIZER=none
cmake --build /tmp/mt-nv
ctest --test-dir /tmp/mt-nv --output-on-failure
```

需要时运行时间服务的回调代际门和端口排空屏障套件：

```sh
cmake -S components/time_service/tests/host -B /tmp/mt-time -G Ninja \
    -DTIME_SERVICE_SANITIZER=none
cmake --build /tmp/mt-time
ctest --test-dir /tmp/mt-time --output-on-failure
```

时间套件还覆盖 RTC alarm 的非合并发布、清除和重新触发。运行 power IRQ worker 套件：

```sh
cmake -S components/power_service/tests/host -B /tmp/mt-power -G Ninja \
    -DPOWER_SERVICE_SANITIZER=none
cmake --build /tmp/mt-power
ctest --test-dir /tmp/mt-power --output-on-failure
```

运行 system PM 套件（配置校验、初始化回滚、standby 周期、唤醒原因分类、钩子失败、取消恢复、CPU 频率锁引用计数、deinit 重试）：

```sh
cmake -S components/system_pm/tests/host -B /tmp/mt-system-pm -G Ninja \
    -DSYSTEM_PM_SANITIZER=none
cmake --build /tmp/mt-system-pm
ctest --test-dir /tmp/mt-system-pm --output-on-failure
```

运行 chore worker 套件（一次性/延时/周期调度、池满、协作取消、挂起无追补与超时回滚、deinit 释放、自调用拒绝、并发取消）：

```sh
cmake -S components/chore_service/tests/host -B /tmp/mt-chore -G Ninja \
    -DCHORE_SERVICE_SANITIZER=none
cmake --build /tmp/mt-chore
ctest --test-dir /tmp/mt-chore --output-on-failure
```

运行 Device Link 1.1 codec 和 slot 引擎套件：

```sh
cmake -S components/device_link/tests/host -B /tmp/mt-device-link -G Ninja \
    -DDEVICE_LINK_SANITIZER=none
cmake --build /tmp/mt-device-link
ctest --test-dir /tmp/mt-device-link --output-on-failure
```

运行 BLE/Device Link runtime 和 service owner 套件（需要先导出
ESP-IDF v6.1 的 `IDF_PATH`）：

```sh
cmake -S components/ble_runtime/tests/host -B /tmp/mt-ble-runtime -G Ninja \
    -DBLE_RUNTIME_SANITIZER=none
cmake --build /tmp/mt-ble-runtime
ctest --test-dir /tmp/mt-ble-runtime --output-on-failure

cmake -S components/device_link_service/tests/host \
    -B /tmp/mt-device-link-service -G Ninja \
    -DDEVICE_LINK_SERVICE_SANITIZER=none
cmake --build /tmp/mt-device-link-service
ctest --test-dir /tmp/mt-device-link-service --output-on-failure
```

两套 sanitizer 选项均接受 `address` 或 `thread`。`ble_runtime` 套件还执行固定
ESP-IDF v6.1 内部假设检查；失败时必须审查 NimBLE pairing/store/host-event 时序。

运行恢复出厂 journal 的持久化、故障注入和断电恢复套件：

```sh
cmake -S components/factory_reset_service/tests/host \
    -B /tmp/mt-factory-reset -G Ninja \
    -DFACTORY_RESET_SERVICE_SANITIZER=none
cmake --build /tmp/mt-factory-reset
ctest --test-dir /tmp/mt-factory-reset --output-on-failure
```

运行 audio 和 SD 生命周期套件：

```sh
cmake -S components/audio_service/tests/host -B /tmp/mt-audio -G Ninja
cmake --build /tmp/mt-audio
ctest --test-dir /tmp/mt-audio --output-on-failure

cmake -S components/sd_storage_service/tests/host -B /tmp/mt-sd -G Ninja
cmake --build /tmp/mt-sd
ctest --test-dir /tmp/mt-sd --output-on-failure
```

在仓库根目录运行相机和照片服务主机测试，覆盖 320x480 和 480x480 两种预览尺寸。

```sh
python3 tools/agent/mt.py test camera-service --profile address
```

所有列出的 `*_SANITIZER` 选项（含 `BSP_SANITIZER`、`AUDIO_SERVICE_SANITIZER`、`SD_STORAGE_SERVICE_SANITIZER`、`SYSTEM_PM_SANITIZER`）支持 `none`、`address` 和 `thread`；切换 sanitizer 时使用独立构建目录。x86_64 上若存在 `setarch`，CTest 会为 TSan 测试自动关闭 ASLR。QMI8658C、SDSPI partial rollback、ES8311 板级生命周期、PCF85063 alarm 和 AXP2101 profile 由 `layers/bsp/tests/host` 覆盖；`layers/app_manager/app_core/tests/host` 校验 BSP TE 参数到 adapter TE sync 的映射。所有硬件行为仍需随整机工程构建并按风险上板验证。

## 许可证

本项目采用 [MIT License](LICENSE)。
