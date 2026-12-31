**English** | [简体中文](README_ZH.md)

# MicroTech Middleware

This repository provides the general-purpose ESP-IDF service components of the
MicroTech firmware. The components are mostly singleton services and cover
logging, event dispatch, NVS, time/RTC alarm, Wi-Fi, weather, power sampling and
IRQ, IMU, audio, board storage, and system light sleep. Each component
declares its own minimum ESP-IDF version in `idf_component.yml`; this project
builds with ESP-IDF 6.1.x.

## Components

| Component | Responsibility and current state | Key dependencies |
| --- | --- | --- |
| `mt_log` | Wraps ESP-IDF log levels at compile time per file `DBG_LVL`, falling back to the Kconfig global cap `MT_LOG_DEFAULT_LEVEL` when undefined | none |
| `event_bus` | Fixed-capacity, thread-safe publish/subscribe bus supporting two dispatch contexts, publisher task and UI worker | `mt_log` (private) |
| `nv_storage` | Manages the default NVS partition, provides a scalar K-V API and fixed-pool Blob registration/validation/default fallback | `freertos`, `nvs_flash`, `mt_log` (private) |
| `app_storage` | Per-application file storage under an injected root: strict names, CRC-protected envelopes, `fsync` + `rename` replacement and interrupted-temp recovery | `freertos`, `vfs` (private) |
| `power_service` | Samples the board power backend through the ops table, polls optional interrupts, caches snapshots, publishes state/IRQ events, and exposes optional diagnostics for two magnetic sensors, a motor, and the V1.0 LED | `event_bus`; `mt_log`, `esp_timer` (private) |
| `imu_service` | Periodically samples the QMI8658C adapter, caches a three-axis snapshot with sequence, and publishes state/interrupt events | `event_bus`; `mt_log`, `esp_timer` (private) |
| [`battery_service`](components/battery_service/README.md) | Applies saver and alert preferences, keeps a 24-hour trend and seven days of display and app usage | `power_service`, plus private storage, chore, timer, time and platform services |
| [`compass_service`](components/compass_service/README.md) | Pairs cached IMU and magnetic samples for six-face calibration, tilt compensation and dual-sensor magnetic bearings | `esp_timer`, `heap`, `imu_service`, `power_service` (private) |
| `audio_service` | Manages board PCM and external playback, volume, mute, and PA lifecycle under an exclusive lease | `bsp`; `freertos`, `mt_log` (private) |
| `camera_service` | Triple-buffered preview, 320x480 RGB565 on P4 and 480x480 RGB565 on ESP32-S31 ESP-Mosaico | `bsp`, `freertos`, `heap`, `esp_driver_ppa` (private) |
| `photo_service` | Photo indexing, image decoding and PNG saves (SD on P4, `DCIM` on internal MicroTech media on ESP32-S31) | `freertos`, `heap`, `sd_storage_service`, `vfs`, `espressif__libpng`, `espressif__esp_new_jpeg` (private) |
| `sd_storage_service` | Board-neutral mount owner for one storage volume through board-level mount adapters, without binding to SDSPI/SDMMC implementations. Exposes phase/generation snapshots, capacity queries, and formatting, and coordinates consumers with generation-validated ACCESS/SESSION/MAINTENANCE usage rights | `freertos`, `mt_log` (private) |
| `file_service` | Dedicated worker executes asynchronous storage control and UTF-8 file browsing; 4 sessions, 16-entry batches, PSRAM-first bounded pool at init, slot reference queue, copied results, deletion with generation/revision and maintenance confirmation | `sd_storage_service`; `fatfs`, `freertos`, `heap`, `mt_log` (private) |
| `timer_service` | Tracks countdown, stopwatch laps and focus phases on monotonic time and provides thread-safe snapshots and completion callbacks | `esp_common`, `freertos` |
| `recorder_service` | Exclusive recording audio session and WAV files on the mounted volume; dedicated worker performs recording, playback, deletion, and finalize; scanning holds ACCESS, recording/playback hold SESSION, capacity, generation, and content revision all come from the storage service, and the UI only reads the cache | `audio_service`, `sd_storage_service`; `esp_timer`, `mt_log` (private) |
| `system_pm` | Serially executes peripheral sleep hooks, ESP32 light sleep, and wake resume, and manages the CPU maximum frequency lock | `mt_log` and ESP-IDF PM/GPIO/hardware support components (private) |
| `time_service` | Maintains the configured local time zone (product default `CST-8`), RTC/calendar alarm bridging, clock trustworthiness, and system-level asynchronous SNTP sync | `event_bus`, `nv_storage`, network stack, etc. (private) |
| `connectivity_manager` | Owns Wi-Fi policy, saved profiles, bounded automatic recovery, single-target manual connections, foreground preemption and standby. The radio starts lazily. Idle and recovery windows limit unconnected radio time. | `event_bus`; `nv_storage`, `wifi_service` (private) |
| `wifi_service` | Single-radio asynchronous execution layer; serially handles scan, connect, disconnect, and radio suspend, and does not persist STA credentials | `event_bus`; ESP-IDF Wi-Fi/network components (private) |
| `ble_runtime` | Sole low-level owner of the BLE host (Bluedroid on S31, NimBLE on S3/P4), static GATT, GAP/ADV, Device Link 1.1 transport, immutable async identity, and TX/deadline scheduling | `bt`, `device_link`; `nvs_flash`, `nv_storage`, `freertos`, `mt_log` (private); `esp_hosted` on P4, `bt_headset_service` on S31 |
| [`bt_headset_service`](components/bt_headset_service/README.md) | S31 headset discovery and connection history, A2DP Source for music and AVRCP Target controls | `event_bus`, Bluetooth, audio, music, storage and audio effects |
| `device_link_service` | Serially owns the binding window, Numeric Comparison confirmation, app state, and the factory-reset startup gate | `ble_runtime`, `device_link`, `connectivity_manager`, `wifi_service`, `event_bus`, `nv_storage`; `nvs_flash`, `freertos`, `mt_log` (private) |
| `factory_reset_service` | Holds the versioned factory-reset journal; reboots only after the marker is persisted, and clears the marker after all reset domains and the advertising precondition converge | `nv_storage`; `mt_log` (private) |
| `onboarding_service` | Persists the first-boot onboarding state (PENDING / DEFERRED / COMPLETED) through `nv_storage` | `nv_storage`, `nvs_flash` |
| [`device_link_network`](components/device_link_network/README.md) | Multiplexes phone TCP connections over authenticated Stream and owns receive windows and channel requests | `ble_runtime`, FreeRTOS |
| [`network_http`](components/network_http/README.md) | Owns the ESP HTTP client and device-side TLS transport for phone requests | `device_link_network`, ESP HTTP client, mbedTLS |
| [`network_service`](components/network_service/README.md) | Selects Wi-Fi or authorized phone sharing per HTTP request and tracks route generations | `network_http`, `time_service`, ESP HTTP client |
| `weather_service` | Restores a phone location from NVS or uses IP inference. Publishes immutable snapshots, computes alert phases and caches IP results in A/B files. | `event_bus`, NVS, HTTP, cJSON, FreeRTOS, heap |
| `music_service` | Owns QQ Music QR login, personal/recommended/collected playlist catalog, song URL/lyrics/cover acquisition, a bounded editable playback queue, and MP3/AAC/FLAC streaming playback through the exclusive `audio_service` lease; publishes immutable snapshots and a small player status | `event_bus`; HTTP, cJSON, esp_audio_codec, esp_new_jpeg, NVS, audio_service, time_service and FreeRTOS (private) |
| `chore_service` | Single background chore worker: any task may submit one-shot or periodic jobs (fixed slot pool, cooperative cancellation, no catch-up after suspend), used for short bounded work that is inconvenient to run on the GUI worker or in the calling context; LVGL calls and long blocking are forbidden | `mt_log`, `esp_timer`, `freertos`, `heap` (private) |
| `device_link` | Device Link 1.1 fixed-binary codec and single-slot operation engine; independent of the Bluetooth host | none |

