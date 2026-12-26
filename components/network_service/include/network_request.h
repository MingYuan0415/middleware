#ifndef __NETWORK_REQUEST_H__
#define __NETWORK_REQUEST_H__

#include "network_http.h"
#include "network_service.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Caller-owned transfer. Borrow client until network_request_finish(). */
typedef struct network_request
{
    network_status_t path;
    network_http_t *http;
    esp_http_client_handle_t client;
} network_request_t;

/**
 * @brief Select a route and create a single HTTP client.
 * @param request Owner storage for this transfer.
 * @param config ESP client configuration.
 * @param playback True for the long audio connection.
 * @return ESP_OK or a route, clock or transport initialization error.
 */
esp_err_t network_request_init(network_request_t *request, esp_http_client_config_t *config,
                               bool playback);

/**
 * @brief Publish validated headers before a long playback body is consumed.
 * @param request Active playback transfer.
 */
void network_request_connected(network_request_t *request);

/**
 * @brief Release after cancellation calls drain and report the transfer outcome.
 * @param request Initialized transfer.
 * @param error HTTP transfer result, ESP_ERR_INVALID_STATE for local aborts.
 */
void network_request_finish(network_request_t *request, esp_err_t error);

#ifdef __cplusplus
}
#endif

#endif /* __NETWORK_REQUEST_H__ */
