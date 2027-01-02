#define DBG_TAG "ble_bd"
#include "mt_log.h"

#include "ble_bluedroid_port.h"
#include "ble_adv_manager.h"
#include "ble_gap_manager.h"
#include "ble_gatt_registry.h"
#include "ble_link_gatt.h"
#include "ble_link_recovery.h"
#include "ble_link_session.h"
#include "ble_revoke_journal.h"
#include "ble_runtime.h"
#include "ble_stream.h"
#include "bt_headset_host.h"
#include "bt_headset_service.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_check.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#define INDICATION_TIMEOUT_US 2000000
#define NOTIFY_TIMEOUT_US 1000000
#define DISCONNECT_RETRY_US 1000000
#define LINK_CHECK_US 30000000
#define HOST_WAIT_MS 5000

typedef struct phone_link
{
    uint16_t conn;
    uint32_t generation;
    esp_bd_addr_t peer;
    esp_bd_addr_t prompt_peer;
    uint64_t prompt;
    bool pairing;
    bool confirmed;
    bool authenticated;
    bool database_sent;
    bool closing;
    int64_t check_at;
    uint16_t notify_handle;
    int64_t notify_deadline;
} phone_link_t;

static phone_link_t s_link;
static ble_link_recovery_t s_recovery;
static bool (*s_permitted)(void);
static bool s_gate;
static bool s_gatt_initialized;
static bool s_database_pending;
static bool s_profiles;
static atomic_bool s_online;
static bool s_cleanup;
static bool s_cleanup_fast;
static bool s_draining;
/* ESP_OK when idle, ESP_ERR_NOT_FINISHED while queued, or the last
 * storage error while the worker retries the journaled deletion. */
static esp_err_t s_revoke_result;
static atomic_int s_storage_error;
static ble_link_operation_identity_t s_tx;
static int64_t s_tx_deadline;
static atomic_uint s_indication;
static atomic_bool s_pump;
static atomic_bool s_stopping;
static bool s_worker_started;
static StaticSemaphore_t s_wake_buffer;
static SemaphoreHandle_t s_wake;
static StaticSemaphore_t s_link_buffer;
static StaticSemaphore_t s_tx_buffer;
static StaticSemaphore_t s_ready_buffer;
static StaticSemaphore_t s_exit_buffer;
static SemaphoreHandle_t s_lock;
static SemaphoreHandle_t s_tx_lock;
static SemaphoreHandle_t s_ready;
static SemaphoreHandle_t s_exit;
static esp_err_t s_profile_result;

void ble_bd_lock(void)
{
    xSemaphoreTakeRecursive(s_lock, portMAX_DELAY);
}

void ble_bd_unlock(void)
{
    xSemaphoreGiveRecursive(s_lock);
}

void ble_bd_wake(void)
{
    /* The notification can race the last callback during controller stop. */
    if (s_wake)
    {
        xSemaphoreGive(s_wake);
    }
}

void ble_stream_schedule(void)
{
    atomic_store(&s_pump, true);
    ble_bd_wake();
}

static bool _recoverable(void)
{
    const uint32_t flags = ble_link_session_get_state_flags();
    return (flags & BLE_LINK_STATE_FLAG_BOUND) &&
           !(flags & (BLE_LINK_STATE_FLAG_TRANSITIONING | BLE_LINK_STATE_FLAG_ERROR |
                      BLE_LINK_STATE_FLAG_BINDABLE)) &&
           !s_draining && s_revoke_result == ESP_OK && !s_cleanup && !s_link.pairing &&
           s_permitted && s_permitted();
}

static void _configure_recovery(const ble_runtime_recovery_policy_t *policy, bool (*permitted)(void))
{
    s_recovery.policy = *policy;
    s_permitted = permitted;
}

static void _retire_prompt(bool reject)
{
    if (s_link.prompt)
    {
        if (reject)
        {
            esp_ble_confirm_reply(s_link.prompt_peer, false);
        }
        ble_link_service_confirm_binding(s_link.prompt, false);
        s_link.prompt = 0;
    }
}

static void _link_request_disconnect(void)
{
    const esp_err_t result = esp_ble_gap_disconnect(s_link.peer);
    if (result == ESP_OK && s_recovery.phase == BLE_RECOVERY_FAULT)
    {
        s_recovery.local = true;
    }
    s_link.check_at = esp_timer_get_time() + DISCONNECT_RETRY_US;
    ble_bd_wake();
}

static void _link_begin_close(void)
{
    s_link.closing = true;
    _retire_prompt(true);
    ble_link_service_set_transport_admitted(s_link.generation, s_link.conn, false);
    ble_link_session_clear_link_security(s_link.generation);
    ble_stream_abort(s_link.generation);
}

static void _link_close(void)
{
    if (s_link.generation && !s_link.closing)
    {
        _link_begin_close();
        _link_request_disconnect();
    }
}

static esp_err_t _disconnect(void)
{
    ble_bd_lock();
    _link_close();
    ble_bd_unlock();
    return ESP_OK;
}

bool ble_bd_link_current(uint16_t conn)
{
    return s_link.generation && s_link.conn == conn && !s_link.closing;
}

