[English](README.md) | **简体中文**

# nv_storage 宿主测试

该套件直接编译模块当前的 `src/nv_storage.c` 与 `src/nv_storage_blob.c`，仅替换 FreeRTOS
和 ESP-IDF NVS port。覆盖生命周期、失败重试、键边界、标量事务、Blob 默认值与校验、失败
原子性，以及并发 load、registration、deinit 和回调重入。

Blob 加载必须保持以下不变量：`load_begin` 先置 `LOAD_ACTIVE`，并用首次获取 registry
mutex 等待已经进入的注册操作；锁释放后 registry 保持冻结，因此 load 可直接遍历
`s_blobs`。回调执行期间不得持有 registry 锁；registration、重复 load 与 deinit 重入必须
立即返回 `ESP_ERR_INVALID_STATE`，标量 NVS API 仍可使用。

从仓库根目录运行：

```sh
cmake -S layers/middleware/components/nv_storage/tests/host \
    -B /tmp/mt-nv-normal -G Ninja -DNV_STORAGE_SANITIZER=none
cmake --build /tmp/mt-nv-normal
ctest --test-dir /tmp/mt-nv-normal --output-on-failure

```

`NV_STORAGE_SANITIZER=address` 或 `thread` 选择 sanitizer profile；每个 profile 使用独立
构建目录。

在 x86_64 上，CTest 以 `setarch -R` 关闭测试进程的 ASLR，避免 ThreadSanitizer 启动时的
地址映射冲突。
