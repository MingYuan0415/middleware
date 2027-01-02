**English** | [简体中文](README_ZH.md)

# ble_runtime

`ble_runtime` is the sole owner of the ESP-IDF BLE host lifecycle through
`ble_runtime_port_get()`. The port uses NimBLE on ESP32-S3 and ESP32-P4, and
Bluedroid BTDM on ESP32-S31. It provides GAP admission, advertising, the static
GATT database, Device Link 1.1 and Stream v1 transport, Numeric Comparison, and
persistent bond-store coordination. Other components use its public APIs.

The `device_link_service` task owns product policy: the 120-second local pairing
window, user confirmation commands, status events, Bluetooth enablement, and
local bond revoke. Host callbacks retain connection-qualified facts and wake
that owner. They do not update LVGL or publish application events directly.

## Host Lifecycle

The product service prepares the link engine and owner callbacks once per
service lifetime, including a boot with Bluetooth disabled. Starting GATT
attaches the transport while preserving the operation record and Wi-Fi snapshot.

On the NimBLE port, `ble_runtime_host_port_t` injects init/start,
pairing-gate synchronization, peer-store reset, stop, and deinit. Host
synchronization audits restored NVS records before advertising or pairing is
enabled. Stop runs on a dedicated worker with bounded acknowledgement. A timeout
keeps the same worker and every resource until its result and host exit are
confirmed. A partial SDK deinit failure remains latched until reboot because SDK
teardown cannot be retried. The Bluedroid port on ESP32-S31 follows the same port
contract.

The NimBLE `ble_link_timer` task owns the indication deadline, retained peer cleanup,
local revoke, and accepted/rejected ACL termination. Absolute obligations are
stored outside its command queue, so a dropped wake hint cannot discard work.
Clean shutdown closes admission and advertising, crosses a host-queue barrier,
drains all retained obligations, then crosses a second barrier before exit.

On ESP32-S31 the `bt_link` worker handles advertising commands, the CoC pump,
indication timeouts, connection recovery and pending peer cleanup. It waits
for bond removal outside the link lock so BTC can deliver completion.
Bluedroid tracks even a rejected ACL through disconnection. To catch a
missing callback, it checks the local link table every 30 s and every second
while closing. Only `ESP_ERR_NOT_FOUND` ends the session on this path.
The port retries failed CoC close posts at 50 ms intervals for up to three attempts. After a
successful post it waits for disconnection for 12 s on accepted channels and
2 s on rejected channels. Timeout or retry exhaustion retires the current ACL.

## Connection Identity

Asynchronous work carries `ble_link_operation_identity_t`:

```text
{generation, flow_id, token, kind, conn_handle}
```

Disconnect, reset, MTU, encryption, subscription, TX completion, termination,
and cleanup paths validate the applicable fields. A stale generation or reused
connection handle cannot retire a newer ACL. On the NimBLE port, the CONNECT
and final ENC_CHANGE paths both read the current NimBLE descriptor so identity
resolution and encryption events converge regardless of callback order.

Connection generations and admission reservation tokens increase across SDK
restarts for the entire device boot. Zero is reserved; exhausted counters reject
new connections instead of reusing an identity.

Numeric Comparison confirmation tokens also increase for the whole boot, across
service initialization, reset, and ACL changes. Allocation does not publish a
prompt or wake its owner; publication is separate so the host can install the
exact offer before exposing it. Exhaustion rejects a new allocation without
overwriting a pending confirmation.

NimBLE CONNECT, MTU and subscription callbacks capture facts under the port
lock and synchronously apply them after releasing it. Service submission may
take the port lock, but host callbacks never enter the service while holding
that lock. Early MTU/CCCD facts do not require encryption; command admission
still requires the existing bonded transport security. Bluedroid checks the
authenticated generation before each CCCD access and restores subscriptions
from the verified phone record. Both ports preserve MTU, CCCD admission and
active TX on duplicate CONNECT. A new ACL starts at MTU 23.

