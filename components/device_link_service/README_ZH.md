[English](README.md) | **简体中文**

# device_link_service

Device Link 1.1 产品策略 owner：持有 `ble_runtime` 生命周期，管理配对窗口、Numeric Comparison 本地确认、Bluetooth 启用策略与绑定撤销，并把 Wi-Fi 操作提交给 `connectivity_manager`。

## 对外 API

公共头 `include/device_link_service.h`：

- `device_link_service_init()` / `deinit()`：启动或停止服务与 BLE runtime（`runtime_port` 为必需项）。
- `open_window()` / `close_window()` / `confirm_binding()` / `pending_confirmation()`：配对窗口与本地确认；确认 token 必须与状态快照中的一致。等待已有连接断开最多五秒，成功开启后才开始两分钟倒计时。关闭失败按独立期限重试。
- `revoke_binding()`：本地撤销绑定（journaled，无线上命令）。工作任务记录撤销意图后清除持久化的天气坐标，蓝牙关闭时仍会重试清除失败的记录。
  受理后设置 `revoke_pending`。日志写入失败保留绑定，通过 `revoke_error` 提示本地重试。已记录的撤销要等主机验证配对存储并清除日志才完成，必要时等下次开启蓝牙。关闭蓝牙保留上次核实的绑定状态，冷启动时蓝牙关闭则设置 `binding_unknown`。
- `set_enabled()`：记录最新目标；service worker 持久化并以有界状态机收敛，状态快照暴露 desired/effective/policy_error。
- `release_startup_gate()`：`FACTORY_RESET_GATED` 启动模式在复位域清除后提交可见性。
- `get_status()`、`is_active()` 和 `is_busy()` 分别查询服务状态、配对窗口和待机限制。
  蓝牙启停、清理或恢复期间，配对窗口已打开或等待打开时，以及存在连接时，`is_busy()` 阻止手动待机。
  蓝牙开启且已绑定、等待撤销绑定或绑定状态尚未确认时也阻止待机。屏幕仍可熄灭，断开后通过慢广播
  允许已绑定手机重新连接。关闭蓝牙后，保留的绑定记录不再阻止待机。
- 状态快照中的 `client_connected` 表示已接纳物理连接。`authenticated` 要求链路已加密、
  Secure Connections 绑定已验证且对端身份已确认。`control_ready` 还要求 ATT MTU 至少
  为 498 且已订阅 Server TX 指示。`recovery_pending` 覆盖宽限期、重试和等待断连确认，
  `fast_reconnect` 表示临时快速公开广播。`activity_flags` 分别标记文件传输、已建立的
  网络连接、播放和诊断活动。
- `suspend()` 在工作任务内再次检查待机条件，确认主机和控制器都已停止后才允许手动待机。
  临时停机保留蓝牙开关设置和配对记录。显式关机或重启时，`prepare_shutdown()` 关闭配对窗口，
  已绑定手机也可执行此流程。两种准备调用成功或超时后，唤醒或回滚时都要调用 `resume()`。
  工作任务遵循最新的开关请求，在蓝牙开启时恢复慢广播，保持配对窗口关闭。
- `include/device_link_wifi_adapter.h` 提供 GET_INFO 固件三元组、Device Link 操作到 `connectivity_manager` 的提交适配与 bridge 生命周期。

在 ESP32-S31 上，蓝牙开关控制共享的双模主机。搜索耳机、连接中和已连接状态都会阻止待机。
迁移后，状态快照中的 `repair_needed` 用于提示用户重新配对手机。解除手机绑定时保留已保存的耳机。

## 配置与依赖

