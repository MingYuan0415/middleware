#define DBG_TAG "device_stream"
#include "mt_log.h"

#include "ble_stream.h"
#include "ble_link_service.h"
#include "ble_link_session.h"
#include "ble_runtime.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && CONFIG_SPIRAM_XIP_FROM_PSRAM
    #include "freertos/idf_additions.h"
    #define STREAM_EXTERNAL_STACK 1
#else
    #define STREAM_EXTERNAL_STACK 0
#endif

#define STREAM_RX_LOW_WATER (BLE_STREAM_RX_SLOTS / 2U)
#define STREAM_RX_BATCH ((BLE_STREAM_RX_SLOTS + 3U) / 4U)
#define STREAM_RX_EMPTY_BATCH 1U
#define STREAM_HANDSHAKE_MS 20000U
#define STREAM_PEER_CLOSE_MS 750U
#define STREAM_CONSUMED_STEP 65536U
#define STREAM_TX_WINDOW (2U * STREAM_CONSUMED_STEP)
#define STREAM_WORKER_STACK 10240U
#define STREAM_IO_STACK 3072U
#define STREAM_PRIORITY 4U

enum
{
    STREAM_OPEN_OK = 0,
    STREAM_OPEN_UNSUPPORTED = 1,
    STREAM_OPEN_BUSY = 2,
    STREAM_OPEN_DENIED = 3,
};

typedef struct stream_packet
{
    size_t size;
    uint8_t bytes[BLE_STREAM_MTU];
} stream_packet_t;

#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
typedef struct stream_file_stats
{
    bool handled;
    int internal_min;
    size_t internal_free;
    size_t psram_free;
} stream_file_stats_t;
#endif

typedef struct stream_retry
{
    TickType_t at;
    TickType_t delay;
    TickType_t start;
    uint8_t step;
    ble_stream_send_result_t cause;
} stream_retry_t;

typedef struct stream_stats
{
    uint32_t timer_wakes;
    uint32_t event_wakes;
    uint32_t tx_no_credits;
    uint32_t tx_no_memory;
    uint32_t tx_busy;
    uint32_t rx_retries;
    uint32_t close_retries;
    uint32_t window_waits;
    uint32_t stalls;
    TickType_t retry_ticks;
    TickType_t blocked_at;
    TickType_t blocked_ticks;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    unsigned rx_peak;
    unsigned rx_empty_credits;
    unsigned rx_grants;
#endif
} stream_stats_t;

typedef struct stream_report
{
    stream_stats_t stats;
    uint32_t generation;
    uint8_t purpose;
} stream_report_t;

struct device_stream
{
    void *channel;
    uint32_t generation;
    uint16_t handle;
    uint16_t stream_id;
    bool connected;
    bool opening;
    bool closed;
    bool disconnecting;
    bool worker;
    uint8_t request[2];
    uint8_t request_size;
    uint8_t purpose;
    bool binding_valid;
    uint32_t network_ticket;
    uint8_t capabilities;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    bool file_handled;
    bool monitoring;
#endif
    uint8_t binding[16];
    TickType_t progress;
    stream_retry_t tx_retry;
    stream_retry_t rx_retry;
    stream_retry_t close_retry;
    stream_stats_t stats;
    uint8_t activity;

    SemaphoreHandle_t readable;
    stream_packet_t *rx;
    unsigned head;
    unsigned count;
    size_t offset;
    unsigned refill_at;

    SemaphoreHandle_t writable;
    uint8_t tx[BLE_STREAM_TX_MAX];
    size_t tx_limit;
    size_t tx_size;
    uint64_t tx_sent;
    uint64_t tx_consumed;
    bool window_blocked;
    bool stalled;
};

/* A channel and its session worker each own one reference. Disconnect detaches
 * the channel immediately. A retiring worker can only see its closed stream. */
static device_stream_t *s_channels[BLE_STREAM_CHANNELS];
static unsigned s_channel_count;
static unsigned s_first_channel;
static uint16_t s_last_stream_id;
static uint8_t s_claimed_purposes;
static bool s_network_worker;
static bool s_online;
static bool s_stopping;
static bool s_io_running;
static device_stream_file_handler_t s_handler;
static void *s_context;
static const device_stream_network_t *s_network;
static uint32_t s_sub_generation;
static uint16_t s_sub_handle;
static TickType_t s_notify_delay;
static TickType_t s_notify_at;
static atomic_bool s_dirty;
static SemaphoreHandle_t s_lock;
#if !CONFIG_BT_BLUEDROID_ENABLED
    static atomic_bool s_timer_wake;
    static SemaphoreHandle_t s_wake;
    static SemaphoreHandle_t s_pumped;
#endif

static void _stream_detach(unsigned index, stream_report_t *report);
static void _stream_report(const stream_report_t *report);
static void _stream_worker(void *arg);

static void _stream_wake(void)
{
#if CONFIG_BT_BLUEDROID_ENABLED
    /* Atomic request and binary wake only. Safe even under the provider lock. */
    ble_stream_schedule();
#else
    xSemaphoreGive(s_wake);
#endif
}

static device_stream_t *_stream_find(void *channel)
{
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        if (s_channels[i]->channel == channel)
        {
            return s_channels[i];
        }
    }
    return NULL;
}

/* Admission keeps all attached channels on a single authenticated ACL. */
static bool _stream_matches_acl(uint16_t handle, uint32_t generation)
{
    return handle == s_channels[0]->handle && generation == s_channels[0]->generation;
}

static device_stream_t *_stream_by_id(uint16_t id)
{
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        if (s_channels[i]->stream_id == id)
        {
            return s_channels[i];
        }
    }
    return NULL;
}

