#include "ble_stream.h"

#include "esp_random.h"
#include "nv_storage.h"
#include "nvs.h"

#define BINDING_KEY "ble.stream.id"

esp_err_t ble_stream_binding_clear(void)
{
    const esp_err_t result = nv_storage_erase_key(BINDING_KEY);

    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}

esp_err_t ble_stream_binding_load(bool fresh, uint8_t id[16], bool *created)
{
    *created = false;
    if (!fresh)
    {
        size_t size = 16;
        esp_err_t result = nv_storage_get_blob(BINDING_KEY, id, &size);

        if (result == ESP_OK)
        {
            return size == 16 ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
        }
        if (result != ESP_ERR_NVS_NOT_FOUND)
        {
            return result;
        }
    }

    /* The product admits one committed bond. Never publish a volatile ID. */
    esp_fill_random(id, 16);
    const esp_err_t result = nv_storage_set_blob(BINDING_KEY, id, 16);

    *created = result == ESP_OK;
    return result;
}
