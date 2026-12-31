#include <assert.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include <openssl/sha.h>

#include "ble_stream.h"
#include "ble_link_session.h"
#include "ble_link_service.h"
#include "ble_runtime.h"
#include "device_link_network.h"
#include "ble_gatt_registry.h"
#include "ble_revoke_journal.h"
#include "ble_l2cap_priv.h"
#include "ble_l2cap_sig_priv.h"
#include "services/gatt/ble_svc_gatt.h"
#include "esp_heap_caps.h"
#include "host_freertos.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"
#include "mt_log.h"
#include "nv_storage.h"

#define HANDLE 4U
#define PAYLOAD_SIZE 4103U
#define BULK_SIZE (1024U * 1024U)
#define MAX_TRANSFER (10U * BULK_SIZE)
#define OPEN_SIZE 20U
#define CONSUMED_STEP 65536U
#define TX_WINDOW 131072U
#define TEST_BLOCKS (2U * BLE_STREAM_CHANNELS)
#if CONFIG_BT_BLE_L2CAP_COC_ENABLED
    /* OPEN already spent one credit on the file channel and grants are full-window only. */
    #define TEST_DUAL_FILE_RX_SDUS (BLE_STREAM_RX_SLOTS - 1U)
#else
    #define TEST_DUAL_FILE_RX_SDUS BLE_STREAM_RX_SLOTS
#endif

static struct
{
    uint8_t info[5];
    uint8_t files[2];
    uint8_t diagnostics[2];
    uint8_t accepted[OPEN_SIZE];
    uint8_t unsupported[OPEN_SIZE];
    uint8_t consumed[10];
    uint8_t duplex[5];
    uint8_t network[2];
    uint8_t snapshot[27];
    uint8_t state[22];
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
static struct
{
    struct ble_l2cap_chan channel;
    uint8_t output[OPEN_SIZE + TX_WINDOW + 2];
    atomic_size_t sent;
    atomic_bool stalled;
    atomic_bool disconnecting;
    atomic_uint grants;
} s_second;
static struct os_mempool *s_pool;
static struct os_mbuf s_buffers[TEST_BLOCKS];
static ble_l2cap_event_fn *s_callback;
static ble_npl_event_fn *s_pump;
static unsigned s_changed;
static bool s_old_cccd;
static bool s_new_cccd;
static bool s_fail_copy;
static atomic_uint s_notifications;
static uint8_t s_value[27];
static struct os_mbuf s_notify_buf;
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
#if BLE_STREAM_CHANNELS > 1
    /* The host test can grant just one shared MSYS submission at a time. */
    static bool s_contended;
    static bool s_permit;
    static unsigned s_waiting_mask;
    static unsigned s_last_sender;
#endif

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

static atomic_uint s_external_stacks;
static atomic_bool s_fail_worker;
static atomic_bool s_fail_io;

BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*entry)(void *), const char *name,
        uint32_t depth, void *arg, UBaseType_t priority, TaskHandle_t *task,
        BaseType_t core, UBaseType_t caps)
{
    assert(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    bool session = !strcmp(name, "stream_session");
    bool io = !strcmp(name, "stream_io");
    assert(session || io || (!strcmp(name, "dln_control") && depth >= 4096U));
    assert(!io || depth == 3072U);
    if (session && atomic_exchange(&s_fail_worker, false))
    {
        return pdFAIL;
    }
    if (io && atomic_exchange(&s_fail_io, false))
    {
        return pdFAIL;
    }
    ++s_external_stacks;
    return xTaskCreatePinnedToCore(entry, name, depth, arg, priority, task, core);
}

void vTaskDeleteWithCaps(TaskHandle_t task)
{
    assert(!task && s_external_stacks);
    --s_external_stacks;
    vTaskDelete(task);
}

static void _test_join(void)
{
    for (unsigned i = 0; i < s_task_count; ++i)
    {
        assert(!pthread_join(s_tasks[i].thread, NULL));
    }
    s_task_count = 0;
    assert(!s_external_stacks);
}

static atomic_uint s_owner_wakes;
static atomic_uint s_mtu = 64;
static atomic_bool s_auth_pending;
static atomic_uint s_close_failures;
static atomic_uint s_close_attempts;
static atomic_uint s_network_flags;

uint16_t ble_att_mtu(uint16_t handle)
{
    assert(handle == HANDLE);
    return s_mtu;
}

static void _test_authenticated_session(void)
{
    ble_link_session_init(1U);
    assert(ble_link_session_set_authorization(true, 1U) == ESP_OK);
    assert(ble_link_session_handle_event(s_generation, BLE_LINK_SESSION_EVENT_ACL_CONNECTED) == ESP_OK);
    assert(ble_link_session_handle_event(s_generation, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED) == ESP_OK);
    assert(ble_link_session_handle_event(s_generation, BLE_LINK_SESSION_EVENT_SC_BOND_VERIFIED) == ESP_OK);
    assert(ble_link_session_set_identity_known(s_generation, true) == ESP_OK);
}

static void _test_activity(uint8_t expected)
{
    const TickType_t start = xTaskGetTickCount();
    while (ble_link_session_get_status(s_generation).activity_flags != expected)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(1000));
        vTaskDelay(1);
    }
}

void ble_link_service_wake_owner(void)
{
    ++s_owner_wakes;
}

