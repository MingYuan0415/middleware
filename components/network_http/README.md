**English** | [简体中文](README_ZH.md)

# Network HTTP

[network_http.h](include/network_http.h) owns the ESP HTTP client and, for a phone request, its custom TLS transport. [Network service](../network_service/README.md) chooses the route and checks the clock. [Device Link Network](../device_link_network/README.md) provides the ordered TCP byte stream.

## Ownership and I/O

Initialize one owner for each request. The I/O worker borrows the ESP handle until `network_http_cleanup`. A second task can call `network_http_cancel` to interrupt I/O. The owner waits for cancellation calls to finish before cleanup. Wi-Fi uses the ESP client transports. On the phone route the device runs mbedTLS with required peer authentication, SNI, hostname and chain verification. The production clients use the ESP certificate bundle. The custom transport accepts HTTPS on port 443. `network_http_playback_id()` returns the playback identifier captured by a phone request or queries the current authorization when passed `NULL`. A Wi-Fi request has no playback identifier. The current identifier becomes zero on revocation.

The initial phone timeout covers channel establishment, TCP, TLS and HTTP together. For a long body, call `network_http_stream_body` after validating the response headers to switch to per-I/O deadlines. Phone requests take turns running individual mbedTLS handshake steps. Socket waits run outside the shared step, and synchronous callers yield between polls. An asynchronous client polls connect and read progress through ESP HTTP. Each connect poll advances at most one TLS handshake step. The BIO maps incomplete reads and writes to the matching mbedTLS retry status.

When the phone rejects CONNECT as busy, a synchronous client retries before sending HTTP data. The delays are 50, 100, 200 and 400 ms, subject to the original request deadline.

## Verification

The [diagnostic worker](src/network_http_diagnostic.c) runs only with Stream diagnostics enabled. Public HTTPS uses the production trust path. A diagnostic build can embed the public test root from `p4-ca.pem` in the build directory for the reserved fixture origin. The paired Android test serves deterministic bytes, silent audio and certificate failure cases. The device verifies the TLS handshake and computes the payload digest. Verification of radio behavior and memory requires a physical pair.
