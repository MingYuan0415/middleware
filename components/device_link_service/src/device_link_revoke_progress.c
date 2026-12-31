#define DBG_TAG "device_link_revoke"
#include "mt_log.h"

#include "device_link_revoke_progress.h"

#include "ble_revoke_journal.h"

esp_err_t device_link_revoke_progress(esp_err_t (*revoke_binding)(void))
{
    esp_err_t result = revoke_binding();

    if (result != ESP_OK)
    {
        return result;
    }
    bool pending = false;

    result = ble_revoke_journal_pending(&pending);
    if (result != ESP_OK)
    {
        return result;
    }
    return pending ? ESP_ERR_NOT_FINISHED : ESP_OK;
}
