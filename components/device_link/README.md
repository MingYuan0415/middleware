**English** | [简体中文](README_ZH.md)

# Device Link 1.1

`device_link` is the fixed-binary codec and single-slot operation engine for
`device-link/v1`. GATT, SMP, and Wi-Fi submission live in `ble_runtime` and
`device_link_service`.

SET_WEATHER_LOCATION (0x0A) takes signed little-endian 16-bit latitude then
longitude in hundredths of a degree. CLEAR_WEATHER_LOCATION (0x0B) has an empty
payload. Both return a status without occupying the Wi-Fi operation slot.

The engine orders live Wi-Fi status by the manager's local generation, including
updates with identical wire fields. A delayed result completes its own operation
without replacing a newer GET_STATUS snapshot or pending status indication.
The generation stays on the device.

The immutable contract pin is `device-link-contract.lock`.

## Host tests

Run from this component directory:

```sh
cmake -S tests/host -B /tmp/mt-device-link -G Ninja \
  -DDEVICE_LINK_SANITIZER=none
cmake --build /tmp/mt-device-link
ctest --test-dir /tmp/mt-device-link --output-on-failure
```

Use `-DDEVICE_LINK_SANITIZER=address` or `thread` in an independent build
directory.
