#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "bt_headset_link.h"
#include "bt_headset_list.h"

static bt_headset_address_t _addr(uint8_t id)
{
    bt_headset_address_t address = {0};
    address.bytes[5] = id;
    return address;
}

static void _init(bt_headset_link_t *link)
{
    memset(link, 0, sizeof(*link));
    link->status.saved_count = 1U;
    link->status.saved[0].address = _addr(1);
    strcpy(link->status.saved[0].name, "Saved");
    link->status.nearby_count = 1U;
    link->status.nearby[0].address = _addr(2);
    strcpy(link->status.nearby[0].name, "Near");
}

static void _connect(bt_headset_link_t *link, const bt_headset_address_t *saved)
{
    _init(link);
    assert(bt_headset_link_select(link, saved, 1000U));
    assert(bt_headset_link_poll(link, 1000U) == BT_HEADSET_OPEN);
    assert(bt_headset_link_connected(link, saved));
}

static void test_select_and_initial_failure(void)
{
    bt_headset_link_t link;
    bt_headset_address_t saved = _addr(1);
    bt_headset_address_t nearby = _addr(2);
    bt_headset_address_t unknown = _addr(9);
    _init(&link);
    assert(!bt_headset_link_select(&link, &unknown, 100U));
    assert(link.status.state == BT_HEADSET_IDLE);
    link.status.scanning = true;
    assert(bt_headset_link_select(&link, &saved, 100U));
    assert(link.status.state == BT_HEADSET_CONNECTING);
    assert(bt_headset_address_equal(&link.status.target.address, &saved));
    assert(strcmp(link.status.target.name, "Saved") == 0);
    assert(!bt_headset_link_select(&link, &nearby, 101U));
    assert(bt_headset_address_equal(&link.status.target.address, &saved));
    assert(bt_headset_link_poll(&link, 101U) == BT_HEADSET_WAIT);
    link.status.scanning = false;
    assert(bt_headset_link_poll(&link, 102U) == BT_HEADSET_OPEN);
    assert(bt_headset_link_poll(&link, 103U) == BT_HEADSET_WAIT);
    bt_headset_link_lost(&link, false, 103U);
    assert(link.status.state == BT_HEADSET_IDLE);
    _init(&link);
    assert(bt_headset_link_select(&link, &nearby, 200U));
    assert(link.status.state == BT_HEADSET_CONNECTING);
    assert(bt_headset_address_equal(&link.status.target.address, &nearby));
    assert(strcmp(link.status.target.name, "Near") == 0);
    assert(bt_headset_link_poll(&link, 200U) == BT_HEADSET_OPEN);
    bt_headset_link_lost(&link, false, 200U);
    assert(link.status.state == BT_HEADSET_IDLE);
    assert(bt_headset_link_poll(&link, 201U) == BT_HEADSET_WAIT);
}

static void test_connected_and_loss(void)
{
    bt_headset_link_t link;
    bt_headset_address_t saved = _addr(1);
    bt_headset_address_t nearby = _addr(2);
    _init(&link);
    assert(bt_headset_link_select(&link, &saved, 1000U));
    assert(bt_headset_link_poll(&link, 1000U) == BT_HEADSET_OPEN);
    assert(!bt_headset_link_connected(&link, &nearby));
    assert(bt_headset_link_connected(&link, &saved));
    assert(link.status.state == BT_HEADSET_CONNECTED);
    assert(!bt_headset_link_connected(&link, &saved));
    bt_headset_link_lost(&link, false, 2000U);
    assert(link.status.state == BT_HEADSET_IDLE);
}

