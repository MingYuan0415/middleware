#include <assert.h>
#include <stddef.h>
#include "ble_link_session.h"
#include "ble_runtime.h"
#include "ble_link_metrics.h"
#include "device_link_v1.h"

static void _connect(uint32_t generation)
{
    assert(ble_link_session_handle_event(generation, BLE_LINK_SESSION_EVENT_ACL_CONNECTED) == ESP_OK);
}

static void _authenticate(uint32_t generation)
{
    assert(ble_link_session_handle_event(generation, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED) == ESP_OK);
    assert(ble_link_session_handle_event(generation, BLE_LINK_SESSION_EVENT_SC_BOND_VERIFIED) == ESP_OK);
    assert(ble_link_session_set_identity_known(generation, true) == ESP_OK);
}

static void _test_generation_and_reconnect(void)
{
    ble_link_dispatcher_facts_t facts;
    ble_link_session_init(42U);
    assert(ble_link_session_get_facts(1U, &facts) == ESP_ERR_INVALID_STATE);
    _connect(1U);
    assert(ble_link_session_handle_event(2U, BLE_LINK_SESSION_EVENT_ACL_CONNECTED) == ESP_ERR_INVALID_STATE);
    assert(ble_link_session_handle_event(2U, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED) == ESP_OK);
    assert(ble_link_session_get_facts(1U, &facts) == ESP_OK);
    assert(facts.active_boot_id == 42U && !facts.encrypted);
    _authenticate(1U);
    assert(ble_link_session_handle_event(1U, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED) == ESP_OK);
    _connect(1U);
    assert(ble_link_session_get_facts(1U, &facts) == ESP_ERR_INVALID_STATE);
    _connect(2U);
    _authenticate(2U);
    assert(ble_link_session_handle_event(1U, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED) == ESP_OK);
    assert(ble_link_session_get_facts(2U, &facts) == ESP_OK && facts.encrypted);
}

static void _test_bond_security_and_window(void)
{
    ble_link_dispatcher_facts_t facts;
    bool bond, identity, window;
    ble_link_session_init(42U);
    ble_link_session_set_pairing_window(true);
    _connect(1U);
    assert(ble_link_session_set_connection_pairing_window(1U, true) == ESP_OK);
    ble_link_session_set_pairing_window(false);
    assert(ble_link_session_get_connection_pairing_window(1U, &window) == ESP_OK && window);
    assert(ble_link_session_set_authorization(true, 5U) == ESP_OK);
    assert(ble_link_session_handle_event(1U, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED) == ESP_OK);
    assert((ble_link_session_get_state_flags() & BLE_LINK_STATE_FLAG_AUTHENTICATED) == 0U);
    assert(ble_link_session_handle_event(1U, BLE_LINK_SESSION_EVENT_SC_BOND_VERIFIED) == ESP_OK);
    assert((ble_link_session_get_state_flags() & BLE_LINK_STATE_FLAG_AUTHENTICATED) == 0U);
    assert(ble_link_session_set_identity_known(1U, true) == ESP_OK);
    assert((ble_link_session_get_state_flags() & BLE_LINK_STATE_FLAG_AUTHENTICATED) != 0U);
    ble_link_session_clear_link_security(2U);
    assert(ble_link_session_get_facts(1U, &facts) == ESP_OK && facts.encrypted);
    ble_link_session_clear_link_security(1U);
    assert(ble_link_session_get_security_facts(1U, &bond, &identity) == ESP_OK);
    assert(!bond && !identity);
    assert((ble_link_session_get_state_flags() & BLE_LINK_STATE_FLAG_AUTHENTICATED) == 0U);
    _authenticate(1U);
    assert(ble_link_session_set_authorization(false, 6U) == ESP_OK);
    assert(ble_link_session_set_authorization(true, 5U) == ESP_OK);
    assert((ble_link_session_get_state_flags() & BLE_LINK_STATE_FLAG_BOUND) == 0U);
    assert(ble_link_session_set_authorization(true, UINT32_MAX) == ESP_OK);
    assert(ble_link_session_set_authorization(true, 0U) == ESP_ERR_INVALID_STATE);
    assert(ble_link_session_set_authorization(false, 0U) == ESP_OK);
    assert((ble_link_session_get_state_flags() & BLE_LINK_STATE_FLAG_BOUND) == 0U);
}

