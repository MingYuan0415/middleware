[English](README.md) | **简体中文**

# ble_runtime

`ble_runtime` 通过 `ble_runtime_port_get()` 唯一拥有 ESP-IDF BLE 主机生命周期。
该端口在 ESP32-S3 和 ESP32-P4 上使用 NimBLE，在 ESP32-S31 上使用 Bluedroid BTDM。
它提供 GAP 接纳、广播、静态 GATT 数据库、Device Link 1.1 和 Stream v1 传输、
数字比较（Numeric Comparison）以及持久 bond 存储的协调。其他组件通过其公共 API 访问。

`device_link_service` 任务拥有产品策略：120 秒本地配对窗口、用户确认命令、
状态事件、蓝牙启用以及本地 bond 撤销。主机回调保留以连接为限定的事实
（connection-qualified facts）并唤醒该所有者。它们不直接更新 LVGL，也不直接
发布应用事件。

## 宿主生命周期

产品服务在每次服务初始化时准备链路引擎和所有者回调，蓝牙关闭启动时也一样。
启动 GATT 时接入传输层，保留操作记录和 Wi-Fi 快照。

在 NimBLE 端口上，`ble_runtime_host_port_t` 注入 init/start、配对闸门同步、
peer 存储重置、stop 与 deinit。宿主同步在允许广播或配对之前审计已恢复的 NVS 记录。
stop 在专用 worker 上运行，并带有有界确认。超时会保留同一 worker 与每一项资源，
直到其结果与 host 退出均被确认。部分 SDK deinit 失败会保持锁存直到重启，
因为 SDK 拆除无法重试。ESP32-S31 上的 Bluedroid 端口遵循相同的端口契约。

NimBLE 的 `ble_link_timer` 任务负责 indication 截止时间、保留 peer 清理、本地撤销以及
已接受/已拒绝 ACL 的终止。绝对义务存储在其命令队列之外，因此一次丢失的唤醒
提示不会丢弃工作。干净关闭会关闭接纳与广播、穿过一次 host 队列屏障、排空
全部保留义务，然后在退出前穿过第二道屏障。

ESP32-S31 的 `bt_link` 任务处理广播命令、CoC 收发、indication 超时、连接恢复和待处理的
绑定清理。它在链路锁外等待绑定删除，以便 BTC 投递完成事件。
Bluedroid 会跟踪被拒绝的 ACL 直至断开。为发现遗漏的断开事件，端口每 30 秒
检查一次本地链路表，关闭期间每秒检查一次。仅当查询返回 `ESP_ERR_NOT_FOUND`
时才据此结束会话。CoC 关闭请求投递失败时每隔 50 毫秒重试，最多投递三次。
投递成功后等待断开回调，已接纳通道等待 12 秒，被拒绝通道等待 2 秒。超时或重试耗尽后关闭当前 ACL。

## 连接身份

异步工作携带 `ble_link_operation_identity_t`：

```text
{generation, flow_id, token, kind, conn_handle}
```

断开、重置、MTU、加密、订阅、TX 完成、终止与清理路径都会校验适用的字段。
陈旧的 generation 或被复用的连接句柄无法退役更新的 ACL。在 NimBLE 端口上，
CONNECT 与最终 ENC_CHANGE 路径都会读取当前 NimBLE 描述符，使身份解析与加密事件
无论回调顺序如何都能收敛。

连接 generation 与接纳预留 token 在整个设备启动周期内跨 SDK 重启单调递增。
零被保留；计数器耗尽时拒绝新连接，而不是复用某个身份。

数字比较确认 token 同样在整个启动周期内递增，跨服务初始化、重置与 ACL 变更。
分配不会发布提示或唤醒其所有者；发布是独立步骤，因此宿主可以在暴露之前安装
确切的提议。耗尽会拒绝新分配，而不覆盖待处理的确认。

