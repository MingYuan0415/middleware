**English** | [简体中文](README_ZH.md)

# music_service

QQ Music account, catalog, cover, lyric, and streaming playback service for
MicroTech. The service owns the QQ Music HTTPS client and the audio stream; the
music App consumes snapshots and never performs network, JSON, image decode, or
audio I/O itself.

## Public API

`include/music_service.h` provides:

- `music_service_init()` / `music_service_deinit()`,
  `music_service_set_network_ready()`, `music_service_set_time_ready()`, and
  `music_service_retry()`. A retry or login attempt can request Wi-Fi
  reassociation if standby has paused it and phone sharing is unavailable.
  Login still requires a ready route and clock.
- QR login: `music_service_login_begin()`, `music_service_login_qr_acquire()`,
  `music_service_login_cancel()`, `music_service_logout()`, and
  `music_service_reset_persisted_state()`.
- Catalog: `music_service_refresh_home()`, `music_service_home_acquire()` /
  `release()`, `music_service_playlist_acquire()` / `release()`, and
  `music_service_lyric_acquire()` / `release()` with
  `music_service_lyric_failed()` / `music_service_lyric_retry()`. A pending
  lyric request is deduplicated per song; a completed empty result is reported
  until the caller retries or the song changes.
- Images: `music_service_image_acquire()` / `release()`. The service keeps a
  small LRU of decoded images (player cover, playlist cover, and account
  avatar) so revisiting a page reuses the decoded frame instead of downloading
  it again.
- Playback: `music_service_play_playlist()`, `music_service_play_playlist_snapshot()`
  (uses a playlist snapshot already held by the caller), `play_pause()`,
  `music_service_set_paused(bool)` for explicit pause and resume, `next()`,
  `prev()`, `set_mode()`, `stop()`, and
  `music_service_get_player_status()`. When a track has no playable URL, the
  service advances to the next queue entry (repeat-one also advances) up to the
  queue length; if every candidate is unavailable it reports `NO_PERMISSION`.
  `seek()` is reserved and returns `ESP_ERR_NOT_SUPPORTED`.
  `music_service_set_output()` borrows a static external PLAYBACK endpoint for
  the lifetime of its connection. The default output uses the BSP. Disconnection pauses the track.
  Playback waits for manual resume even after the output reconnects.
- Queue: `music_service_queue_acquire()` / `release()` expose the bounded
  materialized window around the current playback position. The snapshot
  carries the source playlist reference, logical `total`, window `offset`,
  and window `count`; `music_service_queue_view_acquire()` materializes a
  paged view of the full logical queue. `music_service_queue_play()` and
  `music_service_queue_remove()` take absolute logical queue indices. The
  logical queue is capped by `MUSIC_SERVICE_MAX_QUEUE_TRACKS`, while a single
  materialized window stays bounded by `MUSIC_SERVICE_MAX_SONGS`.
- `music_service_get_status()` copies the account state, including `user_id`
  and any `user_name`/`user_avatar` currently known by the service.
- `music_service_is_playing()` is the PM guard query; it includes the interval
  between accepting a play command and the stream task actually starting.
- `music_service_get_diagnostics()` returns API/stream stack watermarks and API
  queue depth for acceptance and debugging.

Snapshots, images, and audio buffers live in PSRAM. All snapshot/image
`acquire()` calls are reference-counted borrows: the service keeps its own
reference, `release()` only drops the caller reference, and replacing a cache
entry never invalidates a page that still holds a reference. The service
runtime state, cookie jar, command queues and API, login and audio worker
stacks also live in PSRAM. At shutdown the owner waits for each worker to
finish before reclaiming its stack with `vTaskDeleteWithCaps`.

Without a saved credential,
the login worker starts on the first login request. With a saved credential,
it starts at service initialization for session checks. The login worker is the
account worker: it owns QR login and serialized server-session validation, so
the probe does not occupy the catalog/playback worker task; HTTP requests still
share the transport mutex. A separate mutex serializes credential changes.
For each runtime save or erase the caller starts a short-lived NVS task with
a 4 KiB internal stack, waits for completion and reclaims the task before
releasing the mutex. A save checks the login session before and after writing
and removes a credential invalidated during the write. Factory reset before
initialization erases the key directly. The audio worker starts on first
playback and uses the
`audio_service` exclusive playback lease. Cookie state has its own mutex, while
clearing waits for the active HTTP transfer to finish.

