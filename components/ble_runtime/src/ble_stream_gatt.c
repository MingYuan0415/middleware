#define DBG_TAG "ble_stream"
#include "mt_log.h"

#include "ble_stream.h"
#include "ble_gatt_registry.h"

#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define BLE_ATT_ERR_READ_NOT_PERMITTED 0x02
#define BLE_ATT_ERR_WRITE_NOT_PERMITTED 0x03
#define BLE_ATT_ERR_INSUFFICIENT_AUTHOR 0x08
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN 0x0d
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11
#define BLE_ATT_ERR_VALUE_NOT_ALLOWED 0x13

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

static bool s_binding_valid;
static uint8_t s_binding[16];

static const uint8_t s_network_uuid[16] =
{
    0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
    0x44, 0x4f, 0xf6, 0x65, 0x23, 0x8c, 0x2a, 0x8f,
};

#define NETWORK_VALUE_SIZE 27U
#define NETWORK_RETRY_MS 750U
#define NETWORK_SEND_RETRY_MS 100U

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

esp_err_t ble_stream_subscription(uint16_t handle, uint16_t attr, uint32_t generation, bool notify)
{
    uint16_t value;
    if (ble_gatt_registry_get_assigned_handle(s_network_uuid, &value) == ESP_OK && value == attr)
    {
        s_notified = false;
        return ble_stream_network_subscribe(handle, generation, notify);
    }
    return ESP_OK;
}

bool ble_stream_network_notify_failed(uint16_t handle, uint16_t attr, uint32_t generation,
                                      const uint8_t *value, size_t length)
{
    /* An older notification can fail after a new snapshot was queued.
     * Bluedroid can also report a failure without copying the value. */
    uint16_t network;
    if (s_notified && ble_gatt_registry_get_assigned_handle(s_network_uuid, &network) == ESP_OK &&
            attr == network && ble_stream_network_subscribed(handle, generation) &&
            (!length || (length == sizeof(s_last_value) && value && !memcmp(value, s_last_value, length))))
    {
        s_notified = false;
        ble_stream_network_retry(handle, generation, NETWORK_SEND_RETRY_MS);
        return true;
    }
    return false;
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
    if (ble_stream_att_mtu(handle) < sizeof(value) + 3U)
    {
        return UINT32_MAX;
    }
    if (!ble_stream_notify(handle, attr, value, sizeof(value)))
    {
        return NETWORK_SEND_RETRY_MS;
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
    const uint8_t info[] = {1, BLE_STREAM_PSM, 0, ble_stream_capabilities(), 0};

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
    ble_stream_database_update(fresh, created);
}

const uint8_t *ble_stream_binding_id(void)
{
    return s_binding_valid ? s_binding : NULL;
}

void ble_stream_binding_release(void)
{
    s_binding_valid = false;
    s_notified = false;
}