NimBLE 的 CONNECT、MTU 与订阅回调在端口锁下捕获限定事实，并在释放锁后同步应用。
服务提交可以获取端口锁，但宿主回调绝不在持有该锁时进入服务。早期的
MTU/CCCD 事实不要求加密，命令接纳仍要求既有的 bond 传输安全。Bluedroid 每次访问
CCCD 前都校验已认证的连接代次，并从已验证的手机记录恢复订阅。两个端口在重复
CONNECT 时都保留已协商的 MTU、CCCD 接纳与活动 TX。新 ACL 从 MTU 23 开始。

安全归约器区分已恢复的 bond 与由当前 ACL 创建的 bond。数字比较开始时，新配对
成为未提交的候选。已验证的 Secure Connections、MITM、16 字节 bond 是 v1 的
持久绑定边界；授权成功后它被提交并在断开后保留。取消、重置或断开只为已开始
但从未到达该边界的全新配对保留清理。格式错误或窗口不合格的 bond 会被删除，
其 ACL 被终止。

## Device Link 1.1 GATT

Device Link 1.1 服务提供两个特征。

- `command_rx`：已认证的 Write Request。
- `server_tx`：已认证的 Indicate，CCCD 值为 `02 00`。

两个特征均使用已绑定的 LE Secure Connections 传输认证。

产品在 host 启动前通过 `ble_runtime_set_weather_location_handler()` 注册处理函数。
Device Link worker 保留请求，在传输锁外提交位置，新 ACL 无法收到上一连接的响应。
清理绑定时，先清除位置再开放接纳。

首选且必需的 ATT MTU 为 498，产生 495 字节的特征值。每次 Write 包含一个完整
的 v1 帧；没有应用层分片重组。路由闸门在分派应用工作之前检查加密、已验证的
SC/MITM bond、CCCD 状态、尺寸以及唯一未完成的 indication。所有者在排队的
工作执行之前立即重复当前连接与 `server_tx` CCCD 检查，因此关闭 indication
不会启动一个结果没有返回路径的 Wi-Fi 操作。ATT 安全错误对客户端保持可见，
以便其发起配对。在 Bluedroid 上，订阅和持久化失败也会以 ATT 错误返回。

TX 调度器允许一个 indication 在途。超过两秒绝对截止时间后，调度器退役对应的操作。
Bluedroid 在复用属性句柄前关闭 ACL。拥塞的 indication 保持原有两秒 ACK 期限，
`BUSY` 按失败处理。NimBLE 保留原始回调墓碑，直到迟到的完成事件
或 ACL 拆除将其消耗。这防止
一个没有应用 token 的完成去确认一个复用了相同 handle 元组的新 indication。
在该元组释放前，命令写入返回 indication 待确认的 ATT 错误，工作任务保留
待主动发送的帧。队列深度不改变协议规定的 ATT 值上限（495 字节）。

服务在输出之前冻结 generation、handle 与非复用 flow；调度器分配完成 token。
SENT 不是终态结果。匹配的确认、错误、超时或拆除会恰好退役该 flow 一次。
同步提交失败只拒绝仍归其所有的选定 TX，包括输出前的失败与输出期间的重入
完成。

选择一个普通状态会消耗待处理槽位，而不是后续更新。帧在途时重复 pump 不提交
任何内容；较新的观察会合并进最新的待处理状态，并在旧帧被确认或拒绝后保留。
失败的终态/ACK indication 保留操作记录以供 GET_OPERATION/ACK 恢复；失败的
ACCEPTED 绝不启用终态事件。

## Device Link Stream v1

每条 ACL 通过认证后，读取独立的 Info 特征以获取版本、PSM 和能力位。
读取 Info、写入 Stream Consumed 和接纳 LE L2CAP 面向连接的通道（CoC）
均要求当前连接已加密、已认证，且具备使用 16 字节密钥的 Secure Connections 绑定。
在 NimBLE 端口上，S3 默认接纳两条 CoC，P4 默认接纳一条。Bluedroid 端口使用
`CONFIG_BT_BLE_L2CAP_COC_MAX_CHAN`。当 `CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM` 或
`CONFIG_BT_BLE_L2CAP_COC_MAX_CHAN` 至少为 2，且文件与网络处理接口均已注册时，
Info 设置能力位 8。支持该能力的手机可在同一条已认证 ACL 上通过 PSM 0xef
分别打开一条文件 CoC 和一条网络 CoC。宿主最多接纳两条通道。诊断会话独占传输。

