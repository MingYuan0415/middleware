**English** | [简体中文](README_ZH.md)

# weather_service

Background weather fetch, cache, and immutable-snapshot service covering the
location, current, hourly, daily, and alert datasets.

## Public API

Public header `include/weather_service.h`:

- `weather_service_init()` / `deinit()` / `suspend()` / `resume()`: lifecycle
  and standby.
- `weather_service_set_network_ready()` supplies route readiness and generation.
  A ready edge or new generation starts a location session and invalidates
  stale work. Each location or dataset request has a 12-second budget.
  `network_service` selects the transport. Phone sharing requires HTTPS and
  a trusted clock. Private HTTP endpoints are Wi-Fi only.
- `weather_service_request_refresh()`: requests one user-initiated refresh,
  limited by the local and upstream Retry-After. If standby has paused
  Wi-Fi and no phone route is available, a scheduled refresh or accepted
  manual request asks Wi-Fi to reconnect. HTTP waits for a ready route.
- `weather_service_notify_time_changed()`: asks the worker to re-evaluate
  snapshot freshness after time synchronization.
- `weather_service_get_status()`: small status snapshot.
- `weather_service_set_phone_location()` persists or clears the phone point.
- `weather_service_snapshot_acquire()` / `snapshot_release()`: reference-counted
  acquire or release of the immutable full snapshot.
- `weather_service_display_acquire()` also accepts a previous-location flag.
  Release every acquired snapshot with `weather_service_snapshot_release()`.
- `weather_service_is_available()`: whether the public API is available.
- `weather_service_alert_window()` uses UTC seconds. A warning becomes active
  at its start time (or issue time if absent) and ends at its expiry time.
- `weather_service_alert_summary()` returns each phase in dataset order, the
  active count, a borrowed pointer to the first active warning and the next
  transition time (`next_change`, zero if unknown). The count excludes cancelled
  and expired warnings and datasets marked unavailable, stale or expired.
- Publishes the SNAPSHOT subtype of `WEATHER_SERVICE_MSG` (coalescible UI
  notification).

## Phone location

`weather_service_set_phone_location()` commits the WGS84 point in hundredths of a
degree under `weather.point` in NVS. The point survives disconnect and reboot
without expiration. An identical point needs no write. CLEAR, loss of the
binding and factory reset erase the point. Startup restores it before HTTP.

The location request and all four weather requests use the same
`X-MT-Location-Latitude`, `X-MT-Location-Longitude` and `X-MT-Location-Provider`
headers. The provider is `android`. Without a point the server infers location
from IP. Weather replies with the same nonempty location key fill missing
city, district and region fields for the session. Once a phone location has
both a city and a key, subsequent weather requests include
`X-MT-Known-Location-Key`. The server skips reverse geocoding only on an exact
key match. The location request, IP requests and requests without a city
omit this hint.

Changing the point cancels in-flight work. The worker coalesces automatic phone
updates for up to five minutes. An accepted manual refresh fetches the latest
point immediately and consumes the pending deadline. The local manual interval
and upstream Retry-After still apply.

Until the new reading arrives, display consumers can
pass a non-null flag to `weather_service_display_acquire()`. When the flag is
true, show only the previous place and current conditions and label them as
previous. Forecasts and alerts use only the new location. Phone snapshots stay
in RAM. The service releases the previous reading and notifies displays on
CLEAR, replacement, or when the reading is more than six hours old measured
from `current.meta.fetched_at`, even offline. Invalid or future fetch times
also expire the reading. Acquired references remain valid until released.

The v3 A/B disk cache holds only IP snapshots. Startup with a phone point skips
cache loading. The first IP write recovers the sequence if necessary. Reads
try the newest header first, validate one payload at a time and fall back to
the other slot. Cache failures leave online refresh available.

## Configuration and Dependencies

- Kconfig: `WEATHER_SERVICE_TASK_STACK_SIZE` (default 8192),
  `WEATHER_SERVICE_MAX_RESPONSE_BYTES` (default 262144).
- `idf_component.yml`: `idf: ">=5.5"`, `espressif/cjson: "^1.7.19"`.
- CMake: `REQUIRES event_bus`;
  `PRIV_REQUIRES nv_storage nvs_flash mt_log esp_http_client esp_timer mbedtls espressif__cjson freertos heap`.
- At runtime it is supplied by `weather_service_config_t` (server URL, device
  token, cache directory, refresh period, `allow_private_http`).

## State and Concurrency

- Singleton; worker task, lifecycle mutex, state mutex, and event group.
- Public calls are admitted only while the lifecycle is ready; teardown closes
  admission, waits for in-flight callers, and rejects new calls until cleanup
  completes. `deinit(timeout_ms)` uses one total deadline across lifecycle
  acquisition, state acquisition, caller quiescence and worker shutdown. A
  timed-out deinit retains cleanup-pending ownership and the next deinit retries
  final release instead of reinitializing over live resources.
- Snapshots are shared through acquire/release reference counting; the state
  machine covers unconfigured, waiting-for-network, locating, updating, ready,
  degraded, auth error, rate-limited, suspended, and error.
- Each network cycle carries a lifecycle epoch and session identity. A response,
  parse result, cache completion, status write, or event from an older cycle is
  discarded instead of committing into a resumed or reinitialized service.
- `fetched_at` records device receipt time. Local expiry deadlines run without a
  network refresh, including while connectivity is unavailable.
- The worker sleeps until a notification or the next location, refresh, retry
  or expiry deadline. Status reads compute `retry_after_seconds` from the
  monotonic deadline. Countdown changes alone do not publish events. Idle
  wakeups and pending phone updates need no snapshot allocation.

## Test Boundary

- `tests/host` covers phone point persistence and clearing, name enrichment,
  the optional location key, manual refresh during coalescing, previous reading
  expiry and ownership, worker waits, idle allocations, corrupt A/B slots and
  online recovery from cache failures.
- Host coverage includes async HTTPS polling and cancellation, private HTTP
  mode selection, response/parse lifecycle races, offline expiry, and device
  receipt timestamps. Cancellation interrupts an active connected client;
  generation invalidation also suppresses DNS/TCP/TLS pre-connect completions
  that IDF cannot cancel before `HTTP_STATE_CONNECTED`.
- The host does not cover real HTTPS/TLS, DNS, positioning, or upstream API
  behavior.