## Directory Layout

Each `components/<name>/` is an independent ESP-IDF component: `include/` is
the public API, `src/` is the internal implementation, `CMakeLists.txt`
declares the build dependencies, and `idf_component.yml` declares the minimum
IDF version. Configurable services carry a `Kconfig`; each component's
`tests/host/` holds its standalone host suite where one exists.

## Integration and Initialization

Add the component directory before `project()` in the application top-level
`CMakeLists.txt`:

```cmake
list(APPEND EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/path/to/middleware/components")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
```

Consumer components declare the services they need through `REQUIRES` or
`PRIV_REQUIRES`, for example:

```cmake
idf_component_register(SRCS "app.c" REQUIRES connectivity_manager event_bus)
```

Build dependencies do not initialize the runtime. `mt_log`, `nv_storage`, and
`event_bus` should be initialized during single-threaded startup; call
`power_service_register_power_ops()`, `imu_service_register_imu_ops()`,
`time_service_register_rtc_ops()`, and `sd_storage_service_register_mount_ops()`
respectively before the services start. The init of Audio, SD, IMU, Power, Time,
Connectivity, and System PM all take typed configuration;
`audio_service_init()` directly takes the committed `bsp_audio_ops_t`, so it
must be called after `bsp_init()` succeeds. Before starting Wi-Fi, prepare
ESP-NETIF and the default event loop, then call `connectivity_manager_init()`;
the manager holds the single long-lived `wifi_service` session internally.
Production code must not initialize or control `wifi_service` on its own.
Re-initializing with the same configuration is idempotent; a different
configuration while active returns `ESP_ERR_INVALID_STATE`. Stop the publishers
and wait for accepted work to drain, then deinit in reverse order. `event_bus`
is a process-lifetime singleton; its deinit is only safe after every publisher
and the UI dispatcher have stopped.

