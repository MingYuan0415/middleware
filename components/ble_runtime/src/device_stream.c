#define DBG_TAG "device_stream"
#include "mt_log.h"

#include "ble_stream.h"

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
#define STREAM_RX_BATCH (BLE_STREAM_RX_SLOTS / 4U)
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

    SemaphoreHandle_t readable;
    stream_packet_t *rx;
    unsigned head;
    unsigned count;
    size_t offset;
    unsigned refill_at;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    unsigned rx_peak;
    unsigned rx_empty_credits;
    unsigned rx_grants;
    unsigned rx_retries;
    unsigned tx_window_waits;
#endif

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
static bool s_retry;
static device_stream_file_handler_t s_handler;
static void *s_context;
static const device_stream_network_t *s_network;
static uint32_t s_sub_generation;
static uint16_t s_sub_handle;
static TickType_t s_notify_delay;
static TickType_t s_notify_at;
static atomic_bool s_dirty;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_wake;
static SemaphoreHandle_t s_pumped;

static void _stream_detach(unsigned index);
static void _stream_worker(void *arg);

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

static void _stream_abort(device_stream_t *stream)
{
    if (!stream->closed)
    {
        stream->closed = true;
        stream->progress = xTaskGetTickCount();
        _stream_signal(stream, stream->readable);
        _stream_signal(stream, stream->writable);
        xSemaphoreGive(s_wake);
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
        s_sub_generation = 0;
        xSemaphoreGive(s_wake);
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
    static StaticSemaphore_t wake_storage;
    static StaticSemaphore_t pumped_storage;

    if (s_lock == NULL)
    {
        s_lock = xSemaphoreCreateMutexStatic(&lock_storage);
        s_wake = xSemaphoreCreateBinaryStatic(&wake_storage);
        s_pumped = xSemaphoreCreateBinaryStatic(&pumped_storage);
    }
    _stream_lock();
    if (!online)
    {
        s_sub_generation = 0;
        if (s_network)
        {
            s_network->lost(0);
        }
        while (s_channel_count)
        {
            _stream_detach(s_channel_count - 1U);
        }
    }
    s_online = online;
    s_stopping = false;
    _stream_unlock();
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
    xSemaphoreGive(s_wake);
}

static bool _stream_subscribed(uint16_t handle, uint32_t generation)
{
    return !s_stopping && generation && generation == s_sub_generation && handle == s_sub_handle;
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
                    xSemaphoreGive(s_wake);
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
    xSemaphoreGive(s_wake);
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
        TickType_t delay = s_channel_count ? pdMS_TO_TICKS(1000U) : portMAX_DELAY;
        if (s_retry)
        {
            delay = pdMS_TO_TICKS(2U);
        }
        if (s_sub_generation && s_notify_delay != portMAX_DELAY)
        {
            const TickType_t elapsed = xTaskGetTickCount() - s_notify_at;
            const TickType_t left = elapsed < s_notify_delay ? s_notify_delay - elapsed : 0;
            if (left < delay)
            {
                delay = left;
            }
        }
        _stream_unlock();
        xSemaphoreTake(s_wake, delay);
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

void ble_stream_network_subscribe(uint16_t handle, uint32_t generation, bool notify)
{
    _stream_lock();
    if (s_network && s_online && !s_stopping && generation)
    {
        if (notify && _stream_start_io())
        {
            s_sub_handle = handle;
            s_sub_generation = generation;
            s_notify_delay = 0;
        }
        else if (!notify && s_sub_generation == generation && s_sub_handle == handle)
        {
            s_sub_generation = 0;
            s_network->lost(generation);
        }
        xSemaphoreGive(s_wake);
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
    s_sub_generation = 0;
    if (s_network)
    {
        s_network->lost(0);
    }
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        _stream_abort(s_channels[i]);
    }
    xSemaphoreGive(s_wake);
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
            xSemaphoreGive(s_wake);
        }
    }
    _stream_unlock();
}

static void _stream_detach(unsigned index)
{
    device_stream_t *stream = s_channels[index];
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    LOG_I("CoC RX peak=%u zero=%u grants=%u retries=%u tx_window_waits=%u", stream->rx_peak,
          stream->rx_empty_credits, stream->rx_grants, stream->rx_retries, stream->tx_window_waits);
#endif
    --s_channel_count;
    s_channels[index] = s_channels[s_channel_count];
    s_channels[s_channel_count] = NULL;
    s_first_channel = 0;
    stream->channel = NULL;
    _stream_abort(stream);
    xSemaphoreGive(s_wake);
    if (!stream->worker)
    {
        _stream_free(stream);
    }
}