static void _test_reset_and_invalid_arguments(void)
{
    ble_link_dispatcher_facts_t facts;
    bool value;
    ble_link_session_init(42U);
    _connect(1U);
    ble_link_session_set_authorization_transitioning(true);
    ble_link_session_set_error(true);
    ble_link_session_set_error(false);
    assert((ble_link_session_get_state_flags() & BLE_LINK_STATE_FLAG_ERROR) != 0U);
    ble_link_session_reset();
    assert(ble_link_session_get_state_flags() == 0U);
    _connect(2U);
    assert(ble_link_session_get_facts(2U, &facts) == ESP_OK && facts.active_boot_id == 42U);
    assert(ble_link_session_get_connection_pairing_window(2U, &value) == ESP_OK && !value);
    assert(ble_link_session_get_facts(2U, NULL) == ESP_ERR_INVALID_ARG);
    assert(ble_link_session_get_security_facts(2U, NULL, &value) == ESP_ERR_INVALID_ARG);
    assert(ble_link_session_get_connection_pairing_window(2U, NULL) == ESP_ERR_INVALID_ARG);
    assert(ble_link_session_set_identity_known(1U, true) == ESP_ERR_INVALID_STATE);
    assert(ble_link_session_handle_event(2U, (ble_link_session_event_t)99) == ESP_ERR_INVALID_ARG);
    ble_link_session_init(99U);
    _connect(1U);
    assert(ble_link_session_get_facts(1U, &facts) == ESP_OK && facts.active_boot_id == 99U);
}

static void _test_control_and_activity(void)
{
    ble_link_session_init(9U);
    assert(ble_link_session_set_authorization(true, 1U) == ESP_OK);
    _connect(7U);
    ble_link_session_set_mtu(7U, DEVICE_LINK_V1_REQUIRED_ATT_MTU);
    ble_link_session_set_indications(7U, true);
    ble_link_session_set_recovery(7U, true);
    assert(ble_link_session_get_status(7U).recovery_pending);
    assert(!ble_link_session_get_status(7U).control_ready);
    _authenticate(7U);
    assert(ble_link_session_get_status(7U).control_ready);
    assert(!ble_link_session_get_status(7U).recovery_pending);
    ble_link_session_set_indications(7U, false);
    assert(ble_link_session_get_status(7U).authenticated);
    assert(!ble_link_session_get_status(7U).control_ready);
    ble_link_session_set_mtu(7U, DEVICE_LINK_V1_REQUIRED_ATT_MTU - 1U);
    ble_link_session_set_indications(7U, true);
    assert(!ble_link_session_get_status(7U).control_ready);
    const uint8_t file = BLE_RUNTIME_ACTIVITY_FILE;
    const uint8_t network = BLE_RUNTIME_ACTIVITY_NETWORK | BLE_RUNTIME_ACTIVITY_PLAYBACK;
    assert(ble_link_session_update_activity(7U, file, file));
    assert(!ble_link_session_update_activity(7U, file, file));
    assert(ble_link_session_update_activity(7U, network, network));
    assert(ble_link_session_get_status(7U).activity_flags == (file | network));
    assert(ble_link_session_update_activity(7U, file, 0U));
    assert(ble_link_session_get_status(7U).activity_flags == network);
    assert(ble_link_session_get_status(7U).activity_seen == (file | network));
    ble_link_session_set_authorization_transitioning(true);
    assert(!ble_link_session_get_status(7U).authenticated);
    assert(!ble_link_session_get_status(7U).activity_flags);
    ble_link_session_set_authorization_transitioning(false);
    assert(ble_link_session_handle_event(7U, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED) == ESP_OK);
    _connect(8U);
    _authenticate(8U);
    assert(!ble_link_session_get_status(7U).authenticated && ble_link_session_get_status(7U).bound);
    assert(!ble_link_session_get_status(8U).activity_flags);
    assert(!ble_link_session_get_status(8U).control_ready);
    ble_link_session_set_indications(7U, true);
    ble_link_session_set_mtu(8U, DEVICE_LINK_V1_REQUIRED_ATT_MTU);
    assert(!ble_link_session_get_status(8U).control_ready);
    ble_link_session_set_indications(8U, true);
    assert(ble_link_session_get_status(8U).control_ready);
    assert(ble_link_session_update_activity(8U, file, file));
    assert(!ble_link_session_update_activity(7U, file, 0U));
    assert(ble_link_session_get_status(8U).activity_flags == file);
    ble_link_session_clear_link_security(8U);
    assert(!ble_link_session_get_status(8U).control_ready);
    assert(!ble_link_session_get_status(8U).activity_flags);
}

