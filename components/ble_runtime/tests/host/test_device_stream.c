#include <assert.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <openssl/sha.h>

#include "ble_stream.h"
#include "ble_gatt_registry.h"
#include "ble_nimble_port_revoke_journal.h"
#include "ble_l2cap_priv.h"
#include "ble_l2cap_sig_priv.h"
#include "services/gatt/ble_svc_gatt.h"
#include "esp_heap_caps.h"
#include "host_freertos.h"
#include "freertos/task.h"
#include "mt_log.h"
#include "nv_storage.h"

#define HANDLE 4U
#define PAYLOAD_SIZE 4103U
#define BULK_SIZE (1024U * 1024U)
#define MAX_TRANSFER (10U * BULK_SIZE)
#define OPEN_SIZE 20U
#define CONSUMED_STEP 65536U
#define TX_WINDOW 131072U

static struct
{
    uint8_t info[5];
    uint8_t files[2];
    uint8_t diagnostics[2];
    uint8_t accepted[OPEN_SIZE];
    uint8_t unsupported[OPEN_SIZE];
    uint8_t consumed[10];
    uint8_t duplex[5];
} s_vectors;

typedef struct test_task
{
    pthread_t thread;
    void (*entry)(void *);
    void *arg;
} test_task_t;

static test_task_t s_tasks[8];
static atomic_uint s_task_count;

static struct ble_l2cap_chan s_channel;
static struct os_mempool *s_pool;
static struct os_mbuf s_buffers[2];
static ble_l2cap_event_fn *s_callback;
static ble_npl_event_fn *s_pump;
static unsigned s_changed;
static uint8_t s_id[16];
static uint8_t s_output[OPEN_SIZE + MAX_TRANSFER + 41];
static const ble_gatt_registry_characteristic_t *s_consumed;
static atomic_size_t s_sent;
static size_t s_max_tx_sdu;
static atomic_uint s_generation;
static atomic_bool s_tx_waiting;
static pthread_mutex_t s_host = PTHREAD_MUTEX_INITIALIZER;

static atomic_uint s_grants;
static atomic_bool s_fail_grant;
static atomic_bool s_disconnecting;
static size_t s_stall_at;
static atomic_bool s_stalled;
static atomic_bool s_retry;
static atomic_bool s_block_tx;
static atomic_uint s_pumps;
static atomic_uint s_calls;
static atomic_bool s_entered;
static atomic_bool s_interrupted;
static atomic_bool s_retire;
static atomic_bool s_monitoring;
static atomic_uint s_file_logs;
static atomic_bool s_logged;
static atomic_bool s_release_log = true;

esp_err_t heap_caps_monitor_local_minimum_free_size_start(void)
{
    assert(!atomic_exchange(&s_monitoring, true));
    return ESP_OK;
}

esp_err_t heap_caps_monitor_local_minimum_free_size_stop(void)
{
    assert(atomic_exchange(&s_monitoring, false));
    return ESP_OK;
}

size_t heap_caps_get_minimum_free_size(uint32_t caps)
{
    assert(caps == MALLOC_CAP_INTERNAL);
    return s_monitoring ? 43210U : 0x00010203U;
}

static void *_test_entry(void *arg)
{
    test_task_t *task = arg;
    task->entry(task->arg);
    return NULL;
}

BaseType_t xTaskCreatePinnedToCore(void (*entry)(void *), const char *name, uint32_t depth,
                                   void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    (void)priority;
    assert(core == CONFIG_MAIN_PROJECT_TASK_CORE_ID);
    assert(!task);
    if (strcmp(name, "stream_session") == 0)
    {
        assert(depth >= 8192U);
    }
    unsigned index = atomic_fetch_add(&s_task_count, 1U);
    assert(index < sizeof(s_tasks) / sizeof(s_tasks[0]));
    test_task_t *created = &s_tasks[index];
    created->entry = entry;
    created->arg = arg;
    assert(!pthread_create(&created->thread, NULL, _test_entry, created));
    return pdPASS;
}

static void _test_join(void)
{
    for (unsigned i = 0; i < s_task_count; ++i)
    {
        assert(!pthread_join(s_tasks[i].thread, NULL));
    }
    s_task_count = 0;
}

uint32_t ble_stream_authorized_generation(uint16_t handle, bool verify_store)
{
    if (verify_store)
    {
        return handle == HANDLE || handle == HANDLE + 2 ? s_generation : 0;
    }
    assert(handle == HANDLE);
    return s_generation;
}

void ble_npl_event_init(struct ble_npl_event *event, ble_npl_event_fn *fn, void *arg)
{
    assert(event && !s_pump && !arg);
    s_pump = fn;
}

void ble_npl_event_deinit(struct ble_npl_event *event)
{
    assert(event && s_pump);
    s_pump = NULL;
}

void ble_npl_eventq_put(void *queue, struct ble_npl_event *event)
{
    assert(!queue);
    assert(!pthread_mutex_lock(&s_host));
    s_pump(event);
    ++s_pumps;
    assert(!pthread_mutex_unlock(&s_host));
}

void ble_svc_gatt_changed(uint16_t start, uint16_t end)
{
    assert(start == 1 && end == UINT16_MAX);
    ++s_changed;
}

