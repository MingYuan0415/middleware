[English](README.md) | **简体中文**

# timer_service

倒计时、秒表与专注（工作/休息）周期计时的单例服务，完成边沿通过可选回调发布。

## 对外 API

公共头 `include/timer_service.h`：

- `timer_service_init()` / `deinit()`：初始化或停止服务；配置提供 `monotonic_time_us` 与可选完成回调。
- `timer_service_get_snapshot()` 返回三种计时器的状态、剩余或已用时间、专注工作与休息时长及周期数。
  秒表还提供分段数 `stopwatch_lap_count`、最近分段用时 `stopwatch_last_lap_ms`
  和最快分段用时 `stopwatch_fastest_lap_ms`。
- `timer_service_countdown_start()` / `pause()` / `resume()` / `reset()`：倒计时控制。
- `timer_service_stopwatch_start()` 启动或继续秒表。运行时调用 `timer_service_stopwatch_lap()`
  记录分段。暂停保留分段记录，暂停时间从当前分段用时中扣除。重置清空全部分段。
- `timer_service_focus_start()` / `pause()` / `resume()` / `reset()`：专注周期控制。
- 完成事件类型 `timer_service_completion_event_t`（倒计时或专注周期）。
- `timer_service_next_deadline_us()`：返回下一个倒计时或专注工作完成的绝对单调截止时间（微秒），未设置时返回零，读取不消耗完成事件。
- `timer_service_notify_wake()`：在 light sleep 后派发已到期完成事件并重新调度 worker。

## 配置与依赖

- CMake：`REQUIRES esp_common freertos`。
- `idf_component.yml`：仅 `idf: ">=5.0"`。
- 无 Kconfig；时间源由装配层注入的 `monotonic_time_us` 提供。

## 状态与并发

- 单例静态运行时；原子自旋锁保护快照与状态。
- 可选完成回调在锁外下发，可由 worker 或 API 调用方触发；状态机为 IDLE / RUNNING / PAUSED / COMPLETED。
- 在 ESP 上，可选完成 worker 等待计时器变化或绝对倒计时/专注完成截止时间；`timer_service_notify_wake()` 在睡眠后刷新。

## 测试边界

- `tests/host` 存在，覆盖倒计时、秒表、专注状态机与完成边沿。
- 宿主不覆盖真机时钟漂移与任务调度时序。