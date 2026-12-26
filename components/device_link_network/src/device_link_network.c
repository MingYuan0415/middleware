#include "device_link_network.h"

#include <stdlib.h>
#include <string.h>

#include "device_stream_network.h"
#include "dln_host.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#ifdef ESP_PLATFORM
    #include "esp_attr.h"
#endif

#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM && CONFIG_SPIRAM_XIP_FROM_PSRAM
    #include "freertos/idf_additions.h"
    #define DLN_EXTERNAL_STACK 1
#else
    #define DLN_EXTERNAL_STACK 0
#endif

#define DLN_LIMIT CONFIG_DEVICE_LINK_NETWORK_MAX_CONNECTIONS
#define DLN_WINDOW 16384U
#define DLN_PAYLOAD 4096U
#define DLN_HEADER 6U
#define DLN_FRAME_MS 10000U
#define DLN_CALLBACK_STACK 4096U

enum
{
    DLN_CONNECT = 1,
    DLN_CONNECTED,
    DLN_DATA,
    DLN_WINDOW_UPDATE,
    DLN_FIN,
    DLN_RESET,
    DLN_ERROR,
};

typedef enum
{
    DLN_FREE,
    DLN_WAITING,
    DLN_CONNECTING,
    DLN_ACTIVE,
    DLN_ENDED,
} dln_phase_t;

typedef struct dln_ring
{
    uint8_t *bytes;
    size_t head;
    size_t count;
} dln_ring_t;

struct dln_connection
{
    dln_phase_t phase;
    uint16_t id;
    bool owned;
    bool playback;
    bool eof;
    uint8_t terminal;
    esp_err_t result;
    char host[254];
    dln_ring_t rx;
    dln_ring_t tx;
    uint64_t consumed;
    uint64_t advertised;
    size_t sending;
    uint64_t sent;
    uint64_t acknowledged;
    SemaphoreHandle_t readable;
    SemaphoreHandle_t writable;
};

typedef struct dln_deadline
{
    TickType_t start;
    TickType_t budget;
} dln_deadline_t;

typedef struct dln_frame
{
    uint8_t bytes[DLN_HEADER + DLN_PAYLOAD];
    dln_connection_t *owner;
    size_t offset;
    size_t size;
    TickType_t start;
} dln_frame_t;

typedef struct dln_callbacks
{
    void (*state)(bool, bool);
    void (*sync_time)(uint64_t);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    void (*diagnostic)(uint8_t, uint32_t);
    bool test_pending;
    uint8_t test_id;
    uint32_t param;
#endif
    bool offline;
    bool changed;
    bool time_pending;
    uint64_t epoch_ms;
} dln_callbacks_t;

/* One short-held mutex owns admission, socket rings and callback snapshots.
 * Only the session worker owns framing. No Stream I/O or application callback
 * runs under the mutex. All wakeups are level checks with binary hints. */
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_io;
static SemaphoreHandle_t s_dispatch;
static SemaphoreHandle_t s_done;
static dln_callbacks_t s_callbacks;
#ifdef ESP_PLATFORM
    static EXT_RAM_BSS_ATTR dln_connection_t s_slots[DLN_LIMIT];
#else
    static dln_connection_t s_slots[DLN_LIMIT];
#endif
static bool s_running;
static bool s_attached;
static bool s_metered;
static uint8_t s_route;
static uint32_t s_generation;
static uint32_t s_epoch;
/* Network control has already authenticated the binding. An ACL loss
 * retires its sockets, but only a policy change or rebind retires playback. */
static uint8_t s_binding[16];
static uint32_t s_playback_id;
static uint32_t s_playback_counter;
static uint32_t s_request;
static uint32_t s_request_counter;
static uint16_t s_last_id;

static void _dln_lock(void)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
}

static void _dln_unlock(void)
{
    xSemaphoreGive(s_lock);
}

static dln_deadline_t _dln_deadline(uint32_t ms)
{
    const uint64_t ticks = ((uint64_t)ms * configTICK_RATE_HZ + 999U) / 1000U;
    return (dln_deadline_t)
    {
        .start = xTaskGetTickCount(),
        .budget = ticks < portMAX_DELAY ? (TickType_t)ticks : portMAX_DELAY - 1U,
    };
}

