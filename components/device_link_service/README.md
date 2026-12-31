**English** | [简体中文](README_ZH.md)

# device_link_service

Device Link 1.1 product policy owner: holds the `ble_runtime` lifecycle, manages
the pairing window, Numeric Comparison local confirmation, the Bluetooth
enablement policy, and bond revocation, and submits Wi-Fi operations to
`connectivity_manager`.

## Public API

Public header `include/device_link_service.h`:

- `device_link_service_init()` / `deinit()`: start or stop the service and the
  BLE runtime (`runtime_port` is required).
- `open_window()` / `close_window()` / `confirm_binding()` /
  `pending_confirmation()`: pairing window and local confirmation; the
  confirmation token must match the one in the status snapshot. Waiting for
  an existing connection to leave expires after five seconds. The two-minute
  window starts only after opening succeeds. A failed close retries on its
  own deadline, independent of the countdown.
- `revoke_binding()`: local bond revocation (journaled, with no over-the-air
  command). The worker clears the persisted weather point after recording the
  revoke intent and retries a failed erase even when Bluetooth is disabled.
  Admission sets `revoke_pending`. A failed journal write leaves the binding
  intact and exposes `revoke_error` for a local retry. A journaled deletion
  completes only after the host verifies the peer store and clears the marker,
  on the next enable if necessary. Disabling Bluetooth retains the last
  verified binding; a disabled cold start sets `binding_unknown`.
- `set_enabled()`: records the latest target; the service worker persists it and
  converges through a bounded state machine, and the status snapshot exposes
  desired/effective/policy_error.
- `release_startup_gate()`: the `FACTORY_RESET_GATED` start-up mode commits
  visibility after the reset domain has been cleared.
- `get_status()`, `is_active()` and `is_busy()` expose service status, the
  pairing window and standby eligibility. Open or deferred windows, active
  connections, radio transitions, cleanup and recovery block manual standby.
  With Bluetooth enabled, a verified bond, a pending revoke or an unknown
  binding state also blocks standby. The screen can turn off while slow
  advertising allows a bound phone to reconnect. Disabling Bluetooth releases
  this requirement even if the bond persists.
- In a status snapshot `client_connected` means an accepted ACL.
  `authenticated` requires encryption, a verified Secure Connections bond
  and a known identity. `control_ready` also requires ATT MTU of at least
  498 and Server TX indications. `recovery_pending` covers the grace period,
  retries and disconnect confirmation. `fast_reconnect` marks temporary
  fast public advertising. `activity_flags` tracks file transfers, active
  network sockets, playback and diagnostics independently.
- `suspend()` rechecks eligibility in the worker and confirms manual standby
  only after the host and controller have stopped. The saved Bluetooth policy
  and peer store survive the temporary stop. `prepare_shutdown()` closes the
  pairing window for explicit shutdown or restart even with a bound phone.
  After either call succeeds or times out, queue `resume()` on wake or
  rollback. The worker restores slow advertising when enabled and honors
  newer settings requests without opening a pairing window.
- `include/device_link_wifi_adapter.h` provides the GET_INFO firmware triple,
  the submission adapter from Device Link operations to `connectivity_manager`,
  and the bridge lifecycle.

On ESP32-S31 the Bluetooth switch controls the shared dual-mode host. Discovery
and active or pending headset connections keep the device awake. A status
snapshot with `repair_needed` prompts the user to pair the phone again after
migration. Phone revocation preserves saved headphones.

## Configuration and Dependencies

- Kconfig: `DEVICE_LINK_SERVICE_TASK_STACK` (default 6144),
  `DEVICE_LINK_SERVICE_QUEUE_DEPTH` (default 8).
- CMake: `REQUIRES ble_runtime device_link connectivity_manager event_bus nv_storage wifi_service`; `PRIV_REQUIRES esp_hw_support freertos mt_log nvs_flash`.
- At runtime the service is configured by `device_link_service_config_t`
  (runtime port, task priority, window duration, start-up mode, firmware
  version and recovery policy). The product supplies 30 s for authentication,
  5 s of grace, 120 s between recovery sequences and 300 s between fast
  reconnects. The service suppresses automatic recovery while pairing,
  revoking, changing radio policy or preparing shutdown.

## State and Concurrency

- Singleton; a static worker task, command queue, mutex, and recursive mutex.
- init/deinit must come from a single owner task; the status snapshot carries a
  monotonic `generation` across service restarts in the same boot.
- GATT/SMP facts are retained by the selected host callbacks, which wake this owner; the
  callbacks never update LVGL or publish application events directly.
- Bluetooth disable, manual standby and a full deinit share the shutdown phase.
  The worker stops advertising, closes the pairing window, blocks new
  connections through a host barrier, clears the
  logical session, waits for disconnection and revoke cleanup, and releases the
  runtime after a second barrier confirms. Normal cleanup waits do not consume
  failure attempts. A failed standby preparation restores the previous policy.
- After a Bluetooth policy timeout or exhausted retries, the worker retains
  unfinished cleanup. Cleanup and wake recovery retry after one second with
  exponential backoff capped at 30 seconds. These retries leave the stored
  policy untouched. A new settings request takes priority and completes any
  outstanding release before restarting the host.
- During deinit, a latched peer-store failure returns an error with the
  host and its obligations retained. Three explicit cleanup errors pause the
  worker and return the error; another deinit resumes cleanup. Pending work
  does not consume that limit. The worker stops and releases the BLE runtime.
  A timed-out caller can wait for the same exit signal on retry. Wi-Fi
  subscription drain uses the remaining deinit budget, capped at one second,
  and retains resources on timeout.
- The Wi-Fi bridge observes the manager before the first radio start. An
  available idle manager can start Wi-Fi on demand even with an inactive
  driver. A radio fault reports unavailable. Storage and internal failures
  remain distinguishable. A deferred terminal matches by operation ID even
  after a newer status, which remains the live snapshot.
- Wi-Fi request enqueue and the BLE/manager operation ID registration complete
  inside the same bridge lock; the publishing thread reads the complete mapping
  and releases that lock before calling the link-service completion interface.
- An ordinary disconnect, host RESET, window close, revoke, or Bluetooth
  toggle does not clear an accepted Wi-Fi operation association; the engine
  keeps the device-scoped record, does not replay the indication automatically
  after a disconnect, and a reconnecting client can query/ACK by the original
  ID.
- Status and scan share a fixed-size immutable terminal slot; a transient
  failure of the completion interface retains the first result and scan list,
  and a repeated/updated event only triggers a retry and cannot rewrite that
  terminal state. A new request replaces the old mapping only after the manager
  admits it successfully. Full deinit detaches the subscription but keeps
  the mapping, pending result, record, deadline and ID allocator. Restart
  seeds GET_STATUS from the current manager, even at generation zero, and
  reconciles cached results by ID without restoring an old Wi-Fi snapshot.
  If the manager is offline
  and no result is recoverable, the operation fails with `INTERNAL`.
  Completion and command handling apply an expired deadline before using the record.
- A Bluetooth disable still advances the original operation deadline and the
  completion retries already triggered by wakeups; TX/advertising/window
  handling still requires a ready runtime, and toggling does not reset the
  operation deadline.

## Test Boundary

- `tests/host` exists; it uses fake `connectivity_manager`, `event_bus`, and
  `nv_storage` to cover the window, confirmation, revoke, Wi-Fi adapter,
  standby, wake, policy changes and recovery after cleanup timeouts.
- The host does not cover Bluetooth stack callback timing, NVS persistence, RF, or
  Android interoperability.
