#ifndef __NETWORK_HTTP_H__
#define __NETWORK_HTTP_H__

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_http_client.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief HTTP client owning one native Wi-Fi or phone TLS transport. */
typedef struct network_http network_http_t;

/**
 * @brief Initialize a client for a specific network route.
 * @param config HTTP client parameters, borrowed through initialization.
 * @param phone Select the authenticated phone tunnel for HTTPS.
 * @param playback Keep an active audio connection pinned to this route.
 * @param out Receives the owner or NULL on failure.
 * @return ESP_OK, ESP_ERR_NO_MEM, ESP_ERR_INVALID_ARG or ESP_ERR_NOT_SUPPORTED.
 */
esp_err_t network_http_init(esp_http_client_config_t *config, bool phone,
                            bool playback, network_http_t **out);

/**
 * @brief Access the borrowed ESP client until cleanup.
 * @param http Client owner.
 * @return ESP HTTP client handle.
 */
esp_http_client_handle_t network_http_client(network_http_t *http);

/**
 * @brief Identify the phone authorization pinned to an audio request.
 * @param http Request owner, or NULL to query the current authorization.
 * @return Opaque identifier, zero for Wi-Fi or revoked sharing.
 */
uint32_t network_http_playback_id(const network_http_t *http);

/**
 * @brief Switch to per-I/O timeouts after validating long response headers.
 * @param http Client owner on the HTTP worker task.
 */
void network_http_stream_body(network_http_t *http);

/**
 * @brief Cancel in-flight I/O from a different task before cleanup.
 * @param http Client owner.
 */
void network_http_cancel(network_http_t *http);

/**
 * @brief Retrieve the last network error, consuming native TLS error details.
 * @param http Client owner.
 * @return ESP_OK when no transport error is known, ESP_ERR_INVALID_RESPONSE for
 *         TLS verification or handshake failures, ESP_ERR_TIMEOUT or ESP_FAIL
 *         for network failures, ESP_ERR_INVALID_STATE for cancellation.
 */
esp_err_t network_http_error(network_http_t *http);

/**
 * @brief Release the transport after owner and cancellation calls quiesce.
 * @param http Client owner, or NULL.
 */
void network_http_cleanup(network_http_t *http);

/**
 * @brief Schedule a diagnostic probe on a diagnostic build.
 * @param id Probe identifier.
 * @param param Probe argument.
 * @return True when accepted.
 */
bool network_http_diagnostic(uint8_t id, uint32_t param);

/** @brief Cancel and drain diagnostic workers during runtime shutdown. */
void network_http_diagnostic_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* __NETWORK_HTTP_H__ */
