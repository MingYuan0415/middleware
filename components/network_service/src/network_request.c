#include "network_request.h"

#include "esp_timer.h"
#include "time_service.h"

#include <string.h>

static int64_t _request_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

esp_err_t network_request_init(network_request_t *request, esp_http_client_config_t *config,
                               bool playback)
{
    if (!request || !config || !config->url)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const bool secure = strncmp(config->url, "https://", 8U) == 0;
    if (secure && time_service_get_quality() == TIME_SERVICE_QUALITY_INVALID)
    {
        return ESP_ERR_INVALID_STATE;
    }
    request->path = network_service_request_begin(_request_now_ms());
    const bool phone = request->path.route == NETWORK_ROUTE_PHONE;
    if (request->path.route == NETWORK_ROUTE_OFFLINE || (phone && !secure))
    {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t result = network_http_init(config, phone, playback, &request->http);
    if (result != ESP_OK)
    {
        network_service_report(request->path, NETWORK_RESULT_IGNORED, _request_now_ms());
        network_service_request_end(request->path.route);
        return result;
    }
    request->client = network_http_client(request->http);
    return ESP_OK;
}

void network_request_connected(network_request_t *request)
{
    network_http_stream_body(request->http);
    network_service_report(request->path, NETWORK_RESULT_SUCCESS, _request_now_ms());
}

static network_result_t _request_result(network_request_t *request, esp_err_t error)
{
    if (error == ESP_ERR_INVALID_STATE)
    {
        return NETWORK_RESULT_IGNORED;
    }
    if (error == ESP_OK || esp_http_client_get_status_code(request->client) >= 300)
    {
        return NETWORK_RESULT_SUCCESS;
    }
    const esp_err_t cause = network_http_error(request->http);
    if (cause == ESP_ERR_TIMEOUT || cause == ESP_FAIL)
    {
        return NETWORK_RESULT_FAILURE;
    }
    if (cause != ESP_OK)
    {
        return NETWORK_RESULT_IGNORED;
    }
    switch (error)
    {
    case ESP_ERR_TIMEOUT:
    case ESP_ERR_HTTP_CONNECT:
    case ESP_ERR_HTTP_WRITE_DATA:
    case ESP_ERR_HTTP_CONNECTION_CLOSED:
    case ESP_ERR_HTTP_READ_TIMEOUT:
    case ESP_ERR_HTTP_INCOMPLETE_DATA:
        return NETWORK_RESULT_FAILURE;
    default:
        return NETWORK_RESULT_IGNORED;
    }
}

void network_request_finish(network_request_t *request, esp_err_t error)
{
    const network_result_t result = _request_result(request, error);
    network_http_cleanup(request->http);
    network_service_report(request->path, result, _request_now_ms());
    network_service_request_end(request->path.route);
}
