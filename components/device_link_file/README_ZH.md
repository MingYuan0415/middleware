[English](README.md) | **简体中文**

# device_link_file

File Transfer v1 通过经过身份验证的 Device Link 文件流访问 SD 卡。帧格式和示例见
[protocol.yaml](../../../../contracts/device_link/file/protocol.yaml) 和
[golden.json](../../../../contracts/device_link/file/vectors/golden.json)。
各服务职责见[中间件概览](../../README_ZH.md)。

## 公共接口

在 `file_service_init` 成功后、BLE 启动前调用 `device_link_file_register` 传入配置。
配置包含必填的 `wallpaper_info` 和 `wallpaper_apply` 回调，其中 `wallpaper_apply`
接收裸文件名，空名称表示恢复内置图片，另有一个可选的 activity 回调。文件服务可通过
`defer_mount` 将首次挂载推迟到板级 SD 适配器注册完成后。没有挂载 SD 卡时也能读取
壁纸设置和恢复内置图片。注册
成功返回 `ESP_OK`，缺少回调返回 `ESP_ERR_INVALID_ARG`，主机已运行时返回
`ESP_ERR_INVALID_STATE`。

文件流独占唯一的 CoC 时，可选的 activity 回调在请求获准和工作任务释放文件句柄与
存储租约后分别收到一次非阻塞通知，便于依赖手机网络的后台任务在传输结束后继续。

BLE 停止后，在释放文件服务前调用 `device_link_file_register(NULL)`。该调用最多
等待五秒，直到运行时允许移除处理器。遇到 `ESP_ERR_TIMEOUT` 时保留服务并重试。

经过身份验证的文件流提供 `protocol.yaml` 中定义的壁纸能力，并对外声明
`wallpaper:16` Stream 能力。`WALLPAPER_INFO`、`WALLPAPER_PREPARE`、
`WALLPAPER_APPLY` 和 `WALLPAPER_RESET` 描述照片时钟的请求流程。
`WALLPAPER_PREPARE` 返回供普通 PUT 使用的 generation 和 revision，
`WALLPAPER_APPLY` 通过 `wallpaper_apply` 回调校验并选择已保存的图片，
`WALLPAPER_RESET` 无需 SD 卡即可选择内置图片。壁纸错误沿用现有错误码。

## 配置与依赖

`ble_runtime` 提供认证流和绑定标识，`file_service` 负责浏览、路径校验和请求准入，
`sd_storage_service` 提供容量、租约和卷版本，`mbedtls` 提供 PSA SHA-256。
组件通过 FreeRTOS、能力堆和 FAT VFS 使用任务调度、PSRAM 和文件读写。
每次解析到 GET 或 PUT 请求，`mt_log` 输出一条 `file summary`，记录结果、新传输的
有效载荷字节数、从 READY 发送成功到请求结束的毫秒数及每秒速率。续传时不计已有前缀。
未发送 READY 或起止时间在同一时钟节拍内时，耗时和速率均为零。汇总不含路径和标识。

## 状态与并发

运行时工作任务独占一次事务的文件描述符、哈希状态和 PSRAM 缓冲区。LIST 每批最多
复制 16 条记录，跳过未通过请求路径校验的名称，游标按整批记录推进。外部传输计入
文件服务的忙状态和挂起等待。ACCESS 租约阻止传输期间卸载卷，流读写在存储互斥锁外
执行。录音和播放会话会阻止传输。工作任务在计算哈希和传输过程中检查卷版本。
连接中断时关闭文件描述符并释放租约。

ESP 使用有符号 32 位 `off_t` 时，大小超过 `INT32_MAX`（2,147,483,647 字节）的
GET 和 PUT 请求返回 `TOO_LARGE`。LIST 和 STAT 返回完整的 FAT32 文件大小。

## 传输恢复

在 READY 前校验源文件或前缀，以及在 COMPLETE 前恢复重命名并校验文件时，若哈希
计算持续处理新字节，工作任务约每 15 秒发送一次 `CHECKPOINT(0)`。该心跳不改变
已保存的偏移。PUT 仅在 READY 与首个 DATA 或 FINISH 之间接受重复的 8 字节零偏移
心跳。传输 DATA 时，检查点必须准确确认对应的 256 KiB 边界。

GET 在 READY 前校验文件和已保存的前缀，再对发送的数据计算哈希。PUT 使用 SD 根目录
下的私有目录 `MTXFER`。绑定标识和传输标识共同定位日志，请求路径、大小和摘要标识
文件内容。接收方每满 256 KiB 就同步暂存文件和带校验和的日志槽，再发送确认，文件
恰好在边界结束时也执行这一步。暂停或断连时，若卷仍有效，PUT 在释放租约前将新增的
完整 DATA 帧同步一次。到达文件末尾时须先核对完整摘要。日志同步失败时，接收方尝试
将新槽标为无效，保留上一槽供恢复使用。

重试时重新计算已保存前缀的哈希，截去未确认的尾部。READY 返回的偏移可以位于两个
检查点之间。两个方向的 DATA 帧都以文件起点为基准，最多传到下一个 256 KiB 边界。
从文件末尾恢复时仍需发送 FINISH。

遇到重名时，PUT 在最后一个扩展名前插入从 ` (1)` 开始递增的 ` (n)`。文件名开头的点
不算扩展名分隔符。为同时满足文件名 255 字节和含挂载点的完整路径缓冲区限制，PUT
只截短最后一级文件的主名，尽量保留完整的 UTF-8 字符。若加上后缀和扩展名后连主名的
第一个字符都放不下，PUT 返回 `too_large`。

每次重命名前，PUT 先将后缀编号写入日志。若完整路径对文件名长度有更严格的限制，
也一并记录。重命名会保留已有文件，若此时出现重名，编号继续递增，因此 COMPLETE
返回的路径可能与 READY 不同。恢复和回执重放都根据原始请求和日志记录还原最终路径。
若写入回执时中断，恢复过程会重新校验已重命名的文件。暂存文件和提交回执均无自动
过期机制。CANCEL 仅清理匹配的私有暂存文件和日志，已提交时返回最终路径。

## 测试边界

安装 CMake、Ninja、Python 3 和 OpenSSL 开发头文件后，在项目根目录执行以下命令。

```sh
python3 tools/agent/mt.py test device-link-file
python3 tools/agent/mt.py test file-service
python3 tools/agent/mt.py test sd-storage-service
python3 tools/agent/mt.py test main
```

主机测试使用已注册的处理器、实际服务工作任务和 POSIX 文件，配合模拟流、挂载适配器
以及基于 OpenSSL 的 PSA 替身，覆盖协议向量、分页、访问边界、写入中断、响应丢失、
续传、取消、重名和重启恢复。壁纸路径的主机测试使用模拟的解码和应用回调，文件摘要
和 DCIM 路径校验则针对真实 POSIX 文件执行。FatFs 掉电行为、SD 时序和 BLE 流控需要
在硬件上验证。