static bool _dln_wait(SemaphoreHandle_t event, dln_deadline_t deadline)
{
    const TickType_t elapsed = xTaskGetTickCount() - deadline.start;
    if (elapsed >= deadline.budget)
    {
        return false;
    }
    _dln_unlock();
    const bool signaled = xSemaphoreTake(event, deadline.budget - elapsed) == pdTRUE;
    _dln_lock();
    return signaled && xTaskGetTickCount() - deadline.start < deadline.budget;
}

static uint64_t _dln_get(const uint8_t *bytes, size_t size)
{
    uint64_t value = 0;
    for (size_t i = 0; i < size; ++i)
    {
        value |= (uint64_t)bytes[i] << (8U * i);
    }
    return value;
}

static void _dln_put(uint8_t *bytes, size_t size, uint64_t value)
{
    for (size_t i = 0; i < size; ++i)
    {
        bytes[i] = (uint8_t)(value >> (8U * i));
    }
}

static size_t _dln_min(size_t a, size_t b)
{
    return a < b ? a : b;
}

static void _dln_append(dln_ring_t *ring, const uint8_t *bytes, size_t n)
{
    const size_t tail = (ring->head + ring->count) % DLN_WINDOW;
    const size_t first = _dln_min(n, DLN_WINDOW - tail);
    memcpy(ring->bytes + tail, bytes, first);
    memcpy(ring->bytes, bytes + first, n - first);
    ring->count += n;
}

static void _dln_take(dln_ring_t *ring, uint8_t *bytes, size_t n)
{
    const size_t first = _dln_min(n, DLN_WINDOW - ring->head);
    memcpy(bytes, ring->bytes + ring->head, first);
    memcpy(bytes + first, ring->bytes, n - first);
    ring->head = (ring->head + n) % DLN_WINDOW;
    ring->count -= n;
}

static void _dln_wake(void)
{
    xSemaphoreGive(s_io);
}

static void _dln_changed(void)
{
    bool waiting = false;
    for (size_t i = 0; i < DLN_LIMIT; ++i)
    {
        waiting |= s_slots[i].phase == DLN_WAITING;
    }
    if (!waiting || s_attached)
    {
        s_request = 0;
    }
    else if (!s_request)
    {
        if (++s_request_counter == 0)
        {
            ++s_request_counter;
        }
        s_request = s_request_counter;
    }
    device_stream_network_changed();
    _dln_wake();
}

static void _dln_snapshot(uint32_t generation, device_stream_network_status_t *status)
{
    _dln_lock();
    *status = (device_stream_network_status_t)
    {
        .route = s_route
    };
    if (generation == s_generation)
    {
        status->request = s_request;
        for (size_t i = 0; i < DLN_LIMIT; ++i)
        {
            if (s_slots[i].phase == DLN_ACTIVE)
            {
                status->flags |= s_slots[i].playback ? 3U : 1U;
            }
        }
    }
    _dln_unlock();
}

static void _dln_release(dln_connection_t *conn)
{
    if (!conn->owned && conn->phase == DLN_ENDED && !conn->terminal)
    {
        free(conn->rx.bytes);
        conn->rx.bytes = NULL;
        conn->phase = DLN_FREE;
    }
}

static void _dln_end(dln_connection_t *conn, esp_err_t result, uint8_t terminal)
{
    conn->phase = DLN_ENDED;
    conn->result = result;
    conn->terminal = conn->id && s_attached ? terminal : 0;
    xSemaphoreGive(conn->readable);
    xSemaphoreGive(conn->writable);
    _dln_release(conn);
    _dln_changed();
}

static void _dln_detach(esp_err_t result)
{
    s_attached = false;
    for (size_t i = 0; i < DLN_LIMIT; ++i)
    {
        dln_connection_t *conn = &s_slots[i];
        if (conn->phase == DLN_ENDED)
        {
            conn->terminal = 0;
            _dln_release(conn);
        }
        else if (conn->phase != DLN_FREE)
        {
            _dln_end(conn, result, 0);
        }
    }
}

static void _dln_offline(void)
{
    if (!s_generation)
    {
        return;
    }
    s_generation = 0;
    s_metered = false;
    _dln_detach(ESP_ERR_INVALID_STATE);
    s_callbacks.offline = true;
    s_callbacks.changed = false;
    s_callbacks.time_pending = false;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    s_callbacks.test_pending = false;
#endif
    xSemaphoreGive(s_dispatch);
    _dln_changed();
}