uint32_t ble_stream_authorized_generation(uint16_t handle, bool verify_store)
{
    if (verify_store)
    {
        if (s_auth_pending)
        {
            return 0U;
        }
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

int ble_gatts_find_chr(int service, int chr, void *def, uint16_t *value)
{
    assert(service == 0x1801 && chr == 0x2a05 && !def);
    *value = 24;
    return 0;
}

int ble_store_read_cccd(const struct ble_store_key_cccd *key, struct ble_store_value_cccd *value)
{
    if (key->chr_val_handle == 24)
    {
        value->value_changed = s_new_cccd;
        return s_new_cccd ? 0 : BLE_HS_ENOENT;
    }
    assert(key->chr_val_handle == 21);
    value->peer_addr = 1;
    return s_old_cccd ? 0 : BLE_HS_ENOENT;
}

int ble_store_write_cccd(const struct ble_store_value_cccd *value)
{
    assert(value->peer_addr == 1 && value->chr_val_handle == 24 && value->value_changed);
    s_new_cccd = !s_fail_copy;
    return s_fail_copy ? BLE_HS_ENOMEM : 0;
}

int ble_store_delete_cccd(const struct ble_store_key_cccd *key)
{
    assert(s_new_cccd && key->peer_addr == 1 && key->chr_val_handle == 21);
    s_old_cccd = false;
    return 0;
}

struct os_mbuf *ble_hs_mbuf_from_flat(const void *data, uint16_t len)
{
    assert(len == sizeof(s_value));
    memcpy(s_value, data, len);
    return &s_notify_buf;
}

int ble_gatts_notify_custom(uint16_t handle, uint16_t attr, struct os_mbuf *om)
{
    assert(handle == HANDLE && attr == 19 && om == &s_notify_buf);
    ++s_notifications;
    return 0;
}

void ble_svc_gatt_changed(uint16_t start, uint16_t end)
{
    assert(start == 1 && end == UINT16_MAX);
    ++s_changed;
}

int os_mempool_init(struct os_mempool *pool, unsigned blocks, size_t size,
                    void *memory, const char *name)
{
    assert(!s_pool && blocks == TEST_BLOCKS && size >= BLE_STREAM_MTU && memory && name);
    s_pool = pool;
    pool->mp_num_free = blocks;
    return 0;
}

void os_mempool_unregister(struct os_mempool *pool)
{
    assert(s_pool == pool && pool->mp_num_free == TEST_BLOCKS);
    s_pool = NULL;
}

void os_mbuf_pool_init(struct os_mbuf_pool *mbufs, struct os_mempool *pool,
                       size_t size, unsigned blocks)
{
    assert(pool == s_pool && size >= BLE_STREAM_MTU && blocks == TEST_BLOCKS);
    mbufs->omp_pool = pool;
}

struct os_mbuf *os_mbuf_get_pkthdr(struct os_mbuf_pool *mbufs, unsigned length)
{
    assert(mbufs->omp_pool == s_pool && !length);
    for (unsigned i = 0; i < TEST_BLOCKS; ++i)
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
    assert((chan == &s_channel || chan == &s_second.channel) && !chan->coc_rx.sdus[0]);
    assert(chan->initial_credits == chan->coc_rx.credits);
    chan->coc_rx.sdus[0] = rx;
    return 0;
}

/* The window target exercises Bluedroid's refill policy in device_stream.c
 * using the same fake transport and golden vectors as the NimBLE tests. */
int ble_l2cap_sig_le_credits(uint16_t handle, uint16_t scid, uint16_t credits)
{
    struct ble_l2cap_chan *chan = scid == s_channel.scid ? &s_channel : &s_second.channel;
    assert(handle == HANDLE && scid == chan->scid && chan->coc_rx.sdus[0]);
    const unsigned balance = chan->coc_rx.credits;
#if CONFIG_BT_BLE_L2CAP_COC_ENABLED
    assert(balance == 0 && credits == BLE_STREAM_RX_SLOTS);
#else
    assert(balance <= BLE_STREAM_RX_SLOTS / 2U);
    assert(credits && credits + balance <= BLE_STREAM_RX_SLOTS);
#endif
    if (atomic_exchange(&s_fail_grant, false))
    {
        return BLE_HS_ENOMEM;
    }
    if (chan == &s_channel)
    {
        ++s_grants;
    }
    else
    {
        ++s_second.grants;
    }
    return 0;
}

int ble_l2cap_disconnect(struct ble_l2cap_chan *chan)
{
    if (chan == &s_second.channel)
    {
        s_second.disconnecting = true;
        return 0;
    }
    assert(chan == &s_channel);
    ++s_close_attempts;
    if (s_close_failures)
    {
        --s_close_failures;
        return BLE_HS_ENOMEM;
    }
    s_disconnecting = true;
    return 0;
}

int ble_l2cap_send(struct ble_l2cap_chan *chan, struct os_mbuf *tx)
{
    assert(tx->size + 2 <= chan->peer_coc_mps);
#if BLE_STREAM_CHANNELS > 1
    if (s_contended)
    {
        const unsigned sender = chan == &s_channel ? 1U : 2U;
        if (!s_permit)
        {
            s_waiting_mask |= sender;
            os_mbuf_free_chain(tx);
            return BLE_HS_ENOMEM;
        }
        s_permit = false;
        s_waiting_mask = 0;
        s_last_sender = sender;
    }
#endif
    if (chan == &s_second.channel)
    {
        const size_t before = s_second.sent;
        assert(!s_second.stalled && before + tx->size <= sizeof(s_second.output));
        memcpy(s_second.output + before, tx->bytes, tx->size);
        s_second.sent = before + tx->size;
        if (!before)
        {
            chan->coc_tx.sdus[0] = tx;
            s_second.stalled = true;
            return BLE_HS_ESTALLED;
        }
        os_mbuf_free_chain(tx);
        return 0;
    }
    assert(chan == &s_channel && !s_stalled);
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
    if (!(ble_stream_capabilities() & BLE_STREAM_CONCURRENT_FILES_NETWORK))
    {
        struct ble_l2cap_chan second = s_channel;
        assert(_test_accept(&second, HANDLE) == BLE_HS_ENOMEM);
    }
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

static unsigned _test_channel_credits(struct ble_l2cap_chan *chan)
{
    assert(!pthread_mutex_lock(&s_host));
    unsigned credits = chan->coc_rx.credits;
    assert(!pthread_mutex_unlock(&s_host));
    return credits;
}

static void _test_feed_to(struct ble_l2cap_chan *chan, const uint8_t *bytes, size_t size)
{
    const TickType_t start = xTaskGetTickCount();
    while (!_test_channel_credits(chan))
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(1000));
        vTaskDelay(1);
    }
    /* One credit per frame, with IDF continuation for an incomplete SDU. */
    assert(!pthread_mutex_lock(&s_host));
    struct os_mbuf *rx = chan->coc_rx.sdus[0];
    assert(rx);
    chan->coc_rx.sdus[0] = NULL;
    rx->bytes = bytes;
    rx->size = size;
    unsigned *credits = &chan->coc_rx.credits;
#if CONFIG_BT_BLE_L2CAP_COC_ENABLED
    /* Bluedroid charges one credit per SDU and recycles continuation frames. */
    assert(*credits);
    *credits -= 1U;
#else
    const unsigned frames = (size + 2U + BLE_STREAM_RX_MPS - 1U) / BLE_STREAM_RX_MPS;
    *credits = frames < *credits ? *credits - frames : 0;
#endif
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_DATA_RECEIVED,
        .receive = {.chan = chan, .sdu_rx = rx}
    };
    assert(!s_callback(&event, NULL));
    assert(chan->coc_rx.sdus[0]);
    assert(!pthread_mutex_unlock(&s_host));
}

