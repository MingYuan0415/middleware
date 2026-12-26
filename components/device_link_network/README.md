**English** | [简体中文](README_ZH.md)

# device_link_network

This component multiplexes phone-backed TCP connections over one authenticated
Device Link Stream. The phone resolves each public DNS name and verifies the
destination address. The caller owns TLS and the choice of route.

## Public API

[device_link_network.h](include/device_link_network.h) exposes a task-context API.

- Call `dln_start()` before starting the BLE host. Supply an availability
  callback and optional UTC and diagnostic callbacks. Registration and worker
  creation failures propagate to the caller. Callbacks run on the control
  worker outside locks and should enqueue longer work.
- `dln_set_route()` publishes the preferred route. An established playback
  connection keeps using its original Stream when Wi-Fi becomes preferred.
- `dln_connect()` opens port 443 with one timeout covering both Stream and TCP
  establishment. It returns an owned handle only on success. For cancellable
  setup, `dln_connect_begin()` returns an owned pending handle immediately.
  `dln_connect_wait()` returns `ESP_ERR_TIMEOUT` while pending. Repeat within
  the caller's deadline or cancel. A peer rejection terminates the request.
  A busy channel returns `ESP_ERR_NOT_FINISHED`, denied destinations return
  `ESP_ERR_NOT_ALLOWED`, and DNS failures return `ESP_ERR_NOT_FOUND`. A terminal
  TCP timeout from the peer returns `ESP_FAIL`.
- `dln_playback_id()` returns the current playback identifier and keeps it
  across transient ACL loss. `dln_playback_begin()` pins a playback
  connection to that identifier. Explicit revocation, a binding change or
  shutdown invalidates it.
- `dln_poll()`, `dln_read()` and `dln_write()` use millisecond budgets. Zero
  polls. A successful read of zero bytes means EOF. Advance by the returned
  count after a partial write. A timeout accepts zero bytes.
- `dln_cancel()` interrupts pending setup and both I/O directions. After all
  callers return, the owner calls `dln_close()` once, including after failed
  asynchronous setup. Normal close drains accepted bytes before FIN. Cancel
  requests RESET. Stop consumers and the BLE host before `dln_stop()`, which
  joins the callback worker and removes the provider.

## Configuration and dependencies

The component uses `ble_runtime`, FreeRTOS and the ESP-IDF capability allocator.
`CONFIG_DEVICE_LINK_NETWORK_MAX_CONNECTIONS` defaults to two and supports up to
four. The S3 target selects four connections. P4 uses two.
The 4 KiB control worker uses PSRAM when external task stacks and PSRAM XIP
are enabled. The connection table uses external BSS on the reference targets.
Each live slot allocates two 16 KiB rings in PSRAM. The Stream worker
uses two frame buffers in PSRAM, each holding a six-byte header, up to 4096
payload bytes and local bookkeeping. Slot or allocation exhaustion returns
`ESP_ERR_NO_MEM`. Only builds with `CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS`
accept the diagnostic command and the exact synthetic name `bench.microtech.test`.

## State and concurrency

The Stream worker owns framing and rotates between ready sockets after each
frame. One reader and one writer may operate concurrently per socket. The
Stream lock precedes the socket mutex. The worker releases the socket mutex
before calling transport I/O. Binary semaphores wake waiters to recheck state
against the original deadline.

All logical sockets share the network CoC. When both peers support capability
8, a file transfer can use a separate CoC. The phone reports Stream Consumed
for each Stream ID independently. Closing the file CoC leaves phone sockets
active. Losing the network CoC interrupts all sockets on that Stream.

A shared pending request lasts until the last waiter leaves, the Stream opens
or the phone rejects it. Losing authorization or sharing ends all sockets.
Each new Stream assigns increasing nonzero IDs and discards late traffic for
retired IDs. A peer FIN allows buffered reads followed by EOF and leaves the
write half available. Each direction acknowledges cumulative DATA consumption
after at least 4096 new bytes. A malformed logical message ends that socket.
Lost framing or a partial frame stalled for ten seconds ends the Stream.

## Test boundary

From the component directory, run the synthetic socket suite with the checked-out
network vectors, Python 3, CMake, Ninja and pthreads.

```sh
cmake -S tests/host -B /tmp/mt-dln -G Ninja -DDEVICE_LINK_NETWORK_SANITIZER=none
cmake --build /tmp/mt-dln
ctest --test-dir /tmp/mt-dln --output-on-failure
```

The sanitizer option also accepts `address` and `thread`. Both socket budgets
exercise partial frames, independent windows, timeouts, cancellation, malformed
traffic, callback dispatch and generation loss. The BLE runtime suite covers
GATT and CoC integration. Peer DNS policy, radio timing and Android cache
refresh require end-to-end checks.