The security reducer distinguishes a restored bond from a bond created by the
current ACL. A new pairing becomes an uncommitted candidate when Numeric
Comparison starts. A verified Secure Connections, MITM, 16-byte bond is the v1
durable binding boundary; after authorization succeeds it is committed and is
kept across disconnect. Cancellation, reset, or disconnect retains cleanup only
for a fresh pairing that started but never reached that boundary. Malformed or
window-ineligible bonds are deleted and their ACL is terminated.

## Device Link 1.1 GATT

The Device Link 1.1 service exposes two characteristics.

- `command_rx`: authenticated Write Request.
- `server_tx`: authenticated Indicate with CCCD value `02 00`.

The bonded LE Secure Connections transport authenticates both characteristics.

The product registers `ble_runtime_set_weather_location_handler()` before host
startup. The Device Link worker retains the request while the handler commits
outside the transport lock. A new ACL cannot receive a previous response.
Peer cleanup clears the point before releasing admission.

The preferred and required ATT MTU is 498, yielding a 495-byte characteristic
value. Each Write contains one complete v1 frame; there is no application-layer
fragment reassembly. The route gate checks encryption, verified SC/MITM bond,
CCCD state, size, and the single outstanding indication before dispatching
application work. The owner repeats the current connection and `server_tx`
CCCD check immediately before queued work executes, so disabling indications
cannot start a Wi-Fi operation whose result has no return path. ATT security
errors remain visible to the client so it can initiate pairing. On Bluedroid,
subscription and persistence failures also reach ATT.

The TX scheduler permits one indication in flight. A two-second absolute
deadline retires the exact operation on timeout. Bluedroid closes the ACL
before the attribute handle can be reused. Congested indications keep the
original two-second ACK deadline, and `BUSY` fails. NimBLE retains a raw-callback
tombstone until a late completion or ACL teardown consumes it. This
prevents a completion without an application token from confirming a newer
indication that reused the same handle tuple. Until the tuple is released,
command writes return the pending-indication ATT error and the worker leaves
unsolicited frames pending. Queue depth does not change the protocol's
495-byte maximum ATT value.

The service freezes generation, handle, and non-recycling flow before output;
the scheduler assigns the completion token. SENT is not a terminal result.
Matching confirmation, error, timeout, or teardown retires the flow exactly
once. Synchronous submission failure rejects only its still-owned selected TX,
including failures before output and reentrant completion during output.

Selecting an ordinary status consumes the pending slot, not subsequent updates.
Repeated pumps while a frame is in flight submit nothing; newer observations
coalesce into the latest pending state and survive confirmation or rejection of
the older frame. Failed terminal/ACK indications retain the operation record
for GET_OPERATION/ACK recovery; failed ACCEPTED never enables a terminal event.

## Device Link Stream v1

Read the separate Info characteristic on each authenticated ACL for the version,
PSM and capabilities. Info, Stream Consumed and LE L2CAP connection-oriented
channel (CoC) admission require an encrypted, authenticated Secure Connections
bond with a 16-byte key.
On the NimBLE port, the S3 defaults accept two CoCs and P4 accepts one by
default. The Bluedroid port uses `CONFIG_BT_BLE_L2CAP_COC_MAX_CHAN`. With
`CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM` or `CONFIG_BT_BLE_L2CAP_COC_MAX_CHAN` set
to at least 2 and both file and network handlers registered, Info sets
capability 8. A supporting phone can open one file and one network CoC on the
same authenticated ACL and PSM 0xef. The host admits at most two channels.
Diagnostics run exclusively.

The host processes OPEN in the order it receives complete requests. A partial
request leaves both purposes available. A conflicting request receives BUSY
until the earlier channel detaches and its worker finishes. A worker allocation
failure also returns BUSY. Each channel has a 20-second handshake deadline
including response transmission and a 60-second data inactivity timeout.
A successful OPEN reply is sent as soon as it is ready, regardless of the
link interval. Refusals are sent immediately.
Closing one channel leaves its sibling running. ACL loss interrupts both.

The runtime stores a random 16-byte ID per committed bond in
`ble.stream.id`. Restore reuses the ID. Upgrading a bond without an ID creates
one and requests Service Changed. Local revoke clears the ID with the bond.
A failed load or save denies OPEN. Only a successful response carries the
binding ID.

