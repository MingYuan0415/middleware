[English](README.md) | **简体中文**

# battery_service

服务根据电源采样、屏幕状态和前台应用变化执行省电策略、发出提醒并记录本地用量。
[power_service](../power_service/README_ZH.md) 负责硬件采样。

## 公共 API

- 在 NVS、`app_storage`、时间服务和后台任务服务就绪后调用 `battery_service_init()`。
  停止外部回调后再调用 `battery_service_deinit()`。
- `battery_service_observe()` 接收新采样结果。`battery_service_foreground()`、
  `battery_service_display()` 和 `battery_service_sleep()` 分别接收前台应用、
  屏幕状态和实际睡眠时长。
- `battery_service_configure(prefs, manual_off)` 更新偏好并请求异步保存。
  仅在用户明确关闭省电时将 `manual_off` 设为 true。
  `battery_service_status()` 和 `battery_service_saving()` 读取当前状态。
- `battery_service_usage()` 查询某一天（0 为最早，6 为最近）或 `BATTERY_ALL_DAYS`。
  启动时若读到上次未校时记录，可通过 `battery_service_previous_usage()` 按相同索引单独查询。
- `battery_service_clear()` 在用户确认后清除所有用量记录，保留偏好。
  `battery_service_reset_preferences()` 在恢复出厂设置时恢复默认偏好。
- 受控关机前，在任务上下文调用 `battery_service_flush(timeout_ms)`，在限定时间内尝试保存。

## 策略与提醒

自动省电默认在 20% 开启。电池供电时，连续两次达到或低于阈值即进入省电模式。
连续两次充电、充满或电量恢复时退出。可选阈值为 10%、15%、20% 和 30%，
恢复值比阈值高 5 个百分点。手动关闭后，本轮低电量期间暂停自动开启。
手动开启的省电模式保持到用户关闭。

20% 和 5% 低电量提醒默认开启。充满提醒默认关闭，需要先检测到充电，再连续确认充满。
同时最多保留一条待显示提醒，显示后才调用 `battery_service_ack()` 确认。
亮屏后需等待新采样确认当前状态。

## 用量记录与持久化

服务保存 288 个五分钟区间和近 7 个本地自然日的记录。负电量表示缺少数据，
`BATTERY_NO_POWER` 表示无电芯功率读数。默认统计亮屏和暗屏时的应用前台时长。
关闭该选项会清除所有时段的应用记录。

未校时期间按开机时长记录。`battery_service_time_changed()` 请求后台检查时钟。
首次校时后，将本次开机的采样点和可确定日期的日统计归到对应时间。
上次开机未校时的记录单独展示。下次保存时按需写入本次开机的未校时记录，同时保留已有的日期记录。

NVS 键 `battery_v1` 保存偏好和待清除标记。仅在键不存在时采用默认值。
读取失败或格式无效时，每 30 秒重试。恢复前暂停策略设置、应用时长统计及历史文件读写，
仍可查看电芯读数。`app_storage` 中的 `battery/usage`
带 CRC 校验，可附加一段未校时记录。后台任务每 30 秒检查一次，每 15 分钟保存一次用量，
失败时重试。读取失败时保留原记录，直至重试成功或用户明确确认清除。

## 测试

在仓库根目录运行

```sh
python3 tools/agent/mt.py test battery-service
```
