#define DBG_TAG "weather_http"
#include "mt_log.h"

#include "weather_service_internal.h"

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "network_request.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define WEATHER_CONTENT_TYPE_MAX 63U
#define WEATHER_RETRY_AFTER_MAX  31U

typedef struct weather_http_context
{
    uint8_t *body;
    size_t size;
    size_t limit;
    unsigned data_events;
    char content_type[WEATHER_CONTENT_TYPE_MAX + 1U];
    char retry_after[WEATHER_RETRY_AFTER_MAX + 1U];
    bool overflow;
    bool content_type_seen;
    bool retry_after_seen;
    bool content_type_overflow;
    bool retry_after_overflow;
} weather_http_context_t;

static atomic_ullong s_cancel_generation = 0U;
static portMUX_TYPE s_active_client_lock = portMUX_INITIALIZER_UNLOCKED;
static uintptr_t s_active_client = (uintptr_t)NULL;
static unsigned s_active_client_readers;

static void _weather_port_secure_clear(void *memory, size_t size)
{
    volatile uint8_t *bytes = memory;
    while (size > 0U)
    {
        *bytes = 0U;
        ++bytes;
        --size;
    }
}

static esp_err_t _weather_port_http_event(esp_http_client_event_t *event)
{
    weather_http_context_t *context = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_CONNECTED)
    {
        LOG_D("HTTP connected");
        return ESP_OK;
    }
    if (event->event_id == HTTP_EVENT_ON_HEADER &&
            event->header_key != NULL && event->header_value != NULL)
    {
        char *target = NULL;
        size_t capacity = 0U;
        bool *seen = NULL;
        bool *overflow = NULL;
        if (strcasecmp(event->header_key, "Content-Type") == 0)
        {
            target = context->content_type;
            capacity = sizeof(context->content_type);
            seen = &context->content_type_seen;
            overflow = &context->content_type_overflow;
        }
        else if (strcasecmp(event->header_key, "Retry-After") == 0)
        {
            target = context->retry_after;
            capacity = sizeof(context->retry_after);
            seen = &context->retry_after_seen;
            overflow = &context->retry_after_overflow;
        }
        if (target != NULL)
        {
            size_t length = strlen(event->header_value);
            *seen = true;
            if (length >= capacity)
            {
                *overflow = true;
                target[0] = '\0';
            }
            else
            {
                memcpy(target, event->header_value, length + 1U);
            }
            LOG_D("HTTP response header captured: %s",
                  target == context->content_type ? "content-type" :
                  "retry-after");
        }
        return ESP_OK;
    }
    if (event->event_id == HTTP_EVENT_ON_HEADERS_COMPLETE)
    {
        LOG_D("HTTP headers complete: content-type=%s retry-after=%s",
              context->content_type_seen ? "seen" : "missing",
              context->retry_after_seen ? "seen" : "missing");
        return ESP_OK;
    }
    if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0)
    {
        if (event->event_id == HTTP_EVENT_ON_FINISH)
        {
            LOG_D("HTTP response complete: bytes=%u data_events=%u",
                  (unsigned)context->size, context->data_events);
        }
        else if (event->event_id == HTTP_EVENT_DISCONNECTED)
        {
            LOG_D("HTTP disconnected");
        }
        return ESP_OK;
    }
    size_t length = (size_t)event->data_len;
    if (context->data_events == 0U)
    {
        LOG_D("HTTP first response data: bytes=%u", (unsigned)length);
    }
    ++context->data_events;
    if (length > context->limit - context->size)
    {
        context->overflow = true;
        return ESP_ERR_INVALID_SIZE;
    }
    memcpy(context->body + context->size, event->data, length);
    context->size += length;
    return ESP_OK;
}

static esp_err_t _weather_port_set_header(esp_http_client_handle_t client,
        const char *name, const char *value)
{
    return esp_http_client_set_header(client, name, value);
}

static bool _weather_port_json_content_type(const weather_http_context_t *context)
{
    static const char expected[] = "application/json";
    if (!context->content_type_seen || context->content_type_overflow)
    {
        return false;
    }
    const char *value = context->content_type;
    while (*value == ' ' || *value == '\t')
    {
        ++value;
    }
    if (strncasecmp(value, expected, sizeof(expected) - 1U) != 0)
    {
        return false;
    }
    value += sizeof(expected) - 1U;
    while (*value == ' ' || *value == '\t')
    {
        ++value;
    }
    return *value == '\0' || *value == ';';
}

