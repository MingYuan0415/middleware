[English](README.md) | **简体中文**

# music_service

MicroTech 的 QQ 音乐账号、曲库、封面、歌词与流媒体播放服务。服务独占 QQ
音乐 HTTPS 客户端与音频流；音乐 App 只消费快照，不执行网络、JSON、图片解码
或音频 I/O。

## 公共 API

`include/music_service.h` 提供：

- `music_service_init()` / `music_service_deinit()`、
  `music_service_set_network_ready()`、`music_service_set_time_ready()` 与
  `music_service_retry()`。待机已暂停 Wi-Fi 且手机共享不可用时，重试或尝试登录可请求 Wi-Fi 重连。登录仍需等待路由和时钟就绪。
- 扫码登录：`music_service_login_begin()`、`music_service_login_qr_acquire()`、
  `music_service_login_cancel()`、`music_service_logout()` 与
  `music_service_reset_persisted_state()`。
- 曲库：`music_service_refresh_home()`、`music_service_home_acquire()` /
  `release()`、`music_service_playlist_acquire()` / `release()` 与
  `music_service_lyric_acquire()` / `release()`，并由
  `music_service_lyric_failed()` / `music_service_lyric_retry()` 查询或清除
  已完成的空结果。同一歌曲的待处理歌词请求会去重；空结果保持到调用方重试或
  歌曲切换。
- 图片：`music_service_image_acquire()` / `release()`。服务保留一个小型 LRU
  （播放器封面、歌单封面与账号头像），重新进入页面时复用已解码图片，避免重复
  下载。
- 播放：`music_service_play_playlist()`、
  `music_service_play_playlist_snapshot()`（复用调用方已持有的歌单快照）、
  `play_pause()`、`music_service_set_paused(bool)`（显式暂停与恢复）、`next()`、
  `prev()`、`set_mode()`、`stop()` 与
  `music_service_get_player_status()`。歌曲没有可用播放 URL 时，服务会尝试
  下一条队列项（单曲循环也会前进），最多尝试整个队列；全部不可用时报告
  `NO_PERMISSION`。`seek()` 为保留接口，返回 `ESP_ERR_NOT_SUPPORTED`。
  `music_service_set_output()` 借用静态外部 PLAYBACK 端点，连接期间有效。
  默认输出使用 BSP。输出断开时暂停播放，重新连接后也需手动恢复。
- 队列：`music_service_queue_acquire()` / `release()` 暴露当前播放位置附近
  有界物化窗口；快照携带来源歌单引用、逻辑 `total`、窗口 `offset` 与窗口
  `count`。`music_service_queue_view_acquire()` 按页物化完整逻辑队列视图；
  `music_service_queue_play()` 与 `music_service_queue_remove()` 使用逻辑队列
  绝对下标。逻辑队列上限为 `MUSIC_SERVICE_MAX_QUEUE_TRACKS`，单个物化窗口
  不超过 `MUSIC_SERVICE_MAX_SONGS`。
- `music_service_get_status()` 复制账号状态，包括 `user_id` 以及服务当前已知的
  `user_name` / `user_avatar`。
- `music_service_is_playing()` 是供系统 PM 使用的查询；它覆盖“已接受播放命令但
  流任务尚未启动”的窗口。
- `music_service_get_diagnostics()` 返回 API/音频任务栈水位与 API 队列深度，
  供调试与验收使用。

快照、图片与音频缓冲分配在 PSRAM。所有快照/图片的 `acquire()` 都是引用计数
借用：服务保留自己的引用，`release()` 只减少调用方引用；替换缓存项不会使仍
持有引用的页面失效。服务运行状态、Cookie 罐、命令队列及 API、登录、音频任务栈
也放在 PSRAM。关闭时，服务等待各任务结束工作，再通过 `vTaskDeleteWithCaps`
回收任务栈。