On the NimBLE port, the database revision in `ble.stream.db` tracks the addition
of Network Control. On upgrade the runtime copies a stored Service Changed
subscription to its new handle, requests rediscovery and retains the existing
Stream binding. Local revoke clears the revision with the binding.
On Bluedroid, the runtime updates `ble.stream.db` for an existing bond after
the peer confirms Service Changed. A missing confirmation or failed save
leaves the revision pending for the next authentication and preserves the binding.

The two-byte OPEN request selects version and purpose. The 20-byte response
contains status, version, the 16-byte binding ID and a little-endian 16-bit
stream ID. A successful OPEN assigns a nonzero stream ID, skipping any ID
still in use on wrap. A refusal clears both IDs. The response fits one SDU at peer MPS 23.

Both CoC directions carry continuous bytes. After OPEN, the pump pauses before
submitting an SDU that would put more than 128 KiB of downstream data in flight.
This counts all headers and trailers once the host accepts the SDU, including
stalled submissions. The phone reports cumulative bytes read in positive
64 KiB multiples via Stream Consumed (GATT Write Request, little-endian 16-bit
stream ID followed by a 64-bit count). Reports can skip intermediate boundaries.
The callback checks the ACL handle and generation, then applies the count
only to the indicated stream. Each channel has its own downstream window,
receive credits and stall state. The shared pump attempts one SDU per ready
channel per pass. After a successful submission the next channel takes priority
when buffers are scarce.
It rejects malformed or beyond-sent counts and ignores stale or duplicate reports
without extending the idle deadline.

The shared worker sleeps until an event or the nearest OPEN (20 s), idle
(60 s), close, notification or retry deadline. A full downstream window waits
for Stream Consumed. A stalled SDU waits for the host to release it. Each
channel retries missing credits, low memory and busy sends after 2, 2, 4, 8,
16 and then 20 ms. Only senders sharing a memory shortage align their retries.
Detach logs timer and event wakes, retry causes and time spent waiting.

[device_stream_network.h](include/device_stream_network.h) registers a provider
before host startup. Info advertises capability 4 while registered. Network
Control accepts authenticated reads, write requests and notifications. Reads
and notifications carry the same 27-byte snapshot. A notification requires
ATT MTU 30 or higher. The host coalesces dirty snapshots and repeats a
pending request every 750 ms. A failed send retries after 100 ms. Bluedroid
also retries if the host omits the send completion for 1 s. A restored
subscription waits for authorization and sufficient MTU via link events.
Subscription, authorized ACL generation and sharing must hold at CoC
admission and NETWORK OPEN. The worker lends the stream to the provider
and checks the sharing epoch during I/O and on state changes.
Unsubscribe, authorization loss or shutdown revokes network access. Network
shutdown interrupts I/O immediately. The phone has at least 750 ms to
close the network CoC before the device initiates a local disconnect.

[device_stream.h](include/device_stream.h) exposes the file transport.

| API | Behavior |
| --- | --- |
| `device_stream_set_file_handler()` | Register a callback and caller-owned context before host startup. Passing `NULL` disables file sessions. Registration returns `ESP_ERR_INVALID_STATE` while online or while a session or worker still exists. |
| `device_stream_read()` | Returns available bytes up to capacity. A read can split an SDU. Errors leave the received count at zero. |
| `device_stream_write()` | Success queues the complete buffer in order. A timeout or closure can leave a prefix queued. |
| `device_stream_close()` | Aborts the session, wakes blocked I/O and stops submission of pending data. |

The session worker lends the stream and ID to the callback. Copy the ID for
resume records. One reader and one writer may run concurrently. I/O timeouts
are in milliseconds, with zero for polling. Join helpers before returning.
A normal return lets the peer drain output and close. ACL loss or host stop
interrupts I/O with `ESP_ERR_INVALID_STATE`. Stop waits for the I/O pump.
A retiring callback can outlive stop and needs its context until it returns.
A new file session during retirement receives BUSY.

