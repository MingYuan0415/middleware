#define DBG_TAG "ble_nimble_gatt"
#include "mt_log.h"

#include "ble_nimble_gatt_database.h"

#include <string.h>

#include "ble_gatt_registry.h"
#include "ble_link_gatt.h"
#include "esp_attr.h"

void ble_nimble_gatt_handle_registered(
    struct ble_gatt_register_ctxt *context, void *arg)
{
    (void)arg;
    if (context->op == BLE_GATT_REGISTER_OP_CHR &&
            context->chr.chr_def->uuid->type == BLE_UUID_TYPE_128)
    {
        const uint8_t *uuid_flat =
            ((const ble_uuid128_t *)context->chr.chr_def->uuid)->value;
        const esp_err_t result = ble_gatt_registry_assign_handle(
                                     uuid_flat, context->chr.val_handle);

        if (result != ESP_OK)
        {
            LOG_W("handle assignment failed result=%d", result);
        }
    }
    ble_link_gatt_update_handles();
}

esp_err_t ble_nimble_gatt_database_register(ble_gatt_access_fn *access)
{
    /* The host retains these descriptions for the lifetime of the database. */
    static EXT_RAM_BSS_ATTR struct ble_gatt_svc_def services[
            BLE_GATT_REGISTRY_MAX_SERVICES + 1];
    static EXT_RAM_BSS_ATTR struct ble_gatt_chr_def characteristics[
            BLE_GATT_REGISTRY_MAX_CHARACTERISTICS +
            BLE_GATT_REGISTRY_MAX_SERVICES];
    static EXT_RAM_BSS_ATTR ble_uuid128_t service_uuids[BLE_GATT_REGISTRY_MAX_SERVICES];
    static EXT_RAM_BSS_ATTR ble_uuid128_t characteristic_uuids[
        BLE_GATT_REGISTRY_MAX_CHARACTERISTICS];
    size_t service_count = 0U;
    size_t characteristic_cursor = 0U;
    size_t definition_cursor = 0U;

    ble_gatt_registry_clear_handles();
    for (;;)
    {
        const ble_gatt_registry_service_t *service = NULL;

        if (ble_gatt_registry_get_service(service_count, &service) != ESP_OK)
        {
            break;
        }
        services[service_count].type = BLE_GATT_SVC_TYPE_PRIMARY;
        memcpy(service_uuids[service_count].value, service->uuid, 16U);
        service_uuids[service_count].u.type = BLE_UUID_TYPE_128;
        services[service_count].uuid = &service_uuids[service_count].u;

        for (size_t index = 0U; index < service->characteristic_count; ++index)
        {
            const ble_gatt_registry_characteristic_t *characteristic = NULL;

            if (ble_gatt_registry_get_characteristic(
                        characteristic_cursor + index, &characteristic) != ESP_OK)
            {
                return ESP_FAIL;
            }
            struct ble_gatt_chr_def *definition =
                    &characteristics[definition_cursor + index];

            memcpy(characteristic_uuids[characteristic_cursor + index].value,
                   characteristic->uuid, 16U);
            characteristic_uuids[characteristic_cursor + index].u.type =
                BLE_UUID_TYPE_128;
            definition->uuid =
                &characteristic_uuids[characteristic_cursor + index].u;
            definition->access_cb = access;
            definition->arg = NULL;
            definition->flags = 0;
            if (characteristic->properties & BLE_GATT_REGISTRY_PROP_READ)
            {
                definition->flags |= BLE_GATT_CHR_F_READ;
                if (ble_gatt_registry_admission_requires_encryption(
                            characteristic->read_admission))
                {
                    definition->flags |= BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_READ_AUTHEN;
                    definition->min_key_size = 16;
                }
            }
            if (characteristic->properties & BLE_GATT_REGISTRY_PROP_WRITE)
            {
                definition->flags |= BLE_GATT_CHR_F_WRITE;
            }
            if (characteristic->properties &
                    BLE_GATT_REGISTRY_PROP_WRITE_NO_RESPONSE)
            {
                definition->flags |= BLE_GATT_CHR_F_WRITE_NO_RSP;
            }
            if ((characteristic->properties &
                    (BLE_GATT_REGISTRY_PROP_WRITE |
                     BLE_GATT_REGISTRY_PROP_WRITE_NO_RESPONSE)) != 0U &&
                    ble_gatt_registry_admission_requires_encryption(
                        characteristic->write_admission))
            {
                definition->flags |= BLE_GATT_CHR_F_WRITE_ENC |
                                     BLE_GATT_CHR_F_WRITE_AUTHEN;
            }
            if (characteristic->properties & BLE_GATT_REGISTRY_PROP_NOTIFY)
            {
                definition->flags |= BLE_GATT_CHR_F_NOTIFY;
            }
            if (characteristic->properties & BLE_GATT_REGISTRY_PROP_INDICATE)
            {
                definition->flags |= BLE_GATT_CHR_F_INDICATE;
            }
            if ((characteristic->properties &
                    (BLE_GATT_REGISTRY_PROP_NOTIFY |
                     BLE_GATT_REGISTRY_PROP_INDICATE)) != 0U &&
                    ble_gatt_registry_admission_requires_encryption(
                        characteristic->tx_admission))
            {
                definition->flags |= BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC |
                                     BLE_GATT_CHR_F_NOTIFY_INDICATE_AUTHEN;
            }
        }
        characteristics[definition_cursor +
                        service->characteristic_count].uuid = NULL;
        services[service_count].characteristics =
            &characteristics[definition_cursor];
        characteristic_cursor += service->characteristic_count;
        definition_cursor += service->characteristic_count + 1U;
        service_count++;
    }
    services[service_count].type = 0;
    services[service_count].uuid = NULL;
    services[service_count].characteristics = NULL;

    int result = ble_gatts_count_cfg(services);
    if (result != 0)
    {
        return ESP_FAIL;
    }
    result = ble_gatts_add_svcs(services);
    if (result != 0)
    {
        return ESP_FAIL;
    }
    return ESP_OK;
}
