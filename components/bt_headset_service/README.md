**English** | [简体中文](README_ZH.md)

# bt_headset_service

The module provides classic headset management and music playback integration on the ESP32-S31 shared Bluedroid host owned by `ble_runtime`.

## Public API

`include/bt_headset_service.h` defines `bt_headset_get_status()`, `bt_headset_scan(bool active)`, `bt_headset_connect()`, `bt_headset_disconnect()`, `bt_headset_forget()`, and `bt_headset_is_busy()`. The status snapshot carries the active peer, saved MRU addresses, discovery results, connection state, last error, and the operation that failed.

`include/bt_headset_host.h` provides `bt_headset_host_start()`, `bt_headset_host_stop()`, and `bt_headset_host_reset()`. Reset removes all classic bonds and saved headsets for factory reset.

## Configuration and Dependencies

The build registers this component only for ESP32-S31 and requires `event_bus`. Private dependencies are `bt`, `freertos`, `mt_log`, `nv_storage`, `nvs_flash`, `esp_timer`, `audio_service`, `music_service`, and `espressif__esp_audio_effects`.

`BT_HEADSET_SAVED_MAX` is 5, `BT_HEADSET_NEARBY_MAX` is 12, and `BT_HEADSET_NAME_BYTES` is 64.

## State and Concurrency

One selected audio sink is managed at a time, with manual selection after boot. A single worker serializes asynchronous commands and callback events. `BT_HEADSET_MSG` invalidates snapshots, and readers fetch the current snapshot through `bt_headset_get_status()`. Inquiry can stop while a headset is connected.

When the queue fills, the worker retains the latest source connection state and inquiry completion. Inquiry has a deadline and bounded cancellation retries. After a stop timeout, the next stop waits for the outstanding completion. If source startup timed out, teardown checks the SDK profile state after AVRCP shutdown.

Five MRU addresses persist through `nv_storage`. A2DP Source and AVRCP Target support play/pause, next/previous, volume, and mute for music. Unexpected connection loss retries immediately, after 1 s, and after 3 s. Disconnect, forget, and stop cancel pending retries.

After cancellation, the worker keeps the selected address until A2DP confirms disconnection. It closes a late successful open before accepting another selection. The saved list identifies which classic keys to retain. If removing a key fails, `bond_cleanup_pending` blocks unsaved devices until cleanup succeeds. The worker retries every three seconds while idle and on a new connection request.

External playback uses a lease with the shared gain and mute, resamples PCM to the negotiated SBC rate and channel count (mono or stereo, signed 16-bit), buffers output, and routes only music. A headset pause applies directly to the current play request, including during playlist and URL resolution. A local suspend retains its origin across command timeouts. Losing the headset pauses playback until the user resumes it.

## Test Boundary

`tests/host/CMakeLists.txt` builds `test_bt_headset_list`, `test_bt_headset_link`, `test_bt_headset_media`, `test_bt_headset_pcm` and `test_bt_headset_audio`. They cover discovery and saved devices, connection deadlines and retries, A2DP command acknowledgements and suspend ordering, PCM conversion and ring buffer backpressure, flush and restart.

With `IDF_PATH` set, `test_bt_headset_service` runs the worker with SDK callback types and simulated profile, storage and player operations. It covers startup rollback, late shutdown, queue saturation, missing inquiry completion, failed history writes and removals, pause during loading and remote suspension. The host-test sanitizer values are `none`, `address`, and `thread`. Pairing, audio playback, remote keys and simultaneous phone traffic require a board and headset.