static void test_retries_timeout_and_exhaustion(void)
{
    bt_headset_link_t link;
    bt_headset_address_t saved = _addr(1);
    bt_headset_address_t nearby = _addr(2);
    _connect(&link, &saved);
    link.status.scanning = true;
    bt_headset_link_lost(&link, true, 4990U);
    assert(bt_headset_link_poll(&link, 4990U) == BT_HEADSET_WAIT);
    link.status.scanning = false;
    assert(link.status.state == BT_HEADSET_RECONNECTING);
    assert(link.status.attempt == 1U);
    assert(!link.opening);
    assert(bt_headset_link_poll(&link, 5000U) == BT_HEADSET_OPEN);
    assert(bt_headset_link_poll(&link, 22999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 23000U) == BT_HEADSET_CLOSE);
    assert(link.status.state == BT_HEADSET_DISCONNECTING);
    assert(link.status.attempt == 1U);
    assert(!bt_headset_link_connected(&link, &saved));
    assert(bt_headset_link_poll(&link, 23000U) == BT_HEADSET_WAIT);
    assert(!bt_headset_link_select(&link, &saved, 23001U));
    assert(!bt_headset_link_select(&link, &nearby, 23001U));
    assert(bt_headset_link_poll(&link, 26999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 27000U) == BT_HEADSET_CLOSE);
    assert(link.status.state == BT_HEADSET_DISCONNECTING);
    assert(link.status.attempt == 1U);
    assert(bt_headset_link_poll(&link, 27000U) == BT_HEADSET_WAIT);
    bt_headset_link_lost(&link, false, 27000U);
    assert(link.status.state == BT_HEADSET_RECONNECTING);
    assert(link.status.attempt == 2U);
    assert(bt_headset_link_poll(&link, 27999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 28000U) == BT_HEADSET_OPEN);
    bt_headset_link_lost(&link, false, 28000U);
    assert(link.status.state == BT_HEADSET_RECONNECTING);
    assert(link.status.attempt == 3U);
    assert(bt_headset_link_poll(&link, 30999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 31000U) == BT_HEADSET_OPEN);
    bt_headset_link_lost(&link, false, 31000U);
    assert(link.status.state == BT_HEADSET_IDLE);
    assert(bt_headset_link_poll(&link, 32000U) == BT_HEADSET_WAIT);
}

static void test_cancel_paths_and_expiry(void)
{
    bt_headset_link_t link;
    bt_headset_address_t saved = _addr(1);
    bt_headset_address_t nearby = _addr(2);
    _connect(&link, &saved);
    bt_headset_link_lost(&link, true, 2000U);
    assert(bt_headset_link_poll(&link, 2000U) == BT_HEADSET_OPEN);
    bt_headset_link_lost(&link, false, 2000U);
    assert(link.status.attempt == 2U);
    assert(!bt_headset_link_cancel(&link, 2500U));
    assert(link.status.state == BT_HEADSET_IDLE);
    assert(bt_headset_link_poll(&link, 3000U) == BT_HEADSET_WAIT);
    _init(&link);
    assert(bt_headset_link_select(&link, &saved, 1000U));
    assert(bt_headset_link_poll(&link, 1000U) == BT_HEADSET_OPEN);
    assert(!bt_headset_link_cancel(&link, 2000U));
    assert(link.status.state == BT_HEADSET_DISCONNECTING);
    assert(!bt_headset_link_connected(&link, &saved));
    assert(!bt_headset_link_select(&link, &saved, 2001U));
    assert(!bt_headset_link_select(&link, &nearby, 2001U));
    assert(bt_headset_link_poll(&link, 5999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 6000U) == BT_HEADSET_CLOSE);
    assert(link.status.state == BT_HEADSET_DISCONNECTING);
    assert(!bt_headset_link_connected(&link, &saved));
    assert(bt_headset_link_poll(&link, 6000U) == BT_HEADSET_WAIT);
    bt_headset_link_lost(&link, false, 6100U);
    assert(link.status.state == BT_HEADSET_IDLE);
    assert(bt_headset_link_select(&link, &nearby, 6200U));
    assert(link.status.state == BT_HEADSET_CONNECTING);
    assert(bt_headset_address_equal(&link.status.target.address, &nearby));
    assert(bt_headset_link_poll(&link, 6200U) == BT_HEADSET_OPEN);
    bt_headset_link_lost(&link, false, 6200U);
    assert(link.status.state == BT_HEADSET_IDLE);
    _connect(&link, &saved);
    assert(bt_headset_link_cancel(&link, 10000U));
    assert(link.status.state == BT_HEADSET_DISCONNECTING);
    assert(!bt_headset_link_connected(&link, &saved));
    assert(!bt_headset_link_select(&link, &saved, 10001U));
    assert(!bt_headset_link_select(&link, &nearby, 10001U));
    assert(bt_headset_link_poll(&link, 13999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 14000U) == BT_HEADSET_CLOSE);
    assert(link.status.state == BT_HEADSET_DISCONNECTING);
    assert(!bt_headset_link_connected(&link, &saved));
    assert(bt_headset_link_poll(&link, 14000U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 17999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 18000U) == BT_HEADSET_CLOSE);
    assert(link.status.state == BT_HEADSET_DISCONNECTING);
    bt_headset_link_lost(&link, false, 18100U);
    assert(link.status.state == BT_HEADSET_IDLE);
    assert(bt_headset_link_select(&link, &nearby, 18200U));
    assert(link.status.state == BT_HEADSET_CONNECTING);
    assert(bt_headset_address_equal(&link.status.target.address, &nearby));

    _init(&link);
    link.status.scanning = true;
    assert(bt_headset_link_select(&link, &saved, 500U));
    assert(bt_headset_link_poll(&link, 2999U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 3000U) == BT_HEADSET_EXPIRED);
    assert(link.status.state == BT_HEADSET_IDLE);
    assert(bt_headset_link_poll(&link, 3001U) == BT_HEADSET_WAIT);

    _connect(&link, &saved);
    bt_headset_link_lost(&link, true, 2000U);
    assert(bt_headset_link_poll(&link, 2000U) == BT_HEADSET_OPEN);
    assert(bt_headset_link_poll(&link, 20000U) == BT_HEADSET_CLOSE);
    assert(!bt_headset_link_cancel(&link, 20001U));
    bt_headset_link_lost(&link, true, 20002U);
    assert(link.status.state == BT_HEADSET_IDLE);
    assert(bt_headset_link_poll(&link, 23000U) == BT_HEADSET_WAIT);
}

