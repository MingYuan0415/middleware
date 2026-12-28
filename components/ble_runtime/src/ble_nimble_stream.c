#define DBG_TAG "ble_stream"
#include "mt_log.h"

#include "ble_stream.h"
#include "ble_gatt_registry.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "services/gatt/ble_svc_gatt.h"
#include "ble_l2cap_priv.h"
#include "ble_l2cap_sig_priv.h"

#define STREAM_PSM 0xefU
#define STREAM_BLOCK_SIZE (BLE_STREAM_MTU + sizeof(struct os_mbuf) + sizeof(struct os_mbuf_pkthdr))
/* One armed RX and at most one NimBLE-owned stalled TX per channel. */
#define STREAM_BLOCKS (2U * BLE_STREAM_CHANNELS)

static const uint8_t s_service_uuid[16] =
{
    0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
    0x44, 0x4f, 0xf6, 0x65, 0x20, 0x8c, 0x2a, 0x8f,
};
static const uint8_t s_info_uuid[16] =
{
    0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
    0x44, 0x4f, 0xf6, 0x65, 0x21, 0x8c, 0x2a, 0x8f,
};
static const uint8_t s_consumed_uuid[16] =
{
    0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
    0x44, 0x4f, 0xf6, 0x65, 0x22, 0x8c, 0x2a, 0x8f,
};

static struct ble_npl_event s_event;
static struct os_mempool s_pool;
static struct os_mbuf_pool s_mbufs;
static os_membuf_t s_memory[OS_MEMPOOL_SIZE(STREAM_BLOCKS, STREAM_BLOCK_SIZE)];
static bool s_initialized;
static bool s_binding_valid;
static uint8_t s_binding[16];

static const uint8_t s_network_uuid[16] =
{
    0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
    0x44, 0x4f, 0xf6, 0x65, 0x23, 0x8c, 0x2a, 0x8f,
};

#define NETWORK_VALUE_SIZE 27U
#define NETWORK_RETRY_MS 750U

/* Subscription events, access and notify all run on the host. */
static bool s_notified;
static uint8_t s_last_value[NETWORK_VALUE_SIZE];
static TickType_t s_last_notify;

static void _stream_network_value(uint32_t generation, uint8_t *out)
{
    device_stream_network_status_t status = {0};
    ble_stream_network_provider()->snapshot(generation, &status);
    ble_stream_network_activity(generation, status.flags);
    out[0] = 1;
    memcpy(out + 1, s_binding, 16);
    for (unsigned i = 0; i < 4; ++i)
    {
        out[17 + i] = (uint8_t)(generation >> (8 * i));
        out[21 + i] = (uint8_t)(status.request >> (8 * i));
    }
    out[25] = status.route;
    out[26] = status.flags;
}

