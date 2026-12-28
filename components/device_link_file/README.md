**English** | [简体中文](README_ZH.md)

# device_link_file

File Transfer v1 serves the SD card over the authenticated Device Link file stream.
The wire format and examples live in [protocol.yaml](../../../../contracts/device_link/file/protocol.yaml)
and [golden.json](../../../../contracts/device_link/file/vectors/golden.json).
See the [middleware overview](../../README.md) for service ownership.

## Public API

Call `device_link_file_register` with a config after `file_service_init` and before
BLE startup. The config carries mandatory `wallpaper_info` and `wallpaper_apply`
callbacks, where `wallpaper_apply` receives a bare filename and an empty name resets
to the built-in image, plus an optional activity hook. The file worker can use
`defer_mount` until the board registers the SD adapter. Reading the wallpaper
selection and restoring the built-in image also work without a mounted volume.
Registration returns `ESP_OK`, `ESP_ERR_INVALID_ARG` for missing callbacks
or `ESP_ERR_INVALID_STATE` when the host is already running.

When a file stream occupies the only CoC, the optional activity hook receives a
nonblocking signal on admission and after the worker releases its handles and
storage lease. This lets phone-backed background work resume after the transfer.

After BLE shutdown, call `device_link_file_register(NULL)` before releasing the
file service. It waits up to five seconds for the runtime to allow removal.
On `ESP_ERR_TIMEOUT`, retain the services and retry removal.

The authenticated file stream provides the wallpaper capability defined in
`protocol.yaml` and advertises the `wallpaper:16` Stream capability.
`WALLPAPER_INFO`, `WALLPAPER_PREPARE`, `WALLPAPER_APPLY` and `WALLPAPER_RESET`
cover the photo clock request flow. `WALLPAPER_PREPARE` returns the generation and
revision for a regular PUT, `WALLPAPER_APPLY` validates and selects a saved image
through the `wallpaper_apply` callback, and `WALLPAPER_RESET` selects the built-in
image without a card. Wallpaper errors reuse the existing reasons.

## Configuration and Dependencies

The component uses `ble_runtime` for authenticated streams and binding IDs,
`file_service` for browsing, path validation and admission, `sd_storage_service`
for capacity, leases and epochs, and PSA SHA-256 from `mbedtls`. FreeRTOS, the
capability heap and the FAT VFS provide scheduling, PSRAM and file I/O.
`mt_log` emits one `file summary` per decoded GET or PUT. It records the
outcome, new payload bytes excluding any resumed prefix, elapsed milliseconds
from successful READY to the request result and bytes per second. Before
READY or within the same tick, elapsed time and rate are zero. The summary
omits paths and identifiers.

## State and Concurrency

The runtime worker owns one transaction, its open descriptors, hash state and
PSRAM buffers. LIST copies one batch of up to 16 entries and skips names that
fail the request path checks. Its cursor advances over the full batch.
External transfers count toward file-service busy and suspend drain. An ACCESS
lease pins the mount. Stream calls run outside storage mutexes. Recording and playback
sessions block transfers. The worker checks the volume epoch during hashing
and streaming. Transport loss releases the lease and closes the descriptors.

On ESP with signed 32-bit `off_t`, GET and PUT return `TOO_LARGE` for sizes
above `INT32_MAX` (2,147,483,647 bytes). LIST and STAT report the full FAT32 size.

## Transfer Recovery

While hashing a source or prefix before READY or recovering a rename before
COMPLETE, the worker sends `CHECKPOINT(0)` about every 15 seconds of byte
progress. This heartbeat leaves the saved offset intact. PUT accepts repeated
eight-byte zero offsets only between READY and the first DATA or FINISH.
During DATA, each checkpoint acknowledges the exact 256 KiB boundary.

GET verifies the requested file and saved prefix before READY, then hashes the
outgoing bytes. PUT keeps a private `MTXFER` directory at the SD root. Binding
and transfer ID select a journal, and the requested path, size and digest
identify its content. Every 256 KiB, including exact EOF boundaries, the
receiver syncs the partial and a checksummed journal slot before acknowledging.
On pause or disconnect with a valid volume, PUT saves any additional complete
DATA frames once before releasing the lease. At EOF this requires a matching
full digest. A failed journal sync triggers best-effort invalidation of the
new slot, leaving the previous slot available for recovery.

A retry rehashes the saved prefix and discards any unconfirmed tail. READY
can report an offset between checkpoints. Both directions limit DATA to the
next absolute 256 KiB boundary. FINISH is still required at a resumed EOF.

On a name collision, PUT inserts ` (n)` before the last extension, starting
at ` (1)`. A leading dot alone does not mark an extension. Only the leaf stem
can lose characters. PUT keeps the longest whole UTF-8 prefix that fits both
the 255-byte name limit and the mounted path buffer. If the suffix and
extension leave no room for one stem character, PUT returns `too_large`.

Before each non-replacing rename, PUT journals the suffix number and any
tighter name limit imposed by the mounted path. A late collision advances the
number, so COMPLETE can differ from READY. Recovery and receipt replay use the
original request and these saved values to reproduce the final path.
Recovery verifies the renamed file if the receipt write was interrupted.
Partial uploads and committed receipts have no automatic expiry.
CANCEL removes only the matching private partial and journal, or replays the
committed path.

## Test Boundary

Run from the project root with CMake, Ninja, Python 3 and OpenSSL development
headers installed.

```sh
python3 tools/agent/mt.py test device-link-file
python3 tools/agent/mt.py test file-service
python3 tools/agent/mt.py test sd-storage-service
python3 tools/agent/mt.py test main
```

The host peer uses the registered handler, real service workers and POSIX files
with synthetic streams, a mount adapter and an OpenSSL PSA shim. It checks the
golden frames, pagination, access boundaries, interrupted writes, lost replies,
resume, cancellation, collisions and restart recovery. For the wallpaper path, host
tests use fake decode and application callbacks, while file digest and DCIM path
checks run against real POSIX files. FatFs power-loss behavior, SD timing and BLE
flow control require hardware verification.