无已存凭证时，首次请求登录才创建登录 worker；有凭证时，服务
初始化期间就创建该任务用于会话检查。登录 worker 同时是账号 worker，串行执行二维码登录与服务端
会话验证，因此探测不会占用目录/播放 worker 任务；HTTP 请求仍共享传输互斥锁。
独立互斥锁串行化凭证变更。运行中每次保存或删除凭证时，调用方创建使用 4 KiB
内部栈的临时 NVS 任务，等待完成并回收任务后再释放锁。保存时在写入前后检查
登录会话，若会话在写入过程中失效则清除该凭证。服务初始化前的恢复出厂设置
直接删除凭证键。音频 worker 在首次播放时创建，通过 `audio_service` 的独占播放
租约接收 PCM。Cookie 状态使用独立互斥锁；清理时会等待活动 HTTP 传输结束。

歌词直接从 JSON 字符串解码，编码长度上限为 256 KiB，临时缓冲按编码长度分配。
快照按非空歌词的有效时间戳数量分配，每个时间戳一条，最多 256 条。

## 登录与曲库

- 微信扫码通过 QQ 音乐 Web OAuth 流程实现。
- QQ 账号扫码通过 `ptlogin2.qq.com`、Graph OAuth 授权和
  `QQConnectLogin.LoginServer/QQLogin` 完成。
- 二维码可能是 JPEG 或 PNG，两种格式都会解码为 RGB565；不支持
  QQ 音乐 App 的 MQTT 登录。
- 凭证保存在 NVS 的 `music_cred` Blob；删除凭证是工厂重置流程的一部分。
- 从 NVS 加载的凭证只作为待验证候选。网络与时间就绪后，服务先发布
  `VALIDATING_SESSION`，使用凭据 Cookie 向
  `fcg_get_profile_homepage.fcg` 校验当前会话，成功后才发布 `READY` 与
  `logged_in`。网络、HTTP、限流与解析失败会退避重试；已知的登录失效 code
  才进入 `AUTH_REQUIRED`。`READY` 期间每十分钟复查；网络就绪边沿与二维码登录
  成功会唤醒验证，重复连接快照不会重置计时。
- 每个账号请求在入队时捕获凭证代次。worker 会拒绝过期命令，网络结果在写入
  快照或改变账号状态前还会再次校验代次。只有实际携带已验证凭证的请求才解释
  鉴权业务码；二维码 code exchange 的失败保持普通登录失败语义。会话失效会
  原子清除凭证、首页/歌单/队列/歌词/图片缓存与待处理账号工作，再进入
  `AUTH_REQUIRED`。凭证保存失败使用 `AUTH_REQUIRED + FAILURE_STORAGE`，与真正
  的登录过期严格区分。
- 凭证加载或登录完成后的下一次首页刷新中，服务通过
  `userInfo.BaseUserInfoServer/get_user_baseinfo_v2` 读取当前账号资料；昵称与
  头像通过 `music_service_get_status()` 暴露，`user_id` 保持为回退身份标识。
  同一凭证的资料成功读取后不再重复；首页快照已缓存但资料缺失时，
  `music_service_refresh_home()` 只排队资料刷新。
- 首页数据合并匿名推荐流、登录用户的自建歌单、dirId 201 的“我喜欢”歌单与
  `CgiGetPlaylistFavInfo` 兼容账号接口返回的收藏歌单。首页在 App 侧边栏挂载时
  按需请求，不在每次网络就绪时预取；歌单详情、歌词与队列请求受公共头文件上限
  约束。dirId 201 的“我喜欢”以 `disstid: 0`、`dirid: 201` 请求，普通歌单以数字
  playlist id 作为 `disstid`。歌单页按引用与 offset 缓存，预取相邻页不会挤掉当前
  正在显示的页面。歌单详情请求遇到瞬时超时或无效响应会重试一次；非空歌单返回
  空页面时按无效响应处理。
- 播放队列是来源歌单的逻辑视图：服务保存歌单引用、逻辑总数以及当前歌曲附近
  的有界物化窗口。播放接近窗口边界时预取服务端下一页；`next`、`prev`、自动
  续播和 `queue_play` 按需拉取缺失页。本地队列移除用位图记录，来源歌单保持不变。
  构建窗口时按来源歌单每首一位复制位图，向上取整到字节。每次请求只取到窗口所需的
  最后一首或服务端单页上限，窗口填满后才写入缓存。