int os_mempool_init(struct os_mempool *pool, unsigned blocks, size_t size,
                    void *memory, const char *name)
{
    assert(!s_pool && blocks == 2 && size >= BLE_STREAM_MTU && memory && name);
    s_pool = pool;
    pool->mp_num_free = blocks;
    return 0;
}

void os_mempool_unregister(struct os_mempool *pool)
{
    assert(s_pool == pool && pool->mp_num_free == 2);
    s_pool = NULL;
}

void os_mbuf_pool_init(struct os_mbuf_pool *mbufs, struct os_mempool *pool,
                       size_t size, unsigned blocks)
{
    assert(pool == s_pool && size >= BLE_STREAM_MTU && blocks == 2);
    mbufs->omp_pool = pool;
}

struct os_mbuf *os_mbuf_get_pkthdr(struct os_mbuf_pool *mbufs, unsigned length)
{
    assert(mbufs->omp_pool == s_pool && !length);
    for (unsigned i = 0; i < 2; ++i)
    {
        if (!s_buffers[i].om_omp)
        {
            --s_pool->mp_num_free;
            s_buffers[i].om_omp = mbufs;
            return &s_buffers[i];
        }
    }
    return NULL;
}

struct os_mbuf *os_msys_get(unsigned length, unsigned space)
{
    static struct os_mempool pool = {.mp_num_free = 8};
    static struct os_mbuf_pool mbufs = {.omp_pool = &pool};
    static struct os_mbuf probe;
    assert(!length && !space && !probe.om_omp);
    --pool.mp_num_free;
    probe.om_omp = &mbufs;
    return &probe;
}

void os_mbuf_free_chain(struct os_mbuf *buf)
{
    assert(buf && buf->om_omp);
    ++buf->om_omp->omp_pool->mp_num_free;
    buf->om_omp = NULL;
}

int os_mbuf_append(struct os_mbuf *buf, const void *bytes, size_t size)
{
    buf->bytes = bytes;
    buf->size = size;
    return 0;
}

int os_mbuf_copydata(struct os_mbuf *buf, size_t offset, size_t size, void *bytes)
{
    assert(!offset && size == buf->size);
    if (size)
    {
        memcpy(bytes, buf->bytes, size);
    }
    return 0;
}

int ble_l2cap_create_server(uint16_t psm, uint16_t mtu, ble_l2cap_event_fn *cb, void *arg)
{
    assert(psm == s_vectors.info[1] && mtu == BLE_STREAM_MTU && !arg);
    ++s_generation;
    s_callback = cb;
    return 0;
}

int ble_l2cap_get_chan_info(struct ble_l2cap_chan *chan, struct ble_l2cap_chan_info *info)
{
    info->peer_l2cap_mtu = chan->peer_coc_mps;
    info->peer_coc_mtu = chan->coc_tx.mtu;
    return 0;
}

int ble_l2cap_recv_ready(struct ble_l2cap_chan *chan, struct os_mbuf *rx)
{
    assert(chan == &s_channel && !chan->coc_rx.sdus[0]);
    assert(chan->initial_credits == chan->coc_rx.credits);
    chan->coc_rx.sdus[0] = rx;
    return 0;
}

int ble_l2cap_sig_le_credits(uint16_t handle, uint16_t scid, uint16_t credits)
{
    assert(handle == HANDLE && scid == s_channel.scid && s_channel.coc_rx.sdus[0]);
    const unsigned balance = s_channel.coc_rx.credits;
    assert(balance <= BLE_STREAM_RX_SLOTS / 2U);
    assert(credits && credits + balance <= BLE_STREAM_RX_SLOTS);
    if (atomic_exchange(&s_fail_grant, false))
    {
        return BLE_HS_ENOMEM;
    }
    ++s_grants;
    return 0;
}

int ble_l2cap_disconnect(struct ble_l2cap_chan *chan)
{
    assert(chan == &s_channel);
    s_disconnecting = true;
    return 0;
}

int ble_l2cap_send(struct ble_l2cap_chan *chan, struct os_mbuf *tx)
{
    assert(chan == &s_channel && !s_stalled && tx->size + 2 <= chan->peer_coc_mps);
    if (s_block_tx || atomic_exchange(&s_retry, false))
    {
        s_tx_waiting = true;
        os_mbuf_free_chain(tx);
        return BLE_HS_ENOMEM;
    }
    size_t before = s_sent;
    assert(before + tx->size <= sizeof(s_output));
    if (tx->size > s_max_tx_sdu)
    {
        s_max_tx_sdu = tx->size;
    }
    memcpy(s_output + before, tx->bytes, tx->size);
    s_sent = before + tx->size;
    if (before == s_stall_at)
    {
        chan->coc_tx.sdus[0] = tx;
        s_stalled = true;
        return BLE_HS_ESTALLED;
    }
    os_mbuf_free_chain(tx);
    return 0;
}

static int _test_accept(struct ble_l2cap_chan *chan, uint16_t handle)
{
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_ACCEPT,
        .accept = {.chan = chan, .conn_handle = handle}
    };
    return s_callback(&event, NULL);
}

