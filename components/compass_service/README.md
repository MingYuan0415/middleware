**English** | [简体中文](README_ZH.md)

# compass_service

This component pairs cached magnetic and IMU samples, fits a calibration for
each magnetometer and computes a tilt-compensated magnetic bearing.

## Public API and ownership

- The caller enables foreground magnetic sampling through `power_service` and
  owns a zero-initialized `compass_reader_t` per session. Reset the reader
  when changing profiles or starting or ending calibration.
- `compass_service_poll()` reads the `power_service` and `imu_service` caches
  synchronously and checks timestamps against `esp_timer`. Only use the
  bearing when the result is `COMPASS_READING_READY` and the fix is
  `COMPASS_OK`. Retry with fresh samples after a sensor or timing error.
- `compass_sweep_create()` allocates a bounded workspace in PSRAM on the device
  and returns `NULL` on allocation failure. Pass the sweep and a candidate
  profile to the poll call. `compass_sweep_faces()` reports visited faces.
  `compass_sweep_progress()` exposes the retained counts per face and sensor,
  fit status, field scatter, mounting rotation and paired residual.
- Raw overflow invalidates only the affected reading. Each face retains up
  to 12 poses, recycling unpaired samples first. A paired observation can
  replace a matching incomplete pose. When one fit passes and a sensor
  that overflowed still lacks samples, polling gives it 10 seconds to
  recover. At the overall deadline the caller can use
  `compass_sweep_fallback()` to retrieve the currently verified single fit.
  Conflicting or ambiguous fits cannot supply this fallback.
- Each fit needs six faces and at least 30 distinct poses. A single calibrated
  sensor can be used if its peer misses eight consecutive distinct poses or
  fails the field fit on eight consecutive new paired poses while the first
  passes. Ambiguous rotation and conflicting valid fits keep sampling.
  Polling publishes a profile only on `COMPASS_READING_CALIBRATED`. The caller handles
  persistence and releases the workspace with `compass_sweep_destroy()`.
- One caller serializes access to each reader and sweep. Polling runs on the
  caller's task. The service holds no global calibration or sampling state.

## Verification

From the project root, `python3 tools/agent/mt.py test compass-service` checks
sample freshness, calibration, disturbance rejection and heading math.
Axis orientation and accuracy in the assembled device require hardware checks.
See the [middleware overview](../../README.md) for integration.