Lyrics are decoded directly from the JSON string (at most 256 KiB encoded).
The temporary buffer scales with the encoded length. The snapshot stores one
entry per parsed timestamp with nonempty text, up to 256 entries.

## Login and catalog

- WeChat QR login is implemented through the QQ Music web OAuth flow.
- QQ account QR login is implemented through `ptlogin2.qq.com`, the Graph
  OAuth authorization step, and `QQConnectLogin.LoginServer/QQLogin`.
- QR payloads may be JPEG or PNG; both are decoded to RGB565. QQ Music App
  MQTT login is not supported.
- Credentials are stored in the `music_cred` NVS blob and erasing them is part
  of the factory-reset sequence.
- A credential loaded from NVS is only a validation candidate. After network
  and time are ready the service reports `VALIDATING_SESSION`, validates it
  against `fcg_get_profile_homepage.fcg` with the credential cookies, and only
  then publishes `READY` and `logged_in`. Validation retries transport, HTTP,
  rate-limit and parse failures with backoff; known authentication-expired codes
  move the service to `AUTH_REQUIRED`. While `READY`, validation repeats every
  ten minutes. Readiness edge notifications and successful QR login trigger the
  validator, while duplicate connectivity snapshots do not restart its timer.
- Every account-bearing request captures the credential generation when it is
  queued. The worker rejects stale commands, and every network result is checked
  again before it may install a snapshot or change account state. Authentication
  business codes are interpreted only for requests that actually carried a
  validated credential; QR code-exchange errors remain ordinary login failures.
  Session invalidation atomically removes the credential, home/playlist/queue/
  lyric/image caches, and pending account work before entering `AUTH_REQUIRED`.
  A credential-save failure uses `AUTH_REQUIRED` with `FAILURE_STORAGE`, which is
  distinct from an expired session.
- On the next home refresh after a credential is loaded or a login completes,
  the service reads the current account profile with
  `userInfo.BaseUserInfoServer/get_user_baseinfo_v2`. The nickname and avatar
  are exposed through `music_service_get_status()`; `user_id` remains available
  as the fallback identity. A successful profile read is not repeated for the
  same credential; when the home snapshot is already cached,
  `music_service_refresh_home()` with a missing profile queues only the profile
  refresh.
- Home data combines the anonymous recommendation feed with the logged-in
  user's created playlists, dirId 201 liked playlist, and collected playlists
  from `CgiGetPlaylistFavInfo`-compatible account catalog. Home is requested
  lazily when the App sidebar mounts, not on every network-ready transition.
  Playlist detail, lyric and queue requests are bounded by the public header
  limits. The dirId 201 liked bucket is requested with `disstid: 0` and
  `dirid: 201`; ordinary playlists send their numeric playlist id as
  `disstid`. Playlist pages are cached by reference and offset, so prefetching
  a neighbouring page does not evict the page currently displayed. Playlist
  detail requests retry once on a transient timeout or invalid response; an
  empty page for a non-empty playlist is treated as invalid.
- The playback queue is a logical view of the source playlist: the service
  stores the playlist reference, logical total, and a bounded materialized
  window around the current track. When playback approaches a window edge it
  prefetches the next provider page; `next`, `prev`, auto-advance, and
  `queue_play` fetch a missing page on demand. Local queue removals are tracked
  in a bitmap and leave the source playlist intact. Building a window copies
  one bit per source track, rounded up to whole bytes. Each request ends at
  the last track needed for the window or the provider page limit. Only a
  complete window enters the cache.
- Catalog parsers accept current (`mid`, `file.media_mid`, `dirinfo`) and legacy
  (`songmid`, `strMediaMid`, `dissname`) response names. Song URL requests use
  `CgiGetVkey` array parameters and `media_mid` filenames; lyrics use `crypt: 0`
  plain LRC. When the requested quality is unavailable, playback falls back to
  the next lower quality and reports the actual quality used.