宿主按收到完整 OPEN 请求的顺序处理握手。未收齐的请求不占用任何用途。
用途冲突时返回 BUSY，直至先前通道分离且工作任务结束。工作任务创建失败也返回 BUSY。
每条通道独立计算 20 秒的握手期限，其中包括发送响应的时间。握手后连续 60 秒没有数据
进展就会结束对应会话。成功的 OPEN 响应在就绪后立即发送，与连接间隔无关。
拒绝响应立即发送。关闭一条通道时另一条仍可运行，ACL 断开会中断两条通道。

运行时在 `ble.stream.id` 中为已提交的绑定保存随机生成的
16 字节标识。恢复绑定时复用此标识。升级缺少标识的旧绑定时，运行时创建标识并请求
发送 Service Changed。本地撤销同时清理标识和绑定。加载或保存失败时拒绝 OPEN。
只有成功响应携带绑定标识。

在 NimBLE 端口上，`ble.stream.db` 记录引入 Network Control 后的数据库版本。
升级时，运行时将已存储的 Service Changed 订阅复制到新句柄，请求重新发现服务，
并保留原有的流绑定标识。本地撤销时一并清除数据库版本。
Bluedroid 端口在对端确认 Service Changed 后更新已有绑定的 `ble.stream.db`。
缺少确认或保存失败时保留流绑定标识，等下次认证时重试。

OPEN 请求用两个字节指定版本和用途。20 字节的响应依次包含状态、版本、
16 字节的绑定标识和小端序的 16 位流标识。每次 OPEN 成功时分配新的非零流标识，
回绕时跳过零和仍在使用的标识。拒绝时两个标识均清零。对端 MPS 为 23 时，一个 SDU 即可容纳响应。

CoC 双向均传输连续字节。OPEN 后，若提交下一个 SDU 会使下行未确认数据超过
128 KiB，发送任务就暂停提交。协议栈接收 SDU 时计入全部字节，包括协议头和尾部。
即使接收后暂缓发送，也只计一次。手机通过 Stream Consumed（GATT Write Request）
报告累计读取字节数，按 64 KiB 的正整数倍上报，可合并多次进度。写入值按小端序
依次编码 16 位流标识和 64 位累计字节数。回调校验 ACL 句柄和连接代次，
只更新指定流的计数。每条通道独立维护下行窗口、接收信用和发送暂停状态。
共享调度任务每轮为每条就绪通道尝试提交一个 SDU。缓冲区紧张时，每次提交成功后
优先调度下一条通道。格式错误或超出已发送字节数的报告会被拒绝。过期或重复报告会被忽略，
不延长空闲期限。

共享任务等待事件，或等待最近的 OPEN（20 秒）、空闲（60 秒）、关闭、通知或重试期限。
下行窗口满时等待 Stream Consumed，已交给协议栈的暂缓发送包等待解除暂停事件。
发送信用不足、内存不足或发送忙时，各通道按 2、2、4、8、16 毫秒依次退避，之后
每 20 毫秒重试。仅当两条通道都缺少发送内存时才对齐重试时间。通道分离时汇总
定时和事件唤醒次数、重试原因及等待时长。

通过 [device_stream_network.h](include/device_stream_network.h) 在宿主启动前注册网络接口。
注册后 Info 设置能力位 4。Network Control 支持经过认证的读取、写请求和通知。
读取和通知返回相同的 27 字节快照，通知要求 ATT MTU 至少为 30。
宿主合并快照，每隔 750 毫秒重发仍在等待的请求，发送失败后等 100 毫秒再试。
Bluedroid 在 1 秒内未收到发送完成事件时也会重试。
恢复订阅后，任务通过链路事件等待授权和足够的 MTU。CoC 接纳和 NETWORK OPEN
均要求已订阅、ACL 代次已获授权且共享有效。流工作任务将流借给网络接口，
在读写和状态变化时检查共享代次。取消订阅、失去授权或停止宿主时撤销网络访问权限。
结束网络共享时立即终止读写，优先由手机关闭 CoC。设备在至少 750 毫秒后仍未收到关闭通知时，才主动断开该通道。