static void _test_connect(unsigned mps)
{
    s_channel = (struct ble_l2cap_chan)
    {
        .conn_handle = HANDLE, .scid = 64, .peer_coc_mps = mps,
        .coc_tx = {.mtu = BLE_STREAM_MTU, .credits = UINT16_MAX}
    };
    s_grants = 0;
    s_fail_grant = false;
    s_stall_at = 0;
    s_stalled = false;
    s_disconnecting = false;
    s_block_tx = false;
    s_tx_waiting = false;
    s_retry = true;
    s_sent = 0;
    s_max_tx_sdu = 0;
    assert(_test_accept(&s_channel, HANDLE + 1) == BLE_HS_EAUTHOR);
    assert(_test_accept(&s_channel, HANDLE) == 0);
    assert(s_channel.coc_rx.credits == BLE_STREAM_RX_SLOTS);
    struct ble_l2cap_chan second = s_channel;
    assert(_test_accept(&second, HANDLE) == BLE_HS_ENOMEM);
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_CONNECTED,
        .connect = {.chan = &s_channel}
    };
    assert(!s_callback(&event, NULL));
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_ERR_INVALID_STATE);
}

static void _test_open(void)
{
    assert(ble_stream_start() == ESP_OK);
    ble_stream_binding_commit(false);
    _test_connect(39);
}

static unsigned _test_credits(void)
{
    assert(!pthread_mutex_lock(&s_host));
    unsigned credits = s_channel.coc_rx.credits;
    assert(!pthread_mutex_unlock(&s_host));
    return credits;
}

static void _test_feed(const uint8_t *bytes, size_t size)
{
    const TickType_t start = xTaskGetTickCount();
    while (!_test_credits())
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(1000));
        vTaskDelay(1);
    }
    /* One credit per frame, with IDF continuation for an incomplete SDU. */
    assert(!pthread_mutex_lock(&s_host));
    struct os_mbuf *rx = s_channel.coc_rx.sdus[0];
    assert(rx);
    s_channel.coc_rx.sdus[0] = NULL;
    rx->bytes = bytes;
    rx->size = size;
    const unsigned frames = (size + 2U + BLE_STREAM_RX_MPS - 1U) / BLE_STREAM_RX_MPS;
    unsigned *credits = &s_channel.coc_rx.credits;
    *credits = frames < *credits ? *credits - frames : 0;
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_DATA_RECEIVED,
        .receive = {.chan = &s_channel, .sdu_rx = rx}
    };
    assert(!s_callback(&event, NULL));
    assert(s_channel.coc_rx.sdus[0]);
    assert(!pthread_mutex_unlock(&s_host));
}

static void _test_wait(atomic_bool *flag)
{
    const TickType_t start = xTaskGetTickCount();
    while (!*flag)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(2000));
        vTaskDelay(1);
    }
}

void stream_test_log(const char *format, ...)
{
    if (strncmp(format, "CoC file ", 9) != 0)
    {
        return;
    }
    char line[128];
    va_list args;
    va_start(args, format);
    vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    assert(!strcmp(line, "CoC file internal_min=43210 stack_hwm=0 "
                         "internal_free=305419896 psram_free=123456"));
    ++s_file_logs;
    s_logged = true;
    _test_wait(&s_release_log);
}

static uint16_t _test_stream_id(void)
{
    assert(s_sent >= OPEN_SIZE && !s_output[0]);
    const uint16_t id = s_output[18] | ((uint16_t)s_output[19] << 8);
    assert(id);
    return id;
}

static void _test_unstall(void)
{
    assert(!pthread_mutex_lock(&s_host));
    os_mbuf_free_chain(s_channel.coc_tx.sdus[0]);
    s_channel.coc_tx.sdus[0] = NULL;
    s_stalled = false;
    s_tx_waiting = false;
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_TX_UNSTALLED,
        .tx_unstalled = {.chan = &s_channel}
    };
    assert(!s_callback(&event, NULL));
    assert(!pthread_mutex_unlock(&s_host));
}

static void _test_response(uint8_t status)
{
    _test_wait(&s_stalled);
    assert(s_sent == OPEN_SIZE && s_output[0] == status && s_output[1] == 1);
    if (status == 0)
    {
        assert(!memcmp(s_output + 2, s_id, 16));
        assert(_test_stream_id());
    }
    else
    {
        assert(!memcmp(s_output + 1, s_vectors.unsupported + 1, OPEN_SIZE - 1));
    }
    _test_unstall();
}

static int _test_write_consumed(uint16_t handle, const uint8_t *bytes, uint16_t length)
{
    ble_gatt_registry_access_context_t access =
    {
        .op = BLE_GATT_REGISTRY_OP_WRITE_CHR,
        .write_data = bytes,
        .write_len = length,
    };
    assert(!pthread_mutex_lock(&s_host));
    int result = s_consumed->access_cb(handle, 0, &access, s_consumed->arg);
    assert(!pthread_mutex_unlock(&s_host));
    return result;
}

static int _test_consume(uint16_t stream_id, uint64_t offset)
{
    uint8_t bytes[10] = {(uint8_t)stream_id, (uint8_t)(stream_id >> 8)};
    for (unsigned i = 0; i < sizeof(offset); ++i)
    {
        bytes[i + 2] = (uint8_t)(offset >> (8U * i));
    }
    return _test_write_consumed(HANDLE, bytes, sizeof(bytes));
}

