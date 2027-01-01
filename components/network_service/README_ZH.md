[English](README.md) | **简体中文**

# network_service

为每次新建的天气或音乐传输选择联网方式。运行时负责 BLE 注册、Wi-Fi 策略与服务生命周期。

## 公共 API

- `network_service_set_wifi()` 提交 IPv4 地址，零表示断开。`network_service_set_phone()` 提交已授权的共享状态与计费标记。
- `network_service_get_status()` 复制首选路由。切换路由或更换当前 Wi-Fi 地址会推进代次。仅计费标记变化时保持代次。
- Wi-Fi 请求全部结束且重连等待期已过时，`network_service_wifi_idle()` 允许暂停。待机已暂停 Wi-Fi 且手机路由不可用时，`network_service_wifi_parked()` 返回真。此时等待路由的服务可调用 `network_service_request_wifi()` 为重连预留 30 秒。
- `network_service_acquire()` 为请求选定路径。使用原始快照与单调毫秒时间调用 `network_service_report()` 上报结果。过时代次的结果会被忽略。
- `network_request_init()` 为 HTTPS 检查时钟可信度并在选定路径创建 `network_http` 客户端。成功时调用者负责回收并借用客户端，失败时无需释放传输资源。音频通过 `network_request_connected()` 报告已验证的响应头。等待取消调用结束后，由所有者调用一次 `network_request_finish()`。

## 状态与并发

优先使用已取得 IPv4 的 Wi-Fi。掉线或连续两次 Wi-Fi 传输失败时使用已授权的手机共享。收到 HTTP 错误响应也证明传输可达。证书、本地设置与取消错误不计入传输失败。等待 60 秒后允许一个新请求验证 Wi-Fi，其余请求继续通过手机。验证成功后恢复 Wi-Fi，传输失败后重新计时。已建立的音频流保持原路径。

短临界区保护策略状态。解锁后监听器唤醒运行时工作任务，由其分发最新状态。在生产者启动前安装监听器，所有生产者和消费者停止后重置单例。

## 配置与依赖

设备使用 `network_http`、ESP HTTP 客户端、单调计时器、FreeRTOS 与 `time_service`。手机路径仅允许使用 DNS 域名的 HTTPS 443 请求。设备验证服务端证书与主机名。共享默认配置启用自定义传输和证书日期检查。

## 测试边界

父项目的 `tests/connectivity` 覆盖路由代次、回退及并发恢复准入。天气宿主测试通过合成响应验证客户端封装。无线调度、真实 TLS 与硬件播放需在设备上验证。