On the NimBLE port, callbacks own channel buffers and credits. The private pool
has two mbufs per configured channel, one for RX and one for a stalled TX. Each
accepted channel allocates a 24-slot receive queue in PSRAM. A successful
OPEN starts a worker with a 10 KiB stack. Session stacks and the shared
3 KiB I/O stack use PSRAM when both `CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM` and
`CONFIG_SPIRAM_XIP_FROM_PSRAM` are enabled. Other builds use internal stacks.
The GATT service and characteristic descriptions, UUIDs and Device Link
command work slots use external BSS on the reference targets.

The Bluedroid PSRAM queue has `CONFIG_BT_BLE_L2CAP_COC_INIT_CREDITS` slots
(24 on Mosaico). Each complete SDU costs one credit, including OPEN. A partial
read keeps the slot until the last byte is consumed. At half the window or
below, the receiver returns released slots in batches of at least a quarter
window. At zero credits, one released slot suffices to resume.
Before sending, the port checks for more than two sendable ACL packets to
leave room for ATT traffic. It waits for that channel's TX_UNSTALLED event
before the next submission.

The local CoC MPS is 247 bytes. The outbound
SDU payload limit is the minimum of 245 bytes, the peer MTU and the peer MPS
minus 2 bytes. With the 2-byte SDU length and 4-byte L2CAP header, a 245-byte
payload fills one 251-byte link packet at the requested data length.
After authentication both ports request 251-octet DLE. NimBLE also specifies
2120 us. The central owns preferred PHY selection.

## Link observations and recovery

Bluedroid logs changes to connection parameters, data length, PHY and ATT
MTU as the corresponding SDK events arrive. The following detailed radio
summaries are specific to NimBLE.

At INFO level, `link` and `update` report the generation, handle, interval
in microseconds, peripheral latency, supervision timeout in milliseconds and
event status. Failed descriptor lookups omit the parameters. On disconnect
or reset, `link summary` records the full reason, lifetime, first observed ATT
activity, MTU exchange, authentication and control readiness times, current
and observed activity bits and boot recovery count. ATT observations cover
profile accesses, fixed bearer MTU and written subscriptions. `link radio`
distinguishes the DLE request result from observed TX/RX lengths, times and
PHY. Missing observations use `-1`. With diagnostics enabled, changes to
DLE, PHY or connection parameters also log a sample at most once per ten
seconds without a periodic wake.

Only a previously bound connection outside the pairing window can enter
authentication recovery. The host checks the handle, generation, security,
pairing, cleanup and service state before acting. Authentication cancels
the watch even if MTU or indications are missing. After the configured grace
period the host can submit a disconnect up to three times, retrying failures
after 250 ms and 1 s. Accepted or already pending submissions wait for a
controller event. On NimBLE, a 10 s confirmation timeout records a fault and
leaves the physical ACL intact. Bluedroid closes admission and retries
disconnect when the attempts run out or confirmation takes longer than 10 s.
It preserves eligible fast reconnects through peer cleanup and starts the
cooldown when the controller confirms fast advertising. The recovery and
fast advertising cooldowns span ACLs.

`CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS` defaults to off. Enabling it for a
debug build adds echo, upload, download and duplex transfers with a SHA-256
and internal-heap trailer. This option is independent of display diagnostics.

## Numeric Comparison

NimBLE is configured for DisplayYesNo, bonding, MITM, Secure Connections only,
16-byte keys, and ENC plus identity key distribution. Only
`BLE_SM_IOACT_NUMCMP` is accepted. The port records the current ACL handle and
an epoch, obtains a service token, and wakes the Device Link owner without
logging the six-digit value.

On the NimBLE port, local accept/reject validates the exact token and calls
`ble_sm_inject_io()`.
The host owns one offer/reply slot: a new passkey offer is rejected while the
existing offer or its reply tombstone is live, rather than replacing the tuple.
Queued timeout and invalidation retire the old service prompt exactly once.
Success consumes the pending action; failure restores it only if the handle
and epoch are unchanged. Disconnect, reset, window close, unsupported passkey
action, and SMP failure clear the local pending state and wake the owner so the
Setup page hides or restores its controls from a new status generation.

Repeated pairing never replaces a verified stored bond. Retry is allowed only
for incomplete material when the device is bindable and no durable bond exists.
Binding replacement therefore requires the local revoke flow.