static void _test_wait_sent(size_t target)
{
    const TickType_t start = xTaskGetTickCount();
    while (s_sent < target)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(2000));
        vTaskDelay(1);
    }
}

static void _test_disconnect(void)
{
    assert(!pthread_mutex_lock(&s_host));
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_DISCONNECTED,
        .disconnect = {.chan = &s_channel}
    };
    assert(!s_callback(&event, NULL));
    os_mbuf_free_chain(s_channel.coc_rx.sdus[0]);
    if (s_channel.coc_tx.sdus[0])
    {
        os_mbuf_free_chain(s_channel.coc_tx.sdus[0]);
    }
    assert(!pthread_mutex_unlock(&s_host));
}

static void _test_finish(void)
{
    _test_disconnect();
    assert(ble_stream_stop() == ESP_OK);
    _test_join();
    ble_stream_release();
    assert(!s_pool && !s_pump && !s_monitoring);
}

static void _test_binding_response(uint8_t status)
{
    _test_feed(s_vectors.diagnostics, 2);
    _test_response(status);
    _test_finish();
}

static void test_binding(void)
{
    bool created;
    bool pending;
    uint8_t previous[16];

    nv_storage_fake_reset();
    assert(ble_stream_start() == ESP_OK);
    ble_stream_binding_commit(false);
    assert(s_changed == 1 && nv_storage_fake_blob_len() == 16);
    assert(ble_stream_binding_load(false, s_id, &created) == ESP_OK && !created);
    _test_connect(39);
    _test_binding_response(0);
    _test_open();
    _test_binding_response(0);
    assert(s_changed == 1);

    nv_storage_fake_fail_next_get(ESP_FAIL);
    _test_open();
    _test_binding_response(3);
    _test_open();
    _test_binding_response(0);

    memcpy(previous, s_id, 16);
    assert(ble_nimble_port_revoke_journal_begin() == ESP_OK);
    nv_storage_fake_fail_next_write();
    assert(ble_stream_binding_clear() == ESP_FAIL);
    assert(ble_nimble_port_revoke_journal_pending(&pending) == ESP_OK && pending);
    assert(ble_stream_binding_clear() == ESP_OK);
    assert(ble_stream_binding_clear() == ESP_OK);
    assert(ble_nimble_port_revoke_journal_end() == ESP_OK);
    assert(!nv_storage_fake_blob_len());

    assert(ble_stream_start() == ESP_OK);
    nv_storage_fake_fail_next_write();
    ble_stream_binding_commit(true);
    assert(!nv_storage_fake_blob_len());
    _test_connect(39);
    _test_binding_response(3);
    assert(ble_stream_start() == ESP_OK);
    ble_stream_binding_commit(true);
    assert(ble_stream_binding_load(false, s_id, &created) == ESP_OK && !created);
    assert(memcmp(previous, s_id, 16) && s_changed == 1);
    _test_connect(39);
    _test_binding_response(0);

    memcpy(previous, s_id, 16);
    assert(ble_stream_binding_load(true, s_id, &created) == ESP_OK && created);
    assert(memcmp(previous, s_id, 16));
    assert(nv_storage_set_blob("ble.stream.id", s_id, 15) == ESP_OK);
    _test_open();
    _test_binding_response(3);
    assert(nv_storage_fake_blob_len() == 15);
    memcpy(s_id, s_vectors.accepted + 2, 16);
    assert(nv_storage_set_blob("ble.stream.id", s_id, 16) == ESP_OK);
}

static void test_rejected_open(void)
{
    const uint8_t invalid_version[] = {2, 2};
    const uint8_t invalid_purpose[] = {1, 3};
    const uint8_t *requests[] = {s_vectors.files, invalid_version, invalid_purpose};

    assert(ble_stream_capabilities() == 2);
    for (unsigned i = 0; i < 3; ++i)
    {
        _test_open();
        _test_feed(requests[i], 2);
        _test_response(1);
        assert(!s_disconnecting);
        _test_finish();
    }
}