[device_stream.h](include/device_stream.h) 提供文件传输接口。

| 接口 | 行为 |
| --- | --- |
| `device_stream_set_file_handler()` | 在宿主启动前注册回调和调用方持有的上下文。传入 `NULL` 可禁用文件会话。宿主在线或仍有会话或工作任务时返回 `ESP_ERR_INVALID_STATE`。 |
| `device_stream_read()` | 在缓冲区容量内返回可用字节。一次读取可以只取出一个 SDU 的一部分。出错时接收计数为零。 |
| `device_stream_write()` | 成功表示全部数据已按序入队。超时或关闭时，前缀可能已经入队。 |
| `device_stream_close()` | 中止会话，唤醒阻塞的读写，停止提交待发数据。 |

会话工作任务在回调期间借出流和绑定标识。需要断点续传时应复制标识。
一个读者和一个写者可并发运行。读写超时以毫秒计，零表示轮询。
回调返回前应等待辅助任务结束。正常返回后，对端可读完输出再关闭通道。
ACL 断开或宿主停止会中断读写并返回 `ESP_ERR_INVALID_STATE`。停止流程等待
I/O 调度任务退出。此时回调可能仍在收尾，上下文须保持有效直至回调返回。
收尾期间的新文件会话收到 BUSY。

在 NimBLE 端口上，回调管理通道缓冲区和信用额度。私有内存池按配置为每条通道
保留两个 mbuf，分别用于接收和暂停中的发送。每条已接纳的通道在 PSRAM 中分配
24 个接收槽。OPEN 成功后启动栈大小为 10 KiB 的工作任务。当同时启用
`CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM` 和 `CONFIG_SPIRAM_XIP_FROM_PSRAM`
时，会话任务栈与共享 I/O 任务的 3 KiB 栈都放入 PSRAM。其他构建使用内部栈。
参考目标将 GATT 服务和特征定义、UUID 及 Device Link 命令工作槽放入外部 BSS。

Bluedroid 端口按 `CONFIG_BT_BLE_L2CAP_COC_INIT_CREDITS` 分配 PSRAM 接收槽，
Mosaico 默认为 24 个。每个完整的 SDU 消耗一个信用，含 OPEN。部分读取时，
读完最后一个字节才释放接收槽。剩余信用降至窗口的一半或更少时，接收端
按已释放的槽数归还信用，每批至少四分之一窗。信用耗尽时，释放一个槽即可恢复。
发送前检查可用 ACL 包是否多于两个，为 ATT 流量留出余量。每次提交后等待
对应通道的 TX_UNSTALLED 事件再发送下一个 SDU。

本地 CoC MPS 为 247 字节。发送 SDU 的有效载荷上限取 245 字节、
对端 MTU 和对端 MPS 减去 2 字节三者中的最小值。按请求的链路数据长度，245 字节的
有效载荷加上 2 字节的 SDU 长度字段和 4 字节的 L2CAP 头，正好占满一个 251 字节的
数据包。认证后两种端口均请求 251 字节的 DLE，NimBLE 还指定 2120 微秒。
首选 PHY 由中心设备决定。

## 链路观测与恢复

Bluedroid 在收到 SDK 事件时记录连接参数、数据长度、PHY 和 ATT MTU 的变化。
以下详细无线链路摘要由 NimBLE 端口提供。

