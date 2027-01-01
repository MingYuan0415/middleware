**English** | [简体中文](README_ZH.md)

# network_service

Selects an Internet route for each new weather or music transfer. The runtime owns BLE registration, the Wi-Fi policy and service lifetimes.

## Public API

- `network_service_set_wifi()` supplies the IPv4 lease. Zero clears it. `network_service_set_phone()` supplies the authorized sharing and metering levels.
- `network_service_get_status()` copies the current preference. A route or active Wi-Fi address change advances the generation. Metering alone preserves it.
- `network_service_wifi_idle()` allows a pause when Wi-Fi requests have finished and the reassociation interval has expired. `network_service_wifi_parked()` reports a standby pause with no phone route. In that state, consumers waiting for a route can call `network_service_request_wifi()` to allow 30 seconds for reassociation.
- `network_service_acquire()` pins a path. Report each outcome with the acquired snapshot and monotonic milliseconds via `network_service_report()`. Stale completions have no effect.
- `network_request_init()` checks clock quality for HTTPS and creates a `network_http` client on the selected path. On success the caller owns cleanup and borrows the client. On failure it owns no transport. Audio reports validated headers through `network_request_connected()`. After cancellation callers drain, the owner calls `network_request_finish()` once.

## State and Concurrency

Wi-Fi with IPv4 takes priority. Authorized sharing supplies the route during link loss or after two consecutive Wi-Fi transport failures. A response proves transport reachability even when the server returns an error. Certificate, local setup and cancellation failures are excluded. After 60 seconds one new request may validate Wi-Fi while other requests continue through the phone. A successful attempt restores Wi-Fi. An unsuccessful transport attempt starts another delay. Established audio keeps its transport.

A short lock protects policy state. The listener runs after unlock and wakes the runtime worker, which distributes the latest level. Install it before producers start and reset the singleton after all producers and consumers stop.

## Configuration and Dependencies

The device uses `network_http`, ESP HTTP client, the monotonic timer, FreeRTOS and `time_service`. Phone requests require HTTPS on port 443 with a DNS name. The device validates the server certificate and hostname. The product enables custom transport and certificate date checks in shared defaults.

## Test Boundary

The parent project's `tests/connectivity` covers route generations, fallback and concurrent recovery admission. Weather host tests exercise the client wrapper with synthetic responses. Radio scheduling, live TLS and hardware playback require device verification.
