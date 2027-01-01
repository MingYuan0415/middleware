**English** | [简体中文](README_ZH.md)

# Wi-Fi Service

`wifi_service` is the worker-owned single-radio executor. Commands deep-copy
credentials and use nonzero session and operation identities. Radio policy and
durable profile selection belong to its caller, not the driver boundary.

## Operation results and link facts

The status snapshot's `operation_complete`, `operation_result`,
`operation_failure`, and `operation_canceled` describe the CONNECT/DISCONNECT
identified by `session_id` and `operation_id`. A completed result remains sticky
until the next CONNECT/DISCONNECT adoption or full initialization. Scan snapshots
have their own identity and result; scans and IPv4 updates cannot overwrite a
status terminal. Releasing executor ownership is distinct from completing it:
successful suspension releases an unfinished CONNECT without manufacturing a
terminal success or cancellation.

`wifi_service_get_lifecycle()` reports the executor runtime state, control
generation and pending control independently of link status. A timed-out
control can finish later. A subsequent control joins the prior generation
within its own wait budget. Only a settled `WIFI_RUNTIME_OFFLINE` or
`WIFI_RUNTIME_SUSPENDED` confirms a stopped radio. `WIFI_RUNTIME_CLEANUP_PENDING`
retains ownership even though the link is offline.

`state`, `failure`, `last_error`, `ipv4_address`, and `desired_connected` describe
current link facts, not an operation's outcome. A replacement CONNECT cannot
report an old association's IP as its success. Same-epoch GOT_IP updates after
IP_READY, including connected scanning, update only the address; duplicate
addresses do not publish another snapshot or complete another CONNECT.

## Radio boundaries and secrets

Radio transitions stop and drain the executor, verify STOPPED, clear driver
credentials, and optionally start it again. Configuration is never cleared while
association is active. Every stage preserves the first error and observes the
actual final port state. A fully stopped, cleared suspend commits SUSPENDED even
when stop returned an error, while the control call still returns that error.
Unusable partial states retain cleanup obligations and publish OFFLINE with IP0.
Worker credentials are wiped when an attempt is abandoned or suspended.

The ESP-IDF port retains initialized resources if configuration clearing fails
during deinit, so a later deinit can retry rather than hiding a failed erase.
`wifi_service_init_with_timeout()` provides a bounded control wait; the legacy
`wifi_service_init()` keeps the infinite-wait compatibility wrapper.

## Scan targets and presence

`wifi_service_request_scan_targets()` accepts up to
`WIFI_SERVICE_MAX_SCAN_TARGETS` saved-network filters. The scan snapshot still
retains at most five records for display, but `matched_mask` is computed against
every visible access point returned by the driver. Hidden APs do not expose an
SSID in scan results, so a saved hidden network cannot be proven present by this
filtered scan and is intentionally not matched here. This lets the policy layer
distinguish "saved network absent" from "saved network not in the strongest five
UI records" without expanding the event payload. Filtered scans request only
visible results; a hidden saved profile is not treated as present. Connection
attempts use `WIFI_FAST_SCAN` because the policy layer has already selected a
visible saved profile.

## Single target and attempt budgets

The executor drives exactly one target per CONNECT. Choosing among several saved
networks, their order, and their persistence belong to the caller; the executor
holds no profile table and never touches NVS.

`wifi_service_request_connect_with_options()` lets the caller define one attempt:
`retry_limit` bounds completed internal retries, and `association_timeout_ms`
and `dhcp_timeout_ms` override the compiled deadlines (zero selects the compiled
value). A caller that owns candidate ordering passes a zero retry limit so an
absent access point reaches its policy layer with a terminal result instead of
consuming the internal backoff sequence. The budget belongs to the admitted
attempt and is wiped together with the worker credentials.
`wifi_service_request_connect()` is the same call with the compiled retry limit
and phase deadlines.

On ESP32-S31, `CONFIG_WIFI_SERVICE_ITWT_EXPERIMENT` enables one individual
TWT request on the first IP acquisition of each HE20 association. It is off
by default. The setup event reports the AP's response and negotiated interval.
A failed negotiation keeps the driver's ordinary modem power saving policy.

## Verification boundary

`tests/connectivity` links the real executor and manager with a controlled radio
boundary, and separately compiles the real ESP-IDF port against an SDK fake.
These tests do not establish radio timing, DHCP interoperability, SDK callback
coverage, or NVS power-loss behavior. Device Link wire framing remains defined in
`contracts/device_link/protocol.yaml`.