static void test_retired_key_blocks_rediscovery(void)
{
    bt_headset_link_t link;
    _init(&link);
    const bt_headset_device_t retired = link.status.saved[0];
    assert(!bt_headset_remember(&link.status, &link.status.nearby[0]));
    assert(bt_headset_remove(&link.status, &retired.address));
    assert(bt_headset_discover(&link.status, &retired));
    link.status.bond_cleanup_pending = true;
    assert(!bt_headset_link_select(&link, &retired.address, 1U));
    assert(bt_headset_link_poll(&link, 1U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_select(&link, &link.status.saved[0].address, 2U));
    assert(!bt_headset_link_cancel(&link, 2U));
    link.status.bond_cleanup_pending = false;
    assert(bt_headset_link_select(&link, &retired.address, 3U));
    assert(bt_headset_link_poll(&link, 3U) == BT_HEADSET_OPEN);
}

static void test_wraparound(void)
{
    bt_headset_link_t link;
    bt_headset_address_t saved = _addr(1);
    _init(&link);
    assert(bt_headset_link_select(&link, &saved, 0xFFFFFE00U));
    assert(bt_headset_link_poll(&link, 0xFFFFFE00U) == BT_HEADSET_OPEN);
    assert(bt_headset_link_connected(&link, &saved));
    bt_headset_link_lost(&link, true, 0xFFFFFF00U);
    assert(bt_headset_link_poll(&link, 0xFFFFFF00U) == BT_HEADSET_OPEN);
    bt_headset_link_lost(&link, false, 0xFFFFFF00U);
    assert(link.status.state == BT_HEADSET_RECONNECTING);
    assert(link.status.attempt == 2U);
    assert(bt_headset_link_poll(&link, 743U) == BT_HEADSET_WAIT);
    assert(bt_headset_link_poll(&link, 744U) == BT_HEADSET_OPEN);
}

int main(void)
{
    test_select_and_initial_failure();
    test_connected_and_loss();
    test_retries_timeout_and_exhaustion();
    test_cancel_paths_and_expiry();
    test_retired_key_blocks_rediscovery();
    test_wraparound();
    return 0;
}