接纳连接（`link`）和参数更新
（`update`）时，INFO 日志记录连接代次、句柄、连接间隔（微秒）、外设延迟、
监督超时（毫秒）及事件状态。查询连接描述符失败时省略参数值。断开或复位时，
`link summary` 汇总完整原因码、连接时长、首次观测到 ATT 活动、交换 MTU、认证和
控制就绪的时间，以及当前和曾经出现的业务活动位、本次开机以来的恢复计数。
ATT 观测涵盖特征访问、固定承载 MTU 和订阅写入。`link radio` 分开记录 DLE 请求结果
与实际收发长度、时间及 PHY。未观测到的值以 `-1` 表示。开启诊断时，DLE、PHY
或连接参数变化还会触发采样，每十秒最多一次，无需定时唤醒。

仅在配对窗口外重连的已绑定设备可进入认证恢复。宿主执行前复核句柄、连接代次、
安全状态、配对、清理和服务状态。认证成功即取消监测，MTU 不足或未订阅指示
均不会触发断开。宽限期结束后最多提交三次断连，失败后分别等待 250 毫秒和 1 秒。
已受理或正在处理的断连等待控制器事件。NimBLE 在 10 秒未确认时记录故障，
保留物理连接状态。Bluedroid 在重试次数用尽或 10 秒未确认时关闭接纳并重试断开。
清理绑定时保留符合条件的快速重连请求，冷却时间从控制器确认快速广播启动时起算。
恢复与快速广播的冷却时间跨连接生效。

`CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS` 默认关闭。在调试构建中启用后可进行
回显、上传、下载和双向传输，尾部携带 SHA-256 和内部堆信息。该选项独立于显示诊断。

## 数字比较

NimBLE 配置为 DisplayYesNo、bonding、MITM、仅 Secure Connections、16 字节
密钥，以及 ENC 加身份密钥分发。只接受 `BLE_SM_IOACT_NUMCMP`。端口记录当前
ACL handle 与一个 epoch，获取服务 token，并唤醒 Device Link 所有者，且不记录
六位数值。

在 NimBLE 端口上，本地接受/拒绝会校验确切的 token 并调用 `ble_sm_inject_io()`。宿主拥有一个
提议/应答槽位：在既有提议或其应答墓碑仍存活时拒绝新的 passkey 提议，而不是
替换该元组。排队的超时与失效会恰好退役旧的服务提示一次。成功消耗待处理动作；
失败仅当 handle 与 epoch 未改变时才恢复它。断开、重置、窗口关闭、不支持的
passkey 动作以及 SMP 失败会清除本地待处理状态并唤醒所有者，使 Setup 页面
依据新的状态 generation 隐藏或恢复其控件。

重复配对绝不替换已验证的已存储 bond。仅当设备可绑定且不存在持久 bond 时，
才允许对不完整材料重试。因此绑定替换必须走本地撤销流程。

## 广播

管理器将慢速非可绑定与快速可绑定租约归约为一个目标。符合条件的监督超时、
链路层响应超时或已确认的本地认证恢复断连，可以临时提高公开广播频率。
在 Bluedroid 上，对端通过认证后因控制器报告 MIC 校验失败而断连，也可触发快速广播。
此时保持不可配对，快速窗口结束后恢复慢广播。连接、暂停、复位或撤回租约
会取消临时提速。配对窗口有独立的截止时间。

`bindable` 是内部控制
状态：即使它不在空口上序列化，其状态转换也会重启广播并同步配对闸门。编码器
只输出 Flags、完整的 128 位 Device Link 服务 UUID 以及可选的缩短本地名称。
编码器拒绝超过 31 字节传统广播上限的负载。两种端口均使用公开地址。
Bluedroid 通过扩展广播 API 配置传统可连接广播，以 `0x1a` 标志声明可同时使用
LE 和 BR/EDR。经典蓝牙耳机搜索与手机发现各自独立启停。

START 与 STOP 操作携带非零 generation。只有当前转换的完成可以变更管理器状态；
陈旧完成是空操作。广播任务在唤醒服务所有者之前提交每个结果，因此空闲所有者
无需另一个 GAP 事件就能发布已完成的物理状态。失败会保留确切的 action 与
generation 并采用有界指数重试，所有者等待最近的绝对截止时间，而不是周期性
轮询。