static unsigned _test_credits(void)
{
    return _test_channel_credits(&s_channel);
}

static void _test_feed(const uint8_t *bytes, size_t size)
{
    _test_feed_to(&s_channel, bytes, size);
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

static void _test_unstall_channel(struct ble_l2cap_chan *chan)
{
    assert(!pthread_mutex_lock(&s_host));
    os_mbuf_free_chain(chan->coc_tx.sdus[0]);
    chan->coc_tx.sdus[0] = NULL;
    if (chan == &s_channel)
    {
        s_stalled = false;
        s_tx_waiting = false;
    }
    else
    {
        s_second.stalled = false;
    }
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_TX_UNSTALLED,
        .tx_unstalled = {.chan = chan}
    };
    assert(!s_callback(&event, NULL));
    assert(!pthread_mutex_unlock(&s_host));
}

static void _test_unstall(void)
{
    _test_unstall_channel(&s_channel);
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

static void _test_disconnect_channel(struct ble_l2cap_chan *chan)
{
    assert(!pthread_mutex_lock(&s_host));
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_DISCONNECTED,
        .disconnect = {.chan = chan}
    };
    assert(!s_callback(&event, NULL));
    os_mbuf_free_chain(chan->coc_rx.sdus[0]);
    if (chan->coc_tx.sdus[0])
    {
        os_mbuf_free_chain(chan->coc_tx.sdus[0]);
    }
    assert(!pthread_mutex_unlock(&s_host));
}

static void _test_disconnect(void)
{
    _test_disconnect_channel(&s_channel);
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
    assert(s_changed == 1 && nv_storage_fake_blob_len() == 17);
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
    assert(ble_revoke_journal_begin() == ESP_OK);
    nv_storage_fake_fail_next_write();
    assert(ble_stream_binding_clear() == ESP_FAIL);
    assert(ble_revoke_journal_pending(&pending) == ESP_OK && pending);
    assert(ble_stream_binding_clear() == ESP_OK);
    assert(ble_stream_binding_clear() == ESP_OK);
    assert(ble_revoke_journal_end() == ESP_OK);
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
    assert(nv_storage_fake_blob_len() == 16);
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
        ble_stream_set_open_delay(s_generation, 4000);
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
    /* Empty SDUs consume a credit but release their slot immediately. */
#if CONFIG_BT_BLE_L2CAP_COC_ENABLED
    const unsigned empty = BLE_STREAM_RX_SLOTS;
#else
    const unsigned empty = BLE_STREAM_RX_SLOTS / 2U;
#endif
    for (unsigned i = 0; i < empty; ++i)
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
    assert(service->characteristic_count == 3);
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

static void _test_info(uint8_t capabilities)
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
    uint8_t expected[sizeof(s_vectors.info)];
    memcpy(expected, s_vectors.info, sizeof(expected));
    expected[3] = capabilities;
    assert(length == sizeof(expected) && !memcmp(bytes, expected, sizeof(expected)));
}

static void test_retiring_session(void)
{
    const uint8_t *request = s_vectors.files;

    assert(device_stream_set_file_handler(_test_file, &s_channel) == ESP_OK);
    assert(ble_stream_capabilities() == (s_vectors.info[3] | BLE_STREAM_WALLPAPER));
    _test_open();
    _test_authenticated_session();
    _test_info(s_vectors.info[3] | BLE_STREAM_WALLPAPER);
    _test_feed(request, 2);
    _test_wait(&s_stalled);
    assert(!s_entered && !s_monitoring);
    assert(!ble_link_session_get_status(s_generation).activity_flags);
    s_block_tx = true;
    _test_response(0);
    _test_wait(&s_entered);
    _test_wait(&s_tx_waiting);
    _test_activity(BLE_RUNTIME_ACTIVITY_FILE);
    ble_stream_abort(s_generation - 1);
    assert(!s_interrupted);
    assert(ble_link_session_get_status(s_generation).activity_flags == BLE_RUNTIME_ACTIVITY_FILE);
    assert(ble_stream_stop() == ESP_OK);
    assert(!ble_link_session_get_status(s_generation).activity_flags);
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
#if CONFIG_BT_BLE_L2CAP_COC_ENABLED
    const unsigned residual = 0;
    assert(!_test_credits() && !s_grants && s_sent == OPEN_SIZE);
#else
    const unsigned residual = 1;
    const unsigned before = s_pumps;
    const TickType_t start = xTaskGetTickCount();
    while (!_test_credits() || s_pumps == before)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(500));
        vTaskDelay(1);
    }
    assert(_test_credits() == 1 && s_sent == OPEN_SIZE);
#endif
    s_retire = true;
    _test_wait(&s_disconnecting);
    assert(!_test_consume(_test_stream_id(), CONSUMED_STEP));
    assert(!pthread_mutex_lock(&s_host));
    s_channel.coc_tx.credits = 1;
    assert(!pthread_mutex_unlock(&s_host));
    if (residual)
    {
        _test_feed(s_id, 1);
    }
    _test_finish();
    assert(s_sent == OPEN_SIZE && s_grants == residual);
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

/* The host vTaskDelay fake caps each call at one millisecond. */
static void _test_wait_ms(uint32_t duration)
{
    const TickType_t start = xTaskGetTickCount();
    while (xTaskGetTickCount() - start < pdMS_TO_TICKS(duration))
    {
        vTaskDelay(1);
    }
}

static void test_open_delay(void)
{
    _test_open();
    ble_stream_set_open_delay(s_generation, 4000);
    _test_feed(s_vectors.diagnostics, 2);
    _test_wait_ms(40);
    const unsigned pumps = s_pumps;
    ble_stream_set_open_delay(s_generation + 1, 0);
    _test_wait_ms(80);
    assert(s_pumps == pumps && !s_tx_waiting && !s_sent);
    ble_stream_set_open_delay(s_generation, 0);
    _test_response(0);
    _test_finish();

    /* A peer can keep its original interval. */
    _test_open();
    ble_stream_set_open_delay(s_generation, 80);
    const TickType_t start = xTaskGetTickCount();
    _test_feed(s_vectors.diagnostics, 2);
    _test_response(0);
    assert(xTaskGetTickCount() - start >= pdMS_TO_TICKS(80));
    _test_finish();

    _test_open();
    ble_stream_set_open_delay(s_generation, 4000);
    _test_feed(s_vectors.diagnostics, 2);
    _test_finish();
    assert(!s_sent);
}