static void _test_invalidated_session_still_observes_physical_acl(void)
{
    ble_link_dispatcher_facts_t facts;
    ble_link_session_init(9U);
    assert(ble_link_session_set_authorization(true, 1U) == ESP_OK);
    _connect(7U);
    assert(ble_link_session_handle_event(7U, BLE_LINK_SESSION_EVENT_SECURITY_INVALIDATED) == ESP_OK);
    _connect(7U);
    assert(ble_link_session_handle_event(7U, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED) == ESP_OK);
    assert(ble_link_session_get_facts(7U, &facts) == ESP_ERR_INVALID_STATE);
    ble_link_session_set_recovery(7U, true);
    assert(ble_link_session_get_status(7U).recovery_pending);
    assert(!ble_link_session_get_status(7U).authenticated);
    assert(ble_link_session_handle_event(7U, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED) == ESP_OK);
    ble_link_session_set_recovery(7U, true);
    assert(!ble_link_session_get_status(7U).recovery_pending);
    _connect(8U);
    assert(!ble_link_session_get_status(8U).recovery_pending);
}

static void _test_link_timing(void)
{
    ble_link_metrics_t metrics;
    const uint64_t start = UINT64_C(4294967295900);
    ble_link_metrics_start(&metrics, 7U, 0U, start);
    assert(metrics.first_att_ms < 0 && metrics.mtu_ms < 0 && metrics.mtu == 23U);
    assert(metrics.dle_tx < 0 && metrics.phy_rx < 0 && metrics.dle_result < 0);
    ble_link_metrics_att(&metrics, 1U, start);
    ble_link_metrics_mtu(&metrics, 6U, 498U, start);
    assert(!ble_link_metrics_status(&metrics, 6U, true, true, start));
    assert(metrics.first_att_ms < 0 && metrics.auth_ms < 0 && metrics.control_ms < 0);
    ble_link_metrics_att(&metrics, 0U, start + 1900U);
    ble_link_metrics_mtu(&metrics, 7U, 247U, start + 2900U);
    assert(ble_link_metrics_status(&metrics, 7U, true, false, start + 3100U));
    ble_link_metrics_mtu(&metrics, 7U, 498U, start + 4100U);
    assert(ble_link_metrics_status(&metrics, 7U, true, true, start + 5200U));
    assert(!ble_link_metrics_status(&metrics, 7U, true, true, start + 6500U));
    assert(ble_link_metrics_status(&metrics, 7U, true, false, start + 7000U));
    assert(metrics.first_att_ms == 1 && metrics.mtu_ms == 2 && metrics.mtu == 498U);
    assert(metrics.auth_ms == 3 && metrics.control_ms == 5 && !metrics.control_ready);
    ble_link_metrics_start(&metrics, 8U, 0U, start + 8000U);
    ble_link_metrics_mtu(&metrics, 8U, 498U, start + 8500U);
    assert(metrics.first_att_ms == 0 && metrics.mtu_ms == 0 && metrics.auth_ms < 0);
}

int main(void)
{
    _test_invalidated_session_still_observes_physical_acl();
    _test_link_timing();
    _test_control_and_activity();
    _test_bond_security_and_window();
    _test_reset_and_invalid_arguments();
    /* Stale identity updates are rejected, while stale asynchronous events are ignored. */
    ble_link_session_init(42U);
    _connect(1U);
    assert(ble_link_session_handle_event(1U, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED) == ESP_OK);
    _connect(2U);
    assert(ble_link_session_handle_event(1U, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED) == ESP_OK);
    assert(ble_link_session_set_identity_known(1U, true) == ESP_ERR_INVALID_STATE);
    _test_generation_and_reconnect();
    return 0;
}