static void _stream_lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void _stream_unlock(void)
{
    xSemaphoreGive(s_lock);
}

static void _stream_signal(device_stream_t *stream, SemaphoreHandle_t event)
{
    xSemaphoreGive(event);
    if (stream->purpose == BLE_STREAM_NETWORK)
    {
        s_network->wake();
    }
}

static void _stream_activity(uint32_t generation, uint8_t mask, uint8_t value)
{
    /* The owner hook only signals a task. Never call into the socket provider
     * or synchronously publish a service snapshot from this path. */
    if (ble_link_session_update_activity(generation, mask, value))
    {
        ble_link_service_wake_owner();
    }
}

static void _stream_network_activity_locked(uint32_t generation, uint8_t flags)
{
    const uint8_t network = BLE_RUNTIME_ACTIVITY_NETWORK | BLE_RUNTIME_ACTIVITY_PLAYBACK;
    const uint8_t value = ((flags & 1U) ? BLE_RUNTIME_ACTIVITY_NETWORK : 0U) |
                          ((flags & 2U) ? BLE_RUNTIME_ACTIVITY_PLAYBACK : 0U);
    _stream_activity(generation, network, value);
}

void ble_stream_network_activity(uint32_t generation, uint8_t flags)
{
    /* Reading the provider snapshot releases its mutex before this call.
     * An intervening abort or unsubscribe must win over the older flags. */
    _stream_lock();
    if (generation && generation == s_sub_generation && !s_stopping)
    {
        _stream_network_activity_locked(generation, flags);
    }
    _stream_unlock();
}

static void _stream_end_activity(device_stream_t *stream)
{
    if (stream->activity)
    {
        _stream_activity(stream->generation, stream->activity, 0U);
        stream->activity = 0U;
    }
}

static TickType_t _stream_left(TickType_t now, TickType_t start, TickType_t delay)
{
    const TickType_t elapsed = now - start;
    return elapsed < delay ? delay - elapsed : 0U;
}

static void _stream_retry_clear(device_stream_t *stream, stream_retry_t *retry)
{
    if (retry->step)
    {
        stream->stats.retry_ticks += xTaskGetTickCount() - retry->start;
        retry->step = 0U;
    }
}

static void _stream_retry_arm(stream_retry_t *retry, ble_stream_send_result_t cause)
{
    static const uint8_t delays_ms[] = {2U, 2U, 4U, 8U, 16U, 20U};
    retry->at = xTaskGetTickCount();
    if (!retry->step)
    {
        retry->start = retry->at;
    }
    if (retry->cause != cause)
    {
        retry->step = 0U;
        retry->cause = cause;
    }
    if (retry->step < sizeof(delays_ms))
    {
        ++retry->step;
    }
    const TickType_t ticks = pdMS_TO_TICKS(delays_ms[retry->step - 1U]);
    retry->delay = ticks ? ticks : 1U;
}

static bool _stream_retry_due(const stream_retry_t *retry)
{
    return !retry->step || !_stream_left(xTaskGetTickCount(), retry->at, retry->delay);
}

static void _stream_end_block(device_stream_t *stream)
{
    if (stream->stalled || stream->window_blocked)
    {
        stream->stats.blocked_ticks += xTaskGetTickCount() - stream->stats.blocked_at;
        stream->window_blocked = false;
        stream->stalled = false;
    }
}

static void _stream_abort(device_stream_t *stream)
{
    if (!stream->closed)
    {
        stream->closed = true;
        _stream_end_activity(stream);
        _stream_retry_clear(stream, &stream->tx_retry);
        _stream_retry_clear(stream, &stream->rx_retry);
        _stream_end_block(stream);
        stream->progress = xTaskGetTickCount();
        _stream_signal(stream, stream->readable);
        _stream_signal(stream, stream->writable);
        _stream_wake();
    }
}

static bool _stream_live(device_stream_t *stream)
{
    const uint32_t timeout = stream->opening ? STREAM_HANDSHAKE_MS : BLE_STREAM_IDLE_MS;
    if (stream->closed || s_stopping ||
            (stream->purpose == BLE_STREAM_NETWORK &&
             stream->network_ticket != s_network->ticket(stream->generation)) ||
            ble_stream_authorized_generation(stream->handle, false) != stream->generation ||
            xTaskGetTickCount() - stream->progress >= pdMS_TO_TICKS(timeout))
    {
        _stream_abort(stream);
        return false;
    }
    return true;
}

void ble_stream_abort(uint32_t generation)
{
    if (s_lock == NULL)
    {
        return;
    }
    _stream_lock();
    if (!generation || s_sub_generation == generation)
    {
        _stream_network_activity_locked(s_sub_generation, 0U);
        s_sub_generation = 0;
        _stream_wake();
    }
    if (s_network)
    {
        s_network->lost(generation);
    }
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        if (!generation || generation == s_channels[i]->generation)
        {
            _stream_abort(s_channels[i]);
        }
    }
    _stream_unlock();
}

void device_stream_close(device_stream_t *stream)
{
    if (stream)
    {
        _stream_lock();
        _stream_abort(stream);
        _stream_unlock();
    }
}