## Advertising

The manager reduces slow non-bindable and fast bindable leases to one target.
An eligible supervision timeout, link layer response timeout or confirmed
local authentication recovery can temporarily accelerate the public lease.
On Bluedroid, a controller-reported MIC failure also qualifies after the
peer has authenticated.
It remains non-bindable and returns to slow advertising after the fast
window. Connecting, pausing, resetting or withdrawing the lease cancels the
boost. A pairing window owns its own deadline.
`bindable` is internal control state: a transition restarts advertising and
synchronizes the pairing gate even though it is not serialized on air. The
encoder emits only Flags, the complete 128-bit Device Link service UUID, and an
optional shortened local name. It rejects payloads above the 31-byte legacy
advertising limit. Both ports use a public address. Bluedroid configures a
legacy connectable advertisement through the extended advertising API and
sets Flags to `0x1a` for simultaneous LE and BR/EDR support. Classic inquiry
and phone discovery have independent lifetimes.

START and STOP operations carry nonzero generations. Only the completion for
the current transition may mutate manager state; stale completions are no-ops.
The advertising task commits each result before waking the service owner, so
an idle owner publishes the completed physical state without another GAP event.
Failures retain the exact action and generation with bounded exponential retry,
and the owner waits on the nearest absolute deadline rather than periodic
polling.

Only CONNECT, DISCONNECT, SYNC, RESET, and advertising lifecycle events enter
the advertising consumer and wake the owner after manager application. TX,
MTU, security, and subscription events do not generate advertising wake hints.

## Pairing Gate And Store

An unbonded peer may pair only while the local window is open. A verified bonded
peer may reconnect outside the window. Pairing-gate holds cover cleanup,
rejected ACL termination, drain, and revoke; effective pairing is enabled only
when the window is requested and no hold remains. GAP admission is closed while
mandatory cleanup is retained.

On the NimBLE port, peer cleanup verifies removal of OUR_SEC, PEER_SEC, CCCD, and
applicable privacy records. Store write and restore errors are sticky for the
current host run; absence from the RAM mirror cannot retire a cleanup after
persistence failed. Local revoke and factory reset use a journaled full-store
reset and reopen advertising only after durable NVS and RAM mirrors are both
empty. Both ports use `ble_revoke_journal`, the versioned `ble.revoke` blob in
`nv_storage`. `begin` persists the intent, `pending` fails closed on a malformed
blob, and `end` clears it only after the verified-empty sweep. A
revoke request only queues host-core work; Device Link observes journal absence
before declaring completion. The next poll reports a failed host retry batch
while the marker remains. `begin`
rewrites malformed markers, including blobs larger than the current version.

The NimBLE builds pin the required ESP-IDF v6.1.1 behavior, including
`MYNEWT_VAL_BLE_RESTART_PAIR=0`. `scripts/check_idf_assumptions.sh` verifies the
GAP, GATT, ATT, SM, store, and host-event source assumptions used here.

### ESP32-S31

The Bluedroid BTDM port stores a single phone binding as an authenticated Secure
Connections MITM bond with a 16-byte key. Admission requires the local
`ble.phone` identity and key digest to match the SDK record, and restores CCCD
flags. Numeric Comparison confirmation gates pairing. BR/EDR keys are owned by
`bt_headset_service`. On first start the port migrates an old NimBLE bond using
the `ble.revoke` journal, clears only the legacy bonding namespace and
phone-bound stream and weather data, and persists `ble.repair` until a fresh
pairing completes.

For ESP32-S31 the root build includes `main/mosaico_btc_dispatch.h` in the
IDF `btc_task.c` translation unit. LE CoC requests and HCI completions then
modify the same Bluedroid 6.1.1 transmit queue on BTU. Before going online,
the port verifies the Device Link PSM on BTU. BTU transfers ownership of
received SDUs to BTC and closes the affected CID if delivery or a queued
write fails. With zero initial peer credits it holds one SDU outside the
Classic transmit queue until the first credit arrives.
Application callbacks run on BTC. The same build includes
`main/mosaico_coc_credit.h` in `l2c_main.c` for the Device Link PSM. IDF 6.1.1
returns all accumulated manual credits on a single receive-ready call or a
mid-SDU stall. The adapter recycles continuation credits separately so a
fragmented SDU can finish while earlier SDUs still occupy their queue slots.
`main/mosaico_coc_tx.h` closes the affected Device Link channel when
credit allocation or ACL queue insertion fails.
`main/mosaico_btc_transfer.c` uses reserved storage on the same BTC FIFO
if allocation fails for a GATT or CoC connection or disconnection event.