static void _dln_lost(uint32_t generation)
{
    _dln_lock();
    if (!generation || generation == s_generation)
    {
        _dln_offline();
    }
    _dln_unlock();
}

static uint32_t _dln_ticket(uint32_t generation)
{
    _dln_lock();
    const uint32_t ticket = generation && generation == s_generation ? s_epoch : 0;
    _dln_unlock();
    return ticket;
}

static esp_err_t _dln_state(uint32_t generation, const uint8_t *binding, uint8_t flags)
{
    if (flags != 0 && flags != 1 && flags != 3)
    {
        return ESP_ERR_INVALID_ARG;
    }
    /* A newly attached phone can publish an initial offline snapshot
     * before Android has reported the network. Only revoke an active grant. */
    const bool revoke = !flags && s_generation;
    const bool rebound = memcmp(s_binding, binding, sizeof(s_binding)) != 0;
    if (generation != s_generation || !flags || rebound)
    {
        _dln_offline();
    }
    if (!flags)
    {
        if (revoke)
        {
            s_playback_id = 0;
        }
        return ESP_OK;
    }
    if (!s_playback_id || rebound)
    {
        memcpy(s_binding, binding, sizeof(s_binding));
        if (++s_playback_counter == 0)
        {
            ++s_playback_counter;
        }
        s_playback_id = s_playback_counter;
    }
    const bool metered = (flags & 2U) != 0;
    if (!s_generation || s_metered != metered)
    {
        if (!s_generation && ++s_epoch == 0)
        {
            ++s_epoch;
        }
        s_generation = generation;
        s_metered = metered;
        s_callbacks.changed = true;
        xSemaphoreGive(s_dispatch);
        _dln_changed();
    }
    return ESP_OK;
}

/* ESP_ERR_TIMEOUT is reserved for a local wait that can be retried.
 * A timeout reported by the peer has already retired the socket. */
static esp_err_t _dln_peer_error(uint8_t reason)
{
    switch (reason)
    {
    case 2: /* DENIED */
        return ESP_ERR_NOT_ALLOWED;
    case 3: /* OFFLINE */
        return ESP_ERR_INVALID_STATE;
    case 4: /* DNS */
        return ESP_ERR_NOT_FOUND;
    case 5: /* CONNECT */
    case 6: /* TIMEOUT */
    case 8: /* IO */
        return ESP_FAIL;
    case 7: /* BUSY */
        return ESP_ERR_NOT_FINISHED;
    case 9: /* RESOURCES */
        return ESP_ERR_NO_MEM;
    default:
        return ESP_ERR_INVALID_RESPONSE;
    }
}

