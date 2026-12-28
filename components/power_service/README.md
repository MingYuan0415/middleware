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
- `power_service_get_snapshot()`: copies the cached snapshot (including
  validity).
- `power_service_get_info()`: copies the most recent valid power information.
- Publishes the SNAPSHOT_UPDATE, AVAILABILITY_CHANGED, and IRQ subtypes of
  `POWER_SERVICE_MSG`.

## Optional Diagnostics Backend

Boards can register a `diagnostics` callback and a `has_status_led` flag.
Enabling and reading diagnostics return `ESP_ERR_NOT_SUPPORTED` before
initialization or when the callback is absent.

- `power_service_diagnostics_enable(active)` changes sampling state, invalidates
  cached samples and cancels queued tests. The worker discards samples from
  before the change.
- `power_service_get_diagnostics()` copies two magnetic field vectors in µT,
  their individual validity flags and the LED capability without bus access.
- `power_service_test_output(false)` requests a motor pulse. Pass `true` for
  the LED. An inactive session returns `ESP_ERR_INVALID_STATE`. An active
  session without an LED returns `ESP_ERR_NOT_SUPPORTED` for an LED request.

With no IRQ source the worker sleeps until the next telemetry sample while
diagnostics are idle. A diagnostics change wakes it. Suspension cancels queued
tests, turns off the outputs and invalidates both readings before acknowledging
the pause. Output requests are rejected while paused. Resume restarts sampling
only if diagnostics are still enabled.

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

## Test Boundary

- `tests/host` exists and covers the snapshot cache, availability edges, and
  the IRQ path, diagnostic sampling and output requests.
- The host does not cover PMU I2C, the interrupt line, or the actual battery
  electrical characteristics.
