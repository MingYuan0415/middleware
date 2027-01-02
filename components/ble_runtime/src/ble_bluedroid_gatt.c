#define DBG_TAG "ble_bd_gatt"
#include "mt_log.h"

#include "ble_bluedroid_port.h"
#include "ble_gap_manager.h"
#include "ble_gatt_registry.h"
#include "ble_link_gatt.h"
#include "ble_link_session.h"
#include "ble_stream.h"
#include "esp_gatt_common_api.h"

#include <stdlib.h>
#include <string.h>

typedef struct subscription
{
    uint16_t descriptor;
    uint16_t value;
    uint8_t mode;
} subscription_t;

static esp_gatt_if_t s_interface;
static uint8_t s_service_index;
static uint8_t s_subscription_count;
static subscription_t s_subscriptions[BLE_GATT_REGISTRY_MAX_CHARACTERISTICS];
static uint16_t s_service_uuid = ESP_GATT_UUID_PRI_SERVICE;
static uint16_t s_declaration_uuid = ESP_GATT_UUID_CHAR_DECLARE;
static uint16_t s_cccd_uuid = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;

static uint8_t _properties(uint16_t properties)
{
    uint8_t value = 0;
    if (properties & BLE_GATT_REGISTRY_PROP_READ)
    {
        value |= ESP_GATT_CHAR_PROP_BIT_READ;
    }
    if (properties & BLE_GATT_REGISTRY_PROP_WRITE)
    {
        value |= ESP_GATT_CHAR_PROP_BIT_WRITE;
    }
    if (properties & BLE_GATT_REGISTRY_PROP_WRITE_NO_RESPONSE)
    {
        value |= ESP_GATT_CHAR_PROP_BIT_WRITE_NR;
    }
    if (properties & BLE_GATT_REGISTRY_PROP_NOTIFY)
    {
        value |= ESP_GATT_CHAR_PROP_BIT_NOTIFY;
    }
    if (properties & BLE_GATT_REGISTRY_PROP_INDICATE)
    {
        value |= ESP_GATT_CHAR_PROP_BIT_INDICATE;
    }
    return value;
}

static esp_gatts_attr_db_t _declaration(uint16_t *uuid, const uint8_t *value, uint16_t length)
{
    return (esp_gatts_attr_db_t)
    {
        .attr_control = {ESP_GATT_AUTO_RSP},
        .att_desc = {ESP_UUID_LEN_16, (uint8_t *)uuid, ESP_GATT_PERM_READ,
                     length, length, (uint8_t *)value
                    },
    };
}

/* BTC copies the descriptors, then dereferences their values asynchronously.
 * START completes one service before the next reuses the property bytes. */
static void _register_next(void)
{
    static uint8_t properties[BLE_GATT_REGISTRY_MAX_CHARACTERISTICS];
    const ble_gatt_registry_service_t *service;
    esp_err_t result = ble_gatt_registry_get_service(s_service_index, &service);
    if (result == ESP_ERR_NOT_FOUND)
    {
        ble_link_gatt_update_handles();
        ble_bd_profile_ready(ESP_OK);
        return;
    }
    if (result != ESP_OK)
    {
        ble_bd_profile_ready(result);
        return;
    }
    esp_gatts_attr_db_t *table = calloc(1 + 3 * service->characteristic_count, sizeof(*table));
    if (!table)
    {
        ble_bd_profile_ready(ESP_ERR_NO_MEM);
        return;
    }
    uint8_t count = 0;
    table[count++] = _declaration(&s_service_uuid, service->uuid, ESP_UUID_LEN_128);
    for (size_t i = 0; i < service->characteristic_count; ++i)
    {
        const ble_gatt_registry_characteristic_t *chr = &service->characteristics[i];
        properties[i] = _properties(chr->properties);
        table[count++] = _declaration(&s_declaration_uuid, &properties[i], 1);
        uint16_t permissions = 0;
        if (chr->properties & BLE_GATT_REGISTRY_PROP_READ)
        {
            permissions |= ble_gatt_registry_admission_requires_encryption(chr->read_admission) ?
                           ESP_GATT_PERM_READ_ENC_MITM : ESP_GATT_PERM_READ;
        }
        if (chr->properties & (BLE_GATT_REGISTRY_PROP_WRITE | BLE_GATT_REGISTRY_PROP_WRITE_NO_RESPONSE))
        {
            permissions |= ble_gatt_registry_admission_requires_encryption(chr->write_admission) ?
                           ESP_GATT_PERM_WRITE_ENC_MITM : ESP_GATT_PERM_WRITE;
        }
        table[count++] = (esp_gatts_attr_db_t)
        {
            .attr_control = {ESP_GATT_RSP_BY_APP},
            .att_desc = {ESP_UUID_LEN_128, (uint8_t *)chr->uuid, permissions,
                         DEVICE_LINK_V1_MAX_ATT_VALUE_BYTES, 0, NULL
                        },
        };
        if (chr->properties & (BLE_GATT_REGISTRY_PROP_INDICATE | BLE_GATT_REGISTRY_PROP_NOTIFY))
        {
            table[count++] = (esp_gatts_attr_db_t)
            {
                .attr_control = {ESP_GATT_RSP_BY_APP},
                .att_desc = {ESP_UUID_LEN_16, (uint8_t *)&s_cccd_uuid,
                             ESP_GATT_PERM_READ_ENC_MITM | ESP_GATT_PERM_WRITE_ENC_MITM, 2, 0, NULL
                            },
            };
        }
    }
    result = esp_ble_gatts_create_attr_tab(table, s_interface, count, s_service_index);
    free(table);
    if (result != ESP_OK)
    {
        ble_bd_profile_ready(result);
    }
}

