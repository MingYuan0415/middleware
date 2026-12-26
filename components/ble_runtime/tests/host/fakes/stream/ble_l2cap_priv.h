#ifndef __STREAM_HOST_L2CAP_PRIV_H__
#define __STREAM_HOST_L2CAP_PRIV_H__

#include <stddef.h>
#include <stdint.h>
#include "nimble/nimble_npl.h"

#define BLE_ATT_ERR_READ_NOT_PERMITTED 0x02
#define BLE_ATT_ERR_WRITE_NOT_PERMITTED 0x03
#define BLE_ATT_ERR_INSUFFICIENT_AUTHOR 0x08
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN 0x0d
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11
#define BLE_ATT_ERR_VALUE_NOT_ALLOWED 0x13
#define BLE_HS_EBUSY 1
#define BLE_HS_EINVAL 2
#define BLE_HS_ENOMEM 3
#define BLE_HS_EBADDATA 4
#define BLE_HS_ESTALLED 5
#define BLE_HS_EAUTHOR 6

enum
{
    BLE_L2CAP_EVENT_COC_ACCEPT,
    BLE_L2CAP_EVENT_COC_CONNECTED,
    BLE_L2CAP_EVENT_COC_DISCONNECTED,
    BLE_L2CAP_EVENT_COC_DATA_RECEIVED,
    BLE_L2CAP_EVENT_COC_TX_UNSTALLED,
};

typedef uint8_t os_membuf_t;
#define OS_MEMPOOL_SIZE(count, size) ((count) * (size))
#define OS_MBUF_PKTLEN(buf) ((buf)->size)

struct os_mempool
{
    unsigned mp_num_free;
};

struct os_mbuf_pool
{
    struct os_mempool *omp_pool;
};

struct os_mbuf_pkthdr
{
    uint16_t length;
};

struct os_mbuf
{
    struct os_mbuf_pool *om_omp;
    const uint8_t *bytes;
    size_t size;
};

struct ble_l2cap_chan
{
    uint16_t conn_handle, scid, my_coc_mps, peer_coc_mps, initial_credits;
    struct
    {
        unsigned credits, mtu;
        struct os_mbuf *sdus[1];
    } coc_rx, coc_tx;
};

struct ble_l2cap_chan_info
{
    uint16_t peer_l2cap_mtu, peer_coc_mtu;
};

struct ble_l2cap_event
{
    int type;
    struct
    {
        struct ble_l2cap_chan *chan;
        uint16_t conn_handle;
        int status;
        struct os_mbuf *sdu_rx;
    } accept, connect, disconnect, receive, tx_unstalled;
};

typedef int ble_l2cap_event_fn(struct ble_l2cap_event *event, void *arg);
int ble_l2cap_create_server(uint16_t psm, uint16_t mtu, ble_l2cap_event_fn *cb, void *arg);
int ble_l2cap_get_chan_info(struct ble_l2cap_chan *chan, struct ble_l2cap_chan_info *info);
int ble_l2cap_recv_ready(struct ble_l2cap_chan *chan, struct os_mbuf *rx);
int ble_l2cap_send(struct ble_l2cap_chan *chan, struct os_mbuf *tx);
int ble_l2cap_disconnect(struct ble_l2cap_chan *chan);

int os_mempool_init(struct os_mempool *pool, unsigned blocks, size_t size,
                    void *memory, const char *name);
void os_mempool_unregister(struct os_mempool *pool);
void os_mbuf_pool_init(struct os_mbuf_pool *mbufs, struct os_mempool *pool,
                       size_t size, unsigned blocks);
struct os_mbuf *os_mbuf_get_pkthdr(struct os_mbuf_pool *mbufs, unsigned length);
struct os_mbuf *os_msys_get(unsigned length, unsigned space);
void os_mbuf_free_chain(struct os_mbuf *buf);
int os_mbuf_append(struct os_mbuf *buf, const void *bytes, size_t size);
int os_mbuf_copydata(struct os_mbuf *buf, size_t offset, size_t size, void *bytes);

#define nimble_port_get_dflt_eventq() NULL
void ble_npl_eventq_put(void *queue, struct ble_npl_event *event);

struct ble_gap_conn_desc
{
    unsigned conn_itvl;
};
#define ble_gap_conn_find(handle, desc) ((desc)->conn_itvl = 6, 0)
#define ble_att_mtu(handle) 23

#endif /* __STREAM_HOST_L2CAP_PRIV_H__ */