只有 CONNECT、DISCONNECT、SYNC、RESET 与广播生命周期事件会进入广播消费者，
并在管理器应用后唤醒所有者。TX、MTU、安全与订阅事件不产生广播唤醒提示。

## 配对闸门与存储

未绑定 peer 只有在本地窗口打开时才能配对。已验证的已绑定 peer 可以在窗口之外
重连。配对闸门占用覆盖清理、被拒绝的 ACL 终止、排空与撤销；仅当窗口被请求
且无剩余占用时，有效配对才会启用。在必须的清理仍被保留期间，GAP 接纳关闭。

在 NimBLE 端口上，Peer 清理会验证 OUR_SEC、PEER_SEC、CCCD 及适用隐私记录的移除。
在本次 host 运行内，存储写入与恢复错误是粘滞的；持久化失败后，RAM 镜像中的缺失
不能退役一次清理。本地撤销与恢复出厂使用带日志的整库重置，并且只有在持久 NVS
与 RAM 镜像均为空之后才重新打开广播。两个端口均使用 `ble_revoke_journal`，即
`nv_storage` 中带版本的 `ble.revoke` blob。`begin` 持久化意图，`pending` 对格式
错误的 blob 采取 fail-closed，`end` 只在验证为空的清扫之后清除它。撤销请求只排队
host 核心工作；Device Link 在声明完成之前确认日志不存在。标记仍存在时，下次轮询
会收到主机重试耗尽的错误。`begin` 会重写格式错误的标记，
包括大于当前版本的 blob。

NimBLE 的构建固定所需的 ESP-IDF v6.1.1 行为，包括
`MYNEWT_VAL_BLE_RESTART_PAIR=0`。`scripts/check_idf_assumptions.sh` 验证此处
使用的 GAP、GATT、ATT、SM、store 与 host 事件源码假设。

### ESP32-S31

Bluedroid BTDM 端口将单个手机绑定保存为使用 16 字节密钥、经过认证的 Secure
Connections MITM bond。接纳前要求本地 `ble.phone` 身份与密钥摘要同 SDK 记录匹配，
并恢复 CCCD 标志。配对由 Numeric Comparison 确认把关。BR/EDR 密钥归
`bt_headset_service` 所有。首次启动时端口使用 `ble.revoke` 日志迁移旧的 NimBLE
bond，只清除旧 bonding 命名空间以及与手机绑定的流和天气数据，并持久保存
`ble.repair` 直至完成全新配对。

在 ESP32-S31 上，根构建只为 IDF 的 `btc_task.c` 引入
`main/mosaico_btc_dispatch.h`。Bluedroid 6.1.1 的 LE CoC 请求与 HCI 完成事件
在 BTU 任务中串行修改同一发送队列。BTU 在上线前校验 Device Link PSM，
把接收的 SDU 所有权移交给 BTC。投递失败或排队后的写入失败时关闭对应 CID。
若对端初始信用为零，BTU 在经典蓝牙发送队列之外暂存一个 SDU，直到首个信用到达。
应用回调仍在 BTC 任务上执行。
根构建还为 `l2c_main.c` 引入 `main/mosaico_coc_credit.h`，只处理 Device Link 的 PSM。
IDF 6.1.1 在应用通知接收就绪或 SDU 分片中途耗尽信用时，会一次归还所有累计信用。
适配层单独回收续传分片的信用，保证当前 SDU 能完成接收，同时保留已有 SDU 占用的槽。
信用报文分配失败或报文无法加入 ACL 发送队列时，`main/mosaico_coc_tx.h`
关闭受影响的 Device Link 通道。
GATT 或 CoC 的连接、断开事件分配失败时，`main/mosaico_btc_transfer.c`
使用预留空间将事件送入同一 BTC 队列。

## 宿主测试

从本组件目录运行：

