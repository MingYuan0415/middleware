#include "music_service_internal.h"

#include "nv_storage.h"
#include "nvs.h"

esp_err_t music_service_reset_persisted_state(void)
{
    if (s_music.initialized)
    {
        return music_net_erase_credential();
    }

    const esp_err_t result = nv_storage_erase_key(MUSIC_CREDENTIAL_KEY);
    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}
