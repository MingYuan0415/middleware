[English](README.md) | **简体中文**

# Device Link 1.1

`device_link` 是 `device-link/v1` 的固定二进制编解码器与单槽操作引擎。GATT、
SMP 与 Wi-Fi 提交位于 `ble_runtime` 和 `device_link_service`。

SET_WEATHER_LOCATION（0x0A）按纬度、经度顺序接收两个小端有符号 16 位整数，单位为
百分之一度。CLEAR_WEATHER_LOCATION（0x0B）负载为空。两者仅返回状态，不占 Wi-Fi 操作槽。

引擎按连接管理器的本地事件序号更新 Wi-Fi 实时状态。即使报文内容相同，序号也会更新。
迟到的结果只完成对应操作，不会覆盖更新的 GET_STATUS 快照或待发送的状态通知。序号仅在设备内部使用。

不可变契约固定项为 `device-link-contract.lock`。

## 宿主测试

从本组件目录运行：

```sh
cmake -S tests/host -B /tmp/mt-device-link -G Ninja \
  -DDEVICE_LINK_SANITIZER=none
cmake --build /tmp/mt-device-link
ctest --test-dir /tmp/mt-device-link --output-on-failure
```

在独立的构建目录中使用 `-DDEVICE_LINK_SANITIZER=address` 或 `thread`。
