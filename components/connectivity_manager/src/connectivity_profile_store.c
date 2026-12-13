#include "connectivity_profile_store.h"

#include <string.h>

#include "nv_storage.h"
#include "nvs.h"
#include "wifi_service.h"

#define CONNECTIVITY_MANAGER_PROFILE_KEY    "wifi_profile"
#define CONNECTIVITY_MANAGER_PROFILE_MAGIC  UINT32_C(0x57465031)
#define CONNECTIVITY_MANAGER_PROFILE_VERSION UINT16_C(6)

_Static_assert(sizeof(manager_profile_t) == 544U,
               "Wi-Fi profile v6 record size changed");
_Static_assert(CONNECTIVITY_MANAGER_MAX_PROFILES ==
               CONNECTIVITY_MANAGER_PERSISTED_PROFILES,
               "the in-RAM list and the persisted record share one width");

static bool _manager_bytes_are_zero(const uint8_t *data, size_t size)
{
    for (size_t index = 0U; index < size; ++index)
    {
        if (data[index] != 0U)
        {
            return false;
        }
    }
    return true;
}

bool connectivity_profile_credentials_valid(
    const char *ssid, size_t ssid_length,
    const char *password, size_t password_length,
    connectivity_manager_security_t security)
{
    wifi_service_security_t wifi_security;

    switch (security)
    {
    case CONNECTIVITY_MANAGER_SECURITY_OPEN:
        wifi_security = WIFI_SERVICE_SECURITY_OPEN;
        break;
    case CONNECTIVITY_MANAGER_SECURITY_PERSONAL:
        wifi_security = WIFI_SERVICE_SECURITY_PERSONAL;
        break;
    default:
        return false;
    }
    const wifi_service_credentials_t credentials =
    {
        .ssid = ssid,
        .ssid_length = ssid_length,
        .password = password,
        .password_length = password_length,
        .security = wifi_security,
    };

    return wifi_service_credentials_valid(&credentials);
}

static bool _manager_entry_valid(const manager_profile_entry_t *entry)
{
    const size_t ssid_length = entry->ssid_length;
    const size_t password_length = entry->password_length;
    if (ssid_length == 0U || ssid_length > sizeof(entry->ssid) ||
            password_length > CONNECTIVITY_MANAGER_PASSWORD_MAX_BYTES ||
            entry->reserved != 0U ||
            !_manager_bytes_are_zero(entry->trailing_reserved, sizeof(entry->trailing_reserved)) ||
            !connectivity_profile_credentials_valid(
                (const char *)entry->ssid, ssid_length,
                (const char *)entry->password, password_length,
                (connectivity_manager_security_t)entry->security))
    {
        return false;
    }
    return _manager_bytes_are_zero(entry->ssid + ssid_length,
                                   sizeof(entry->ssid) - ssid_length) &&
           _manager_bytes_are_zero(entry->password + password_length,
                                   sizeof(entry->password) - password_length);
}

static bool _manager_profile_valid(const manager_profile_t *profile)
{
    if (profile->magic != CONNECTIVITY_MANAGER_PROFILE_MAGIC ||
            profile->version != CONNECTIVITY_MANAGER_PROFILE_VERSION ||
            profile->profile_revision == 0U ||
            profile->wifi_enabled > 1U ||
            profile->count > CONNECTIVITY_MANAGER_PERSISTED_PROFILES ||
            !_manager_bytes_are_zero(profile->reserved,
                                     sizeof(profile->reserved)))
    {
        return false;
    }
    if (profile->count == 0U)
    {
        return profile->active_index == CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
    }
    if (profile->active_index >= profile->count)
    {
        return false;
    }
    for (size_t index = 0U; index < CONNECTIVITY_MANAGER_PERSISTED_PROFILES;
            ++index)
    {
        const manager_profile_entry_t *entry = &profile->entries[index];
        const bool occupied = index < profile->count;

        if (occupied != _manager_entry_valid(entry))
        {
            return false;
        }
    }
    return true;
}

esp_err_t connectivity_profile_read(manager_profile_t *record)
{
    size_t size = sizeof(*record);
    esp_err_t err = nv_storage_get_blob(CONNECTIVITY_MANAGER_PROFILE_KEY, record, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND)
    {
        memset(record, 0, sizeof(*record));
        record->active_index = CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_SIZE
#ifdef ESP_ERR_NVS_INVALID_LENGTH
            || err == ESP_ERR_NVS_INVALID_LENGTH
#endif
            || (err == ESP_OK && (size != sizeof(*record) || !_manager_profile_valid(record))))
    {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

esp_err_t connectivity_profile_write(const manager_profile_entry_t *entries, uint8_t count,
                                     uint8_t active_index, uint8_t enabled, uint64_t revision)
{
    if (count > CONNECTIVITY_MANAGER_MAX_PROFILES || revision == 0U ||
            (count > 0U && active_index >= count))
    {
        return ESP_ERR_INVALID_ARG;
    }
    manager_profile_t record;
    memset(&record, 0, sizeof(record));
    record.magic = CONNECTIVITY_MANAGER_PROFILE_MAGIC;
    record.version = CONNECTIVITY_MANAGER_PROFILE_VERSION;
    record.count = count;
    record.active_index = count == 0U ? CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE : active_index;
    record.wifi_enabled = enabled;
    record.profile_revision = revision;
    memcpy(record.entries, entries, count * sizeof(*entries));
    const esp_err_t err = nv_storage_set_blob(CONNECTIVITY_MANAGER_PROFILE_KEY, &record,
        sizeof(record));
    _manager_secure_zero(&record, sizeof(record));
    return err;
}

esp_err_t connectivity_profile_erase(void)
{
    const esp_err_t err = nv_storage_erase_key(CONNECTIVITY_MANAGER_PROFILE_KEY);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}
