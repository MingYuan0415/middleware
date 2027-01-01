[English](README.md) | **简体中文**

# bt_headset_service

本模块在由 `ble_runtime` 持有的 ESP32-S31 共享 Bluedroid 主机上提供经典耳机管理与音乐播放集成。

## 公共 API

`include/bt_headset_service.h` 定义 `bt_headset_get_status()`、`bt_headset_scan(bool active)`、`bt_headset_connect()`、`bt_headset_disconnect()`、`bt_headset_forget()` 和 `bt_headset_is_busy()`。状态快照包含当前对端、已保存的 MRU 地址、发现结果、连接状态、最近错误和对应的失败操作。

`include/bt_headset_host.h` 提供 `bt_headset_host_start()`、`bt_headset_host_stop()` 和 `bt_headset_host_reset()`。重置会移除所有经典蓝牙绑定和已保存耳机。

## 配置与依赖

此组件仅在 ESP32-S31 上注册，并依赖 `event_bus`。私有依赖为 `bt`、`freertos`、`mt_log`、`nv_storage`、`nvs_flash`、`esp_timer`、`audio_service`、`music_service` 和 `espressif__esp_audio_effects`。

`BT_HEADSET_SAVED_MAX` 为 5，`BT_HEADSET_NEARBY_MAX` 为 12，`BT_HEADSET_NAME_BYTES` 为 64。

## 状态与并发

同一时间只管理一个选定的音频接收端，启动后由用户手动选择。单个 worker 串行处理异步命令和回调事件。`BT_HEADSET_MSG` 使快照失效，读取方通过 `bt_headset_get_status()` 获取当前快照。关闭搜索后可以保持耳机连接。

队列满时保留最新的音源连接状态和搜索结束事件。搜索设有截止时间和有限次取消重试。停止超时后，再次停止会继续等待原操作完成。如果音源启动超时，清理时会在 AVRCP 停止后查询 SDK 的音源状态。

最近连接的五个耳机地址通过 `nv_storage` 持久化。A2DP Source 和 AVRCP Target 为音乐提供播放/暂停、上一首/下一首、音量和静音控制。意外断开时先立即重试，再在 1 秒和 3 秒后重试。断开、忽略设备和停止服务会取消待处理的重试。

取消连接后，worker 保留选定地址，直至 A2DP 确认断开。若此时收到连接成功事件，worker 会先断开该连接，再接受新选择。已保存列表决定要保留的经典蓝牙密钥。删除密钥失败时，`bond_cleanup_pending` 会阻止未保存设备连接，直至清理成功。worker 在空闲时每 3 秒重试一次，收到新的连接请求时也会重试。

外部播放使用租约和共享增益与静音，按协商的 SBC 采样率和声道数将 PCM 转为 16 位有符号单声道或双声道样本并缓冲输出，仅路由音乐。耳机暂停直接作用于当前播放请求，歌单或歌曲地址加载期间也能生效。本地主动挂起的回调即使迟于命令超时到达，也会按本地操作处理。耳机断开后暂停播放，等待用户手动恢复。

## 测试边界

`tests/host/CMakeLists.txt` 构建 `test_bt_headset_list`、`test_bt_headset_link`、`test_bt_headset_media`、`test_bt_headset_pcm` 和 `test_bt_headset_audio`，分别覆盖搜索及已保存设备、连接超时与重试、A2DP 命令确认与挂起事件顺序、PCM 转换、环形缓冲区背压、清空和重启。

设置 `IDF_PATH` 后，`test_bt_headset_service` 使用 SDK 回调类型运行实际 worker，模拟协议、存储和播放器操作，覆盖启动回滚、停止回调迟到、队列满、搜索结束事件缺失、保存和忽略设备失败、加载期间暂停与远端挂起。主机测试的 sanitizer 取值为 `none`、`address` 和 `thread`。配对、音频播放、遥控按键以及与手机并发传输需要开发板和耳机验证。
