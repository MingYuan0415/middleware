[English](README.md) | **简体中文**

# power_service

周期轮询板级后端的电池与充电信息及可选中断状态，维护缓存快照并经事件总线发布。

## 对外 API

公共头 `include/power_service.h`：

- `power_service_register_power_ops()`：初始化前注册板级操作表（`get_info` 必需，可用性与 IRQ 轮询可选）。
- `power_service_init()` / `deinit()`：启动或停止采样 worker。
- `power_service_suspend()` / `resume()`：待机前后暂停或恢复采样。
- `power_service_get_snapshot()`：复制缓存快照（含有效性）。
- `power_service_get_info()`：复制最近一次有效电力信息。
- 发布 `POWER_SERVICE_MSG` 的 SNAPSHOT_UPDATE、AVAILABILITY_CHANGED、IRQ 子类型。

## 可选诊断后端

注册的板级操作表可提供 `diagnostics` 回调和 `has_status_led` 标志。
未初始化或未注册回调时，启用和读取诊断的接口返回 `ESP_ERR_NOT_SUPPORTED`。

- `power_service_diagnostics_enable(active)` 切换采样状态，清除旧样本的有效标志和待处理的自检请求。切换前已开始的采样结果会被丢弃。
- `power_service_get_diagnostics()` 从缓存复制两组磁场向量（µT）、各自的有效标志和状态灯能力，无需访问总线。
- `power_service_test_output(false)` 请求振动，传入 `true` 请求状态灯。诊断未激活时返回 `ESP_ERR_INVALID_STATE`，激活后请求不存在的状态灯返回 `ESP_ERR_NOT_SUPPORTED`。

没有中断源且诊断未激活时，线程等待下一次电量采样，切换诊断状态会唤醒线程。
暂停前先取消待处理自检、关闭输出，并清除两组读数的有效标志。暂停期间拒绝自检请求。
恢复后仅在诊断仍启用时重新采样。

## 配置与依赖

- Kconfig：`POWER_SERVICE_TASK_STACK`（默认 3072）。
- `idf_component.yml`：仅 `idf: ">=5.0"`。
- CMake：`REQUIRES event_bus`；`PRIV_REQUIRES mt_log esp_timer`。
- 运行时由 `power_service_config_t`（遥测周期、IRQ 轮询周期、任务优先级）与注册 ops 表提供。

## 状态与并发

- 单例；pinned worker 任务、互斥锁、临界区与事件组。
- 快照读取不访问 PMU；IRQ 边沿以非合并事件发布。

## 测试边界

- `tests/host` 存在，覆盖快照缓存、可用性边沿、IRQ 路径、诊断采样与自检请求。
- 宿主不覆盖 PMU I2C、中断线与电池实际电气特性。
