#include <assert.h>
#include <string.h>

#include "ble_bluedroid_store.h"
#include "ble_revoke_journal.h"
#include "nv_storage.h"
#include "ble_link_service.h"
#include "ble_stream.h"
#include "nvs.h"

static const char *s_legacy;
static unsigned s_erases;
static unsigned s_commits;

esp_err_t nvs_open(const char *name, nvs_open_mode_t mode, nvs_handle_t *handle)
{
    assert(!strcmp(name, "nimble_bond"));
    if (!s_legacy)
    {
        assert(mode == NVS_READONLY);
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *handle = mode;
    return ESP_OK;
}

esp_err_t nvs_get_blob(nvs_handle_t handle, const char *key, void *out, size_t *size)
{
    assert(handle == NVS_READONLY && !out);
    *size = 16;
    return !strcmp(key, s_legacy) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_erase_all(nvs_handle_t handle)
{
    bool pending;
    uint8_t repair;
    assert(handle == NVS_READWRITE && s_legacy);
    assert(ble_revoke_journal_pending(&pending) == ESP_OK && pending);
    assert(nv_storage_get_u8("ble.repair", &repair) == ESP_OK && repair);
    ++s_erases;
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t handle)
{
    assert(handle == NVS_READWRITE && s_erases == s_commits + 1);
    s_legacy = NULL;
    ++s_commits;
    return ESP_OK;
}

void nvs_close(nvs_handle_t handle)
{
    (void)handle;
}

static esp_ble_bond_dev_t s_bonds[4];
static int s_bond_count, s_remove_count;
static esp_err_t s_link_clear_result;
static int s_link_clear_calls;
static uint8_t s_binding_id[16] = {1};
static int s_binding_release_calls, s_binding_commit_calls, s_binding_clear_calls;

int esp_ble_get_bond_device_num(void)
{
    return s_bond_count;
}

esp_err_t esp_ble_get_bond_device_list(int *count, esp_ble_bond_dev_t *devices)
{
    assert(count && devices && *count >= s_bond_count);
    memcpy(devices, s_bonds, (size_t)s_bond_count * sizeof(s_bonds[0]));
    *count = s_bond_count;
    return ESP_OK;
}

esp_err_t esp_ble_remove_bond_device(esp_bd_addr_t address)
{
    for (int i = 0; i < s_bond_count; ++i)
    {
        if (memcmp(s_bonds[i].bd_addr, address, ESP_BD_ADDR_LEN) == 0)
        {
            s_bonds[i] = s_bonds[--s_bond_count];
            ++s_remove_count;
            esp_ble_gap_cb_param_t param = {0};
            memcpy(param.remove_bond_dev_cmpl.bd_addr, address, ESP_BD_ADDR_LEN);
            param.remove_bond_dev_cmpl.status = ESP_BT_STATUS_SUCCESS;
            ble_bd_store_removed(&param);
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

esp_err_t ble_link_service_clear_bound_location(void)
{
    s_link_clear_calls++;
    return s_link_clear_result;
}

void ble_stream_binding_release(void)
{
    s_binding_release_calls++;
}

void ble_stream_binding_commit(bool fresh)
{
    (void)fresh;
    s_binding_commit_calls++;
}

const uint8_t *ble_stream_binding_id(void)
{
    return s_binding_id;
}

esp_err_t ble_stream_binding_clear(void)
{
    s_binding_clear_calls++;
    return ESP_OK;
}

static void _make_bond(esp_ble_bond_dev_t *d, const uint8_t addr[6])
{
    memset(d, 0, sizeof(*d));
    memcpy(d->bd_addr, addr, ESP_BD_ADDR_LEN);
    d->bond_key.key_mask = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    memset(d->bond_key.penc_key.ltk, 0x11, sizeof(d->bond_key.penc_key.ltk));
    d->bond_key.penc_key.key_size = 16;
    d->bond_key.penc_key.sec_level = 4;
    memset(d->bond_key.pid_key.irk, 0x22, sizeof(d->bond_key.pid_key.irk));
    memcpy(d->bond_key.pid_key.static_addr, addr, ESP_BD_ADDR_LEN);
}

static void _make_auth(esp_ble_auth_cmpl_t *a, const uint8_t addr[6], uint8_t mode)
{
    memset(a, 0, sizeof(*a));
    memcpy(a->bd_addr, addr, ESP_BD_ADDR_LEN);
    a->auth_mode = mode;
}

static void _set_bonds(const esp_ble_bond_dev_t *list, int n)
{
    memcpy(s_bonds, list, (size_t)n * sizeof(list[0]));
    s_bond_count = n;
}

int main(void)
{
    const uint8_t A[6] = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6};
    const uint8_t B[6] = {0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6};
    esp_ble_auth_cmpl_t auth, bad;
    esp_ble_bond_dev_t d;
    bool pending;

    nv_storage_fake_reset();
    assert(ble_bd_store_init() == ESP_OK);
    assert(!ble_bd_store_bound() && !ble_bd_repair_needed());
    assert(ble_revoke_journal_pending(&pending) == ESP_OK && !pending);
    s_legacy = "local_irk";
    assert(ble_bd_store_init() == ESP_OK && !ble_bd_repair_needed());
    assert(!s_erases);

    const char *keys[] = {"peer_sec_1", "our_sec_1"};
    for (unsigned i = 0; i < 2; ++i)
    {
        s_legacy = keys[i];
        assert(ble_bd_store_init() == ESP_OK && ble_bd_repair_needed());
        assert(!ble_bd_store_bound() && s_erases == i + 1 && s_commits == i + 1);
        assert(ble_bd_store_init() == ESP_OK && ble_bd_repair_needed());
        assert(ble_revoke_journal_pending(&pending) == ESP_OK && !pending);
    }
    _make_auth(&auth, A, ESP_LE_AUTH_REQ_SC_MITM_BOND);
    _make_bond(&d, A);
    d.bond_key.penc_key.key_size = 15;
    _set_bonds(&d, 1);
    assert(ble_bd_store_verify(&auth, true) != ESP_OK && !ble_bd_store_bound());

    _make_bond(&d, A);
    d.bond_key.penc_key.sec_level = 0;
    _set_bonds(&d, 1);
    assert(ble_bd_store_verify(&auth, true) != ESP_OK && !ble_bd_store_bound());

    _make_bond(&d, A);
    _set_bonds(&d, 1);
    bad = auth;
    bad.auth_mode = 0;
    assert(ble_bd_store_verify(&bad, true) != ESP_OK && !ble_bd_store_bound());

    int clears = s_binding_clear_calls;
    nv_storage_fake_fail_next_write();
    assert(ble_bd_store_verify(&auth, true) == ESP_FAIL);
    assert(!ble_bd_store_bound() && ble_bd_repair_needed());
    assert(ble_bd_store_cleanup() == ESP_OK && !s_bond_count);
    assert(s_binding_clear_calls == clears + 1);

    _set_bonds(&d, 1);
    assert(ble_bd_store_verify(&auth, true) == ESP_OK);
    assert(ble_bd_store_bound() && ble_bd_store_matches(A) && !ble_bd_store_matches(B));
    assert(!ble_bd_repair_needed());

    assert(ble_bd_store_subscribe(0x5U) == ESP_OK);
    nv_storage_fake_fail_next_write();
    assert(ble_bd_store_subscribe(0U) != ESP_OK);
    assert(ble_bd_store_subscriptions() == 0x5U);
    /* Simulate losing power just before the upgrade marker was erased. */
    assert(nv_storage_set_u8("ble.repair", 1) == ESP_OK);
    assert(ble_bd_store_init() == ESP_OK && !ble_bd_repair_needed());
    assert(ble_bd_store_verify(&auth, false) == ESP_OK);
    assert(ble_bd_store_subscriptions() == 0x5U);

    /* An extra SDK entry is swept while the committed phone survives. */
    int removed = s_remove_count;
    esp_ble_bond_dev_t two[2];
    _make_bond(&two[0], A);
    _make_bond(&two[1], B);
    _set_bonds(two, 2);
    esp_ble_auth_cmpl_t auth_b;
    _make_auth(&auth_b, B, ESP_LE_AUTH_REQ_SC_MITM_BOND);
    assert(ble_bd_store_verify(&auth_b, false) != ESP_OK);
    assert(ble_bd_store_cleanup() == ESP_OK && s_remove_count == removed + 1);
    assert(s_bond_count == 1 && ble_bd_store_verify(&auth, false) == ESP_OK);

    /* Replacing key material requires a new confirmation. */
    _make_bond(&d, A);
    d.bond_key.penc_key.ltk[0] ^= 0xFF;
    _set_bonds(&d, 1);
    assert(ble_bd_store_verify(&auth, false) != ESP_OK);
    assert(ble_bd_store_cleanup() == ESP_OK);
    assert(s_remove_count == removed + 2 && s_bond_count == 0);
    assert(ble_bd_repair_needed());
    assert(ble_bd_store_init() == ESP_OK && ble_bd_repair_needed());

    /* Successful fresh pairing clears repair. */
    _make_bond(&d, A);
    _set_bonds(&d, 1);
    assert(ble_bd_store_verify(&auth, true) == ESP_OK && !ble_bd_repair_needed());

    /* Missing-key link clear failure leaves journal pending; cleanup retries. */
    s_link_clear_result = ESP_FAIL;
    s_bond_count = 0;
    assert(ble_bd_store_cleanup() == ESP_FAIL);
    assert(s_link_clear_calls >= 1 && !ble_bd_store_bound());
    assert(ble_revoke_journal_pending(&pending) == ESP_OK && pending);
    s_link_clear_result = ESP_OK;
    int before = s_link_clear_calls;
    assert(ble_bd_store_cleanup() == ESP_OK);
    assert(s_link_clear_calls > before);
    assert(ble_revoke_journal_pending(&pending) == ESP_OK && !pending);
    assert(ble_bd_repair_needed());
    assert(s_binding_commit_calls >= 3 && s_binding_release_calls == s_binding_clear_calls);

    assert(ble_bd_store_reset() == ESP_OK);
    assert(!ble_bd_repair_needed());
    assert(ble_revoke_journal_pending(&pending) == ESP_OK && !pending);

    return 0;
}
