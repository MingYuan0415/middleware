#define DBG_TAG "ble_bd_store"
#include "mt_log.h"

#include "ble_bluedroid_store.h"
#include "ble_link_service.h"
#include "ble_revoke_journal.h"
#include "ble_stream.h"
#include "nv_storage.h"
#include "nvs.h"
#include "psa/crypto.h"

#include <stdatomic.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define PHONE_KEY "ble.phone"
#define REPAIR_KEY "ble.repair"
#define NIMBLE_STORE "nimble_bond"
#define KEY_AUTHENTICATED 0x04U /* Bluedroid SMP_SEC_AUTHENTICATED */

typedef struct phone_record
{
    uint8_t version;
    uint8_t address_type;
    esp_bd_addr_t identity;
    uint8_t key_digest[32];
    uint32_t subscriptions;
} phone_record_t;

static phone_record_t s_phone;
static esp_bd_addr_t s_address;
static atomic_bool s_repair;
static SemaphoreHandle_t s_removed;
static StaticSemaphore_t s_removed_buffer;
static esp_bd_addr_t s_removing;
static esp_bt_status_t s_remove_status;

static esp_err_t _erase(const char *key)
{
    esp_err_t result = nv_storage_erase_key(key);
    return result == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : result;
}

static esp_err_t _migrate_nimble(void)
{
    nvs_handle_t store;
    esp_err_t result = nvs_open(NIMBLE_STORE, NVS_READONLY, &store);
    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        return ESP_OK;
    }
    if (result != ESP_OK)
    {
        return result;
    }
    /* MAX_BONDS was one. An IRK alone also exists on a never-paired board. */
    size_t size;
    result = nvs_get_blob(store, "peer_sec_1", NULL, &size);
    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        result = nvs_get_blob(store, "our_sec_1", NULL, &size);
    }
    nvs_close(store);
    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        return ESP_OK;
    }
    if (result == ESP_OK)
    {
        result = ble_revoke_journal_begin();
    }
    if (result == ESP_OK)
    {
        result = nv_storage_set_u8(REPAIR_KEY, 1);
    }
    if (result == ESP_OK)
    {
        result = nvs_open(NIMBLE_STORE, NVS_READWRITE, &store);
    }
    if (result != ESP_OK)
    {
        return result;
    }
    result = nvs_erase_all(store);
    if (result == ESP_OK)
    {
        result = nvs_commit(store);
    }
    nvs_close(store);
    return result;
}

static bool _same(const uint8_t *a, const uint8_t *b)
{
    return memcmp(a, b, ESP_BD_ADDR_LEN) == 0;
}

static bool _verified(const esp_ble_bond_dev_t *device, phone_record_t *record)
{
    const esp_ble_bond_key_info_t *key = &device->bond_key;
    const esp_ble_penc_keys_t *enc = &key->penc_key;
    const uint8_t mask = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    const uint8_t zero[16] = {0};
    if ((key->key_mask & mask) != mask || enc->key_size != 16 ||
            enc->sec_level != KEY_AUTHENTICATED || enc->ediv ||
            memcmp(enc->rand, zero, sizeof(enc->rand)) ||
            !memcmp(enc->ltk, zero, sizeof(enc->ltk)) ||
            !memcmp(key->pid_key.irk, zero, sizeof(key->pid_key.irk)))
    {
        return false;
    }
    /* A replacement key under a previously accepted address needs its own
     * Numeric Comparison. Never duplicate the LTK in application storage. */
    size_t length;
    record->version = 1;
    record->address_type = key->pid_key.addr_type;
    memcpy(record->identity, key->pid_key.static_addr, ESP_BD_ADDR_LEN);
    return psa_hash_compute(PSA_ALG_SHA_256, enc->ltk, sizeof(enc->ltk),
                            record->key_digest, sizeof(record->key_digest), &length) == PSA_SUCCESS &&
           length == sizeof(record->key_digest);
}