void ble_bd_response_failed(uint16_t conn)
{
    ble_bd_lock();
    if (ble_bd_link_current(conn))
    {
        /* A missed ATT response leaves the bearer waiting for this request. */
        _link_close();
    }
    ble_bd_unlock();
}

uint32_t ble_stream_authorized_generation(uint16_t handle, bool verify_store)
{
    /* The verified session is installed only after validating the exact
     * durable key and is invalidated before any peer-store mutation. */
    ble_gap_manager_snapshot_t snapshot;
    if (ble_gap_manager_get_snapshot(&snapshot) != ESP_OK || !snapshot.connected ||
            snapshot.conn_handle != handle || !snapshot.encrypted ||
            !ble_link_session_get_status(snapshot.generation).authenticated ||
            (verify_store && atomic_load(&s_storage_error) != ESP_OK))
    {
        return 0;
    }
    return snapshot.generation;
}

void ble_bd_reconnect_started(void)
{
    ble_bd_lock();
    ble_link_recovery_fast_started(&s_recovery, esp_timer_get_time());
    ble_bd_unlock();
}

static void _dispatch(const ble_port_event_t *event)
{
    ble_event_router_dispatch(event);
    ble_link_service_wake_owner();
    ble_bd_wake();
}

void ble_bd_connected(const struct gatts_connect_evt_param *connection)
{
    ble_bd_adv_connected();
    ble_bd_lock();
    const uint16_t conn = connection->conn_id;
    if (s_link.generation || s_link.closing)
    {
        /* A duplicate CONNECT must not retire an authenticated session. */
        if (s_link.conn != conn || memcmp(s_link.peer, connection->remote_bda, ESP_BD_ADDR_LEN))
        {
            esp_ble_gap_disconnect((uint8_t *)connection->remote_bda);
        }
        ble_bd_unlock();
        return;
    }
    const ble_gap_manager_event_t gap = { .type = BLE_GAP_MANAGER_EVENT_CONNECT, .conn_handle = conn };
    ble_gap_manager_snapshot_t snapshot;
    if (!s_online || s_draining || s_revoke_result != ESP_OK || s_cleanup ||
            ble_gap_manager_handle_event(&gap) != ESP_OK ||
            ble_gap_manager_get_snapshot(&snapshot) != ESP_OK)
    {
        /* The controller has consumed the advertisement. Hold it stopped
         * until the rejected ACL retires, without admitting a generation. */
        ble_adv_manager_set_pause_reason(BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL, true);
        s_link.conn = conn;
        s_link.closing = true;
        memcpy(s_link.peer, connection->remote_bda, ESP_BD_ADDR_LEN);
        _link_request_disconnect();
        ble_bd_unlock();
        return;
    }
    const uint32_t generation = snapshot.generation;
    s_link = (phone_link_t)
    {
        .conn = conn,
        .generation = generation,
        .pairing = s_gate && !ble_bd_store_bound(),
        .check_at = esp_timer_get_time() + LINK_CHECK_US,
    };
    memcpy(s_link.peer, connection->remote_bda, ESP_BD_ADDR_LEN);
    const ble_port_event_t event =
    {
        .type = BLE_PORT_EVENT_CONNECT, .conn_handle = conn, .accepted = true,
        .identity = { .generation = generation, .conn_handle = conn, .kind = BLE_LINK_OPERATION_CONNECT },
    };
    esp_err_t result = ble_link_session_handle_event(generation, BLE_LINK_SESSION_EVENT_ACL_CONNECTED);
    if (result == ESP_OK)
    {
        result = ble_link_session_set_connection_pairing_window(generation, s_link.pairing);
    }
    if (result == ESP_OK)
    {
        result = ble_link_gatt_set_connection(generation, conn, connection->ble_addr_type, s_link.peer);
    }
    ble_link_recovery_begin(&s_recovery, generation, conn, _recoverable(), esp_timer_get_time());
    LOG_I("connected gen=%lu pairing=%d bound=%d", (unsigned long)generation, s_link.pairing, ble_bd_store_bound());
    if (result != ESP_OK || (!s_link.pairing && !ble_bd_store_bound()))
    {
        _link_close();
    }
    else if (!s_link.pairing && ble_bd_store_matches(s_link.peer))
    {
        esp_ble_set_encryption(s_link.peer, ESP_BLE_SEC_ENCRYPT_MITM);
    }
    ble_adv_manager_handle_event(&event);
    ble_bd_unlock();
    _dispatch(&event);
}

