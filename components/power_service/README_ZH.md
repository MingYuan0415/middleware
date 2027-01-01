[English](README.md) | **简体中文**

# power_service

周期轮询板级后端的电池与充电信息及可选中断状态，维护缓存快照并经事件总线发布。

## 对外 API

公共头 `include/power_service.h`：

- `power_service_register_power_ops()`：初始化前注册板级操作表（`get_info` 必需，可用性与 IRQ 轮询可选）。
- `power_service_init()` / `deinit()`：启动或停止采样 worker。
- `power_service_suspend()` / `resume()`：待机前后暂停或恢复采样。
- `power_service_get_snapshot()` 复制缓存快照。快照和 `battery_current_valid` 均有效时，`battery_current_ma` 以流入电芯为正，`battery_power_mw` 为四舍五入后的电芯功率绝对值。实测零电流也有效。
- `power_service_get_info()`：复制最近一次有效电力信息，包括可选的 PMU 充电阶段、系统/VBUS 电压和芯片温度，以及硬件确认的 `battery_full` 位。
- `power_service_refresh()`：异步请求一次新的基本与电量计采样，不在调用方执行 I/O。`config.observe` 在 worker 上、不持有服务锁的情况下针对每次基本采样结果（含错误）调用。
- `power_service_battery_enable(active)` / `power_service_get_gauge()` 在电池页可见时请求 1 秒基本采样和 5 秒扩展采样，息屏时停止加速采样。可选 `read_gauge` 每次 worker 迭代读取一个字，每轮采样具有独立有效位。无电量计支持时 `supported` 为 false。无效电芯会清除读数。扩展数据的后台采样周期为 30 秒，数据 60 秒后过期。
  主板提供非零的 `gauge_design_mah` 时，每轮采样都会核对设计容量。读数缺失或不符时设置
  `profile_mismatch` 标记，剩余容量、满充容量、健康度、循环次数和预计时间均失效。
  设计容量匹配时，允许电量计学习到的满充容量与设计容量不同。
  `gauge_design_mah` 为零时跳过比对，成功读取的设计容量最多缓存 1 小时。
  显示前用 `power_gauge_valid()` 检查各项是否有效。
- `power_service_set_display_mode(mode)` / `power_service_record_wake(reason, sleep_us)`：跟踪显示状态变化，息屏时抑制前台磁力计采样，将实测休眠时间计入待机，并记录唤醒来源（含失败）。
- `power_service_begin_idle()` 和 `power_service_record_idle(sleep_us)` 标记自动待机窗口。测得休眠时长大于零时，窗口内的有符号电流样本计入待机，否则计入息屏。两次调用均不增加唤醒次数。
- `power_service_get_stats()`：复制服务生命周期内的内存统计（含当前进行中的显示区间）：各模式时长、有效采样数与有符号电流均值（仅实测采样）、最近唤醒原因及唤醒次数。
- `power_service_haptic_request(effect, strength)` / `power_service_haptic_busy()`：无需等待硬件即可排队可选马达反馈，并报告马达输出及其稳定间隔。强度为 1–3，取消时忽略；告警在待机后保留；不支持的硬件、无效参数或交互反馈暂停时返回错误。
- 发布 `POWER_SERVICE_MSG` 的 SNAPSHOT_UPDATE、AVAILABILITY_CHANGED、IRQ 子类型。

## 可选诊断后端

注册的板级操作表可提供 `diagnostics` 回调和 `has_status_led` 标志。
未初始化或未注册回调时，启用和读取诊断的接口返回 `ESP_ERR_NOT_SUPPORTED`。

- `power_service_diagnostics_enable(active)` 控制诊断页采样。`power_service_magnetometer_enable(bool)` 控制指南针采样。两者共享采样线程，重复设置同一状态不改变采样。诊断页可见时，电量采样间隔最长为一秒，且独立于电池页加速采样。
- `power_service_get_diagnostics()` 从缓存复制两组磁场向量（µT）、各传感器有效标志、`overflow_mask`、状态灯能力和以微秒为单位的 `sampled_at_us`，无需访问总线。掩码第 i 位置位表示本次采样中传感器 i 的原始读数溢出，其向量无效。
- `power_service_test_output(false)` 请求一次独立的限时执行器自检（马达）；传入 `true` 请求状态灯。关闭诊断页会取消待处理的自检请求。诊断页未激活或采样暂停时返回 `ESP_ERR_INVALID_STATE`，未配备所请求的执行器时返回 `ESP_ERR_NOT_SUPPORTED`。

线程会丢弃请求变更前已开始采集的读数。最后一次释放请求或暂停会使缓存失效并将 `sampled_at_us` 清零。
没有中断源且两个请求与电池页采样均未激活时，线程等待下一次基本采样或扩展读数，运行期间请求变更会唤醒线程。
暂停保留两个请求，并在确认暂停前关闭输出、清除两组读数。暂停期间拒绝输出请求。
恢复后若任一请求仍保持激活则重新开始采样。

## 配置与依赖

- Kconfig：`POWER_SERVICE_TASK_STACK`（默认 3072）。
- `idf_component.yml`：仅 `idf: ">=5.0"`。
- CMake：`REQUIRES event_bus`；`PRIV_REQUIRES mt_log esp_timer`。
- 运行时由 `power_service_config_t`（遥测周期、IRQ 轮询周期、任务优先级）与注册 ops 表提供。

## 状态与并发

- 单例；pinned worker 任务、互斥锁、临界区与事件组。
- 快照读取不访问 PMU；IRQ 边沿以非合并事件发布。
- 马达反馈与输出自检排队到 worker，不等待硬件完成。

## 测试边界

- `tests/host` 存在，覆盖快照缓存、可用性边沿、IRQ 路径、诊断采样与自检请求、诊断页与指南针之间的双向切换、无诊断后端的注册以及暂停与恢复，并覆盖电量计缓存与有效性、刷新与观察回调处理以及电池页采样。
- 宿主不覆盖 PMU I2C、中断线与电池实际电气特性。