- Kconfig：`DEVICE_LINK_SERVICE_TASK_STACK`（默认 6144）、`DEVICE_LINK_SERVICE_QUEUE_DEPTH`（默认 8）。
- CMake：`REQUIRES ble_runtime device_link connectivity_manager event_bus nv_storage wifi_service`；`PRIV_REQUIRES esp_hw_support freertos mt_log nvs_flash`。
- `device_link_service_config_t` 提供运行时端口、任务优先级、窗口时长、启动模式、固件版本和恢复策略。
  产品配置的认证观察时间为 30 秒，宽限期为 5 秒，自动恢复间隔至少 120 秒，快速重连间隔至少 300 秒。
  配对、撤销绑定、切换蓝牙策略或准备关机时，服务会暂停自动恢复。

## 状态与并发

- 单例；静态 worker 任务、命令队列、互斥锁与递归互斥锁。
- init/deinit 必须来自单个 owner task；同一次开机内状态快照的 `generation` 跨服务重启单调递增。
- GATT/SMP 事实由所选蓝牙主机的回调保留并唤醒本 owner；回调不直接更新 LVGL 或发布应用事件。
- 蓝牙关闭、手动待机与完整 deinit 共用停机阶段。工作任务关闭广播与配对窗口，通过 host 屏障关闭连接入口，
  清除逻辑会话，等待断连及撤销清理，第二次屏障确认后释放 runtime。正常清理等待不消耗失败次数。
  待机准备失败后，工作任务自动恢复原有开关策略。
- 蓝牙开关操作超时或重试耗尽后，工作任务保留未完成的清理。后台清理和唤醒恢复失败时，
  从 1 秒起按指数退避重试，最长间隔 30 秒，重试过程不写入开关设置。新开关请求优先处理，
  重新启动主机前先完成上一次释放。
- 完整 deinit 期间，配对存储的锁存错误阻塞清理时，停机返回错误，保留主机和待清理状态。清理出现三次明确错误后，工作任务暂停并返回错误，下次 deinit 继续清理。正常等待不计入失败次数。工作任务负责停止并释放 BLE runtime，调用方超时后可重试并等待同一次退出信号。Wi-Fi 退订使用 deinit 剩余时间，最多一秒，超时保留资源。
- Wi-Fi 桥在首次启动蓝牙之前就订阅管理器。管理器可用且空闲时，驱动未启动也能按需
  启动 Wi-Fi。射频故障上报不可用，存储和内部错误分别上报。延后送达的完成事件按
  操作 ID 匹配，保留最新实时状态。
- Wi-Fi 请求入队与 BLE/manager 操作 ID 登记在同一 bridge 锁内完成；发布线程读取完整映射，并在调用 link-service 完成接口前释放该锁。
- 普通断连、host RESET、窗口关闭、revoke 与 Bluetooth 开关不清除已接受的 Wi-Fi 操作关联；engine 继续保留 device-scoped record，断连后不自动重放 indication，客户端回连可按原 ID 查询/ACK。
- status 与 scan 共用固定大小的不可变 terminal slot；完成接口的瞬态失败保留首次结果与扫描列表，重复/更新事件只触发重试，不能改写该终态。新请求仅在 manager 成功准入后替换旧映射。
  完整 deinit 解除订阅，保留映射、待交付结果、操作记录、截止时间和 ID 分配器。重启时以管理器当前快照初始化 GET_STATUS，即使序号为零也生效；按 ID 恢复缓存结果不会回写旧 Wi-Fi 状态。若管理器已离线且无法恢复结果，操作以 `INTERNAL` 失败。提交完成结果和处理命令时先结算已到期的操作。
- Bluetooth 关闭仍推进原 operation deadline 和既有唤醒触发的完成重试；TX/广播/窗口处理仍要求 runtime ready，操作期限不会因开关重置。

## 测试边界

- `tests/host` 使用 fake `connectivity_manager`、`event_bus`、`nv_storage` 覆盖窗口、确认、撤销、Wi-Fi adapter、
  待机、唤醒、开关请求变化及清理超时后的自动恢复。
- 宿主不覆盖蓝牙协议栈回调时序、NVS 持久化、射频与 Android 互操作。