void ble_stream_disconnected(void *channel)
{
    _stream_lock();
    for (unsigned i = 0; i < s_channel_count; ++i)
    {
        if (s_channels[i]->channel == channel)
        {
            _stream_detach(i);
            break;
        }
    }
    _stream_unlock();
}

static void _stream_refill(device_stream_t *stream)
{
    /* Every remaining frame credit could be a complete short SDU. A partial
     * read still owns its slot, and only the host sees the live frame count. */
    const unsigned credits = ble_stream_rx_credits(stream->channel);
    const unsigned slots = BLE_STREAM_RX_SLOTS - stream->count;
    stream->refill_at = 0;
    if (credits > STREAM_RX_LOW_WATER)
    {
        return;
    }
    /* With no credit left, even one released slot can unblock the peer. */
    const unsigned refill_at = credits ? credits + STREAM_RX_BATCH : 1U;
    if (slots < refill_at)
    {
        stream->refill_at = refill_at;
        return;
    }
    const esp_err_t result = ble_stream_grant(stream->channel, slots - credits);
    if (result == ESP_ERR_NO_MEM)
    {
        s_retry = true;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        ++stream->rx_retries;
#endif
    }
    else if (result != ESP_OK)
    {
        _stream_abort(stream);
    }
    else
    {
        if (slots <= STREAM_RX_LOW_WATER)
        {
            stream->refill_at = slots + STREAM_RX_BATCH;
        }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        ++stream->rx_grants;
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
            if (stream->count > stream->rx_peak)
            {
                stream->rx_peak = stream->count;
            }
            stream->rx_empty_credits += ble_stream_rx_credits(channel) == 0;
#endif
            _stream_refill(stream);
            if (s_retry)
            {
                xSemaphoreGive(s_wake);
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
        stream->window_blocked = false;
        xSemaphoreGive(s_wake);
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
        stream->stalled = false;
        if (status)
        {
            _stream_abort(stream);
        }
        else if (_stream_live(stream))
        {
            stream->opening = false;
            stream->progress = xTaskGetTickCount();
            _stream_signal(stream, stream->writable);
            xSemaphoreGive(s_wake);
        }
    }
    _stream_unlock();
}

static void _stream_transmit(device_stream_t *stream)
{
    if (!stream->tx_size || stream->stalled || stream->window_blocked)
    {
        return;
    }
    const bool opening = stream->opening;
    if (stream->tx_sent - stream->tx_consumed + stream->tx_size > STREAM_TX_WINDOW)
    {
        stream->window_blocked = true;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        ++stream->tx_window_waits;
#endif
        return;
    }
    switch (ble_stream_send(stream->channel, stream->tx, stream->tx_size))
    {
    case BLE_STREAM_RETRY:
        s_retry = true;
        return;
    case BLE_STREAM_FAILED:
        _stream_abort(stream);
        return;
    case BLE_STREAM_STALLED:
        stream->stalled = true;
        break;
    case BLE_STREAM_SENT:
        stream->opening = false;
        stream->progress = xTaskGetTickCount();
        break;
    }
    /* SENT and STALLED both transfer the entire SDU to NimBLE. */
    if (!opening)
    {
        stream->tx_sent += stream->tx_size;
    }
    stream->tx_size = 0;
    _stream_signal(stream, stream->writable);
}

void ble_stream_pump(void)
{
    _stream_lock();
    s_retry = false;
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
        if (stream->closed && !stream->disconnecting && !s_stopping)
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
            s_retry |= !stream->disconnecting;
        }
    }
    const uint32_t generation = s_sub_generation;
    const uint16_t handle = s_sub_handle;
    const bool notify = generation && (atomic_exchange(&s_dirty, false) ||
                                       xTaskGetTickCount() - s_notify_at >= s_notify_delay);
    _stream_unlock();
    if (notify)
    {
        const uint32_t delay = ble_stream_network_notify(handle, generation);
        _stream_lock();
        s_notify_at = xTaskGetTickCount();
        s_notify_delay = delay == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(delay);
        _stream_unlock();
    }
    xSemaphoreGive(s_pumped);
}