static void test_idle_and_retry_wakes(void)
{
    _test_open();
    _test_authenticated_session();
    /* Leave OPEN pending longer than the former one-second polling period. */
    _test_wait_ms(40U);
    const unsigned quiet = s_pumps;
    _test_wait_ms(1100U);
    assert(s_pumps == quiet);
    assert(!pthread_mutex_lock(&s_host));
    s_channel.coc_tx.credits = 0U;
    assert(!pthread_mutex_unlock(&s_host));
    _test_feed(s_vectors.diagnostics, 2);
    _test_wait_ms(250U);
    const unsigned attempts = s_pumps - quiet;
    assert(!s_sent && attempts >= 4U && attempts <= 23U);
    assert(!pthread_mutex_lock(&s_host));
    s_channel.coc_tx.credits = 1U;
    assert(!pthread_mutex_unlock(&s_host));
    _test_response(0);
    _test_activity(BLE_RUNTIME_ACTIVITY_DIAGNOSTICS);
    const unsigned before = s_close_attempts;
    s_close_failures = 4U;
    ble_stream_abort(s_generation);
    _test_wait(&s_disconnecting);
    assert(s_close_attempts == before + 5U);
    _test_activity(0U);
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

static atomic_uint s_ticket;
static atomic_uint s_request = 7;
static atomic_bool s_session;

static void _test_snapshot(uint32_t generation, device_stream_network_status_t *status)
{
    assert(generation == s_generation);
    status->flags = s_network_flags;
    status->request = s_request;
    status->route = 2;
}

static esp_err_t _test_control(uint32_t generation, const uint8_t *bytes, size_t size)
{
    assert(generation == s_generation && size == 22 && bytes[0] == 1);
    s_ticket = 1;
    return ESP_OK;
}

static uint32_t _test_ticket(uint32_t generation)
{
    return generation == s_generation ? s_ticket : 0;
}

static void _test_network_session(device_stream_t *stream, uint32_t generation, uint32_t ticket)
{
    assert(stream && generation == s_generation && ticket == 1);
    s_session = true;
}

static void _test_lost(uint32_t generation)
{
    if (!generation || generation == s_generation)
    {
        s_ticket = 0;
    }
}

static void _test_wake(void)
{
}

static void _test_notify_wait(unsigned count)
{
    const TickType_t start = xTaskGetTickCount();
    while (s_notifications < count)
    {
        assert(xTaskGetTickCount() - start < 2000);
        vTaskDelay(1);
    }
}

static void _test_subscribe(bool notify)
{
    /* Subscription changes and notification submission share the NimBLE host. */
    assert(!pthread_mutex_lock(&s_host));
    ble_stream_subscription(HANDLE, 19, s_generation, notify);
    assert(!pthread_mutex_unlock(&s_host));
}

static void test_network_control(void)
{
    static const device_stream_network_t provider =
    {
        .snapshot = _test_snapshot,
        .control = _test_control,
        .ticket = _test_ticket,
        .session = _test_network_session,
        .lost = _test_lost,
        .wake = _test_wake,
    };
    const ble_gatt_registry_characteristic_t *chr;
    assert(ble_gatt_registry_get_characteristic(2, &chr) == ESP_OK);
    assert(chr->uuid[12] == 0x23);
    assert(chr->properties == (BLE_GATT_REGISTRY_PROP_READ |
                               BLE_GATT_REGISTRY_PROP_WRITE | BLE_GATT_REGISTRY_PROP_NOTIFY));
    assert(chr->read_admission == BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND);
    assert(chr->write_admission == chr->read_admission && chr->tx_admission == chr->read_admission);
    assert(ble_gatt_registry_assign_handle(chr->uuid, 19) == ESP_OK);
    assert(device_stream_set_network(&provider) == ESP_OK);
    assert(ble_stream_capabilities() == 6);
    assert(device_stream_set_file_handler(_test_return_file, NULL) == ESP_OK);
#if CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM >= 2
    const uint8_t capabilities = 15 | BLE_STREAM_WALLPAPER;
#else
    const uint8_t capabilities = 7 | BLE_STREAM_WALLPAPER;
#endif
    assert(ble_stream_capabilities() == capabilities);
    _test_info(capabilities);
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_OK);
    assert(ble_stream_capabilities() == 6);
    assert(ble_stream_start() == ESP_OK);
    assert(device_stream_set_network(NULL) == ESP_ERR_INVALID_STATE);
    s_generation = 0x10203040;
    nv_storage_fake_reset();
    assert(nv_storage_set_blob("ble.stream.id", s_id, 16) == ESP_OK);
    unsigned before = s_changed;
    s_old_cccd = true;
    s_fail_copy = true;
    ble_stream_binding_commit(false);
    assert(s_old_cccd && !s_new_cccd && s_changed == before);
    s_fail_copy = false;
    ble_stream_binding_commit(false);
    assert(!s_old_cccd && s_new_cccd && s_changed == before + 1);
    ble_stream_binding_commit(false);
    assert(s_changed == before + 2);
    s_new_cccd = false;
    ble_stream_binding_commit(false);
    assert(s_changed == before + 2);
    uint8_t snapshot[27];
    uint16_t length = 0;
    ble_gatt_registry_access_context_t access =
    {
        .op = BLE_GATT_REGISTRY_OP_READ_CHR,
        .read_out = snapshot,
        .read_capacity = sizeof(snapshot),
        .read_len = &length,
    };
    assert(chr->access_cb(HANDLE + 1, 19, &access, NULL) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    assert(!chr->access_cb(HANDLE, 19, &access, NULL));
    assert(length == sizeof(snapshot) && !memcmp(snapshot, s_vectors.snapshot, length));
    access.op = BLE_GATT_REGISTRY_OP_WRITE_CHR;
    access.write_data = s_vectors.state;
    access.write_len = sizeof(s_vectors.state);
    assert(chr->access_cb(HANDLE, 19, &access, NULL) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    _test_authenticated_session();
    s_auth_pending = true;
    _test_subscribe(true);
    _test_wait_ms(40U);
    const unsigned quiet = s_pumps;
    _test_wait_ms(810U);
    assert(!s_notifications && s_pumps == quiet);
    s_mtu = 29;
    s_auth_pending = false;
    ble_stream_link_changed(s_generation);
    _test_wait_ms(40U);
    assert(!s_notifications && s_pumps > quiet);
    const unsigned mtu_wait = s_pumps;
    _test_wait_ms(810U);
    assert(!s_notifications && s_pumps == mtu_wait);
    s_mtu = 30;
    ble_stream_link_changed(s_generation - 1U);
    _test_wait_ms(10U);
    assert(!s_notifications);
    ble_stream_link_changed(s_generation);
    _test_notify_wait(1);
    s_mtu = 64;
    assert(!memcmp(s_value, snapshot, length));
    for (unsigned i = 0; i < 10; ++i)
    {
        device_stream_network_changed();
    }
    vTaskDelay(10);
    assert(s_notifications == 1);
    host_freertos_advance_ticks(750);
    device_stream_network_changed();
    _test_notify_wait(2);

    assert(!pthread_mutex_lock(&s_host));
    s_request = 0;
    assert(ble_stream_network_notify(HANDLE, s_generation) == UINT32_MAX);
    assert(ble_stream_network_notify(HANDLE, s_generation) == UINT32_MAX);
    assert(s_notifications == 3);
    s_request = 7;
    assert(!pthread_mutex_unlock(&s_host));
    device_stream_network_changed();
    _test_notify_wait(4);
    const unsigned owner_wakes = s_owner_wakes;
    s_network_flags = 3U;
    device_stream_network_changed();
    _test_notify_wait(5);
    _test_activity(BLE_RUNTIME_ACTIVITY_NETWORK | BLE_RUNTIME_ACTIVITY_PLAYBACK);
    s_network_flags = 1U;
    device_stream_network_changed();
    _test_notify_wait(6);
    _test_activity(BLE_RUNTIME_ACTIVITY_NETWORK);
    s_network_flags = 0U;
    device_stream_network_changed();
    _test_notify_wait(7);
    _test_activity(0U);
    assert(s_owner_wakes == owner_wakes + 3U);

    --access.write_len;
    assert(chr->access_cb(HANDLE, 19, &access, NULL) == BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN);
    ++access.write_len;
    s_vectors.state[5] ^= 1;
    assert(chr->access_cb(HANDLE, 19, &access, NULL) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    s_vectors.state[5] ^= 1;
    s_vectors.state[1] ^= 1;
    assert(chr->access_cb(HANDLE, 19, &access, NULL) == BLE_ATT_ERR_INSUFFICIENT_AUTHOR);
    s_vectors.state[1] ^= 1;

    _test_connect(39);
    assert(!chr->access_cb(HANDLE, 19, &access, NULL));
    _test_feed(s_vectors.network, 2);
    _test_response(3);
    _test_finish();

    for (unsigned i = 0; i < 2; ++i)
    {
        assert(ble_stream_start() == ESP_OK);
        s_generation = 0x10203040;
        ble_stream_binding_commit(false);
        _test_subscribe(true);
        assert(!chr->access_cb(HANDLE, 19, &access, NULL));
        _test_connect(39);
        if (!i)
        {
            _test_subscribe(false);
            assert(!s_ticket);
        }
        _test_feed(s_vectors.network, 2);
        _test_response(i ? 0 : 3);
        if (i)
        {
            _test_wait(&s_session);
        }
        _test_finish();
    }
    assert(device_stream_set_network(NULL) == ESP_OK);
}

static void _test_phone(bool available, bool metered)
{
    assert(available == metered);
    dln_set_route(available ? 2 : 0);
}

static void _test_start_network(void)
{
    const ble_gatt_registry_characteristic_t *chr;
    assert(ble_gatt_registry_get_characteristic(2, &chr) == ESP_OK);
    assert(!dln_start(_test_phone, NULL, NULL));
    assert(!ble_stream_start());
    s_generation = 0x10203040;
    _test_authenticated_session();
    ble_stream_binding_commit(false);
    _test_subscribe(true);
    ble_gatt_registry_access_context_t access =
    {
        .op = BLE_GATT_REGISTRY_OP_WRITE_CHR,
        .write_data = s_vectors.state,
        .write_len = sizeof(s_vectors.state),
    };
    assert(!chr->access_cb(HANDLE, 19, &access, NULL));
}

static void _test_stop_network(void)
{
    assert(ble_stream_stop() == ESP_OK);
    ble_stream_release();
    dln_stop();
    _test_join();
    assert(!s_monitoring);
    assert(device_stream_set_file_handler(NULL, NULL) == ESP_OK);
}

#if BLE_STREAM_CHANNELS > 1
static void test_dual_io_stack_failure(void)
{
    assert(!dln_start(_test_phone, NULL, NULL));
    assert(!ble_stream_start());
    s_generation = 0x10203040;
    ble_stream_binding_commit(false);
    s_fail_io = true;
    _test_subscribe(true);
    assert(!s_fail_io && s_external_stacks == 1);
    _test_subscribe(true);
    assert(s_external_stacks == 2);
    _test_stop_network();
}

static void _test_second_connect(void)
{
    s_second.channel = (struct ble_l2cap_chan)
    {
        .conn_handle = HANDLE, .scid = 65, .peer_coc_mps = 247,
        .coc_tx = {.mtu = BLE_STREAM_MTU, .credits = UINT16_MAX},
    };
    s_second.stalled = false;
    s_second.disconnecting = false;
    s_second.sent = 0;
    s_second.grants = 0;
    assert(!pthread_mutex_lock(&s_host));
    assert(_test_accept(&s_channel, HANDLE) == BLE_HS_ENOMEM);
    assert(_test_accept(&s_second.channel, HANDLE + 2) == BLE_HS_ENOMEM);
    assert(ble_stream_accept(&s_second.channel, HANDLE, s_generation - 1, 245, s_id)
           == ESP_ERR_INVALID_STATE);
    assert(!_test_accept(&s_second.channel, HANDLE));
    struct ble_l2cap_chan third = s_second.channel;
    assert(_test_accept(&third, HANDLE) == BLE_HS_ENOMEM);
    struct ble_l2cap_event event = {.type = BLE_L2CAP_EVENT_COC_CONNECTED,
        .connect = {.chan = &s_second.channel}
    };
    assert(!s_callback(&event, NULL));
    assert(!pthread_mutex_unlock(&s_host));
}

static uint16_t _test_second_open(uint8_t purpose)
{
    const uint8_t request[] = {1, purpose};
    _test_feed_to(&s_second.channel, request, sizeof(request));
    _test_wait(&s_second.stalled);
    assert(s_second.sent == OPEN_SIZE);
    assert(!memcmp(s_second.output, s_vectors.accepted, OPEN_SIZE - 2));
    const uint16_t id = s_second.output[18] | ((uint16_t)s_second.output[19] << 8);
    assert(id);
    return id;
}

static void test_dual_arbitration(void)
{
    const uint8_t conflicts[][2] =
    {
        {BLE_STREAM_FILE, BLE_STREAM_FILE},
        {BLE_STREAM_NETWORK, BLE_STREAM_NETWORK},
        {BLE_STREAM_DIAGNOSTICS, BLE_STREAM_FILE},
        {BLE_STREAM_NETWORK, BLE_STREAM_DIAGNOSTICS},
    };
    for (size_t i = 0; i < sizeof(conflicts) / sizeof(conflicts[0]); ++i)
    {
        assert(!device_stream_set_file_handler(_test_return_file, NULL));
        _test_start_network();
        _test_connect(247);
        _test_second_connect();
        /* The first channel starts earlier but the second completes OPEN first.
         * Hold both replies in NimBLE to exercise the full private mbuf pool. */
        _test_feed(s_vectors.files, 1);
        _test_second_open(conflicts[i][0]);
        _test_feed(&conflicts[i][1], 1);
        _test_wait(&s_stalled);
        /* The control task, the accepted session and the shared stream_io task each own a PSRAM stack. */
        assert(s_pool->mp_num_free == 0 && s_external_stacks == 3);
        _test_response(2);
        assert(!s_second.disconnecting && s_second.stalled);
        _test_disconnect_channel(&s_second.channel);
        _test_disconnect();
        _test_stop_network();
    }
}

static void test_dual_recovery(void)
{
    assert(!device_stream_set_file_handler(_test_return_file, NULL));
    _test_start_network();
    _test_connect(247);
    _test_second_connect();
    s_fail_worker = true;
    _test_feed(s_vectors.files, 2);
    _test_response(2);
    assert(s_external_stacks == 2); /* Only dln_control and stream_io survived the rejected OPEN. */
    const uint16_t file_id = _test_second_open(BLE_STREAM_FILE);
    _test_unstall_channel(&s_second.channel);
    _test_disconnect();
    _test_connect(39);
    _test_feed(s_vectors.files, 2);
    _test_response(2);
    _test_disconnect();

    /* A new handshake can time out without retiring its sibling. */
    _test_connect(39);
    _test_feed(s_vectors.network, 1);
    host_freertos_advance_ticks(pdMS_TO_TICKS(20000));
    _test_feed(s_vectors.network + 1, 1);
    _test_wait(&s_disconnecting);
    assert(!s_sent && !s_second.disconnecting);
    _test_disconnect();
    _test_connect(39);
    _test_feed(s_vectors.network, 2);
    _test_response(0);
    assert(_test_stream_id() != file_id);
    assert(_test_consume(file_id, CONSUMED_STEP) == BLE_ATT_ERR_VALUE_NOT_ALLOWED);
    ble_stream_abort(s_generation - 1);
    assert(!s_disconnecting && !s_second.disconnecting);
    ble_stream_abort(s_generation);
    _test_wait(&s_disconnecting);
    _test_wait(&s_second.disconnecting);
    _test_disconnect();
    _test_disconnect_channel(&s_second.channel);
    _test_stop_network();
}

static atomic_bool s_file_drained;

static void _test_dual_file(device_stream_t *stream, const uint8_t binding[16], void *ctx)
{
    assert(!ctx && !memcmp(binding, s_id, sizeof(s_id)));
    static const uint8_t block[CONSUMED_STEP] = {0x5a};
    for (unsigned i = 0; i < 2; ++i)
    {
        assert(!device_stream_write(stream, block, sizeof(block), BLE_STREAM_IDLE_MS));
    }
    assert(!device_stream_write(stream, block, 1, BLE_STREAM_IDLE_MS));
    assert(!device_stream_write(stream, block, 1, BLE_STREAM_IDLE_MS));
    uint8_t byte;
    size_t n;
    for (unsigned i = 0; i < TEST_DUAL_FILE_RX_SDUS; ++i)
    {
        assert(!device_stream_read(stream, &byte, 1, &n, 2000) && n == 1 && byte == i);
    }
    s_file_drained = true;
}

static void _test_second_wait(size_t target)
{
    const TickType_t start = xTaskGetTickCount();
    while (s_second.sent < target)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(3000));
        vTaskDelay(1);
    }
}

static void _test_contention_file(device_stream_t *stream, const uint8_t binding[16], void *ctx)
{
    static const uint8_t block[4096] = {0x55};
    assert(!ctx && !memcmp(binding, s_id, sizeof(s_id)));
    assert(!device_stream_write(stream, block, sizeof(block), 3000));
}

static void _test_connected(struct ble_l2cap_chan *channel, dln_connection_t *conn)
{
    const uint8_t connected[] = {2, 0, 1, 0, 4, 0, 0, 64, 0, 0};
    _test_feed_to(channel, connected, sizeof(connected));
    assert(!dln_connect_wait(conn, 1000));
}

static void test_dual_unsubscribe(void)
{
    assert(!device_stream_set_file_handler(_test_contention_file, NULL));
    _test_start_network();
    _test_connect(247);
    _test_feed(s_vectors.files, 2);
    _test_wait(&s_stalled);
    _test_second_connect();
    dln_connection_t *conn;
    assert(!dln_connect_begin("example.com", 443, true, &conn));
    const uint16_t network_id = _test_second_open(BLE_STREAM_NETWORK);
    assert(network_id != _test_stream_id());
    _test_unstall_channel(&s_second.channel);
    _test_second_wait(OPEN_SIZE + 23);
    _test_connected(&s_second.channel, conn);
    _test_activity(BLE_RUNTIME_ACTIVITY_NETWORK | BLE_RUNTIME_ACTIVITY_PLAYBACK);

    _test_subscribe(false);
    /* A stale provider snapshot must not resurrect either activity bit. */
    ble_stream_network_activity(s_generation, 3U);
    assert(ble_link_session_get_status(s_generation).activity_flags == 0U);
    _test_wait(&s_second.disconnecting);
    assert(dln_poll(conn, false, 0) == ESP_ERR_INVALID_STATE);
    dln_close(conn);
    _test_disconnect_channel(&s_second.channel);
    assert(!s_disconnecting && s_stalled);
    _test_response(0);
    _test_wait_sent(OPEN_SIZE + 4096);
    assert(s_output[OPEN_SIZE] == 0x55);
    _test_disconnect();
    _test_stop_network();
}

static dln_connection_t *_test_phone_connect(void)
{
    dln_connection_t *conn;
    assert(!dln_connect_begin("example.com", 443, true, &conn));
    _test_response(0);
    _test_wait_sent(OPEN_SIZE + 23);
    _test_connected(&s_channel, conn);
    return conn;
}

static void test_peer_closes_network_on_revoke(void)
{
    _test_start_network();
    _test_connect(247);
    _test_feed(s_vectors.network, 2);
    dln_connection_t *conn = _test_phone_connect();
    uint8_t state[sizeof(s_vectors.state)];
    memcpy(state, s_vectors.state, sizeof(state));
    state[21] = 0;
    assert(!ble_stream_network_control(HANDLE, s_generation, state, sizeof(state)));
    assert(dln_poll(conn, false, 0) == ESP_ERR_INVALID_STATE);
    dln_close(conn);
    const unsigned before = s_pumps;
    device_stream_network_changed();
    const TickType_t start = xTaskGetTickCount();
    while (s_pumps == before)
    {
        assert(xTaskGetTickCount() - start < pdMS_TO_TICKS(500));
        vTaskDelay(1);
    }
    assert(!s_disconnecting);
    _test_disconnect();
    _test_stop_network();
}

static void test_dual_credit_backpressure(void)
{
    assert(!device_stream_set_file_handler(_test_contention_file, NULL));
    _test_start_network();
    _test_connect(247);
    _test_second_connect();
    _test_feed(s_vectors.network, 2);
    _test_second_open(BLE_STREAM_FILE);
    dln_connection_t *conn = _test_phone_connect();
    assert(!pthread_mutex_lock(&s_host));
    s_second.channel.coc_tx.credits = 0U;
    assert(!pthread_mutex_unlock(&s_host));
    _test_unstall_channel(&s_second.channel);
    const uint8_t network = BLE_RUNTIME_ACTIVITY_NETWORK | BLE_RUNTIME_ACTIVITY_PLAYBACK;
    _test_activity(network | BLE_RUNTIME_ACTIVITY_FILE);

    /* A file stuck at the credit retry cap leaves the socket runnable. */
    _test_wait_ms(70U);
    static const uint8_t audio[1024] = {0x47};
    size_t sent;
    assert(!dln_write(conn, audio, sizeof(audio), &sent, 1000) && sent == sizeof(audio));
    _test_wait_sent(OPEN_SIZE + 23 + 6 + sent);
    assert(!memcmp(s_output + OPEN_SIZE + 23 + 6, audio, sent));
    assert(s_second.sent == OPEN_SIZE);

    assert(!pthread_mutex_lock(&s_host));
    s_second.channel.coc_tx.credits = UINT16_MAX;
    assert(!pthread_mutex_unlock(&s_host));
    _test_second_wait(OPEN_SIZE + 4096);
    assert(s_second.output[OPEN_SIZE] == 0x55);
    _test_activity(network);
    _test_disconnect_channel(&s_second.channel);
    _test_disconnect();
    dln_close(conn);
    _test_stop_network();
}

static void test_dual_contention(void)
{
    assert(!device_stream_set_file_handler(_test_contention_file, NULL));
    _test_start_network();
    _test_connect(247);
    _test_second_connect();
    _test_feed(s_vectors.network, 2);
    _test_second_open(BLE_STREAM_FILE);
    dln_connection_t *conn = _test_phone_connect();
    assert(!pthread_mutex_lock(&s_host));
    s_contended = true;
    assert(!pthread_mutex_unlock(&s_host));
    _test_unstall_channel(&s_second.channel);
    static const uint8_t audio[4096] = {0x47};
    size_t sent;
    assert(!dln_write(conn, audio, sizeof(audio), &sent, 1000) && sent == sizeof(audio));

    const TickType_t start = xTaskGetTickCount();
    unsigned last = 0;
    unsigned submitted = 0;
    while (submitted < 8)
    {
        assert(xTaskGetTickCount() - start < 2000);
        assert(!pthread_mutex_lock(&s_host));
        if (s_waiting_mask == 3 && !s_permit)
        {
            if (s_last_sender)
            {
                assert(last != s_last_sender);
                last = s_last_sender;
                ++submitted;
            }
            s_permit = submitted < 8;
        }
        assert(!pthread_mutex_unlock(&s_host));
        vTaskDelay(1);
    }
    assert(s_second.sent == OPEN_SIZE + 4 * 245);
    assert(s_sent == OPEN_SIZE + 23 + 4 * 245);
    /* The network slot goes away while the file still has queued SDUs. */
    _test_disconnect();
    assert(dln_poll(conn, false, 1000) == ESP_ERR_INVALID_STATE);
    dln_close(conn);
    assert(!pthread_mutex_lock(&s_host));
    s_contended = false;
    assert(!pthread_mutex_unlock(&s_host));
    _test_second_wait(OPEN_SIZE + 4096);
    assert(s_second.output[OPEN_SIZE] == 0x55);
    _test_disconnect_channel(&s_second.channel);
    _test_stop_network();
}

static void _test_fill_phone_window(dln_connection_t *conn)
{
    static const uint8_t data[4096] = {0x71};
    size_t total = 23; /* CONNECT */
    size_t consumed = 0;
    while (total < TX_WINDOW)
    {
        const size_t remaining = TX_WINDOW - total - 6;
        const size_t length = remaining < sizeof(data) ? remaining : sizeof(data);
        size_t sent;
        assert(!dln_write(conn, data, length, &sent, 1000) && sent == length);
        _test_wait_sent(OPEN_SIZE + total + 6 + length);
        const uint8_t *frame = s_output + OPEN_SIZE + total;
        assert(frame[0] == 3 && frame[2] == 1 && frame[6] == data[0]);
        total += length + 6;
        consumed += length;
        if (length == sizeof(data))
        {
            uint8_t update[14] = {4, 0, 1, 0, 8, 0};
            for (unsigned j = 0; j < 4; ++j)
            {
                update[6 + j] = (uint8_t)(consumed >> (8U * j));
            }
            _test_feed(update, sizeof(update));
        }
    }
    size_t sent;
    assert(!dln_write(conn, data, 1, &sent, 1000) && sent == 1);
    _test_window_wait(TX_WINDOW);
}

static void test_dual_windows(void)
{
    assert(!device_stream_set_file_handler(_test_dual_file, NULL));
    _test_start_network();
    _test_connect(247);
    _test_second_connect();
    _test_feed(s_vectors.network, 2);
    const uint16_t file_id = _test_second_open(BLE_STREAM_FILE);
    _test_wait(&s_stalled);
    const uint16_t network_id = _test_stream_id();
    assert(network_id != file_id && s_external_stacks == 4);
    _test_unstall_channel(&s_second.channel);
    _test_second_wait(OPEN_SIZE + TX_WINDOW);
    assert(s_stalled && s_sent == OPEN_SIZE);
    /* The file reader is blocked behind its window. Exhaust all of its RX
     * credits, then make progress in both network directions. */
    for (uint8_t i = 0; i < TEST_DUAL_FILE_RX_SDUS; ++i)
    {
        _test_feed_to(&s_second.channel, &i, 1);
    }
    assert(!_test_channel_credits(&s_second.channel));
    const unsigned grants_before = s_second.grants;
    dln_connection_t *conn = _test_phone_connect();
    _test_fill_phone_window(conn);
    assert(s_grants && s_second.grants == grants_before);
    assert(ble_stream_consumed(HANDLE, s_generation + 1, network_id, CONSUMED_STEP)
           == ESP_ERR_INVALID_STATE);
    assert(!_test_consume(file_id, CONSUMED_STEP));
    _test_second_wait(OPEN_SIZE + TX_WINDOW + 2);
    _test_wait(&s_file_drained);
    const TickType_t start = xTaskGetTickCount();
    while (s_second.grants == grants_before)
    {
        assert(xTaskGetTickCount() - start < 1000);
        vTaskDelay(1);
    }
    assert(s_sent == OPEN_SIZE + TX_WINDOW);
    assert(!memcmp(s_second.output + OPEN_SIZE, s_second.output + OPEN_SIZE + CONSUMED_STEP,
                   CONSUMED_STEP));
    _test_disconnect_channel(&s_second.channel);
    assert(!_test_consume(file_id, TX_WINDOW));
    assert(s_sent == OPEN_SIZE + TX_WINDOW);
    assert(!_test_consume(network_id, CONSUMED_STEP));
    _test_wait_sent(OPEN_SIZE + TX_WINDOW + 7);
    const uint8_t reply[] = {3, 0, 1, 0, 1, 0, 42};
    _test_feed(reply, sizeof(reply));
    uint8_t byte;
    size_t received;
    assert(!dln_read(conn, &byte, 1, &received, 1000) && received == 1 && byte == 42);
    dln_cancel(conn);
    dln_close(conn);
    _test_disconnect();
    _test_stop_network();
}
#endif

/* Drive the provider through the actual GATT and CoC entry points. */
static void test_network_stream(void)
{
    assert(!device_stream_set_file_handler(_test_return_file, NULL));
    _test_start_network();
    dln_connection_t *first;
    dln_connection_t *second;
    assert(!dln_connect_begin("example.com", 443, true, &first));
    assert(!dln_connect_begin("example.com", 443, false, &second));
    _test_connect(23);
    _test_feed(s_vectors.network, 2);
    _test_response(0);
    _test_wait_sent(OPEN_SIZE + 46);
    assert(s_output[OPEN_SIZE] == 1 && s_output[OPEN_SIZE + 2] == 1);
    assert(s_output[OPEN_SIZE + 23] == 1 && s_output[OPEN_SIZE + 25] == 2);
    const uint8_t reply[] =
    {
        2, 0, 2, 0, 4, 0, 0, 64, 0, 0,
        3, 0, 2, 0, 3, 0, 'a', 'b', 'c',
    };
    _test_feed(reply, 3);
    _test_feed(reply + 3, sizeof(reply) - 3);
    assert(!dln_connect_wait(second, 1000));
    assert(dln_connect_wait(first, 0) == ESP_ERR_TIMEOUT);
    /* The playback socket is still connecting. Only the second is active. */
    _test_activity(BLE_RUNTIME_ACTIVITY_NETWORK);
    uint8_t data[64];
    size_t n;
    assert(!dln_read(second, data, sizeof(data), &n, 1000));
    assert(n == 3 && !memcmp(data, "abc", 3));
    memset(data, 0xa5, sizeof(data));
    assert(!dln_write(second, data, sizeof(data), &n, 0) && n == sizeof(data));
    _test_wait_sent(OPEN_SIZE + 46 + 6 + n);
    assert(!memcmp(s_output + OPEN_SIZE + 46 + 6, data, n));
    ble_stream_abort(s_generation - 1);
    assert(!dln_poll(second, true, 0));
    ble_stream_abort(s_generation);
    assert(!ble_link_session_get_status(s_generation).activity_flags);
    assert(dln_connect_wait(first, 0) == ESP_ERR_INVALID_STATE);
    assert(dln_poll(second, true, 0) == ESP_ERR_INVALID_STATE);
    dln_close(first);
    dln_close(second);
    _test_disconnect();
    _test_stop_network();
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
    test_open_delay();
    test_idle_and_retry_wakes();
    test_deadlines();
    test_generation_and_abort();
    test_network_control();
    test_network_stream();
#if BLE_STREAM_CHANNELS > 1
    test_dual_io_stack_failure();
    test_dual_arbitration();
    test_dual_recovery();
    test_dual_unsubscribe();
    test_peer_closes_network_on_revoke();
    test_dual_credit_backpressure();
    test_dual_contention();
    test_dual_windows();
#endif
    return 0;
}
