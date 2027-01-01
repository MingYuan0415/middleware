**English** | [简体中文](README_ZH.md)

# connectivity_manager

Wi-Fi connection policy owner: a policy worker owns the saved-network list and
runs bounded automatic recovery or a foreground connection. Low-level
radio operations are delegated to `wifi_service`.

## Internal ownership

`connectivity_manager.c` serializes commands and executor events on one worker.
It distinguishes ending an operation, pausing for a foreground scan and
reselecting after an edit. The latter two retain the original cycle deadline.
`connectivity_operation.c` arbitrates foreground requests and keeps the
cycle's cancellation intent until the executor hands back the attempt. A
claimed success remains a success; a concurrent ordinary failure cannot
start another candidate after cancellation.
`connectivity_policy.c` chooses candidates, retries and the next action when
a cycle ends. `connectivity_radio.c` owns the executor boundary and timer
accounting. `connectivity_snapshot.c` derives public state from the phase,
operation owner, saved selection and IPv4 link.

`connectivity_profiles.c` commits profile and switch changes through
`connectivity_profile_store.c`. The desired switch state is compared with the
last successful write. A successful manual connection commits a pending
enable even when the default network has not changed. An unchanged save of
the selected credentials and switch skips the flash write. Failed selection
leaves the saved order and generation unchanged without discarding the link.

## Connection policy

`connectivity_manager_request_wifi_enable()` is the strict saved-network
connect: it starts one cycle and reports `NOT_FOUND` without touching the radio
when no profile is saved. Device Link CONNECT maps to it.
An existing IPv4 link skips the cycle only if its SSID, security and password
match the selected entry. A temporary link without a profile remains online
but does not satisfy CONNECT.

1. the radio is initialized lazily, then started (or resumed);
2. the manager scans for the saved networks and receives one presence bit per
   saved profile from `wifi_service`;
3. only profiles present in the scan are attempted, starting with the selected
   profile and then following the in-RAM attempt order;
4. each present profile receives at most
   `CONNECTIVITY_MANAGER_MAX_CONNECT_FAILURES` (3) attempts. Authentication
   failures stop retries of that profile immediately, but the cycle continues
   with the next saved profile; transient association, DHCP, and link-loss
   failures consume its budget;
5. the first successful IPv4 link becomes the selected profile;
6. when a started cycle ends without a connection, the manager stops the radio
   and clears `wifi_enabled`. A completed connect cycle therefore does not leave
   the radio idle. A single cycle is bounded by
   `CONNECTIVITY_MANAGER_CYCLE_MAX_MS` (360 s by default, including one bounded
   scan retry).

A scan error is retried once before it is classified as a radio failure; a
successful scan with an empty match is an `AP_NOT_FOUND` result and closes the
cycle. A foreground `request_scan()` requested during a connect attempt runs
immediately after that attempt's terminal. The cycle resumes at the same
candidate cursor with its original operation ID, attempt counts and deadline.
The foreground scan has its own results and does not replace the saved-network
match mask. Standby pauses both the cycle deadline and pending scan or
association retry delays. A changed profile list invalidates a paused foreground
cycle and the manager reports cancellation to its caller.

`connectivity_manager_request_wifi_disable()` cancels an active scan/connect
cycle, stops the radio, clears the no-profile window, and leaves the saved list
untouched. `wifi_enabled` is the current policy bit; `manual_hold` describes a
deliberately stopped radio and is not a persisted setting. A connected link lost
while Wi-Fi is enabled starts a fresh scan cycle.

## Switch and recovery

`connectivity_manager_request_wifi_power_on()` acknowledges radio startup, not
association. Saved networks start background recovery, also used at boot,
on wake and after link loss. Within `recovery_window_ms` each round tries each
visible candidate once. Authentication failures exclude that entry until a
credential update, manual retry or a new window. The delay doubles from
`recovery_initial_delay_ms` to `recovery_max_delay_ms`. Standby pauses the
window. A zero recovery window selects a single bounded cycle.

Expiry stops the radio. If sharing is available and Wi-Fi was enabled with
saved profiles, the worker retains the enabled policy. Every ten awake minutes
it checks `sharing_available` and `recovery_idle` before one saved-network
sweep. Playback, file work and foreground configuration defer the attempt.
A failed sweep parks the radio again. Manual disable clears this intent.
Without sharing at expiry, the worker stores the off policy.

