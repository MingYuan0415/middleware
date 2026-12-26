#include "network_http_fake.h"

#include <stdatomic.h>
#include <stdlib.h>

/* Simulators use the native backend by default. Only synthetic tests
 * explicitly opt in to accepting a phone request. */
static atomic_bool s_expect_phone;
static atomic_int s_transport_error;

void network_http_fake_expect(bool phone, esp_err_t error)
{
    s_expect_phone = phone;
    s_transport_error = error;
}

struct network_http
{
    esp_http_client_handle_t client;
};

esp_err_t network_http_init(esp_http_client_config_t *config, bool phone, bool playback,
                            network_http_t **out)
{
    (void)playback;
    *out = NULL;
    if (phone != s_expect_phone)
    {
        return ESP_ERR_INVALID_STATE;
    }
    network_http_t *http = malloc(sizeof(*http));
    if (!http)
    {
        return ESP_ERR_NO_MEM;
    }
    http->client = esp_http_client_init(config);
    if (!http->client)
    {
        free(http);
        return ESP_ERR_NO_MEM;
    }
    *out = http;
    return ESP_OK;
}

esp_http_client_handle_t network_http_client(network_http_t *http)
{
    return http->client;
}

void network_http_stream_body(network_http_t *http)
{
    (void)http;
}

esp_err_t network_http_error(network_http_t *http)
{
    (void)http;
    return s_transport_error;
}

void network_http_cancel(network_http_t *http)
{
    (void)esp_http_client_cancel_request(http->client);
}

void network_http_cleanup(network_http_t *http)
{
    (void)esp_http_client_cleanup(http->client);
    free(http);
}
