#include "connectivity_manager_internal.h"

#include <string.h>

void manager_clear_target(manager_worker_t *worker)
{
    _manager_secure_zero(&worker->target, sizeof(worker->target));
    worker->target_kind = MANAGER_TARGET_NONE;
}

void manager_clear_link(manager_worker_t *worker)
{
    _manager_secure_zero(&worker->link, sizeof(worker->link));
    worker->ipv4 = 0U;
    worker->status.link_operation_id = 0U;
    memset(worker->status.requested_ssid, 0, sizeof(worker->status.requested_ssid));
}

/** @brief Find a saved entry by exact SSID bytes. */
uint8_t manager_find_profile(const manager_worker_t *worker,
                             const uint8_t *ssid, size_t ssid_length)
{
    for (uint8_t index = 0U; index < worker->profile_count; ++index)
    {
        const manager_profile_entry_t *entry = &worker->profiles[index];

        if (entry->ssid_length == ssid_length &&
                memcmp(entry->ssid, ssid, ssid_length) == 0)
        {
            return index;
        }
    }
    return CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
}

/**
 * @brief Move one saved entry to the front of the attempt order.
 *
 * The order decides which saved network the manager tries next; it lives in RAM
 * so a connection does not write flash.
 */
static void _profiles_touch(manager_worker_t *worker, uint8_t index)
{
    uint8_t order[CONNECTIVITY_MANAGER_PERSISTED_PROFILES];
    size_t count = 0U;

    if (index >= worker->profile_count)
    {
        return;
    }
    order[count++] = index;
    for (size_t step = 0U; step < CONNECTIVITY_MANAGER_PERSISTED_PROFILES;
            ++step)
    {
        const uint8_t candidate = worker->attempt_order[step];

        if (candidate != index && candidate < worker->profile_count &&
                count < worker->profile_count)
        {
            order[count++] = candidate;
        }
    }
    memset(worker->attempt_order, 0, sizeof(worker->attempt_order));
    memcpy(worker->attempt_order, order, count);
}

/** @brief Keep only entries below `count` in the attempt order. */
static void _profiles_rebuild_order(manager_worker_t *worker)
{
    uint8_t order[CONNECTIVITY_MANAGER_PERSISTED_PROFILES];
    size_t count = 0U;

    for (size_t step = 0U; step < CONNECTIVITY_MANAGER_PERSISTED_PROFILES;
            ++step)
    {
        const uint8_t candidate = worker->attempt_order[step];

        if (candidate < worker->profile_count && count < worker->profile_count)
        {
            order[count++] = candidate;
        }
    }
    for (uint8_t index = 0U; index < worker->profile_count; ++index)
    {
        bool listed = false;

        for (size_t step = 0U; step < count; ++step)
        {
            if (order[step] == index)
            {
                listed = true;
                break;
            }
        }
        if (!listed && count < worker->profile_count)
        {
            order[count++] = index;
        }
    }
    memset(worker->attempt_order, 0, sizeof(worker->attempt_order));
    memcpy(worker->attempt_order, order, count);
}

/** @brief Make one saved entry the target of the next CONNECT. */
void manager_set_saved_target_index(manager_worker_t *worker,
                                    uint8_t index)
{
    manager_clear_target(worker);
    if (index >= worker->profile_count)
    {
        return;
    }
    worker->target = worker->profiles[index];
    worker->target_kind = MANAGER_TARGET_SAVED;
}

bool manager_link_persisted(const manager_worker_t *worker)
{
    const manager_profile_entry_t *link = &worker->link;
    const uint8_t index = manager_find_profile(worker, link->ssid, link->ssid_length);
    if (index >= worker->profile_count)
    {
        return false;
    }
    const manager_profile_entry_t *saved = &worker->profiles[index];
    return saved->security == link->security && saved->password_length == link->password_length &&
           memcmp(saved->password, link->password, link->password_length) == 0;
}

void manager_worker_clear_profiles(manager_worker_t *worker)
{
    _manager_secure_zero(worker->profiles, sizeof(worker->profiles));
    worker->profile_count = 0U;
    worker->active_index = CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
    worker->profile_revision = 0U;
    worker->persisted_enabled = false;
    for (size_t index = 0U; index < CONNECTIVITY_MANAGER_PERSISTED_PROFILES;
            ++index)
    {
        worker->attempt_order[index] = (uint8_t)index;
    }
}

esp_err_t manager_profile_load(manager_worker_t *worker)
{
    manager_profile_t profile;
    const esp_err_t err = connectivity_profile_read(&profile);
    if (err == ESP_OK)
    {
        manager_worker_clear_profiles(worker);
        worker->profile_count = profile.count;
        worker->active_index = profile.active_index;
        worker->persisted_enabled = profile.count > 0U && profile.wifi_enabled;
        worker->profile_revision = profile.profile_revision;
        memcpy(worker->profiles, profile.entries, profile.count * sizeof(profile.entries[0]));
    }
    _manager_secure_zero(&profile, sizeof(profile));
    return err;
}

