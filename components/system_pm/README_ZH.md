[English](README.md) | **简体中文**

# system_pm

系统轻睡眠装配：配置 EXT1 和数字 GPIO 唤醒源，串行执行 prepare/complete hook，并提供睡眠提交校验与 CPU 最高频率锁。

## 对外 API

公共头 `include/system_pm.h`：

- `system_pm_init()` / `deinit()`：复制配置，创建 standby worker 与 CPU 频率锁。
- `system_pm_request_standby()`：排入一次异步待机事务。
- `system_pm_cancel_standby()`：取消排队中的准备或重试待机恢复。
- `system_pm_acquire_cpu_max_freq()` / `release_cpu_max_freq()`：获取或释放最高频率 PM 锁。
- 类型：`system_pm_config_t`、`system_pm_wake_source_t`、`system_pm_wake_event_t`、`system_pm_sleep_hook_t`、`system_pm_commit_guard_t`、`system_pm_wake_reason_t`、`system_pm_wake_plan_t`。
- `system_pm_config_t` 中的 `plan_wake`：可选回调，可收窄授权的 GPIO 掩码并设置绝对定时器截止时间（`deadline_us`；为零则保持定时器关闭）。
- `deep_sleep` 计划会跳过数字输入和定时器，要求至少选中一个 RTC 源，并调用 `esp_deep_sleep_try_to_start`。被拒绝时返回以执行相同的清理，成功时冷启动。
- `system_pm_wake_event_t.sleep_us`：成功睡眠经过的时间，单位为微秒。
- 轻睡眠返回 `ESP_ERR_SLEEP_REJECT` 时，worker 在恢复 GPIO 路由后检查已启用的专用输入。若按键仍按下，则上报 GPIO 唤醒事件，保留原始 `sleep_result`，`sleep_us` 为零。
- worker 按触发极性为选中的 RTC 输入设置上拉或下拉，使其空闲时保持非触发电平。唤醒后先解除引脚保持并恢复数字 GPIO，再调用共享引脚的可选 `confirm` 回调检查设备锁存状态，最后恢复各外设。事件合并 EXT1 掩码与数字 GPIO 唤醒位，并标明首个确认的唤醒源。共用的数字唤醒原因可对应一个标记为 `digital` 的输入，轻睡眠期间须保持 GPIO 外设供电。
- 在 ESP32-S31 上，`system_pm_idle_available` 报告自动轻睡眠是否可用。`system_pm_idle_begin` 配好低电平 GPIO 唤醒后释放 CPU 最高频率锁，允许调度器动态调频和自动轻睡眠。`system_pm_idle_end` 会在显示恢复前重新加锁。回退到仅动态调频时，`system_pm_idle_begin` 返回 `ESP_ERR_NOT_SUPPORTED` 并保留频率锁。`system_pm_idle_stats_t.elapsed_us` 覆盖整个待机窗口。同时启用 `CONFIG_PM_LIGHT_SLEEP_CALLBACKS` 和 `CONFIG_ESP_SLEEP_DEBUG` 时，`cycles` 统计成功的睡眠调用次数，`sleep_us` 累计这些调用的耗时，包含进入和退出开销。关闭测量时两项均为零。服务挂起钩子只在手动待机时运行。

## 配置与依赖

- Kconfig：`SYSTEM_PM_STANDBY_TASK_STACK`（默认 4096）。
- `idf_component.yml`：仅 `idf: ">=5.0"`。
- CMake：`PRIV_REQUIRES mt_log esp_pm esp_driver_gpio esp_hw_support esp_timer`。
- 运行时由 `system_pm_config_t` 提供唤醒源、必需 prepare/complete hook、可选唤醒/提交回调与任务优先级。

## 状态与并发

- 单例；pinned standby worker 任务、互斥锁、临界区与事件组。
- hook 与唤醒回调在 worker 上下文运行；唤醒回调必须只入队或通知并立即返回。可选 `plan_wake` 回调在 prepare 之后于 worker 中运行。
- commit guard 在睡眠提交点做最终校验，commit callback 只做无阻塞记录。

## 测试边界

- `tests/host` 覆盖配置校验、初始化回滚、待机与唤醒原因分类、hook 与提交失败、取消、CPU 频率锁引用计数和反初始化重试。
- 宿主测试还覆盖手动深睡眠被拒绝、仅数字输入唤醒计划、引脚回滚、加锁顺序、自动轻睡眠被拒绝以及回退到仅动态调频。
- 宿主不覆盖真实 light sleep 进入与唤醒、RTC GPIO 电气与功耗。
