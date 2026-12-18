[English](README.md) | **简体中文**

# app_storage

基于平台注入挂载根目录的应用文件存储：负责路径校验、带 CRC 的信封格式、原子替换和中断提交恢复。文件系统挂载生命周期与策略归平台所有，不属于本组件。

## 对外 API

公共头 `include/app_storage.h`：

- `app_storage_init(root_directory)`：复制并去除尾部 `/` 的根路径（1 到 239 字节），创建内部互斥锁，不访问文件系统；再次初始化前必须调用 `app_storage_deinit()`（释放活动状态，内部互斥锁保留复用）。
- `app_storage_write(app_id, key, data, length)`：为应用 ID（1 到 16 个 `[a-z0-9_]` 字符）与 key（1 到 32 个 `[a-z0-9_-]` 字符）保存最多 16384 字节 payload。
- `app_storage_read(app_id, key, data, capacity, length)`：校验信封与 CRC 后返回 payload。缓冲区为 NULL 且容量为 0 时仅查询长度；缓冲区不足时写入所需长度并返回 `ESP_ERR_INVALID_SIZE`，不写部分数据。
- `app_storage_remove(app_id, key)`：删除已存文件及可能存在的临时文件。
- `app_storage_list(app_id, visit, context)`：先恢复临时文件，再对每个合法 key 文件回调一次；回调返回 `false` 时提前结束。

初始化前除 `app_storage_init()` 外的接口返回 `ESP_ERR_INVALID_STATE`；非法名称在拼接路径前返回 `ESP_ERR_INVALID_ARG`。内部锁可重入，因此 `app_storage_list()` 的回调可调用 `app_storage_read()`；回调不得修改正在列出的应用目录。

## 存储格式与失败语义

文件路径为 `<root>/<app_id>/<key>`；根目录、缺失的父目录组件和应用目录在首次写入时
通过 `mkdir` 懒创建。文件由 16 字节头（`"MTAPP1"`、版本 `1`、保留字节 `0`、小端
payload 长度和 CRC-32）加 payload 组成。CRC 为 CRC-32/ISO-HDLC，覆盖版本、保留
字节、长度字段及完整 payload。

写入只使用 `<key>.tmp`：以 `O_CREAT | O_TRUNC | O_WRONLY` 打开，完整写入信封，执行 `fsync`，检查 `close`，最后 `rename` 覆盖 `<key>`。处理短写并重试 `EINTR`；任一步失败都会关闭描述符、删除临时文件并保留旧文件。`read` 与 `list` 遇到遗留临时文件时先校验信封：有效则重命名覆盖正式文件，信封格式错误或 CRC 无效则删除；I/O 或关闭错误会原样报告并保留临时文件。损坏的正式文件不由本组件删除，由 `read` 向所有者报告。

## 测试边界

`tests/host` 直接编译组件源码，使用宿主 FreeRTOS 互斥锁 fake 与故障注入包装，覆盖生命周期与初始化、缺失父目录创建、路径校验与穿越拒绝、读写与大小上限、信封 CRC 与损坏处理、临时文件提升与拒绝、读取长度语义、缺失/只读目录行为、write/fsync/close/rename 失败以及并发访问。不覆盖 LittleFS 闪存行为、真实掉电或 ESP32 目标链接。

可通过仓库封装或直接运行：

```sh
python3 tools/agent/mt.py test app-storage
cmake -S layers/middleware/components/app_storage/tests/host \
    -B /tmp/mt-app-storage -G Ninja -DAPP_STORAGE_SANITIZER=none
cmake --build /tmp/mt-app-storage
ctest --test-dir /tmp/mt-app-storage --output-on-failure
```

`APP_STORAGE_SANITIZER=address` 或 `thread` 需在独立构建目录中选择对应 sanitizer。