/* Retire the generation under the same lock used to observe its ACL. */
static void _link_retire(int reason, ble_port_event_t *event)
{
    if (!s_link.generation)
    {
        if (s_link.closing)
        {
            memset(&s_link, 0, sizeof(s_link));
            ble_adv_manager_set_pause_reason(BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL, false);
            ble_bd_wake();
            ble_link_service_wake_owner();
        }
        return;
    }
    const uint32_t generation = s_link.generation;
    ble_link_service_set_transport_admitted(generation, s_link.conn, false);
    const bool link_loss = reason == ESP_GATT_CONN_TIMEOUT || reason == ESP_GATT_CONN_LMP_TIMEOUT ||
                           (s_link.authenticated && reason == ESP_HCI_ERR_TERM_DUE_TO_MIC_FAIL);
    const bool fast = ble_link_recovery_disconnected(&s_recovery, generation, s_link.conn,
        _recoverable() && (!s_link.closing || s_recovery.local), link_loss,
        reason == ESP_GATT_CONN_TERMINATE_LOCAL_HOST, esp_timer_get_time());
    *event = (ble_port_event_t)
    {
        .type = BLE_PORT_EVENT_DISCONNECT, .conn_handle = s_link.conn, .reason = reason, .fast_reconnect = fast,
        .identity = { .generation = generation, .conn_handle = s_link.conn, .kind = BLE_LINK_OPERATION_DISCONNECT },
    };
    const ble_gap_manager_event_t gap =
    {
        .type = BLE_GAP_MANAGER_EVENT_DISCONNECT, .identity = event->identity,
        .conn_handle = s_link.conn, .reason = reason,
    };
    _retire_prompt(false);
    ble_gap_manager_handle_event(&gap);
    ble_link_session_handle_event(generation, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED);
    ble_stream_abort(generation);
    ble_bd_stream_detach();
    xSemaphoreTakeRecursive(s_tx_lock, portMAX_DELAY);
    atomic_store(&s_indication, 0);
    xSemaphoreGiveRecursive(s_tx_lock);
    ble_tx_scheduler_reset();
    ble_link_service_clear_session_state();
    if (!s_link.authenticated)
    {
        s_cleanup = true;
        s_cleanup_fast = fast;
        ble_adv_manager_set_pause_reason(BLE_ADV_MANAGER_PAUSE_REASON_PEER_CLEANUP, true);
    }
    ble_adv_manager_handle_event(event);
    memset(&s_link, 0, sizeof(s_link));
    LOG_I("disconnected gen=%lu reason=%d fast=%d", (unsigned long)generation, reason, fast);
}

void ble_bd_disconnected(const struct gatts_disconnect_evt_param *connection)
{
    ble_port_event_t event = {0};
    ble_bd_lock();
    if (s_link.conn == connection->conn_id && !memcmp(s_link.peer, connection->remote_bda, ESP_BD_ADDR_LEN))
    {
        _link_retire(connection->reason, &event);
    }
    ble_bd_unlock();
    if (event.identity.generation)
    {
        _dispatch(&event);
    }
}

static bool _current_peer(const uint8_t address[6])
{
    return s_link.generation && !s_link.closing &&
           (memcmp(s_link.peer, address, ESP_BD_ADDR_LEN) == 0 ||
            (!s_link.pairing && ble_bd_store_matches(address)));
}

static bool _can_pair(const uint8_t address[6])
{
    return _current_peer(address) && s_link.pairing && s_gate && !s_link.authenticated &&
           !s_draining && s_revoke_result == ESP_OK && !ble_bd_store_bound();
}

static void _prompt(esp_ble_sec_key_notif_t *prompt)
{
    uint64_t token;
    if (!_can_pair(prompt->bd_addr) || s_link.prompt || s_link.confirmed ||
            ble_link_service_allocate_confirmation_token(&token) != ESP_OK ||
            ble_link_service_publish_numeric_comparison(prompt->passkey, token) != ESP_OK)
    {
        esp_ble_confirm_reply(prompt->bd_addr, false);
        return;
    }
    s_link.prompt = token;
    memcpy(s_link.prompt_peer, prompt->bd_addr, ESP_BD_ADDR_LEN);
    ble_link_service_wake_owner();
}

static esp_err_t _reply(uint64_t token, bool accept)
{
    ble_bd_lock();
    esp_err_t result = ESP_ERR_INVALID_STATE;
    if (token && token == s_link.prompt && _can_pair(s_link.prompt_peer))
    {
        result = esp_ble_confirm_reply(s_link.prompt_peer, accept);
        if (result == ESP_OK)
        {
            s_link.confirmed = accept;
            s_link.prompt = 0;
            ble_link_service_confirm_binding(token, accept);
            if (!accept)
            {
                _link_close();
            }
        }
    }
    ble_bd_unlock();
    return result;
}

static void _cancel(void)
{
    ble_bd_lock();
    _retire_prompt(true);
    ble_bd_unlock();
}

void ble_stream_database_update(bool fresh, bool created)
{
    s_database_pending = !fresh && (created || !ble_stream_database_current());
    if (fresh && ble_stream_database_mark() != ESP_OK)
    {
        LOG_W("database revision write failed");
    }
}

void ble_bd_database_confirmed(const uint8_t *peer)
{
    ble_bd_lock();
    if (s_link.database_sent && _current_peer(peer) && s_database_pending)
    {
        s_link.database_sent = false;
        s_database_pending = ble_stream_database_mark() != ESP_OK;
        if (s_database_pending)
        {
            LOG_W("database revision write failed");
        }
        else
        {
            LOG_I("Service Changed confirmed");
        }
    }
    ble_bd_unlock();
}