## New Service APIs and Events

- `imu_service`'s board-level table requires `read` and may provide
  `is_available`, `configure`, `set_enabled`, and `poll_interrupt`.
  Initialization uses the runtime `sample_rate_hz` for both the hardware ODR and
  the worker period. The public API supports init/start, stop/deinit,
  suspend/resume, cached `get_snapshot`, and synchronous `read`.
- `audio_service_init_config_t` provides PCM, initial volume, mute, and PA
  together; `audio_service_get_config()` returns the currently effective PCM
  format. Consumers first call `audio_service_acquire()` to take a
  RECORD/PLAYBACK/MAINTENANCE lease, then read/write with the lease; release
  only accepts the current token, and a mismatch does not stop DMA. Leases
  survive suspend, and deinit returns `ESP_ERR_INVALID_STATE` while any lease
  exists. The service publishes no event bus messages.
- `sd_storage_service` manages one volume for `file_service`. Waveshare S3 and
  P4 use removable SD at `/sdcard`. Mosaico uses the independent MicroTech
  NAND volume at `/media`. The application data partition at `/data` is separate.
  The storage adapter provides mount/unmount/is_mounted. Ordinary
  `init/start(config)` never formats. Destructive recovery requires an explicit
  `sd_storage_service_recover_and_mount(config, expected_generation)`.
- Media faults are treated as "confirmation" rather than unmounting on a single
  failure: `sd_storage_service_usage_report_fault()` accumulates a count first,
  and only when no media access succeeded between two consecutive reports
  (capacity query, content change, formatting, remount) does it set `faulted`
  and advance the generation. A single transient timeout (preemption, poor
  contact, clock change) therefore does not escalate into "storage card not
  mounted", and the user does not need to remount manually.
