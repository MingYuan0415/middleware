[English](README.md) | **简体中文**

# connectivity_manager

Wi-Fi 策略 worker 持有已保存网络列表，执行限时自动恢复或前台连接，底层射频操作委托给 `wifi_service`。

## 内部职责

`connectivity_manager.c` 在同一个 worker 中串行处理命令和执行器事件，区分结束操作、
为前台扫描暂停和因档位变化重新选网。后两种情况保留原周期截止时间。
`connectivity_operation.c` 仲裁前台请求，在执行器交回本次尝试之前保留周期取消意图。
已取得完成权的成功结果仍然有效；取消后并发返回的普通失败不会触发下一候选。
`connectivity_policy.c` 决定候选顺序、重试及周期结束后的动作。
`connectivity_radio.c` 负责执行器调用与计时，`connectivity_snapshot.c`
根据当前阶段、操作归属、选中档位和 IPv4 链路生成对外状态。

`connectivity_profiles.c` 通过 `connectivity_profile_store.c` 提交档位与开关变更。
开关意图与最近一次成功写入的值分别记录。即使默认网络未变化，手动连接成功时也会
补存未提交的开启策略。选中网络的凭据和开关均未变化时不重复写入。
默认网络切换写入失败时，原尝试顺序和列表版本保持不变，实际链路仍然可用。

## 连接策略

`connectivity_manager_request_wifi_enable()` 是严格的“连接已保存网络”：启动一个周期；
没有保存档位时不碰射频并返回 `NOT_FOUND`。Device Link 的 CONNECT 映射到它。
只有当前 IPv4 链路的 SSID、安全模式和密码与选中档位完全一致时才跳过周期。
无保存档位时，已有临时链路保持在线，但不能使 CONNECT 成功。

1. 射频按需初始化，然后启动（或恢复）；
2. 扫描已保存网络，并由 `wifi_service` 返回每个保存档位的存在位图；
3. 只尝试扫描中实际存在的档位，先选中的档位，再按内存中的尝试顺序；
4. 每个存在的档位最多尝试 `CONNECTIVITY_MANAGER_MAX_CONNECT_FAILURES`（3）次；
   认证失败立即停止重试该档位，但周期继续尝试下一个档位；关联/DHCP/链路丢失等瞬时
   失败消耗次数；
5. 第一个获得有效 IPv4 的链路成为选中档位；
6. 已启动的连接周期未建立连接时，停止射频并清除 `wifi_enabled`，
   因此完成的连接周期不会留下空闲射频；单个周期受
   `CONNECTIVITY_MANAGER_CYCLE_MAX_MS`（默认 360 秒，包含一次有限扫描重试）约束。

扫描错误在归类为射频失败前重试一次；扫描成功但匹配为空归类为 `AP_NOT_FOUND`
并结束周期。连接尝试期间提交的前台 `request_scan()` 会在该次尝试终态后立即执行，
然后从原候选位置继续，保留操作 ID、已消耗的尝试次数和周期截止时间。前台扫描的结果独立，
不会替换连接周期的档位匹配位图。待机暂停周期计时及扫描、关联重试的等待计时。
暂停的前台周期若遇到档位列表变化，管理器会向调用方报告取消。

`connectivity_manager_request_wifi_disable()` 取消正在进行的扫描/连接周期、停止射频、
清除无档位窗口，并保留已保存列表。`wifi_enabled` 是当前策略位；`manual_hold` 表示当前
主动停止射频，不是持久化设置。Wi-Fi 保持开启期间链路丢失会重新开始扫描周期。

## 开关与恢复

`connectivity_manager_request_wifi_power_on()` 的终态表示射频启动结果，不等待联网。
有已保存网络时进入后台恢复，开机、唤醒和掉线也使用这一策略。在 `recovery_window_ms`
内，每轮只尝试每个可见候选一次。认证失败的条目等待凭据更新、手动重试或新窗口。
间隔从 `recovery_initial_delay_ms` 逐次翻倍至 `recovery_max_delay_ms`。待机暂停计时，
恢复窗口为零时只运行一个有界周期。

窗口到期停止射频。若手机共享可用、Wi-Fi 已开启且存在已保存网络，工作任务保留开启策略。每累计清醒十分钟，检查 `sharing_available` 与 `recovery_idle`，条件满足后尝试一轮已保存网络。播放、文件操作和前台配置会推迟尝试。失败后再次暂停射频。手动关闭会清除恢复意图。窗口到期时无共享则保存关闭策略。