static void _authenticated(const esp_ble_auth_cmpl_t *auth)
{
    if (!s_link.generation || s_link.closing || s_draining || s_revoke_result != ESP_OK)
    {
        return;
    }
    const bool fresh = s_link.pairing && !s_link.authenticated;
    if (!auth->success || (fresh && (!s_gate || !s_link.confirmed)) ||
            (!fresh && !_current_peer(auth->bd_addr)))
    {
        LOG_W("authentication rejected reason=%u", auth->fail_reason);
        _link_close();
        return;
    }
    esp_err_t result = ble_bd_store_verify(auth, fresh);
    if (result != ESP_OK)
    {
        LOG_W("bond verification failed status=%d mode=%u", result, auth->auth_mode);
        _link_close();
        return;
    }
    if (s_link.authenticated)
    {
        return;
    }
    const uint32_t generation = s_link.generation;
    uint16_t conn = s_link.conn;
    const ble_gap_manager_event_t gap =
    {
        .type = BLE_GAP_MANAGER_EVENT_ENCRYPT_CHANGE,
        .identity = { .generation = generation, .conn_handle = conn, .kind = BLE_LINK_OPERATION_ENCRYPT_CHANGE },
        .conn_handle = conn, .encrypted = true,
    };
    ble_gap_manager_handle_event(&gap);
    ble_link_gatt_update_identity(generation, conn, auth->addr_type, auth->bd_addr);
    ble_link_session_handle_event(generation, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED);
    ble_link_session_handle_event(generation, BLE_LINK_SESSION_EVENT_SC_BOND_VERIFIED);
    ble_link_session_set_identity_known(generation, true);
    if (fresh && ble_link_session_set_authorization(true, 0) != ESP_OK)
    {
        _link_close();
        return;
    }
    s_link.authenticated = true;
    s_link.pairing = false;
    ble_link_recovery_authenticated(&s_recovery, generation);
    ble_link_session_set_recovery(generation, false);
    if (s_database_pending)
    {
        s_link.database_sent = ble_bd_service_changed(s_link.peer) == ESP_OK;
        if (!s_link.database_sent)
        {
            LOG_W("Service Changed submission failed");
        }
    }
    ble_bd_restore_subscriptions(conn, generation);
    ble_stream_link_changed(generation);
    /* The phone requests 2M with its high-priority connection interval
     * on the first CoC. Let it own the PHY update on both hosts. */
    esp_ble_gap_set_pkt_data_len(s_link.peer, BLE_STREAM_LINK_OCTETS);
    LOG_I("authenticated gen=%lu new=%d", (unsigned long)generation, fresh);
    ble_link_service_wake_owner();
    ble_bd_wake();
}

static void _gap(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    if (event == ESP_GAP_BLE_REMOVE_BOND_DEV_COMPLETE_EVT)
    {
        ble_bd_store_removed(param);
        return;
    }
    switch (event)
    {
    case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
        LOG_I("connection status=%u interval_us=%u latency=%u timeout_ms=%u",
              param->update_conn_params.status, param->update_conn_params.conn_int * 1250U,
              param->update_conn_params.latency, param->update_conn_params.timeout * 10U);
        break;
    case ESP_GAP_BLE_SET_PKT_LENGTH_COMPLETE_EVT:
        LOG_I("DLE status=%u tx=%u rx=%u", param->pkt_data_length_cmpl.status,
              param->pkt_data_length_cmpl.params.tx_len, param->pkt_data_length_cmpl.params.rx_len);
        break;
    case ESP_GAP_BLE_PHY_UPDATE_COMPLETE_EVT:
        LOG_I("PHY status=%u tx=%u rx=%u", param->phy_update.status,
              param->phy_update.tx_phy, param->phy_update.rx_phy);
        break;
    case ESP_GAP_BLE_SEC_REQ_EVT:
    {
        uint8_t *address = param->ble_security.ble_req.bd_addr;
        ble_bd_lock();
        esp_ble_gap_security_rsp(address, _can_pair(address));
        ble_bd_unlock();
        break;
    }
    case ESP_GAP_BLE_NC_REQ_EVT:
        ble_bd_lock();
        _prompt(&param->ble_security.key_notif);
        ble_bd_unlock();
        break;
    case ESP_GAP_BLE_PASSKEY_REQ_EVT:
        esp_ble_passkey_reply(param->ble_security.ble_req.bd_addr, false, 0);
        break;
    case ESP_GAP_BLE_AUTH_CMPL_EVT:
        ble_bd_lock();
        _authenticated(&param->ble_security.auth_cmpl);
        ble_bd_unlock();
        break;
    default:
        ble_bd_adv_event(event, param);
        break;
    }
}

static esp_err_t _security(void)
{
    const struct
    {
        esp_ble_sm_param_t type;
        uint8_t value;
    } settings[] =
    {
        { ESP_BLE_SM_AUTHEN_REQ_MODE, ESP_LE_AUTH_REQ_SC_MITM_BOND },
        { ESP_BLE_SM_IOCAP_MODE, ESP_IO_CAP_IO },
        { ESP_BLE_SM_MIN_KEY_SIZE, 16 },
        { ESP_BLE_SM_MAX_KEY_SIZE, 16 },
        { ESP_BLE_SM_SET_INIT_KEY, ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK },
        { ESP_BLE_SM_SET_RSP_KEY, ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK },
        { ESP_BLE_SM_ONLY_ACCEPT_SPECIFIED_SEC_AUTH, ESP_BLE_ONLY_ACCEPT_SPECIFIED_AUTH_ENABLE },
    };
    for (size_t i = 0; i < sizeof(settings) / sizeof(settings[0]); ++i)
    {
        uint8_t value = settings[i].value;
        esp_err_t result = esp_ble_gap_set_security_param(settings[i].type, &value, sizeof(value));
        if (result != ESP_OK)
        {
            return result;
        }
    }
    return ESP_OK;
}