- `power_service`'s board ops require `get_info` and may provide availability, IRQ polling, and diagnostics. Where provided,
  `poll_irq` returns the consumed latched status. A non-zero status is published with `POWER_SERVICE_MSG_SUB_TYPE_IRQ` and
  `power_service_irq_event_t`. This edge event uses flags `0` and is not overwritten by `EVENT_BUS_PUBLISH_FLAG_UI_LATEST`.
  Telemetry snapshots still update on their own period. AXP2101 uses this IRQ path, while ESP-Mosaico uses BQ27220 without
  AXP IRQ. Optional diagnostics cover two magnetic sensors, a motor, and the V1.0 LED. See [power_service](components/power_service/README.md).
- `time_service`'s RTC table requires the alarm capability to be either
  entirely absent or fully provided as configure/disable/get_status/clear/
  poll_interrupt. `time_service_alarm_*` manages repeating UTC calendar alarms;
  the worker polls the active-low RTC_INT on a fixed 100 ms period and publishes
  `TIME_SERVICE_MSG_SUB_TYPE_RTC_ALARM` sequence events with flags `0`.
- `connectivity_manager` is the sole owner of Wi-Fi profiles and the scan-first
  bounded connection cycle. The radio starts on demand. Device Link saves a
  network through `request_save_profile()`. CONNECT starts a separate operation.
- `device_link_service`'s worker is the logical owner of ACLs, Numeric
  Comparison confirmation, `command_rx`/`server_tx` delivery, and cleanup
  obligations. Production queues and TX completions wake through task
  notifications; the worker waits for the nearest absolute deadline and sweeps
  on every loop exit. All late events are filtered by
  `{generation, flow_id, token, kind, conn_handle}`. A locally enqueued revoke
  does not mean completion; the worker keeps advertising suspended until the
  revoke journal disappears and keeps advancing on a 100 ms period.
- provisional/orphan/replacement cleanup is retained by the owner with
  100/200/400/800/1000 ms backoff, and ports merge on the physical target with a
  fixed `4 + 1 overflow` capacity to avoid loss when the queue is full. Pending
  cleanup rejects new ACLs. Terminal cleanup blocks writes and retries
  termination on the host. Advertising resumes after cleanup has
  drained. Peer-store deletion uses a single explicit delete, per-type readback,
  and a full host-run sticky error, so a persistence failure cannot be passed
  off as success by RAM absence in the same run; deinit preserves revoke/cleanup
  obligations through a fixed-point drain across a double host barrier.
- `ble_runtime`'s TX scheduler covers queued, in-flight, and pending-delivery
  completions with a fixed `queue_depth + 1` credit, and each successful
  submission produces exactly one terminal state. A failed ADV START/STOP
  retains a generation-scoped obligation and backs off at
  100/200/400/800/1000 ms; ordinary window cancellation uses notification
  wakeups that are unaffected by the ADV queue capacity. The pairing gate's
  requested-open is independent of the cleanup/rejected/revoke/drain holds, and
  the effective open holds only when the hold mask is empty; a rejected ACL
  closes the gate first inside the CONNECT host callback and then retains the
  termination obligation.
- Device Link 1.1 uses LE Secure Connections Numeric Comparison; binding
  replacement clears the bond locally before pairing again. `SET_CREDENTIALS`
  only persists and does not connect.
- `time_service_set_network_ready()` is a non-blocking level notification.
  System SNTP starts once per preferred Wi-Fi period and stops immediately after
  the first successful update; going offline and standby also stop it, and after
  wake it waits for Wi-Fi to reconnect and obtain a new IPv4 before syncing. The
  app's "sync now" may issue one additional request while online; closing the
  page does not cancel the system request.
- `weather_service` starts a location session on route generation or position changes.
  The server's `location_key` identifies the lookup scope. A new scope refreshes
  current weather before other datasets. Only IP snapshots reach the disk cache.
  See [weather_service](components/weather_service/README.md) for retention.