`request_connect_network()` 只直接连接指定的已保存网络，即使扫描结果中没有该网络。
`request_connect()` 使用新凭据，获得 IPv4 后才保存。写入失败仍可能保留临时链路。
`connected_ssid` 和 `connected_security` 表示实际 IPv4 链路，与选中档位相互独立。
`link_operation_id` 和 `requested_ssid` 记录这条链路最近一次成功的前台连接操作及其最初目标。
对匹配的已连接网络再次发起严格 CONNECT 会更新操作 ID，仅保存凭据不会。回落到其他网络
可能改变选中档位，但不会改写最初目标。链路断开或自动恢复后，这两个字段清空。

联网时，`profile_persisted` 表示当前链路的 SSID、安全模式和密码是否与已保存档位一致。
改存其他密码会清除此标志，重新保存匹配的凭据即可恢复，无需重连。修改其他档位不会改变该结果。
调用 `connectivity_manager_set_idle(true)` 或删除最后一个无关档位后，凭据未保存的链路保持在线。
若随后掉线且没有已保存档位，射频进入空闲窗口。

待连接目标和已建立链路分别持有私有凭据。执行器接管切网请求前取消会保留原链路与 IP；
原链路已断开时，手动切网失败或取消后进入空闲窗口，不自动回连原网络。
空闲窗口要求射频正在运行。手动启动失败且执行器处于离线或挂起状态时，开关保持关闭。
已保存网络的连接周期失败并关闭射频时，即使射频清理尚未完成，也会提交关闭策略。

没有已保存网络、手动连接失败或取消前台连接（包括保存档位打断扫描重试）时，未联网的射频停在 `IDLE`，
按 `no_profile_radio_window_ms` 启动空闲窗口。待机期间暂停计时。
前台扫描或保存 profile 会续期；成功 `IP_READY`、`request_wifi_disable()`、
`request_forget()` 或一次连接尝试会解除窗口。窗口到期后管理器自行停射频，置
`manual_hold` 与 `radio_idle_timeout`，发布 `IDLE`；这不是客户端请求，因此不产生操作终态。
窗口为 0 表示不自动关闭。

开关关闭时仍允许前台 `request_scan()`：BLE 配网在任何档位存在之前就要能列网络，
此时射频短暂上电并在扫描完成后停止。设置页会先提示用户打开 Wi-Fi 开关，但那是交互
约束，不是管理器策略。

没有独立的“自动连接”开关。`wifi_enabled` 是唯一的策略位：随 profile 记录保存并在启动时
恢复；没有已保存档位时启动会钳制为关。`radio_idle_timeout` 记录最后一次关闭来自策略
窗口。射频不在 boot 阶段初始化，持久化为开启的周期在首帧和 startup commit 之后才开始。
`request_save_profile()` 只保存凭据，不会自动发起连接；`request_forget()` 会清除所有
保存档位和持久化记录。

## 对外 API

公共头 `include/connectivity_manager.h`：

- `connectivity_manager_init()` / `deinit()` / `suspend()` / `resume()`：生命周期与待机。
- `connectivity_manager_clear_persisted_profile()`：初始化前幂等擦除持久化 profile。
- 前台命令：`request_scan()`、`request_wifi_power_on()`、`request_wifi_enable()`、
  `request_wifi_disable()`、`request_connect()`、
  `request_save_profile()`、`request_connect_network()`、`request_forget_network()`、
  `request_forget()`、`cancel()`；均返回非零 `operation_id`。每个已接纳操作都有且
  只有一个终态，包括存储和射频失败路径。
- `connectivity_manager_get_status()` / `get_scan_snapshot()` / `get_profiles()`：
  读取不含密码的不可变状态、扫描或已保存网络快照。
- `connectivity_manager_decode_status()` 可读取未对齐的状态事件，将有效快照复制到调用方缓冲区。
  它检查指针、负载大小、布尔值、枚举范围、非零代次、终态操作 ID 和各 SSID 的 NUL 结尾。
  校验失败返回 `false`。
- 通过 `EVENT_BUS_DECLARE_ID(CONNECTIVITY_MANAGER_MSG)` 发布状态、扫描和网络列表事件。

## 已保存网络

管理器最多保存 `CONNECTIVITY_MANAGER_MAX_PROFILES`（五个）网络，并以一条记录整体持久化。

- `request_save_profile()` 按 SSID upsert；所有槽位被其他网络占用时返回
  `ESP_ERR_NO_MEM`。保存不会打开 Wi-Fi。
- 一个条目是选中档位。`request_connect_network()` 只尝试指定条目，
  `request_wifi_enable()` 从选中条目开始；失败周期不会改写选中档位。