static int _stream_network_control(uint16_t handle, uint16_t attr,
                                   ble_gatt_registry_access_context_t *access, void *arg)
{
    (void)attr;
    (void)arg;
    const device_stream_network_t *provider = ble_stream_network_provider();
    const uint32_t generation = ble_stream_authorized_generation(handle, true);
    if (!provider || !generation || !s_binding_valid)
    {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    if (access->op == BLE_GATT_REGISTRY_OP_READ_CHR)
    {
        if (access->read_capacity < NETWORK_VALUE_SIZE)
        {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        _stream_network_value(generation, access->read_out);
        *access->read_len = NETWORK_VALUE_SIZE;
        return 0;
    }
    if (access->op != BLE_GATT_REGISTRY_OP_WRITE_CHR)
    {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
    const uint8_t *bytes = access->write_data;
    if (!bytes || access->write_len < 5 || (bytes[0] == 1 && access->write_len != 22))
    {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    uint32_t claimed = 0;
    for (unsigned i = 0; i < 4; ++i)
    {
        claimed |= (uint32_t)bytes[1 + i] << (8 * i);
    }
    if (claimed != generation ||
            (bytes[0] == 1 && memcmp(bytes + 5, s_binding, 16)))
    {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    switch (ble_stream_network_control(handle, generation, bytes, access->write_len))
    {
    case ESP_OK:
        return 0;
    case ESP_ERR_INVALID_STATE:
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    case ESP_ERR_NO_MEM:
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    case ESP_ERR_INVALID_SIZE:
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    default:
        return BLE_ATT_ERR_VALUE_NOT_ALLOWED;
    }
}

void ble_stream_subscription(uint16_t handle, uint16_t attr, uint32_t generation, bool notify)
{
    uint16_t value;
    if (ble_gatt_registry_get_assigned_handle(s_network_uuid, &value) == ESP_OK && value == attr)
    {
        s_notified = false;
        ble_stream_network_subscribe(handle, generation, notify);
    }
}

uint32_t ble_stream_network_notify(uint16_t handle, uint32_t generation)
{
    uint16_t attr;
    if (!s_binding_valid || ble_stream_authorized_generation(handle, true) != generation ||
            !ble_stream_network_subscribed(handle, generation) ||
            ble_gatt_registry_get_assigned_handle(s_network_uuid, &attr) != ESP_OK)
    {
        /* A restored CCCD can precede encryption and session admission. */
        ble_stream_network_provider()->lost(generation);
        ble_stream_network_activity(generation, 0U);
        return UINT32_MAX;
    }
    uint8_t value[NETWORK_VALUE_SIZE];
    _stream_network_value(generation, value);
    const bool pending = value[21] || value[22] || value[23] || value[24];
    if (s_notified && !memcmp(value, s_last_value, sizeof(value)))
    {
        const TickType_t elapsed = xTaskGetTickCount() - s_last_notify;
        if (!pending)
        {
            return UINT32_MAX;
        }
        if (elapsed < pdMS_TO_TICKS(NETWORK_RETRY_MS))
        {
            return NETWORK_RETRY_MS - elapsed * portTICK_PERIOD_MS;
        }
    }
    if (ble_att_mtu(handle) < sizeof(value) + 3U)
    {
        return UINT32_MAX;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(value, sizeof(value));
    if (!om || ble_gatts_notify_custom(handle, attr, om))
    {
        return 100U;
    }
    memcpy(s_last_value, value, sizeof(value));
    s_notified = true;
    s_last_notify = xTaskGetTickCount();
    return pending ? NETWORK_RETRY_MS : UINT32_MAX;
}

static int _stream_info(uint16_t handle, uint16_t attr,
                        ble_gatt_registry_access_context_t *access, void *arg)
{
    (void)attr;
    (void)arg;
    if (access->op != BLE_GATT_REGISTRY_OP_READ_CHR)
    {
        return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
    }
    if (!ble_stream_authorized_generation(handle, true))
    {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    const uint8_t info[] = {1, STREAM_PSM, 0, ble_stream_capabilities(), 0};

    if (access->read_capacity < sizeof(info))
    {
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    memcpy(access->read_out, info, sizeof(info));
    *access->read_len = sizeof(info);
    return 0;
}

static int _stream_consumed(uint16_t handle, uint16_t attr,
                            ble_gatt_registry_access_context_t *access, void *arg)
{
    (void)attr;
    (void)arg;
    if (access->op != BLE_GATT_REGISTRY_OP_WRITE_CHR)
    {
        return BLE_ATT_ERR_READ_NOT_PERMITTED;
    }
    const uint32_t generation = ble_stream_authorized_generation(handle, true);
    if (!generation)
    {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    const uint8_t *bytes = access->write_data;
    if (!bytes || access->write_len != 10U)
    {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    const uint16_t stream_id = bytes[0] | ((uint16_t)bytes[1] << 8);
    uint64_t consumed = 0;
    for (unsigned i = 0; i < sizeof(consumed); ++i)
    {
        consumed |= (uint64_t)bytes[2 + i] << (8U * i);
    }
    const esp_err_t result = ble_stream_consumed(handle, generation, stream_id, consumed);
    if (result == ESP_ERR_INVALID_STATE)
    {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHOR;
    }
    return result == ESP_OK ? 0 : BLE_ATT_ERR_VALUE_NOT_ALLOWED;
}

esp_err_t ble_stream_register(void)
{
    static const ble_gatt_registry_characteristic_t characteristics[] =
    {
        {
            .uuid = s_info_uuid,
            .properties = BLE_GATT_REGISTRY_PROP_READ,
            .read_admission = BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND,
            .access_cb = _stream_info,
        },
        {
            .uuid = s_consumed_uuid,
            .properties = BLE_GATT_REGISTRY_PROP_WRITE,
            .write_admission = BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND,
            .access_cb = _stream_consumed,
        },
        {
            .uuid = s_network_uuid,
            .properties = BLE_GATT_REGISTRY_PROP_READ | BLE_GATT_REGISTRY_PROP_WRITE |
            BLE_GATT_REGISTRY_PROP_NOTIFY,
            .read_admission = BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND,
            .write_admission = BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND,
            .tx_admission = BLE_GATT_REGISTRY_ADMISSION_ENCRYPTED_SC_BOND,
            .access_cb = _stream_network_control,
        },
    };
    static const ble_gatt_registry_service_t service =
    {
        .uuid = s_service_uuid,
        .characteristics = characteristics,
        .characteristic_count = sizeof(characteristics) / sizeof(characteristics[0]),
    };

    return ble_gatt_registry_register(&service);
}

/* The last service is Generic Attribute. Appending declaration, value and
 * CCCD to Stream moved its Service Changed value by three handles. Copy the
 * one bonded subscription before deleting the old key, including on retry. */
static bool _stream_migrate_changed(uint16_t handle)
{
    struct ble_store_key_cccd key = {.peer_addr = *BLE_ADDR_ANY, .chr_val_handle = handle - 3};
    struct ble_store_value_cccd value;
    const int result = ble_store_read_cccd(&key, &value);
    if (result == BLE_HS_ENOENT)
    {
        return true;
    }
    if (result)
    {
        return false;
    }
    key.peer_addr = value.peer_addr;
    value.chr_val_handle = handle;
    value.value_changed = 1;
    return !ble_store_write_cccd(&value) && !ble_store_delete_cccd(&key);
}

void ble_stream_binding_commit(bool fresh)
{
    bool created;
    const esp_err_t result = ble_stream_binding_load(fresh, s_binding, &created);

    s_binding_valid = result == ESP_OK;
    if (!s_binding_valid)
    {
        LOG_W("stream binding unavailable result=%d", result);
        return;
    }
    if (!fresh)
    {
        uint16_t handle;
        if (ble_gatts_find_chr(BLE_UUID16_DECLARE(BLE_GATT_SVC_UUID16),
                               BLE_UUID16_DECLARE(BLE_SVC_GATT_CHR_SERVICE_CHANGED_UUID16),
                               NULL, &handle) || handle <= 3)
        {
            LOG_W("Service Changed handle unavailable");
            return;
        }
        if (!created && ble_stream_database_current())
        {
            /* NimBLE persists the pending bit but keeps the range in RAM.
             * Restore it after reboot until the peer confirms the indication. */
            const struct ble_store_key_cccd key = {.peer_addr = *BLE_ADDR_ANY, .chr_val_handle = handle};
            struct ble_store_value_cccd value;
            if (!ble_store_read_cccd(&key, &value) && value.value_changed)
            {
                ble_svc_gatt_changed(1, UINT16_MAX);
            }
            return;
        }
        if (!created && !_stream_migrate_changed(handle))
        {
            LOG_W("stream subscription migration pending");
            return;
        }
        ble_svc_gatt_changed(1, UINT16_MAX);
    }
    if (ble_stream_database_mark() != ESP_OK)
    {
        LOG_W("stream database revision pending");
    }
}

bool ble_stream_arm(void *channel)
{
    struct ble_l2cap_chan *chan = channel;
    struct os_mbuf *rx = os_mbuf_get_pkthdr(&s_mbufs, 0);
    if (!rx)
    {
        return false;
    }

    /* Match the current balance so recv_ready only installs the mbuf.
     * Leave IDF's one-credit continuation for incomplete SDUs enabled. */
    chan->initial_credits = chan->coc_rx.credits;
    const int rc = ble_l2cap_recv_ready(chan, rx);

    /* ENOENT is returned after installing rx. Channel cleanup owns it. */
    if (rc == BLE_HS_EBUSY || rc == BLE_HS_EINVAL)
    {
        os_mbuf_free_chain(rx);
    }
    return rc == 0;
}

unsigned ble_stream_rx_credits(void *channel)
{
    struct ble_l2cap_chan *chan = channel;
    return chan->coc_rx.credits;
}

esp_err_t ble_stream_grant(void *channel, unsigned credits)
{
    struct ble_l2cap_chan *chan = channel;
    /* recv_ready ignores signalling errors. Only count a batch once the
     * host accepts it, so MSYS pressure cannot strand a peer at zero. */
    const int rc = ble_l2cap_sig_le_credits(chan->conn_handle, chan->scid, credits);
    if (rc)
    {
        return rc == BLE_HS_ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL;
    }
    chan->coc_rx.credits += credits;
    return ESP_OK;
}

ble_stream_send_result_t ble_stream_send(void *channel, const uint8_t *bytes, size_t size)
{
    struct ble_l2cap_chan *chan = channel;

    /* A single-frame SDU submitted at zero credits stays inside NimBLE and
     * can resume on a late credit after the session has been closed. */
    if (!chan->coc_tx.credits)
    {
        return BLE_STREAM_NO_CREDITS;
    }

    /* Leave the small MSYS pool available to ATT and L2CAP signalling even
     * when the controller backs up its HCI ACL queue. */
    struct os_mbuf *probe = os_msys_get(0, 0);
    if (!probe)
    {
        return BLE_STREAM_NO_MEMORY;
    }
    const bool congested = probe->om_omp->omp_pool->mp_num_free < 4;
    os_mbuf_free_chain(probe);
    if (congested)
    {
        return BLE_STREAM_NO_MEMORY;
    }
    struct os_mbuf *tx = os_mbuf_get_pkthdr(&s_mbufs, 0);
    if (!tx)
    {
        return BLE_STREAM_NO_MEMORY;
    }
    if (os_mbuf_append(tx, bytes, size) != 0)
    {
        os_mbuf_free_chain(tx);
        return BLE_STREAM_FAILED;
    }

    /* ble_l2cap_coc_send rejects busy / oversize before ownership transfer.
     * continue_tx retains ESTALLED and consumes the mbuf on all other exits.
     * Each submission fits a single peer MPS, so ENOMEM has no sent prefix. */
    const int rc = ble_l2cap_send(chan, tx);
    if (rc == BLE_HS_EBUSY && chan->coc_tx.sdus[0])
    {
        os_mbuf_free_chain(tx);
        return BLE_STREAM_BUSY;
    }
    if (rc == BLE_HS_EBADDATA && size > chan->coc_tx.mtu)
    {
        os_mbuf_free_chain(tx);
        return BLE_STREAM_FAILED;
    }
    if (rc == BLE_HS_ESTALLED)
    {
        return BLE_STREAM_STALLED;
    }
    if (rc == BLE_HS_ENOMEM)
    {
        return BLE_STREAM_NO_MEMORY;
    }
    return rc == 0 ? BLE_STREAM_SENT : BLE_STREAM_FAILED;
}

bool ble_stream_disconnect(void *channel)
{
    return ble_l2cap_disconnect(channel) == 0;
}

static int _stream_accept(struct ble_l2cap_event *event)
{
    const uint16_t handle = event->accept.conn_handle;
    const uint32_t generation = ble_stream_authorized_generation(handle, true);
    struct ble_l2cap_chan *chan = event->accept.chan;
    struct ble_l2cap_chan_info info;

    if (!generation)
    {
        return BLE_HS_EAUTHOR;
    }
    if (ble_l2cap_get_chan_info(chan, &info) || info.peer_l2cap_mtu < 23 ||
            info.peer_coc_mtu < 23)
    {
        return BLE_HS_EINVAL;
    }
    size_t limit = info.peer_l2cap_mtu - 2U;
    if (limit > info.peer_coc_mtu)
    {
        limit = info.peer_coc_mtu;
    }
    if (limit > BLE_STREAM_TX_MAX)
    {
        limit = BLE_STREAM_TX_MAX;
    }
    /* IDF 6.1 builds the connection response from these fields after ACCEPT. */
    chan->my_coc_mps = BLE_STREAM_RX_MPS;
    chan->coc_rx.credits = BLE_STREAM_RX_SLOTS;
    return ble_stream_accept(chan, handle, generation, limit,
                             s_binding_valid ? s_binding : NULL) == ESP_OK ? 0 : BLE_HS_ENOMEM;
}

#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
static void _stream_log_channel(struct ble_l2cap_chan *chan)
{
    struct ble_gap_conn_desc desc;
    const int rc = ble_gap_conn_find(chan->conn_handle, &desc);

    LOG_I("CoC local/peer mtu=%u/%u mps=%u/%u credits=%u/%u att=%u interval_us=%u",
          chan->coc_rx.mtu, chan->coc_tx.mtu, chan->my_coc_mps, chan->peer_coc_mps,
          chan->coc_rx.credits, chan->coc_tx.credits, ble_att_mtu(chan->conn_handle),
          rc == 0 ? desc.conn_itvl * 1250U : 0U);
}
#endif

static int _stream_channel_event(struct ble_l2cap_event *event, void *arg)
{
    (void)arg;
    switch (event->type)
    {
    case BLE_L2CAP_EVENT_COC_ACCEPT:
        return _stream_accept(event);
    case BLE_L2CAP_EVENT_COC_CONNECTED:
        if (event->connect.status == 0)
        {
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
            _stream_log_channel(event->connect.chan);
#endif
            ble_stream_connected(event->connect.chan);
        }
        else
        {
            ble_stream_disconnected(event->connect.chan);
        }
        break;
    case BLE_L2CAP_EVENT_COC_DISCONNECTED:
        ble_stream_disconnected(event->disconnect.chan);
        break;
    case BLE_L2CAP_EVENT_COC_DATA_RECEIVED:
    {
        struct os_mbuf *rx = event->receive.sdu_rx;
        const size_t size = OS_MBUF_PKTLEN(rx);
        uint8_t bytes[BLE_STREAM_MTU];
        const bool valid = size <= sizeof(bytes) && os_mbuf_copydata(rx, 0, size, bytes) == 0;

        os_mbuf_free_chain(rx);
        ble_stream_received(event->receive.chan, valid ? bytes : NULL, size);
        break;
    }
    case BLE_L2CAP_EVENT_COC_TX_UNSTALLED:
        ble_stream_unstalled(event->tx_unstalled.chan, event->tx_unstalled.status);
        break;
    default:
        break;
    }
    return 0;
}

static void _stream_event(struct ble_npl_event *event)
{
    (void)event;
    ble_stream_pump();
}

void ble_stream_schedule(void)
{
    ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_event);
}

esp_err_t ble_stream_start(void)
{
    if (os_mempool_init(&s_pool, STREAM_BLOCKS, STREAM_BLOCK_SIZE, s_memory, "stream"))
    {
        return ESP_ERR_NO_MEM;
    }
    os_mbuf_pool_init(&s_mbufs, &s_pool, STREAM_BLOCK_SIZE, STREAM_BLOCKS);
    ble_npl_event_init(&s_event, _stream_event, NULL);
    s_initialized = true;
    ble_stream_host_online(true);
    if (ble_l2cap_create_server(STREAM_PSM, BLE_STREAM_MTU, _stream_channel_event, NULL))
    {
        return ESP_FAIL;
    }
    /* Register last so older clients keep their assigned v1 value handles. */
    ble_svc_gatt_init();
    return ESP_OK;
}

void ble_stream_release(void)
{
    if (s_initialized)
    {
        ble_stream_host_online(false);
        ble_npl_event_deinit(&s_event);
        os_mempool_unregister(&s_pool);
        s_initialized = false;
        s_binding_valid = false;
    }
}
