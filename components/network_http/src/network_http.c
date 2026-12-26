#include "network_http.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "device_link_network.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "esp_transport.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"

#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    #define DBG_TAG "network_http"
    #include "mt_log.h"
    #include "esp_heap_caps.h"
#endif

#if NETWORK_HTTP_PROBE_CA
    extern const char probe_ca_start[] asm("_binary_p4_ca_pem_start");
#endif

typedef struct phone_tls
{
    mbedtls_ssl_config config;
    mbedtls_ssl_context ssl;
    mbedtls_x509_crt ca;
    bool custom_ca;
    bool configured;
    bool async;
    uint32_t playback_id;
    int64_t request_deadline_us;
    int64_t deadline_us;
    bool polling;
    dln_connection_t *connection;
    SemaphoreHandle_t lock;
    esp_err_t error;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    int64_t started;
    int64_t connected;
    int64_t secure;
    bool first_byte;
#endif
} phone_tls_t;

struct network_http
{
    esp_http_client_handle_t client;
    esp_transport_handle_t transport;
    atomic_bool cancelled;
    phone_tls_t *tls;
};

/* The initial timeout pays for OPEN, DNS, TCP, TLS and the HTTP exchange together. */
static bool _network_http_begin_io(phone_tls_t *tls, int timeout_ms)
{
    int64_t now = esp_timer_get_time();
    if (now >= tls->request_deadline_us)
    {
        tls->error = ESP_ERR_TIMEOUT;
        errno = ETIMEDOUT;
        return false;
    }
    int64_t deadline = timeout_ms < 0 ? INT64_MAX : now + (int64_t)timeout_ms * 1000;
    tls->deadline_us = deadline < tls->request_deadline_us ? deadline : tls->request_deadline_us;
    return true;
}

static uint32_t _network_http_remaining(const phone_tls_t *tls)
{
    if (tls->polling)
    {
        return 0;
    }
    if (tls->deadline_us == INT64_MAX)
    {
        return UINT32_MAX;
    }
    int64_t left = tls->deadline_us - esp_timer_get_time();
    return left > 0 ? (uint32_t)((left + 999) / 1000) : 0;
}

