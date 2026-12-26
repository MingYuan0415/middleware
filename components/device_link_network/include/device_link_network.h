#ifndef __DEVICE_LINK_NETWORK_H__
#define __DEVICE_LINK_NETWORK_H__

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Owned phone socket, supporting one concurrent reader and writer. */
typedef struct dln_connection dln_connection_t;

/**
 * @brief Return the continuity identifier retained across transient ACL loss.
 * @return Zero after explicit revocation or shutdown.
 */
uint32_t dln_playback_id(void);

/**
 * @brief Admit a phone audio socket only for the original sharing authorization.
 * @param host DNS name.
 * @param port HTTPS port.
 * @param playback_id Value captured before the initial request.
 * @param out Receives the connection on success.
 * @return ESP_ERR_INVALID_STATE if the session was revoked or replaced.
 */
esp_err_t dln_playback_begin(const char *host, uint16_t port, uint32_t playback_id,
                             dln_connection_t **out);

/**
 * @brief Allocate and enqueue a phone connection without waiting for OPEN or CONNECTED.
 * @param host Public ASCII DNS name copied during the call.
 * @param port Destination port, currently 443.
 * @param playback Mark long playback while the connection is active.
 * @param out Owned pending connection on success. Close even after a failed wait.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE or ESP_ERR_NO_MEM.
 */
esp_err_t dln_connect_begin(const char *host, uint16_t port, bool playback, dln_connection_t **out);

/**
 * @brief Wait for a pending connection. A timeout retains the request for another wait.
 * @param conn Owned pending connection.
 * @param timeout_ms Wait budget, zero to poll.
 * @return ESP_OK once connected, ESP_ERR_TIMEOUT while pending, or a terminal error.
 */
esp_err_t dln_connect_wait(dln_connection_t *conn, uint32_t timeout_ms);

/**
 * @brief Open a TCP tunnel through the current authorized phone.
 * @param host Public ASCII DNS name.
 * @param port Destination port, currently 443.
 * @param playback Mark long playback while the connection is active.
 * @param timeout_ms Total budget including Stream establishment.
 * @param out Owned connection on success, NULL on failure.
 * @return ESP_OK on success. Local admission and timeout errors propagate.
 *         Peer errors distinguish busy (ESP_ERR_NOT_FINISHED), denied
 *         (ESP_ERR_NOT_ALLOWED), DNS (ESP_ERR_NOT_FOUND), offline (ESP_ERR_INVALID_STATE),
 *         resource exhaustion (ESP_ERR_NO_MEM), malformed input (ESP_ERR_INVALID_RESPONSE)
 *         and terminal TCP errors (ESP_FAIL).
 */
esp_err_t dln_connect(const char *host, uint16_t port, bool playback, uint32_t timeout_ms,
                      dln_connection_t **out);

/**
 * @brief Read buffered bytes, returning ESP_OK with zero bytes at EOF.
 * @param conn Owned connection.
 * @param data Destination.
 * @param capacity Positive destination size.
 * @param received Number copied, zero on failure.
 * @param timeout_ms Wait budget, zero to poll.
 * @return ESP_OK on progress or EOF, ESP_ERR_TIMEOUT if blocked, or a terminal error.
 */
esp_err_t dln_read(dln_connection_t *conn, void *data, size_t capacity, size_t *received,
                   uint32_t timeout_ms);

/**
 * @brief Queue as many bytes as fit. Advance by exactly the accepted prefix.
 * @param conn Owned connection.
 * @param data Source.
 * @param size Source size.
 * @param sent Accepted bytes, zero on failure.
 * @param timeout_ms Wait budget, zero to poll.
 * @return ESP_OK on progress, ESP_ERR_TIMEOUT if blocked, or a terminal error.
 */
esp_err_t dln_write(dln_connection_t *conn, const void *data, size_t size, size_t *sent,
                    uint32_t timeout_ms);

/**
 * @brief Wait for readiness including read EOF.
 * @param conn Owned connection.
 * @param writing True for writing, false for reading.
 * @param timeout_ms Wait budget, zero to poll.
 * @return ESP_OK if ready, ESP_ERR_TIMEOUT if blocked, or a terminal error.
 */
esp_err_t dln_poll(dln_connection_t *conn, bool writing, uint32_t timeout_ms);

/**
 * @brief Interrupt both directions from any task. The owner still closes the handle.
 * @param conn Live connection.
 */
void dln_cancel(dln_connection_t *conn);

/**
 * @brief Release the connection after all other calls have returned.
 * @param conn Owned connection.
 */
void dln_close(dln_connection_t *conn);

/**
 * @brief Register before BLE host startup. Callbacks run asynchronously outside locks.
 * @param state Lightweight phone availability and metering callback.
 * @param sync_time Optional UTC time callback during sharing.
 * @param diagnostic Optional diagnostic trigger in diagnostic builds.
 * @return ESP_OK on registration, or a resource or lifecycle error.
 */
esp_err_t dln_start(void (*state)(bool available, bool metered),
                    void (*sync_time)(uint64_t epoch_ms),
                    void (*diagnostic)(uint8_t test_id, uint32_t param));

/**
 * @brief Publish preferred route without moving established sockets.
 * @param route 0 offline, 1 Wi-Fi, 2 phone.
 */
void dln_set_route(uint8_t route);

/** @brief Unregister after BLE host shutdown and drain callbacks. */
void dln_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_LINK_NETWORK_H__ */