static esp_err_t _profiles_commit(manager_worker_t *worker, uint8_t count, uint8_t selected,
                                  bool enabled, uint64_t revision)
{
    const esp_err_t result = count == 0U ? connectivity_profile_erase() :
                             connectivity_profile_write(worker->profiles, count, selected, enabled, revision);
    if (result == ESP_OK)
    {
        worker->profile_count = count;
        worker->active_index = selected;
        worker->persisted_enabled = count != 0U && enabled;
        worker->profile_revision = revision;
    }
    return result;
}

esp_err_t manager_commit_policy(manager_worker_t *worker)
{
    if (!worker->profile_count || worker->desired_enabled == worker->persisted_enabled)
    {
        return ESP_OK;
    }
    return _profiles_commit(worker, worker->profile_count, worker->active_index,
                            worker->desired_enabled, worker->profile_revision);
}

esp_err_t manager_save_profile(manager_worker_t *worker, const manager_profile_entry_t *entry, bool *changed)
{
    *changed = false;
    uint8_t index = manager_find_profile(worker, entry->ssid, entry->ssid_length);
    const bool append = index == CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
    if (append)
    {
        if (worker->profile_count >= CONNECTIVITY_MANAGER_MAX_PROFILES)
        {
            return ESP_ERR_NO_MEM;
        }
        index = worker->profile_count;
    }
    else if (worker->active_index == index && memcmp(&worker->profiles[index], entry, sizeof(*entry)) == 0)
    {
        const esp_err_t result = manager_commit_policy(worker);
        if (result == ESP_OK)
        {
            worker->rejected_profiles &= (uint8_t)~(1U << index);
            *changed = worker->attempt_order[0] != index;
            _profiles_touch(worker, index);
        }
        return result;
    }
    if (worker->profile_revision == UINT64_MAX)
    {
        return ESP_ERR_INVALID_STATE;
    }
    manager_profile_entry_t previous = worker->profiles[index];
    worker->profiles[index] = *entry;
    const esp_err_t result = _profiles_commit(worker, worker->profile_count + append, index,
        worker->desired_enabled, worker->profile_revision + 1U);
    if (result == ESP_OK)
    {
        *changed = true;
        _profiles_touch(worker, index);
        worker->rejected_profiles &= (uint8_t)~(1U << index);
    }
    else
    {
        worker->profiles[index] = previous;
    }
    _manager_secure_zero(&previous, sizeof(previous));
    return result;
}

esp_err_t manager_select_profile(manager_worker_t *worker, bool *changed)
{
    const uint8_t index = manager_find_profile(worker, worker->link.ssid, worker->link.ssid_length);
    *changed = false;
    if (index >= worker->profile_count)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const bool selection = worker->active_index != index;
    const esp_err_t result = selection ?
                             _profiles_commit(worker, worker->profile_count, index,
                                 worker->desired_enabled, worker->profile_revision) :
                             manager_commit_policy(worker);
    if (result == ESP_OK && (selection || worker->attempt_order[0] != index))
    {
        _profiles_touch(worker, index);
        *changed = true;
    }
    return result;
}

esp_err_t manager_erase_profiles(manager_worker_t *worker)
{
    const esp_err_t result = _profiles_commit(worker, 0U, CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE, false, 0U);
    if (result == ESP_OK)
    {
        manager_worker_clear_profiles(worker);
    }
    return result;
}

/**
 * @brief Remove one saved entry and persist the shortened list.
 *
 * The removed entry is overwritten so the remaining entries stay compact; the
 * attempt order and the selected index follow the shift.
 */
esp_err_t manager_delete_profile(manager_worker_t *worker, uint8_t index, bool disable)
{
    if (index >= worker->profile_count)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (worker->profile_count == 1U)
    {
        return manager_erase_profiles(worker);
    }
    if (worker->profile_revision == UINT64_MAX)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t count = worker->profile_count - 1U;
    uint8_t selected = worker->active_index;
    if (index < selected || selected >= count)
    {
        --selected;
    }
    manager_profile_entry_t removed = worker->profiles[index];
    const size_t tail = (count - index) * sizeof(removed);
    memmove(&worker->profiles[index], &worker->profiles[index + 1U], tail);
    const esp_err_t result = _profiles_commit(worker, count, selected, !disable && worker->desired_enabled,
        worker->profile_revision + 1U);
    if (result != ESP_OK)
    {
        memmove(&worker->profiles[index + 1U], &worker->profiles[index], tail);
        worker->profiles[index] = removed;
        _manager_secure_zero(&removed, sizeof(removed));
        return result;
    }
    _manager_secure_zero(&removed, sizeof(removed));
    _manager_secure_zero(&worker->profiles[count], sizeof(removed));
    for (size_t step = 0U; step < CONNECTIVITY_MANAGER_PERSISTED_PROFILES;
            ++step)
    {
        uint8_t order = worker->attempt_order[step];

        if (order == index)
        {
            order = CONNECTIVITY_MANAGER_NO_ACTIVE_PROFILE;
        }
        else if (order > index &&
                 order < CONNECTIVITY_MANAGER_PERSISTED_PROFILES)
        {
            --order;
        }
        worker->attempt_order[step] = order;
    }
    _profiles_rebuild_order(worker);
    const uint8_t lower = (uint8_t)((1U << index) - 1U);
    worker->rejected_profiles = (worker->rejected_profiles & lower) |
                                ((worker->rejected_profiles >> 1U) & ~lower);
    return ESP_OK;
}