`request_connect_network()` directly attempts only the named saved entry,
including entries absent from scan results. `request_connect()` uses supplied
credentials and saves them only after IPv4 succeeds. A failed write can leave
a working, unsaved link. `connected_ssid` and `connected_security` identify the
actual IPv4 link independently of profile selection. `link_operation_id` and
`requested_ssid` identify the last successful foreground connection on that
link and the network it originally targeted. A strict CONNECT on the same
saved link updates the ID; saving credentials alone does not. A fallback can
change the selection without changing the original target. Link loss or
automatic recovery clears both fields.

While linked,
`profile_persisted` compares the link's SSID, security mode, and password with
the saved entry. Replacing the password clears the flag and saving the matching
credentials restores it without reconnecting. Editing other profiles leaves
this result intact. A `connectivity_manager_set_idle(true)` request keeps a
link with unsaved credentials online. Removing the last unrelated saved
profile also preserves it. If that link is lost with no saved profiles,
the radio enters the idle window.

The pending target and established link have separate private credentials.
Canceling a replacement before the executor takes it over preserves the old
link and its IP. If the old association has already ended, a failed or canceled
manual replacement enters the idle window without reconnecting the old network.
The window requires a running radio. A failed manual startup that leaves the
executor offline or suspended keeps the switch off. A failed saved-network
sweep commits the off policy even when radio cleanup is still pending.

Without profiles, after a failed manual attempt, or after cancellation of a
foreground connection (including a profile edit that interrupts a scan retry),
an unconnected radio waits at `IDLE` for the configured
`no_profile_radio_window_ms`. Standby pauses this window. A
foreground scan or a profile save extends the window; a successful `IP_READY`
link, `request_wifi_disable()`, `request_forget()`, or a connection attempt
clears it. When the window expires the manager stops the radio by itself, sets
`manual_hold` and `radio_idle_timeout`, and publishes `IDLE`; no operation
terminal is produced because the elapsed window is not a client request. A
window of zero disables the automatic power-off.

A foreground `request_scan()` while the switch is off is still allowed: BLE
provisioning must be able to list networks before any profile exists. The radio
is powered transiently and stopped when the scan completes. The Settings page
asks the user to turn Wi-Fi on first, but that guard is presentation, not a
manager policy.

There is no separate automatic-connection switch. `wifi_enabled` is the single
policy bit: it is saved with the profile record and restored on boot, while a
boot with no saved profile clamps it off. `radio_idle_timeout` records that the
last off transition came from a policy timeout. The radio is not
initialized during boot; a persisted-on cycle starts only after the first frame
and startup commit. A save (`request_save_profile()`) only stores credentials
and never starts a connection. `request_forget()` clears every saved entry and
the persisted record.

## Public API

Public header `include/connectivity_manager.h`:

- `connectivity_manager_init()` / `deinit()` / `suspend()` / `resume()`:
  lifecycle and standby.
- `connectivity_manager_clear_persisted_profile()`: idempotently erase the
  persisted profile before initialization (reset domain).
- Foreground commands: `request_scan()`, `request_wifi_power_on()`,
  `request_wifi_enable()`, `request_wifi_disable()`, `request_connect()`,
  `request_save_profile()`,
  `request_connect_network()`, `request_forget_network()`, `request_forget()`,
  `cancel()`; all return a nonzero `operation_id`. Every admitted operation has
  exactly one terminal, including storage and radio failure paths.
- `connectivity_manager_get_status()` / `get_scan_snapshot()` /
  `get_profiles()`: read the immutable state, scan, or saved-network snapshot;
  none contains a password.
- `connectivity_manager_decode_status()` accepts unaligned event bytes and copies
  a valid status into caller storage. It checks pointers, payload size, booleans,
  enums, a nonzero generation, a terminal operation ID and NUL termination of
  all SSIDs. Invalid input returns `false`.
- Publishes status, scan, and saved-network snapshot events through
  `EVENT_BUS_DECLARE_ID(CONNECTIVITY_MANAGER_MSG)`.

## Saved networks

The manager keeps up to `CONNECTIVITY_MANAGER_MAX_PROFILES` (five) saved
networks and persists them as one list. The count is fixed because the persisted
record reserves five slots.

- `request_save_profile()` upserts by SSID. A save is refused with
  `ESP_ERR_NO_MEM` when every slot holds a different network. Saving does not
  enable Wi-Fi.
- One entry is selected. `request_connect_network()` targets only the named
  entry; `request_wifi_enable()` starts at the selected entry. A
  failed cycle never reselects anything.
