[English](README.md) | **简体中文**

# device_link_network

本组件在一条已认证的 Device Link Stream 上复用多条由手机建立的 TCP 连接。
手机解析公共 DNS 名称并校验目标地址。调用方负责 TLS 和路由选择。

## 公共接口

[device_link_network.h](include/device_link_network.h) 提供任务上下文接口。

- 启动 BLE 宿主前调用 `dln_start()`，传入可用状态回调以及可选的 UTC 和诊断回调。
  注册或创建工作任务失败时返回相应错误。控制任务在锁外执行回调，耗时操作应入队。
- `dln_set_route()` 发布首选路由。切换为优先使用 Wi-Fi 时，已有播放连接继续使用原来的流。
- `dln_connect()` 打开 443 端口，流和 TCP 的建立共用一个超时预算，成功后调用方持有连接。
  需要中途取消时，用 `dln_connect_begin()` 立即取得等待中的连接。
  `dln_connect_wait()` 在等待超时时返回 `ESP_ERR_TIMEOUT`，调用方可在总时限内继续等待
  或取消。手机拒绝时请求终止。通道忙返回 `ESP_ERR_NOT_FINISHED`，目标不允许返回
  `ESP_ERR_NOT_ALLOWED`，域名解析失败返回 `ESP_ERR_NOT_FOUND`，手机侧 TCP
  连接最终超时返回 `ESP_FAIL`。
- `dln_playback_id()` 返回当前播放标识，该标识在短暂 ACL 丢失期间保持不变。
  `dln_playback_begin()` 将该标识固定用于播放连接。显式撤销、绑定变化或停止共享会使它失效。
- `dln_poll()`、`dln_read()` 和 `dln_write()` 的超时单位为毫秒，零表示轮询。
  读取成功且字节数为零表示 EOF。部分写入成功时按返回字节数推进，超时表示接收零字节。
- `dln_cancel()` 可中断连接建立和双向 I/O。所有调用返回后，持有方调用一次
  `dln_close()`，异步建立失败时也需关闭。正常关闭会先发完已接收的字节再发送 FIN，
  取消则请求发送 RESET。先停止使用方和 BLE 宿主，再调用 `dln_stop()` 等待回调任务退出并注销接口。

## 配置和依赖

组件依赖 `ble_runtime`、FreeRTOS 和 ESP-IDF 的按能力分配内存接口。
`CONFIG_DEVICE_LINK_NETWORK_MAX_CONNECTIONS` 默认为 2，最大为 4。S3 目标使用 4 条连接，P4 使用 2 条。
启用外部任务栈和 PSRAM XIP 时，4 KiB 控制任务栈放在 PSRAM 中。
参考目标将连接槽表放入外部 BSS。
每个占用的连接槽在 PSRAM 中分配两个 16 KiB 环形缓冲区。流工作任务在 PSRAM 中使用
两个帧缓冲区，每个容纳 6 字节头部、最多 4096 字节的载荷及本地管理字段。
槽位耗尽或分配失败时返回 `ESP_ERR_NO_MEM`。只有启用
`CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS` 的构建接受诊断命令和完全匹配的合成测试域名
`bench.microtech.test`。

## 状态与并发

流工作任务负责组帧和拆帧，每帧结束后轮转到下一个就绪连接。每条连接可同时有一个读者
和一个写者。先获取流锁再获取连接互斥锁，工作任务在调用传输接口前释放连接互斥锁。
二值信号量唤醒等待者后，等待者按原始截止时间重新检查状态。

所有逻辑连接共用一条网络 CoC。当两端均支持能力位 8 时，文件传输可使用另一条 CoC。
手机按各自的流标识独立上报 Stream Consumed。关闭文件 CoC 时手机网络连接继续运行。
网络 CoC 断开会中断其承载的所有逻辑连接。

多个等待者共用一个请求，直至最后一个等待者退出、流打开或手机拒绝请求。
失去授权或关闭共享时，所有连接终止。每条新流按递增顺序分配非零连接标识，
忽略已退役标识的迟到数据。收到 FIN 后仍可读完缓冲数据，随后读到 EOF，写方向继续可用。
每个方向每新增至少 4096 个已消费的 DATA 字节就报告累计消费量。
逻辑消息格式错误会终止对应连接。无法确定帧边界或单帧未在十秒内完成时终止整条流。

## 测试边界

在组件目录下使用当前检出的网络协议向量、Python 3、CMake、Ninja 和 pthreads
运行合成连接测试。

```sh
cmake -S tests/host -B /tmp/mt-dln -G Ninja -DDEVICE_LINK_NETWORK_SANITIZER=none
cmake --build /tmp/mt-dln
ctest --test-dir /tmp/mt-dln --output-on-failure
```

检测选项还支持 `address` 和 `thread`。两种连接数配置均覆盖分段帧、独立窗口、超时、
取消、畸形输入、回调分发和连接代次失效。BLE 运行时测试覆盖 GATT 和 CoC 集成。
对端 DNS 策略、无线时序和 Android 缓存刷新需要端到端验证。