static esp_err_t _created(const struct gatts_add_attr_tab_evt_param *tab)
{
    const ble_gatt_registry_service_t *service;
    if (tab->status != ESP_GATT_OK || tab->svc_inst_id != s_service_index ||
            ble_gatt_registry_get_service(s_service_index, &service) != ESP_OK)
    {
        return ESP_FAIL;
    }
    size_t index = 1;
    for (size_t i = 0; i < service->characteristic_count; ++i)
    {
        const ble_gatt_registry_characteristic_t *chr = &service->characteristics[i];
        ++index; /* Characteristic declaration. */
        if (index >= tab->num_handle)
        {
            return ESP_ERR_INVALID_SIZE;
        }
        const uint16_t value = tab->handles[index++];
        esp_err_t result = ble_gatt_registry_assign_handle(chr->uuid, value);
        if (result != ESP_OK)
        {
            return result;
        }
        if (chr->properties & (BLE_GATT_REGISTRY_PROP_INDICATE | BLE_GATT_REGISTRY_PROP_NOTIFY))
        {
            if (index >= tab->num_handle)
            {
                return ESP_ERR_INVALID_SIZE;
            }
            s_subscriptions[s_subscription_count++] = (subscription_t)
            {
                .descriptor = tab->handles[index++],
                .value = value,
                .mode = (chr->properties & BLE_GATT_REGISTRY_PROP_INDICATE) ? 2 : 1,
            };
        }
    }
    return esp_ble_gatts_start_service(tab->handles[0]);
}

/* Hold the link lock through activation and persistence so the CoC worker
 * cannot publish a snapshot before the CCCD write commits. */
static esp_err_t _gatt_subscribe(uint16_t conn, uint32_t generation, uint8_t index, bool enabled)
{
    const subscription_t *sub = &s_subscriptions[index];
    const bool network = sub->value != ble_link_gatt_server_tx_handle();
    if (network && enabled)
    {
        const esp_err_t result = ble_stream_subscription(conn, sub->value, generation, true);
        if (result != ESP_OK)
        {
            return result;
        }
    }
    const uint32_t flags = ble_bd_store_subscriptions();
    const uint32_t bit = 1U << index;
    if (ble_bd_store_subscribe(enabled ? flags | bit : flags & ~bit) != ESP_OK)
    {
        if (network && enabled)
        {
            ble_stream_subscription(conn, sub->value, generation, false);
        }
        return ESP_FAIL;
    }
    if (network && !enabled)
    {
        ble_stream_subscription(conn, sub->value, generation, false);
    }
    const ble_gap_manager_event_t event =
    {
        .type = BLE_GAP_MANAGER_EVENT_SUBSCRIBE,
        .identity = { .generation = generation, .conn_handle = conn, .kind = BLE_LINK_OPERATION_SUBSCRIBE },
        .conn_handle = conn,
        .attr_handle = sub->value,
        .subscribed = enabled,
        .notify = enabled && sub->mode == 1,
        .indicate = enabled && sub->mode == 2,
    };
    ble_gap_manager_handle_event(&event);
    if (!network)
    {
        ble_link_service_set_transport_admitted(generation, conn, enabled);
        ble_link_session_set_indications(generation, enabled);
    }
    ble_link_service_wake_owner();
    return ESP_OK;
}

