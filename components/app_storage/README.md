**English** | [简体中文](README_ZH.md)

# app_storage

Per-application file storage on an injected mounted root directory. It owns
path validation, a CRC-protected envelope, atomic replacement, and recovery of
interrupted commits. Filesystem mount lifecycle and policy belong to the
platform, not this component.

## Public API

Public header `include/app_storage.h`:

- `app_storage_init(root_directory)`: copies and trims the root path (1 to 239
  bytes) and creates the internal mutex; it does not access the filesystem.
  `app_storage_deinit()` releases the active state and must run before a second
  initialization; the internal mutex is retained for reuse.
- `app_storage_write(app_id, key, data, length)`: stores up to 16384 payload
  bytes for an application identifier (1 to 16 `[a-z0-9_]` characters) and key
  (1 to 32 `[a-z0-9_-]` characters).
- `app_storage_read(app_id, key, data, capacity, length)`: returns the payload
  after validating the envelope and CRC. A NULL buffer with zero capacity
  queries only the length. A too-small buffer reports the required length and
  `ESP_ERR_INVALID_SIZE` without writing partial data.
- `app_storage_remove(app_id, key)`: deletes the stored file and any pending
  temporary file.
- `app_storage_list(app_id, visit, context)`: recovers temporary files, then
  calls the visitor once per legal key file; returning `false` stops early.

Every operation except `app_storage_init()` returns `ESP_ERR_INVALID_STATE`
before initialization. Invalid names return `ESP_ERR_INVALID_ARG` before any
path is formed. The internal lock is recursive so a `app_storage_list()`
visitor may call `app_storage_read()`; visitors must not mutate the listed
application directory.

## Storage Format and Failure Semantics

Files live at `<root>/<app_id>/<key>`; the root, missing parent components,
and application directory are created lazily by `mkdir` on the first write.
Each file is a 16-byte header (`"MTAPP1"`, version `1`, reserved `0`,
little-endian payload length and CRC-32) followed by the payload. The CRC is
CRC-32/ISO-HDLC over the version, reserved, payload-length fields, and the
whole payload.

Writes use `<key>.tmp` with `O_CREAT | O_TRUNC | O_WRONLY`, write the full
envelope, call `fsync`, check `close`, and finally `rename` over `<key>`. Retried
`EINTR` and short writes are handled; any failure closes the descriptor,
removes the temporary file, and leaves the previous file unchanged. `read` and
`list` validate a leftover temporary file first: a valid envelope is renamed
over the final file, a malformed envelope or bad CRC is removed, and an I/O or
close error is reported while leaving the temporary file intact. A damaged
final file is never deleted by this component; `read` reports it to the owner.

## Test Boundary

`tests/host` compiles the component source with host FreeRTOS mutex fakes and
fault-injection wrappers. It covers lifecycle and initialization, missing-parent
directory creation, path validation and traversal rejection, round trips and
size limits, envelope CRC and corruption handling, temporary-file promotion
and rejection, read length semantics, removed/read-only directory behavior,
write/fsync/close/rename failures, and concurrent access. It does not cover
LittleFS flash behavior, real power loss, or ESP32 target linking.

Run the suite through the repository wrapper or directly:

```sh
python3 tools/agent/mt.py test app-storage
cmake -S layers/middleware/components/app_storage/tests/host \
    -B /tmp/mt-app-storage -G Ninja -DAPP_STORAGE_SANITIZER=none
cmake --build /tmp/mt-app-storage
ctest --test-dir /tmp/mt-app-storage --output-on-failure
```

`APP_STORAGE_SANITIZER=address` or `thread` selects a sanitizer profile in a
separate build directory.