## Audio

`network_service` selects a fresh route for each API, image, lyric and CDN
request. Playback retains its selected connection when the preferred route
changes. Transport errors preserve the credential. Phone sharing uses
device-verified HTTPS to a DNS name on port 443.

`music_stream_source.c` reads phone-route HTTP on a separate producer task into
a 256 KiB PSRAM ring buffer and waits for consumer space as backpressure while
the audio worker decodes committed compressed bytes. On Wi-Fi the audio worker handles HTTP
reads directly. The resume
offset advances only with compressed bytes committed to the ring. Before
playback starts and after underrun the decoder waits for an initial target of
about 800 ms of compressed audio, capped at 32 KiB and falling back to 32 KiB
when the duration or content length is unavailable.

On the phone route a broken read or premature EOF attempts HTTP range resume
from the committed offset, at most three attempts within 30 seconds. Resume
requires the same authorized binding, an absolute HTTPS resource URL, a strong
quoted `ETag`, positive
`Content-Length`, identity `Content-Encoding`, no `Content-Range` on the
original response, an offset below the full length, and a 206 response with the
original `ETag` and exact remaining `Content-Length` and `Content-Range`.
If verification fails or the retry budget expires, the current track remains
selected for manual retry.

`music_stream.c` selects MP3 or FLAC from the URL path, ignoring the query
and fragment. It decodes with `esp_audio_simple_dec`, maps the decoded
sample rate/channel/bit depth to the BSP format
table, and writes PCM through `audio_service_write_leased()`. Partial network
reads and PCM writes are completed without dropping bytes, and a PCM write
that makes no progress is retried a bounded number of times before reporting
a playback error. When the BSP has no 24-bit clock pair for the decoded rate,
PCM is converted in place to 16-bit before the write. On an attached external
output route, `music_service_set_output()` can switch the same track to the
external PLAYBACK endpoint at the PCM boundary while keeping the decoder,
Wi-Fi or phone fetch and pending PCM. Both paths use the same exclusive
lease, volume and mute policy. At end of track the worker waits up to one
second for buffered external PCM to drain. A pause, stop or route change
interrupts the wait. Explicit pause and resume apply directly to the current
request during playlist and URL loading as well as playback. They invalidate
earlier queued toggles. Pause releases the
exclusive audio lease and restores the default audio configuration so other
audio consumers can use the device while the decoder and any pending
compressed input or partial PCM remain alive. Resume reconfigures the saved
PCM format and acquires the lease again. No LVGL call is made from the stream
worker or the phone fetch producer.

## Configuration

`Kconfig` defines the API/login/audio worker stack sizes, command queue depth,
and maximum JSON response size. The shipped defaults are 12 KiB for the API
worker and 16 KiB for the login worker; they reflect measured peaks of about
8.2 KiB and 10.7 KiB. The product supplies task priorities and the default
quality through `music_service_config_t`; the shipped product requests standard
quality (128 kbps) so first playback starts faster on constrained networks.

## Test Boundary

The pure QQ login protocol parsers, credential syntax checks, the
reference-counted snapshot allocator, the stream ring buffer, HTTP range resume
header validation, the queue removal transition table, and the queue
window/page/removal mapping helpers have standalone host tests.
Tests also cover cancellation during a save, NVS task creation failures and
cleanup, signed FLAC URLs and in-place PCM conversion.
Command and route tests are in `music_play_request_test.c`. Physical routing
requires hardware.
Queue view tests also cover filtering across pages, short responses, fetch
errors, and the request limit. The simulator exercises login, session expiry,
late-page cleanup and the UI states
for validating and storage-failed credentials. Network, TLS, NVS, the real
server validation response and playback still require real-account/on-device
validation; Wi-Fi, I2S/DMA, ES8311, and battery behavior are outside host-test
scope. The simulator real backend is an integration aid, not a replacement for
device audio and power measurements.