static void test_transfer(uint8_t mode, uint32_t length, size_t sdu)
{
    static uint8_t payload[MAX_TRANSFER];
    uint8_t request[] = {s_vectors.diagnostics[0], s_vectors.diagnostics[1], mode,
                         (uint8_t)length, (uint8_t)(length >> 8),
                         (uint8_t)(length >> 16), (uint8_t)(length >> 24)
                        };
    if (length == MAX_TRANSFER)
    {
        memcpy(request + 2, s_vectors.duplex, sizeof(s_vectors.duplex));
    }
    const uint8_t heap[] = {0x78, 0x56, 0x34, 0x12, 3, 2, 1, 0};
    const size_t rx = mode == 3 ? 0 : length;
    const size_t tx = mode == 2 ? 0 : length;
    const unsigned peer_mps = length == MAX_TRANSFER ? 247 : 39;
    uint8_t digest[32];

    for (unsigned i = 0; i < length; ++i)
    {
        payload[i] = (uint8_t)(i * 17U + 3U);
    }
    assert(ble_stream_start() == ESP_OK);
    ble_stream_binding_commit(false);
    _test_connect(peer_mps);
    s_stall_at = SIZE_MAX;
    _test_feed(request, 1);
    _test_feed(request + 1, 4);
    _test_feed(request + 5, 2);
    /* Duplex must make outbound progress before the first inbound data byte. */
    _test_wait_sent(OPEN_SIZE + (mode == 4 && length ? 1U : 0U));
    assert(!memcmp(s_output, s_vectors.accepted, OPEN_SIZE - 2));
    const uint16_t stream_id = _test_stream_id();
    size_t consumed = 0;
    for (size_t offset = 0; offset < rx;)
    {
        size_t n = rx - offset;
        if (n > sdu)
        {
            n = sdu;
        }
        _test_feed(payload + offset, n);
        offset += n;
        if (s_sent >= OPEN_SIZE + consumed + CONSUMED_STEP)
        {
            consumed += CONSUMED_STEP;
            assert(!_test_consume(stream_id, consumed));
        }
    }
    while (consumed + CONSUMED_STEP <= tx + 41)
    {
        consumed += CONSUMED_STEP;
        _test_wait_sent(OPEN_SIZE + consumed);
        assert(!_test_consume(stream_id, consumed));
    }
    _test_wait_sent(OPEN_SIZE + tx + 41);
    assert(!s_disconnecting && s_sent == OPEN_SIZE + tx + 41);
    if (rx == BULK_SIZE)
    {
        assert(s_grants > 0 && s_grants < rx / sdu);
    }
    for (size_t i = 0; i < tx; ++i)
    {
        uint8_t expected = mode == 1 ? payload[i] : (uint8_t)(i * 31 + i / 256 + 165);
        assert(s_output[OPEN_SIZE + i] == expected);
    }
    const uint8_t *trailer = s_output + OPEN_SIZE + tx;
    assert(SHA256(payload, rx, digest) == digest);
    assert(!trailer[0] && !memcmp(trailer + 1, digest, 32));
    assert(!memcmp(trailer + 33, heap, sizeof(heap)));
    _test_finish();
    if (tx >= peer_mps - 2U)
    {
        assert(s_max_tx_sdu == peer_mps - 2U);
    }
}

static void test_credit_backpressure(size_t last_size)
{
    const size_t prefix = BLE_STREAM_RX_SLOTS - 2U;
    const size_t length = prefix + last_size;
    uint8_t payload[BLE_STREAM_RX_SLOTS - 2U + BLE_STREAM_MTU];
    const uint8_t request[] = {1, 2, 2, (uint8_t)length, (uint8_t)(length >> 8), 0, 0};
    uint8_t digest[32];

    for (size_t i = 0; i < length; ++i)
    {
        payload[i] = (uint8_t)i;
    }
    _test_open();
    _test_feed(request, sizeof(request));
    const TickType_t start = xTaskGetTickCount();
    while (!s_stalled)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(500));
        vTaskDelay(1);
    }
    for (size_t i = 0; i < prefix; ++i)
    {
        _test_feed(payload + i, 1);
    }
    /* The partially read opening SDU owns one slot. The last credit can
     * start a multi-frame SDU that finishes on continuation credits. */
    assert(_test_credits() == 1 && !s_grants);
    _test_feed(payload + prefix, last_size);
    assert(!_test_credits() && !s_grants);
    s_fail_grant = true;
    _test_response(0);
    while (s_sent < OPEN_SIZE + 41 || !_test_credits())
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(500));
        vTaskDelay(1);
    }
    assert(!s_fail_grant && s_grants > 0);
    assert(SHA256(payload, length, digest) == digest);
    assert(!memcmp(s_output + OPEN_SIZE + 1, digest, 32));
    _test_finish();
}

static void test_credit_shutdown(void)
{
    _test_open();
    /* Empty SDUs consume a frame but leave all slots available. */
    for (unsigned i = 0; i < BLE_STREAM_RX_SLOTS / 2U; ++i)
    {
        _test_feed(NULL, 0);
    }
    assert(s_grants == 1 && _test_credits() == BLE_STREAM_RX_SLOTS);
    assert(ble_stream_stop() == ESP_OK);
    for (unsigned i = 0; i < BLE_STREAM_RX_SLOTS; ++i)
    {
        _test_feed(s_id, 1);
    }
    assert(!_test_credits() && s_grants == 1 && !s_sent);
    _test_finish();
}

static void test_diagnostic_limits(void)
{
    const uint8_t invalid[][7] =
    {
        {1, 2, 5, 0, 0, 0, 0},
        {1, 2, 1, 1, 0, 0xa0, 0},
    };
    for (unsigned i = 0; i < 2; ++i)
    {
        _test_open();
        _test_feed(invalid[i], sizeof(invalid[i]));
        _test_response(0);
        while (!s_disconnecting)
        {
            vTaskDelay(1);
        }
        assert(s_sent == OPEN_SIZE);
        _test_finish();
    }
}

static void *_test_writer(void *arg)
{
    uint8_t bytes[256] = {0};
    assert(device_stream_write(arg, bytes, sizeof(bytes), 30000) == ESP_ERR_INVALID_STATE);
    return NULL;
}