- `request_forget_network()` removes one entry. A removal carrying the active
  link is completed after the disconnect terminal; otherwise the link and
  policy are preserved.
- `request_forget()` clears every entry and leaves Wi-Fi disabled.
- `request_forget_network_if_current()` and `request_forget_if_current()` carry
  the profile snapshot generation seen at confirmation. The worker rejects a
  changed list with `ESP_ERR_INVALID_STATE` before removal, including after a
  deferred command resumes. Generation zero selects unconditional removal.
- If a single-entry deletion fails in storage, the list, attempt order, and
  snapshot generation stay unchanged. If the link was already disconnected,
  Wi-Fi remains enabled for the idle window. The caller can retry with the
  same generation until the list changes.

### Attempt order and scan matching

The attempt order lives in RAM and only changes when a profile is saved,
removed, or selected. A cycle scans once; the scan result contains a presence
mask for every saved profile, not only the five records shown in the UI. A
profile that is absent is skipped and consumes no attempt. `status.ssid` keeps
naming the selected profile; `status.attempt_index` is the candidate profile
index, `status.attempt_ordinal` is its 1-based candidate number, and
`status.attempt_total` is the matched candidate count.
`attempt_ssid` names the current connection attempt, including a manually
selected network. `recovery_closing` marks a wait that ends at automatic
shutdown. A foreground cycle paused for a scan receives one cancellation
status if it is superseded or the manager shuts down.

## Configuration and Dependencies

- Kconfig: `CONNECTIVITY_MANAGER_TASK_STACK` (default 8192),
  `CONNECTIVITY_MANAGER_QUEUE_DEPTH` (default 8).
- `CONNECTIVITY_MANAGER_MAX_CONNECT_FAILURES` is a compile-time constant (3).
- CMake: `REQUIRES event_bus`; `PRIV_REQUIRES freertos mt_log nvs_flash nv_storage wifi_service`.
- Runtime configuration is `connectivity_manager_config_t`; its
  `no_profile_radio_window_ms` is the manual idle window (0 disables the
  automatic power-off).

## State and Concurrency

- Singleton; statically allocated policy worker, low-level Wi-Fi worker,
  command queue, and semaphores.
- The terminal outbox holds the command queue depth plus two events. When
  external BSS is enabled, PSRAM holds the outbox, command pool, policy
  state and cached snapshots. Internal RAM holds the queue of command
  pointers, indices, synchronization objects and worker stacks.
- Admission reserves one terminal slot per client operation until delivery.
  Exhaustion returns `ESP_ERR_NO_MEM`. Internal candidate scans update the scan
  cache without consuming client slots. UI backpressure delays delivery but
  does not block radio shutdown.
- A control timeout ends the wait, not executor ownership. The worker checks
  `wifi_service_get_lifecycle()` before confirming shutdown or standby, joins
  late suspend before rollback and retries outstanding cleanup with delays
  from 100 ms to 1 s. An offline link alone does not prove a clean radio.
  A deferred rollback applies only to the suspend generation it interrupted.
  A later suspend checks the executor again instead of reusing that result.
- Foreground operations carry a nonzero `operation_id`; every operation has a
  terminal. A failed cycle publishes exactly one terminal and clears the
  operation instead of parking a foreground operation in a long backoff.
- Policy persistence and radio stopping are separate steps. A failed NVS write
  is reported as `STORAGE`; it cannot skip the radio stop.
- `wifi_enabled` is the current policy bit, `manual_hold` the current deliberate
  stop state, `radio_idle_timeout` a policy window expiry, and
  `radio_available` the executor health. They are not interchangeable.
- The manager is woken by Wi-Fi service events and command submission; idle
  waits use a deadline or `portMAX_DELAY`, not a fixed 20 ms poll.
- System standby uses `connectivity_manager_suspend()` / `resume()` separately
  from user Wi-Fi disable. Resume restarts a cycle only when `wifi_enabled` is
  still true.

## Persisted record

The `wifi_profile` NVS key holds a versioned record: magic, version, count,
active index, `wifi_enabled`, revision and five 103-byte slots. The v6 record is 544 bytes.

## Test Boundary

- `tests/connectivity` links the real manager and executor with a controlled
  radio boundary and covers profile validation, bounded cycles, queue overflow,
  terminal delivery after UI backpressure, scan matching,
  disable/re-enable, suspend/resume, and operation cancellation.
- The host does not cover the Wi-Fi driver, RF, association/DHCP timing, or NVS
  power loss; those require on-device verification.