- `request_forget_network()` 删除单个条目；承载链路的条目在断开终态后删除，否则保留链路和策略。
- `request_forget()` 清空所有条目并使 Wi-Fi 保持关闭。
- `request_forget_network_if_current()` 与 `request_forget_if_current()` 携带确认时的列表快照版本。
  worker 在执行或恢复排队的删除命令时检查版本，列表变化则返回 `ESP_ERR_INVALID_STATE`。
  版本为零时直接执行删除。
- 删除单个条目时若存储操作失败，列表、尝试顺序和快照版本保持不变。
  若链路已断开，Wi-Fi 在空闲窗口内保持开启。列表未变化时可使用原版本重试删除。

### 尝试顺序与扫描匹配

尝试顺序只存在于 RAM，仅在保存、删除或选择时改变。每个周期只扫描一次；扫描结果包含
所有已保存档位的存在位图，而不只是 UI 展示的五条记录。未出现在扫描中的档位直接跳过，
不消耗尝试次数。`status.ssid` 始终表示选中档位；`status.attempt_index` 是候选的
profile 下标，`status.attempt_ordinal` 是候选的 1-based 序号，
`status.attempt_total` 是匹配候选数。
`attempt_ssid` 表示正在尝试的网络，包括手动指定的网络。`recovery_closing` 表示等待结束后
将自动关闭 Wi-Fi。因扫描暂停的前台连接周期在被替代或管理器退出时收到一次取消终态。

## 配置与依赖

- Kconfig：`CONNECTIVITY_MANAGER_TASK_STACK`（默认 8192）、
  `CONNECTIVITY_MANAGER_QUEUE_DEPTH`（默认 8）。
- `CONNECTIVITY_MANAGER_MAX_CONNECT_FAILURES` 为编译期常量（3）。
- CMake：`REQUIRES event_bus`；`PRIV_REQUIRES freertos mt_log nvs_flash nv_storage wifi_service`。
- 运行时由 `connectivity_manager_config_t` 配置；`no_profile_radio_window_ms` 是手动操作
  空闲窗口（0 表示关闭自动断电）。

## 状态与并发

- 每个受理的客户端操作预留一个终态槽位，投递成功时释放；耗尽时返回 `ESP_ERR_NO_MEM`。
  内部候选扫描更新扫描缓存，不占用客户端槽位。UI 背压会推迟投递，但不阻止关闭射频。
- 控制超时只结束等待。worker 根据 `wifi_service_get_lifecycle()` 确认关闭和待机，
  回滚前等待迟到的挂起完成，以 100 毫秒至 1 秒的退避间隔重试未完成的清理。
  链路离线本身不能证明射频已清理。
  延迟回滚只针对原挂起事务。下一次挂起会重新检查执行器，不复用已回滚的结果。

- 单例；静态分配策略 worker、Wi-Fi worker、命令队列和信号量。
- 终态缓冲区可容纳的事件数为命令队列深度加二。启用外部 BSS 时，PSRAM 存放
  终态缓冲区、命令池、策略状态和快照缓存。命令指针队列、索引、同步对象和
  任务栈使用内部 RAM。
- 前台操作带非零 `operation_id`，且每个操作都有终态；失败周期只发布一次终态并清除操作，
  不会把前台操作停在长时间退避中。
- 策略持久化和射频停止是两个步骤；NVS 写失败报告 `STORAGE`，但不能跳过射频停止。
- `wifi_enabled` 是当前策略位，`manual_hold` 是当前主动停止状态，
  `radio_idle_timeout` 表示最后一次关闭来自策略窗口，`radio_available` 是执行器
  健康状态，四者不能互相替代。
- manager 由 Wi-Fi service 事件和命令提交唤醒；空闲等待使用 deadline 或
  `portMAX_DELAY`，不再固定 20 ms 轮询。
- 系统待机使用 `connectivity_manager_suspend()` / `resume()`，与用户关闭 Wi-Fi 分离；
  恢复时只有 `wifi_enabled` 为 true 才重新启动周期。

## 持久化记录

`wifi_profile` NVS 键保存带版本记录：magic、version、count、active index、`wifi_enabled`、
revision 和五个 103 字节条目槽。v6 记录共 544 字节。

## 测试边界

- `tests/connectivity` 将真实 manager/executor 与受控射频边界链接，覆盖档案校验、
  有界连接周期、队列溢出、UI 恢复后的终态投递、扫描匹配、关闭/重开、suspend/resume 和取消。
- 宿主不覆盖 Wi-Fi 驱动、RF、关联/DHCP 时序和 NVS 掉电，需要上板验证。
