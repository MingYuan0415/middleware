[English](README.md) | **简体中文**

# 网络 HTTP

[network_http.h](include/network_http.h) 管理 ESP HTTP 客户端以及手机出口使用的自定义 TLS 传输。[网络服务](../network_service/README_ZH.md)选择出口并检查时间，[Device Link Network](../device_link_network/README_ZH.md) 提供有序 TCP 字节流。

## 所有权与读写

每个请求创建一个实例。读写任务借用 ESP 客户端句柄，最后调用 `network_http_cleanup`。其他任务可以调用 `network_http_cancel` 中断读写，调用结束后由读写任务清理。Wi-Fi 走 ESP 客户端原生传输。使用手机网络时，设备执行 mbedTLS 握手，启用强制对端认证、SNI、域名与证书链验证。正式业务使用 ESP 根证书包。自定义传输仅接受 443 端口的 HTTPS。`network_http_playback_id()` 返回手机请求固定的播放标识，传入 `NULL` 时查询当前授权。Wi-Fi 请求的播放标识为零。撤销授权后查询当前标识会得到零。

手机出口的初始超时覆盖通道建立、TCP 连接、TLS 握手及 HTTP 请求。持续流在响应头验证通过后调用 `network_http_stream_body`，切换为单次读写超时。手机出口的各个请求轮流执行单步 mbedTLS 握手，等待套接字就绪时释放执行权，同步调用方在轮询间让出 CPU。异步客户端通过 ESP HTTP 轮询连接和读取进度，每次连接轮询最多推进一步 TLS 握手。BIO 将暂时无法完成的读写映射为对应的 mbedTLS 重试状态。

手机因通道忙拒绝 CONNECT 时，同步客户端在发送 HTTP 数据前重试。各次重试依次等待 50、100、200 和 400 毫秒，共用原请求的超时预算。

## 验证

[诊断任务](src/network_http_diagnostic.c)仅在开启 Stream 诊断的构建中运行。公网 HTTPS 使用正式证书链。诊断构建可以从构建目录中的 `p4-ca.pem` 嵌入公开测试根证书，仅用于保留的测试站点。已配对手机的 Android 测试程序提供确定性字节、静音音频和证书异常场景。设备验证 TLS 握手并计算内容摘要。射频与内存表现需通过实机配对验证。