- `chore_service` jobs are short bounded callbacks: they run on a single worker,
  serially; `run` must poll the cancellation token and return promptly, and must
  not call LVGL, issue synchronous HTTP, or wait indefinitely. After a
  successful `submit` the argument ownership transfers to the service, and
  `release` executes exactly once on the worker after completion, cancellation,
  or shutdown; `cancel` is cooperative silent waiting (returning guarantees
  `release` has run) and rejects self-calls from the worker. Periodic jobs are
  scheduled at a fixed delay from the completion instant, are not caught up
  while suspended, and are caught up at most once immediately after wake.
  `suspend`/`resume` follow the repository PAUSE/RESUME handshake (rollback on
  timeout), and the whole transaction is serialized by an independent lifecycle
  lock, preventing opposite commands from merging and acks from overwriting each
  other; shutdown wakes in-flight suspend/resume waiters with the STOPPED bit
  and does not deadlock. The job class APIs may be called from any task and are
  safe against a concurrent `deinit`: the process-lifetime admission gate closes
  atomically first and drains in-flight calls, a new instance reopens admission
  with a new epoch and continues the monotonic slot generation, and old handles
  never point at the new instance; only init and concurrent deinit require the
  caller to serialize. In sleep coordination this service suspends first and
  resumes last.
- `camera_service_init(ops)`/`camera_service_deinit()` are called by the
  runtime (the BSP ops table must outlive deinit); `camera_service_start()`/
  `camera_service_stop()` are called by UI and must not overlap lifecycle calls.
  `camera_service_get_capabilities()` reports the expansion connector, mirror
  support, fill light and polling intervals. The capture rate determines the
  polling schedule. The UYVY converter supports mirroring and the BSP's
  optional `set_light` operation enables flash.
  On P4 the worker crops the central 640x960 area of each 1280x960 RGB565 frame and
  averages each 2x2 block per channel to produce a 320x480 preview. P4 uses
  blocking PPA scaling on packed input and falls back to software for padded
  rows or unavailable hardware. Three PSRAM slots allow the worker to scale
  while one frame is borrowed and another is ready. Only the latest ready
  frame is retained during ordinary preview. ESP-Mosaico uses the same three
  slots. Its input is 640x480 packed UYVY, cropped centrally to 480x480,
  rotated 270 degrees counterclockwise then vertically reflected, and converted
  from BT.601 limited range to a 480x480 RGB565 preview via blocking PPA or CPU
  fallback. `camera_service_set_mirror` toggles horizontal mirroring on S31,
  and `camera_service_request_flash` instructs the S31 worker to light one shot,
  skip two frames and keep the illuminated preview until the UI borrows it.
  The returned `view.flash` flag identifies that frame. `camera_service_suspend`
  pauses capture for shutdown while preserving any borrowed preview.
  `camera_service_resume` restarts a parked worker if shutdown is cancelled
  or times out. An interrupted flash exposure ends the stream and requires a
  fresh session so rollback cannot repeat the pulse.
  In the LVGL timer context, start with a zeroed `camera_preview_t` (`{0}`) and
  call `camera_service_acquire_preview(session, &view)`, pass the same `view`
  back to swap frames (a borrowed view stays valid on `ESP_ERR_NOT_FOUND`), and
  return it with `camera_service_release_preview(session, &view)`. Deinit never
  force-releases a borrowed slot: on stop/borrow failure it keeps the session and
  returns the error so runtime stop can block and retry before BSP release.