void ble_stream_host_online(bool online)
{
    static StaticSemaphore_t lock_storage;
    stream_report_t reports[BLE_STREAM_CHANNELS];
    unsigned count = 0U;

    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutexStatic(&lock_storage);
#if !CONFIG_BT_BLUEDROID_ENABLED
        static StaticSemaphore_t wake_storage;
        static StaticSemaphore_t pumped_storage;
        s_wake = xSemaphoreCreateBinaryStatic(&wake_storage);
        s_pumped = xSemaphoreCreateBinaryStatic(&pumped_storage);
#endif
    }
    _stream_lock();
    if (!online)
    {
        _stream_network_activity_locked(s_sub_generation, 0U);
        s_sub_generation = 0;
        atomic_store(&s_dirty, false);
        if (s_network)
        {
            s_network->lost(0);
        }
        while (s_channel_count)
        {
            _stream_detach(s_channel_count - 1U, &reports[count++]);
        }
    }
    s_online = online;
    s_stopping = false;
    _stream_unlock();
    for (unsigned i = 0U; i < count; ++i)
    {
        _stream_report(&reports[i]);
    }
}

esp_err_t device_stream_set_file_handler(device_stream_file_handler_t handler, void *ctx)
{
    /* First registration is serialized with initialization by the caller. */
    if (s_lock == NULL)
    {
        ble_stream_host_online(false);
    }
    _stream_lock();
    if (s_online || s_claimed_purposes || s_channel_count)
    {
        _stream_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_handler = handler;
    s_context = ctx;
    _stream_unlock();
    return ESP_OK;
}

esp_err_t device_stream_set_network(const device_stream_network_t *provider)
{
    if (provider && (!provider->snapshot || !provider->control || !provider->ticket ||
                     !provider->session || !provider->lost || !provider->wake))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock)
    {
        ble_stream_host_online(false);
    }
    _stream_lock();
    if (s_online || s_network_worker || s_channel_count || (provider && s_network))
    {
        _stream_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_network = provider;
    _stream_unlock();
    return ESP_OK;
}

const device_stream_network_t *ble_stream_network_provider(void)
{
    return s_network;
}

void device_stream_network_changed(void)
{
    /* Binary wake is permanent after registration. Never acquire the Stream
     * mutex from the provider lock (abort takes them in the other order). */
    atomic_store(&s_dirty, true);
    _stream_wake();
}

static bool _stream_subscribed(uint16_t handle, uint32_t generation)
{
    return !s_stopping && generation && generation == s_sub_generation && handle == s_sub_handle;
}

void ble_stream_link_changed(uint32_t generation)
{
    if (!s_lock || !generation)
    {
        return;
    }
    _stream_lock();
    if (s_sub_generation == generation && !s_stopping)
    {
        device_stream_network_changed();
    }
    _stream_unlock();
}

bool ble_stream_network_subscribed(uint16_t handle, uint32_t generation)
{
    _stream_lock();
    const bool subscribed = _stream_subscribed(handle, generation);
    _stream_unlock();
    return subscribed;
}

esp_err_t ble_stream_network_control(uint16_t handle, uint32_t generation,
                                     const uint8_t *bytes, size_t length)
{
    /* Serialize policy updates with ACL loss, including revocation from a
     * non-host task after the GATT callback checked the live descriptor. */
    _stream_lock();
    const esp_err_t result = _stream_subscribed(handle, generation) ?
                             s_network->control(generation, bytes, length) : ESP_ERR_INVALID_STATE;
    _stream_unlock();
    return result;
}

uint8_t ble_stream_capabilities(void)
{
    uint8_t caps = s_handler ? BLE_STREAM_FILE | BLE_STREAM_WALLPAPER : 0U;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    caps |= BLE_STREAM_DIAGNOSTICS;
#endif
    if (s_network)
    {
        caps |= BLE_STREAM_NETWORK;
        if (BLE_STREAM_CHANNELS > 1 && s_handler)
        {
            caps |= BLE_STREAM_CONCURRENT_FILES_NETWORK;
        }
    }
    return caps;
}

static bool _stream_wait(SemaphoreHandle_t event, TickType_t start, TickType_t timeout)
{
    const TickType_t elapsed = xTaskGetTickCount() - start;

    return elapsed < timeout && xSemaphoreTake(event, timeout - elapsed) == pdTRUE;
}

esp_err_t device_stream_read(device_stream_t *stream, void *buffer, size_t capacity,
                             size_t *received, uint32_t timeout_ms)
{
    if (received == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *received = 0;
    if (!stream || !buffer || !capacity)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const TickType_t start = xTaskGetTickCount();

    for (;;)
    {
        _stream_lock();
        if (!_stream_live(stream))
        {
            _stream_unlock();
            return ESP_ERR_INVALID_STATE;
        }
        if (stream->count)
        {
            const stream_packet_t *packet = &stream->rx[stream->head];
            const size_t available = packet->size - stream->offset;
            *received = capacity < available ? capacity : available;
            memcpy(buffer, packet->bytes + stream->offset, *received);
            stream->offset += *received;
            if (stream->offset == packet->size)
            {
                stream->offset = 0;
                stream->head = (stream->head + 1U) % BLE_STREAM_RX_SLOTS;
                --stream->count;
                if (BLE_STREAM_RX_SLOTS - stream->count == stream->refill_at)
                {
                    _stream_wake();
                }
            }
            _stream_unlock();
            return ESP_OK;
        }
        _stream_unlock();
        if (!_stream_wait(stream->readable, start, pdMS_TO_TICKS(timeout_ms)))
        {
            return ESP_ERR_TIMEOUT;
        }
    }
}

static size_t _stream_queue(device_stream_t *stream, const uint8_t *bytes, size_t size)
{
    const size_t n = size < stream->tx_limit ? size : stream->tx_limit;
    memcpy(stream->tx, bytes, n);
    stream->tx_size = n;
    /* Whichever of the producer and TX_UNSTALLED arrives second owns the wake. */
    if (!stream->stalled)
    {
        _stream_wake();
    }
    return n;
}

esp_err_t device_stream_network_send(device_stream_t *stream, const uint8_t *bytes,
                                     size_t size, size_t *sent)
{
    if (!stream || !bytes || !size || !sent)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *sent = 0;
    _stream_lock();
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (stream->purpose == BLE_STREAM_NETWORK && _stream_live(stream))
    {
        *sent = stream->tx_size ? 0 : _stream_queue(stream, bytes, size);
        result = *sent ? ESP_OK : ESP_ERR_TIMEOUT;
    }
    _stream_unlock();
    return result;
}

esp_err_t device_stream_write(device_stream_t *stream, const void *buffer, size_t size,
                              uint32_t timeout_ms)
{
    if (!stream || (!buffer && size))
    {
        return ESP_ERR_INVALID_ARG;
    }
    const TickType_t start = xTaskGetTickCount();
    const uint8_t *bytes = buffer;

    while (size)
    {
        _stream_lock();
        if (!_stream_live(stream))
        {
            _stream_unlock();
            return ESP_ERR_INVALID_STATE;
        }
        if (stream->tx_size == 0)
        {
            const size_t n = _stream_queue(stream, bytes, size);
            bytes += n;
            size -= n;
            _stream_unlock();
            continue;
        }
        _stream_unlock();
        if (!_stream_wait(stream->writable, start, pdMS_TO_TICKS(timeout_ms)))
        {
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

esp_err_t ble_stream_read_exact(device_stream_t *stream, uint8_t *bytes, size_t size)
{
    while (size)
    {
        size_t n;
        esp_err_t result = device_stream_read(stream, bytes, size, &n, BLE_STREAM_IDLE_MS);

        if (result != ESP_OK)
        {
            return result;
        }
        bytes += n;
        size -= n;
    }
    return ESP_OK;
}

static bool _stream_start_task(void (*entry)(void *), const char *name, uint32_t stack,
                               void *arg)
{
#if STREAM_EXTERNAL_STACK
    return xTaskCreatePinnedToCoreWithCaps(entry, name, stack, arg, STREAM_PRIORITY, NULL,
                                           CONFIG_MAIN_PROJECT_TASK_CORE_ID,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
#else
    return xTaskCreatePinnedToCore(entry, name, stack, arg, STREAM_PRIORITY, NULL,
                                   CONFIG_MAIN_PROJECT_TASK_CORE_ID) == pdPASS;
#endif
}

static void _stream_exit_task(void)
{
#if STREAM_EXTERNAL_STACK
    vTaskDeleteWithCaps(NULL);
#else
    vTaskDelete(NULL);
#endif
}

/* The host serializes completed OPEN requests in receive order. A partial
 * request holds no purpose. A claim lasts until both references retire. */
static uint8_t _stream_admit(device_stream_t *stream)
{
    const uint8_t purpose = stream->request[1];
    if (!stream->binding_valid)
    {
        return STREAM_OPEN_DENIED;
    }
    if (stream->request[0] != 1 || (purpose != BLE_STREAM_FILE &&
                                    purpose != BLE_STREAM_NETWORK && purpose != BLE_STREAM_DIAGNOSTICS) ||
            !(purpose & stream->capabilities))
    {
        return STREAM_OPEN_UNSUPPORTED;
    }
    const bool concurrent = stream->capabilities & BLE_STREAM_CONCURRENT_FILES_NETWORK;
    if (s_claimed_purposes && (!concurrent || purpose == BLE_STREAM_DIAGNOSTICS ||
                               (s_claimed_purposes & (purpose | BLE_STREAM_DIAGNOSTICS))))
    {
        return STREAM_OPEN_BUSY;
    }
    if (purpose == BLE_STREAM_NETWORK &&
            (!stream->network_ticket || !_stream_subscribed(stream->handle, stream->generation) ||
             stream->network_ticket != s_network->ticket(stream->generation)))
    {
        return STREAM_OPEN_DENIED;
    }
    if (!_stream_start_task(_stream_worker, "stream_session", STREAM_WORKER_STACK, stream))
    {
        return STREAM_OPEN_BUSY;
    }
    stream->worker = true;
    stream->purpose = purpose;
    s_claimed_purposes |= purpose;
    if (purpose == BLE_STREAM_NETWORK)
    {
        s_network_worker = true;
    }
    do
    {
        ++s_last_stream_id;
    }
    while (!s_last_stream_id || _stream_by_id(s_last_stream_id));
    stream->stream_id = s_last_stream_id;
    return STREAM_OPEN_OK;
}

static size_t _stream_open(device_stream_t *stream, const uint8_t *bytes, size_t size)
{
    const size_t remaining = sizeof(stream->request) - stream->request_size;
    const size_t n = size < remaining ? size : remaining;
    memcpy(stream->request + stream->request_size, bytes, n);
    stream->request_size += n;
    if (stream->request_size == sizeof(stream->request))
    {
        uint8_t response[20] = {_stream_admit(stream), 1};
        if (!response[0])
        {
            memcpy(response + 2, stream->binding, sizeof(stream->binding));
            response[18] = (uint8_t)stream->stream_id;
            response[19] = (uint8_t)(stream->stream_id >> 8);
        }
        _stream_queue(stream, response, sizeof(response));
    }
    return n;
}

static esp_err_t _stream_run(device_stream_t *stream)
{
    /* Keep application work behind the opening response, including a peer
     * that sent its request before granting any transmit credits. */
    const TickType_t start = xTaskGetTickCount();
    for (;;)
    {
        _stream_lock();
        const bool live = _stream_live(stream);
        const bool pending = stream->tx_size || stream->stalled;
        if (live && !pending && stream->purpose != BLE_STREAM_NETWORK)
        {
            stream->activity = stream->purpose == BLE_STREAM_FILE ?
                               BLE_RUNTIME_ACTIVITY_FILE : BLE_RUNTIME_ACTIVITY_DIAGNOSTICS;
            _stream_activity(stream->generation, stream->activity, stream->activity);
        }
        _stream_unlock();
        if (!live)
        {
            return ESP_ERR_INVALID_STATE;
        }
        if (!pending)
        {
            break;
        }
        if (!_stream_wait(stream->writable, start, pdMS_TO_TICKS(BLE_STREAM_IDLE_MS)))
        {
            return ESP_ERR_TIMEOUT;
        }
    }
    if (stream->purpose == BLE_STREAM_NETWORK)
    {
        s_network->session(stream, stream->generation, stream->network_ticket);
        return ESP_ERR_INVALID_STATE;
    }
    if (stream->purpose == BLE_STREAM_FILE)
    {
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        /* IDF 6.1 resets a global window on every start. The file claim
         * covers stop, even if the channel detaches during cleanup. */
        stream->file_handled = true;
        stream->monitoring = heap_caps_monitor_local_minimum_free_size_start() == ESP_OK;
#endif
        s_handler(stream, stream->binding, s_context);
        return ESP_OK;
    }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    return ble_stream_diagnostics(stream);
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

static void _stream_free(device_stream_t *stream)
{
    s_claimed_purposes &= ~stream->purpose;
    if (stream->readable)
    {
        vSemaphoreDelete(stream->readable);
    }
    if (stream->writable)
    {
        vSemaphoreDelete(stream->writable);
    }
    free(stream->rx);
    free(stream);
}

static void _stream_worker(void *arg)
{
    device_stream_t *stream = arg;
    const esp_err_t result = _stream_run(stream);
    _stream_lock();
    _stream_end_activity(stream);
    _stream_unlock();
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    stream_file_stats_t stats = {.handled = stream->file_handled, .internal_min = -1};
    if (stats.handled)
    {
        if (stream->monitoring)
        {
            stats.internal_min = (int)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
            heap_caps_monitor_local_minimum_free_size_stop();
        }
        stats.internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        stats.psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    }
#endif

    _stream_lock();
    if (result != ESP_OK)
    {
        _stream_abort(stream);
    }
    stream->worker = false;
    if (stream->purpose == BLE_STREAM_NETWORK)
    {
        s_network_worker = false;
    }
    if (!stream->channel)
    {
        _stream_free(stream);
    }
    _stream_unlock();
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    /* Serial output must not hold up admission of the next channel. */
    if (stats.handled)
    {
        LOG_I("CoC file internal_min=%d stack_hwm=%u internal_free=%zu psram_free=%zu",
              stats.internal_min, (unsigned)uxTaskGetStackHighWaterMark(NULL),
              stats.internal_free, stats.psram_free);
    }
#endif
    _stream_exit_task();
}

static TickType_t _stream_retry_wait(const stream_retry_t *retry, TickType_t now, TickType_t wait)
{
    if (retry->step)
    {
        const TickType_t left = _stream_left(now, retry->at, retry->delay);
        if (left < wait)
        {
            return left;
        }
    }
    return wait;
}

/* Relative tick subtraction is wrap-safe. A host-owned stalled SDU and a
 * full downstream window need only their terminal idle deadline. */
static TickType_t _stream_next_wait(void)
{
    const TickType_t now = xTaskGetTickCount();
    TickType_t wait = portMAX_DELAY;
    if (s_sub_generation && s_notify_delay != portMAX_DELAY)
    {
        wait = _stream_left(now, s_notify_at, s_notify_delay);
    }
    for (unsigned i = 0U; i < s_channel_count; ++i)
    {
        const device_stream_t *stream = s_channels[i];
        if (!stream->connected || stream->disconnecting)
        {
            continue;
        }
        if (stream->closed && stream->close_retry.step)
        {
            wait = _stream_retry_wait(&stream->close_retry, now, wait);
            continue;
        }
        const uint32_t ms = stream->closed ?
                            (stream->purpose == BLE_STREAM_NETWORK ? STREAM_PEER_CLOSE_MS : 0U) :
                            (stream->opening ? STREAM_HANDSHAKE_MS : BLE_STREAM_IDLE_MS);
        const TickType_t left = _stream_left(now, stream->progress, pdMS_TO_TICKS(ms));
        if (left < wait)
        {
            wait = left;
        }
        wait = _stream_retry_wait(&stream->tx_retry, now, wait);
        wait = _stream_retry_wait(&stream->rx_retry, now, wait);
    }
    return wait;
}

#if CONFIG_BT_BLUEDROID_ENABLED
static bool _stream_start_io(void)
{
    /* bt_link is already running when the controller accepts connections. */
    return true;
}
#else
/* Keep blocking NPL queue submission off the host and outside the stream
 * lock. Only one event can be outstanding, including during host shutdown. */
static void _stream_io(void *arg)
{
    (void)arg;
    for (;;)
    {
        _stream_lock();
        if ((!s_channel_count && !s_sub_generation) || s_stopping)
        {
            s_io_running = false;
            _stream_unlock();
            _stream_exit_task();
            return;
        }
        const TickType_t delay = _stream_next_wait();
        _stream_unlock();
        const bool timed_out = xSemaphoreTake(s_wake, delay) != pdTRUE;
        atomic_store(&s_timer_wake, timed_out);
        ble_stream_schedule();
        xSemaphoreTake(s_pumped, portMAX_DELAY);
    }
}

static bool _stream_start_io(void)
{
    if (!s_io_running)
    {
        s_io_running = _stream_start_task(_stream_io, "stream_io", STREAM_IO_STACK, NULL);
    }
    return s_io_running;
}
#endif

esp_err_t ble_stream_network_subscribe(uint16_t handle, uint32_t generation, bool notify)
{
    esp_err_t result = ESP_ERR_INVALID_STATE;
    _stream_lock();
    if (s_network && s_online && !s_stopping && generation)
    {
        result = ESP_OK;
        if (notify && !_stream_start_io())
        {
            result = ESP_ERR_NO_MEM;
        }
        else if (notify)
        {
            s_sub_handle = handle;
            s_sub_generation = generation;
            s_notify_delay = 0;
        }
        else if (!notify && s_sub_generation == generation && s_sub_handle == handle)
        {
            _stream_network_activity_locked(generation, 0U);
            s_sub_generation = 0;
            s_network->lost(generation);
        }
        _stream_wake();
    }
    _stream_unlock();
    return result;
}

void ble_stream_network_retry(uint16_t handle, uint32_t generation, uint32_t delay_ms)
{
    _stream_lock();
    if (_stream_subscribed(handle, generation))
    {
        s_notify_at = xTaskGetTickCount();
        s_notify_delay = pdMS_TO_TICKS(delay_ms);
        _stream_wake();
    }
    _stream_unlock();
}

esp_err_t ble_stream_stop(void)
{
    if (s_lock == NULL)
    {
        return ESP_OK;
    }
    _stream_lock();
    s_stopping = true;
    _stream_network_activity_locked(s_sub_generation, 0U);
    s_sub_generation = 0;
    if (s_network)
    {
        s_network->lost(0);
    }
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        _stream_abort(s_channels[i]);
    }
    _stream_wake();
    const TickType_t start = xTaskGetTickCount();
    while (s_io_running || s_network_worker)
    {
        _stream_unlock();
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(2000U))
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
        _stream_lock();
    }
    _stream_unlock();
    return ESP_OK;
}

esp_err_t ble_stream_accept(void *channel, uint16_t handle, uint32_t generation,
                            size_t tx_limit, const uint8_t *binding)
{
    _stream_lock();
    const uint8_t caps = ble_stream_capabilities();
    if (!s_online || s_stopping || s_channel_count == BLE_STREAM_CHANNELS ||
            (s_channel_count && (!(caps & BLE_STREAM_CONCURRENT_FILES_NETWORK) ||
                                 !_stream_matches_acl(handle, generation) || _stream_find(channel))))
    {
        _stream_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    device_stream_t *stream = calloc(1, sizeof(*stream));
    if (!stream)
    {
        _stream_unlock();
        return ESP_ERR_NO_MEM;
    }
    stream->rx = heap_caps_malloc(BLE_STREAM_RX_SLOTS * sizeof(*stream->rx),
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    stream->readable = xSemaphoreCreateBinary();
    stream->writable = xSemaphoreCreateBinary();
    stream->generation = generation;
    stream->handle = handle;
    stream->channel = channel;
    stream->capabilities = caps;
    if (s_network && generation == s_sub_generation && handle == s_sub_handle)
    {
        stream->network_ticket = s_network->ticket(generation);
    }
    stream->tx_limit = tx_limit;
    if (binding)
    {
        memcpy(stream->binding, binding, sizeof(stream->binding));
        stream->binding_valid = true;
    }
    if (!stream->rx || !stream->readable || !stream->writable || !ble_stream_arm(channel))
    {
        _stream_free(stream);
        _stream_unlock();
        return ESP_ERR_NO_MEM;
    }
    s_channels[s_channel_count++] = stream;
    _stream_unlock();
    return ESP_OK;
}

void ble_stream_connected(void *channel)
{
    _stream_lock();
    device_stream_t *stream = _stream_find(channel);
    if (stream && !stream->connected)
    {
        stream->connected = true;
        stream->opening = true;
        stream->progress = xTaskGetTickCount();
        if (stream->closed || !_stream_start_io())
        {
            _stream_abort(stream);
            stream->disconnecting = ble_stream_disconnect(channel);
        }
        else
        {
            /* Restart the opening deadline even when a quiet subscription
             * was waiting indefinitely for new activity. */
            _stream_wake();
        }
    }
    _stream_unlock();
}

/* Serial logging can block. Capture values before freeing the channel and
 * emit them only after leaving the shared lock. */
static void _stream_report(const stream_report_t *report)
{
    LOG_I("CoC gen=%lu purpose=%u timer=%lu event=%lu no_credits=%lu no_mem=%lu busy=%lu "
          "rx_retry=%lu close_retry=%lu retry_ms=%lu window=%lu stalled=%lu blocked_ms=%lu",
          (unsigned long)report->generation, report->purpose, (unsigned long)report->stats.timer_wakes,
          (unsigned long)report->stats.event_wakes, (unsigned long)report->stats.tx_no_credits,
          (unsigned long)report->stats.tx_no_memory, (unsigned long)report->stats.tx_busy,
          (unsigned long)report->stats.rx_retries, (unsigned long)report->stats.close_retries,
          (unsigned long)report->stats.retry_ticks * portTICK_PERIOD_MS, (unsigned long)report->stats.window_waits,
          (unsigned long)report->stats.stalls, (unsigned long)report->stats.blocked_ticks * portTICK_PERIOD_MS);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    LOG_I("CoC RX peak=%u zero=%u grants=%u", report->stats.rx_peak, report->stats.rx_empty_credits, report->stats.rx_grants);
#endif
}

static void _stream_detach(unsigned index, stream_report_t *report)
{
    device_stream_t *stream = s_channels[index];
    _stream_abort(stream);
    _stream_retry_clear(stream, &stream->close_retry);
    report->stats = stream->stats;
    report->generation = stream->generation;
    report->purpose = stream->purpose;
    --s_channel_count;
    s_channels[index] = s_channels[s_channel_count];
    s_channels[s_channel_count] = NULL;
    s_first_channel = 0;
    stream->channel = NULL;
    _stream_wake();
    if (!stream->worker)
    {
        _stream_free(stream);
    }
}

void ble_stream_disconnected(void *channel)
{
    stream_report_t report;
    _stream_lock();
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        if (s_channels[i]->channel == channel)
        {
            _stream_detach(i, &report);
            _stream_unlock();
            _stream_report(&report);
            return;
        }
    }
    _stream_unlock();
}

static void _stream_refill(device_stream_t *stream)
{
    if (!_stream_retry_due(&stream->rx_retry))
    {
        return;
    }
    /* Every remaining frame credit could be a complete short SDU. A partial
     * read still owns its slot, and only the host sees the live frame count. */
    const unsigned credits = ble_stream_rx_credits(stream->channel);
    const unsigned slots = BLE_STREAM_RX_SLOTS - stream->count;
    stream->refill_at = 0;
    if (credits > STREAM_RX_LOW_WATER)
    {
        _stream_retry_clear(stream, &stream->rx_retry);
        return;
    }
    const unsigned refill_at = credits ? credits + STREAM_RX_BATCH : STREAM_RX_EMPTY_BATCH;
    if (slots < refill_at)
    {
        stream->refill_at = refill_at;
        _stream_retry_clear(stream, &stream->rx_retry);
        return;
    }
    const esp_err_t result = ble_stream_grant(stream->channel, slots - credits);
    if (result == ESP_ERR_NO_MEM)
    {
        ++stream->stats.rx_retries;
        _stream_retry_arm(&stream->rx_retry, BLE_STREAM_NO_MEMORY);
    }
    else if (result != ESP_OK)
    {
        _stream_abort(stream);
    }
    else
    {
        _stream_retry_clear(stream, &stream->rx_retry);
        if (slots <= STREAM_RX_LOW_WATER)
        {
            stream->refill_at = slots + STREAM_RX_BATCH;
        }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        ++stream->stats.rx_grants;
#endif
    }
}

void ble_stream_received(void *channel, const uint8_t *bytes, size_t size)
{
    _stream_lock();
    device_stream_t *stream = _stream_find(channel);
    if (stream)
    {
        if (_stream_live(stream) && size)
        {
            if (!bytes || size > BLE_STREAM_MTU || stream->count == BLE_STREAM_RX_SLOTS)
            {
                _stream_abort(stream);
            }
            else if (stream->request_size < sizeof(stream->request))
            {
                const size_t n = _stream_open(stream, bytes, size);
                bytes += n;
                size -= n;
            }
            if (size && !stream->closed && stream->purpose)
            {
                unsigned tail = (stream->head + stream->count) % BLE_STREAM_RX_SLOTS;
                memcpy(stream->rx[tail].bytes, bytes, size);
                stream->rx[tail].size = size;
                ++stream->count;
                /* The opening deadline runs from CONNECTED through response TX. */
                if (!stream->opening)
                {
                    stream->progress = xTaskGetTickCount();
                }
                _stream_signal(stream, stream->readable);
            }
        }
        /* Even during shutdown the peer can spend its remaining credits. */
        if (!ble_stream_arm(channel))
        {
            _stream_abort(stream);
        }
        if (!stream->closed)
        {
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
            if (stream->count > stream->stats.rx_peak)
            {
                stream->stats.rx_peak = stream->count;
            }
            stream->stats.rx_empty_credits += ble_stream_rx_credits(channel) == 0;
#endif
            const bool armed = stream->rx_retry.step != 0U;
            _stream_refill(stream);
            if (!armed && stream->rx_retry.step)
            {
                _stream_wake();
            }
        }
    }
    _stream_unlock();
}

esp_err_t ble_stream_consumed(uint16_t handle, uint32_t generation, uint16_t stream_id,
                              uint64_t consumed)
{
    if (!stream_id || !consumed || consumed % STREAM_CONSUMED_STEP)
    {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t result = ESP_OK;
    _stream_lock();
    if (s_channel_count && !_stream_matches_acl(handle, generation))
    {
        result = ESP_ERR_INVALID_STATE;
        goto exit;
    }
    device_stream_t *stream = _stream_by_id(stream_id);
    if (!stream || stream->closed || consumed <= stream->tx_consumed)
    {
        goto exit;
    }
    if (consumed > stream->tx_sent)
    {
        result = ESP_ERR_INVALID_ARG;
        goto exit;
    }
    stream->tx_consumed = consumed;
    if (stream->window_blocked)
    {
        _stream_end_block(stream);
        _stream_wake();
    }

exit:
    _stream_unlock();
    return result;
}

void ble_stream_unstalled(void *channel, int status)
{
    _stream_lock();
    device_stream_t *stream = _stream_find(channel);
    if (stream && stream->stalled)
    {
        _stream_end_block(stream);
        if (status)
        {
            _stream_abort(stream);
        }
        else if (_stream_live(stream))
        {
            const bool opening = stream->opening;
            stream->opening = false;
            stream->progress = xTaskGetTickCount();
            _stream_signal(stream, stream->writable);
            if (opening || stream->tx_size)
            {
                _stream_wake();
            }
        }
    }
    _stream_unlock();
}

static void _stream_transmit(device_stream_t *stream)
{
    if (!stream->tx_size || stream->stalled || stream->window_blocked ||
            !_stream_retry_due(&stream->tx_retry))
    {
        return;
    }
    const bool opening = stream->opening;
    if (stream->tx_sent - stream->tx_consumed + stream->tx_size > STREAM_TX_WINDOW)
    {
        stream->window_blocked = true;
        stream->stats.blocked_at = xTaskGetTickCount();
        ++stream->stats.window_waits;
        return;
    }
    const ble_stream_send_result_t result = ble_stream_send(stream->channel, stream->tx, stream->tx_size);
    switch (result)
    {
    case BLE_STREAM_NO_CREDITS:
        ++stream->stats.tx_no_credits;
        _stream_retry_arm(&stream->tx_retry, result);
        return;
    case BLE_STREAM_NO_MEMORY:
        ++stream->stats.tx_no_memory;
        _stream_retry_arm(&stream->tx_retry, result);
        return;
    case BLE_STREAM_BUSY:
        ++stream->stats.tx_busy;
        _stream_retry_arm(&stream->tx_retry, result);
        return;
    case BLE_STREAM_FAILED:
        _stream_abort(stream);
        return;
    case BLE_STREAM_STALLED:
        stream->stalled = true;
        ++stream->stats.stalls;
        stream->stats.blocked_at = xTaskGetTickCount();
        break;
    case BLE_STREAM_SENT:
        stream->opening = false;
        stream->progress = xTaskGetTickCount();
        break;
    }
    _stream_retry_clear(stream, &stream->tx_retry);
    /* SENT and STALLED both transfer the entire SDU to the host. */
    if (!opening)
    {
        stream->tx_sent += stream->tx_size;
    }
    stream->tx_size = 0;
    _stream_signal(stream, stream->writable);
}

#if BLE_STREAM_CHANNELS > 1
/* Both senders have observed a shared pool shortage. Align to the later
 * deadline so round-robin order, not the shorter streak, gets first use.
 * Credit and channel-busy backoff never delay an independent sender. */
static void _stream_align_memory_retries(void)
{
    if (s_channel_count != 2U)
    {
        return;
    }
    stream_retry_t *a = &s_channels[0]->tx_retry;
    stream_retry_t *b = &s_channels[1]->tx_retry;
    if (!a->step || !b->step || a->cause != BLE_STREAM_NO_MEMORY || b->cause != BLE_STREAM_NO_MEMORY)
    {
        return;
    }
    const TickType_t now = xTaskGetTickCount();
    const TickType_t first = _stream_left(now, a->at, a->delay);
    const TickType_t second = _stream_left(now, b->at, b->delay);
    a->at = b->at = now;
    a->delay = b->delay = first > second ? first : second;
}
#endif

static void _stream_pump_locked(bool timer)
{
    /* One SDU per channel per pass. If MSYS has room for only one, the
     * other channel gets first use of the next available submission. */
    const unsigned first = s_first_channel;
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        device_stream_t *stream = s_channels[(first + i) % BLE_STREAM_CHANNELS];
        if (!stream->connected)
        {
            continue;
        }
        if (timer)
        {
            ++stream->stats.timer_wakes;
        }
        else
        {
            ++stream->stats.event_wakes;
        }
        if (_stream_live(stream))
        {
            _stream_refill(stream);
            if (!stream->closed && stream->tx_size)
            {
                _stream_transmit(stream);
                if (!stream->tx_size && s_channel_count > 1)
                {
                    s_first_channel = (first + i + 1U) % BLE_STREAM_CHANNELS;
                }
            }
        }
        if (stream->closed && !stream->disconnecting && !s_stopping &&
                _stream_retry_due(&stream->close_retry))
        {
            /* The phone closes the network socket when it withdraws
             * sharing. Do not race its disconnect request with a local
             * NimBLE procedure holding the same channel pointer. The
             * stream is already closed to all readers and writers. */
            if (stream->purpose == BLE_STREAM_NETWORK &&
                    xTaskGetTickCount() - stream->progress < pdMS_TO_TICKS(STREAM_PEER_CLOSE_MS))
            {
                continue;
            }
            stream->disconnecting = ble_stream_disconnect(stream->channel);
            if (stream->disconnecting)
            {
                _stream_retry_clear(stream, &stream->close_retry);
            }
            else
            {
                ++stream->stats.close_retries;
                _stream_retry_arm(&stream->close_retry, BLE_STREAM_BUSY);
            }
        }
    }
#if BLE_STREAM_CHANNELS > 1
    _stream_align_memory_retries();
#endif
    const uint32_t generation = s_sub_generation;
    const uint16_t handle = s_sub_handle;
    const bool notify = generation && (atomic_exchange(&s_dirty, false) ||
                                       (s_notify_delay != portMAX_DELAY &&
                                        xTaskGetTickCount() - s_notify_at >= s_notify_delay));
    if (notify)
    {
        _stream_unlock();
        const uint32_t delay = ble_stream_network_notify(handle, generation);
        _stream_lock();
        if (_stream_subscribed(handle, generation))
        {
            s_notify_at = xTaskGetTickCount();
            s_notify_delay = delay == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(delay);
        }
    }
}

#if CONFIG_BT_BLUEDROID_ENABLED
uint32_t ble_stream_poll(bool scheduled)
{
    _stream_lock();
    TickType_t wait = portMAX_DELAY;
    if (!s_stopping && (s_channel_count || s_sub_generation))
    {
        wait = scheduled ? 0 : _stream_next_wait();
        if (!wait)
        {
            _stream_pump_locked(!scheduled);
            wait = _stream_next_wait();
        }
    }
    _stream_unlock();
    return wait == portMAX_DELAY ? UINT32_MAX : wait * portTICK_PERIOD_MS;
}
#else
void ble_stream_pump(void)
{
    _stream_lock();
    _stream_pump_locked(atomic_load(&s_timer_wake));
    _stream_unlock();
    xSemaphoreGive(s_pumped);
}
#endif