static void _test_file(device_stream_t *stream, const uint8_t binding[16], void *ctx)
{
    assert(s_monitoring);
    assert(ctx == &s_channel && !memcmp(binding, s_id, 16));
    ++s_calls;
    pthread_t writer;
    uint8_t byte;
    size_t n;
    assert(device_stream_read(stream, &byte, 1, &n, 0) == ESP_ERR_TIMEOUT && n == 0);
    assert(!pthread_create(&writer, NULL, _test_writer, stream));
    s_entered = true;
    assert(device_stream_read(stream, &byte, 1, &n, 30000) == ESP_ERR_INVALID_STATE && n == 0);
    assert(!pthread_join(writer, NULL));
    s_interrupted = true;
    while (!s_retire)
    {
        vTaskDelay(1);
    }
    device_stream_close(stream);
}

static void test_consumed_characteristic(void)
{
    const uint8_t uuid[] =
    {
        0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
        0x44, 0x4f, 0xf6, 0x65, 0x22, 0x8c, 0x2a, 0x8f,
    };
    const ble_gatt_registry_service_t *service;
    assert(ble_gatt_registry_get_service(0, &service) == ESP_OK);
    assert(service->characteristic_count == 2);
    assert(ble_gatt_registry_lookup_by_uuid(uuid, &s_consumed) == ESP_OK);
    assert(s_consumed == &service->characteristics[1]);
    assert(s_consumed->properties == BLE_GATT_REGISTRY_PROP_WRITE);
    assert(s_consumed->write_admission == BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND);
    ble_gatt_registry_access_context_t access = {.op = BLE_GATT_REGISTRY_OP_READ_CHR};
    assert(s_consumed->access_cb(HANDLE, 0, &access, NULL) == BLE_ATT_ERR_READ_NOT_PERMITTED);
    assert(s_vectors.accepted[18] == 0x34 && s_vectors.accepted[19] == 0x12);
    assert(!memcmp(s_vectors.consumed, s_vectors.accepted + 18, 2));
    assert(s_vectors.unsupported[0] == 1);
    assert(!memcmp(s_vectors.unsupported + 2, (uint8_t[18])
    {
        0
    }, 18));
}

static void test_info(void)
{
    const ble_gatt_registry_service_t *service;
    assert(ble_gatt_registry_get_service(0, &service) == ESP_OK);
    const ble_gatt_registry_characteristic_t *info = service->characteristics;
    assert(info->read_admission == BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND);
    assert(info->properties == BLE_GATT_REGISTRY_PROP_READ);
    uint8_t bytes[5];
    uint16_t length = 0;
    ble_gatt_registry_access_context_t access =
    {
        .op = BLE_GATT_REGISTRY_OP_READ_CHR,
        .read_out = bytes,
        .read_capacity = sizeof(bytes),
        .read_len = &length,
    };
    assert(info->access_cb(HANDLE + 1, 0, &access, NULL) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    --access.read_capacity;
    assert(info->access_cb(HANDLE, 0, &access, NULL) == BLE_ATT_ERR_INSUFFICIENT_RES);
    assert(!length);
    ++access.read_capacity;
    assert(info->access_cb(HANDLE, 0, &access, NULL) == 0);
    assert(length == sizeof(bytes) && !memcmp(bytes, s_vectors.info, length));
}

static void test_retiring_session(void)
{
    const uint8_t *request = s_vectors.files;

    assert(device_stream_set_file_handler(_test_file, &s_channel) == ESP_OK);
    assert(ble_stream_capabilities() == 3);
    _test_open();
    test_info();
    _test_feed(request, 2);
    _test_wait(&s_stalled);
    assert(!s_entered && !s_monitoring);
    s_block_tx = true;
    _test_response(0);
    _test_wait(&s_entered);
    _test_wait(&s_tx_waiting);
    ble_stream_abort(s_generation - 1);
    assert(!s_interrupted);
    assert(ble_stream_stop() == ESP_OK);
    s_block_tx = false;
    _test_feed(s_id, 1);
    assert(s_sent == OPEN_SIZE);
    _test_disconnect();
    ble_stream_release();
    _test_wait(&s_interrupted);
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_ERR_INVALID_STATE);
    _test_open();
    _test_feed(request, 2);
    _test_response(2);
    assert(s_monitoring && !s_file_logs);
    s_retire = true;
    assert(s_calls == 1 && !s_disconnecting);
    _test_finish();
    assert(s_file_logs == 1);
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_OK);
}

static void _test_return_file(device_stream_t *stream, const uint8_t binding[16], void *ctx)
{
    assert(stream && !memcmp(binding, s_id, 16) && !ctx);
    assert(s_monitoring);
}

static void test_immediate_next_channel(void)
{
    assert(device_stream_set_file_handler(_test_return_file, NULL) == ESP_OK);
    const unsigned before = s_file_logs;
    s_logged = false;
    s_release_log = false;
    _test_open();
    _test_feed(s_vectors.files, 2);
    _test_response(0);
    _test_wait(&s_logged);
    assert(!s_monitoring);
    const uint16_t previous = _test_stream_id();
    /* Reuse the same ACL and channel storage while serial output is blocked. */
    _test_disconnect();
    assert(!_test_consume(previous, CONSUMED_STEP));
    s_logged = false;
    _test_connect(23);
    _test_feed(s_vectors.files, 2);
    _test_response(0);
    assert(_test_stream_id() == previous + 1U);
    assert(!_test_consume(previous, CONSUMED_STEP));
    assert(_test_consume(_test_stream_id(), CONSUMED_STEP) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    _test_wait(&s_logged);
    s_release_log = true;
    _test_finish();
    assert(s_file_logs == before + 2);
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_OK);
}

