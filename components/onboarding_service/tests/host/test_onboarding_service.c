#include "esp_err.h"
#include "nv_storage.h"
#include "onboarding_service.h"

#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define ONBOARDING_STORAGE_KEY "onboard_state"

static bool s_has_stored;
static uint8_t s_stored;
static esp_err_t s_get_error;
static esp_err_t s_set_error;
static unsigned s_get_calls;
static unsigned s_set_calls;
static const char *s_last_get_key;
static const char *s_last_set_key;
static uint8_t s_last_set_value;

static void _fake_reset(void)
{
    s_has_stored = false;
    s_stored = 0U;
    s_get_error = ESP_OK;
    s_set_error = ESP_OK;
    s_get_calls = 0U;
    s_set_calls = 0U;
    s_last_get_key = NULL;
    s_last_set_key = NULL;
    s_last_set_value = 0U;
}

esp_err_t nv_storage_get_u8(const char *key, uint8_t *output)
{
    ++s_get_calls;
    s_last_get_key = key;
    if (s_get_error != ESP_OK)
    {
        return s_get_error;
    }
    if (!s_has_stored)
    {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *output = s_stored;
    return ESP_OK;
}

esp_err_t nv_storage_set_u8(const char *key, uint8_t value)
{
    ++s_set_calls;
    s_last_set_key = key;
    s_last_set_value = value;
    if (s_set_error != ESP_OK)
    {
        return s_set_error;
    }
    s_has_stored = true;
    s_stored = value;
    return ESP_OK;
}

static void _reset(void)
{
    (void)onboarding_service_deinit();
    _fake_reset();
}

static void _assert_key(const char *key)
{
    assert(key != NULL);
    assert(strcmp(key, ONBOARDING_STORAGE_KEY) == 0);
}

static void _assert_state(onboarding_service_state_t expected)
{
    onboarding_service_state_t state = ONBOARDING_SERVICE_COMPLETED;

    assert(onboarding_service_get_state(&state) == ESP_OK);
    assert(state == expected);
}

static void _test_lifecycle(void)
{
    onboarding_service_state_t state = ONBOARDING_SERVICE_COMPLETED;

    _reset();
    assert(onboarding_service_get_state(NULL) == ESP_ERR_INVALID_ARG);
    assert(onboarding_service_get_state(&state) == ESP_ERR_INVALID_STATE);
    assert(state == ONBOARDING_SERVICE_COMPLETED);
    assert(onboarding_service_defer() == ESP_ERR_INVALID_STATE);
    assert(onboarding_service_complete() == ESP_ERR_INVALID_STATE);
    assert(onboarding_service_reset() == ESP_ERR_INVALID_STATE);
    assert(onboarding_service_deinit() == ESP_ERR_INVALID_STATE);

    assert(onboarding_service_init() == ESP_OK);
    assert(onboarding_service_init() == ESP_ERR_INVALID_STATE);
    assert(onboarding_service_get_state(NULL) == ESP_ERR_INVALID_ARG);
    _assert_state(ONBOARDING_SERVICE_PENDING);
    assert(onboarding_service_deinit() == ESP_OK);
    assert(onboarding_service_deinit() == ESP_ERR_INVALID_STATE);
    assert(onboarding_service_get_state(&state) == ESP_ERR_INVALID_STATE);
}

static void _test_missing_and_invalid_storage(void)
{
    _reset();
    assert(onboarding_service_init() == ESP_OK);
    assert(s_get_calls == 1U);
    assert(s_set_calls == 1U);
    _assert_key(s_last_get_key);
    _assert_key(s_last_set_key);
    assert(s_last_set_value == ONBOARDING_SERVICE_PENDING);
    assert(s_has_stored);
    assert(s_stored == ONBOARDING_SERVICE_PENDING);
    _assert_state(ONBOARDING_SERVICE_PENDING);
    assert(onboarding_service_deinit() == ESP_OK);

    _reset();
    s_has_stored = true;
    s_stored = (uint8_t)ONBOARDING_SERVICE_COMPLETED + 1U;
    assert(onboarding_service_init() == ESP_OK);
    assert(s_get_calls == 1U);
    assert(s_set_calls == 1U);
    assert(s_last_set_value == ONBOARDING_SERVICE_PENDING);
    assert(s_stored == ONBOARDING_SERVICE_PENDING);
    _assert_state(ONBOARDING_SERVICE_PENDING);
    assert(onboarding_service_deinit() == ESP_OK);
}

static void _test_valid_storage_and_restart(void)
{
    const onboarding_service_state_t stored_states[] =
    {
        ONBOARDING_SERVICE_DEFERRED,
        ONBOARDING_SERVICE_COMPLETED,
    };

    for (size_t index = 0U;
            index < sizeof(stored_states) / sizeof(stored_states[0]); index++)
    {
        _reset();
        s_has_stored = true;
        s_stored = (uint8_t)stored_states[index];
        assert(onboarding_service_init() == ESP_OK);
        assert(s_get_calls == 1U);
        assert(s_set_calls == 0U);
        _assert_state(stored_states[index]);
        assert(onboarding_service_deinit() == ESP_OK);
    }

    _reset();
    assert(onboarding_service_init() == ESP_OK);
    assert(onboarding_service_complete() == ESP_OK);
    assert(onboarding_service_deinit() == ESP_OK);
    assert(s_set_calls == 2U);
    assert(onboarding_service_init() == ESP_OK);
    assert(s_get_calls == 2U);
    assert(s_set_calls == 2U);
    _assert_state(ONBOARDING_SERVICE_COMPLETED);
    assert(onboarding_service_deinit() == ESP_OK);
}

static void _test_read_failure_does_not_publish_and_can_retry(void)
{
    onboarding_service_state_t state = ONBOARDING_SERVICE_COMPLETED;

    _reset();
    s_get_error = ESP_FAIL;
    assert(onboarding_service_init() == ESP_FAIL);
    assert(s_set_calls == 0U);
    assert(onboarding_service_get_state(&state) == ESP_ERR_INVALID_STATE);
    assert(state == ONBOARDING_SERVICE_COMPLETED);

    s_get_error = ESP_OK;
    assert(onboarding_service_init() == ESP_OK);
    assert(s_get_calls == 2U);
    assert(s_set_calls == 1U);
    _assert_state(ONBOARDING_SERVICE_PENDING);
    assert(onboarding_service_deinit() == ESP_OK);
}

static void _test_init_write_retry(bool invalid)
{
    onboarding_service_state_t state = ONBOARDING_SERVICE_COMPLETED;
    const uint8_t initial = (uint8_t)ONBOARDING_SERVICE_COMPLETED + 1U;

    _reset();
    if (invalid)
    {
        s_has_stored = true;
        s_stored = initial;
    }
    s_set_error = ESP_FAIL;
    assert(onboarding_service_init() == ESP_FAIL);
    assert(s_get_calls == 1U);
    assert(s_set_calls == 1U);
    assert(s_has_stored == invalid);
    if (invalid)
    {
        assert(s_stored == initial);
    }
    assert(onboarding_service_get_state(&state) == ESP_ERR_INVALID_STATE);
    assert(state == ONBOARDING_SERVICE_COMPLETED);

    s_set_error = ESP_OK;
    assert(onboarding_service_init() == ESP_OK);
    assert(s_get_calls == 2U);
    assert(s_set_calls == 2U);
    assert(s_has_stored);
    assert(s_stored == ONBOARDING_SERVICE_PENDING);
    _assert_state(ONBOARDING_SERVICE_PENDING);
    assert(onboarding_service_deinit() == ESP_OK);
}

static void _test_init_write_failure_does_not_publish_and_can_retry(void)
{
    _test_init_write_retry(false);
    _test_init_write_retry(true);
}

static void _test_updates_publish_only_after_successful_write(void)
{
    _reset();
    s_has_stored = true;
    s_stored = ONBOARDING_SERVICE_COMPLETED;
    assert(onboarding_service_init() == ESP_OK);

    s_set_error = ESP_FAIL;
    assert(onboarding_service_defer() == ESP_FAIL);
    _assert_state(ONBOARDING_SERVICE_COMPLETED);
    assert(s_stored == ONBOARDING_SERVICE_COMPLETED);

    s_set_error = ESP_OK;
    assert(onboarding_service_defer() == ESP_OK);
    _assert_key(s_last_set_key);
    assert(s_last_set_value == ONBOARDING_SERVICE_DEFERRED);
    _assert_state(ONBOARDING_SERVICE_DEFERRED);
    assert(s_stored == ONBOARDING_SERVICE_DEFERRED);

    s_set_error = ESP_FAIL;
    assert(onboarding_service_complete() == ESP_FAIL);
    _assert_state(ONBOARDING_SERVICE_DEFERRED);

    s_set_error = ESP_OK;
    assert(onboarding_service_complete() == ESP_OK);
    _assert_state(ONBOARDING_SERVICE_COMPLETED);
    assert(s_stored == ONBOARDING_SERVICE_COMPLETED);

    s_set_error = ESP_FAIL;
    assert(onboarding_service_reset() == ESP_FAIL);
    _assert_state(ONBOARDING_SERVICE_COMPLETED);

    s_set_error = ESP_OK;
    assert(onboarding_service_reset() == ESP_OK);
    _assert_state(ONBOARDING_SERVICE_PENDING);
    assert(s_stored == ONBOARDING_SERVICE_PENDING);
    assert(onboarding_service_deinit() == ESP_OK);
}

int main(void)
{
    _test_lifecycle();
    _test_missing_and_invalid_storage();
    _test_valid_storage_and_restart();
    _test_read_failure_does_not_publish_and_can_retry();
    _test_init_write_failure_does_not_publish_and_can_retry();
    _test_updates_publish_only_after_successful_write();
    return 0;
}