static int _network_http_bio_result(phone_tls_t *tls, esp_err_t err, size_t count, int retry)
{
    if (err == ESP_OK)
    {
        return (int)count;
    }
    if (err == ESP_ERR_TIMEOUT)
    {
        return retry;
    }
    tls->error = err;
    return MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int _network_http_recv(void *context, unsigned char *data, size_t size)
{
    phone_tls_t *tls = context;
    size_t count = 0;
    esp_err_t err = dln_read(tls->connection, data, size, &count, _network_http_remaining(tls));
    return _network_http_bio_result(tls, err, count, MBEDTLS_ERR_SSL_WANT_READ);
}

static int _network_http_send(void *context, const unsigned char *data, size_t size)
{
    phone_tls_t *tls = context;
    size_t count = 0;
    esp_err_t err = dln_write(tls->connection, data, size, &count, _network_http_remaining(tls));
    return _network_http_bio_result(tls, err, count, MBEDTLS_ERR_SSL_WANT_WRITE);
}

static int _network_http_close(esp_transport_handle_t transport)
{
    network_http_t *http = esp_transport_get_context_data(transport);
    phone_tls_t *tls = http->tls;
    if (tls->configured)
    {
        tls->polling = true;
        if (tls->error == ESP_OK && !atomic_load(&http->cancelled))
        {
            (void)mbedtls_ssl_close_notify(&tls->ssl);
        }
        mbedtls_ssl_free(&tls->ssl);
        mbedtls_ssl_config_free(&tls->config);
        tls->configured = false;
    }
    xSemaphoreTake(tls->lock, portMAX_DELAY);
    dln_connection_t *connection = tls->connection;
    tls->connection = NULL;
    xSemaphoreGive(tls->lock);
    if (connection)
    {
        if (tls->error != ESP_OK)
        {
            dln_cancel(connection);
        }
        dln_close(connection);
    }
    return 0;
}

static esp_err_t _network_http_configure(phone_tls_t *tls, const char *host)
{
    mbedtls_ssl_init(&tls->ssl);
    mbedtls_ssl_config_init(&tls->config);
    tls->configured = true;
    if (mbedtls_ssl_config_defaults(&tls->config, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0)
    {
        return ESP_ERR_NO_MEM;
    }
    mbedtls_ssl_conf_authmode(&tls->config, MBEDTLS_SSL_VERIFY_REQUIRED);
    if (tls->custom_ca)
    {
        mbedtls_ssl_conf_ca_chain(&tls->config, &tls->ca, NULL);
    }
    else if (esp_crt_bundle_attach(&tls->config) != ESP_OK)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (mbedtls_ssl_setup(&tls->ssl, &tls->config) != 0 ||
            mbedtls_ssl_set_hostname(&tls->ssl, host) != 0)
    {
        return ESP_ERR_NO_MEM;
    }
    mbedtls_ssl_set_bio(&tls->ssl, tls, _network_http_send, _network_http_recv, NULL);
    return ESP_OK;
}

static bool _network_http_would_block(int code)
{
    return code == MBEDTLS_ERR_SSL_WANT_READ || code == MBEDTLS_ERR_SSL_WANT_WRITE;
}

static esp_err_t _network_http_start(network_http_t *http, const char *host, int port, int timeout_ms)
{
    phone_tls_t *tls = http->tls;
    if (port != 443 || esp_http_client_get_transport_type(http->client) != HTTP_TRANSPORT_OVER_SSL)
    {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!_network_http_begin_io(tls, timeout_ms))
    {
        return ESP_ERR_TIMEOUT;
    }
    tls->request_deadline_us = tls->deadline_us;
    tls->polling = tls->async;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    tls->started = esp_timer_get_time();
    tls->first_byte = false;
#endif
    xSemaphoreTake(tls->lock, portMAX_DELAY);
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (!atomic_load(&http->cancelled))
    {
        err = tls->playback_id ?
              dln_playback_begin(host, port, tls->playback_id, &tls->connection) :
              dln_connect_begin(host, port, false, &tls->connection);
    }
    xSemaphoreGive(tls->lock);
    return err;
}

/* IDF asynchronous connect uses 0 for in-progress, 1 for success and -1 for failure. */
static int _network_http_connect_async(esp_transport_handle_t transport, const char *host,
                                       int port, int timeout_ms)
{
    network_http_t *http = esp_transport_get_context_data(transport);
    phone_tls_t *tls = http->tls;
    esp_err_t err = ESP_OK;
    if (!tls->connection)
    {
        tls->error = ESP_OK;
        err = _network_http_start(http, host, port, timeout_ms);
        if (err != ESP_OK)
        {
            goto exit;
        }
    }
    if (atomic_load(&http->cancelled) || esp_timer_get_time() >= tls->request_deadline_us)
    {
        err = ESP_ERR_TIMEOUT;
        goto exit;
    }
    if (!tls->configured)
    {
        err = dln_connect_wait(tls->connection, _network_http_remaining(tls));
        if (err == ESP_ERR_TIMEOUT && tls->async && esp_timer_get_time() < tls->deadline_us)
        {
            return 0;
        }
        if (err != ESP_OK)
        {
            goto exit;
        }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        tls->connected = esp_timer_get_time();
#endif
        err = _network_http_configure(tls, host);
        if (err != ESP_OK)
        {
            goto exit;
        }
    }
    /* Concurrent certificate checks contend for the same accelerator.
     * Share one CPU step at a time, never a socket wait or a full handshake. */
    static atomic_flag handshake_busy = ATOMIC_FLAG_INIT;
    if (atomic_flag_test_and_set(&handshake_busy))
    {
        return 0;
    }
    tls->polling = true;
    const int result = mbedtls_ssl_handshake_step(&tls->ssl);
    tls->polling = tls->async;
    atomic_flag_clear(&handshake_busy);

    if (_network_http_would_block(result))
    {
        if (tls->async)
        {
            return 0;
        }
        err = dln_poll(tls->connection, result == MBEDTLS_ERR_SSL_WANT_WRITE,
                       _network_http_remaining(tls));
        if (err == ESP_OK)
        {
            return 0;
        }
    }
    else if (result == 0 && !mbedtls_ssl_is_handshake_over(&tls->ssl))
    {
        return 0;
    }
    else if (result != 0 || mbedtls_ssl_get_verify_result(&tls->ssl) != 0)
    {
        err = tls->error == ESP_OK ? ESP_ERR_INVALID_RESPONSE : tls->error;
    }
exit:
    if (err != ESP_OK || atomic_load(&http->cancelled))
    {
        tls->error = atomic_load(&http->cancelled) ? ESP_ERR_INVALID_STATE : err;
        _network_http_close(transport);
        return -1;
    }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    tls->secure = esp_timer_get_time();
    LOG_I("DLN_PHASE connect_ms=%u tls_ms=%u heap=%u",
          (unsigned)((tls->connected - tls->started) / 1000),
          (unsigned)((tls->secure - tls->connected) / 1000),
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
#endif
    return 1;
}

static int _network_http_connect(esp_transport_handle_t transport, const char *host,
                                 int port, int timeout_ms)
{
    network_http_t *http = esp_transport_get_context_data(transport);
    phone_tls_t *tls = http->tls;
    /* The phone may still be draining the previous socket after a redirect
     * or track change. Retry only a refused CONNECT, within the original
     * request deadline, before sending any HTTP data. */
    for (uint32_t delay_ms = 50U; ; delay_ms *= 2U)
    {
        int state;
        while ((state = _network_http_connect_async(transport, host, port, timeout_ms)) == 0)
        {
            /* Async clients already yield between polls. */
            vTaskDelay(2);
        }
        if (state == 1)
        {
            return 0;
        }
        if (tls->error != ESP_ERR_NOT_FINISHED || delay_ms > 400U ||
                _network_http_remaining(tls) <= delay_ms)
        {
            return -1;
        }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        LOG_I("phone CONNECT busy, retry in %u ms", (unsigned)delay_ms);
#endif
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

static int _network_http_read(esp_transport_handle_t transport, char *data, int size, int timeout_ms)
{
    network_http_t *http = esp_transport_get_context_data(transport);
    phone_tls_t *tls = http->tls;
    if (!_network_http_begin_io(tls, timeout_ms))
    {
        return ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT;
    }
    tls->polling = tls->async;
    int result = mbedtls_ssl_read(&tls->ssl, (unsigned char *)data, size);
    if (atomic_load(&http->cancelled))
    {
        /* Return control to the synchronous reader. IDF reports EAGAIN
         * or the partial byte count and the owner observes cancellation. */
        tls->error = ESP_ERR_INVALID_STATE;
        errno = 0;
        return ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT;
    }
    if (result > 0)
    {
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        if (!tls->first_byte)
        {
            tls->first_byte = true;
            LOG_I("DLN_PHASE first_ms=%u", (unsigned)((esp_timer_get_time() - tls->started) / 1000));
        }
#endif
        tls->error = ESP_OK;
        return result;
    }
    if (_network_http_would_block(result))
    {
        errno = EAGAIN;
        if (tls->async)
        {
            /* Async perform checks errno. Zero is logged as a real header timeout by IDF. */
            return ERR_TCP_TRANSPORT_CONNECTION_FAILED;
        }
        tls->error = ESP_ERR_TIMEOUT;
        return ERR_TCP_TRANSPORT_CONNECTION_TIMEOUT;
    }
    if (result == 0 || result == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
    {
        errno = ENOTCONN;
        return ERR_TCP_TRANSPORT_CONNECTION_CLOSED_BY_FIN;
    }
    if (tls->error == ESP_OK)
    {
        tls->error = ESP_ERR_INVALID_RESPONSE;
    }
    errno = EIO;
    return ERR_TCP_TRANSPORT_CONNECTION_FAILED;
}

static int _network_http_write(esp_transport_handle_t transport, const char *data,
                               int size, int timeout_ms)
{
    network_http_t *http = esp_transport_get_context_data(transport);
    phone_tls_t *tls = http->tls;
    if (esp_http_client_get_transport_type(http->client) != HTTP_TRANSPORT_OVER_SSL)
    {
        tls->error = ESP_ERR_NOT_SUPPORTED;
        errno = EPROTONOSUPPORT;
        return ERR_TCP_TRANSPORT_CONNECTION_FAILED;
    }
    /* esp_http_client closes on a zero-length header write, including in async mode. */
    if (!_network_http_begin_io(tls, timeout_ms))
    {
        return ERR_TCP_TRANSPORT_CONNECTION_FAILED;
    }
    tls->polling = false;
    int result = mbedtls_ssl_write(&tls->ssl, (const unsigned char *)data, size);
    if (result > 0)
    {
        return result;
    }
    if (tls->error == ESP_OK)
    {
        tls->error = _network_http_would_block(result) ? ESP_ERR_TIMEOUT : ESP_FAIL;
    }
    errno = tls->error == ESP_ERR_TIMEOUT ? ETIMEDOUT : EIO;
    return ERR_TCP_TRANSPORT_CONNECTION_FAILED;
}

static int _network_http_poll(esp_transport_handle_t transport, bool writing, int timeout_ms)
{
    network_http_t *http = esp_transport_get_context_data(transport);
    phone_tls_t *tls = http->tls;
    if (!tls->connection || atomic_load(&http->cancelled))
    {
        return -1;
    }
    if (!_network_http_begin_io(tls, timeout_ms))
    {
        return 0;
    }
    if (!writing && mbedtls_ssl_get_bytes_avail(&tls->ssl))
    {
        return 1;
    }
    tls->polling = tls->async;
    esp_err_t err = dln_poll(tls->connection, writing, _network_http_remaining(tls));
    if (err == ESP_OK)
    {
        return 1;
    }
    return err == ESP_ERR_TIMEOUT ? 0 : -1;
}

static int _network_http_poll_read(esp_transport_handle_t transport, int timeout_ms)
{
    return _network_http_poll(transport, false, timeout_ms);
}

static int _network_http_poll_write(esp_transport_handle_t transport, int timeout_ms)
{
    return _network_http_poll(transport, true, timeout_ms);
}

static esp_err_t _network_http_transport(network_http_t *http, esp_http_client_config_t *config,
        bool playback)
{
#if CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_TRANSPORT
    if (strncmp(config->url, "https://", 8) != 0 || config->skip_cert_common_name_check ||
            config->common_name || config->transport)
    {
        return ESP_ERR_INVALID_ARG;
    }
    http->tls = calloc(1, sizeof(*http->tls));
    phone_tls_t *tls = http->tls;
    if (!tls)
    {
        return ESP_ERR_NO_MEM;
    }
    tls->async = config->is_async;
    tls->playback_id = playback ? dln_playback_id() : 0;
    if (playback && !tls->playback_id)
    {
        return ESP_ERR_INVALID_STATE;
    }
    tls->request_deadline_us = INT64_MAX;
    mbedtls_x509_crt_init(&tls->ca);
    if (config->cert_pem)
    {
        size_t length = config->cert_len ? config->cert_len : strlen(config->cert_pem) + 1;
        if (mbedtls_x509_crt_parse(&tls->ca, (const unsigned char *)config->cert_pem, length) != 0)
        {
            return ESP_ERR_INVALID_ARG;
        }
        tls->custom_ca = true;
    }
    tls->lock = xSemaphoreCreateMutex();
    http->transport = esp_transport_init();
    if (!tls->lock || !http->transport)
    {
        return ESP_ERR_NO_MEM;
    }
    esp_transport_set_context_data(http->transport, http);
    esp_transport_set_func(http->transport, _network_http_connect, _network_http_read,
                           _network_http_write, _network_http_close, _network_http_poll_read,
                           _network_http_poll_write, _network_http_close);
    esp_transport_set_async_connect_func(http->transport, _network_http_connect_async);
    config->transport = http->transport;
    return ESP_OK;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t network_http_init(esp_http_client_config_t *config, bool phone,
                            bool playback, network_http_t **out)
{
    if (!out)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!config || !config->url)
    {
        return ESP_ERR_INVALID_ARG;
    }
    network_http_t *http = calloc(1, sizeof(*http));
    if (!http)
    {
        return ESP_ERR_NO_MEM;
    }
    atomic_init(&http->cancelled, false);
    esp_http_client_config_t local = *config;
    esp_err_t err = ESP_OK;
    if (phone)
    {
#if NETWORK_HTTP_PROBE_CA
        static const char fixture[] = "https://bench.microtech.test/";
        if (strncmp(local.url, fixture, sizeof(fixture) - 1) == 0)
        {
            local.cert_pem = probe_ca_start;
            local.cert_len = 0;
            local.crt_bundle_attach = NULL;
        }
#endif
        err = _network_http_transport(http, &local, playback);
        if (err != ESP_OK)
        {
            goto exit;
        }
    }
    http->client = esp_http_client_init(&local);
    if (!http->client)
    {
        err = ESP_ERR_NO_MEM;
        goto exit;
    }
    *out = http;
exit:
    if (err != ESP_OK)
    {
        network_http_cleanup(http);
    }
    return err;
}

esp_http_client_handle_t network_http_client(network_http_t *http)
{
    return http ? http->client : NULL;
}

uint32_t network_http_playback_id(const network_http_t *http)
{
    if (!http)
    {
        return dln_playback_id();
    }
    return http->tls ? http->tls->playback_id : 0;
}

void network_http_stream_body(network_http_t *http)
{
    if (http && http->tls)
    {
        http->tls->request_deadline_us = INT64_MAX;
    }
}

void network_http_cancel(network_http_t *http)
{
    if (!http || atomic_exchange(&http->cancelled, true))
    {
        return;
    }
    phone_tls_t *tls = http->tls;
    if (tls)
    {
        xSemaphoreTake(tls->lock, portMAX_DELAY);
        dln_cancel(tls->connection);
        xSemaphoreGive(tls->lock);
    }
    else
    {
        /* Leave destruction of TLS and socket ownership to the I/O task. */
        int fd = esp_http_client_get_socket(http->client);
        if (fd >= 0)
        {
            shutdown(fd, SHUT_RDWR);
        }
    }
}

esp_err_t network_http_error(network_http_t *http)
{
    if (!http || atomic_load(&http->cancelled))
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (http->tls)
    {
        return http->tls->error;
    }
    int code = 0;
    int flags = 0;
    esp_err_t err = esp_http_client_get_and_clear_last_tls_error(http->client, &code, &flags);
    if (flags || err == ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED ||
            err == ESP_ERR_MBEDTLS_X509_CRT_PARSE_FAILED ||
            err == ESP_ERR_MBEDTLS_SSL_SET_HOSTNAME_FAILED)
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    switch (err)
    {
    case ESP_ERR_ESP_TLS_CONNECTION_TIMEOUT:
    case ESP_ERR_ESP_TLS_SERVER_HANDSHAKE_TIMEOUT:
        return ESP_ERR_TIMEOUT;
    case ESP_ERR_ESP_TLS_CANNOT_RESOLVE_HOSTNAME:
    case ESP_ERR_ESP_TLS_FAILED_CONNECT_TO_HOST:
    case ESP_ERR_ESP_TLS_TCP_CLOSED_FIN:
    case ESP_ERR_MBEDTLS_SSL_READ_FAILED:
    case ESP_ERR_MBEDTLS_SSL_WRITE_FAILED:
        return ESP_FAIL;
    default:
        return err == ESP_FAIL ? ESP_OK : err;
    }
}

void network_http_cleanup(network_http_t *http)
{
    if (!http)
    {
        return;
    }
    if (http->client)
    {
        esp_http_client_cleanup(http->client);
    }
    if (http->transport)
    {
        esp_transport_destroy(http->transport);
    }
    if (http->tls)
    {
        if (http->tls->lock)
        {
            vSemaphoreDelete(http->tls->lock);
        }
        mbedtls_x509_crt_free(&http->tls->ca);
        free(http->tls);
    }
    free(http);
}
