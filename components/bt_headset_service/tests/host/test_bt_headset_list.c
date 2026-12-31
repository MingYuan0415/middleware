#include <assert.h>
#include <string.h>

#include "bt_headset_list.h"

static bt_headset_device_t _device(uint8_t id, const char *name)
{
    bt_headset_device_t device = {0};
    device.address.bytes[5] = id;
    bt_headset_set_name(&device, (const uint8_t *)name, strlen(name));
    return device;
}

static void _test_names(void)
{
    const struct
    {
        const char *input;
        const char *expected;
    } cases[] =
    {
        {"", ""},
        {"A\x01\tB", "A??B"},
        {"Oké€🎧", "Oké€🎧"},
        {"\xff\x80", "??"},
        {"\xc0\xaf", "??"},
        {"\xe0\x80\x80", "???"},
        {"\xed\xa0\x80", "???"},
        {"\xf0\x80\x80\x80", "????"},
        {"\xf4\x90\x80\x80", "????"},
        {"\xe2\x82", "??"},
        {"\xc3" "A", "?A"},
        {"\x80" "B", "?B"},
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
    {
        const bt_headset_device_t device = _device(1, cases[i].input);
        assert(!strcmp(device.name, cases[i].expected));
    }

    bt_headset_device_t device = _device(1, "Longer name");
    const uint8_t terminated[] = {'X', 0, 0xff};
    bt_headset_set_name(&device, terminated, sizeof(terminated));
    assert(!memcmp(device.name, (char[BT_HEADSET_NAME_BYTES]) {'X'}, sizeof(device.name)));

    uint8_t bytes[BT_HEADSET_NAME_BYTES + 4];
    const size_t limit = sizeof(device.name) - 1;
    memset(bytes, 'x', sizeof(bytes));
    bt_headset_set_name(&device, bytes, sizeof(bytes));
    assert(strlen(device.name) == limit);
    for (size_t size = 2; size <= 4; ++size)
    {
        const char *symbol = size == 2 ? "é" : size == 3 ? "€" : "🎧";
        for (size_t room = 1; room <= size; ++room)
        {
            memset(bytes, 'x', sizeof(bytes));
            memcpy(bytes + limit - room, symbol, size);
            bt_headset_set_name(&device, bytes, sizeof(bytes));
            size_t expected = room == size ? limit : limit - room;
            assert(strlen(device.name) == expected && !memcmp(device.name, bytes, expected));
        }
    }
}

static void _test_discovery(void)
{
    bt_headset_status_t status = {0};
    for (unsigned i = 0; i < BT_HEADSET_NEARBY_MAX; ++i)
    {
        const bt_headset_device_t peer = _device(i + 1, "Same name");
        assert(bt_headset_discover(&status, &peer));
        assert(!bt_headset_discover(&status, &peer));
        assert(bt_headset_find(status.nearby, status.nearby_count, &peer.address) == (int)i);
    }
    bt_headset_device_t update = _device(6, "");
    assert(!bt_headset_discover(&status, &update));
    update = _device(6, "New name");
    assert(bt_headset_discover(&status, &update));
    assert(!strcmp(status.nearby[5].name, update.name));
    update.address.bytes[0] = 1;
    assert(!bt_headset_address_equal(&status.nearby[5].address, &update.address));
    assert(!bt_headset_discover(&status, &update));
    assert(status.nearby_count == BT_HEADSET_NEARBY_MAX);

    /* Selection can point directly into the list being compacted. */
    assert(!bt_headset_remember(&status, &status.nearby[5]));
    assert(status.nearby_count == BT_HEADSET_NEARBY_MAX - 1);
    assert(status.nearby[5].address.bytes[5] == 7);
    assert(!memcmp(&status.nearby[status.nearby_count], &(bt_headset_device_t)
    {
        0
    }, sizeof(update)));
    assert(!strcmp(status.saved[0].name, "New name"));
    assert(!bt_headset_discover(&status, &status.saved[0]));
    const bt_headset_device_t unnamed = _device(1, "");
    assert(!bt_headset_remember(&status, &unnamed));
    assert(!strcmp(status.saved[0].name, "Same name"));
}

static void _test_history(void)
{
    bt_headset_status_t status = {0};
    for (unsigned i = 1; i <= BT_HEADSET_SAVED_MAX; ++i)
    {
        const bt_headset_device_t peer = _device(i, "Saved");
        assert(!bt_headset_remember(&status, &peer));
        assert(status.saved_count == i);
        for (unsigned j = 0; j < i; ++j)
        {
            assert(status.saved[j].address.bytes[5] == i - j);
        }
    }
    bt_headset_device_t peer = _device(2, "Updated");
    assert(!bt_headset_remember(&status, &peer));
    peer.name[0] = 0;
    assert(!bt_headset_remember(&status, &peer));
    assert(!strcmp(status.saved[0].name, "Updated"));
    assert(!bt_headset_remember(&status, &status.saved[1]));
    assert(status.saved[0].address.bytes[5] == 5);

    peer = _device(6, "New");
    assert(bt_headset_remember(&status, &peer));
    assert(status.saved_count == BT_HEADSET_SAVED_MAX);
    const uint8_t order[] = {6, 5, 2, 4, 3};
    for (unsigned i = 0; i < status.saved_count; ++i)
    {
        assert(status.saved[i].address.bytes[5] == order[i]);
    }
    peer = _device(1, "Evicted");
    assert(!bt_headset_remove(&status, &peer.address));
    assert(bt_headset_discover(&status, &peer));
    assert(bt_headset_remove(&status, &status.saved[2].address));
    assert(status.saved_count == 4 && status.saved[2].address.bytes[5] == 4);
    while (status.saved_count)
    {
        assert(bt_headset_remove(&status, &status.saved[0].address));
        assert(!memcmp(&status.saved[status.saved_count], &(bt_headset_device_t)
        {
            0
        }, sizeof(peer)));
    }
    assert(status.nearby_count == 1 && bt_headset_address_equal(&status.nearby[0].address, &peer.address));
}

int main(void)
{
    _test_names();
    _test_discovery();
    _test_history();
    return 0;
}