static bool _matches_record(const esp_ble_bond_dev_t *device)
{
    phone_record_t candidate = { .subscriptions = s_phone.subscriptions };
    return s_phone.version && _verified(device, &candidate) &&
           memcmp(&candidate, &s_phone, sizeof(candidate)) == 0;
}

void ble_bd_store_removed(const esp_ble_gap_cb_param_t *param)
{
    if (s_removed && _same(s_removing, param->remove_bond_dev_cmpl.bd_addr))
    {
        s_remove_status = param->remove_bond_dev_cmpl.status;
        xSemaphoreGive(s_removed);
    }
}

/* Only the startup owner or the port worker can sweep, with admission closed.
 * The public LE API leaves the BR/EDR link keys in the shared store intact. */
static esp_err_t _sweep(bool *kept)
{
    esp_ble_bond_dev_t devices[CONFIG_BT_SMP_MAX_BONDS] = {0};
    int count = esp_ble_get_bond_device_num();
    if (count < 0 || count > CONFIG_BT_SMP_MAX_BONDS)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (count && esp_ble_get_bond_device_list(&count, devices) != ESP_OK)
    {
        return ESP_FAIL;
    }
    *kept = false;
    for (int i = 0; i < count; ++i)
    {
        if (!*kept && _matches_record(&devices[i]))
        {
            *kept = true;
            memcpy(s_address, devices[i].bd_addr, ESP_BD_ADDR_LEN);
            continue;
        }
        xSemaphoreTake(s_removed, 0);
        memcpy(s_removing, devices[i].bd_addr, ESP_BD_ADDR_LEN);
        esp_err_t result = esp_ble_remove_bond_device(s_removing);
        if (result != ESP_OK)
        {
            return result;
        }
        if (xSemaphoreTake(s_removed, pdMS_TO_TICKS(2500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        if (s_remove_status != ESP_BT_STATUS_SUCCESS)
        {
            return ESP_FAIL;
        }
    }
    return esp_ble_get_bond_device_num() == (*kept ? 1 : 0) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t _clear_phone(bool sweep)
{
    esp_err_t result = ble_revoke_journal_begin();
    if (result == ESP_OK)
    {
        result = _erase(PHONE_KEY);
    }
    if (result == ESP_OK)
    {
        memset(&s_phone, 0, sizeof(s_phone));
        ble_stream_binding_release();
        if (sweep)
        {
            bool kept;
            result = _sweep(&kept);
        }
    }
    if (result == ESP_OK)
    {
        result = ble_stream_binding_clear();
    }
    if (result == ESP_OK)
    {
        result = ble_link_service_clear_bound_location();
    }
    return result == ESP_OK ? ble_revoke_journal_end() : result;
}

esp_err_t ble_bd_store_clear(void)
{
    return _clear_phone(true);
}

static void _clear_repair_marker(void)
{
    if (atomic_load(&s_repair) && _erase(REPAIR_KEY) == ESP_OK)
    {
        atomic_store(&s_repair, false);
    }
}

static esp_err_t _audit(void)
{
    bool kept;
    esp_err_t result = _sweep(&kept);
    if (result != ESP_OK)
    {
        return result;
    }
    if (kept)
    {
        /* Retry a marker erase interrupted after the phone record committed. */
        _clear_repair_marker();
        return ESP_OK;
    }
    if (!s_phone.version)
    {
        /* A fresh stream ID may have been written just before power loss
         * or a failed phone record commit. */
        ble_stream_binding_release();
        return ble_stream_binding_clear();
    }
    LOG_W("verified phone key missing");
    result = nv_storage_set_u8(REPAIR_KEY, 1);
    if (result != ESP_OK)
    {
        return result;
    }
    atomic_store(&s_repair, true);
    return _clear_phone(false);
}

esp_err_t ble_bd_store_cleanup(void)
{
    /* A prior attempt may have erased the phone before a dependent record
     * failed. Its journal stays authoritative until the whole clear commits. */
    bool pending;
    esp_err_t result = ble_revoke_journal_pending(&pending);
    if (result != ESP_OK)
    {
        return result;
    }
    return pending ? ble_bd_store_clear() : _audit();
}

esp_err_t ble_bd_store_reset(void)
{
    esp_err_t result = _erase(REPAIR_KEY);
    if (result == ESP_OK)
    {
        atomic_store(&s_repair, false);
        result = ble_bd_store_clear();
    }
    return result;
}

esp_err_t ble_bd_store_init(void)
{
    memset(&s_phone, 0, sizeof(s_phone));
    if (!s_removed)
    {
        s_removed = xSemaphoreCreateBinaryStatic(&s_removed_buffer);
    }
    esp_err_t result = _migrate_nimble();
    if (result != ESP_OK)
    {
        return result;
    }
    uint8_t repair = 0;
    result = nv_storage_get_u8(REPAIR_KEY, &repair);
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND)
    {
        return result;
    }
    atomic_store(&s_repair, repair != 0);
    bool pending;
    result = ble_revoke_journal_pending(&pending);
    if (result != ESP_OK)
    {
        return result;
    }
    if (pending)
    {
        return ble_bd_store_clear();
    }
    size_t size = sizeof(s_phone);
    result = nv_storage_get_blob(PHONE_KEY, &s_phone, &size);
    if (result == ESP_OK && (size != sizeof(s_phone) || s_phone.version != 1))
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (result != ESP_OK && result != ESP_ERR_NVS_NOT_FOUND)
    {
        return result;
    }
    result = _audit();
    if (result == ESP_OK && ble_bd_store_bound())
    {
        ble_stream_binding_commit(false);
    }
    return result;
}

bool ble_bd_store_bound(void)
{
    return s_phone.version == 1;
}

bool ble_bd_repair_needed(void)
{
    return atomic_load(&s_repair);
}

bool ble_bd_store_matches(const uint8_t address[6])
{
    return ble_bd_store_bound() && (_same(address, s_address) || _same(address, s_phone.identity));
}

esp_err_t ble_bd_store_verify(const esp_ble_auth_cmpl_t *auth, bool fresh)
{
    esp_ble_bond_dev_t device = {0};
    int count = 1;
    if (esp_ble_get_bond_device_num() != 1 ||
            esp_ble_get_bond_device_list(&count, &device) != ESP_OK || count != 1 ||
            (!_same(auth->bd_addr, device.bd_addr) && !_same(auth->bd_addr, device.bond_key.pid_key.static_addr)))
    {
        return ESP_ERR_NOT_FOUND;
    }
    if (!fresh)
    {
        return _matches_record(&device) ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    phone_record_t record = {0};
    if (s_phone.version || (auth->auth_mode & ESP_LE_AUTH_REQ_SC_MITM_BOND) != ESP_LE_AUTH_REQ_SC_MITM_BOND ||
            !_verified(&device, &record))
    {
        return ESP_ERR_INVALID_STATE;
    }
    ble_stream_binding_commit(true);
    if (!ble_stream_binding_id())
    {
        return ESP_FAIL;
    }
    esp_err_t result = nv_storage_set_blob(PHONE_KEY, &record, sizeof(record));
    if (result == ESP_OK)
    {
        s_phone = record;
        memcpy(s_address, device.bd_addr, ESP_BD_ADDR_LEN);
        _clear_repair_marker();
    }
    return result;
}

uint32_t ble_bd_store_subscriptions(void)
{
    return s_phone.subscriptions;
}

esp_err_t ble_bd_store_subscribe(uint32_t flags)
{
    if (s_phone.subscriptions == flags)
    {
        return ESP_OK;
    }
    phone_record_t record = s_phone;
    record.subscriptions = flags;
    esp_err_t result = nv_storage_set_blob(PHONE_KEY, &record, sizeof(record));
    if (result == ESP_OK)
    {
        s_phone = record;
    }
    return result;
}