void ble_bd_restore_subscriptions(uint16_t conn, uint32_t generation)
{
    const uint32_t flags = ble_bd_store_subscriptions();
    for (uint8_t i = 0; i < s_subscription_count; ++i)
    {
        if (flags & (1U << i))
        {
            _gatt_subscribe(conn, generation, i, true);
        }
    }
}

static esp_gatt_status_t _cccd(uint16_t conn, uint32_t generation, uint8_t index,
                               ble_gatt_registry_access_context_t *access)
{
    const subscription_t *sub = &s_subscriptions[index];
    if (access->op == BLE_GATT_REGISTRY_OP_READ_CHR)
    {
        access->read_out[0] = ble_gap_manager_is_subscribed(conn, sub->value) ? sub->mode : 0;
        access->read_out[1] = 0;
        *access->read_len = 2;
        return ESP_GATT_OK;
    }
    if (access->write_len != 2)
    {
        return ESP_GATT_INVALID_ATTR_LEN;
    }
    const uint16_t value = access->write_data[0] | (access->write_data[1] << 8);
    if (value != 0 && value != sub->mode)
    {
        return ESP_GATT_CCC_CFG_ERR;
    }
    ble_bd_lock();
    const esp_err_t result = ble_stream_authorized_generation(conn, true) == generation ?
                             _gatt_subscribe(conn, generation, index, value != 0) : ESP_ERR_INVALID_STATE;
    ble_bd_unlock();
    return result == ESP_OK ? ESP_GATT_OK : ESP_GATT_INSUF_RESOURCE;
}

static esp_gatt_status_t _access(uint16_t conn, uint16_t handle, ble_gatt_registry_access_context_t *access)
{
    const uint32_t generation = ble_stream_authorized_generation(conn, true);
    if (!generation)
    {
        return ESP_GATT_INSUF_AUTHENTICATION;
    }
    if (access->offset)
    {
        return ESP_GATT_INVALID_OFFSET;
    }
    if (access->write_len > DEVICE_LINK_V1_MAX_ATT_VALUE_BYTES)
    {
        return ESP_GATT_INVALID_ATTR_LEN;
    }
    for (uint8_t i = 0; i < s_subscription_count; ++i)
    {
        if (handle == s_subscriptions[i].descriptor)
        {
            return _cccd(conn, generation, i, access);
        }
    }
    const ble_gatt_registry_characteristic_t *chr;
    if (ble_gatt_registry_lookup_by_handle(handle, &chr) != ESP_OK)
    {
        return ESP_GATT_INVALID_HANDLE;
    }
    int result = chr->access_cb(conn, handle, access, chr->arg);
    return result < 0 ? ESP_GATT_REQ_NOT_SUPPORTED : (esp_gatt_status_t)result;
}

static void _gatt_respond(uint16_t conn, uint32_t transaction, esp_gatt_status_t status, esp_gatt_rsp_t *response)
{
    if (esp_ble_gatts_send_response(s_interface, conn, transaction, status, response) != ESP_OK)
    {
        ble_bd_response_failed(conn);
    }
}

static void _read(const struct gatts_read_evt_param *request)
{
    esp_gatt_rsp_t response = {0};
    response.attr_value.handle = request->handle;
    ble_gatt_registry_access_context_t access =
    {
        .op = BLE_GATT_REGISTRY_OP_READ_CHR,
        .read_out = response.attr_value.value,
        .read_capacity = sizeof(response.attr_value.value),
        .read_len = &response.attr_value.len,
        .offset = request->offset,
    };
    esp_gatt_status_t status = _access(request->conn_id, request->handle, &access);
    _gatt_respond(request->conn_id, request->trans_id, status, status == ESP_GATT_OK ? &response : NULL);
}

static void _write(const struct gatts_write_evt_param *request)
{
    if (!request->need_rsp)
    {
        /* Bluedroid can forward Write Commands even for request-only values. */
        const ble_gatt_registry_characteristic_t *chr;
        if (ble_gatt_registry_lookup_by_handle(request->handle, &chr) != ESP_OK ||
                !(chr->properties & BLE_GATT_REGISTRY_PROP_WRITE_NO_RESPONSE))
        {
            return;
        }
    }
    ble_gatt_registry_access_context_t access =
    {
        .op = BLE_GATT_REGISTRY_OP_WRITE_CHR,
        .write_data = request->value,
        .write_len = request->len,
        .offset = request->offset,
    };
    esp_gatt_status_t status = request->is_prep ? ESP_GATT_REQ_NOT_SUPPORTED :
                               _access(request->conn_id, request->handle, &access);
    if (request->need_rsp)
    {
        _gatt_respond(request->conn_id, request->trans_id, status, NULL);
    }
}