/* The transport checks the 5-byte envelope and current bond before dispatch. */
static esp_err_t _dln_command(uint32_t generation, const uint8_t *bytes, size_t size)
{
    if (!s_running)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (bytes[0] == 1)
    {
        return size == 22 ? _dln_state(generation, bytes + 5, bytes[21]) : ESP_ERR_INVALID_SIZE;
    }
    if (generation != s_generation)
    {
        /* An already queued rejection may arrive after sharing went away. */
        return bytes[0] == 2 && size == 10 ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    switch (bytes[0])
    {
    case 2:
        if (size != 10)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        if (!s_request || s_request != _dln_get(bytes + 5, 4))
        {
            return ESP_OK;
        }
        if (bytes[9] < 1 || bytes[9] > 9)
        {
            return ESP_ERR_INVALID_ARG;
        }
        _dln_detach(_dln_peer_error(bytes[9]));
        return ESP_OK;
    case 3:
        if (size != 13)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        if (!s_callbacks.sync_time)
        {
            return ESP_ERR_NOT_SUPPORTED;
        }
        s_callbacks.epoch_ms = _dln_get(bytes + 5, 8);
        s_callbacks.time_pending = true;
        break;
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    case 0x7e:
        if (size != 10)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        if (!s_callbacks.diagnostic)
        {
            return ESP_ERR_NOT_SUPPORTED;
        }
        if (s_callbacks.test_pending)
        {
            return ESP_ERR_NO_MEM;
        }
        s_callbacks.test_pending = true;
        s_callbacks.test_id = bytes[5];
        s_callbacks.param = (uint32_t)_dln_get(bytes + 6, 4);
        break;
#endif
    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreGive(s_dispatch);
    return ESP_OK;
}

static esp_err_t _dln_control(uint32_t generation, const uint8_t *bytes, size_t size)
{
    _dln_lock();
    const esp_err_t result = _dln_command(generation, bytes, size);
    _dln_unlock();
    return result;
}

static void _dln_dispatch(void *arg)
{
    (void)arg;
    for (;;)
    {
        _dln_lock();
        const dln_callbacks_t cb = s_callbacks;
        const bool metered = s_metered;
        if (cb.offline)
        {
            s_callbacks.offline = false;
            _dln_unlock();
            cb.state(false, false);
        }
        else if (!s_running)
        {
            _dln_unlock();
            xSemaphoreGive(s_done);
#if DLN_EXTERNAL_STACK
            vTaskDeleteWithCaps(NULL);
#else
            vTaskDelete(NULL);
#endif
            return;
        }
        else if (cb.changed)
        {
            s_callbacks.changed = false;
            _dln_unlock();
            cb.state(true, metered);
        }
        else if (cb.time_pending)
        {
            s_callbacks.time_pending = false;
            _dln_unlock();
            cb.sync_time(cb.epoch_ms);
        }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        else if (cb.test_pending)
        {
            s_callbacks.test_pending = false;
            _dln_unlock();
            cb.diagnostic(cb.test_id, cb.param);
        }
#endif
        else
        {
            _dln_unlock();
            xSemaphoreTake(s_dispatch, portMAX_DELAY);
        }
    }
}

static size_t _dln_space(const dln_connection_t *conn)
{
    return DLN_WINDOW - (size_t)(conn->sent - conn->acknowledged) - conn->tx.count - conn->sending;
}

static bool _dln_deliver(dln_connection_t *conn, uint8_t type, const uint8_t *payload,
                         size_t length)
{
    if (type == DLN_RESET && !length)
    {
        _dln_end(conn, ESP_ERR_INVALID_STATE, 0);
        return true;
    }
    if (type == DLN_ERROR && length == 1 && payload[0] >= 1 && payload[0] <= 9)
    {
        _dln_end(conn, _dln_peer_error(payload[0]), 0);
        return true;
    }
    if (conn->phase == DLN_CONNECTING)
    {
        if (type != DLN_CONNECTED || length != 4 || _dln_get(payload, 4) != DLN_WINDOW)
        {
            return false;
        }
        conn->phase = DLN_ACTIVE;
        xSemaphoreGive(conn->readable);
        _dln_changed();
        return true;
    }
    switch (type)
    {
    case DLN_DATA:
        if (!length || conn->eof ||
                conn->consumed - conn->advertised + conn->rx.count + length > DLN_WINDOW)
        {
            return false;
        }
        _dln_append(&conn->rx, payload, length);
        xSemaphoreGive(conn->readable);
        return true;
    case DLN_WINDOW_UPDATE:
    {
        if (length != 8)
        {
            return false;
        }
        const uint64_t count = _dln_get(payload, 8);
        if (count > conn->sent)
        {
            return false;
        }
        if (count > conn->acknowledged)
        {
            conn->acknowledged = count;
            xSemaphoreGive(conn->writable);
        }
        return true;
    }
    case DLN_FIN:
        if (length || conn->eof)
        {
            return false;
        }
        conn->eof = true;
        xSemaphoreGive(conn->readable);
        return true;
    default:
        return false;
    }
}

static bool _dln_receive(dln_frame_t *rx)
{
    const uint16_t id = (uint16_t)_dln_get(rx->bytes + 2, 2);
    const size_t length = _dln_get(rx->bytes + 4, 2);
    if (rx->bytes[1] || !id || id > s_last_id || length > DLN_PAYLOAD)
    {
        return false;
    }
    if (rx->offset < DLN_HEADER + length)
    {
        rx->size = DLN_HEADER + length;
        return true;
    }
    for (size_t i = 0; i < DLN_LIMIT; ++i)
    {
        dln_connection_t *conn = &s_slots[i];
        if (conn->id == id && (conn->phase == DLN_CONNECTING || conn->phase == DLN_ACTIVE))
        {
            if (!_dln_deliver(conn, rx->bytes[0], rx->bytes + DLN_HEADER, length))
            {
                _dln_end(conn, ESP_ERR_INVALID_RESPONSE, DLN_ERROR);
            }
            break;
        }
    }
    /* An issued ID without a live slot is retired for this entire Stream. */
    rx->offset = 0;
    rx->size = DLN_HEADER;
    return true;
}

static bool _dln_prepare(dln_connection_t *conn, dln_frame_t *tx)
{
    uint8_t *payload = tx->bytes + DLN_HEADER;
    size_t length = 0;
    uint8_t type;
    if (conn->phase == DLN_WAITING)
    {
        if (s_last_id == UINT16_MAX)
        {
            _dln_end(conn, ESP_ERR_NO_MEM, 0);
            return false;
        }
        conn->id = ++s_last_id;
        type = DLN_CONNECT;
        _dln_put(payload, 4, DLN_WINDOW);
        _dln_put(payload + 4, 2, 443);
        length = 6 + strlen(conn->host);
        memcpy(payload + 6, conn->host, length - 6);
    }
    else if (conn->terminal)
    {
        type = conn->terminal;
        conn->terminal = 0;
        if (type == DLN_ERROR)
        {
            payload[0] = 1;
            length = 1;
        }
        _dln_release(conn);
    }
    else if (conn->phase != DLN_ACTIVE)
    {
        return false;
    }
    else if (!conn->owned && !conn->tx.count)
    {
        type = DLN_FIN;
        _dln_end(conn, ESP_ERR_INVALID_STATE, 0);
    }
    else if (conn->consumed - conn->advertised >= DLN_PAYLOAD)
    {
        type = DLN_WINDOW_UPDATE;
        length = 8;
        _dln_put(payload, length, conn->consumed);
    }
    else if (conn->tx.count)
    {
        type = DLN_DATA;
        length = _dln_min(conn->tx.count, DLN_PAYLOAD);
        _dln_take(&conn->tx, payload, length);
        conn->sending = length;
    }
    else
    {
        return false;
    }
    tx->owner = conn;
    tx->bytes[0] = type;
    tx->bytes[1] = 0;
    _dln_put(tx->bytes + 2, 2, conn->id);
    _dln_put(tx->bytes + 4, 2, length);
    tx->offset = 0;
    tx->size = DLN_HEADER + length;
    tx->start = xTaskGetTickCount();
    return true;
}

/* Only a complete frame can grant credit or be acknowledged. The slot may
 * already have been cancelled and reused while the Stream was stalled. */
static void _dln_commit(dln_frame_t *tx)
{
    dln_connection_t *conn = tx->owner;
    if (conn->id != _dln_get(tx->bytes + 2, 2))
    {
        return;
    }
    if (conn->phase == DLN_WAITING)
    {
        conn->phase = DLN_CONNECTING;
    }
    else if (conn->phase == DLN_ACTIVE)
    {
        if (tx->bytes[0] == DLN_DATA)
        {
            conn->sent += conn->sending;
            conn->sending = 0;
        }
        else if (tx->bytes[0] == DLN_WINDOW_UPDATE)
        {
            conn->advertised = _dln_get(tx->bytes + DLN_HEADER, 8);
        }
    }
}

/* Alternate at SDU granularity. An unfinished transmit retains its offset
 * while receive, cancellation and all other socket queues keep progressing. */
static bool _dln_pump(device_stream_t *stream, uint32_t epoch, dln_frame_t *rx,
                      dln_frame_t *tx, size_t *cursor)
{
    size_t received = 0;
    size_t sent = 0;
    esp_err_t result = device_stream_read(stream, rx->bytes + rx->offset,
                                          rx->size - rx->offset, &received, 0);
    if (result != ESP_OK && result != ESP_ERR_TIMEOUT)
    {
        return false;
    }
    if (received && !rx->offset)
    {
        rx->start = xTaskGetTickCount();
    }
    rx->offset += received;

    _dln_lock();
    bool live = s_attached && epoch == s_epoch;
    if (live && tx->offset == tx->size && tx->owner)
    {
        _dln_commit(tx);
        tx->owner = NULL;
    }
    if (rx->offset && xTaskGetTickCount() - rx->start >= pdMS_TO_TICKS(DLN_FRAME_MS))
    {
        live = false;
    }
    if (live && rx->offset == rx->size)
    {
        live = _dln_receive(rx);
    }
    /* A peer parsing a prefix needs the entire payload before RESET. */
    if (live && !tx->offset && tx->owner && tx->owner->phase == DLN_ENDED)
    {
        const uint8_t type = tx->bytes[0];
        if (type == DLN_CONNECT)
        {
            /* The peer never learned this ID. Retire it locally. */
            tx->owner->terminal = 0;
            _dln_release(tx->owner);
        }
        if (type == DLN_CONNECT || type == DLN_DATA || type == DLN_WINDOW_UPDATE)
        {
            tx->owner = NULL;
            tx->size = 0;
        }
    }
    if (live && tx->offset == tx->size)
    {
        for (size_t i = 0; i < DLN_LIMIT; ++i)
        {
            dln_connection_t *conn = &s_slots[*cursor];
            *cursor = (*cursor + 1) % DLN_LIMIT;
            if (_dln_prepare(conn, tx))
            {
                break;
            }
        }
    }
    _dln_unlock();
    const TickType_t now = xTaskGetTickCount();
    if (!live)
    {
        return false;
    }
    if (tx->offset < tx->size)
    {
        if (now - tx->start >= pdMS_TO_TICKS(DLN_FRAME_MS))
        {
            return false;
        }
        result = device_stream_network_send(stream, tx->bytes + tx->offset,
                                            tx->size - tx->offset, &sent);
        if (result != ESP_OK && result != ESP_ERR_TIMEOUT)
        {
            return false;
        }
        tx->offset += sent;
    }
    if (!sent && !received)
    {
        TickType_t wait = portMAX_DELAY;
        if (rx->offset)
        {
            const TickType_t elapsed = now - rx->start;
            wait = elapsed >= pdMS_TO_TICKS(DLN_FRAME_MS) ? 0 : pdMS_TO_TICKS(DLN_FRAME_MS) - elapsed;
        }
        if (tx->offset < tx->size)
        {
            const TickType_t left = pdMS_TO_TICKS(DLN_FRAME_MS) - (now - tx->start);
            if (left < wait)
            {
                wait = left;
            }
        }
        xSemaphoreTake(s_io, wait);
    }
    return true;
}

static void _dln_session(device_stream_t *stream, uint32_t generation, uint32_t ticket)
{
    dln_frame_t *frames = heap_caps_malloc(2 * sizeof(*frames), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    _dln_lock();
    if (s_attached || !s_running || generation != s_generation || ticket != s_epoch)
    {
        _dln_unlock();
        free(frames);
        return;
    }
    if (!frames)
    {
        _dln_detach(ESP_ERR_NO_MEM);
        _dln_unlock();
        return;
    }
    s_last_id = 0;
    s_attached = true;
    _dln_changed();
    _dln_unlock();

    size_t cursor = 0;
    frames[0].offset = 0;
    frames[0].size = DLN_HEADER;
    frames[1].owner = NULL;
    frames[1].offset = 0;
    frames[1].size = 0;
    while (_dln_pump(stream, ticket, &frames[0], &frames[1], &cursor))
    {
    }
    _dln_lock();
    if (s_epoch == ticket)
    {
        _dln_detach(ESP_ERR_INVALID_STATE);
    }
    _dln_unlock();
    free(frames);
}

static dln_connection_t *_dln_allocate(const char *host, bool playback)
{
    for (size_t i = 0; i < DLN_LIMIT; ++i)
    {
        dln_connection_t *conn = &s_slots[i];
        if (conn->phase != DLN_FREE)
        {
            continue;
        }
        uint8_t *windows = heap_caps_malloc(2 * DLN_WINDOW, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!windows)
        {
            return NULL;
        }
        *conn = (dln_connection_t)
        {
            .phase = DLN_WAITING,
            .owned = true,
            .playback = playback,
            .rx.bytes = windows,
            .tx.bytes = windows + DLN_WINDOW,
            .readable = conn->readable,
            .writable = conn->writable,
        };
        memcpy(conn->host, host, strlen(host) + 1);
        _dln_changed();
        return conn;
    }
    return NULL;
}

uint32_t dln_playback_id(void)
{
    if (!s_lock)
    {
        return 0;
    }
    _dln_lock();
    const uint32_t id = s_playback_id;
    _dln_unlock();
    return id;
}

static esp_err_t _dln_begin(const char *host, uint16_t port, bool playback,
                            uint32_t playback_id, dln_connection_t **out)
{
    if (!out)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out = NULL;
    if (!host || port != 443 || !dln_host_valid(host, strnlen(host, 254)))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock)
    {
        return ESP_ERR_INVALID_STATE;
    }
    _dln_lock();
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (s_generation && (!playback || (playback_id && playback_id == s_playback_id)))
    {
        *out = _dln_allocate(host, playback);
        result = *out ? ESP_OK : ESP_ERR_NO_MEM;
    }
    _dln_unlock();
    return result;
}

esp_err_t dln_playback_begin(const char *host, uint16_t port, uint32_t playback_id,
                             dln_connection_t **out)
{
    return _dln_begin(host, port, true, playback_id, out);
}

esp_err_t dln_connect_begin(const char *host, uint16_t port, bool playback, dln_connection_t **out)
{
    return _dln_begin(host, port, playback, playback ? dln_playback_id() : 0, out);
}

static bool _dln_pending(const dln_connection_t *conn)
{
    return conn->phase == DLN_WAITING || conn->phase == DLN_CONNECTING;
}

static esp_err_t _dln_connect_until(dln_connection_t *conn, dln_deadline_t deadline)
{
    _dln_lock();
    while (_dln_pending(conn) && _dln_wait(conn->readable, deadline))
    {
        /* Recheck admission after every wake using the same deadline. */
    }
    const esp_err_t result = _dln_pending(conn) ? ESP_ERR_TIMEOUT : conn->result;
    _dln_unlock();
    return result;
}

esp_err_t dln_connect_wait(dln_connection_t *conn, uint32_t timeout_ms)
{
    if (!conn)
    {
        return ESP_ERR_INVALID_ARG;
    }
    return _dln_connect_until(conn, _dln_deadline(timeout_ms));
}

esp_err_t dln_connect(const char *host, uint16_t port, bool playback, uint32_t timeout_ms,
                      dln_connection_t **out)
{
    const dln_deadline_t deadline = _dln_deadline(timeout_ms);
    esp_err_t err = dln_connect_begin(host, port, playback, out);
    if (err != ESP_OK)
    {
        return err;
    }
    err = _dln_connect_until(*out, deadline);
    if (err != ESP_OK)
    {
        dln_cancel(*out);
        dln_close(*out);
        *out = NULL;
    }
    return err;
}

static esp_err_t _dln_ready(dln_connection_t *conn, bool writing, dln_deadline_t deadline)
{
    while (conn->phase == DLN_ACTIVE)
    {
        if (writing ? _dln_space(conn) != 0 : conn->rx.count || conn->eof)
        {
            return ESP_OK;
        }
        if (!_dln_wait(writing ? conn->writable : conn->readable, deadline) &&
                conn->phase == DLN_ACTIVE)
        {
            return ESP_ERR_TIMEOUT;
        }
    }
    return conn->phase == DLN_ENDED ? conn->result : ESP_ERR_INVALID_STATE;
}

esp_err_t dln_read(dln_connection_t *conn, void *data, size_t capacity, size_t *received,
                   uint32_t timeout_ms)
{
    if (!received)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *received = 0;
    if (!conn || !data || !capacity)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const dln_deadline_t deadline = _dln_deadline(timeout_ms);
    _dln_lock();
    const esp_err_t result = _dln_ready(conn, false, deadline);
    if (result == ESP_OK)
    {
        *received = _dln_min(capacity, conn->rx.count);
        _dln_take(&conn->rx, data, *received);
        conn->consumed += *received;
        if (conn->consumed - conn->advertised >= DLN_PAYLOAD)
        {
            _dln_wake();
        }
    }
    _dln_unlock();
    return result;
}

esp_err_t dln_write(dln_connection_t *conn, const void *data, size_t size, size_t *sent,
                    uint32_t timeout_ms)
{
    if (!sent)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *sent = 0;
    if (!conn || (!data && size))
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!size)
    {
        return ESP_OK;
    }
    const dln_deadline_t deadline = _dln_deadline(timeout_ms);
    _dln_lock();
    const esp_err_t result = _dln_ready(conn, true, deadline);
    if (result == ESP_OK)
    {
        *sent = _dln_min(size, _dln_space(conn));
        _dln_append(&conn->tx, data, *sent);
        _dln_wake();
    }
    _dln_unlock();
    return result;
}

esp_err_t dln_poll(dln_connection_t *conn, bool writing, uint32_t timeout_ms)
{
    if (!conn)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const dln_deadline_t deadline = _dln_deadline(timeout_ms);
    _dln_lock();
    const esp_err_t result = _dln_ready(conn, writing, deadline);
    _dln_unlock();
    return result;
}

void dln_cancel(dln_connection_t *conn)
{
    if (conn)
    {
        _dln_lock();
        if (_dln_pending(conn) || conn->phase == DLN_ACTIVE)
        {
            _dln_end(conn, ESP_ERR_INVALID_STATE, DLN_RESET);
        }
        _dln_unlock();
    }
}

void dln_close(dln_connection_t *conn)
{
    if (conn)
    {
        _dln_lock();
        if (_dln_pending(conn))
        {
            _dln_end(conn, ESP_ERR_INVALID_STATE, DLN_RESET);
        }
        conn->owned = false;
        _dln_release(conn);
        _dln_wake();
        _dln_unlock();
    }
}

void dln_set_route(uint8_t route)
{
    if (!s_lock || route > 2)
    {
        return;
    }
    _dln_lock();
    if (s_running && s_route != route)
    {
        s_route = route;
        device_stream_network_changed();
    }
    _dln_unlock();
}

static void _dln_init(void)
{
    static StaticSemaphore_t lock;
    static StaticSemaphore_t io;
    static StaticSemaphore_t dispatch;
    static StaticSemaphore_t done;
    static StaticSemaphore_t readable[DLN_LIMIT];
    static StaticSemaphore_t writable[DLN_LIMIT];

    s_io = xSemaphoreCreateBinaryStatic(&io);
    s_dispatch = xSemaphoreCreateBinaryStatic(&dispatch);
    s_done = xSemaphoreCreateBinaryStatic(&done);
    for (size_t i = 0; i < DLN_LIMIT; ++i)
    {
        s_slots[i].readable = xSemaphoreCreateBinaryStatic(&readable[i]);
        s_slots[i].writable = xSemaphoreCreateBinaryStatic(&writable[i]);
    }
    s_lock = xSemaphoreCreateMutexStatic(&lock);
}

esp_err_t dln_start(void (*state)(bool, bool), void (*sync_time)(uint64_t),
                    void (*diagnostic)(uint8_t, uint32_t))
{
    static const device_stream_network_t provider =
    {
        .snapshot = _dln_snapshot,
        .control = _dln_control,
        .ticket = _dln_ticket,
        .session = _dln_session,
        .lost = _dln_lost,
        .wake = _dln_wake,
    };
    if (!state)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock)
    {
        _dln_init();
    }
    esp_err_t err = device_stream_set_network(&provider);
    if (err != ESP_OK)
    {
        return err;
    }
    _dln_lock();
    s_running = true;
    s_route = 0;
    s_callbacks = (dln_callbacks_t)
    {
        .state = state, .sync_time = sync_time
    };
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    s_callbacks.diagnostic = diagnostic;
#else
    (void)diagnostic;
#endif
#if DLN_EXTERNAL_STACK
    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
                                   _dln_dispatch, "dln_control", DLN_CALLBACK_STACK, NULL,
                                   4, NULL, CONFIG_MAIN_PROJECT_TASK_CORE_ID, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    const BaseType_t created = xTaskCreatePinnedToCore(_dln_dispatch, "dln_control", DLN_CALLBACK_STACK,
        NULL, 4, NULL, CONFIG_MAIN_PROJECT_TASK_CORE_ID);
#endif
    if (created != pdPASS)
    {
        s_running = false;
        err = ESP_ERR_NO_MEM;
    }
    _dln_unlock();
    if (err != ESP_OK)
    {
        device_stream_set_network(NULL);
    }
    return err;
}

void dln_stop(void)
{
    if (!s_lock)
    {
        return;
    }
    _dln_lock();
    const bool running = s_running;
    s_running = false;
    s_playback_id = 0;
    _dln_offline();
    _dln_unlock();
    if (running)
    {
        xSemaphoreGive(s_dispatch);
        xSemaphoreTake(s_done, portMAX_DELAY);
        device_stream_set_network(NULL);
    }
}