static void _test_close_file(device_stream_t *stream, const uint8_t binding[16], void *ctx)
{
    assert(!ctx && !memcmp(binding, s_id, 16));
    size_t n;
    uint8_t byte;
    assert(device_stream_read(stream, &byte, 1, &n, 0) == ESP_OK && n == 1 && byte == 42);
    assert(device_stream_write(stream, &byte, 1, 0) == ESP_OK);
    s_entered = true;
    _test_wait(&s_retire);
    device_stream_close(stream);
    assert(device_stream_read(stream, &byte, 1, &n, 0) == ESP_ERR_INVALID_STATE && !n);
    assert(device_stream_write(stream, &byte, 1, 0) == ESP_ERR_INVALID_STATE);
}

static void test_residual_credit_and_close(void)
{
    const unsigned before_logs = s_file_logs;
    s_entered = false;
    s_retire = false;
    assert(device_stream_set_file_handler(_test_close_file, NULL) == ESP_OK);
    _test_open();
    const uint8_t request[] = {s_vectors.files[0], s_vectors.files[1], 42};
    _test_feed(request, sizeof(request));
    _test_wait(&s_stalled);
    for (unsigned i = 1; i < BLE_STREAM_RX_SLOTS; ++i)
    {
        _test_feed(s_id, 1);
    }
    assert(!_test_credits());
    assert(!pthread_mutex_lock(&s_host));
    s_channel.coc_tx.credits = 0;
    assert(!pthread_mutex_unlock(&s_host));
    _test_response(0);
    _test_wait(&s_entered);
    /* The reader released just one slot. The writer still has no TX credit. */
    const unsigned before = s_pumps;
    const TickType_t start = xTaskGetTickCount();
    while (!_test_credits() || s_pumps == before)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(500));
        vTaskDelay(1);
    }
    assert(_test_credits() == 1 && s_sent == OPEN_SIZE);
    s_retire = true;
    _test_wait(&s_disconnecting);
    assert(!_test_consume(_test_stream_id(), CONSUMED_STEP));
    assert(!pthread_mutex_lock(&s_host));
    s_channel.coc_tx.credits = 1;
    assert(!pthread_mutex_unlock(&s_host));
    _test_feed(s_id, 1);
    _test_finish();
    assert(s_sent == OPEN_SIZE && s_grants == 1);
    assert(s_file_logs == before_logs + 1);
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_OK);
}

static void _test_window_file(device_stream_t *stream, const uint8_t binding[16], void *ctx)
{
    static const uint8_t block[CONSUMED_STEP] = {0};
    assert(!ctx && !memcmp(binding, s_id, 16));
    for (unsigned i = 0; i < 4; ++i)
    {
        assert(device_stream_write(stream, block, sizeof(block), BLE_STREAM_IDLE_MS) == ESP_OK);
    }
    assert(device_stream_write(stream, block, 1, BLE_STREAM_IDLE_MS) == ESP_OK);
}

static void _test_window_wait(size_t bytes)
{
    _test_wait_sent(OPEN_SIZE + bytes);
    const unsigned before = s_pumps;
    vTaskDelay(pdMS_TO_TICKS(25));
    /* Allow the next SDU to reach the pump, but no 2 ms retry loop. */
    assert(s_pumps - before <= 2);
    assert(s_sent == OPEN_SIZE + bytes && !s_disconnecting);
}