- `photo_service_relative_path()` validates a visible image filename and builds
  its volume-relative path under `PHOTO_DIRECTORY`. The photo service accepts
  one background job at a time. Saves copy the
  preview and acquire a SESSION lease. Loads acquire an ACCESS lease.
  `photo_service_retain()` takes another reference to a completed job, and
  poll results stay valid until the last reference is released. The worker
  releases the media lease before publishing the result. An accepted save
  continues after release. The encoder expands RGB565 to RGB888 one row at a
  time. The worker writes the lossless PNG to an exclusive
  temporary file, syncs and closes it, publishes it under an unused name such as
  `DCIM/IMG00001.PNG`, then advances the content revision. Numbering wraps
  after 99999. ESP-Mosaico saves the 480x480 PNG in `DCIM` on the internal
  MicroTech volume. The album scans only visible files directly in `DCIM`, in
  descending modification time order with descending bytewise name as the
  tie-breaker. Exact-name loads validate the index generation and revision,
  fit the requested dimensions and avoid a directory walk.
  `photo_service_load_exact()` checks the same generation and revision and
  requires matching source dimensions. On a mismatch it returns a job result
  with `ESP_ERR_INVALID_SIZE` and the original dimensions when representable,
  before decoding pixels.
  Saves return the published name and volume version. It accepts PNG and
  baseline JPEG (`.jpg`/`.jpeg`/`.png`, case-insensitive) with names up
  to 255 bytes.
  Decode limits are 4 MiB per file, 2048 per axis and 2,097,152 pixels.
  Large images scale down proportionally and small images keep their size.
  When both dimensions halve, non-interlaced opaque 8-bit RGB PNGs use
  the same 2x2 RGB565 averaging as the camera preview.
- `recorder_service` accepts recording, playback and deletion commands
  asynchronously. Its worker holds a single maintenance lease for a batch
  and rechecks the original volume generation and revision before each removal.
  Recording or playback main loops
  must not be submitted to `chore_service`; Chore is only for short, clearly
  bounded indexing, capacity, and metadata tasks.

Display TE sync is not part of the middleware service API. The BSP exports the
GPIO13 rising edge, the selected SPI frequency (40 MHz by project experience;
80 MHz is an out-of-spec experiment), 4 data lines, and the current 16 bpp
physical parameters through `bsp_display_port_t.te`; `layers/app_manager`
enables TE sync when `te.enabled` is true and adds the adapter defaults of
13/1 ms and a 66% refresh window. The current S3 profile has TE disabled.

## Configuration

Kconfig keeps only static resource budgets: Event Bus 24 subscribers, 8 pending
UI batches and 320 B payload, NVS blob pool 16, IMU/Power stack 3072, Time stack 3072,
Connectivity stack 8192 and queue 8, Wi-Fi stack 4096 and queue 16, System PM
stack 4096, Weather stack 8192 and maximum temporary response 256 KiB, Chore
stack 4096 and job capacity 8. The sampling rate, polling period, task
priorities, PCM, mount point, time zone, and SNTP server are all passed in at
runtime by the root `app_product_config_t`. Factory-reset boot first clears the
Wi-Fi profiles, boot state, App Manager preferences, and built-in App state;
after the data partition mounts, `fs_storage_wipe_data()` empties all
application data files under `/data` (weather cache, etc.; the external SD card
is not erased), then in gated mode it clears Device Link authorization,
bond/CCCD, and volatile state, and pre-acquires the slow lease while advertising
is suspended; once the global marker is cleared, only the advertising pause is
lifted, and then the platform and network may continue booting. Before the
marker is cleared, any failure in a persistence, erase, or advertising
prerequisite step aborts this boot; after clearing, a failed physical START is
retried by the ADV owner with bounded backoff. `SYSTEM_PM_DEVELOPMENT_MODE` is
the root product development gate, defined in `main/Kconfig.projbuild`. After
changing Kconfig run
`idf.py reconfigure && idf.py save-defconfig && idf.py build`.

## Concurrency and Resource Boundaries

- `event_bus` APIs are task-context only and do not support ISR. At most 24
  subscriptions, 8 pending UI batches, and 320-byte UI payloads. Publisher callbacks run
  synchronously and UI callbacks run asynchronously; unsubscribing is not a
  silent barrier, and publishers must still be stopped and UI work drained
  before destroying `user_data`.
- `EVENT_BUS_PUBLISH_FLAG_UI_LATEST` is only for overwritable state snapshots
  and must not be used for edge, command, audit, or counting events. Event
  payloads are only valid during the callback.
