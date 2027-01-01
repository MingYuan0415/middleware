#ifndef __NETWORK_SERVICE_H__
#define __NETWORK_SERVICE_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Preferred Internet route, matching Network Control values. */
typedef enum
{
    NETWORK_ROUTE_OFFLINE = 0,
    NETWORK_ROUTE_WIFI = 1,
    NETWORK_ROUTE_PHONE = 2,
} network_route_t;

/** @brief Immutable route snapshot. An acquired request owns its route until completion. */
typedef struct network_status
{
    network_route_t route;
    uint32_t generation;
    bool phone_available;
    bool metered;
    bool wifi_available;
} network_status_t;

/** @brief Evidence from one request. HTTP responses count as transport success. */
typedef enum
{
    NETWORK_RESULT_IGNORED,
    NETWORK_RESULT_SUCCESS,
    NETWORK_RESULT_FAILURE,
} network_result_t;

/** @brief Reset the singleton after all producers and consumers have stopped. */
void network_service_reset(void);

/**
 * @brief Register a nonblocking notification before any producers start.
 * @param notify Wakeup callback, called outside the state lock.
 */
void network_service_set_listener(void (*notify)(void));

/**
 * @brief Update the Wi-Fi lease.
 * @param ipv4 Address, zero on link loss.
 */
void network_service_set_wifi(uint32_t ipv4);

/**
 * @brief Update the authorized sharing level.
 * @param available True while sharing is available.
 * @param metered Phone metering indication.
 */
void network_service_set_phone(bool available, bool metered);

/**
 * @brief Read the current preference without reserving a recovery attempt.
 * @return Thread-safe route snapshot.
 */
network_status_t network_service_get_status(void);

/**
 * @brief Coordinate a screen-off radio pause with HTTP request admission.
 * @param idle Request a pause, or release it before foreground work.
 * @param now_ms Monotonic milliseconds.
 * @return True when the Wi-Fi radio can be paused.
 */
bool network_service_wifi_idle(bool idle, int64_t now_ms);

/** @brief True when standby paused Wi-Fi and no phone route can serve a request. */
bool network_service_wifi_parked(void);

/**
 * @brief Request reassociation for work gated on network readiness.
 * @param now_ms Monotonic milliseconds.
 * @return True when a standby pause can be lifted for this demand.
 */
bool network_service_request_wifi(int64_t now_ms);

/** @brief Reserve the selected transport for the lifetime of an HTTP request. */
network_status_t network_service_request_begin(int64_t now_ms);

/** @brief Release a request after cleanup, including failed HTTP initialization. */
void network_service_request_end(network_route_t route);

/**
 * @brief Pin a new connection, allowing one real Wi-Fi attempt after backoff.
 * @param now_ms Monotonic milliseconds.
 * @return Request snapshot to pass once to network_service_report().
 */
network_status_t network_service_acquire(int64_t now_ms);

/**
 * @brief Complete a request. Results from superseded generations are discarded.
 * @param request Original acquired snapshot.
 * @param result Transport outcome.
 * @param now_ms Monotonic milliseconds.
 */
void network_service_report(network_status_t request, network_result_t result, int64_t now_ms);

#ifdef __cplusplus
}
#endif

#endif /* __NETWORK_SERVICE_H__ */
