**English** | [简体中文](README_ZH.md)

# power_service

Polls the registered power backend for battery and charging information and
optional interrupts, caches a snapshot and publishes it over the event bus.

## Public API

Public header `include/power_service.h`:

- `power_service_register_power_ops()`: registers the board-level ops table
  before initialization (`get_info` required, availability and IRQ polling
  optional).
- `power_service_init()` / `deinit()`: starts or stops the sampling worker.
- `power_service_suspend()` / `resume()`: suspends or resumes sampling around
  standby.
- `power_service_get_snapshot()` copies the cached sample. When the sample and
  `battery_current_valid` are both valid, `battery_current_ma` is positive into
  the cell and `battery_power_mw` is the rounded magnitude of cell power.
  A measured zero current is valid.
- `power_service_get_info()`: copies the most recent valid power information,
  including optional PMU charge phase, system/VBUS voltages and die temperature,
  and the hardware-confirmed `battery_full` bit.
- `power_service_refresh()`: asynchronously requests a fresh basic and gauge
  sample without doing I/O in the caller. `config.observe` runs on the worker
  without service locks for every basic result, including errors.
- `power_service_battery_enable(active)` / `power_service_get_gauge()`: while a
  battery page is visible, requests 1 s basic and 5 s extended sampling;
  accelerated sampling stops while the screen is off. Optional `read_gauge`
  reads one word per worker iteration, with independent validity bits per
  completed pass. Without gauge support `supported` is false. An invalid cell
  clears all readings. Background gauge sampling runs every 30 s and data
  expires after 60 s.
  A nonzero `gauge_design_mah` makes the worker check design capacity on
  every pass. A missing or different value sets `profile_mismatch` and
  invalidates remaining and full capacity, health, cycles and time estimates.
  A matching design capacity permits a different learned full capacity.
  With `gauge_design_mah` set to zero, the service skips the comparison and
  caches successful design capacity readings for up to 1 h.
  Check each value with `power_gauge_valid()` before displaying it.
- `power_service_set_display_mode(mode)` / `power_service_record_wake(reason,
  sleep_us)`: tracks display transitions, suppresses foreground magnetometer
  work while the screen is off, attributes measured sleep time to standby, and
  records wake sources including failures.
- `power_service_begin_idle()` and `power_service_record_idle(sleep_us)`
  mark an automatic idle window. A positive sleep duration assigns the
  window's signed current samples to standby. With zero measured sleep,
  the samples stay in the screen-off statistics. Wake counts are independent.
- `power_service_get_stats()`: copies in-memory statistics for the service
  lifetime, including the ongoing display interval: per-mode duration,
  valid-sample count and signed current average (measured samples only), last
  wake reason, and wake counts.
- `power_service_haptic_request(effect, strength)` /
  `power_service_haptic_busy()`: queues optional motor feedback without waiting
  for hardware and reports motor output plus its settling interval. Strength is
  1–3 and ignored for cancellation; alerts survive standby; unsupported
  hardware, invalid parameters, or paused interaction feedback return an error.
- Publishes the SNAPSHOT_UPDATE, AVAILABILITY_CHANGED, and IRQ subtypes of
  `POWER_SERVICE_MSG`.

## Optional Diagnostics Backend

Boards can register a `diagnostics` callback and a `has_status_led` flag.
Enabling and reading diagnostics return `ESP_ERR_NOT_SUPPORTED` before
initialization or when the callback is absent.

- `power_service_diagnostics_enable(active)` controls Diagnostics sampling.
  `power_service_magnetometer_enable(bool)` controls compass sampling. Both
  requests are idempotent and share worker sampling. Diagnostics limits the
  battery sample interval to one second while visible, independently of
  battery-page accelerated sampling.
- `power_service_get_diagnostics()` copies two magnetic field vectors in µT,
  per-sensor validity flags, `overflow_mask`, the LED capability and
  `sampled_at_us` in microseconds without bus access. Bit i indicates raw
  overflow on sensor i in this sample. Its vector is invalid.
- `power_service_test_output(false)` requests an independent bounded actuator
  self-test with the motor; pass `true` for the LED. Disabling Diagnostics
  cancels queued tests. Requests return `ESP_ERR_INVALID_STATE` while
  Diagnostics is inactive or the worker is paused. An active session without
  the requested actuator returns `ESP_ERR_NOT_SUPPORTED`.

The worker discards samples started before a request change. The
last release or suspension invalidates the cache and clears `sampled_at_us`.
With no IRQ source the worker sleeps until the next basic sample or gauge
word while both requests and battery-page sampling are inactive. A request
change wakes it while running.
Suspension keeps both requests, turns off the outputs and clears both
readings before acknowledging the pause. Output requests are rejected while
paused. Resume restarts sampling if either request remains set.

## Configuration and Dependencies

- Kconfig: `POWER_SERVICE_TASK_STACK` (default 3072).
- `idf_component.yml`: only `idf: ">=5.0"`.
- CMake: `REQUIRES event_bus`; `PRIV_REQUIRES mt_log esp_timer`.
- At runtime the telemetry period, IRQ poll period, and task priority come
  from `power_service_config_t` plus the registered ops table.

## State and Concurrency

- Singleton; pinned worker task, mutex, critical section, and event group.
- Snapshot reads never access the PMU; IRQ edges are published as
  non-coalesced events.
- Haptic effects and output self-tests are queued to the worker without waiting
  for hardware.

## Test Boundary

- `tests/host` exists and covers the snapshot cache, availability edges, and
  the IRQ path, diagnostic sampling and output requests, both handoffs,
  registration without a diagnostics backend, and pause/resume, plus gauge
  caching/validity, refresh and observer handling, and battery-page sampling.
- The host does not cover PMU I2C, the interrupt line, or the actual battery
  electrical characteristics.