static void _tx_lock(void *arg)
{
    (void)arg;
    xSemaphoreTakeRecursive(s_tx_lock, portMAX_DELAY);
}

static void _tx_unlock(void *arg)
{
    (void)arg;
    xSemaphoreGiveRecursive(s_tx_lock);
}

static bool _pending(uint16_t conn)
{
    (void)conn;
    return atomic_load(&s_indication) != 0;
}

static esp_err_t _notify(uint16_t conn, uint16_t attr, const uint8_t *bytes, size_t length)
{
    return ble_bd_send(conn, attr, bytes, length, false);
}

/* Stream notifications run on bt_link with the link lock held. Bluedroid
 * reports success without a value, so allow only one pending snapshot. */
bool ble_stream_notify(uint16_t handle, uint16_t attr, const uint8_t *value, size_t length)
{
    if (!ble_bd_link_current(handle) || s_link.notify_deadline ||
            ble_bd_send(handle, attr, value, length, false) != ESP_OK)
    {
        return false;
    }
    s_link.notify_handle = attr;
    s_link.notify_deadline = esp_timer_get_time() + NOTIFY_TIMEOUT_US;
    return true;
}

static esp_err_t _indicate(uint16_t conn, uint16_t attr, const uint8_t *bytes, size_t length)
{
    /* Device Link calls this with its engine locked. Never take the link lock
     * here: a BTC disconnect may be waiting to clear that same engine. */
    _tx_lock(NULL);
    ble_link_operation_identity_t identity;
    esp_err_t result = ble_tx_scheduler_get_in_flight_identity(&identity);
    if (result == ESP_OK && (atomic_load(&s_indication) ||
                             identity.generation != ble_stream_authorized_generation(conn, false)))
    {
        result = ESP_ERR_INVALID_STATE;
    }
    if (result == ESP_OK)
    {
        result = ble_bd_send(conn, attr, bytes, length, true);
    }
    if (result == ESP_OK)
    {
        s_tx = identity;
        s_tx_deadline = esp_timer_get_time() + INDICATION_TIMEOUT_US;
        atomic_store(&s_indication, identity.token);
        ble_bd_wake();
    }
    _tx_unlock(NULL);
    return result;
}

void ble_bd_confirmed(const struct gatts_conf_evt_param *confirmation)
{
    /* Bluedroid queues congested ATT packets and still expects the peer
     * confirmation for an indication. Keep the original token and timeout. */
    if (confirmation->handle != ble_link_gatt_server_tx_handle())
    {
        ble_bd_lock();
        if (confirmation->handle == s_link.notify_handle && ble_bd_link_current(confirmation->conn_id))
        {
            /* A late success after a timeout has no payload. Always check
             * explicit errors against the last snapshot, even after success. */
            if (confirmation->status == ESP_GATT_OK || confirmation->status == ESP_GATT_CONGESTED ||
                    ble_stream_network_notify_failed(s_link.conn, confirmation->handle, s_link.generation,
                            confirmation->len ? confirmation->value : NULL, confirmation->len))
            {
                s_link.notify_deadline = 0;
            }
        }
        ble_bd_unlock();
        return;
    }
    if (confirmation->status == ESP_GATT_CONGESTED)
    {
        return;
    }
    _tx_lock(NULL);
    if (!atomic_load(&s_indication) || confirmation->conn_id != s_tx.conn_handle)
    {
        _tx_unlock(NULL);
        return;
    }
    const ble_port_event_t event =
    {
        .type = BLE_PORT_EVENT_NOTIFY_TX,
        .identity = s_tx,
        .conn_handle = confirmation->conn_id,
        .attr_handle = confirmation->handle,
        .indication = true,
        .tx_result = confirmation->status == ESP_GATT_OK ? BLE_PORT_TX_CONFIRMED : BLE_PORT_TX_ERROR,
    };
    atomic_store(&s_indication, 0);
    _tx_unlock(NULL);
    ble_tx_scheduler_handle_notify_tx(&event);
    ble_link_service_wake_owner();
}

static void _completed(const ble_tx_scheduler_result_t *result, void *arg)
{
    (void)arg;
    if (result->kind == BLE_TX_SCHEDULER_KIND_INDICATE && result->flow_id)
    {
        ble_link_service_tx_completed(&result->identity, result->status);
    }
}

static const ble_port_ops_t s_ops =
{
    .adv_start = ble_bd_adv_start,
    .adv_stop = ble_bd_adv_stop,
    .notify = _notify,
    .indicate = _indicate,
};

static uint32_t _remaining(uint32_t wait, uint64_t us)
{
    return us < (uint64_t)wait * 1000 ? (uint32_t)((us + 999) / 1000) : wait;
}

