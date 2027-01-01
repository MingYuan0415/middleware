#include "bt_headset_link.h"
#include "bt_headset_list.h"

#define INQUIRY_CANCEL_MS 2500U
#define CONNECT_TIMEOUT_MS 18000U
#define DISCONNECT_TIMEOUT_MS 4000U

bool bt_headset_link_select(bt_headset_link_t *link, const bt_headset_address_t *address, uint32_t now)
{
    bt_headset_status_t *status = &link->status;
    if (status->state != BT_HEADSET_IDLE)
    {
        return false;
    }
    int index = bt_headset_find(status->saved, status->saved_count, address);
    if (index >= 0)
    {
        status->target = status->saved[index];
    }
    else
    {
        if (status->bond_cleanup_pending)
        {
            return false;
        }
        index = bt_headset_find(status->nearby, status->nearby_count, address);
        if (index < 0)
        {
            return false;
        }
        status->target = status->nearby[index];
    }
    status->state = BT_HEADSET_CONNECTING;
    status->attempt = 0;
    bt_headset_set_result(status, BT_HEADSET_OP_CONNECT, ESP_OK);
    link->deadline = now;
    return true;
}

bool bt_headset_link_cancel(bt_headset_link_t *link, uint32_t now)
{
    bt_headset_status_t *status = &link->status;
    status->attempt = 0;
    bt_headset_set_result(status, BT_HEADSET_OP_CONNECT, ESP_OK);
    status->avrcp = false;
    if (status->state == BT_HEADSET_DISCONNECTING)
    {
        return false;
    }
    /* A source open takes a second trip through the BTC profile queue.
     * An immediate disconnect can overtake it and report an idle peer.
     * Drain the open first, closing any late success in the callback path. */
    const bool close = status->state == BT_HEADSET_CONNECTED;
    status->state = link->opening || close ? BT_HEADSET_DISCONNECTING : BT_HEADSET_IDLE;
    link->opening = false;
    link->deadline = now + DISCONNECT_TIMEOUT_MS;
    return close;
}

bool bt_headset_link_connected(bt_headset_link_t *link, const bt_headset_address_t *address)
{
    if (!link->opening || !bt_headset_address_equal(&link->status.target.address, address))
    {
        return false;
    }
    link->opening = false;
    link->status.state = BT_HEADSET_CONNECTED;
    link->status.attempt = 0;
    bt_headset_set_result(&link->status, BT_HEADSET_OP_CONNECT, ESP_OK);
    return true;
}

void bt_headset_link_lost(bt_headset_link_t *link, bool abnormal, uint32_t now)
{
    static const uint32_t delays[] = {0, 1000, 3000};
    bt_headset_status_t *status = &link->status;
    /* A timed-out retry keeps its attempt until the old open has closed.
     * Explicit cancellation clears the attempt, even during that close. */
    const bool retry = status->attempt || (abnormal && status->state == BT_HEADSET_CONNECTED);
    status->avrcp = false;
    link->opening = false;
    if (retry && status->attempt < sizeof(delays) / sizeof(delays[0]))
    {
        link->deadline = now + delays[status->attempt++];
        status->state = BT_HEADSET_RECONNECTING;
        bt_headset_set_result(status, BT_HEADSET_OP_CONNECT, ESP_OK);
        return;
    }
    if (status->state == BT_HEADSET_CONNECTED)
    {
        bt_headset_set_result(status, BT_HEADSET_OP_CONNECT, ESP_OK);
    }
    if (status->state == BT_HEADSET_CONNECTING || retry)
    {
        bt_headset_set_result(status, BT_HEADSET_OP_CONNECT, ESP_FAIL);
    }
    status->attempt = 0;
    status->state = BT_HEADSET_IDLE;
}

bt_headset_action_t bt_headset_link_poll(bt_headset_link_t *link, uint32_t now)
{
    bt_headset_status_t *status = &link->status;
    const int32_t elapsed = (int32_t)(now - link->deadline);
    if (elapsed < 0 || status->state == BT_HEADSET_IDLE || status->state == BT_HEADSET_CONNECTED)
    {
        return BT_HEADSET_WAIT;
    }
    /* Bluedroid can ignore disconnect while OPENING and drops another
     * source open until the first one completes. Only a disconnect event
     * releases the selected peer, including after a late successful open. */
    if (link->opening || status->state == BT_HEADSET_DISCONNECTING)
    {
        if (link->opening)
        {
            bt_headset_set_result(status, BT_HEADSET_OP_CONNECT, ESP_ERR_TIMEOUT);
        }
        link->opening = false;
        status->state = BT_HEADSET_DISCONNECTING;
        link->deadline = now + DISCONNECT_TIMEOUT_MS;
        return BT_HEADSET_CLOSE;
    }
    if (!status->scanning)
    {
        link->opening = true;
        link->deadline = now + CONNECT_TIMEOUT_MS;
        return BT_HEADSET_OPEN;
    }
    if ((uint32_t)elapsed < INQUIRY_CANCEL_MS)
    {
        return BT_HEADSET_WAIT;
    }
    bt_headset_set_result(status, BT_HEADSET_OP_CONNECT, ESP_ERR_TIMEOUT);
    status->attempt = 0;
    status->state = BT_HEADSET_IDLE;
    status->avrcp = false;
    return BT_HEADSET_EXPIRED;
}