- `nv_storage` exclusively owns the default NVS partition lifecycle after a
  successful init. Keys are at most 15 bytes, and the Blob registration pool
  holds 16 entries; registration data buffers and callbacks must stay alive
  until a successful deinit. Blob loading freezes the registry, but no lock is
  held while callbacks execute.
- Connectivity public requests are non-blocking admission operations, and a scan
  snapshot keeps at most 5 records; SSIDs are limited to 32 bytes; personal
  network passwords are limited to 64 bytes (contract boundary, 1..64 all
  accepted, physical association failure is left as the operation result). The
  `wifi_service` public interface is reserved for the manager and low-level
  tests. The suspend, wait, I/O, or deinit interfaces of Connectivity, Wi-Fi,
  Weather, Time, Power, IMU, Audio, SD, Chore, and System PM may block, and
  lifecycle calls must be serialized by the upper layer. `chore_service` job
  callbacks themselves run on the worker and may call other service APIs there,
  but they must return promptly and respect each service's context restrictions.
- `system_pm` accepts 1 to 4 unique GPIO wake sources with the same active level.
  One input can use digital GPIO wake. The others use RTC EXT1. Wake callbacks should only notify other workers;
  peripheral preparation and resume hooks run in the PM worker, may block, but
  must respect the configured timeouts.
- Light sleep stops the APB/SPI clocks, and the ESP32-S3 SD runs over SPI without
  holding a PM lock, so an in-flight card transfer times out with `0x107` and is
  judged a media fault and unmounted by the storage layer. `recorder_service`
  recording/playback sessions hold SESSION usage rights, so the host app's
  standby admission must reject via `recorder_service_is_busy()` both before
  prepare and before the final commit, not only once at the PM tick admission
  check.
- `SYSTEM_PM_DEVELOPMENT_MODE=y` does not keep USB Serial/JTAG working during
  light sleep; ESP32-S3 hardware does not support that. The mode skips app
  standby while a USB host is connected (the display may still turn off) and
  enables IDF's automatic sleep connection guard; normal light sleep resumes
  after USB is unplugged.
- On the ESP32-S3 board, EXIO3/5/6 go through a TCA9554 and can only be polled
  by the time/power/IMU workers; they cannot be RTC GPIO wake sources. Touch
  wake is not implemented yet and GPIO21 is not registered; the actual wake
  descriptor is still only GPIO0 active-low.

## Host Tests

Requires CMake 3.22+, Ninja, a C11 compiler, and pthread. Pick the affected
component's `tests/host` suite by the impact-surface table in the root
repository's `doc/verification.md`. One ordinary profile example is kept below;
add ASan/TSan only for memory ownership or concurrency changes, matched to the
risk.

Run the NVS suite from this middleware submodule root:

```sh
cmake -S components/nv_storage/tests/host -B /tmp/mt-nv -G Ninja \
    -DNV_STORAGE_SANITIZER=none
cmake --build /tmp/mt-nv
ctest --test-dir /tmp/mt-nv --output-on-failure
```

Run the time service's callback generation gate and port drain barrier suite
when needed:

```sh
cmake -S components/time_service/tests/host -B /tmp/mt-time -G Ninja \
    -DTIME_SERVICE_SANITIZER=none
cmake --build /tmp/mt-time
ctest --test-dir /tmp/mt-time --output-on-failure
```

The time suite also covers non-coalesced publishing, clearing, and retriggering
of RTC alarms. Run the power IRQ worker suite:

```sh
cmake -S components/power_service/tests/host -B /tmp/mt-power -G Ninja \
    -DPOWER_SERVICE_SANITIZER=none
cmake --build /tmp/mt-power
ctest --test-dir /tmp/mt-power --output-on-failure
```

Run the system PM suite (configuration validation, init rollback, standby
cycle, wake reason classification, hook failure, resume cancellation, CPU
frequency lock refcounting, deinit retry):

