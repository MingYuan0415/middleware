#ifndef __CONNECTIVITY_PROFILE_STORE_H__
#define __CONNECTIVITY_PROFILE_STORE_H__

#include "connectivity_manager.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE UINT8_MAX

/* The on-flash record always reserves five entry slots and one active index, so
 * a record written by a build with more profiles stays structurally readable. */
#define CONNECTIVITY_MANAGER_PERSISTED_PROFILES 5U

typedef struct manager_profile_entry
{
    uint8_t security;
    uint8_t ssid_length;
    uint8_t password_length;
    uint8_t reserved;
    uint8_t ssid[CONNECTIVITY_MANAGER_SSID_MAX_BYTES];
    uint8_t password[CONNECTIVITY_MANAGER_PASSWORD_MAX_BYTES + 1U];
    uint8_t trailing_reserved[2];
} manager_profile_entry_t;

typedef struct manager_profile
{
    uint32_t magic;
    uint16_t version;
    uint8_t count;
    uint8_t active_index;
    uint8_t wifi_enabled;
    uint8_t reserved[3];
    uint64_t profile_revision;
    manager_profile_entry_t
    entries[CONNECTIVITY_MANAGER_PERSISTED_PROFILES];
} manager_profile_t;

bool connectivity_profile_credentials_valid(
    const char *ssid, size_t ssid_length, const char *password, size_t password_length,
    connectivity_manager_security_t security);
esp_err_t connectivity_profile_read(manager_profile_t *record);
esp_err_t connectivity_profile_write(const manager_profile_entry_t *entries, uint8_t count,
                                     uint8_t active_index, uint8_t enabled, uint64_t revision);
esp_err_t connectivity_profile_erase(void);

static inline void _manager_secure_zero(void *data, size_t size)
{
    volatile uint8_t *bytes = data;
    while (size > 0U)
    {
        *bytes = 0U;
        ++bytes;
        --size;
    }
}

#ifdef __cplusplus
}
#endif

#endif /* __CONNECTIVITY_PROFILE_STORE_H__ */