- 曲库解析同时兼容当前字段（`mid`、`file.media_mid`、`dirinfo`）与旧字段
  （`songmid`、`strMediaMid`、`dissname`）；歌曲 URL 请求使用 `CgiGetVkey`
  数组参数和 `media_mid` 文件名，歌词使用 `crypt: 0` 的普通 LRC。请求音质
  不可用时逐级回退到较低音质，并记录实际使用的音质。

## 音频

`network_service` 为每次 API、图片、歌词与 CDN 请求选择当前路由。首选路由改变时，播放沿用原连接。传输错误保留登录凭据。手机共享使用设备端验证的 HTTPS，目标为 DNS 域名的 443 端口。

使用手机共享网络时，`music_stream_source.c` 在独立任务中预取压缩音频，写入
256 KiB 的 PSRAM 环形缓冲区。缓冲区满时，预取任务等待解码任务腾出空间。
首次播放和缓冲耗尽后，解码任务按文件大小和时长估算约 800 毫秒的数据量，
上限为 32 KiB。缺少文件大小或时长时采用 32 KiB。Wi-Fi 直连由音频任务直接读取。

手机网络读取中断或提前结束时，以已写入缓冲区的压缩字节数为断点，在 30 秒内
最多尝试 3 次续传。当前绑定和共享授权须与开始播放时一致。原响应须有可重用的
绝对 HTTPS 地址、强 `ETag` 和有效的 `Content-Length`，使用原始字节编码。
仅接受同一 `ETag` 且 `Content-Range` 与 `Content-Length` 精确匹配剩余字节的
HTTP 206 响应。无法确认资源一致或重试耗尽时，保留当前曲目，等待手动重试。

`music_stream.c` 根据 URL 路径后缀识别 MP3 和 FLAC，忽略查询参数和片段。
`esp_audio_simple_dec` 的解码结果按采样率、声道数和位深映射到 BSP 支持的格式。
若 BSP 缺少对应采样率的 24 位时钟配置，写入前将 PCM 原地转换为 16 位。
`audio_service_write_leased()` 短写时继续写入剩余 PCM，连续无进展时报告播放错误。
在已连接的外部输出路由上，`music_service_set_output()` 可在 PCM 边界将同一曲目切换到
外部 PLAYBACK 端点，同时保留解码器、Wi-Fi 或手机预取以及尚未写完的 PCM。两条路径共用
独占租约、音量与静音策略。曲目自然结束时，工作任务最多等待一秒，让外部输出
播放完缓存的 PCM。暂停、停止或切换输出会中断等待。

显式暂停和恢复直接作用于当前播放请求，可在歌单和歌曲地址加载期间生效。
这些指令会使先前排队的播放切换操作失效。暂停会释放独占音频租约并恢复默认音频配置，保留解码器、待处理的压缩输入和
尚未写完的 PCM。恢复时按原格式重新申请音频租约。预取和解码任务均不调用 LVGL。

## 配置

`Kconfig` 定义 API/登录/音频 worker 栈、命令队列深度与最大 JSON 响应；发布默认
为 API 12 KiB、登录 16 KiB，对应实测峰值约 8.2 KiB 与 10.7 KiB。产品通过
`music_service_config_t` 提供任务优先级与默认音质；发布产品默认请求标准音质
（128 kbps），以改善受限网络下的首次播放启动时间。

## 测试边界

QQ 登录协议解析、凭证语法校验、引用计数快照分配器、流环形缓冲、HTTP range 续传头校验、队列删除状态转移以及队列窗口/分页/移除映射已有独立 host 测试。测试也覆盖凭证写入期间取消、NVS 任务
创建失败与回收、带签名的 FLAC 地址和 PCM 原地转换。命令与路由测试位于
`music_play_request_test.c`，物理路由需要硬件验证。队列视图测试还覆盖跨页过滤、返回数量不足、
请求失败和请求次数上限。模拟器覆盖登录、会话过期、迟到页面清理，
以及待验证和保存失败两类 UI 状态。网络、TLS、NVS、真实服务端验证响应与播放
仍需真实账号或板端验证。Wi-Fi、I2S/DMA、ES8311 与电池行为不在 host 测试范围
内；模拟器真后端是集成辅助，不替代板端音频与功耗测量。