static void test_downstream_window(void)
{
    assert(device_stream_set_file_handler(_test_window_file, NULL) == ESP_OK);
    assert(ble_stream_start() == ESP_OK);
    ble_stream_binding_commit(false);
    _test_connect(247);
    _test_feed(s_vectors.files, 2);
    _test_wait(&s_stalled);
    /* First business SDU retries once, then stalls with ownership transferred. */
    s_stall_at = OPEN_SIZE;
    s_retry = true;
    _test_response(0);
    _test_wait(&s_stalled);
    assert(s_tx_waiting && s_sent == OPEN_SIZE + 245);
    _test_unstall();
    const uint16_t id = _test_stream_id();
    _test_window_wait(TX_WINDOW);

    uint8_t sample[11] = {0};
    memcpy(sample, s_vectors.consumed, sizeof(s_vectors.consumed));
    memcpy(sample, s_output + 18, 2);
    assert(_test_write_consumed(HANDLE + 1, sample, 10) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    assert(_test_write_consumed(HANDLE + 2, sample, 10) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    assert(_test_write_consumed(HANDLE, NULL, 10) == BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
    assert(_test_write_consumed(HANDLE, sample, 9) == BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
    assert(_test_write_consumed(HANDLE, sample, 11) == BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
    assert(_test_consume(0, CONSUMED_STEP) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(_test_consume(id, 0) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(_test_consume(id, CONSUMED_STEP + 1) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(_test_consume(id, TX_WINDOW + CONSUMED_STEP) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(_test_consume(id, (UINT64_C(1) << 56) + CONSUMED_STEP) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(!_test_consume(id - 1, CONSUMED_STEP));
    _test_window_wait(TX_WINDOW);
    assert(!_test_write_consumed(HANDLE, sample, 10));
    _test_window_wait(TX_WINDOW + CONSUMED_STEP);
    assert(!_test_consume(id, CONSUMED_STEP));
    _test_window_wait(TX_WINDOW + CONSUMED_STEP);
    assert(!_test_consume(id, TX_WINDOW));
    _test_window_wait(2 * TX_WINDOW);
    assert(!_test_consume(id, CONSUMED_STEP));
    assert(!_test_consume(id, 2 * TX_WINDOW));
    _test_wait_sent(OPEN_SIZE + 2 * TX_WINDOW + 1);
    _test_finish();
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_OK);
}

static void test_no_grant_timeout(void)
{
    /* One byte of room cannot accommodate the first SDU of the trailer. */
    const uint8_t request[] = {1, 2, 3, 0xff, 0xff, 1, 0};
    _test_open();
    _test_feed(request, sizeof(request));
    _test_response(0);
    _test_window_wait(TX_WINDOW - 1);
    host_freertos_advance_ticks(pdMS_TO_TICKS(40000));
    assert(_test_consume(_test_stream_id(), TX_WINDOW) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    assert(!_test_consume(_test_stream_id() - 1, CONSUMED_STEP));
    host_freertos_advance_ticks(pdMS_TO_TICKS(20000));
    _test_feed(NULL, 0);
    _test_wait(&s_disconnecting);
    assert(s_sent == OPEN_SIZE + TX_WINDOW - 1);
    _test_finish();
}

static void test_deadlines(void)
{
    _test_open();
    host_freertos_advance_ticks(pdMS_TO_TICKS(15000));
    _test_feed(s_vectors.diagnostics, 1);
    host_freertos_advance_ticks(pdMS_TO_TICKS(5000));
    _test_feed(s_vectors.diagnostics + 1, 1);
    _test_wait(&s_disconnecting);
    assert(!s_sent);
    _test_finish();

    _test_open();
    _test_feed(s_vectors.diagnostics, 2);
    _test_wait(&s_stalled);
    host_freertos_advance_ticks(pdMS_TO_TICKS(20000));
    _test_response(0);
    _test_wait(&s_disconnecting);
    _test_finish();

    _test_open();
    _test_feed(s_vectors.diagnostics, 2);
    _test_response(0);
    host_freertos_advance_ticks(pdMS_TO_TICKS(40000));
    _test_feed(s_vectors.duplex, 1);
    host_freertos_advance_ticks(pdMS_TO_TICKS(30000));
    _test_feed(NULL, 0);
    assert(!s_disconnecting);
    host_freertos_advance_ticks(pdMS_TO_TICKS(30000));
    _test_feed(NULL, 0);
    _test_wait(&s_disconnecting);
    assert(s_sent == OPEN_SIZE);
    _test_finish();
}

static void test_generation_and_abort(void)
{
    const uint8_t request[] = {1, 2, 1, 1, 0, 0, 0, 42};
    _test_open();
    _test_feed(request, sizeof(request));
    _test_wait(&s_stalled);
    s_block_tx = true;
    _test_response(0);
    _test_wait(&s_tx_waiting);
    ++s_generation;
    assert(_test_consume(_test_stream_id(), CONSUMED_STEP) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    s_block_tx = false;
    _test_feed(s_vectors.diagnostics, 2);
    _test_wait(&s_disconnecting);
    _test_finish();
    assert(s_sent == OPEN_SIZE);

    _test_open();
    ble_stream_abort(s_generation);
    _test_wait(&s_disconnecting);
    assert(s_sent == 0);
    _test_finish();
}

int main(void)
{
    assert(fread(&s_vectors, 1, sizeof(s_vectors), stdin) == sizeof(s_vectors));
    ble_gatt_registry_init();
    assert(ble_stream_register() == ESP_OK);
    assert(ble_gatt_registry_seal() == ESP_OK);
    test_consumed_characteristic();
    test_binding();
    test_rejected_open();
    for (uint8_t mode = 1; mode <= 4; ++mode)
    {
        test_transfer(mode, 0, BLE_STREAM_MTU);
        test_transfer(mode, PAYLOAD_SIZE, BLE_STREAM_MTU);
    }
    test_transfer(4, MAX_TRANSFER, BLE_STREAM_MTU);
    test_transfer(2, BULK_SIZE, 245);
    test_transfer(2, BULK_SIZE, 492);
    test_transfer(2, BULK_SIZE, 498);
    test_credit_backpressure(1);
    test_credit_backpressure(BLE_STREAM_MTU);
    test_credit_shutdown();
    test_diagnostic_limits();
    test_retiring_session();
    test_immediate_next_channel();
    test_residual_credit_and_close();
    test_downstream_window();
    test_no_grant_timeout();
    test_deadlines();
    test_generation_and_abort();
    return 0;
}
