#define DBG_TAG "ble_stream"
#include "mt_log.h"

#include "ble_stream.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "services/gatt/ble_svc_gatt.h"
#include "ble_l2cap_priv.h"
#include "ble_l2cap_sig_priv.h"

#define STREAM_BLOCK_SIZE (BLE_STREAM_MTU + sizeof(struct os_mbuf) + sizeof(struct os_mbuf_pkthdr))
/* One armed RX and at most one NimBLE-owned stalled TX per channel. */
#define STREAM_BLOCKS (2U * BLE_STREAM_CHANNELS)

static struct ble_npl_event s_event;
static struct os_mempool s_pool;
static struct os_mbuf_pool s_mbufs;
static os_membuf_t s_memory[OS_MEMPOOL_SIZE(STREAM_BLOCKS, STREAM_BLOCK_SIZE)];
static bool s_initialized;

uint16_t ble_stream_att_mtu(uint16_t handle)
{
    return ble_att_mtu(handle);
}

bool ble_stream_notify(uint16_t handle, uint16_t attr, const uint8_t *value, size_t length)
{
    struct os_mbuf *om = ble_hs_mbuf_from_flat(value, length);
    return om && !ble_gatts_notify_custom(handle, attr, om);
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

void ble_stream_database_update(bool fresh, bool created)
{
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
                             ble_stream_binding_id()) == ESP_OK ? 0 : BLE_HS_ENOMEM;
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
    if (ble_l2cap_create_server(BLE_STREAM_PSM, BLE_STREAM_MTU, _stream_channel_event, NULL))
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
        ble_stream_binding_release();
    }
}
