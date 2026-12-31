**English** | [简体中文](README_ZH.md)

# audio_service

This service owns the exclusive PCM lease, lifecycle, system volume, mute and
NS4150B amplifier controls. The BSP supports playback and capture. Playback
can also target an external output supplied by the caller. The consumer
contract lives in [Audio session leases](../../../../doc/audio-session-lease.md).

## Public API

Public header `include/audio_service.h`:

- `audio_service_init()` / `audio_service_deinit()`: establish or release the
  service state around the BSP audio device; the service neither acquires nor
  releases BSP device ownership. Deinit returns `ESP_ERR_INVALID_STATE` while an
  active lease exists.
- `audio_service_acquire()` / `audio_service_release()`: acquire/release the
  exclusive stream lease. An initialized READY/ERROR without an owner can be
  acquired; ERROR stops for cleanup first. An already leased service or a
  reservation conflict returns `ESP_ERR_INVALID_STATE`; it neither queues nor
  preempts. Release accepts only the current token/generation, a mismatch does
  not stop DMA, and a failure retains the lease for a same-generation retry.
  Kinds are RECORD (read/write), PLAYBACK (write-only, BSP or external output),
  and MAINTENANCE (read/write, the maintenance path).
- `audio_service_acquire_output()` reserves an external output for write-only
  PLAYBACK. Keep the descriptor alive through release. Start, stop and gain run
  under the service lock. The gain callback receives system volume and mute,
  runs without blocking and must avoid reentry. The same exclusive lease and
  suspend/resume rules apply to both outputs. The lease owner may poll an
  optional nonblocking `buffered()` callback to drain queued audio before
  releasing the output.
- `audio_service_configure()`: set the PCM format while READY and without a
  lease.
- `audio_service_suspend()` / `audio_service_resume()`: quiet the stream within
  a bounded wait before system sleep; the lease is retained across suspend and
  the stream restarts on demand at resume; `resume_required` indicates whether
  it was running before.
- `audio_service_write_leased()` and `audio_service_read_leased()` check the
  lease, state, admission and permissions as they register in-flight I/O.
  They call the backend outside the lock. A rejected request reports zero
  bytes transferred. On a backend error, resume at the reported byte offset.
- `audio_service_set_volume()` / `get_volume()`, `set_mute()` / `get_mute()`,
  `set_pa()` / `get_pa()`: system-level volume, mute, and power-amplifier
  control, which do not participate in the lease.
- `audio_service_set_volume_persisted()` / `audio_service_restore_volume()` /
  `audio_service_reset_persisted_state()`: the persisted speaker level. Storage
  belongs to this component, like every other module that owns a setting, so the
  `volume` key never leaks to a caller. The plain `set_volume()` applies only and
  never touches flash, which keeps drag previews and app-managed overrides clean;
  `set_volume_persisted()` applies synchronously and queues one commit, for a
  settled choice. The commit never runs on the caller's task: the LVGL worker
  that settles the knob keeps its stack in PSRAM, and a flash write asserts when
  the active stack is in PSRAM, so the one-byte store runs on the chore worker's
  internal-RAM stack instead. The queue result is returned; a storage fault in
  the job is logged without reverting the level, since it is already audible.
  Storage never runs under the service lock, because an NVS commit can block on
  flash and would otherwise stall every stream and quiesce path.
  `restore_volume()` keeps the `audio_service_init_config_t` default when no
  record exists and refuses a corrupt one; `reset_persisted_state()` clears the
  key for a factory reset and treats an absent key as success.
- `audio_service_is_available()` / `audio_service_get_state()` /
  `audio_service_get_config()` / `audio_service_is_leased()` /
  `audio_service_get_lease()`: availability, state, configuration, and lease
  diagnostics.

## Configuration and Dependencies

- `idf_component.yml`: only `idf: ">=5.0"`.
- CMake: `REQUIRES bsp`, `PRIV_REQUIRES freertos mt_log nvs_flash nv_storage
  chore_service`.
- `chore_service` must be initialized before the first persisted volume commit;
  the one-byte store is queued there. `main` initializes it before
  `audio_service_init()`.
- No Kconfig; the start-up policy is supplied by `audio_service_init_config_t`
  (PCM format, initial volume, mute, PA). Call
  `audio_service_restore_volume()` after a successful init to adopt a persisted
  level over that default.
- The board device must already be initialized; the BSP holds its resources
  before the service is used.

## State and Concurrency

- Singleton, with no dedicated worker task. Queued volume commits run on the
  shared chore worker, whose stack is internal RAM.
- Lifecycle states: UNINITIALIZED / READY / RUNNING / SUSPENDING / ERROR.

- RUNNING has a valid lease; READY may be idle without an owner, or may retain
  the owner across suspend. The generation is retained across deinit/init, and a
  new lease invalidates the old handle.
- The first init (including synchronization-object creation) is serialized by
  the start-up owner. After initialization, lifecycle transactions are isolated
  by an internal mutex and the SUSPENDING reservation; a conflicting control
  returns `ESP_ERR_INVALID_STATE`, so callers need no separate lifecycle lock.
- release/suspend/deinit close admission first; they unlock to wait only when
  in-flight I/O is nonzero. stop and the state commit complete while holding the
  lock, so zero I/O opens no acquire window. A drain timeout restores the
  previous state/admission; a stop failure keeps ERROR with the owner/cleanup
  information. A release in READY with an owner does not stop again.
- A failed acquire start is compensated by an immediate stop: success returns to
  READY, failure stays at ERROR; the output handle is zeroed and the original
  start error is returned. The next acquire of an ownerless ERROR cleans up
  first; a partial-init ERROR is resolved by deinit/init.
- suspend retains the lease; a suspend in READY is a no-op. resume returns OK
  without starting DMA when READY has no owner, succeeds idempotently when
  RUNNING has an owner, restores the original generation when READY/ERROR has an
  owner, and starts nothing for ERROR without an owner.
- Production `main/app_runtime_pm.c` calls suspend/resume on sleep and on
  rollback/wake. Recording/playback and Flybirds hold the exclusive lease; a
  failed cleanup must retain ownership and retry and
  must not preempt a background consumer or overwrite an old handle. System
  volume/mute/PA requests are not reset by release.

## Test Boundary

- `tests/host/test_audio_service.c` exercises lease exclusion, stale handles,
  I/O admission, suspend/resume, recovery from start failure and gain delivery
  with BSP and external playback fakes.
- The host does not cover on-device I2S/DMA timing, codec and power-amplifier
  electrical behavior, hardware clocks, or power consumption.