static void _mtu(uint16_t conn, uint16_t mtu)
{
    ble_gap_manager_snapshot_t snapshot;
    if (ble_gap_manager_get_snapshot(&snapshot) != ESP_OK || !snapshot.connected || snapshot.conn_handle != conn)
    {
        return;
    }
    const uint32_t generation = snapshot.generation;
    const ble_gap_manager_event_t event =
    {
        .type = BLE_GAP_MANAGER_EVENT_MTU,
        .identity = { .generation = generation, .conn_handle = conn, .kind = BLE_LINK_OPERATION_MTU },
        .conn_handle = conn, .mtu = mtu,
    };
    ble_gap_manager_handle_event(&event);
    ble_link_gatt_set_att_mtu(generation, conn, mtu);
    ble_link_session_set_mtu(generation, mtu);
    ble_stream_link_changed(generation);
    ble_link_service_wake_owner();
    LOG_I("MTU=%u", mtu);
}

static void _callback(esp_gatts_cb_event_t event, esp_gatt_if_t interface, esp_ble_gatts_cb_param_t *param)
{
    if (event != ESP_GATTS_REG_EVT && interface != s_interface && interface != ESP_GATT_IF_NONE)
    {
        return;
    }
    switch (event)
    {
    case ESP_GATTS_REG_EVT:
        if (param->reg.status != ESP_GATT_OK)
        {
            ble_bd_profile_ready(ESP_FAIL);
            break;
        }
        s_interface = interface;
        _register_next();
        break;
    case ESP_GATTS_CREAT_ATTR_TAB_EVT:
    {
        const esp_err_t result = _created(&param->add_attr_tab);
        if (result != ESP_OK)
        {
            LOG_E("GATT create service=%u status=%d", s_service_index, param->add_attr_tab.status);
            ble_bd_profile_ready(result);
        }
        break;
    }
    case ESP_GATTS_START_EVT:
        if (param->start.status != ESP_GATT_OK)
        {
            ble_bd_profile_ready(ESP_FAIL);
            break;
        }
        ++s_service_index;
        _register_next();
        break;
    case ESP_GATTS_CONNECT_EVT:
        ble_bd_connected(&param->connect);
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        ble_bd_disconnected(&param->disconnect);
        break;
    case ESP_GATTS_MTU_EVT:
        _mtu(param->mtu.conn_id, param->mtu.mtu);
        break;
    case ESP_GATTS_READ_EVT:
        _read(&param->read);
        break;
    case ESP_GATTS_WRITE_EVT:
        _write(&param->write);
        break;
    case ESP_GATTS_EXEC_WRITE_EVT:
        _gatt_respond(param->exec_write.conn_id, param->exec_write.trans_id, ESP_GATT_REQ_NOT_SUPPORTED, NULL);
        break;
    case ESP_GATTS_CONF_EVT:
        ble_bd_confirmed(&param->conf);
        break;
    default:
        break;
    }
}

esp_err_t ble_bd_gatt_init(void)
{
    s_service_index = 0;
    s_subscription_count = 0;
    s_interface = ESP_GATT_IF_NONE;
    ble_gatt_registry_clear_handles();
    esp_err_t result = esp_ble_gatt_set_local_mtu(BLE_LINK_GATT_ATT_MTU_MAX);
    if (result == ESP_OK)
    {
        result = esp_ble_gatts_register_callback(_callback);
    }
    return result == ESP_OK ? esp_ble_gatts_app_register(0) : result;
}

esp_err_t ble_bd_send(uint16_t conn, uint16_t attr, const uint8_t *bytes, size_t length, bool confirm)
{
    if (!ble_stream_authorized_generation(conn, false) ||
            !ble_gap_manager_is_subscribed_kind(conn, attr, !confirm))
    {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_ble_gatts_send_indicate(s_interface, conn, attr, length, (uint8_t *)bytes, confirm);
}

uint16_t ble_stream_att_mtu(uint16_t handle)
{
    ble_gap_manager_snapshot_t snapshot;
    return ble_gap_manager_get_snapshot(&snapshot) == ESP_OK && snapshot.connected &&
           handle == snapshot.conn_handle ? snapshot.mtu : 0;
}

esp_err_t ble_bd_service_changed(esp_bd_addr_t peer)
{
    return esp_ble_gatts_send_service_change_indication(s_interface, peer);
}