static uint32_t _link_poll(uint32_t wait, ble_port_event_t *lost)
{
    const int64_t now = esp_timer_get_time();
    if (now >= s_link.check_at)
    {
        /* IDF queries its local LE link table without sending radio traffic.
         * Only a missing entry is evidence of a lost DISCONNECT callback. */
        esp_gap_conn_params_t params;
        if (esp_ble_get_current_conn_params(s_link.peer, &params) == ESP_ERR_NOT_FOUND)
        {
            LOG_W("ACL gone without disconnect event gen=%lu", (unsigned long)s_link.generation);
            _link_retire(ESP_GATT_CONN_UNKNOWN, lost);
            return wait;
        }
        if (s_link.closing)
        {
            _link_request_disconnect();
        }
        else
        {
            s_link.check_at = now + LINK_CHECK_US;
        }
    }
    uint32_t timed_out = 0;
    _tx_lock(NULL);
    if (atomic_load(&s_indication))
    {
        if (now >= s_tx_deadline)
        {
            timed_out = atomic_exchange(&s_indication, 0);
        }
        else
        {
            wait = _remaining(wait, s_tx_deadline - now);
        }
    }
    _tx_unlock(NULL);
    if (timed_out)
    {
        /* Bluedroid confirmations carry no application token. Retire this
         * ACL before another response can reuse its attribute handle. */
        _link_close();
        ble_tx_scheduler_handle_indication_timeout(timed_out);
    }
    if (!s_link.closing)
    {
        const uint64_t remaining = ble_bd_stream_poll(now);
        if (!remaining)
        {
            LOG_W("CoC close timed out, closing link");
            _link_close();
        }
        else
        {
            wait = _remaining(wait, remaining);
        }
    }
    if (s_link.closing)
    {
        return _remaining(wait, s_link.check_at - now);
    }
    const uint32_t generation = s_link.generation;
    if (s_link.notify_deadline)
    {
        if (now >= s_link.notify_deadline)
        {
            s_link.notify_deadline = 0;
            ble_stream_network_notify_failed(s_link.conn, s_link.notify_handle, generation, NULL, 0);
        }
        else
        {
            wait = _remaining(wait, s_link.notify_deadline - now);
        }
    }
    if (ble_link_recovery_remaining_us(&s_recovery, now) == 0)
    {
        const ble_recovery_action_t action = ble_link_recovery_poll(&s_recovery,
            generation, s_link.conn, _recoverable() && !s_link.authenticated, now);
        if (action == BLE_RECOVERY_TERMINATE)
        {
            esp_err_t result = esp_ble_gap_disconnect(s_link.peer);
            ble_link_recovery_result(&s_recovery, result == ESP_OK ? BLE_RECOVERY_ACCEPTED :
                                     BLE_RECOVERY_FAILED, now);
            if (result == ESP_OK)
            {
                s_link.check_at = now + DISCONNECT_RETRY_US;
            }
        }
        if (s_recovery.phase == BLE_RECOVERY_FAULT && !s_link.authenticated && _recoverable())
        {
            LOG_W("authentication recovery unconfirmed gen=%lu", (unsigned long)generation);
            _link_begin_close();
            if (action == BLE_RECOVERY_UNCONFIRMED)
            {
                _link_request_disconnect();
            }
            else
            {
                /* The final submission just failed. Back off before retrying. */
                s_link.check_at = now + DISCONNECT_RETRY_US;
            }
        }
        ble_link_session_set_recovery(generation, ble_link_recovery_pending(&s_recovery));
        ble_link_service_wake_owner();
    }
    wait = _remaining(wait, s_link.check_at - now);
    return _remaining(wait, ble_link_recovery_remaining_us(&s_recovery, now));
}

static uint32_t _maintenance(uint32_t wait)
{
    ble_port_event_t lost = {0};
    ble_bd_lock();
    const uint32_t stream_wait = ble_stream_poll(atomic_exchange(&s_pump, false));
    if (stream_wait < wait)
    {
        wait = stream_wait;
    }
    if (s_link.generation || s_link.closing)
    {
        wait = _link_poll(wait, &lost);
    }
    const bool idle = !s_link.generation && !s_link.closing &&
                      ble_adv_manager_get_state() == BLE_ADV_MANAGER_STATE_STOPPED;
    const bool clear = idle && s_revoke_result != ESP_OK;
    const bool cleanup = idle && s_cleanup;
    ble_bd_unlock();
    if (lost.identity.generation)
    {
        _dispatch(&lost);
    }
    if (clear || cleanup)
    {
        /* Admission is paused. Bond removal completes on BTC and must never
         * be waited for under the callback lock. */
        const esp_err_t result = clear ? ble_bd_store_clear() : ble_bd_store_cleanup();
        ble_bd_lock();
        if (clear)
        {
            s_revoke_result = result;
        }
        if (result == ESP_OK)
        {
            if (!ble_bd_store_bound())
            {
                ble_link_session_set_authorization(false, 0);
            }
            s_cleanup = false;
            ble_adv_manager_resume_after_cleanup(s_cleanup_fast && _recoverable());
            s_cleanup_fast = false;
        }
        else
        {
            LOG_W("peer cleanup pending result=%d", result);
            wait = _remaining(wait, 500000);
        }
        ble_bd_unlock();
        ble_link_service_wake_owner();
    }
    return wait;
}

static void _worker(void *arg)
{
    (void)arg;
    while (!atomic_load(&s_stopping))
    {
        uint32_t wait = _maintenance(ble_bd_adv_poll());
        const TickType_t ticks = wait == UINT32_MAX ? portMAX_DELAY : pdMS_TO_TICKS(wait);
        xSemaphoreTake(s_wake, ticks);
    }
    xSemaphoreGive(s_exit);
    vTaskDelete(NULL);
}