static uint32_t _weather_port_retry_after(
    const weather_http_context_t *context)
{
    if (!context->retry_after_seen || context->retry_after_overflow ||
            context->retry_after[0] == '\0')
    {
        return 0U;
    }
    uint32_t seconds = 0U;
    for (const char *value = context->retry_after; *value != '\0'; ++value)
    {
        if (*value < '0' || *value > '9')
        {
            return 0U;
        }
        if (seconds < 3600U)
        {
            uint32_t digit = (uint32_t)(*value - '0');
            seconds = seconds > 360U ? 3600U : seconds * 10U + digit;
            if (seconds > 3600U)
            {
                seconds = 3600U;
            }
        }
    }
    return seconds;
}

static esp_err_t _weather_port_coordinate(esp_http_client_handle_t client,
        const char *name, int16_t e2)
{
    char value[12];
    const unsigned magnitude = (unsigned)abs((int)e2);
    snprintf(value, sizeof(value), "%s%u.%02u", e2 < 0 ? "-" : "",
             magnitude / 100U, magnitude % 100U);
    return _weather_port_set_header(client, name, value);
}

esp_err_t weather_service_port_http_get(
    const char *url, const char *token, size_t response_limit,
    uint32_t timeout_ms, uint64_t cancel_generation,
    const weather_phone_location_t *phone, const char *known_location_key,
    weather_service_http_result_t *result)
{
    if (url == NULL || result == NULL || response_limit == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    memset(result, 0, sizeof(*result));
    if (cancel_generation != weather_service_port_cancel_generation())
    {
        return ESP_ERR_INVALID_STATE;
    }
    weather_http_context_t context =
    {
        .limit = response_limit,
    };
    context.body = heap_caps_malloc(response_limit + 1U,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (context.body == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    const bool async_https = strncmp(url, "https://", 8U) == 0;
    esp_http_client_config_t config =
    {
        .url = url,
        .event_handler = _weather_port_http_event,
        .user_data = &context,
        .timeout_ms = (int)timeout_ms,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .buffer_size = 1024,
        .buffer_size_tx = 1024,
        .keep_alive_enable = false,
        .is_async = async_https,
    };
    network_request_t request;
    esp_err_t error = network_request_init(&request, &config, false);
    if (error != ESP_OK)
    {
        heap_caps_free(context.body);
        /* INVALID_STATE is reserved for a superseded worker session. A route
         * or clock race must instead use the normal transport retry budget. */
        return error == ESP_ERR_INVALID_STATE ? ESP_FAIL : error;
    }
    esp_http_client_handle_t client = request.client;
    bool active = false;
    taskENTER_CRITICAL(&s_active_client_lock);
    if (s_active_client == (uintptr_t)NULL)
    {
        s_active_client = (uintptr_t)request.http;
        active = true;
    }
    taskEXIT_CRITICAL(&s_active_client_lock);
    if (!active)
    {
        network_request_finish(&request, ESP_ERR_INVALID_STATE);
        heap_caps_free(context.body);
        return ESP_ERR_INVALID_STATE;
    }
    char authorization[320] = {0};
    if (token != NULL && token[0] != '\0')
    {
        int count = snprintf(authorization, sizeof(authorization),
                             "Bearer %s", token);
        if (count < 0 || (size_t)count >= sizeof(authorization))
        {
            error = ESP_ERR_INVALID_SIZE;
            goto exit;
        }
        error = _weather_port_set_header(client, "Authorization",
                                         authorization);
        if (error != ESP_OK)
        {
            error = ESP_ERR_INVALID_ARG;
            goto exit;
        }
    }
    if (phone != NULL &&
            (_weather_port_coordinate(client, "X-MT-Location-Latitude", phone->latitude_e2) != ESP_OK ||
             _weather_port_coordinate(client, "X-MT-Location-Longitude", phone->longitude_e2) != ESP_OK ||
             _weather_port_set_header(client, "X-MT-Location-Provider", "android") != ESP_OK))
    {
        error = ESP_ERR_INVALID_ARG;
        goto exit;
    }
    if (known_location_key != NULL &&
            _weather_port_set_header(client, "X-MT-Known-Location-Key",
                                     known_location_key) != ESP_OK)
    {
        error = ESP_ERR_INVALID_ARG;
        goto exit;
    }
    error = _weather_port_set_header(client, "Accept", "application/json");
    if (error != ESP_OK)
    {
        error = ESP_ERR_INVALID_ARG;
        goto exit;
    }
    error = _weather_port_set_header(client, "User-Agent",
                                     "MicroTech-weather/1");
    if (error != ESP_OK)
    {
        error = ESP_ERR_INVALID_ARG;
        goto exit;
    }
    LOG_D("HTTP request started: limit=%u timeout_ms=%u",
          (unsigned)response_limit, (unsigned)timeout_ms);
    const int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    for (;;)
    {
        if (cancel_generation != weather_service_port_cancel_generation())
        {
            error = ESP_ERR_INVALID_STATE;
            break;
        }
        /* A resumed async perform may block on a write. Give it only
         * the remaining budget for the whole request. */
        const int64_t remaining_us = deadline_us - esp_timer_get_time();
        if (remaining_us <= 0)
        {
            error = ESP_ERR_TIMEOUT;
            break;
        }
        const int remaining_ms = (int)((remaining_us + 999) / 1000);
        error = esp_http_client_set_timeout_ms(client, remaining_ms);
        if (error != ESP_OK)
        {
            break;
        }
        error = esp_http_client_perform(client);
        if (error != ESP_ERR_HTTP_EAGAIN)
        {
            break;
        }
        const int64_t wait_us = deadline_us - esp_timer_get_time();
        if (wait_us > 0)
        {
            const uint32_t delay_ms = wait_us >= 10000 ? 10U : (uint32_t)((wait_us + 999) / 1000);
            const TickType_t ticks = pdMS_TO_TICKS(delay_ms);
            vTaskDelay(ticks ? ticks : 1U);
        }
    }
    if (cancel_generation != weather_service_port_cancel_generation())
    {
        error = ESP_ERR_INVALID_STATE;
    }
    if (error == ESP_OK)
    {
        result->status_code = esp_http_client_get_status_code(client);
        result->retry_after_seconds = _weather_port_retry_after(&context);
    }
    LOG_D("HTTP perform returned: error=%s status=%d bytes=%u "
          "content-type=%s retry-after=%s overflow=%s",
          esp_err_to_name(error), result->status_code, (unsigned)context.size,
          context.content_type_seen ? "seen" : "missing",
          context.retry_after_seen ? "seen" : "missing",
          context.overflow ? "yes" : "no");
    if (error == ESP_OK && context.overflow)
    {
        error = ESP_ERR_INVALID_SIZE;
    }
    if (error == ESP_OK && result->status_code == 200)
    {
        if (!_weather_port_json_content_type(&context))
        {
            error = ESP_ERR_INVALID_RESPONSE;
        }
    }
    if (error == ESP_OK)
    {
        context.body[context.size] = '\0';
        result->body = context.body;
        result->body_size = context.size;
        context.body = NULL;
    }

exit:
    if (active)
    {
        taskENTER_CRITICAL(&s_active_client_lock);
        if (s_active_client == (uintptr_t)request.http)
        {
            s_active_client = (uintptr_t)NULL;
        }
        while (s_active_client_readers != 0U)
        {
            taskEXIT_CRITICAL(&s_active_client_lock);
            vTaskDelay(1U);
            taskENTER_CRITICAL(&s_active_client_lock);
        }
        taskEXIT_CRITICAL(&s_active_client_lock);
    }
    _weather_port_secure_clear(authorization, sizeof(authorization));
    network_request_finish(&request, error);
    heap_caps_free(context.body);
    return error;
}

void weather_service_port_http_result_release(
    weather_service_http_result_t *result)
{
    if (result != NULL)
    {
        heap_caps_free(result->body);
        memset(result, 0, sizeof(*result));
    }
}

uint64_t weather_service_port_cancel_generation(void)
{
    return atomic_load_explicit(&s_cancel_generation, memory_order_acquire);
}

void weather_service_port_cancel(void)
{
    atomic_fetch_add_explicit(&s_cancel_generation, 1U, memory_order_acq_rel);
    uintptr_t value = (uintptr_t)NULL;
    taskENTER_CRITICAL(&s_active_client_lock);
    value = s_active_client;
    if (value != (uintptr_t)NULL)
    {
        ++s_active_client_readers;
    }
    taskEXIT_CRITICAL(&s_active_client_lock);
    if (value != (uintptr_t)NULL)
    {
        network_http_cancel((network_http_t *)value);
        taskENTER_CRITICAL(&s_active_client_lock);
        --s_active_client_readers;
        taskEXIT_CRITICAL(&s_active_client_lock);
    }
}

int64_t weather_service_port_now_seconds(void)
{
    return (int64_t)time(NULL);
}

int64_t weather_service_port_now_milliseconds(void)
{
    return esp_timer_get_time() / 1000;
}

uint32_t weather_service_port_random_u32(void)
{
    return esp_random();
}

void *weather_service_port_psram_calloc(size_t count, size_t size)
{
    return heap_caps_calloc(count, size,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void weather_service_port_psram_free(void *memory)
{
    heap_caps_free(memory);
}