```sh
cmake -S tests/host -B /tmp/mt-ble-runtime -G Ninja \
    -DBLE_RUNTIME_SANITIZER=none
cmake --build /tmp/mt-ble-runtime
ctest --test-dir /tmp/mt-ble-runtime --output-on-failure
```

`BLE_RUNTIME_SANITIZER` 也接受 `address` 与 `thread`。该测试集覆盖生命周期、
GATT 注册表与闸门行为、GAP 接纳、广播负载与收敛、TX 信用/完成/墓碑、
indication 截止时间、清理容量与栅栏、数字比较策略、粘滞存储防护、会话安全
状态以及固定的 IDF 假设。`test_ble_link_delivery` 演练真实的
GATT/service/engine/scheduler 扫描投递与保留结果恢复；
`test_ble_nimble_link_events` 用真实生产辅助函数演练捕获/应用锁屏障、陈旧 ACL、
早期 MTU/CCCD 以及广播反馈/恢复。
`test_ble_wifi_recovery` 将产品事件消费者、适配器、事件总线、GATT、service、
engine 与调度器一起运行。它覆盖同 handle 重连下的断开/重置、陈旧断开的隔离、
完整保留扫描结果与 ACK 退役、不可变终态重试、蓝牙关闭的 worker 截止时间，
以及服务重启时的桥接排空与恢复。其 fake host 在 stop 时关闭 ACL，并在蓝牙重启
之间保留 GATT 注册；SDK 回调与射频硬件仍在此 harness 之外。
这些辅助函数不模拟 `ble_nimble_port.c` 或 SDK 的全部内容。在 x86_64 上，当
`setarch` 可用时 CTest 会为 TSan 禁用 ASLR。

NimBLE 流测试运行时通过 Python 3 读取 `contracts/device_link/` 下的 Stream 和 Network 标准向量，
使用 OpenSSL libcrypto 计算 SHA-256。测试在 NimBLE、存储和 RTOS 的模拟边界上
运行 GATT 注册表、流适配器、会话工作任务及诊断逻辑，验证对端 MPS 分别为
247 和 39 字节时，发送的 SDU 分别达到 245 和 37 字节。测试还检查 Info、
MPS 为 23 时的 OPEN、Stream Consumed 授权及校验、窗口耗尽和恢复、重试计数、
缺少消费报告时的超时、10 MiB 双向传输样例、摘要和尾部字节、绑定恢复、
原生信用耗尽、陈旧连接代次、超时、关闭和重启后的内存池复用。
网络用例覆盖订阅迁移、通知重试、接纳、两条逻辑连接及实际网络接口的连接代次失效。
单通道和双通道测试均检查能力位条件。双通道测试还覆盖分段 OPEN 竞争、诊断独占、
工作任务创建失败、独立窗口、通道分离后的恢复，以及共享缓冲区紧张时的交替提交。
宿主模拟 ACL 授权决策和缓冲区所有权。SDK 的实际信用
传递需要硬件验证。

`test_device_stream_window` 使用同一模拟传输层验证 Bluedroid 接收策略，
覆盖信用归还重试与双通道背压。
`test_ble_bluedroid_adv` 覆盖迟到的 START 回调，并验证恢复广播前会重试失败的 STOP。
`test_ble_bluedroid_stream` 以模拟 SDK 回调驱动 Bluedroid CoC 适配层，
覆盖接纳、ATT 容量预留、信用计数、关闭重试，以及已接纳和被拒绝的通道无法关闭时请求断开 ACL。
`test_ble_bluedroid_store` 覆盖迁移、中断后继续清理、
密钥和身份匹配、重新配对提示及订阅持久化。
`test_ble_bluedroid_port` 覆盖端口和 GATT 事件处理。`test_ble_bluedroid_host`
使用模拟 SDK 检查注册、SDU 所有权、信用归还及 Service Changed 确认。
main 的宿主测试覆盖 BTU 派发、分配失败与分片接收信用。
SDK 回调时序、断电后的持久化、射频行为和 Android 互操作性需要在硬件上验证。
