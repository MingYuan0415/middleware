#include "music_service_internal.h"

#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "nv_storage.h"
#include "nvs.h"

#include <assert.h>
#include <string.h>

music_service_runtime_t s_music;

static music_credential_blob_t s_stored;
static bool s_credential_present;
static bool s_cancel_during_save;
static bool s_fail_task;
static bool s_fail_semaphore;
static esp_err_t s_storage_result;
static unsigned s_erases;
static unsigned s_clears;
static uint32_t s_generation = 1U;

SemaphoreHandle_t __real_xSemaphoreCreateBinary(void);
SemaphoreHandle_t __wrap_xSemaphoreCreateBinary(void)
{
    return s_fail_semaphore ? NULL : __real_xSemaphoreCreateBinary();
}

BaseType_t __real_xTaskCreatePinnedToCoreWithCaps(
    void (*entry)(void *), const char *name, uint32_t stack_depth, void *arg,
    UBaseType_t priority, TaskHandle_t *out, BaseType_t core, UBaseType_t caps);

BaseType_t __wrap_xTaskCreatePinnedToCoreWithCaps(
    void (*entry)(void *), const char *name, uint32_t stack_depth, void *arg,
    UBaseType_t priority, TaskHandle_t *out, BaseType_t core, UBaseType_t caps)
{
    assert(out != NULL && caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (s_fail_task)
    {
        return pdFAIL;
    }
    return __real_xTaskCreatePinnedToCoreWithCaps(entry, name, stack_depth, arg,
            priority, out, core, caps);
}

esp_err_t music_service_lock(void)
{
    return xSemaphoreTake(s_music.lock, portMAX_DELAY) == pdTRUE ?
           ESP_OK : ESP_FAIL;
}

void music_service_unlock(void)
{
    assert(xSemaphoreGive(s_music.lock) == pdTRUE);
}

bool music_service_login_session_current(uint32_t session)
{
    return session == s_generation;
}

void music_net_clear_session(void)
{
    assert(xTaskGetHandle("music_nvs") == NULL);
    ++s_clears;
}

static void _check_storage_context(const char *key)
{
    assert(strcmp(key, "music_cred") == 0);
    if (s_music.initialized)
    {
        TaskHandle_t task = xTaskGetCurrentTaskHandle();
        assert(task != NULL && task->created_with_caps);
        assert(task->stack_memory_caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        assert(xSemaphoreTake(s_music.credential_lock, 0U) == pdFALSE);
    }
    else
    {
        assert(xTaskGetCurrentTaskHandle() == NULL);
    }
}

esp_err_t nv_storage_get_blob(const char *key, void *out, size_t *size)
{
    assert(strcmp(key, "music_cred") == 0 && *size == sizeof(s_stored));
    memcpy(out, &s_stored, sizeof(s_stored));
    return s_credential_present ? s_storage_result : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nv_storage_set_blob(const char *key, const void *value, size_t size)
{
    _check_storage_context(key);
    assert(size == sizeof(s_stored));
    if (s_cancel_during_save)
    {
        ++s_generation;
    }
    if (s_storage_result == ESP_OK)
    {
        memcpy(&s_stored, value, size);
        s_credential_present = true;
    }
    return s_storage_result;
}

esp_err_t nv_storage_erase_key(const char *key)
{
    _check_storage_context(key);
    ++s_erases;
    if (s_storage_result != ESP_OK)
    {
        return s_storage_result;
    }
    if (!s_credential_present)
    {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    s_credential_present = false;
    return ESP_OK;
}

static void test_reset_before_init(void)
{
    s_credential_present = true;
    assert(music_service_reset_persisted_state() == ESP_OK);
    assert(!s_credential_present);
    assert(music_service_reset_persisted_state() == ESP_OK);
    s_storage_result = ESP_ERR_INVALID_STATE;
    assert(music_service_reset_persisted_state() == ESP_ERR_INVALID_STATE);
    s_storage_result = ESP_FAIL;
    assert(music_service_reset_persisted_state() == ESP_FAIL);
    assert(s_erases == 4U && s_clears == 0U);
    s_storage_result = ESP_OK;
}

static void test_runtime_persistence(void)
{
    const music_credential_blob_t valid =
    {
        .magic = MUSIC_CREDENTIAL_MAGIC, .version = MUSIC_CREDENTIAL_VERSION,
        .musicid = "123", .musickey = "example",
    };
    music_credential_blob_t loaded = {0};
    const music_credential_blob_t empty = {0};
    assert(music_net_save_credential_if_current(&empty, 1U) == ESP_ERR_INVALID_ARG);
    assert(music_net_save_credential_if_current(&valid, 2U) == ESP_ERR_INVALID_STATE);

    s_fail_semaphore = true;
    assert(music_net_save_credential_if_current(&valid, 1U) == ESP_ERR_NO_MEM);
    s_fail_semaphore = false;
    s_fail_task = true;
    assert(music_net_save_credential_if_current(&valid, 1U) == ESP_ERR_NO_MEM);
    s_fail_task = false;
    s_storage_result = ESP_FAIL;
    assert(music_net_save_credential_if_current(&valid, 1U) == ESP_FAIL);
    assert(!s_credential_present);
    s_storage_result = ESP_OK;

    assert(music_net_save_credential_if_current(&valid, 1U) == ESP_OK);
    assert(xTaskGetHandle("music_nvs") == NULL);
    assert(music_net_load_credential(&loaded) == ESP_OK);
    assert(memcmp(&valid, &loaded, sizeof(valid)) == 0);
    s_storage_result = ESP_ERR_INVALID_STATE;
    assert(music_service_reset_persisted_state() == ESP_ERR_INVALID_STATE);
    assert(s_credential_present && s_clears == 0U);
    s_storage_result = ESP_OK;
    assert(music_service_reset_persisted_state() == ESP_OK);
    assert(!s_credential_present && s_clears == 1U);
    assert(music_net_load_credential(&loaded) == ESP_ERR_NVS_NOT_FOUND);
    assert(memcmp(&empty, &loaded, sizeof(empty)) == 0);

    s_cancel_during_save = true;
    assert(music_net_save_credential_if_current(&valid, 1U) == ESP_ERR_INVALID_STATE);
    assert(!s_credential_present && s_erases == 7U && s_clears == 1U);
    assert(xTaskGetHandle("music_nvs") == NULL);
}

int main(void)
{
    test_reset_before_init();
    s_music.lock = xSemaphoreCreateMutex();
    s_music.credential_lock = xSemaphoreCreateMutex();
    assert(s_music.lock && s_music.credential_lock);
    s_music.initialized = true;
    s_music.login_active = true;
    s_music.login_session = 1U;
    test_runtime_persistence();
    s_music.initialized = false;
    vSemaphoreDelete(s_music.credential_lock);
    vSemaphoreDelete(s_music.lock);
    assert(music_service_reset_persisted_state() == ESP_OK);
    return 0;
}