```sh
cmake -S components/system_pm/tests/host -B /tmp/mt-system-pm -G Ninja \
    -DSYSTEM_PM_SANITIZER=none
cmake --build /tmp/mt-system-pm
ctest --test-dir /tmp/mt-system-pm --output-on-failure
```

Run the chore worker suite (one-shot/delayed/periodic scheduling, pool full,
cooperative cancellation, no catch-up after suspend and timeout rollback, deinit
release, self-call rejection, concurrent cancellation):

```sh
cmake -S components/chore_service/tests/host -B /tmp/mt-chore -G Ninja \
    -DCHORE_SERVICE_SANITIZER=none
cmake --build /tmp/mt-chore
ctest --test-dir /tmp/mt-chore --output-on-failure
```

Run the Device Link 1.1 codec and slot engine suite:

```sh
cmake -S components/device_link/tests/host -B /tmp/mt-device-link -G Ninja \
    -DDEVICE_LINK_SANITIZER=none
cmake --build /tmp/mt-device-link
ctest --test-dir /tmp/mt-device-link --output-on-failure
```

Run the BLE/Device Link runtime and service owner suite (requires exporting
`IDF_PATH` for ESP-IDF v6.1 first):

```sh
cmake -S components/ble_runtime/tests/host -B /tmp/mt-ble-runtime -G Ninja \
    -DBLE_RUNTIME_SANITIZER=none
cmake --build /tmp/mt-ble-runtime
ctest --test-dir /tmp/mt-ble-runtime --output-on-failure

cmake -S components/device_link_service/tests/host \
    -B /tmp/mt-device-link-service -G Ninja \
    -DDEVICE_LINK_SERVICE_SANITIZER=none
cmake --build /tmp/mt-device-link-service
ctest --test-dir /tmp/mt-device-link-service --output-on-failure
```

Both sanitizer options accept `address` or `thread`. The `ble_runtime` suite
also runs fixed ESP-IDF v6.1 internal assumption checks; on failure, review the
NimBLE pairing/store/host-event timing.

Run the factory-reset journal persistence, fault injection, and power-loss
recovery suite:

```sh
cmake -S components/factory_reset_service/tests/host \
    -B /tmp/mt-factory-reset -G Ninja \
    -DFACTORY_RESET_SERVICE_SANITIZER=none
cmake --build /tmp/mt-factory-reset
ctest --test-dir /tmp/mt-factory-reset --output-on-failure
```

Run the audio and SD lifecycle suites:

```sh
cmake -S components/audio_service/tests/host -B /tmp/mt-audio -G Ninja
cmake --build /tmp/mt-audio
ctest --test-dir /tmp/mt-audio --output-on-failure

cmake -S components/sd_storage_service/tests/host -B /tmp/mt-sd -G Ninja
cmake --build /tmp/mt-sd
ctest --test-dir /tmp/mt-sd --output-on-failure
```

Run the camera service host suite (from the repository root). Camera and photo
host suites cover both 320x480 and 480x480 preview sizes.

```sh
python3 tools/agent/mt.py test camera-service --profile address
```

All listed `*_SANITIZER` options (including `BSP_SANITIZER`,
`AUDIO_SERVICE_SANITIZER`, `SD_STORAGE_SERVICE_SANITIZER`, and
`SYSTEM_PM_SANITIZER`) accept `none`, `address`, and `thread`; use a separate
build directory when switching sanitizers. On x86_64, if `setarch` is present,
CTest automatically disables ASLR for TSan tests. QMI8658C, SDSPI partial
rollback, ES8311 board lifecycle, PCF85063 alarm, and AXP2101 profiles are
covered by `layers/bsp/tests/host`; `layers/app_manager/app_core/tests/host`
validates the mapping from BSP TE parameters to adapter TE sync. All hardware
behavior still needs to build with the full project and be verified on hardware
according to risk.

## License

This project uses the [MIT License](LICENSE).