static esp_err_t _revoke(void)
{
    ble_bd_lock();
    /* A poll must not wake a retry early or release the service's advertising
     * pause between the final journal erase and the RAM state update. */
    esp_err_t result = s_revoke_result;
    if (result == ESP_OK)
    {
        bool pending;
        result = ble_revoke_journal_pending(&pending);
        if (result == ESP_OK && pending)
        {
            s_revoke_result = ESP_ERR_NOT_FINISHED;
            result = s_revoke_result;
            s_gate = false;
            _link_close();
            ble_bd_wake();
        }
    }
    ble_bd_unlock();
    return result;
}

static esp_err_t _gate(bool open)
{
    const TickType_t start = xTaskGetTickCount();
    while (ble_adv_manager_get_state() != BLE_ADV_MANAGER_STATE_STOPPED)
    {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(HOST_WAIT_MS))
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    ble_bd_lock();
    if (open && (s_draining || s_revoke_result != ESP_OK || s_cleanup ||
                 ble_bd_store_bound() || s_link.generation || s_link.closing))
    {
        ble_bd_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    s_gate = open;
    if (!open && s_link.pairing && !s_link.authenticated)
    {
        _link_close();
    }
    ble_bd_unlock();
    return ESP_OK;
}

static esp_err_t _drain(void)
{
    ble_bd_lock();
    s_draining = true;
    s_gate = false;
    _link_close();
    ble_bd_unlock();
    ble_bd_wake();
    return ESP_OK;
}

static bool _cleanup_pending(void)
{
    ble_bd_lock();
    const bool pending = s_link.generation || s_link.closing || s_revoke_result != ESP_OK || s_cleanup ||
                         ble_adv_manager_get_state() != BLE_ADV_MANAGER_STATE_STOPPED;
    ble_bd_unlock();
    return pending;
}

static esp_err_t _storage_error(void)
{
    return atomic_load(&s_storage_error);
}

static esp_err_t _factory_reset(void)
{
    esp_err_t result = bt_headset_host_reset();
    if (result == ESP_OK)
    {
        result = ble_bd_store_reset();
    }
    if (result == ESP_OK)
    {
        result = ble_link_session_set_authorization(false, 0);
    }
    return result;
}

void ble_bd_profile_ready(esp_err_t result)
{
    s_profile_result = result;
    xSemaphoreGive(s_ready);
}

esp_err_t ble_bd_wait_profile(void)
{
    return xSemaphoreTake(s_ready, pdMS_TO_TICKS(HOST_WAIT_MS)) == pdTRUE ?
           s_profile_result : ESP_ERR_TIMEOUT;
}

static esp_err_t _sync(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return s_online ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static esp_err_t _init(void)
{
    if (!s_lock)
    {
        s_lock = xSemaphoreCreateRecursiveMutexStatic(&s_link_buffer);
        s_tx_lock = xSemaphoreCreateRecursiveMutexStatic(&s_tx_buffer);
        s_ready = xSemaphoreCreateBinaryStatic(&s_ready_buffer);
        s_wake = xSemaphoreCreateBinaryStatic(&s_wake_buffer);
        s_exit = xSemaphoreCreateBinaryStatic(&s_exit_buffer);
    }
    memset(&s_link, 0, sizeof(s_link));
    s_gate = false;
    s_cleanup = false;
    s_cleanup_fast = false;
    s_draining = false;
    s_revoke_result = ESP_OK;
    ble_link_recovery_reset(&s_recovery);
    atomic_store(&s_storage_error, ESP_OK);
    atomic_store(&s_indication, 0);
    atomic_store(&s_stopping, false);
    atomic_store(&s_pump, false);
    xSemaphoreTake(s_ready, 0);
    ble_gap_manager_init();
    ble_bd_adv_init(&s_ops);
    static const ble_tx_scheduler_config_t scheduler =
    {
        .queue_depth = CONFIG_BLE_RUNTIME_TX_QUEUE_DEPTH,
        .max_frame_bytes = DEVICE_LINK_V1_MAX_ATT_VALUE_BYTES,
        .ops = &s_ops,
        .completed = _completed,
        .lock = _tx_lock,
        .unlock = _tx_unlock,
    };
    ESP_RETURN_ON_ERROR(ble_tx_scheduler_init(&scheduler), DBG_TAG, "TX scheduler");
    ble_link_service_set_indication_pending(_pending);
    if (!s_gatt_initialized)
    {
        const ble_link_gatt_config_t config = { .boot_id = esp_random() | 1U, .att_mtu = 23 };
        ESP_RETURN_ON_ERROR(ble_link_gatt_init(&config), DBG_TAG, "Device Link GATT");
        ESP_RETURN_ON_ERROR(ble_stream_register(), DBG_TAG, "stream GATT");
        ESP_RETURN_ON_ERROR(ble_gatt_registry_seal(), DBG_TAG, "GATT registry");
        s_gatt_initialized = true;
    }
    else
    {
        ESP_RETURN_ON_ERROR(ble_link_gatt_restart(), DBG_TAG, "restart GATT");
    }
    return ESP_OK;
}

static esp_err_t _start(void)
{
    esp_bt_controller_config_t config = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_bluedroid_config_t host = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_bt_controller_init(&config), DBG_TAG, "controller init");
    ESP_RETURN_ON_ERROR(esp_bt_controller_enable(ESP_BT_MODE_BTDM), DBG_TAG, "BTDM enable");
    ESP_RETURN_ON_ERROR(esp_bluedroid_init_with_cfg(&host), DBG_TAG, "Bluedroid init");
    ESP_RETURN_ON_ERROR(esp_bluedroid_enable(), DBG_TAG, "Bluedroid enable");
    ESP_RETURN_ON_ERROR(esp_ble_gap_register_callback(_gap), DBG_TAG, "GAP callback");
    ESP_RETURN_ON_ERROR(esp_ble_gap_set_device_name("MT"), DBG_TAG, "LE name");
    ESP_RETURN_ON_ERROR(_security(), DBG_TAG, "LE security");
    ESP_RETURN_ON_ERROR(ble_bd_gatt_init(), DBG_TAG, "GATT init");
    ESP_RETURN_ON_ERROR(ble_bd_wait_profile(), DBG_TAG, "GATT database");
    const esp_err_t storage = ble_bd_store_init();
    atomic_store(&s_storage_error, storage);
    ESP_RETURN_ON_ERROR(storage, DBG_TAG, "restore BLE bond");
    ESP_RETURN_ON_ERROR(ble_link_session_set_authorization(ble_bd_store_bound(), 0), DBG_TAG, "restore binding");
    ESP_RETURN_ON_ERROR(ble_stream_start(), DBG_TAG, "LE CoC");
    if (xTaskCreatePinnedToCore(_worker, "bt_link", 4096, NULL, 6, NULL,
                                CONFIG_BT_BLUEDROID_PINNED_TO_CORE) != pdPASS)
    {
        return ESP_ERR_NO_MEM;
    }
    s_worker_started = true;
    s_profiles = true;
    ESP_RETURN_ON_ERROR(bt_headset_host_start(), DBG_TAG, "headset profiles");
    s_online = true;
    const ble_port_event_t event = { .type = BLE_PORT_EVENT_SYNC };
    ble_adv_manager_handle_event(&event);
    _dispatch(&event);
    LOG_I("BTDM ready, phone=%d", ble_bd_store_bound());
    return ESP_OK;
}

static esp_err_t _stop(void)
{
    if (s_profiles)
    {
        ESP_RETURN_ON_ERROR(bt_headset_host_stop(), DBG_TAG, "headset stop");
        s_profiles = false;
    }
    if (s_online)
    {
        ble_adv_manager_set_pause_reason(BLE_ADV_MANAGER_PAUSE_REASON_SERVICE_SHUTDOWN, true);
        _drain();
        const TickType_t start = xTaskGetTickCount();
        while (_cleanup_pending())
        {
            if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(HOST_WAIT_MS))
            {
                return ESP_ERR_TIMEOUT;
            }
            vTaskDelay(1);
        }
        s_online = false;
    }
    ESP_RETURN_ON_ERROR(ble_stream_stop(), DBG_TAG, "stream drain");
    if (s_worker_started)
    {
        atomic_store(&s_stopping, true);
        ble_bd_wake();
        if (xSemaphoreTake(s_exit, pdMS_TO_TICKS(HOST_WAIT_MS)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        s_worker_started = false;
    }
    ble_bd_lock();
    ble_stream_release();
    ble_bd_unlock();
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED)
    {
        ESP_RETURN_ON_ERROR(esp_bluedroid_disable(), DBG_TAG, "Bluedroid disable");
    }
    return ESP_OK;
}

static esp_err_t _deinit(void)
{
    if (esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED)
    {
        ESP_RETURN_ON_ERROR(esp_bluedroid_deinit(), DBG_TAG, "Bluedroid deinit");
    }
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED)
    {
        ESP_RETURN_ON_ERROR(esp_bt_controller_disable(), DBG_TAG, "controller disable");
    }
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED)
    {
        ESP_RETURN_ON_ERROR(esp_bt_controller_deinit(), DBG_TAG, "controller deinit");
    }
    ble_tx_scheduler_deinit();
    ble_adv_manager_deinit();
    ble_link_gatt_reset();
    ble_link_session_reset();
    return ESP_OK;
}

const ble_runtime_host_port_t *ble_runtime_port_get(void)
{
    static const ble_runtime_host_port_t port =
    {
        .init = _init,
        .start = _start,
        .set_pairing_gate = _gate,
        .reset_peer_store = _factory_reset,
        .stop = _stop,
        .deinit = _deinit,
        .wait_for_host_sync = _sync,
        .begin_cleanup_drain = _drain,
        .cleanup_pending = _cleanup_pending,
        .storage_error = _storage_error,
        .request_disconnect = _disconnect,
        .numeric_comparison_reply = _reply,
        .numeric_comparison_cancel = _cancel,
        .revoke_binding = _revoke,
        .configure_recovery = _configure_recovery,
        .repair_needed = ble_bd_repair_needed,
        .is_busy = bt_headset_is_busy,
    };
    return &port;
}
