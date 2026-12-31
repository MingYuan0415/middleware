#include "bt_headset_list.h"

#include <string.h>

bool bt_headset_address_equal(const bt_headset_address_t *a, const bt_headset_address_t *b)
{
    return memcmp(a->bytes, b->bytes, sizeof(a->bytes)) == 0;
}

int bt_headset_find(const bt_headset_device_t *list, uint8_t count,
                    const bt_headset_address_t *address)
{
    for (uint8_t i = 0; i < count; ++i)
    {
        if (bt_headset_address_equal(&list[i].address, address))
        {
            return i;
        }
    }
    return -1;
}

static size_t _utf8_length(const uint8_t *s, size_t available)
{
    if (s[0] < 0x80)
    {
        return s[0] >= 0x20 && s[0] != 0x7f ? 1 : 0;
    }
    const size_t length = s[0] < 0xe0 ? 2 : s[0] < 0xf0 ? 3 : 4;
    if (s[0] < 0xc2 || s[0] > 0xf4 || length > available)
    {
        return 0;
    }
    for (size_t i = 1; i < length; ++i)
    {
        if ((s[i] & 0xc0) != 0x80)
        {
            return 0;
        }
    }
    /* Reject overlong forms, surrogates and code points above U+10FFFF. */
    if ((s[0] == 0xe0 && s[1] < 0xa0) || (s[0] == 0xed && s[1] >= 0xa0) ||
            (s[0] == 0xf0 && s[1] < 0x90) || (s[0] == 0xf4 && s[1] >= 0x90))
    {
        return 0;
    }
    return length;
}

void bt_headset_set_name(bt_headset_device_t *device, const uint8_t *bytes, size_t length)
{
    size_t offset = 0;
    while (offset < length && bytes[offset] && offset < sizeof(device->name) - 1)
    {
        size_t count = _utf8_length(bytes + offset, length - offset);
        if (!count)
        {
            device->name[offset++] = '?';
            continue;
        }
        if (offset + count >= sizeof(device->name))
        {
            break;
        }
        memcpy(device->name + offset, bytes + offset, count);
        offset += count;
    }
    memset(device->name + offset, 0, sizeof(device->name) - offset);
}

bool bt_headset_discover(bt_headset_status_t *status, const bt_headset_device_t *peer)
{
    if (bt_headset_find(status->saved, status->saved_count, &peer->address) >= 0)
    {
        return false;
    }
    int index = bt_headset_find(status->nearby, status->nearby_count, &peer->address);
    if (index < 0)
    {
        if (status->nearby_count == BT_HEADSET_NEARBY_MAX)
        {
            return false;
        }
        index = status->nearby_count++;
    }
    else if (!peer->name[0] || !strcmp(status->nearby[index].name, peer->name))
    {
        return false;
    }
    status->nearby[index] = *peer;
    return true;
}

static void _remove(bt_headset_device_t *list, uint8_t *count, int index)
{
    --*count;
    memmove(list + index, list + index + 1, (*count - index) * sizeof(*list));
    memset(&list[*count], 0, sizeof(*list));
}

bool bt_headset_remember(bt_headset_status_t *status, const bt_headset_device_t *peer)
{
    bt_headset_device_t selected = *peer;
    int saved = bt_headset_find(status->saved, status->saved_count, &selected.address);
    int nearby = bt_headset_find(status->nearby, status->nearby_count, &selected.address);
    if (!selected.name[0] && saved >= 0)
    {
        selected = status->saved[saved];
    }
    if (nearby >= 0)
    {
        if (!selected.name[0])
        {
            selected = status->nearby[nearby];
        }
        _remove(status->nearby, &status->nearby_count, nearby);
    }
    bool overflow = saved < 0 && status->saved_count == BT_HEADSET_SAVED_MAX;
    if (overflow)
    {
        saved = status->saved_count - 1;
    }
    else if (saved < 0)
    {
        saved = status->saved_count++;
    }
    memmove(status->saved + 1, status->saved, saved * sizeof(selected));
    status->saved[0] = selected;
    return overflow;
}

bool bt_headset_remove(bt_headset_status_t *status, const bt_headset_address_t *address)
{
    int index = bt_headset_find(status->saved, status->saved_count, address);
    if (index < 0)
    {
        return false;
    }
    _remove(status->saved, &status->saved_count, index);
    return true;
}