## Host Tests

Run from this component directory:

```sh
cmake -S tests/host -B /tmp/mt-ble-runtime -G Ninja \
    -DBLE_RUNTIME_SANITIZER=none
cmake --build /tmp/mt-ble-runtime
ctest --test-dir /tmp/mt-ble-runtime --output-on-failure
```

`BLE_RUNTIME_SANITIZER` also accepts `address` and `thread`. The suite covers
lifecycle, GATT registry and gate behavior, GAP admission, advertising payload
and convergence, TX credit/completion/tombstones, indication deadlines, cleanup
capacity and fences, Numeric Comparison policy, sticky store guards, session
security state, and pinned IDF assumptions. `test_ble_link_delivery` exercises
real GATT/service/engine/scheduler scan delivery and retained-result recovery;
`test_ble_nimble_link_events` exercises capture/apply lock barriers, stale ACLs,
early MTU/CCCD, and advertising feedback/recovery with real production helpers.
`test_ble_wifi_recovery` runs the product event consumer, adapter, event bus,
GATT, service, engine, and scheduler together. It covers disconnect/reset with
same-handle reconnect, stale disconnect isolation, complete retained scan results
and ACK retirement, immutable terminal retries, Bluetooth-off worker deadlines,
and bridge drain and recovery across service restarts. Its fake host closes the ACL on stop
and retains GATT registration across Bluetooth restarts; SDK callbacks and radio
hardware remain outside this harness.
These helpers do not simulate all of `ble_nimble_port.c` or the SDK. On x86_64,
CTest disables ASLR for TSan when `setarch` is available.

The NimBLE stream test uses Python 3 to read the Stream and Network golden vectors
under `contracts/device_link/` at test time and OpenSSL libcrypto for SHA-256. It runs the GATT registry, stream
adapter, session workers and diagnostics with fake NimBLE, storage and RTOS
boundaries. It checks that outbound SDUs reach 245 and 37 bytes for peer MPS
values of 247 and 39 bytes, respectively. It also checks Info, OPEN at MPS 23,
Stream Consumed authorization and validation, window exhaustion and resumption,
retry accounting, timeout without grants, the 10 MiB duplex example, digest
and trailer bytes, binding recovery, native credit exhaustion, stale generations,
deadlines, close and pool reuse on restart. Network cases exercise subscription
migration, notification retries, admission, two logical connections and
generation loss through the production provider. The single and dual targets
exercise the capability gate. Dual cases also check fragmented OPEN races,
exclusive diagnostics, worker creation failure, independent windows, recovery
after detach and alternating submissions under shared buffer pressure.
The host substitutes the ACL authorization decision and models buffer ownership.
SDK credit delivery requires hardware verification.

`test_device_stream_window` exercises the Bluedroid receive policy with
the same transport fake, including grant retries and dual-channel backpressure.
`test_ble_bluedroid_adv` covers late START completions and confirms that a failed
STOP is retried before advertising resumes. `test_ble_bluedroid_stream` runs
the Bluedroid CoC adapter against fake SDK callbacks to check admission, ATT
capacity, credit accounting, close retries and escalation to ACL teardown
when an accepted or rejected channel fails to close.
`test_ble_bluedroid_store` checks migration, interrupted cleanup, key and identity
matching, repair prompts and subscription persistence.
`test_ble_bluedroid_port` exercises the port and GATT handlers.
`test_ble_bluedroid_host` checks registration, SDU ownership, credit grants
and Service Changed confirmation against a fake SDK. The main host suite
checks BTU dispatch, allocation failures and fragmented receive credits.
SDK callback timing,
persistent storage across power cycles, radio behavior and Android
interoperability require hardware checks.
