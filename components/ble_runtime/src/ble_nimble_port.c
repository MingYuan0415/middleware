#include <inttypes.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "sdkconfig.h"

#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
    #include "esp_hosted_bt_host_stack.h"
#endif

#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "nvs.h"

#include "host/ble_att.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_hs.h"
#include "host/ble_sm.h"
#include "host/ble_store.h"
#include "nimble/nimble_npl.h"
#include "nimble/nimble_port.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

#include "ble_adv_manager.h"
#include "ble_nimble_adv_start.h"
#include "ble_nimble_gatt_database.h"
#include "ble_nimble_host.h"
#include "ble_nimble_link_events.h"
#include "ble_nimble_peer_identity.h"
#include "ble_nimble_pairing_gate.h"
#include "ble_revoke_journal.h"
/* Internal host-owned Numeric Comparison state machine. */
#include "ble_nimble_smp_io.h"
#include "ble_nimble_smp_policy.h"
#include "ble_nimble_store_guard.h"
#include "ble_nimble_store_restore_audit.h"
#include "ble_nimble_store_reset.h"
#include "ble_gap_manager.h"
#include "ble_gatt_registry.h"
#include "ble_stream.h"
#include "ble_nimble_port.h"
#include "ble_nimble_port_task_config.h"

#include "ble_port_ops.h"

#include "ble_link_service.h"
#include "ble_link_sec_state.h"
#include "ble_link_gatt.h"
#include "ble_link_cleanup_obligation.h"
#include "ble_nimble_tx_tracker.h"
#include "ble_link_session.h"
#include "ble_link_timer_deadline.h"
#include "ble_link_recovery.h"
#include "ble_link_metrics.h"
#include "ble_runtime.h"
#include "ble_tx_scheduler.h"
#include "device_link_v1.h"
static ble_nimble_smp_io_t s_smp_io;
static bool s_smp_io_initialized;
#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
    /* The hosted CP controller is brought up before nimble_port_init() and torn
    * down after nimble_port_deinit(); it must survive BLE runtime restarts. */
    static bool s_hosted_bt_ready;
#endif
static atomic_bool s_acl_pairing_attempted = false;
static void _ble_nimble_port_wake_timer_owner(void *arg);

static const char *const TAG = "ble_nimble_port";

#define BLE_NIMBLE_PORT_STORE_NAMESPACE "nimble_bond"
#define BLE_NIMBLE_PORT_STORE_KEY_BYTES 16U
#define BLE_NIMBLE_PORT_RPA_KEY_PREFIX "rpa_rec"

_Static_assert(BLE_ADDR_PUBLIC == BLE_NIMBLE_PEER_ADDR_PUBLIC,
               "NimBLE public address type changed");
_Static_assert(BLE_ADDR_RANDOM == BLE_NIMBLE_PEER_ADDR_RANDOM,
               "NimBLE random address type changed");
_Static_assert(BLE_ADDR_PUBLIC_ID == BLE_NIMBLE_PEER_ADDR_PUBLIC_ID,
               "NimBLE public identity address type changed");
_Static_assert(BLE_ADDR_RANDOM_ID == BLE_NIMBLE_PEER_ADDR_RANDOM_ID,
               "NimBLE random identity address type changed");
_Static_assert(BLE_SM_IOACT_NUMCMP == BLE_NIMBLE_SMP_PASSKEY_ACTION_NUMCMP,
               "NimBLE numeric-comparison action changed");
_Static_assert(BLE_SM_PAIR_KEY_SZ_MAX == BLE_NIMBLE_SMP_PAIR_KEY_SIZE_MAX,
               "NimBLE max pairing key size changed");
_Static_assert(BLE_HS_CONN_HANDLE_NONE == BLE_NIMBLE_SMP_CONN_HANDLE_NONE,
               "NimBLE missing-connection handle changed");

/* ESP-IDF v6.1 exposes this controller-privacy operation only through an
 * internal header. The fixed source and build mode are pinned by the runtime
 * assumptions test. */
int ble_hs_pvcy_remove_entry(uint8_t addr_type, const uint8_t *addr);

static esp_err_t _ble_nimble_port_queue_provisional_unpair(
    const ble_link_operation_identity_t *identity, bool terminate_conn);
static esp_err_t _ble_nimble_port_queue_terminal_provisional_unpair(
    const ble_link_operation_identity_t *terminal_identity);
static void _ble_nimble_port_clear_provisional_tracking(void);

#define DBG_TAG "ble_nimble_port"
#include "mt_log.h"

#define BLE_NIMBLE_PORT_INDICATION_TIMEOUT_MS 2000U
#define BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS 10000U
#define BLE_NIMBLE_PORT_ADV_QUIT_TIMEOUT_MS 2000U
#define BLE_NIMBLE_PORT_ACCESS_BUFFER_BYTES 512U
/* Profile framing caps one ATT value at 495 bytes (preferred ATT MTU 498
 * minus the three-byte ATT write header); the negotiated MTU must never
 * exceed it on the server side. */
#define BLE_NIMBLE_PORT_PREFERRED_ATT_MTU DEVICE_LINK_V1_REQUIRED_ATT_MTU
#define BLE_NIMBLE_PORT_MAX_ATT_VALUE_BYTES DEVICE_LINK_V1_MAX_ATT_VALUE_BYTES
#define BLE_NIMBLE_PORT_ADV_QUEUE_DEPTH 4U
#define BLE_NIMBLE_PORT_ADV_TASK_STACK 2048U
#define BLE_NIMBLE_PORT_ADV_TASK_PRIORITY 2U
#define BLE_NIMBLE_PORT_LINK_TIMER_PRIORITY 1U
#define BLE_NIMBLE_PORT_SECURITY_COMMAND_DELAY_MS 50U
#define BLE_NIMBLE_PORT_OWNER_QUIT_SEND_MS 100U
#define BLE_NIMBLE_PORT_REVOKE_RETRIES 3U
#define BLE_NIMBLE_PORT_REVOKE_WAIT_RETRIES 200U
#define BLE_NIMBLE_PORT_REVOKE_WAIT_MS 10U
#define BLE_NIMBLE_PORT_TERMINATE_RETRY_MS 100U
#define BLE_NIMBLE_PORT_TX_TRACKER_CAPACITY \
    (CONFIG_BLE_RUNTIME_TX_QUEUE_DEPTH + 1U)

/**
 * @brief Tear down the link-session security for one failure path.
 *
 * A terminal transmission or session failure must close the session in
 * every layer: the link-session reducer (generation-scoped) and the
 * service transaction gate. Calling only some of these leaves a
 * half-open session that a later request could mistake for authenticated.
 *
 * @param[in] identity Exact connection and indication identity.
 */
static esp_err_t _ble_nimble_port_link_abort(
    const ble_link_operation_identity_t *identity)
{
    if (identity == NULL || identity->generation == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    ble_stream_abort(identity->generation);
    return ble_link_service_clear_session_state_if_current(identity);
}

static void _ble_nimble_port_zeroize(void *data, size_t size)
{
    volatile uint8_t *bytes = (volatile uint8_t *)data;

    for (size_t i = 0U; i < size; ++i)
    {
        bytes[i] = 0U;
    }
}

#if CONFIG_BT_NIMBLE_PINNED_TO_CORE == 0
    #define BLE_NIMBLE_PORT_HOST_CORE 0
#elif CONFIG_BT_NIMBLE_PINNED_TO_CORE == 1
    #define BLE_NIMBLE_PORT_HOST_CORE 1
#else
    #define BLE_NIMBLE_PORT_HOST_CORE tskNO_AFFINITY
#endif

typedef enum
{
    BLE_NIMBLE_PORT_ADV_CMD_START = 0,
    BLE_NIMBLE_PORT_ADV_CMD_STOP,
    BLE_NIMBLE_PORT_ADV_CMD_QUIT,
} ble_nimble_port_adv_cmd_type_t;

typedef struct ble_nimble_port_adv_cmd
{
    ble_nimble_port_adv_cmd_type_t type;
    ble_port_adv_config_t config;
} ble_nimble_port_adv_cmd_t;
typedef struct ble_nimble_port
{
    SemaphoreHandle_t sync_semaphore;
    SemaphoreHandle_t adv_exit_semaphore;
    SemaphoreHandle_t adv_lock;
    TaskHandle_t adv_task;
    QueueHandle_t adv_queue;
    struct ble_gap_event_listener listener;
    bool listener_registered;
    bool link_gatt_initialized;
    const ble_port_ops_t *ops;
    atomic_bool started;
    bool deinitialized;
    bool link_security_initialized;
    bool nimble_init_attempted;
    atomic_bool quiescing;
    bool adv_quit_pending;
    bool owner_quit_pending;
    bool deinit_failed;
    esp_err_t deinit_error;
    ble_nimble_store_guard_t storage_guard;
    ble_nimble_store_callback_guard_t store_write_guard;
} ble_nimble_port_t;

static ble_nimble_port_t s_port;
static ble_nimble_host_t s_host;
static StaticSemaphore_t s_pairing_gate_ack_control;
static StaticSemaphore_t s_pairing_gate_lock_control;
static SemaphoreHandle_t s_pairing_gate_ack;
static SemaphoreHandle_t s_pairing_gate_lock;
static atomic_uint s_pairing_gate_requested_seq = 0U;
static atomic_uint s_pairing_gate_applied_seq = 0U;
static ble_nimble_pairing_gate_state_t s_pairing_gate_state;
static atomic_bool s_pairing_gate_event_queued = false;
static atomic_bool s_terminate_event_queued = false;
static atomic_bool s_cleanup_draining = false;
static atomic_bool s_cleanup_drain_event_queued = false;
static atomic_uint s_cleanup_drain_requested_seq = 0U;
static atomic_uint s_cleanup_drain_applied_seq = 0U;
static StaticSemaphore_t s_cleanup_drain_ack_control;
static StaticSemaphore_t s_cleanup_drain_lock_control;
static SemaphoreHandle_t s_cleanup_drain_ack;
static SemaphoreHandle_t s_cleanup_drain_lock;
/* False from init/reset until host synchronization and durable store
 * reconciliation both complete. The ADV owner checks this immediately before
 * every queued physical command. */
static atomic_bool s_adv_host_ready = false;

static uint8_t _ble_nimble_port_sm_sec_lvl(bool open)
{
    return open ? 0U : 1U;
}

static void _ble_nimble_port_pairing_gate_event(
    struct ble_npl_event *event)
{
    (void)event;
    for (;;)
    {
        const uint32_t sequence = atomic_load_explicit(
                                      &s_pairing_gate_requested_seq,
                                      memory_order_acquire);
        const bool open = ble_nimble_pairing_gate_effective_open(
                              &s_pairing_gate_state);

        ble_hs_cfg.sm_sec_lvl = _ble_nimble_port_sm_sec_lvl(open);
        atomic_store_explicit(&s_pairing_gate_applied_seq, sequence,
                              memory_order_release);
        if (s_pairing_gate_ack != NULL)
        {
            (void)xSemaphoreGive(s_pairing_gate_ack);
        }
        atomic_store_explicit(&s_pairing_gate_event_queued, false,
                              memory_order_release);
        if (atomic_load_explicit(&s_pairing_gate_requested_seq,
                                 memory_order_acquire) == sequence)
        {
            return;
        }
        /* A request that observed event_queued=false has already queued
         * this persistent event. Otherwise this callback owns the newer
         * request and applies it before returning. */
        if (atomic_exchange_explicit(&s_pairing_gate_event_queued, true,
                                     memory_order_acq_rel))
        {
            return;
        }
    }
}

static void _ble_nimble_port_cleanup_drain_event(
    struct ble_npl_event *event)
{
    (void)event;
    /* This callback is itself the barrier: it runs on the default host event
     * queue after every callback queued before the shutdown request. */
    ble_nimble_pairing_gate_request(&s_pairing_gate_state, false);
    (void)ble_nimble_pairing_gate_set_hold(
        &s_pairing_gate_state, BLE_NIMBLE_PAIRING_GATE_HOLD_DRAIN, true);
    if (s_smp_io_initialized)
    {
        ble_nimble_smp_io_close(&s_smp_io);
        _ble_nimble_port_wake_timer_owner(NULL);
    }
    ble_hs_cfg.sm_sec_lvl = 1;
    const uint32_t sequence = atomic_load_explicit(
                                  &s_cleanup_drain_requested_seq,
                                  memory_order_acquire);

    atomic_store_explicit(&s_cleanup_drain_applied_seq, sequence,
                          memory_order_release);
    atomic_store_explicit(&s_cleanup_drain_event_queued, false,
                          memory_order_release);
    if (s_cleanup_drain_ack != NULL)
    {
        (void)xSemaphoreGive(s_cleanup_drain_ack);
    }
}

static esp_err_t _ble_nimble_port_apply_pairing_gate_state(void)
{
    if (s_pairing_gate_ack == NULL || s_pairing_gate_lock == NULL ||
            !s_port.started || s_port.quiescing || !ble_hs_synced())
    {
        return ESP_ERR_INVALID_STATE;
    }
    (void)xSemaphoreTake(s_pairing_gate_lock, portMAX_DELAY);
    while (xSemaphoreTake(s_pairing_gate_ack, 0U) == pdTRUE)
    {
        /* Drain an acknowledgement left by a timed-out earlier caller. */
    }
    const uint32_t current = atomic_load_explicit(
                                 &s_pairing_gate_requested_seq,
                                 memory_order_acquire);

    if (current == UINT32_MAX)
    {
        (void)xSemaphoreGive(s_pairing_gate_lock);
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t sequence = current + 1U;

    atomic_store_explicit(&s_pairing_gate_requested_seq, sequence,
                          memory_order_release);
    if (!atomic_exchange_explicit(&s_pairing_gate_event_queued, true,
                                  memory_order_acq_rel))
    {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(),
                           &s_host.pairing_gate_event);
    }
    esp_err_t result = ESP_ERR_TIMEOUT;
    const TickType_t deadline = xTaskGetTickCount() +
                                pdMS_TO_TICKS(BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS);

    for (;;)
    {
        if (s_port.quiescing)
        {
            /* Teardown must be able to retire the adv task even while a
             * standby START is waiting for its host gate event. */
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        const TickType_t remaining = deadline - xTaskGetTickCount();

        if ((int32_t)remaining <= 0)
        {
            break;
        }
        const TickType_t slice = remaining < pdMS_TO_TICKS(50U) ?
                                 remaining : pdMS_TO_TICKS(50U);

        if (xSemaphoreTake(s_pairing_gate_ack, slice) == pdTRUE &&
                atomic_load_explicit(&s_pairing_gate_applied_seq,
                                     memory_order_acquire) == sequence)
        {
            result = ESP_OK;
            break;
        }
    }
    (void)xSemaphoreGive(s_pairing_gate_lock);
    LOG_I("gate apply result=%d seq=%lu", (int)result,
          (unsigned long)sequence);
    return result;
}

static esp_err_t _ble_nimble_port_set_pairing_gate(bool open)
{
    if (open && atomic_load_explicit(&s_cleanup_draining,
                                     memory_order_acquire))
    {
        return ESP_ERR_INVALID_STATE;
    }
    ble_nimble_pairing_gate_request(&s_pairing_gate_state, open);
    const esp_err_t result = _ble_nimble_port_apply_pairing_gate_state();

    if (result == ESP_OK && open &&
            !ble_nimble_pairing_gate_effective_open(&s_pairing_gate_state))
    {
        /* Preserve the requested OPEN so the last hold release can restore
         * it, but do not let a bindable ADV START claim that SMP opened. */
        return ESP_ERR_INVALID_STATE;
    }
    return result;
}

static esp_err_t _ble_nimble_port_apply_pairing_gate_context(void)
{
    if (ble_nimble_host_is_current(&s_host))
    {
        /* GAP admission and terminal callbacks already execute on the
         * persistent NimBLE host queue. Apply directly to avoid waiting on an
         * event behind the current callback; queued older events still read
         * the latest effective state. */
        ble_hs_cfg.sm_sec_lvl = _ble_nimble_port_sm_sec_lvl(
                                    ble_nimble_pairing_gate_effective_open(
                                        &s_pairing_gate_state));
        return ESP_OK;
    }
    return _ble_nimble_port_apply_pairing_gate_state();
}

static esp_err_t _ble_nimble_port_set_pairing_gate_hold(
    ble_nimble_pairing_gate_hold_t hold, bool active)
{
    if (!ble_nimble_pairing_gate_set_hold(
                &s_pairing_gate_state, hold, active))
    {
        return ESP_ERR_INVALID_ARG;
    }
    return _ble_nimble_port_apply_pairing_gate_context();
}

static bool _ble_nimble_port_bond_store_verified(
    const struct ble_gap_conn_desc *desc);
static bool _ble_nimble_port_pairing_window_open(void);
static void _ble_nimble_port_latch_storage_error(esp_err_t error);
static esp_err_t _ble_nimble_port_storage_error_load(void);
static esp_err_t _ble_nimble_port_audit_store_restore(void);
static esp_err_t _ble_nimble_port_reconcile_sync_storage(void);
static esp_err_t _ble_nimble_port_gap_handle_event(
    const ble_gap_manager_event_t *event);
static esp_err_t _ble_nimble_port_gap_snapshot(
    ble_gap_manager_snapshot_t *out);
static bool _ble_nimble_port_capture_connection_identity(
    ble_port_event_t *event, ble_link_operation_kind_t kind);
static bool _ble_nimble_port_connection_identity_matches(
    const ble_port_event_t *event, ble_link_operation_kind_t kind,
    uint32_t generation, uint16_t conn_handle);
static esp_err_t _ble_nimble_port_wait_for_adv_stopped(
    ble_adv_manager_pause_reason_t reason);
static esp_err_t _ble_nimble_port_queue_peer_unpair_address(
    const ble_addr_t *peer_id_addr, uint16_t conn_handle,
    bool terminate_conn);
static esp_err_t _ble_nimble_port_queue_peer_unpair(
    uint16_t conn_handle, bool terminate_conn);
static esp_err_t _ble_nimble_port_queue_provisional_unpair(
    const ble_link_operation_identity_t *identity, bool terminate_conn);
static int _ble_nimble_port_unpair_peer(const ble_addr_t *peer_id_addr);
static int _ble_nimble_port_store_status(
    struct ble_store_status_event *event, void *arg);
static esp_err_t _ble_nimble_port_reconcile_storage_locked(void);
static esp_err_t _ble_nimble_port_execute_revoke_locked(void);
static esp_err_t _ble_nimble_port_resume_revoke_locked(void);
static esp_err_t _ble_nimble_port_invalidate_authorization(void);
static esp_err_t _ble_nimble_port_delete_all_bonds(void);
static esp_err_t _ble_nimble_port_prepare_runtime_store_reset(void *context);
static esp_err_t _ble_nimble_port_clear_runtime_store(void *context);
static esp_err_t _ble_nimble_port_erase_store_namespace(void);
static esp_err_t _ble_nimble_port_reset_erase_namespace(void *context);
static esp_err_t _ble_nimble_port_reset_audit_empty(void *context);
static esp_err_t _ble_nimble_port_collect_residuals(
    int obj_type, ble_addr_t *peers, size_t *count, size_t capacity);
static esp_err_t _ble_nimble_port_collect_durable_rpa_residuals(
    ble_addr_t *peers, size_t *count, size_t capacity);
static esp_err_t _ble_nimble_port_execute_revoke(void);
static bool _ble_nimble_port_store_object_is_bond(int object_type);
static esp_err_t _ble_nimble_port_production_adv_start(
    const ble_port_adv_config_t *config);
static esp_err_t _ble_nimble_port_production_adv_stop(uint32_t generation);
static esp_err_t _ble_nimble_port_production_notify(
    uint16_t conn_handle, uint16_t value_handle,
    const uint8_t *data, size_t len);
static esp_err_t _ble_nimble_port_production_indicate(
    uint16_t conn_handle, uint16_t value_handle,
    const uint8_t *data, size_t len);
static bool _ble_nimble_port_arm_indication_timeout(
    bool armed, const ble_link_operation_identity_t *identity);
static bool _ble_nimble_port_retain_terminate(
    const ble_link_operation_identity_t *identity);
static bool _ble_nimble_port_retain_rejected_terminate(uint16_t conn_handle);

static void _ble_nimble_port_tx_completed(
    const ble_tx_scheduler_result_t *result, void *arg)
{
    (void)arg;
    if (result == NULL)
    {
        return;
    }
    if (result->kind == BLE_TX_SCHEDULER_KIND_INDICATE &&
            result->token != 0U)
    {
        /* The scheduler may already have submitted the next frame. The
         * token-qualified disarm therefore retires only this frame's timer. */
        (void)_ble_nimble_port_arm_indication_timeout(
            false, &result->identity);
    }
    /* Only a tracked indication response belongs to the link service. The
     * completion callback records the fact; the Device Link worker performs
     * the next submit outside this host callback. */
    if (result->kind == BLE_TX_SCHEDULER_KIND_INDICATE &&
            result->flow_id != 0U)
    {
        (void)ble_link_service_tx_completed(&result->identity, result->status);
    }
}

static const ble_port_ops_t s_production_ops =
{
    .adv_start = _ble_nimble_port_production_adv_start,
    .adv_stop = _ble_nimble_port_production_adv_stop,
    .notify = _ble_nimble_port_production_notify,
    .indicate = _ble_nimble_port_production_indicate,
};

static void _ble_nimble_port_dispatch(const ble_port_event_t *event)
{
    (void)ble_event_router_dispatch(event);
}

static void _ble_nimble_port_gap_consumer(
    const ble_port_event_t *event, void *arg)
{
    (void)arg;
    ble_gap_manager_event_t manager_event;

    memset(&manager_event, 0, sizeof(manager_event));
    switch (event->type)
    {
    case BLE_PORT_EVENT_CONNECT:
        /* Connection admission runs in the GAP event handler before the
         * event is dispatched, so the manager must never be fed twice for
         * one ACL. A rejected CONNECT is dispatched with accepted=false and
         * must not be admitted here. */
        return;
    case BLE_PORT_EVENT_DISCONNECT:
        manager_event.type = BLE_GAP_MANAGER_EVENT_DISCONNECT;
        manager_event.identity = event->identity;
        manager_event.conn_handle = event->conn_handle;
        manager_event.reason = event->reason;
        break;
    case BLE_PORT_EVENT_MTU:
        manager_event.type = BLE_GAP_MANAGER_EVENT_MTU;
        manager_event.identity = event->identity;
        manager_event.conn_handle = event->conn_handle;
        manager_event.mtu = event->mtu;
        break;
    case BLE_PORT_EVENT_ENC_CHANGE:
        manager_event.type = BLE_GAP_MANAGER_EVENT_ENCRYPT_CHANGE;
        manager_event.identity = event->identity;
        manager_event.conn_handle = event->conn_handle;
        manager_event.encrypted = event->encrypted;
        break;
    case BLE_PORT_EVENT_SUBSCRIBE:
        manager_event.type = BLE_GAP_MANAGER_EVENT_SUBSCRIBE;
        manager_event.identity = event->identity;
        manager_event.conn_handle = event->conn_handle;
        manager_event.attr_handle = event->attr_handle;
        manager_event.subscribed = event->subscribed;
        manager_event.notify = event->notify;
        manager_event.indicate = event->indicate;
        break;
    case BLE_PORT_EVENT_ADV_COMPLETE:
        manager_event.type = BLE_GAP_MANAGER_EVENT_ADV_COMPLETE;
        break;
    case BLE_PORT_EVENT_RESET:
        manager_event.type = BLE_GAP_MANAGER_EVENT_RESET;
        break;
    default:
        return;
    }
    (void)_ble_nimble_port_gap_handle_event(&manager_event);
}

/* The indication confirmation deadline is retained independently of the
 * command queue; esp_timer callbacks are wake hints only. */
#define BLE_NIMBLE_PORT_TIMER_KIND_INDICATION 2U
#define BLE_NIMBLE_PORT_TIMER_KINDS BLE_LINK_TIMER_DEADLINE_SLOT_COUNT

#define BLE_NIMBLE_PORT_TIMER_REVISION_MAX 0x3fffffffU

typedef enum
{
    BLE_NIMBLE_PORT_CONTROL_REVOKE,
    BLE_NIMBLE_PORT_CONTROL_QUIT,
} ble_nimble_port_control_t;

static bool _ble_nimble_port_execute_unpair(
    const ble_link_cleanup_request_t *request);

/* One REVOKE command may be pending at a time: the owner sets this while
 * executing a revoke, so a worker retry cannot enqueue duplicates that
 * would re-run the full bond deletion after the journal is gone. */
static atomic_bool s_revoke_command_pending;
static atomic_int s_revoke_command_error;

/* The static queue carries retained security-control work only. Timer
 * deadlines never depend on queue capacity. */
static StaticQueue_t s_timer_queue_storage;
static ble_nimble_port_control_t s_timer_queue_items[16];
static QueueHandle_t s_timer_command_queue;
static TaskHandle_t s_timer_owner_task;
static atomic_uintptr_t s_timer_wake_task = 0U;
static atomic_uint s_timer_callbacks_active = 0U;
static SemaphoreHandle_t s_timer_exit;
static uint32_t s_timer_generation;
static uint16_t s_link_conn_handle;
static ble_nimble_adv_event_state_t s_adv_event_state;

static ble_link_timer_terminate_state_t s_terminate_obligation;
static ble_link_recovery_t s_recovery;
static ble_link_metrics_t s_metrics;
static bool (*s_recovery_permitted)(void);
static ble_link_rejected_terminate_state_t s_rejected_terminate_obligation;
static uint32_t s_rejected_terminate_token;
static bool s_rejected_terminate_exhausted;
static ble_link_cleanup_state_t s_cleanup_obligations;

/* Per-connection link security admission facts, driven by the GAP
 * listener. The reducer converges regardless of whether IDENTITY_RESOLVED
 * precedes or follows ENC_CHANGE, so a legal RPA reconnect is never
 * misclassified as an unknown peer. */
static ble_link_sec_state_t s_link_sec_state;
static uint16_t s_link_sec_conn;
static bool s_provisional_bond;
static bool s_provisional_bond_promoted;
static bool s_provisional_cleanup_queued;
static bool s_provisional_candidate_had_bond;
static bool s_provisional_peer_valid;
static uint32_t s_provisional_generation;
static uint16_t s_provisional_conn_handle;
static ble_addr_t s_provisional_peer;

/* Per-kind state is updated under s_link_state_lock. The revision advances
 * synchronously with each accepted identity update, so stale disarms are
 * no-ops and stale callbacks are only redundant wakeups. */
static uint32_t s_timer_epochs[BLE_NIMBLE_PORT_TIMER_KINDS];
static uint32_t s_operation_token;
static bool s_timer_exhausted[BLE_NIMBLE_PORT_TIMER_KINDS];
static esp_timer_handle_t s_timer_handles[BLE_NIMBLE_PORT_TIMER_KINDS];
static uint32_t s_timer_handle_epochs[BLE_NIMBLE_PORT_TIMER_KINDS];
static ble_link_timer_deadline_state_t s_timer_deadlines;

/* Serializes every link session/service access between the NimBLE host
 * task (GATT feed) and the timer owner task (idle/indication expiry). */
static SemaphoreHandle_t s_link_state_lock;

/* NimBLE's raw NOTIFY_TX callback carries no application token. Keep the
 * scheduler identity that was submitted to the host until the corresponding
 * callback arrives, so a late confirmation can never impersonate a newer
 * same-handle indication. Entries stay in submission order. */
static ble_nimble_tx_tracker_entry_t
s_tx_tracker_entries[BLE_NIMBLE_PORT_TX_TRACKER_CAPACITY];
static ble_nimble_tx_tracker_t s_tx_tracker;

/* Serializes storage reconciliation and revoke transactions between the
 * host task (on_sync resume + reconcile) and the timer owner task. */
static SemaphoreHandle_t s_storage_lock;


static bool _ble_nimble_port_smp_host_current(void *arg)
{
    (void)arg;
    return ble_nimble_host_is_current(&s_host);
}

static void _ble_nimble_port_wake_timer_owner(void *arg)
{
    (void)arg;
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(&s_timer_wake_task,
                                   memory_order_acquire);
    if (owner != NULL)
    {
        xTaskNotifyGive(owner);
    }
}

static uint64_t _ble_nimble_port_smp_now_us(void *arg)
{
    (void)arg;
    return (uint64_t)esp_timer_get_time();
}

static esp_err_t _ble_nimble_port_smp_current_connection(
    uint32_t *generation, uint16_t *conn_handle, void *arg)
{
    (void)arg;
    ble_gap_manager_snapshot_t snapshot;
    const esp_err_t result = _ble_nimble_port_gap_snapshot(&snapshot);
    if (result != ESP_OK || !snapshot.connected)
    {
        return result == ESP_OK ? ESP_ERR_NOT_FOUND : result;
    }
    *generation = snapshot.generation;
    *conn_handle = snapshot.conn_handle;
    return ESP_OK;
}

static bool _ble_nimble_port_smp_host_ready(void *arg)
{
    (void)arg;
    return atomic_load_explicit(&s_port.started, memory_order_acquire) &&
           !atomic_load_explicit(&s_port.quiescing, memory_order_acquire) &&
           atomic_load_explicit(&s_adv_host_ready, memory_order_acquire) &&
           ble_hs_synced();
}

static int _ble_nimble_port_smp_inject(uint16_t conn_handle, bool accept,
                                       void *arg)
{
    (void)arg;
#ifndef UNIT_TEST_HOST
    struct ble_sm_io io;
    memset(&io, 0, sizeof(io));
    io.action = BLE_SM_IOACT_NUMCMP;
    io.numcmp_accept = accept ? 1 : 0;
    return ble_sm_inject_io(conn_handle, &io);
#else
    (void)conn_handle;
    (void)accept;
    return 0;
#endif
}

static esp_err_t _ble_nimble_port_smp_publish(uint32_t passkey,
        uint64_t token, void *arg)
{
    (void)arg;
    return ble_link_service_publish_numeric_comparison(passkey, token);
}

static void _ble_nimble_port_smp_retire(uint64_t token, bool accept,
                                        void *arg)
{
    (void)arg;
    (void)ble_link_service_confirm_binding(token, accept);
}

static const ble_nimble_smp_io_ops_t s_smp_io_ops =
{
    .is_host_current = _ble_nimble_port_smp_host_current,
    .wake_owner = _ble_nimble_port_wake_timer_owner,
    .now_us = _ble_nimble_port_smp_now_us,
    .current_connection = _ble_nimble_port_smp_current_connection,
    .host_ready = _ble_nimble_port_smp_host_ready,
    .inject = _ble_nimble_port_smp_inject,
    .publish_confirmation = _ble_nimble_port_smp_publish,
    .retire_confirmation = _ble_nimble_port_smp_retire,
    .arg = NULL,
};

static void _ble_nimble_port_smp_io_event(struct ble_npl_event *event)
{
    (void)event;
    ble_nimble_smp_io_run_host(&s_smp_io);
    if (ble_nimble_smp_io_pending(&s_smp_io))
    {
        _ble_nimble_port_wake_timer_owner(NULL);
    }
}

static void _ble_nimble_port_smp_owner_dispatch(void)
{
    if (ble_nimble_smp_io_claim_event(&s_smp_io))
    {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &s_host.smp_io_event);
    }
}
static void _ble_nimble_port_configure_recovery(const ble_runtime_recovery_policy_t *policy,
        bool (*permitted)(void))
{
    s_recovery.policy = *policy;
    s_recovery_permitted = permitted;
}

/* The host owns the last check and the HCI side effect. The service query
 * reads atomics only and must never acquire its owner mutex under the port lock. */
static bool _ble_nimble_port_allows_recovery(uint32_t flags)
{
    return (flags & BLE_LINK_STATE_FLAG_BOUND) &&
           !(flags & (BLE_LINK_STATE_FLAG_TRANSITIONING | BLE_LINK_STATE_FLAG_ERROR |
                      BLE_LINK_STATE_FLAG_BINDABLE)) &&
           !s_port.quiescing && !atomic_load(&s_cleanup_draining) &&
           !atomic_load(&s_revoke_command_pending) && !atomic_load(&s_acl_pairing_attempted) &&
           !s_terminate_obligation.pending && !ble_link_cleanup_pending(&s_cleanup_obligations) &&
           _ble_nimble_port_storage_error_load() == ESP_OK &&
           s_recovery_permitted && s_recovery_permitted();
}

static bool _ble_nimble_port_recovery_step(uint64_t now_us)
{
    if (ble_link_recovery_remaining_us(&s_recovery, now_us) != 0U)
    {
        return false;
    }
    ble_gap_manager_snapshot_t snapshot = {0};
    const bool current = ble_gap_manager_get_snapshot(&snapshot) == ESP_OK && snapshot.connected &&
                         snapshot.generation == s_timer_generation && snapshot.conn_handle == s_link_conn_handle;
    const uint32_t flags = ble_link_session_get_state_flags();
    /* PASSKEY_ACTION latches s_acl_pairing_attempted before offering a
     * confirmation. This gate also covers a reply awaiting host dispatch. */
    const bool allowed = current && !(flags & BLE_LINK_STATE_FLAG_AUTHENTICATED) &&
                         !ble_link_sec_state_peer_admitted(&s_link_sec_state) &&
                         _ble_nimble_port_allows_recovery(flags);
    const uint32_t generation = s_recovery.identity.generation;
    const ble_recovery_action_t action = ble_link_recovery_poll(&s_recovery,
        current ? snapshot.generation : 0U, snapshot.conn_handle, allowed, now_us);
    if (action == BLE_RECOVERY_WARN)
    {
        LOG_W("auth stalled gen=%" PRIu32 " grace_ms=%" PRIu32, generation,
              s_recovery.policy.authentication_grace_ms);
    }
    else if (action == BLE_RECOVERY_TERMINATE)
    {
        /* Do not abort streams or retire authorization here. Only GAP can
         * confirm that this exact generation has physically disconnected. */
        const int rc = ble_gap_terminate(s_recovery.identity.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
        const ble_recovery_result_t result = rc == 0 ? BLE_RECOVERY_ACCEPTED :
                                             rc == BLE_HS_EALREADY ? BLE_RECOVERY_ALREADY_PENDING :
                                             rc == BLE_HS_ENOTCONN ? BLE_RECOVERY_NOT_CONNECTED :
                                             BLE_RECOVERY_FAILED;
        ble_link_recovery_result(&s_recovery, result, esp_timer_get_time());
        LOG_W("auth recovery gen=%" PRIu32 " attempt=%u rc=%d count=%" PRIu32 " fault=%u",
              generation, s_recovery.attempts, rc, s_recovery.recoveries, s_recovery.phase == BLE_RECOVERY_FAULT);
    }
    else if (action == BLE_RECOVERY_UNCONFIRMED)
    {
        LOG_E("auth recovery unconfirmed gen=%" PRIu32 " ACL retained", generation);
    }
    ble_link_session_set_recovery(generation, ble_link_recovery_pending(&s_recovery));
    return true;
}

static void _ble_nimble_port_termination_failed(uint16_t handle, int status)
{
    if (!s_link_state_lock || xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    const uint64_t now = esp_timer_get_time();
    const uint32_t generation = s_timer_generation;
    const bool automatic = handle == s_link_conn_handle &&
                           ble_link_recovery_failed(&s_recovery, generation, handle, now);
    if (automatic)
    {
        ble_link_session_set_recovery(generation, ble_link_recovery_pending(&s_recovery));
    }
    /* Required cleanup has its own unlimited retry policy, even if it
     * overtook an optional disconnect submitted on the same ACL. */
    if (s_terminate_obligation.submitted && s_terminate_obligation.identity.conn_handle == handle &&
            s_terminate_obligation.identity.generation == generation)
    {
        s_terminate_obligation.submitted = false;
        s_terminate_obligation.retry_not_before_us = now + BLE_NIMBLE_PORT_TERMINATE_RETRY_MS * 1000U;
    }
    if (s_rejected_terminate_obligation.submitted && s_rejected_terminate_obligation.conn_handle == handle)
    {
        s_rejected_terminate_obligation.submitted = false;
        s_rejected_terminate_obligation.retry_not_before_us = now + BLE_NIMBLE_PORT_TERMINATE_RETRY_MS * 1000U;
    }
    xSemaphoreGiveRecursive(s_link_state_lock);
    LOG_W("termination failed gen=%" PRIu32 " handle=%u status=%d automatic=%u",
          generation, handle, status, automatic);
    _ble_nimble_port_wake_timer_owner(NULL);
    if (automatic)
    {
        ble_link_service_wake_owner();
    }
}

static bool _ble_nimble_port_terminate_submitted(int result)
{
    return result == 0 || result == BLE_HS_EALREADY;
}

static void _ble_nimble_port_terminate_event(
    struct ble_npl_event *event)
{
    (void)event;
    bool release_rejected_pause = false;
    bool recovery_changed = false;

    if (s_link_state_lock != NULL &&
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) == pdTRUE)
    {
        const uint64_t now_us = esp_timer_get_time();
        ble_link_timer_terminate_state_t accepted;

        if (ble_link_timer_terminate_due(
                    &s_terminate_obligation, now_us, &accepted))
        {
            ble_gap_manager_snapshot_t snapshot;
            const bool current =
                ble_gap_manager_get_snapshot(&snapshot) == ESP_OK &&
                snapshot.connected &&
                snapshot.generation == accepted.identity.generation &&
                snapshot.conn_handle == accepted.identity.conn_handle;

            if (!current)
            {
                ble_link_timer_terminate_finish(
                    &s_terminate_obligation, &accepted, true, 0U);
            }
            else
            {
                const int terminate_result = ble_gap_terminate(
                                                 accepted.identity.conn_handle,
                                                 BLE_ERR_CONN_TERM_LOCAL);

                if (_ble_nimble_port_terminate_submitted(terminate_result))
                {
                    /* Submission is not the terminal boundary. Keep the
                     * generation fenced until its DISCONNECT/RESET callback. */
                    ble_link_timer_terminate_submitted(
                        &s_terminate_obligation, &accepted);
                }
                else if (terminate_result == BLE_HS_ENOTCONN)
                {
                    ble_link_timer_terminate_finish(
                        &s_terminate_obligation, &accepted, true, 0U);
                }
                else
                {
                    ble_link_timer_terminate_finish(
                        &s_terminate_obligation, &accepted, false,
                        now_us +
                        (uint64_t)BLE_NIMBLE_PORT_TERMINATE_RETRY_MS * 1000U);
                }
            }
        }
        recovery_changed = _ble_nimble_port_recovery_step(now_us);
        ble_link_rejected_terminate_state_t rejected;

        if (ble_link_rejected_terminate_due(
                    &s_rejected_terminate_obligation, now_us, &rejected))
        {
            const int terminate_result = ble_gap_terminate(
                                             rejected.conn_handle,
                                             BLE_ERR_CONN_TERM_LOCAL);

            if (_ble_nimble_port_terminate_submitted(terminate_result))
            {
                ble_link_rejected_terminate_submitted(
                    &s_rejected_terminate_obligation, &rejected);
            }
            else if (terminate_result == BLE_HS_ENOTCONN)
            {
                ble_link_rejected_terminate_finish(
                    &s_rejected_terminate_obligation, &rejected, true, 0U);
                release_rejected_pause = true;
            }
            else
            {
                ble_link_rejected_terminate_finish(
                    &s_rejected_terminate_obligation, &rejected, false,
                    now_us +
                    (uint64_t)BLE_NIMBLE_PORT_TERMINATE_RETRY_MS * 1000U);
            }
        }
        if (release_rejected_pause)
        {
            (void)ble_nimble_pairing_gate_set_hold(
                &s_pairing_gate_state,
                BLE_NIMBLE_PAIRING_GATE_HOLD_REJECTED_ACL, false);
            (void)ble_adv_manager_set_pause_reason(
                BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL, false);
        }
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
    if (recovery_changed)
    {
        ble_link_service_wake_owner();
    }
    if (release_rejected_pause)
    {
        (void)_ble_nimble_port_apply_pairing_gate_context();
    }
    atomic_store_explicit(&s_terminate_event_queued, false,
                          memory_order_release);
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(
                                   &s_timer_wake_task,
                                   memory_order_acquire);

    if (owner != NULL)
    {
        xTaskNotifyGive(owner);
    }
}

static void _ble_nimble_port_queue_terminate_event(void)
{
    if (!atomic_exchange_explicit(&s_terminate_event_queued, true,
                                  memory_order_acq_rel))
    {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(),
                           &s_host.terminate_event);
    }
}

static void _ble_nimble_port_reset_static_host_events(void)
{
    /* No producers run before host start. Reset generation-local handshakes
     * once, alongside the newly allocated NPL events. */
    if (s_pairing_gate_ack != NULL)
    {
        vSemaphoreDelete(s_pairing_gate_ack);
        s_pairing_gate_ack = NULL;
    }
    if (s_pairing_gate_lock != NULL)
    {
        vSemaphoreDelete(s_pairing_gate_lock);
        s_pairing_gate_lock = NULL;
    }
    if (s_cleanup_drain_ack != NULL)
    {
        vSemaphoreDelete(s_cleanup_drain_ack);
        s_cleanup_drain_ack = NULL;
    }
    if (s_cleanup_drain_lock != NULL)
    {
        vSemaphoreDelete(s_cleanup_drain_lock);
        s_cleanup_drain_lock = NULL;
    }
    s_pairing_gate_ack = xSemaphoreCreateBinaryStatic(
                             &s_pairing_gate_ack_control);
    s_pairing_gate_lock = xSemaphoreCreateMutexStatic(
                              &s_pairing_gate_lock_control);
    s_cleanup_drain_ack = xSemaphoreCreateBinaryStatic(
                              &s_cleanup_drain_ack_control);
    s_cleanup_drain_lock = xSemaphoreCreateMutexStatic(
                               &s_cleanup_drain_lock_control);
    atomic_store_explicit(&s_pairing_gate_requested_seq, 0U,
                          memory_order_release);
    atomic_store_explicit(&s_pairing_gate_applied_seq, 0U,
                          memory_order_release);
    ble_nimble_pairing_gate_reset(&s_pairing_gate_state);
    atomic_store_explicit(&s_pairing_gate_event_queued, false,
                          memory_order_release);
    atomic_store_explicit(&s_terminate_event_queued, false,
                          memory_order_release);
    atomic_store_explicit(&s_cleanup_draining, false,
                          memory_order_release);
    atomic_store_explicit(&s_cleanup_drain_event_queued, false,
                          memory_order_release);
    atomic_store_explicit(&s_cleanup_drain_requested_seq, 0U,
                          memory_order_release);
    atomic_store_explicit(&s_cleanup_drain_applied_seq, 0U,
                          memory_order_release);
    ble_nimble_host_init_events(&s_host, _ble_nimble_port_pairing_gate_event,
                                _ble_nimble_port_terminate_event,
                                _ble_nimble_port_cleanup_drain_event,
                                _ble_nimble_port_smp_io_event);
}

static bool _ble_nimble_port_indication_pending(uint16_t conn_handle)
{
    const uint16_t value_handle = ble_link_gatt_server_tx_handle();
    if (s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY) != pdTRUE)
    {
        return true;
    }
    const bool pending = ble_nimble_tx_tracker_indication_pending(
                             &s_tx_tracker, conn_handle, value_handle);
    xSemaphoreGiveRecursive(s_link_state_lock);
    return pending;
}

static esp_err_t _ble_nimble_port_tx_tracker_retain(
    const ble_link_operation_identity_t *identity,
    uint16_t value_handle, bool indication)
{
    if (identity == NULL || identity->generation == 0U ||
            identity->token == 0U || s_link_state_lock == NULL ||
            identity->kind != (indication ?
                               BLE_LINK_OPERATION_TX_INDICATE :
                               BLE_LINK_OPERATION_TX_NOTIFY) ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t result = ble_nimble_tx_tracker_retain(
                                 &s_tx_tracker, identity,
                                 value_handle, indication);

    xSemaphoreGiveRecursive(s_link_state_lock);
    return result;
}

static void _ble_nimble_port_tx_tracker_remove_identity(
    const ble_link_operation_identity_t *identity)
{
    if (identity == NULL || s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    (void)ble_nimble_tx_tracker_remove_identity(&s_tx_tracker, identity);
    xSemaphoreGiveRecursive(s_link_state_lock);
}

static bool _ble_nimble_port_tx_tracker_retire_identity(
    const ble_link_operation_identity_t *identity)
{
    if (identity == NULL || s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return false;
    }
    const bool retired = ble_nimble_tx_tracker_retire_identity(
                             &s_tx_tracker, identity);

    xSemaphoreGiveRecursive(s_link_state_lock);
    return retired;
}

static bool _ble_nimble_port_tx_tracker_translate(
    uint16_t conn_handle, uint16_t value_handle,
    bool indication, bool terminal,
    ble_link_operation_identity_t *identity)
{
    if (identity == NULL || s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return false;
    }
    const bool found = ble_nimble_tx_tracker_translate(
                           &s_tx_tracker, conn_handle, value_handle,
                           indication, terminal, identity);

    xSemaphoreGiveRecursive(s_link_state_lock);
    return found;
}

static void _ble_nimble_port_tx_tracker_clear(void)
{
    if (s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    ble_nimble_tx_tracker_clear(&s_tx_tracker);
    xSemaphoreGiveRecursive(s_link_state_lock);
}

static uint32_t _ble_nimble_port_next_operation_token_locked(void)
{
    if (s_operation_token == UINT32_MAX)
    {
        return 0U;
    }
    s_operation_token++;
    return s_operation_token;
}

static esp_err_t _ble_nimble_port_retain_cleanup(
    const ble_link_cleanup_request_t *request)
{
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(
                                   &s_timer_wake_task,
                                   memory_order_acquire);

    if (request == NULL || owner == NULL || s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const bool retained = ble_link_cleanup_retain(
                              &s_cleanup_obligations, request,
                              esp_timer_get_time());
    const bool live_acl = request->identity.generation ==
                          s_timer_generation &&
                          request->identity.conn_handle == s_link_conn_handle;
    const bool fence_required = request->terminate_conn && live_acl;
    const bool fenced = !fence_required ||
                        ble_link_cleanup_terminal_fence_retain(
                            &s_cleanup_obligations,
                            request->identity.generation,
                            request->identity.conn_handle);
    const bool cleanup_pending = ble_link_cleanup_pending(
                                     &s_cleanup_obligations);
    bool apply_gate = false;

    if (cleanup_pending)
    {
        apply_gate = ble_nimble_pairing_gate_set_hold(
                         &s_pairing_gate_state,
                         BLE_NIMBLE_PAIRING_GATE_HOLD_PEER_CLEANUP, true);
        const esp_err_t pause_result = ble_adv_manager_set_pause_reason(
                                           BLE_ADV_MANAGER_PAUSE_REASON_PEER_CLEANUP,
                                           true);

        if (pause_result != ESP_OK)
        {
            /* The reason bit is retained even when physical STOP convergence
             * failed; the cleanup owner retries before touching the store. */
            LOG_W("cleanup advertising pause deferred result=%d", pause_result);
        }
    }
    xSemaphoreGiveRecursive(s_link_state_lock);
    if (apply_gate)
    {
        const esp_err_t gate_result =
            _ble_nimble_port_apply_pairing_gate_context();

        if (gate_result != ESP_OK)
        {
            LOG_W("cleanup pairing gate deferred result=%d", gate_result);
        }
    }
    if (fence_required)
    {
        ble_link_operation_identity_t terminate = request->identity;

        terminate.kind = BLE_LINK_OPERATION_TERMINATE;
        if (!_ble_nimble_port_retain_terminate(&terminate))
        {
            /* The cleanup payload and RX fence remain authoritative even if
             * the independent terminate retry reducer cannot be armed. */
            LOG_W("cleanup terminate retain failed generation=%" PRIu32
                  " handle=%u", terminate.generation,
                  terminate.conn_handle);
        }
    }
    if (retained || (fence_required && fenced))
    {
        xTaskNotifyGive(owner);
    }
    if (!retained)
    {
        return ESP_ERR_NO_MEM;
    }
    return fenced ? ESP_OK : ESP_ERR_INVALID_STATE;
}

static bool _ble_nimble_port_cleanup_admission(void *arg)
{
    (void)arg;
    if (s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return false;
    }
    const bool allowed = ble_link_cleanup_admission_allowed(
                             &s_cleanup_obligations) &&
                         !s_rejected_terminate_obligation.pending &&
                         !s_rejected_terminate_exhausted &&
                         !atomic_load_explicit(&s_cleanup_draining,
                             memory_order_acquire);

    xSemaphoreGiveRecursive(s_link_state_lock);
    return allowed;
}

static void _ble_nimble_port_latch_storage_error(esp_err_t error)
{
    ble_nimble_store_guard_finish(&s_port.storage_guard, error);
}

static esp_err_t _ble_nimble_port_storage_error_load(void)
{
    return ble_nimble_store_guard_error(&s_port.storage_guard);
}

typedef struct ble_nimble_port_store_audit_context
{
    nvs_handle_t handle;
    bool namespace_present;
    struct ble_store_value_rpa_rec matched_rpa[CONFIG_BT_NIMBLE_MAX_BONDS];
    size_t matched_rpa_count;
} ble_nimble_port_store_audit_context_t;

static esp_err_t _ble_nimble_port_format_rpa_key(
    size_t entry, char key[BLE_NIMBLE_PORT_STORE_KEY_BYTES])
{
    const int written = snprintf(
                            key, BLE_NIMBLE_PORT_STORE_KEY_BYTES,
                            "%s_%u", BLE_NIMBLE_PORT_RPA_KEY_PREFIX,
                            (unsigned int)entry);

    return written < 0 ||
           (size_t)written >= BLE_NIMBLE_PORT_STORE_KEY_BYTES ?
           ESP_ERR_INVALID_SIZE : ESP_OK;
}

static esp_err_t _ble_nimble_port_read_durable_rpa_blob(
    nvs_handle_t handle, bool namespace_present, const char *key,
    struct ble_store_value_rpa_rec *out_value, bool *out_present,
    bool *out_valid_size)
{
    if (key == NULL || out_value == NULL || out_present == NULL ||
            out_valid_size == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_value, 0, sizeof(*out_value));
    *out_present = false;
    *out_valid_size = false;
    if (!namespace_present)
    {
        return ESP_OK;
    }
    size_t required_size = 0U;
    esp_err_t result = nvs_get_blob(handle, key, NULL, &required_size);

    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        return ESP_OK;
    }
    if (result != ESP_OK)
    {
        return result;
    }
    *out_present = true;
    if (required_size != sizeof(*out_value))
    {
        return ESP_OK;
    }
    result = nvs_get_blob(handle, key, out_value, &required_size);
    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        memset(out_value, 0, sizeof(*out_value));
        *out_present = false;
        return ESP_OK;
    }
    if (result != ESP_OK)
    {
        return result;
    }
    *out_valid_size = true;
    return ESP_OK;
}

static bool _ble_nimble_port_durable_rpa_valid(
    const struct ble_store_value_rpa_rec *value)
{
    if (value == NULL ||
            !ble_nimble_peer_identity_valid(
                value->peer_addr.type, value->peer_addr.val))
    {
        return false;
    }
    return ble_nimble_peer_rpa_reference_valid(
               value->peer_rpa_addr.type, value->peer_rpa_addr.val);
}

static esp_err_t _ble_nimble_port_probe_store_blob(
    void *context, const char *key, bool *out_present)
{
    ble_nimble_port_store_audit_context_t *audit = context;

    if (audit == NULL || key == NULL || out_present == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_present = false;
    if (!audit->namespace_present)
    {
        return ESP_OK;
    }
    size_t required_size = 0U;
    const esp_err_t result = nvs_get_blob(
                                 audit->handle, key, NULL, &required_size);

    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        return ESP_OK;
    }
    if (result != ESP_OK)
    {
        return result;
    }
    *out_present = true;
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_count_restored_store(
    void *context, int object_type, size_t *out_count)
{
    (void)context;
    if (out_count == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    int count = 0;
    const int result = ble_store_util_count(object_type, &count);

    if (result != 0 || count < 0)
    {
        return ESP_FAIL;
    }
    *out_count = (size_t)count;
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_match_restored_store(
    void *context, int object_type, const char *key, bool *out_match)
{
    ble_nimble_port_store_audit_context_t *audit = context;

    if (audit == NULL || object_type != BLE_STORE_OBJ_TYPE_PEER_ADDR ||
            key == NULL || out_match == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_match = false;
    struct ble_store_value_rpa_rec durable;
    bool present = false;
    bool valid_size = false;
    const esp_err_t read_result = _ble_nimble_port_read_durable_rpa_blob(
                                      audit->handle,
                                      audit->namespace_present, key,
                                      &durable, &present, &valid_size);

    if (read_result != ESP_OK)
    {
        return read_result;
    }
    if (!present || !valid_size ||
            !_ble_nimble_port_durable_rpa_valid(&durable))
    {
        return ESP_OK;
    }
    struct ble_store_key_rpa_rec exact_key =
    {
        .peer_rpa_addr = durable.peer_rpa_addr,
        .idx = 0U,
    };
    struct ble_store_value_rpa_rec restored;

    memset(&restored, 0, sizeof(restored));
    const int store_result = ble_store_read_rpa_rec(&exact_key, &restored);

    if (store_result == BLE_HS_ENOENT)
    {
        return ESP_OK;
    }
    if (store_result != 0)
    {
        return ESP_FAIL;
    }
    const bool exact = ble_addr_cmp(&durable.peer_rpa_addr,
                                    &restored.peer_rpa_addr) == 0 &&
                       ble_addr_cmp(&durable.peer_addr,
                                    &restored.peer_addr) == 0;

    if (!exact)
    {
        return ESP_OK;
    }
    for (size_t i = 0U; i < audit->matched_rpa_count; ++i)
    {
        if (ble_addr_cmp(&audit->matched_rpa[i].peer_rpa_addr,
                         &restored.peer_rpa_addr) == 0 &&
                ble_addr_cmp(&audit->matched_rpa[i].peer_addr,
                             &restored.peer_addr) == 0)
        {
            return ESP_OK;
        }
    }
    if (audit->matched_rpa_count >= CONFIG_BT_NIMBLE_MAX_BONDS)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    audit->matched_rpa[audit->matched_rpa_count] = restored;
    audit->matched_rpa_count++;
    *out_match = true;
    return ESP_OK;
}

static void _ble_nimble_port_report_store_mismatch(
    void *context, const ble_nimble_store_restore_mismatch_t *mismatch)
{
    (void)context;
    if (mismatch != NULL)
    {
        ESP_LOGE(TAG, "store restore mismatch family=%s durable=%u RAM=%u",
                 mismatch->key_prefix,
                 (unsigned int)mismatch->durable_count,
                 (unsigned int)mismatch->restored_count);
    }
}

static esp_err_t _ble_nimble_port_audit_store_restore(void)
{
    static const ble_nimble_store_restore_family_t s_families[] =
    {
        {
            "our_sec", CONFIG_BT_NIMBLE_MAX_BONDS,
            BLE_STORE_OBJ_TYPE_OUR_SEC, false
        },
        {
            "peer_sec", CONFIG_BT_NIMBLE_MAX_BONDS,
            BLE_STORE_OBJ_TYPE_PEER_SEC, false
        },
        {
            "cccd_sec", CONFIG_BT_NIMBLE_MAX_CCCDS,
            BLE_STORE_OBJ_TYPE_CCCD, false
        },
        {
            "csfc_sec", CONFIG_BT_NIMBLE_MAX_BONDS,
            BLE_STORE_OBJ_TYPE_CSFC, false
        },
        {
            "local_irk", CONFIG_BT_NIMBLE_MAX_BONDS,
            BLE_STORE_OBJ_TYPE_LOCAL_IRK, false
        },
        {
            BLE_NIMBLE_PORT_RPA_KEY_PREFIX, CONFIG_BT_NIMBLE_MAX_BONDS,
            BLE_STORE_OBJ_TYPE_PEER_ADDR, true
        },
    };
    ble_nimble_port_store_audit_context_t context = {0};
    esp_err_t result = nvs_open(
                           BLE_NIMBLE_PORT_STORE_NAMESPACE, NVS_READONLY,
                           &context.handle);

    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        result = ESP_OK;
    }
    else if (result != ESP_OK)
    {
        return result;
    }
    else
    {
        context.namespace_present = true;
    }
    const ble_nimble_store_restore_audit_ops_t ops =
    {
        .probe = _ble_nimble_port_probe_store_blob,
        .count = _ble_nimble_port_count_restored_store,
        .match = _ble_nimble_port_match_restored_store,
        .mismatch = _ble_nimble_port_report_store_mismatch,
        .context = &context,
    };

    result = ble_nimble_store_restore_audit(
                 s_families, sizeof(s_families) / sizeof(s_families[0]),
                 &ops);
    if (context.namespace_present)
    {
        nvs_close(context.handle);
    }
    return result;
}

static int _ble_nimble_port_store_write(
    int object_type, const union ble_store_value *value)
{
    if (s_port.store_write_guard.original == NULL)
    {
        return BLE_HS_ENOTSUP;
    }
    if (_ble_nimble_port_storage_error_load() != ESP_OK)
    {
        return BLE_HS_ESTORE_FAIL;
    }
    const int result =
        s_port.store_write_guard.original(object_type, value);

    return ble_nimble_store_guard_record_write_result(
               &s_port.storage_guard, result, BLE_HS_ESTORE_CAP);
}

static esp_err_t _ble_nimble_port_install_store_write_guard(void)
{
    return ble_nimble_store_callback_guard_install(
               &s_port.store_write_guard, &ble_hs_cfg.store_write_cb,
               _ble_nimble_port_store_write);
}

static esp_err_t _ble_nimble_port_reconcile_store_write_guard(void)
{
    return ble_nimble_store_callback_guard_reconcile(
               &s_port.store_write_guard, &ble_hs_cfg.store_write_cb,
               _ble_nimble_port_store_write);
}

static void _ble_nimble_port_restore_store_write(void)
{
    ble_nimble_store_callback_guard_restore(
        &s_port.store_write_guard, &ble_hs_cfg.store_write_cb,
        _ble_nimble_port_store_write);
}

static esp_err_t _ble_nimble_port_gap_handle_event(
    const ble_gap_manager_event_t *event)
{
    esp_err_t result;

    if (s_link_state_lock != NULL &&
            xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    result = ble_gap_manager_handle_event(event);
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
    return result;
}

static esp_err_t _ble_nimble_port_gap_snapshot(
    ble_gap_manager_snapshot_t *out)
{
    esp_err_t result;

    if (out == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_link_state_lock != NULL &&
            xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    result = ble_gap_manager_get_snapshot(out);
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
    return result;
}

static bool _ble_nimble_port_capture_connection_identity(
    ble_port_event_t *event, ble_link_operation_kind_t kind)
{
    if (event == NULL || kind == BLE_LINK_OPERATION_INVALID ||
            s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return false;
    }
    ble_gap_manager_snapshot_t snapshot;
    const bool current = ble_gap_manager_get_snapshot(&snapshot) == ESP_OK &&
                         snapshot.connected &&
                         snapshot.conn_handle == event->conn_handle;

    if (current)
    {
        event->identity = (ble_link_operation_identity_t)
        {
            .generation = snapshot.generation,
            .kind = kind,
            .conn_handle = event->conn_handle,
        };
    }
    xSemaphoreGiveRecursive(s_link_state_lock);
    return current;
}

static bool _ble_nimble_port_connection_identity_matches(
    const ble_port_event_t *event, ble_link_operation_kind_t kind,
    uint32_t generation, uint16_t conn_handle)
{
    if (event == NULL || event->conn_handle != conn_handle ||
            event->identity.generation != generation ||
            event->identity.flow_id != 0U ||
            event->identity.token != 0U ||
            event->identity.kind != kind ||
            event->identity.conn_handle != conn_handle)
    {
        return false;
    }
    return true;
}

static void _ble_nimble_port_storage_lock(void)
{
    if (s_storage_lock != NULL)
    {
        (void)xSemaphoreTake(s_storage_lock, portMAX_DELAY);
    }
}

static void _ble_nimble_port_storage_unlock(void)
{
    if (s_storage_lock != NULL)
    {
        (void)xSemaphoreGive(s_storage_lock);
    }
}


static void _ble_nimble_port_timer_cb(void *arg)
{
    (void)arg;
    /* A callback is only a wake hint. The owner sweeps retained absolute
     * deadlines, so a delayed callback cannot act on a retired identity. */
    atomic_fetch_add_explicit(&s_timer_callbacks_active, 1U,
                              memory_order_acq_rel);
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(
                                   &s_timer_wake_task, memory_order_acquire);

    if (owner != NULL)
    {
        xTaskNotifyGive(owner);
    }
    atomic_fetch_sub_explicit(&s_timer_callbacks_active, 1U,
                              memory_order_acq_rel);
}

static uint32_t _ble_nimble_port_timer_epoch_next(unsigned int kind)
{
    if (s_timer_exhausted[kind])
    {
        return 0U;
    }
    if (s_timer_epochs[kind] >= BLE_NIMBLE_PORT_TIMER_REVISION_MAX)
    {
        /* The epoch no longer fits the immutable timer id: fail closed
         * before the encoded value would wrap. */
        s_timer_exhausted[kind] = true;
        return 0U;
    }
    return s_timer_epochs[kind] + 1U;
}

static void _ble_nimble_port_timer_free_handle(unsigned int kind)
{
    if (s_timer_handles[kind] != NULL)
    {
        esp_timer_stop(s_timer_handles[kind]);
        esp_timer_delete(s_timer_handles[kind]);
        s_timer_handles[kind] = NULL;
    }
    s_timer_handle_epochs[kind] = 0U;
}

static void _ble_nimble_port_timer_fail_closed(
    unsigned int kind, const ble_link_operation_identity_t *identity)
{
    if (identity == NULL)
    {
        return;
    }
    if (kind != BLE_NIMBLE_PORT_TIMER_KIND_INDICATION)
    {
        return;
    }
    /* Retire the raw-callback mapping before the scheduler can submit a
     * later indication. NimBLE provides no application token in NOTIFY_TX,
     * so the tombstone stays until the old terminal event is consumed. */
    ble_link_operation_identity_t in_flight;
    const bool current =
        ble_tx_scheduler_get_in_flight_identity(&in_flight) == ESP_OK &&
        ble_link_operation_identity_equal(&in_flight, identity);

    if (current && _ble_nimble_port_tx_tracker_retire_identity(identity))
    {
        (void)ble_tx_scheduler_handle_indication_timeout(identity->token);
    }
}

static bool _ble_nimble_port_timer_reconcile_handle(unsigned int kind)
{
    const ble_link_timer_deadline_slot_t *const slot =
        ble_link_timer_deadline_get_slot(&s_timer_deadlines, kind);

    if (slot == NULL || !slot->armed)
    {
        if (s_timer_handles[kind] != NULL)
        {
            (void)esp_timer_stop(s_timer_handles[kind]);
            s_timer_handle_epochs[kind] = 0U;
        }
        return true;
    }
    if (s_timer_handles[kind] != NULL &&
            s_timer_handle_epochs[kind] == slot->revision)
    {
        return true;
    }
    const uint64_t now = esp_timer_get_time();
    uint64_t remaining_us = 0U;

    if (slot->deadline_us > now)
    {
        remaining_us = slot->deadline_us - now;
    }
    if (s_timer_handles[kind] != NULL)
    {
        (void)esp_timer_stop(s_timer_handles[kind]);
    }
    esp_timer_create_args_t args;

    memset(&args, 0, sizeof(args));
    args.callback = _ble_nimble_port_timer_cb;
    args.name = (kind == BLE_NIMBLE_PORT_TIMER_KIND_INDICATION) ?
                "ble_ind_tmo" : "ble_reasm_idle";
    if (s_timer_handles[kind] == NULL &&
            esp_timer_create(&args, &s_timer_handles[kind]) != ESP_OK)
    {
        return false;
    }
    if (remaining_us == 0U ||
            esp_timer_start_once(s_timer_handles[kind], remaining_us) != ESP_OK)
    {
        /* The bounded owner wait is still authoritative, but a failed wake
         * timer indicates that the runtime cannot maintain its normal
         * scheduling guarantee. Retire this obligation fail closed. */
        _ble_nimble_port_timer_free_handle(kind);
        return false;
    }
    s_timer_handle_epochs[kind] = slot->revision;
    return true;
}

static TickType_t _ble_nimble_port_timer_wait_ticks(uint64_t remaining_us)
{
    if (remaining_us == UINT64_MAX)
    {
        return portMAX_DELAY;
    }
    const uint64_t wait_ms = (remaining_us + 999U) / 1000U;
    TickType_t wait_ticks = pdMS_TO_TICKS((uint32_t)wait_ms);

    if (wait_ticks == 0U)
    {
        wait_ticks = 1U;
    }
    return wait_ticks;
}

static void _ble_nimble_port_timer_teardown(void)
{
    atomic_store_explicit(&s_revoke_command_error, ESP_OK, memory_order_release);
    atomic_store_explicit(&s_revoke_command_pending, false,
                          memory_order_release);
    atomic_store_explicit(&s_timer_wake_task, 0U, memory_order_release);
    /* Free live timer handles and clear per-kind runtime state. Safe from
     * the owner task or from teardown when the owner had to be deleted. */
    for (unsigned int kind = 0U; kind < BLE_NIMBLE_PORT_TIMER_KINDS; ++kind)
    {
        _ble_nimble_port_timer_free_handle(kind);
    }
    while (atomic_load_explicit(&s_timer_callbacks_active,
                                memory_order_acquire) != 0U)
    {
        taskYIELD();
    }
    ble_link_timer_deadline_reset(&s_timer_deadlines);
    ble_link_recovery_reset(&s_recovery);
    ble_link_timer_terminate_reset(&s_terminate_obligation);
    ble_link_rejected_terminate_reset(&s_rejected_terminate_obligation);
    ble_link_cleanup_reset(&s_cleanup_obligations);
    ble_nimble_pairing_gate_reset(&s_pairing_gate_state);
    (void)ble_adv_manager_set_pause_reason(
        BLE_ADV_MANAGER_PAUSE_REASON_PEER_CLEANUP, false);
    (void)ble_adv_manager_set_pause_reason(
        BLE_ADV_MANAGER_PAUSE_REASON_REVOKE_PORT, false);
    if (!s_rejected_terminate_exhausted)
    {
        (void)ble_adv_manager_set_pause_reason(
            BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL, false);
    }
    /* Drain stale commands so a restarted owner cannot act on them. The
     * queue may not exist yet during partial initialization. */
    if (s_timer_command_queue != NULL)
    {
        ble_nimble_port_control_t stale;

        while (xQueueReceive(s_timer_command_queue, &stale, 0U) == pdTRUE)
        {
        }
    }
}

static bool _ble_nimble_port_retain_terminate(
    const ble_link_operation_identity_t *identity)
{
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(
                                   &s_timer_wake_task, memory_order_acquire);

    if (identity == NULL || identity->generation == 0U ||
            identity->kind != BLE_LINK_OPERATION_TERMINATE ||
            identity->conn_handle == BLE_LINK_TIMER_DEADLINE_CONN_ANY ||
            owner == NULL ||
            s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return false;
    }
    if (identity->generation != s_timer_generation ||
            identity->conn_handle != s_link_conn_handle)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
        return true;
    }
    const bool retained = ble_link_timer_terminate_request(
                              &s_terminate_obligation, identity,
                              esp_timer_get_time());
    xSemaphoreGiveRecursive(s_link_state_lock);
    if (!retained)
    {
        return false;
    }
    xTaskNotifyGive(owner);
    return true;
}

static bool _ble_nimble_port_retain_rejected_terminate(uint16_t conn_handle)
{
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(
                                   &s_timer_wake_task, memory_order_acquire);

    if (conn_handle == BLE_LINK_TIMER_DEADLINE_CONN_ANY || owner == NULL ||
            s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return false;
    }
    bool retained = false;

    if (s_rejected_terminate_obligation.pending)
    {
        retained = s_rejected_terminate_obligation.conn_handle == conn_handle;
    }
    else if (!s_rejected_terminate_exhausted)
    {
        if (s_rejected_terminate_token == UINT32_MAX)
        {
            s_rejected_terminate_exhausted = true;
        }
        else
        {
            s_rejected_terminate_token++;
            retained = ble_link_rejected_terminate_request(
                           &s_rejected_terminate_obligation,
                           s_rejected_terminate_token, conn_handle,
                           esp_timer_get_time());
        }
    }
    const bool hold_gate = retained || s_rejected_terminate_exhausted;

    if (hold_gate)
    {
        /* Keep advertising and admission closed until the rejected physical
         * ACL has reached its terminal host callback. Exhaustion stays
         * fail-closed for the rest of the boot. */
        (void)ble_nimble_pairing_gate_set_hold(
            &s_pairing_gate_state,
            BLE_NIMBLE_PAIRING_GATE_HOLD_REJECTED_ACL, true);
        (void)ble_adv_manager_set_pause_reason(
            BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL, true);
    }
    xSemaphoreGiveRecursive(s_link_state_lock);
    if (hold_gate)
    {
        (void)_ble_nimble_port_apply_pairing_gate_context();
    }
    if (retained)
    {
        xTaskNotifyGive(owner);
    }
    return retained;
}

static void _ble_nimble_port_retire_rejected_terminate(uint16_t conn_handle)
{
    if (s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    bool retired = false;

    if (s_rejected_terminate_obligation.pending &&
            s_rejected_terminate_obligation.conn_handle == conn_handle)
    {
        retired = ble_link_rejected_terminate_retire(
                      &s_rejected_terminate_obligation,
                      s_rejected_terminate_obligation.admission_token,
                      conn_handle);
        if (retired)
        {
            (void)ble_nimble_pairing_gate_set_hold(
                &s_pairing_gate_state,
                BLE_NIMBLE_PAIRING_GATE_HOLD_REJECTED_ACL, false);
            (void)ble_adv_manager_set_pause_reason(
                BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL, false);
        }
    }
    xSemaphoreGiveRecursive(s_link_state_lock);
    if (retired)
    {
        (void)_ble_nimble_port_apply_pairing_gate_context();
        const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                                   atomic_load_explicit(
                                       &s_timer_wake_task,
                                       memory_order_acquire);

        if (owner != NULL)
        {
            xTaskNotifyGive(owner);
        }
    }
}

static void _ble_nimble_port_execute_terminate_obligation(void)
{
    if (s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    ble_link_timer_terminate_state_t accepted;
    ble_link_rejected_terminate_state_t rejected;
    const uint64_t now_us = esp_timer_get_time();
    const bool due = ble_link_timer_terminate_due(
                         &s_terminate_obligation, now_us, &accepted) ||
                     ble_link_rejected_terminate_due(
                         &s_rejected_terminate_obligation, now_us, &rejected) ||
                     ble_link_recovery_remaining_us(&s_recovery, now_us) == 0U;

    xSemaphoreGiveRecursive(s_link_state_lock);
    if (due)
    {
        /* The exact revalidation and handle-only HCI side effect run in the
         * NimBLE host event queue, serialized with CONNECT/DISCONNECT. */
        _ble_nimble_port_queue_terminate_event();
    }
}

static void _ble_nimble_port_execute_cleanup_obligation(void)
{
    ble_link_cleanup_request_t request;

    if (s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    const bool due = ble_link_cleanup_take_due(
                         &s_cleanup_obligations, esp_timer_get_time(),
                         &request);

    xSemaphoreGiveRecursive(s_link_state_lock);
    if (!due)
    {
        return;
    }
    const bool complete = _ble_nimble_port_execute_unpair(&request);

    if (xSemaphoreTakeRecursive(s_link_state_lock,
                                portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    ble_link_cleanup_finish(
        &s_cleanup_obligations, &request, complete,
        esp_timer_get_time() +
        (uint64_t)BLE_NIMBLE_PORT_TERMINATE_RETRY_MS * 1000U);
    const bool provisional_pending =
        ble_link_cleanup_provisional_pending_for_acl(
            &s_cleanup_obligations, request.identity.generation,
            request.identity.conn_handle);
    const bool cleanup_pending = ble_link_cleanup_pending(
                                     &s_cleanup_obligations);
    const bool release_cleanup_gate = complete && !cleanup_pending;

    if (complete && request.provisional && !provisional_pending &&
            s_provisional_generation == request.identity.generation &&
            s_provisional_conn_handle == request.identity.conn_handle)
    {
        _ble_nimble_port_clear_provisional_tracking();
    }
    if (release_cleanup_gate)
    {
        /* Release visibility only after the completed snapshot was retired
         * and no other regular or overflow cleanup remains. The transition
         * stays under the cleanup lock so a concurrent retain cannot be
         * overwritten by this last-finisher release. */
        (void)ble_nimble_pairing_gate_set_hold(
            &s_pairing_gate_state,
            BLE_NIMBLE_PAIRING_GATE_HOLD_PEER_CLEANUP, false);
        (void)ble_adv_manager_set_pause_reason(
            BLE_ADV_MANAGER_PAUSE_REASON_PEER_CLEANUP, false);
    }
    xSemaphoreGiveRecursive(s_link_state_lock);
    if (release_cleanup_gate)
    {
        (void)_ble_nimble_port_apply_pairing_gate_context();
    }
}

static uint64_t _ble_nimble_port_timer_owner_sweep(void)
{
    ble_link_timer_deadline_expiry_t expiries[
        BLE_NIMBLE_PORT_TIMER_KINDS];
    size_t expiry_count = 0U;
    uint64_t remaining_us = UINT64_MAX;

    if (s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return remaining_us;
    }
    const uint64_t now = esp_timer_get_time();

    expiry_count = ble_link_timer_deadline_collect(
                       &s_timer_deadlines, now, expiries);
    for (unsigned int kind = 0U;
            kind < BLE_NIMBLE_PORT_TIMER_KINDS; ++kind)
    {
        if (!_ble_nimble_port_timer_reconcile_handle(kind) &&
                expiry_count < BLE_NIMBLE_PORT_TIMER_KINDS &&
                ble_link_timer_deadline_retire(
                    &s_timer_deadlines, kind, &expiries[expiry_count]))
        {
            ++expiry_count;
        }
    }
    remaining_us = ble_link_timer_deadline_remaining_us(
                       &s_timer_deadlines, now);
    const uint64_t terminate_remaining =
        ble_link_timer_terminate_remaining_us(
            &s_terminate_obligation, now);

    if (terminate_remaining < remaining_us)
    {
        remaining_us = terminate_remaining;
    }
    const uint64_t rejected_terminate_remaining =
        ble_link_rejected_terminate_remaining_us(
            &s_rejected_terminate_obligation, now);

    if (rejected_terminate_remaining < remaining_us)
    {
        remaining_us = rejected_terminate_remaining;
    }
    const uint64_t recovery_remaining = ble_link_recovery_remaining_us(&s_recovery, now);
    if (recovery_remaining < remaining_us && !atomic_load(&s_terminate_event_queued))
    {
        remaining_us = recovery_remaining;
    }
    const uint64_t cleanup_remaining =
        ble_link_cleanup_remaining_us(&s_cleanup_obligations, now);

    if (cleanup_remaining < remaining_us)
    {
        remaining_us = cleanup_remaining;
    }
    xSemaphoreGiveRecursive(s_link_state_lock);

    for (size_t i = 0U; i < expiry_count; ++i)
    {
        _ble_nimble_port_timer_fail_closed(
            expiries[i].kind, &expiries[i].identity);
    }
    return remaining_us;
}

static void _ble_nimble_port_timer_owner(void *arg)
{
    (void)arg;
    ble_nimble_port_control_t command;
    bool quit = false;

    for (;;)
    {
        const bool command_received =
            xQueueReceive(s_timer_command_queue, &command, 0U) == pdTRUE;
        uint64_t remaining_us = _ble_nimble_port_timer_owner_sweep();

        _ble_nimble_port_execute_terminate_obligation();
        _ble_nimble_port_execute_cleanup_obligation();
        _ble_nimble_port_smp_owner_dispatch();
        remaining_us = _ble_nimble_port_timer_owner_sweep();

        if (command_received)
        {
            if (command == BLE_NIMBLE_PORT_CONTROL_QUIT)
            {
                quit = true;
            }
            else if (command == BLE_NIMBLE_PORT_CONTROL_REVOKE)
            {
                /* The worker journaled the intent and erased the
                 * authorization; complete the bond/CCCD deletion on the
                 * host core. The retained journal survives queue loss. */
                atomic_store_explicit(&s_revoke_command_pending, true,
                                      memory_order_release);
                esp_err_t revoke_result = ESP_FAIL;

                for (unsigned int attempt = 0U;
                        attempt < BLE_NIMBLE_PORT_REVOKE_RETRIES;
                        ++attempt)
                {
                    revoke_result = _ble_nimble_port_execute_revoke();
                    if (revoke_result == ESP_OK ||
                            attempt + 1U >= BLE_NIMBLE_PORT_REVOKE_RETRIES)
                    {
                        break;
                    }
                    vTaskDelay(pdMS_TO_TICKS(
                                   BLE_NIMBLE_PORT_SECURITY_COMMAND_DELAY_MS));
                }
                if (revoke_result != ESP_OK && revoke_result != ESP_ERR_NOT_FINISHED)
                {
                    atomic_store_explicit(&s_revoke_command_error, revoke_result,
                                          memory_order_release);
                    LOG_W("binding revoke incomplete result=%d",
                          revoke_result);
                }
                atomic_store_explicit(&s_revoke_command_pending, false,
                                      memory_order_release);
            }
            /* Blocking security commands return through the same sweep,
             * so a deadline that elapsed during storage/GAP work is never
             * skipped by an early continue. */
            remaining_us = _ble_nimble_port_timer_owner_sweep();
        }
        if (quit && !ble_nimble_port_cleanup_pending())
        {
            break;
        }
        if (!command_received)
        {
            (void)ulTaskNotifyTake(
                pdTRUE, _ble_nimble_port_timer_wait_ticks(remaining_us));
        }
    }
    _ble_nimble_port_timer_teardown();
    if (s_timer_exit != NULL)
    {
        xSemaphoreGive(s_timer_exit);
    }
    vTaskDelete(NULL);
}

static bool _ble_nimble_port_timer_send(
    bool armed, unsigned int kind,
    const ble_link_operation_identity_t *identity)
{
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(
                                   &s_timer_wake_task, memory_order_acquire);

    if (identity == NULL || kind >= BLE_NIMBLE_PORT_TIMER_KINDS ||
            owner == NULL ||
            (s_link_state_lock != NULL &&
             xSemaphoreTakeRecursive(s_link_state_lock,
                                     portMAX_DELAY) != pdTRUE))
    {
        return false;
    }
    ble_link_operation_identity_t current = *identity;

    if (current.conn_handle == BLE_LINK_TIMER_DEADLINE_CONN_ANY &&
            current.generation != 0U &&
            current.generation == s_timer_generation)
    {
        current.conn_handle = s_link_conn_handle;
    }
    if (armed && (current.generation == 0U || current.token == 0U ||
                  current.kind == BLE_LINK_OPERATION_INVALID ||
                  current.conn_handle == BLE_LINK_TIMER_DEADLINE_CONN_ANY ||
                  current.generation != s_timer_generation))
    {
        if (s_link_state_lock != NULL)
        {
            xSemaphoreGiveRecursive(s_link_state_lock);
        }
        return false;
    }
    const uint32_t revision = _ble_nimble_port_timer_epoch_next(kind);

    if (revision == 0U)
    {
        if (s_link_state_lock != NULL)
        {
            xSemaphoreGiveRecursive(s_link_state_lock);
        }
        if (armed)
        {
            _ble_nimble_port_timer_fail_closed(
                kind, &current);
        }
        return false;
    }
    const uint64_t timeout_us =
        (uint64_t)BLE_NIMBLE_PORT_INDICATION_TIMEOUT_MS * 1000U;
    const ble_link_timer_deadline_command_t command =
    {
        .armed = armed,
        .kind = kind,
        .revision = revision,
        .identity = current,
        .deadline_us = armed ? esp_timer_get_time() + timeout_us : 0U,
    };
    const bool applied = ble_link_timer_deadline_apply(
                             &s_timer_deadlines, &command);

    if (applied)
    {
        s_timer_epochs[kind] = revision;
    }
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
    if (!applied)
    {
        /* A stale generation/token is already retired and must not affect
         * the current operation. An invalid arm cannot admit I/O. */
        return !armed;
    }
    xTaskNotifyGive(owner);
    return true;
}

static bool _ble_nimble_port_timer_enqueue_control(
    ble_nimble_port_control_t command, TickType_t wait_ticks)
{
    const TaskHandle_t owner = (TaskHandle_t)(uintptr_t)
                               atomic_load_explicit(
                                   &s_timer_wake_task, memory_order_acquire);

    if (s_timer_command_queue == NULL || owner == NULL ||
            xQueueSend(s_timer_command_queue, &command, wait_ticks) != pdTRUE)
    {
        return false;
    }
    xTaskNotifyGive(owner);
    return true;
}

static bool _ble_nimble_port_arm_indication_timeout(
    bool armed, const ble_link_operation_identity_t *identity)
{
    return _ble_nimble_port_timer_send(
               armed, BLE_NIMBLE_PORT_TIMER_KIND_INDICATION, identity);
}

static esp_err_t _ble_nimble_port_link_update_lock(void *arg)
{
    (void)arg;
    return s_link_state_lock != NULL &&
           xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY) == pdTRUE ?
           ESP_OK : ESP_ERR_INVALID_STATE;
}

static void _ble_nimble_port_link_update_unlock(void *arg)
{
    (void)arg;
    (void)xSemaphoreGiveRecursive(s_link_state_lock);
}

/* Called only by the handoff helper while P is held. No service calls here. */
static esp_err_t _ble_nimble_port_prepare_link_update(
    const ble_port_event_t *event, ble_nimble_link_update_t *update, void *arg)
{
    (void)arg;
    update->type = event->type;
    update->identity = event->identity;
    if (event->type == BLE_PORT_EVENT_CONNECT)
    {
        ble_gap_manager_snapshot_t snapshot;
        if (_ble_nimble_port_gap_snapshot(&snapshot) != ESP_OK ||
                !snapshot.connected || !event->accepted ||
                !_ble_nimble_port_connection_identity_matches(
                    event, BLE_LINK_OPERATION_CONNECT,
                    snapshot.generation, snapshot.conn_handle))
        {
            return ESP_ERR_NOT_FOUND;
        }
        struct ble_gap_conn_desc desc;
        if (ble_gap_conn_find(event->conn_handle, &desc) == 0)
        {
            update->peer_addr_type = desc.peer_id_addr.type;
            memcpy(update->peer_addr, desc.peer_id_addr.val, 6U);
        }
        esp_err_t result = ble_link_session_handle_event(
                               snapshot.generation, BLE_LINK_SESSION_EVENT_ACL_CONNECTED);
        if (result != ESP_OK)
        {
            return result;
        }
        const bool pairing = _ble_nimble_port_pairing_window_open();
        (void)ble_link_session_set_connection_pairing_window(snapshot.generation, pairing);
        const uint32_t flags = ble_link_session_get_state_flags();
        const bool bound = (flags & BLE_LINK_STATE_FLAG_BOUND) &&
                           !(flags & (BLE_LINK_STATE_FLAG_ERROR | BLE_LINK_STATE_FLAG_TRANSITIONING));
        ble_link_recovery_begin(&s_recovery, snapshot.generation, snapshot.conn_handle,
                                bound && !pairing, esp_timer_get_time());
        if (s_recovery.phase == BLE_RECOVERY_OBSERVING)
        {
            _ble_nimble_port_wake_timer_owner(NULL);
        }
        s_link_conn_handle = event->conn_handle;
        s_timer_generation = snapshot.generation;
        return ESP_OK;
    }
    const ble_link_operation_kind_t kind = event->type == BLE_PORT_EVENT_MTU ?
                                           BLE_LINK_OPERATION_MTU : BLE_LINK_OPERATION_SUBSCRIBE;
    if (!_ble_nimble_port_connection_identity_matches(
                event, kind, s_timer_generation, s_link_conn_handle) ||
            (event->type == BLE_PORT_EVENT_SUBSCRIBE &&
             event->attr_handle != ble_link_gatt_server_tx_handle()))
    {
        return ESP_ERR_NOT_FOUND;
    }
    update->mtu = event->mtu;
    update->indicate = event->indicate;
    return ESP_OK;
}

static const ble_nimble_link_events_ops_t s_link_update_ops =
{
    .lock = _ble_nimble_port_link_update_lock,
    .unlock = _ble_nimble_port_link_update_unlock,
    .prepare = _ble_nimble_port_prepare_link_update,
};

static void _ble_nimble_port_observe_status(uint32_t generation)
{
    const ble_link_session_status_t status = ble_link_session_get_status(generation);
    if (ble_link_metrics_status(&s_metrics, generation, status.authenticated, status.control_ready,
                                esp_timer_get_time()))
    {
        LOG_I("link state gen=%" PRIu32 " authenticated=%u control_ready=%u auth_ms=%" PRId32
              " control_ms=%" PRId32, generation, status.authenticated, status.control_ready,
              s_metrics.auth_ms, s_metrics.control_ms);
    }
}

static void _ble_nimble_port_link_gatt_consumer(
    const ble_port_event_t *event, void *arg)
{
    (void)arg;
    if (event->type == BLE_PORT_EVENT_CONNECT ||
            event->type == BLE_PORT_EVENT_MTU ||
            event->type == BLE_PORT_EVENT_SUBSCRIBE)
    {
        const esp_err_t result = ble_nimble_link_events_handle_update(event, &s_link_update_ops);
        if (result == ESP_OK && event->type == BLE_PORT_EVENT_MTU)
        {
            ble_link_metrics_mtu(&s_metrics, event->identity.generation, event->mtu, esp_timer_get_time());
            _ble_nimble_port_observe_status(event->identity.generation);
            LOG_I("mtu gen=%lu conn=%u value=%u",
                  (unsigned long)event->identity.generation,
                  (unsigned)event->conn_handle, (unsigned)event->mtu);
            ble_stream_link_changed(event->identity.generation);
            ble_link_service_wake_owner();
        }
        else if (result == ESP_OK && event->type == BLE_PORT_EVENT_SUBSCRIBE)
        {
            _ble_nimble_port_observe_status(event->identity.generation);
            LOG_I("subscribe gen=%lu conn=%u attr=%u indicate=%u",
                  (unsigned long)event->identity.generation,
                  (unsigned)event->conn_handle, (unsigned)event->attr_handle,
                  (unsigned)event->indicate);
            ble_link_service_wake_owner();
        }
        else if (result != ESP_OK && result != ESP_ERR_NOT_FOUND)
        {
            LOG_E("link update failed type=%d gen=%lu conn=%u result=%d",
                  event->type, (unsigned long)event->identity.generation,
                  (unsigned)event->conn_handle, result);
        }
        return;
    }
    ble_link_operation_identity_t teardown_identity;
    bool teardown = false;
    bool apply_rejected_gate = false;

    memset(&teardown_identity, 0, sizeof(teardown_identity));

    switch (event->type)
    {
    case BLE_PORT_EVENT_DISCONNECT:
    case BLE_PORT_EVENT_ENC_CHANGE:
    case BLE_PORT_EVENT_RESET:
        break;
    default:
        /* Events that never touch the link session do not take the lock. */
        return;
    }
    if (s_link_state_lock != NULL &&
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return;
    }
    switch (event->type)
    {
    case BLE_PORT_EVENT_DISCONNECT:
        /* The gap consumer runs first and already cleared the snapshot;
         * compare against the remembered connection identity. */
        if (!_ble_nimble_port_connection_identity_matches(
                    event, BLE_LINK_OPERATION_DISCONNECT,
                    s_timer_generation, s_link_conn_handle))
        {
            break;
        }
        teardown_identity = event->identity;
        teardown = true;
        (void)ble_link_timer_terminate_retire(
            &s_terminate_obligation, &event->identity);
        (void)ble_link_cleanup_terminal_fence_release(
            &s_cleanup_obligations, event->identity.generation,
            event->conn_handle);
        (void)ble_link_session_handle_event(
            event->identity.generation,
            BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED);
        {
            const ble_link_operation_identity_t indication =
            {
                .generation = s_timer_generation,
                .kind = BLE_LINK_OPERATION_TX_INDICATE,
                .conn_handle = event->conn_handle,
            };

            (void)_ble_nimble_port_arm_indication_timeout(
                false, &indication);
        }
        /* Retire the transaction gate before the next ACL is admitted. */
        s_link_conn_handle = 0U;
        s_timer_generation = 0U;
        break;
    case BLE_PORT_EVENT_RESET:
        ble_link_recovery_reset(&s_recovery);
        if (s_timer_generation != 0U)
        {
            teardown_identity = (ble_link_operation_identity_t)
            {
                .generation = s_timer_generation,
                .kind = BLE_LINK_OPERATION_RESET,
                .conn_handle = s_link_conn_handle,
            };
            teardown = true;
            (void)ble_link_cleanup_terminal_fence_release(
                &s_cleanup_obligations, s_timer_generation,
                s_link_conn_handle);
            (void)ble_link_session_handle_event(
                s_timer_generation, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED);
        }
        {
            const ble_link_operation_identity_t indication =
            {
                .generation = s_timer_generation,
                .kind = BLE_LINK_OPERATION_TX_INDICATE,
                .conn_handle = s_link_conn_handle,
            };

            (void)_ble_nimble_port_arm_indication_timeout(
                false, &indication);
        }
        s_link_conn_handle = 0U;
        s_timer_generation = 0U;
        ble_link_timer_terminate_reset(&s_terminate_obligation);
        if (s_rejected_terminate_obligation.pending)
        {
            ble_link_rejected_terminate_reset(
                &s_rejected_terminate_obligation);
            if (!s_rejected_terminate_exhausted)
            {
                apply_rejected_gate = ble_nimble_pairing_gate_set_hold(
                                          &s_pairing_gate_state,
                                          BLE_NIMBLE_PAIRING_GATE_HOLD_REJECTED_ACL,
                                          false);
                (void)ble_adv_manager_set_pause_reason(
                    BLE_ADV_MANAGER_PAUSE_REASON_REJECTED_ACL, false);
            }
        }
        break;
    case BLE_PORT_EVENT_ENC_CHANGE:
        if (!_ble_nimble_port_connection_identity_matches(
                    event, BLE_LINK_OPERATION_ENCRYPT_CHANGE,
                    s_timer_generation, s_link_conn_handle))
        {
            break;
        }
        if (event->encrypted)
        {
            /* The bond/identity admission facts are accumulated and
             * reported by the GAP listener through the link security
             * reducer; nothing admission-related runs here. */
            break;
        }
        /* Invalidate admission permanently. The physical ACL can still be
         * observed until the controller reports DISCONNECT or RESET. */
        (void)ble_link_session_handle_event(
            event->identity.generation, BLE_LINK_SESSION_EVENT_SECURITY_INVALIDATED);
        teardown_identity = event->identity;
        teardown = true;
        break;
    default:
        break;
    }
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
    if (apply_rejected_gate)
    {
        (void)_ble_nimble_port_apply_pairing_gate_context();
    }
    /* The service owner is allowed to call retained storage callbacks while
     * holding its mutex, and those callbacks take s_link_state_lock. Never
     * form the reverse edge here. The service revalidates the immutable
     * identity under its own lock before closing the adapter session. */
    if (teardown)
    {
        const esp_err_t teardown_result =
            _ble_nimble_port_link_abort(&teardown_identity);
        ble_link_service_wake_owner();

        if (teardown_result != ESP_OK &&
                teardown_result != ESP_ERR_NOT_FOUND)
        {
            LOG_E("session teardown failed result=%d", teardown_result);
        }
        if (teardown_identity.kind == BLE_LINK_OPERATION_DISCONNECT ||
                teardown_identity.kind == BLE_LINK_OPERATION_RESET)
        {
            /* The service session is now closed. Retain physical cleanup for
             * any fresh pairing that did not reach the verified bond boundary
             * before this terminal event. */
            const esp_err_t cleanup_result =
                _ble_nimble_port_queue_terminal_provisional_unpair(
                    &teardown_identity);

            if (cleanup_result != ESP_OK &&
                    cleanup_result != ESP_ERR_NOT_FOUND)
            {
                LOG_E("terminal provisional cleanup failed result=%d",
                      cleanup_result);
            }
        }
    }
}


static void _ble_nimble_port_tx_consumer(
    const ble_port_event_t *event, void *arg)
{
    (void)arg;
    switch (event->type)
    {
    case BLE_PORT_EVENT_NOTIFY_TX:
    {
        /* The scheduler serializes the TX path with its own lock and is
         * safe against synchronous re-entrant events; the link state lock
         * is deliberately NOT taken here because NimBLE may deliver
         * NOTIFY_TX synchronously inside an ops call that already holds
         * it, which would self-deadlock. Any rearm triggered by the
         * scheduler (production_indicate) takes the lock itself. */
        const esp_err_t result = ble_tx_scheduler_handle_notify_tx(event);

        if (result != ESP_OK && result != ESP_ERR_NOT_FOUND &&
                result != ESP_ERR_INVALID_STATE)
        {
            LOG_E("tx scheduler event failed result=%d", result);
        }
        break;
    }
    case BLE_PORT_EVENT_DISCONNECT:
        /* Only the current connection's disconnect resets the scheduler. */
        if (!_ble_nimble_port_connection_identity_matches(
                    event, BLE_LINK_OPERATION_DISCONNECT,
                    s_timer_generation, s_link_conn_handle))
        {
            break;
        }
        _ble_nimble_port_tx_tracker_clear();
        ble_tx_scheduler_reset();
        break;
    case BLE_PORT_EVENT_RESET:
        _ble_nimble_port_tx_tracker_clear();
        ble_tx_scheduler_reset();
        break;
    default:
        break;
    }
}

static void _ble_nimble_port_tx_lock_cb(void *arg)
{
    (void)arg;
    (void)xSemaphoreTake(s_port.adv_lock, portMAX_DELAY);
}

static void _ble_nimble_port_tx_unlock_cb(void *arg)
{
    (void)arg;
    (void)xSemaphoreGive(s_port.adv_lock);
}

static void _ble_nimble_port_adv_lock_cb(void *arg)
{
    (void)arg;
    (void)xSemaphoreTake(s_port.adv_lock, portMAX_DELAY);
}

static void _ble_nimble_port_adv_unlock_cb(void *arg)
{
    (void)arg;
    (void)xSemaphoreGive(s_port.adv_lock);
}

static uint32_t _ble_nimble_port_adv_now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000U);
}

static void _ble_nimble_port_adv_arm_timer(uint32_t delay_ms, void *arg)
{
    (void)delay_ms;
    (void)arg;
    /* Arm and cancel are coalescible deadline-change hints. A task
     * notification cannot be lost when the bounded command queue is full. */
    if (s_port.adv_task != NULL && !s_port.quiescing)
    {
        xTaskNotifyGive(s_port.adv_task);
    }
}

static esp_err_t _ble_nimble_port_adv_manager_init(void)
{
    static const uint8_t device_link_uuid[16] =
    {
        0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
        0x44, 0x4f, 0xf6, 0x65, 0x10, 0x8c, 0x2a, 0x8f,
    };
    static const uint8_t short_name[] = "MT";
    static ble_adv_manager_config_t config =
    {
        .fast_interval_ms = CONFIG_BLE_RUNTIME_ADV_FAST_INTERVAL_MS,
        .slow_interval_ms = CONFIG_BLE_RUNTIME_ADV_SLOW_INTERVAL_MS,
        .fast_window_ms = CONFIG_BLE_RUNTIME_ADV_FAST_WINDOW_MS,
        .short_name = short_name,
        .short_name_len = sizeof(short_name) - 1U,
        .service_uuid = device_link_uuid,
        .now_ms = _ble_nimble_port_adv_now_ms,
        .arm_timer = _ble_nimble_port_adv_arm_timer,
        .timer_arg = NULL,
        .ops = NULL,
        .lock = _ble_nimble_port_adv_lock_cb,
        .unlock = _ble_nimble_port_adv_unlock_cb,
        .lock_arg = NULL,
    };

    if (s_port.adv_lock == NULL)
    {
        s_port.adv_lock = xSemaphoreCreateMutex();
        if (s_port.adv_lock == NULL)
        {
            return ESP_ERR_NO_MEM;
        }
    }
    config.ops = s_port.ops != NULL ? s_port.ops : &s_production_ops;
    ble_adv_manager_init(&config);
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_tx_manager_init(void)
{
    static ble_tx_scheduler_config_t scheduler_config =
    {
        .queue_depth = CONFIG_BLE_RUNTIME_TX_QUEUE_DEPTH,
        .max_frame_bytes = DEVICE_LINK_V1_MAX_ATT_VALUE_BYTES,
        .ops = NULL,
        .completed = _ble_nimble_port_tx_completed,
        .completed_arg = NULL,
        .lock = _ble_nimble_port_tx_lock_cb,
        .unlock = _ble_nimble_port_tx_unlock_cb,
        .lock_arg = NULL,
    };

    if (s_port.adv_lock == NULL)
    {
        s_port.adv_lock = xSemaphoreCreateMutex();
        if (s_port.adv_lock == NULL)
        {
            return ESP_ERR_NO_MEM;
        }
    }
    scheduler_config.ops = s_port.ops != NULL ? s_port.ops : &s_production_ops;
    {
        const esp_err_t scheduler_result = ble_tx_scheduler_init(&scheduler_config);

        if (scheduler_result != ESP_OK)
        {
            return scheduler_result;
        }
    }
    return ESP_OK;
}

static bool _ble_nimble_port_bond_store_verified(
    const struct ble_gap_conn_desc *desc)
{
    if (_ble_nimble_port_storage_error_load() != ESP_OK ||
            desc == NULL || !desc->sec_state.encrypted ||
            !desc->sec_state.bonded || !desc->sec_state.authenticated ||
            !ble_nimble_peer_identity_valid(
                desc->peer_id_addr.type, desc->peer_id_addr.val))
    {
        return false;
    }
    if (desc->sec_state.key_size != 16)
    {
        return false;
    }
    struct ble_store_key_sec key;

    memset(&key, 0, sizeof(key));
    key.peer_addr = desc->peer_id_addr;
    struct ble_store_value_sec peer_sec;
    struct ble_store_value_sec our_sec;

    memset(&peer_sec, 0, sizeof(peer_sec));
    memset(&our_sec, 0, sizeof(our_sec));
    if (ble_store_read_peer_sec(&key, &peer_sec) != 0 ||
            ble_store_read_our_sec(&key, &our_sec) != 0)
    {
        return false;
    }
    /* The contract requires a Secure Connections bond with a 16-byte LTK
     * and both identity keys, indexed by the normalized identity address. */
    if (!peer_sec.sc || !our_sec.sc || !peer_sec.ltk_present ||
            !our_sec.ltk_present || !peer_sec.irk_present ||
            !our_sec.irk_present || !peer_sec.authenticated ||
            !our_sec.authenticated)
    {
        return false;
    }
    return peer_sec.key_size == 16 && our_sec.key_size == 16;
}

uint32_t ble_stream_authorized_generation(uint16_t handle, bool verify_store)
{
    ble_gap_manager_snapshot_t snapshot;
    const uint32_t flags = ble_link_session_get_state_flags();
    if (s_port.quiescing || atomic_load(&s_cleanup_draining) ||
            _ble_nimble_port_storage_error_load() != ESP_OK ||
            !(flags & BLE_LINK_STATE_FLAG_AUTHENTICATED) ||
            (flags & (BLE_LINK_STATE_FLAG_TRANSITIONING | BLE_LINK_STATE_FLAG_ERROR)) ||
            atomic_load(&s_revoke_command_pending) || !s_link_state_lock)
    {
        return 0;
    }
    xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY);
    const bool current = ble_gap_manager_get_snapshot(&snapshot) == ESP_OK &&
                         snapshot.connected && snapshot.conn_handle == handle &&
                         snapshot.generation == s_timer_generation && handle == s_link_conn_handle &&
                         !s_terminate_obligation.pending &&
                         !ble_link_cleanup_terminal_fence_matches(
                             &s_cleanup_obligations, snapshot.generation, handle);
    xSemaphoreGiveRecursive(s_link_state_lock);
    ble_link_dispatcher_facts_t facts;
    if (!current || ble_link_session_get_facts(snapshot.generation, &facts) != ESP_OK ||
            !facts.encrypted)
    {
        return 0;
    }
    if (verify_store)
    {
        struct ble_gap_conn_desc desc;
        /* Only admission callbacks on the host may read the GAP reducer and
         * the live descriptor. Workers use the synchronized generation facts. */
        if (s_link_sec_conn != handle || !ble_link_sec_state_peer_admitted(&s_link_sec_state) ||
                ble_gap_conn_find(handle, &desc) || !_ble_nimble_port_bond_store_verified(&desc))
        {
            return 0;
        }
    }
    return snapshot.generation;
}

static bool _ble_nimble_port_pairing_window_open(void)
{
    return (ble_link_session_get_state_flags() &
            BLE_LINK_STATE_FLAG_BINDABLE) != 0U;
}

static bool _ble_nimble_port_peer_address_valid(const ble_addr_t *address)
{
    /* Accept every NimBLE public/random address container here. Identity-
     * specific static-random validation is applied by the helper below. */
    if (address == NULL || address->type > 3U)
    {
        return false;
    }
    bool nonzero = false;

    for (size_t i = 0U; i < sizeof(address->val); ++i)
    {
        nonzero = nonzero || address->val[i] != 0U;
    }
    return nonzero;
}

static void _ble_nimble_port_track_provisional_candidate(
    uint32_t generation, uint16_t conn_handle,
    bool had_bond, bool pairing_attempted,
    bool identity_ready, const ble_addr_t *peer_id_addr)
{
    if (s_link_state_lock != NULL)
    {
        (void)xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY);
    }
    /* A fresh pairing is uncommitted from its first SMP action until the
     * resulting SC/MITM bond is verified. A restored bond is never a cleanup
     * candidate, even if the peer asks to pair again. */
    s_provisional_candidate_had_bond = had_bond;
    s_provisional_bond = !had_bond && pairing_attempted;
    s_provisional_bond_promoted = false;
    s_provisional_cleanup_queued = false;
    s_provisional_generation = generation;
    s_provisional_conn_handle = conn_handle;
    s_provisional_peer_valid = identity_ready &&
                               ble_nimble_peer_identity_valid(
                                   peer_id_addr->type, peer_id_addr->val);
    memset(&s_provisional_peer, 0, sizeof(s_provisional_peer));
    if (s_provisional_peer_valid)
    {
        s_provisional_peer = *peer_id_addr;
    }
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
}

static void _ble_nimble_port_mark_provisional_pairing(
    uint16_t conn_handle, bool prior_bond_removed)
{
    if (s_link_state_lock != NULL)
    {
        (void)xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY);
    }
    if (conn_handle == s_provisional_conn_handle &&
            !s_provisional_bond_promoted &&
            !s_provisional_cleanup_queued)
    {
        if (prior_bond_removed)
        {
            s_provisional_candidate_had_bond = false;
        }
        if (!s_provisional_candidate_had_bond)
        {
            s_provisional_bond = true;
        }
    }
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
}

static void _ble_nimble_port_commit_provisional_bond(
    uint32_t generation, uint16_t conn_handle)
{
    if (s_link_state_lock != NULL)
    {
        (void)xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY);
    }
    if (generation != 0U && generation == s_provisional_generation &&
            conn_handle == s_provisional_conn_handle &&
            s_provisional_bond &&
            !s_provisional_cleanup_queued)
    {
        s_provisional_bond_promoted = true;
    }
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
}

static void _ble_nimble_port_update_provisional_identity(
    uint32_t generation, uint16_t conn_handle, const ble_addr_t *peer_id_addr)
{
    if (s_link_state_lock != NULL)
    {
        (void)xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY);
    }
    if (s_provisional_generation == generation &&
            s_provisional_conn_handle == conn_handle &&
            ble_nimble_peer_identity_valid(
                peer_id_addr->type, peer_id_addr->val))
    {
        s_provisional_peer = *peer_id_addr;
        s_provisional_peer_valid = true;
    }
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
}

static void _ble_nimble_port_clear_provisional_tracking(void)
{
    if (s_link_state_lock != NULL)
    {
        (void)xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY);
    }
    memset(&s_provisional_peer, 0, sizeof(s_provisional_peer));
    s_provisional_bond = false;
    s_provisional_bond_promoted = false;
    s_provisional_cleanup_queued = false;
    s_provisional_candidate_had_bond = false;
    s_provisional_peer_valid = false;
    s_provisional_generation = 0U;
    s_provisional_conn_handle = 0U;
    if (s_link_state_lock != NULL)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
}

static void _ble_nimble_port_tune_link(uint16_t handle)
{
    /* 2120 us accommodates a full encrypted 251-octet PDU even at 1M. */
    const int dle = ble_gap_set_data_len(handle, BLE_STREAM_LINK_OCTETS, 2120U);
    /* The central requests 2M on the first CoC. Starting a second PHY
     * procedure here collides with connection parameter negotiation. */
    if (s_metrics.generation && s_metrics.handle == handle)
    {
        s_metrics.dle_result = dle;
        LOG_I("DLE request gen=%" PRIu32 " octets=%u time_us=2120 rc=%d",
              s_metrics.generation, BLE_STREAM_LINK_OCTETS, dle);
    }
}

/**
 * @brief Apply the actions returned by the link security reducer.
 *
 * Runs in the GAP listener context (host task) where the admission facts
 * were accumulated. The generation used for the session events is read
 * from the GAP manager snapshot, which the gap consumer updates first.
 */
static void _ble_nimble_port_apply_sec_actions(
    uint32_t actions, uint16_t conn_handle)
{
    ble_gap_manager_snapshot_t snapshot;
    uint32_t generation = 0U;

    if (_ble_nimble_port_gap_snapshot(&snapshot) == ESP_OK)
    {
        generation = snapshot.generation;
    }
    if ((actions & BLE_LINK_SEC_ACTION_REPORT_LINK_ENCRYPTED) != 0U)
    {
        (void)ble_link_session_handle_event(
            generation, BLE_LINK_SESSION_EVENT_LINK_ENCRYPTED);
        _ble_nimble_port_tune_link(conn_handle);
    }
    if ((actions & BLE_LINK_SEC_ACTION_REPORT_BOND_VERIFIED) != 0U)
    {
        (void)ble_link_session_handle_event(
            generation, BLE_LINK_SESSION_EVENT_SC_BOND_VERIFIED);
    }
    if ((actions & BLE_LINK_SEC_ACTION_SET_IDENTITY_KNOWN) != 0U)
    {
        (void)ble_link_session_set_identity_known(generation, true);
    }
    if ((actions & BLE_LINK_SEC_ACTION_REPORT_BOND_VERIFIED) != 0U &&
            ble_link_sec_state_provisional_bond_verified(
                &s_link_sec_state))
    {
        const esp_err_t authorization_result =
            ble_link_session_set_authorization(true, 0U);

        if (authorization_result == ESP_OK)
        {
            /* Publish BOUND only after every connection-scoped security fact
             * is installed. The owner may close the pairing window as soon as
             * it observes BOUND, so an intermediate unverified state must not
             * be externally visible. */
            _ble_nimble_port_commit_provisional_bond(
                generation, conn_handle);
            ble_stream_binding_commit(true);
        }
        else
        {
            LOG_E("bond authorization failed result=%d",
                  authorization_result);
        }
    }
    if (actions & (BLE_LINK_SEC_ACTION_REPORT_LINK_ENCRYPTED |
                   BLE_LINK_SEC_ACTION_REPORT_BOND_VERIFIED |
                   BLE_LINK_SEC_ACTION_SET_IDENTITY_KNOWN))
    {
        _ble_nimble_port_observe_status(generation);
        if (ble_link_session_get_status(generation).authenticated && s_link_state_lock &&
                xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY) == pdTRUE)
        {
            ble_link_recovery_authenticated(&s_recovery, generation);
            ble_link_session_set_recovery(generation, false);
            xSemaphoreGiveRecursive(s_link_state_lock);
            _ble_nimble_port_wake_timer_owner(NULL);
        }
        ble_stream_link_changed(generation);
        ble_link_service_wake_owner();
    }
    if ((actions & BLE_LINK_SEC_ACTION_DELETE_BOND) != 0U)
    {
        const bool terminate =
            (actions & BLE_LINK_SEC_ACTION_TERMINATE) != 0U;
        const esp_err_t delete_result =
            _ble_nimble_port_queue_peer_unpair(conn_handle, terminate);

        if (delete_result != ESP_OK)
        {
            ESP_LOGW(TAG, "orphan bond cleanup failed (%d)", delete_result);
        }
    }
    /* DELETE_BOND retains the corresponding host-event termination. The
     * security reducer never emits TERMINATE without DELETE_BOND, so there is
     * no second raw handle-only side effect in this callback. */
}

/**
 * @brief Query whether the store holds a bond for the connection identity.
 *
 * Connection-scoped prior-bond snapshot: called at connect and identity
 * resolution time, before any pairing of the current connection could
 * have persisted keys, so it distinguishes a pre-existing bond from one
 * created by the current pairing.
 */
static bool _ble_nimble_port_peer_has_bond(
    const struct ble_gap_conn_desc *desc)
{
    if (desc == NULL ||
            !ble_nimble_peer_identity_valid(
                desc->peer_id_addr.type, desc->peer_id_addr.val))
    {
        return false;
    }
    struct ble_store_key_sec key;

    memset(&key, 0, sizeof(key));
    key.peer_addr = desc->peer_id_addr;
    struct ble_store_value_sec value;

    memset(&value, 0, sizeof(value));
    return ble_store_read_peer_sec(&key, &value) == 0 &&
           value.ltk_present;
}

static int _ble_nimble_port_unpair_peer(const ble_addr_t *peer_id_addr)
{
    if (peer_id_addr == NULL)
    {
        return BLE_HS_EINVAL;
    }
    if (_ble_nimble_port_storage_error_load() != ESP_OK)
    {
        return BLE_HS_ESTORE_FAIL;
    }
    /* Remove the controller resolving-list entry while the normalized peer
     * identity is still available. Calling ble_gap_unpair() after deleting
     * the store cannot do this in controller-privacy mode because it first
     * looks the IRK up in PEER_SEC. An absent entry is already converged. */
    const int privacy_result = ble_hs_pvcy_remove_entry(
                                   peer_id_addr->type, peer_id_addr->val);

    if (privacy_result != 0 &&
            privacy_result != BLE_HS_HCI_ERR(BLE_ERR_UNK_CONN_ID))
    {
        LOG_W("peer privacy cleanup failed result=%d", privacy_result);
        return privacy_result;
    }
    /* The caller owns ACL termination. Delete the records directly and
     * check persistence even when the peer has only residual entries. */
    int result = ble_store_util_delete_peer(peer_id_addr);

    if (result != 0)
    {
        /* The IDF store removes the RAM entry before persisting NVS and does
         * not roll RAM back on persist failure. A later same-run absence is
         * therefore not durable confirmation; latch the host run fail closed
         * so only a reload from NVS may retry this obligation. */
        _ble_nimble_port_latch_storage_error(ESP_FAIL);
        LOG_W("peer unpair failed result=%d", result);
        return result;
    }
    static const int s_peer_store_types[] =
    {
        BLE_STORE_OBJ_TYPE_OUR_SEC,
        BLE_STORE_OBJ_TYPE_PEER_SEC,
        BLE_STORE_OBJ_TYPE_CCCD,
    };

    for (size_t type_index = 0U;
            type_index < sizeof(s_peer_store_types) /
            sizeof(s_peer_store_types[0]); ++type_index)
    {
        ble_addr_t residual[CONFIG_BT_NIMBLE_MAX_BONDS];
        size_t residual_count = 0U;
        const esp_err_t collect_result = _ble_nimble_port_collect_residuals(
                                             s_peer_store_types[type_index],
                                             residual, &residual_count,
                                             CONFIG_BT_NIMBLE_MAX_BONDS);

        if (collect_result != ESP_OK)
        {
            _ble_nimble_port_latch_storage_error(collect_result);
            return BLE_HS_ESTORE_CAP;
        }
        for (size_t peer_index = 0U; peer_index < residual_count;
                ++peer_index)
        {
            if (ble_addr_cmp(&residual[peer_index], peer_id_addr) == 0)
            {
                _ble_nimble_port_latch_storage_error(ESP_FAIL);
                LOG_W("peer store residual type=%d",
                      s_peer_store_types[type_index]);
                return BLE_HS_ESTORE_FAIL;
            }
        }
    }
    /* Check this peer by identity, including an RPA-only residual. */
    struct ble_store_key_rpa_rec rpa_key =
    {
        .peer_rpa_addr = *peer_id_addr,
        .idx = 0U,
    };
    struct ble_store_value_rpa_rec rpa_value;

    memset(&rpa_value, 0, sizeof(rpa_value));
    const int rpa_result = ble_store_read_rpa_rec(&rpa_key, &rpa_value);

    if (rpa_result != BLE_HS_ENOENT)
    {
        _ble_nimble_port_latch_storage_error(ESP_FAIL);
        LOG_W("peer RPA store residual result=%d", rpa_result);
        return rpa_result == 0 ? BLE_HS_ESTORE_FAIL : rpa_result;
    }
    return 0;
}

static esp_err_t _ble_nimble_port_queue_peer_unpair_address(
    const ble_addr_t *peer_id_addr, uint16_t conn_handle,
    bool terminate_conn)
{
    if (peer_id_addr == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    ble_gap_manager_snapshot_t snapshot;
    uint32_t generation = 0U;

    if (_ble_nimble_port_gap_snapshot(&snapshot) == ESP_OK &&
            snapshot.connected && snapshot.conn_handle == conn_handle)
    {
        generation = snapshot.generation;
    }
    if (generation == 0U || s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const uint32_t token = _ble_nimble_port_next_operation_token_locked();

    xSemaphoreGiveRecursive(s_link_state_lock);
    if (token == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const ble_link_cleanup_request_t request =
    {
        .identity =
        {
            .generation = generation,
            .token = token,
            .kind = BLE_LINK_OPERATION_PEER_CLEANUP,
            .conn_handle = conn_handle,
        },
        .peer_addr_type = peer_id_addr->type,
        .peer_addr =
        {
            peer_id_addr->val[0], peer_id_addr->val[1],
            peer_id_addr->val[2], peer_id_addr->val[3],
            peer_id_addr->val[4], peer_id_addr->val[5],
        },
        .peer_addr_valid = true,
        .terminate_conn = terminate_conn,
    };

    return _ble_nimble_port_retain_cleanup(&request);
}

static esp_err_t _ble_nimble_port_queue_peer_unpair(
    uint16_t conn_handle, bool terminate_conn)
{
    struct ble_gap_conn_desc desc;

    if (ble_gap_conn_find(conn_handle, &desc) != 0)
    {
        return ESP_ERR_NOT_FOUND;
    }
    return _ble_nimble_port_queue_peer_unpair_address(
               &desc.peer_id_addr, conn_handle, terminate_conn);
}

static esp_err_t _ble_nimble_port_queue_provisional_unpair(
    const ble_link_operation_identity_t *identity, bool terminate_conn)
{
    if (identity == NULL ||
            identity->kind != BLE_LINK_OPERATION_PROVISIONAL_DISCARD ||
            s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ble_nimble_smp_candidate_cleanup_required(
                s_provisional_candidate_had_bond,
                s_provisional_bond, s_provisional_bond_promoted))
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
        return ESP_OK;
    }
    if (identity->generation != s_provisional_generation ||
            identity->conn_handle != s_provisional_conn_handle)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
        return ESP_ERR_NOT_FOUND;
    }
    const ble_link_cleanup_request_t request =
    {
        .identity = *identity,
        .peer_addr_type = s_provisional_peer.type,
        .peer_addr =
        {
            s_provisional_peer.val[0], s_provisional_peer.val[1],
            s_provisional_peer.val[2], s_provisional_peer.val[3],
            s_provisional_peer.val[4], s_provisional_peer.val[5],
        },
        .peer_addr_valid = s_provisional_peer_valid,
        .delete_all_if_unresolved = !s_provisional_peer_valid,
        .provisional = true,
        .terminate_conn = terminate_conn,
    };

    const esp_err_t result = _ble_nimble_port_retain_cleanup(&request);

    if (result == ESP_OK &&
            identity->generation == s_provisional_generation &&
            identity->conn_handle == s_provisional_conn_handle)
    {
        /* Keep this flag linearized with the helper retain. The owner was
         * notified, but cannot claim the request until this recursive lock's
         * outer level is released. */
        s_provisional_cleanup_queued = true;
    }
    xSemaphoreGiveRecursive(s_link_state_lock);
    return result;
}

static esp_err_t _ble_nimble_port_queue_terminal_provisional_unpair(
    const ble_link_operation_identity_t *terminal_identity)
{
    if (terminal_identity == NULL || terminal_identity->generation == 0U ||
            (terminal_identity->kind != BLE_LINK_OPERATION_DISCONNECT &&
             terminal_identity->kind != BLE_LINK_OPERATION_RESET) ||
            s_link_state_lock == NULL ||
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) != pdTRUE)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!ble_nimble_smp_candidate_cleanup_required(
                s_provisional_candidate_had_bond,
                s_provisional_bond, s_provisional_bond_promoted) ||
            s_provisional_cleanup_queued)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
        return ESP_OK;
    }
    if (terminal_identity->generation != s_provisional_generation ||
            terminal_identity->conn_handle != s_provisional_conn_handle)
    {
        xSemaphoreGiveRecursive(s_link_state_lock);
        return ESP_ERR_NOT_FOUND;
    }
    const uint32_t token = _ble_nimble_port_next_operation_token_locked();

    xSemaphoreGiveRecursive(s_link_state_lock);
    if (token == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const ble_link_operation_identity_t cleanup_identity =
    {
        .generation = terminal_identity->generation,
        .token = token,
        .kind = BLE_LINK_OPERATION_PROVISIONAL_DISCARD,
        .conn_handle = terminal_identity->conn_handle,
    };

    return _ble_nimble_port_queue_provisional_unpair(
               &cleanup_identity, false);
}

static bool _ble_nimble_port_execute_unpair(
    const ble_link_cleanup_request_t *request)
{
    /* Let the GAP callback or SMP procedure that queued this command return
     * before touching the store and connection state. The whole deletion
     * runs under the storage lock: the host task may concurrently reconcile
     * the same store, and interleaved record reads/deletes would corrupt
     * both. */
    vTaskDelay(pdMS_TO_TICKS(BLE_NIMBLE_PORT_SECURITY_COMMAND_DELAY_MS));
    _ble_nimble_port_storage_lock();
    if (_ble_nimble_port_storage_error_load() != ESP_OK)
    {
        _ble_nimble_port_storage_unlock();
        return false;
    }

    /* ble_gap_unpair() refuses with BLE_HS_EBUSY while advertising is
     * active, and a disconnect cleanup races the advertising resume of the
     * previous ACL. Pause advertising and wait for the STOPPED state before
     * touching the store; a failed pause fails closed without deleting. */
    const esp_err_t pause_result = _ble_nimble_port_wait_for_adv_stopped(
                                       BLE_ADV_MANAGER_PAUSE_REASON_PEER_CLEANUP);
    const bool paused = pause_result == ESP_OK;
    bool complete = false;

    if (!paused)
    {
        /* Every mandatory unpair (provisional cleanup, malformed-bond
         * eviction, replacement) fails closed: the retained obligation
         * retries and advertising is never explicitly resumed here. */
        LOG_W("unpair advertising pause failed result=%d", pause_result);
        goto exit;
    }

    ble_addr_t peer_id_addr = {.type = request->peer_addr_type};
    memcpy(peer_id_addr.val, request->peer_addr, sizeof(peer_id_addr.val));
    bool peer_addr_valid = request->peer_addr_valid &&
                           _ble_nimble_port_peer_address_valid(&peer_id_addr);
    struct ble_gap_conn_desc desc;
    ble_gap_manager_snapshot_t snapshot;
    const bool same_acl =
        request->identity.generation != 0U &&
        _ble_nimble_port_gap_snapshot(&snapshot) == ESP_OK &&
        snapshot.connected &&
        snapshot.generation == request->identity.generation &&
        snapshot.conn_handle == request->identity.conn_handle;

    if (request->terminate_conn && same_acl)
    {
        /* The delete helper can implicitly terminate a matching peer. First
         * retain and await the exact accepted ACL's terminal callback; only a
         * later retry with no live generation may touch the peer store. */
        ble_link_operation_identity_t terminate = request->identity;

        terminate.kind = BLE_LINK_OPERATION_TERMINATE;
        (void)_ble_nimble_port_retain_terminate(&terminate);
        goto exit;
    }

    if (request->invalidate_authorization)
    {
        const esp_err_t invalidate_result =
            _ble_nimble_port_invalidate_authorization();

        if (invalidate_result != ESP_OK)
        {
            goto exit;
        }
    }
    if (!peer_addr_valid && same_acl &&
            ble_gap_conn_find(request->identity.conn_handle, &desc) == 0 &&
            _ble_nimble_port_peer_address_valid(&desc.peer_id_addr))
    {
        peer_id_addr = desc.peer_id_addr;
        peer_addr_valid = true;
    }
    if ((peer_addr_valid || request->delete_all_if_unresolved) &&
            ble_link_service_clear_bound_location() != ESP_OK)
    {
        goto exit;
    }
    int unpair_result = 0;

    if (peer_addr_valid)
    {
        unpair_result = _ble_nimble_port_unpair_peer(&peer_id_addr);
        if (unpair_result == BLE_HS_EBUSY)
        {
            /* Advertising was paused and STOPPED was confirmed, yet the
             * host still refused: retry with a bounded backoff before
             * failing closed. */
            for (unsigned int attempt = 0U; attempt < 5U; ++attempt)
            {
                vTaskDelay(pdMS_TO_TICKS(
                               BLE_NIMBLE_PORT_SECURITY_COMMAND_DELAY_MS));
                unpair_result = _ble_nimble_port_unpair_peer(&peer_id_addr);
                if (unpair_result != BLE_HS_EBUSY)
                {
                    break;
                }
            }
        }
    }
    else if (request->delete_all_if_unresolved)
    {
        /* The ACL never resolved an identity, so the fresh provisional bond
         * cannot be targeted. With a one-bond store, the remaining bond can
         * only belong to this uncommitted pairing attempt. */
        const esp_err_t delete_result = _ble_nimble_port_delete_all_bonds();

        unpair_result = delete_result == ESP_OK ? 0 : -1;
    }
    else
    {
        goto exit;
    }
    if (unpair_result != 0)
    {
        /* Every mandatory deletion (provisional cleanup, malformed bond
         * eviction, replacement unpair) fails closed: an unfulfilled
         * intent must not silently vanish and reopen advertising with the
         * bond still present. */
        LOG_W("bond cleanup failed result=%d", unpair_result);
        goto exit;
    }
    complete = true;

exit:
    /* The retained owner retires the exact executed snapshot first and only
     * then releases advertising if the whole regular+overflow state is empty. */
    _ble_nimble_port_storage_unlock();
    return complete;
}

static esp_err_t _ble_nimble_port_invalidate_authorization(void)
{
    ble_stream_abort(0);
    ble_link_service_clear_session_state();
    const esp_err_t session_result =
        ble_link_session_set_authorization(false, 0U);

    return session_result == ESP_OK ? ble_stream_binding_clear() : session_result;
}

/**
 * @brief Verify a stored bond for a normalized identity without a live
 * connection (startup reconciliation).
 *
 * Mirrors _ble_nimble_port_bond_store_verified() but keys the store by the
 * identity address instead of a connection descriptor. Returns
 * ESP_OK with *out_verified = false when no valid bond exists (the caller
 * may delete it); any other return is a storage I/O failure and the caller
 * must fail closed.
 */
static esp_err_t _ble_nimble_port_bond_store_verified_identity(
    const ble_addr_t *peer_id_addr, bool *out_verified)
{
    if (peer_id_addr == NULL || out_verified == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    *out_verified = false;
    if (!ble_nimble_peer_identity_valid(
                peer_id_addr->type, peer_id_addr->val))
    {
        return ESP_OK;
    }
    struct ble_store_key_sec key;

    memset(&key, 0, sizeof(key));
    key.peer_addr = *peer_id_addr;
    struct ble_store_value_sec peer_sec;
    struct ble_store_value_sec our_sec;

    memset(&peer_sec, 0, sizeof(peer_sec));
    memset(&our_sec, 0, sizeof(our_sec));
    const int peer_result = ble_store_read_peer_sec(&key, &peer_sec);
    const int our_result = ble_store_read_our_sec(&key, &our_sec);

    if (peer_result == BLE_HS_ENOENT || our_result == BLE_HS_ENOENT)
    {
        /* No (complete) bond for this identity: the caller may clean up. */
        return ESP_OK;
    }
    if (peer_result != 0 || our_result != 0)
    {
        ESP_LOGW(TAG, "bond store read failed (%d, %d)",
                 peer_result, our_result);
        return ESP_FAIL;
    }
    /* The contract requires a Secure Connections bond with a 16-byte LTK
     * and both identity keys, indexed by the normalized identity address. */
    *out_verified = peer_sec.sc && our_sec.sc &&
                    peer_sec.ltk_present && our_sec.ltk_present &&
                    peer_sec.irk_present && our_sec.irk_present &&
                    peer_sec.authenticated && our_sec.authenticated &&
                    peer_sec.key_size == 16 && our_sec.key_size == 16;
    return ESP_OK;
}

static bool _ble_nimble_port_durable_bond_present(void)
{
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;
    const int enumerate_result = ble_store_util_bonded_peers(
                                     peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS);

    if (enumerate_result != 0 || count < 0 ||
            count > CONFIG_BT_NIMBLE_MAX_BONDS)
    {
        return true;
    }
    for (int i = 0; i < count; ++i)
    {
        bool verified = false;

        if (_ble_nimble_port_bond_store_verified_identity(
                    &peers[i], &verified) != ESP_OK)
        {
            return true;
        }
        if (verified)
        {
            return true;
        }
    }
    return false;
}

/**
 * @brief Startup reconciliation of the single v1 bond.
 *
 * Runs after the NimBLE host synchronizes, before advertising starts:
 *
 * - a bond whose store material is complete (SC, 16-byte LTK, both identity
 *   keys) restores the long-term binding (BLE_LINK_STATE_FLAG_BOUND);
 * - malformed bond material is deleted.
 *
 * The single-bond model admits at most one bonded peer; any mismatch
 * converges to unbound. A storage or reconciliation failure returns an
 * error so the runtime start fails closed instead of advertising.
 */
static esp_err_t _ble_nimble_port_reconcile_storage_locked(void)
{
    esp_err_t result = ESP_OK;
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;

    const int enumerate_result = ble_store_util_bonded_peers(
                                     peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS);

    if (enumerate_result != 0 || count < 0 ||
            count > CONFIG_BT_NIMBLE_MAX_BONDS)
    {
        ESP_LOGW(TAG, "bonded peers enumeration failed (%d, %d)",
                 enumerate_result, count);
        result = ESP_FAIL;
        goto exit;
    }
    bool matching_bond = false;
    ble_addr_t matching_peer = {0};

    if (count > 0)
    {
        bool verified = false;

        matching_peer = peers[0];
        result = _ble_nimble_port_bond_store_verified_identity(
                     &peers[0], &verified);
        if (result != ESP_OK)
        {
            goto exit;
        }
        if (verified)
        {
            matching_bond = true;
        }
        else if (_ble_nimble_port_unpair_peer(&peers[0]) != 0)
        {
            ESP_LOGW(TAG, "malformed bond deletion failed");
            result = ESP_FAIL;
            goto exit;
        }
    }
    {
        /* Sweep residual bond records of every object type - even when a
         * verified matching bond exists, because other peers (or a power
         * cut between store records) can leave PEER_SEC/CCCD/PEER_ADDR
         * without OUR_SEC, and bonded_peers() only enumerates OUR_SEC.
         * Residuals of the verified matching peer are part of its bond
         * and are preserved. */
        ble_addr_t residual[CONFIG_BT_NIMBLE_MAX_BONDS];
        size_t residual_count = 0U;

        result = _ble_nimble_port_collect_residuals(
                     BLE_STORE_OBJ_TYPE_PEER_SEC, residual, &residual_count,
                     sizeof(residual) / sizeof(residual[0]));

        if (result != ESP_OK)
        {
            goto exit;
        }
        result = _ble_nimble_port_collect_residuals(
                     BLE_STORE_OBJ_TYPE_CCCD, residual, &residual_count,
                     sizeof(residual) / sizeof(residual[0]));

        if (result != ESP_OK)
        {
            goto exit;
        }
        result = _ble_nimble_port_collect_durable_rpa_residuals(
                     residual, &residual_count,
                     sizeof(residual) / sizeof(residual[0]));

        if (result != ESP_OK)
        {
            goto exit;
        }
        for (size_t i = 0U; i < residual_count; ++i)
        {
            if (matching_bond &&
                    ble_addr_cmp(&residual[i], &matching_peer) == 0)
            {
                continue;
            }
            if (_ble_nimble_port_unpair_peer(&residual[i]) != 0)
            {
                ESP_LOGW(TAG, "reconcile residual deletion failed");
                result = ESP_FAIL;
                goto exit;
            }
        }
    }
    {
        if (!matching_bond)
        {
            result = ble_link_service_clear_bound_location();
            if (result != ESP_OK)
            {
                goto exit;
            }
        }
        /* Converge the persistent bound fact exactly: only a verified
         * matching bond reports BOUND; every other successful outcome
         * (no record, malformed, or no match) reports UNBOUND, including
         * after a host reset within the same boot. */
        const esp_err_t bound_result =
            ble_link_session_set_authorization(matching_bond, 0U);

        if (bound_result != ESP_OK)
        {
            result = bound_result;
            goto exit;
        }
        if (matching_bond)
        {
            ble_stream_binding_commit(false);
        }
        else
        {
            result = ble_stream_binding_clear();
        }
    }

exit:
    (void)matching_peer;
    return result;
}

typedef struct ble_nimble_port_store_reset_context
{
    struct ble_store_value_rpa_rec rpa[CONFIG_BT_NIMBLE_MAX_BONDS];
    size_t rpa_count;
} ble_nimble_port_store_reset_context_t;

static esp_err_t _ble_nimble_port_exact_rpa_key_absent(
    const ble_addr_t *address)
{
    if (address == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const struct ble_store_key_rpa_rec key =
    {
        .peer_rpa_addr = *address,
        .idx = 0U,
    };
    struct ble_store_value_rpa_rec value;

    memset(&value, 0, sizeof(value));
    const int result = ble_store_read_rpa_rec(&key, &value);

    if (result == BLE_HS_ENOENT)
    {
        return ESP_OK;
    }
    return result == 0 ? ESP_ERR_INVALID_STATE : ESP_FAIL;
}

static esp_err_t _ble_nimble_port_delete_exact_rpa_key(
    const ble_addr_t *address)
{
    if (address == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    const struct ble_store_key_rpa_rec key =
    {
        .peer_rpa_addr = *address,
        .idx = 0U,
    };

    for (size_t attempt = 0U; attempt < CONFIG_BT_NIMBLE_MAX_BONDS;
            ++attempt)
    {
        struct ble_store_value_rpa_rec value;

        memset(&value, 0, sizeof(value));
        const int read_result = ble_store_read_rpa_rec(&key, &value);

        if (read_result == BLE_HS_ENOENT)
        {
            return ESP_OK;
        }
        if (read_result != 0 || ble_store_delete_rpa_rec(&key) != 0)
        {
            return ESP_FAIL;
        }
    }
    return _ble_nimble_port_exact_rpa_key_absent(address);
}

static esp_err_t _ble_nimble_port_prepare_runtime_store_reset(void *context)
{
    ble_nimble_port_store_reset_context_t *reset = context;

    if (reset == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    memset(reset, 0, sizeof(*reset));
    nvs_handle_t handle;
    esp_err_t result = nvs_open(
                           BLE_NIMBLE_PORT_STORE_NAMESPACE, NVS_READONLY,
                           &handle);

    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        return ESP_OK;
    }
    if (result != ESP_OK)
    {
        return result;
    }
    for (size_t entry = 1U; entry <= CONFIG_BT_NIMBLE_MAX_BONDS; ++entry)
    {
        char key[BLE_NIMBLE_PORT_STORE_KEY_BYTES];
        bool present = false;
        bool valid_size = false;

        result = _ble_nimble_port_format_rpa_key(entry, key);
        if (result != ESP_OK)
        {
            break;
        }
        struct ble_store_value_rpa_rec value;

        result = _ble_nimble_port_read_durable_rpa_blob(
                     handle, true, key, &value, &present, &valid_size);
        if (result != ESP_OK)
        {
            break;
        }
        /* Invalid-length blobs are not restored by IDF and need no RAM key.
         * Preserve every exact-size value, including semantically malformed
         * ones, so factory reset can still remove a value that IDF accepted. */
        if (present && valid_size)
        {
            if (reset->rpa_count >= CONFIG_BT_NIMBLE_MAX_BONDS)
            {
                result = ESP_ERR_INVALID_SIZE;
                break;
            }
            reset->rpa[reset->rpa_count] = value;
            reset->rpa_count++;
        }
    }
    nvs_close(handle);
    return result;
}

/**
 * @brief Delete every stored bond (and its CCCDs) on the host core.
 *
 * ble_store_util_bonded_peers() only enumerates OUR_SEC records, so an
 * interrupted deletion (power cut between store records) can leave
 * PEER_SEC/CCCD/PEER_ADDR residuals behind. The sweep therefore also
 * collects every peer address visible in the residual record types and
 * deletes them. The private NVS namespace is erased first so a malformed blob
 * cannot make an IDF RAM-store persistence pass fail before durable deletion.
 * The still-loaded RAM identities are then used to remove controller privacy
 * entries and clear the public store. A final namespace erase removes anything
 * re-persisted while clearing RAM. The caller may clear its revoke journal only
 * after the empty store passes the startup durable-vs-RAM audit.
 */
static esp_err_t _ble_nimble_port_delete_all_bonds(void)
{
    ble_nimble_port_store_reset_context_t context = {0};
    const ble_nimble_store_reset_ops_t ops =
    {
        .prepare_runtime_cleanup =
        _ble_nimble_port_prepare_runtime_store_reset,
        .erase_namespace = _ble_nimble_port_reset_erase_namespace,
        .clear_runtime = _ble_nimble_port_clear_runtime_store,
        .audit_empty = _ble_nimble_port_reset_audit_empty,
        .context = &context,
    };
    const esp_err_t result = ble_nimble_store_reset_run(&ops);

    if (result != ESP_OK)
    {
        _ble_nimble_port_latch_storage_error(result);
        ESP_LOGW(TAG, "revoke peer-store reset failed (%d)", result);
    }
    _ble_nimble_port_zeroize(&context, sizeof(context));
    return result;
}

static esp_err_t _ble_nimble_port_clear_runtime_store(void *context)
{
    ble_nimble_port_store_reset_context_t *reset = context;

    if (reset == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int count = 0;

    const int enumerate_result = ble_store_util_bonded_peers(
                                     peers, &count, CONFIG_BT_NIMBLE_MAX_BONDS);

    if (enumerate_result != 0 || count < 0 ||
            count > CONFIG_BT_NIMBLE_MAX_BONDS)
    {
        _ble_nimble_port_latch_storage_error(ESP_FAIL);
        ESP_LOGW(TAG, "revoke bond enumeration failed (%d, %d)",
                 enumerate_result, count);
        return ESP_FAIL;
    }
    for (int i = 0; i < count; ++i)
    {
        if (_ble_nimble_port_unpair_peer(&peers[i]) != 0)
        {
            ESP_LOGW(TAG, "revoke bond deletion failed");
            return ESP_FAIL;
        }
    }
    /* Sweep residual records of every bond object type: a peer whose
     * OUR_SEC was already deleted is invisible to bonded_peers(). */
    {
        static const int s_bond_types[] =
        {
            BLE_STORE_OBJ_TYPE_PEER_SEC,
            BLE_STORE_OBJ_TYPE_CCCD,
        };
        ble_addr_t residual[CONFIG_BT_NIMBLE_MAX_BONDS];
        size_t residual_count = 0U;

        for (size_t t = 0U; t < sizeof(s_bond_types) / sizeof(s_bond_types[0]);
                ++t)
        {
            const int type = s_bond_types[t];
            const esp_err_t collect = _ble_nimble_port_collect_residuals(
                                          type, residual, &residual_count,
                                          sizeof(residual) / sizeof(residual[0]));

            if (collect != ESP_OK)
            {
                return collect;
            }
        }
        for (size_t i = 0U; i < residual_count; ++i)
        {
            if (_ble_nimble_port_unpair_peer(&residual[i]) != 0)
            {
                ESP_LOGW(TAG, "revoke residual deletion failed");
                return ESP_FAIL;
            }
        }
    }
    /* Use both lookup forms captured before namespace erase so an orphan
     * with no OUR_SEC entry can still be removed and verified. */
    for (size_t i = 0U; i < reset->rpa_count; ++i)
    {
        const struct ble_store_value_rpa_rec *rpa = &reset->rpa[i];

        if (ble_nimble_peer_identity_valid(
                    rpa->peer_addr.type, rpa->peer_addr.val))
        {
            const int privacy_result = ble_hs_pvcy_remove_entry(
                                           rpa->peer_addr.type,
                                           rpa->peer_addr.val);

            if (privacy_result != 0 &&
                    privacy_result !=
                    BLE_HS_HCI_ERR(BLE_ERR_UNK_CONN_ID))
            {
                ESP_LOGW(TAG, "revoke RPA privacy cleanup failed (%d)",
                         privacy_result);
                return ESP_FAIL;
            }
        }
        esp_err_t rpa_result = _ble_nimble_port_delete_exact_rpa_key(
                                   &rpa->peer_rpa_addr);

        if (rpa_result == ESP_OK)
        {
            rpa_result = _ble_nimble_port_delete_exact_rpa_key(
                             &rpa->peer_addr);
        }
        if (rpa_result != ESP_OK)
        {
            ESP_LOGW(TAG, "revoke exact RPA deletion failed (%d)",
                     rpa_result);
            return rpa_result;
        }
    }
    /* Verify the store is fully empty before the journal is cleared: a
     * residual record would otherwise resurrect after the revoke. */
    {
        static const int s_check_types[] =
        {
            BLE_STORE_OBJ_TYPE_OUR_SEC,
            BLE_STORE_OBJ_TYPE_PEER_SEC,
            BLE_STORE_OBJ_TYPE_CCCD,
        };

        for (size_t t = 0U; t < sizeof(s_check_types) / sizeof(s_check_types[0]);
                ++t)
        {
            int remaining = 0;

            if (ble_store_util_count(s_check_types[t], &remaining) != 0)
            {
                _ble_nimble_port_latch_storage_error(ESP_FAIL);
                ESP_LOGW(TAG, "revoke store count failed");
                return ESP_FAIL;
            }
            if (remaining != 0)
            {
                ESP_LOGW(TAG, "revoke store not empty after deletion");
                return ESP_FAIL;
            }
        }
    }
    const int clear_result = ble_store_clear();

    if (clear_result != 0)
    {
        _ble_nimble_port_latch_storage_error(ESP_FAIL);
        ESP_LOGW(TAG, "revoke RAM store clear failed (%d)", clear_result);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_erase_store_namespace(void)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open(
                           BLE_NIMBLE_PORT_STORE_NAMESPACE, NVS_READWRITE,
                           &handle);

    if (result != ESP_OK)
    {
        return result;
    }
    result = nvs_erase_all(handle);
    if (result == ESP_OK)
    {
        result = nvs_commit(handle);
    }
    nvs_close(handle);
    return result;
}

static esp_err_t _ble_nimble_port_reset_erase_namespace(void *context)
{
    (void)context;
    return _ble_nimble_port_erase_store_namespace();
}

static esp_err_t _ble_nimble_port_reset_audit_empty(void *context)
{
    ble_nimble_port_store_reset_context_t *reset = context;

    if (reset == NULL)
    {
        return ESP_ERR_INVALID_ARG;
    }
    for (size_t i = 0U; i < reset->rpa_count; ++i)
    {
        esp_err_t result = _ble_nimble_port_exact_rpa_key_absent(
                               &reset->rpa[i].peer_rpa_addr);

        if (result == ESP_OK)
        {
            result = _ble_nimble_port_exact_rpa_key_absent(
                         &reset->rpa[i].peer_addr);
        }
        if (result != ESP_OK)
        {
            ESP_LOGW(TAG, "revoke exact RPA audit failed (%d)", result);
            return result;
        }
    }
    return _ble_nimble_port_audit_store_restore();
}

/**
 * @brief Collect unique peer identities from one residual store type.
 *
 * Used by the revoke sweep: PEER_SEC and CCCD records carry the peer identity
 * even when the OUR_SEC record (the bonded_peers() index) was already deleted
 * by an interrupted unpair. The reset snapshot tracks both addresses
 * of each RPA record separately for exact readback after deletion.
 */
typedef struct ble_nimble_port_residual_sweep
{
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    size_t count;
    size_t capacity;
    bool failed;
} ble_nimble_port_residual_sweep_t;

static int _ble_nimble_port_residual_add(
    ble_nimble_port_residual_sweep_t *sweep, const ble_addr_t *addr)
{
    if (sweep == NULL ||
            !_ble_nimble_port_peer_address_valid(addr))
    {
        if (sweep != NULL)
        {
            sweep->failed = true;
        }
        return 1;
    }
    for (size_t i = 0U; i < sweep->count; ++i)
    {
        if (ble_addr_cmp(&sweep->peers[i], addr) == 0)
        {
            return 0;
        }
    }
    if (sweep->count >= sweep->capacity)
    {
        sweep->failed = true;
        return 1;
    }
    sweep->peers[sweep->count] = *addr;
    sweep->count++;
    return 0;
}

static int _ble_nimble_port_residual_collect(
    int obj_type, union ble_store_value *value, void *cookie)
{
    ble_nimble_port_residual_sweep_t *sweep = cookie;

    if (sweep == NULL)
    {
        return 1;
    }
    if (value == NULL)
    {
        sweep->failed = true;
        return 1;
    }
    ble_addr_t addr = {0};

    switch (obj_type)
    {
    case BLE_STORE_OBJ_TYPE_OUR_SEC:
    case BLE_STORE_OBJ_TYPE_PEER_SEC:
        addr = value->sec.peer_addr;
        break;
    case BLE_STORE_OBJ_TYPE_CCCD:
        addr = value->cccd.peer_addr;
        break;
    default:
        sweep->failed = true;
        return 1;
    }
    return _ble_nimble_port_residual_add(sweep, &addr);
}

static esp_err_t _ble_nimble_port_collect_residuals(
    int obj_type, ble_addr_t *peers, size_t *count, size_t capacity)
{
    if (obj_type == BLE_STORE_OBJ_TYPE_PEER_ADDR)
    {
        return ESP_ERR_INVALID_ARG;
    }
    ble_nimble_port_residual_sweep_t sweep =
    {
        .count = *count,
        .capacity = capacity,
    };

    if (peers != NULL && *count > 0U)
    {
        memcpy(sweep.peers, peers, *count * sizeof(sweep.peers[0]));
    }
    const int rc = ble_store_iterate(obj_type,
                                     _ble_nimble_port_residual_collect,
                                     &sweep);

    if (rc != 0 || sweep.failed)
    {
        _ble_nimble_port_latch_storage_error(ESP_FAIL);
        ESP_LOGW(TAG, "residual store iteration failed (%d)", rc);
        return ESP_FAIL;
    }
    *count = sweep.count;
    if (peers != NULL)
    {
        memcpy(peers, sweep.peers, sweep.count * sizeof(sweep.peers[0]));
    }
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_collect_durable_rpa_residuals(
    ble_addr_t *peers, size_t *count, size_t capacity)
{
    if (count == NULL || *count > capacity ||
            (*count > 0U && peers == NULL))
    {
        return ESP_ERR_INVALID_ARG;
    }
    ble_nimble_port_residual_sweep_t sweep =
    {
        .count = *count,
        .capacity = capacity,
    };

    if (*count > 0U)
    {
        memcpy(sweep.peers, peers, *count * sizeof(sweep.peers[0]));
    }
    nvs_handle_t handle;
    esp_err_t result = nvs_open(
                           BLE_NIMBLE_PORT_STORE_NAMESPACE, NVS_READONLY,
                           &handle);

    if (result == ESP_ERR_NVS_NOT_FOUND)
    {
        return ESP_OK;
    }
    if (result != ESP_OK)
    {
        _ble_nimble_port_latch_storage_error(result);
        return result;
    }
    for (size_t entry = 1U; entry <= CONFIG_BT_NIMBLE_MAX_BONDS; ++entry)
    {
        char key[BLE_NIMBLE_PORT_STORE_KEY_BYTES];
        struct ble_store_value_rpa_rec rpa;
        bool present = false;
        bool valid_size = false;

        result = _ble_nimble_port_format_rpa_key(entry, key);
        if (result == ESP_OK)
        {
            result = _ble_nimble_port_read_durable_rpa_blob(
                         handle, true, key, &rpa, &present, &valid_size);
        }
        if (result != ESP_OK)
        {
            break;
        }
        if (!present)
        {
            continue;
        }
        if (!valid_size || !_ble_nimble_port_durable_rpa_valid(&rpa))
        {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        if (_ble_nimble_port_residual_add(&sweep, &rpa.peer_addr) != 0)
        {
            result = ESP_FAIL;
            break;
        }
    }
    nvs_close(handle);
    if (result != ESP_OK || sweep.failed)
    {
        _ble_nimble_port_latch_storage_error(
            result == ESP_OK ? ESP_FAIL : result);
        ESP_LOGW(TAG, "durable RPA residual collection failed (%d)", result);
        return result == ESP_OK ? ESP_FAIL : result;
    }
    *count = sweep.count;
    if (peers != NULL)
    {
        memcpy(peers, sweep.peers, sweep.count * sizeof(sweep.peers[0]));
    }
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_wait_for_adv_stopped(
    ble_adv_manager_pause_reason_t reason)
{
    esp_err_t result = ble_adv_manager_set_pause_reason(reason, true);

    for (unsigned int attempt = 0U;
            attempt < BLE_NIMBLE_PORT_REVOKE_WAIT_RETRIES; ++attempt)
    {
        const ble_adv_manager_state_t state = ble_adv_manager_get_state();

        if (state == BLE_ADV_MANAGER_STATE_STOPPED)
        {
            return ESP_OK;
        }
        /* A failed stop is retryable in the manager. Re-enter convergence
         * while paused so a transient queue or GAP failure cannot leave the
         * durable revoke half-applied. */
        const esp_err_t retry_result = ble_adv_manager_set_pause_reason(
                                           reason, true);

        if (retry_result != ESP_OK)
        {
            result = retry_result;
        }
        if (attempt + 1U < BLE_NIMBLE_PORT_REVOKE_WAIT_RETRIES)
        {
            vTaskDelay(pdMS_TO_TICKS(BLE_NIMBLE_PORT_REVOKE_WAIT_MS));
        }
    }
    return result == ESP_OK ? ESP_ERR_TIMEOUT : result;
}

static esp_err_t _ble_nimble_port_wait_for_adv_resumed(
    ble_adv_manager_pause_reason_t reason)
{
    esp_err_t result = ble_adv_manager_set_pause_reason(reason, false);

    /* Convergence is complete once the unpause was accepted: STOPPED is a
     * legal converged state when no lease is held or a connection exists,
     * so waiting for a visible FAST/SLOW would fail closed on every
     * startup without a lease. */
    for (unsigned int attempt = 0U;
            result != ESP_OK && attempt < BLE_NIMBLE_PORT_REVOKE_WAIT_RETRIES;
            ++attempt)
    {
        if (attempt + 1U < BLE_NIMBLE_PORT_REVOKE_WAIT_RETRIES)
        {
            vTaskDelay(pdMS_TO_TICKS(BLE_NIMBLE_PORT_REVOKE_WAIT_MS));
        }
        result = ble_adv_manager_set_pause_reason(reason, false);
    }
    return result;
}

/**
 * @brief Complete a journaled local revoke on the host core.
 *
 * Contract order: pause advertising, close the live session and terminate
 * the ACL, delete every bond/CCCD record (verified empty), clear the
 * journal marker, and only then restore advertising. The journal is the
 * durable revoke intent: it is cleared only after the store deletion
 * succeeded, so a crash before that point resumes the revoke at startup.
 * After the journal is cleared, a resume failure is an advertising
 * availability error, not an incomplete revoke, and must never recreate
 * the marker.
 */
static esp_err_t _ble_nimble_port_execute_revoke(void)
{
    esp_err_t result;

    _ble_nimble_port_storage_lock();
    result = _ble_nimble_port_execute_revoke_locked();
    _ble_nimble_port_storage_unlock();
    return result;
}

static esp_err_t _ble_nimble_port_execute_revoke_locked(void)
{
    const esp_err_t storage_error = _ble_nimble_port_storage_error_load();

    if (storage_error != ESP_OK)
    {
        return storage_error;
    }
    /* The storage lock is held: re-confirm the durable intent. If the
     * journal is already gone the revoke completed (idempotent resume) and
     * nothing must be deleted. */
    bool pending = false;
    const esp_err_t pending_result =
        ble_revoke_journal_pending(&pending);

    if (pending_result != ESP_OK)
    {
        return pending_result;
    }
    if (!pending)
    {
        (void)_ble_nimble_port_set_pairing_gate_hold(
            BLE_NIMBLE_PAIRING_GATE_HOLD_REVOKE, false);
        return ESP_OK;
    }
    const esp_err_t gate_hold_result =
        _ble_nimble_port_set_pairing_gate_hold(
            BLE_NIMBLE_PAIRING_GATE_HOLD_REVOKE, true);

    if (gate_hold_result != ESP_OK)
    {
        return gate_hold_result;
    }
    const esp_err_t pause_result = _ble_nimble_port_wait_for_adv_stopped(
                                       BLE_ADV_MANAGER_PAUSE_REASON_REVOKE_PORT);

    if (pause_result != ESP_OK)
    {
        return pause_result;
    }
    ble_gap_manager_snapshot_t snapshot;

    if (_ble_nimble_port_gap_snapshot(&snapshot) == ESP_OK &&
            snapshot.connected)
    {
        /* Close the link session and service state before the ACL is
         * terminated: a revoked peer must not keep a live session. */
        const ble_link_operation_identity_t identity =
        {
            .generation = snapshot.generation,
            .kind = BLE_LINK_OPERATION_TERMINATE,
            .conn_handle = snapshot.conn_handle,
        };

        (void)ble_link_session_handle_event(
            identity.generation, BLE_LINK_SESSION_EVENT_ACL_DISCONNECTED);
        _ble_nimble_port_link_abort(&identity);
        if (!_ble_nimble_port_retain_terminate(&identity))
        {
            return ESP_ERR_INVALID_STATE;
        }
        /* Do not erase the bond while its ACL is still alive. The retained
         * host-event terminate survives transient HCI failures and remains
         * pending until exact DISCONNECT/RESET; the journal keeps this revoke
         * durable while the service retries the command. */
        return ESP_ERR_NOT_FINISHED;
    }
    const esp_err_t clear_result = ble_link_service_clear_bound_location();
    if (clear_result != ESP_OK)
    {
        return clear_result;
    }
    const esp_err_t binding_result = ble_stream_binding_clear();
    if (binding_result != ESP_OK)
    {
        return binding_result;
    }
    const esp_err_t delete_result = _ble_nimble_port_delete_all_bonds();

    if (delete_result != ESP_OK)
    {
        /* The journal stays: the startup continuation retries the delete
         * while advertising remains paused (fail closed). */
        return delete_result;
    }
    /* Durable boundary: only now, with the store verified empty, is the
     * revoke intent cleared. */
    const esp_err_t journal_result = ble_revoke_journal_end();

    if (journal_result != ESP_OK)
    {
        /* Clearing the marker failed: the revoke is NOT complete and
         * advertising must stay paused so no peer can connect while the
         * intent is still journaled. */
        return journal_result;
    }
    const esp_err_t gate_release_result =
        _ble_nimble_port_set_pairing_gate_hold(
            BLE_NIMBLE_PAIRING_GATE_HOLD_REVOKE, false);

    if (gate_release_result != ESP_OK)
    {
        LOG_W("revoke pairing gate restore deferred result=%d",
              gate_release_result);
    }
    /* Advertising resumes only after the revoke fully completed; a failure
     * here is an availability error, not an incomplete revoke. */
    const esp_err_t resume_result = _ble_nimble_port_wait_for_adv_resumed(
                                        BLE_ADV_MANAGER_PAUSE_REASON_REVOKE_PORT);

    if (resume_result != ESP_OK)
    {
        LOG_W("revoke advertising resume failed result=%d", resume_result);
    }
    return ESP_OK;
}

/**
 * @brief Request a local binding revoke.
 *
 * The caller (device-link worker) must journal the intent first; this
 * function only enqueues bond/CCCD deletion on the host core. Returns after
 * the command is queued, not after the deletion completed.
 *
 * @return ESP_OK when queued, otherwise a state error.
 */
esp_err_t ble_nimble_port_revoke_binding(void)
{
    if (s_timer_command_queue == NULL || s_timer_owner_task == NULL ||
            !s_port.started || s_port.quiescing || !ble_hs_synced())
    {
        return ESP_ERR_INVALID_STATE;
    }
    /* The journal check, the in-flight dedup, and the enqueue form one
     * transaction under the storage lock: if the owner already completed
     * the revoke (journal gone) or is still executing it, nothing is
     * enqueued. A duplicate command could otherwise terminate a NEW
     * connection and delete ITS bond. */
    esp_err_t result = ESP_OK;

    _ble_nimble_port_storage_lock();
    bool pending = false;
    const esp_err_t pending_result =
        ble_revoke_journal_pending(&pending);

    if (pending_result != ESP_OK)
    {
        result = pending_result;
    }
    else if (!pending)
    {
        atomic_store_explicit(&s_revoke_command_error, ESP_OK, memory_order_release);
    }
    else if (atomic_exchange_explicit(&s_revoke_command_pending, true,
                                      memory_order_acq_rel))
    {
        /* A revoke is already queued or executing: the journal will be
         * cleared by it; a duplicate would re-run the full deletion. */
        result = ESP_OK;
    }
    else
    {
        ble_stream_abort(0);
        result = atomic_exchange_explicit(&s_revoke_command_error, ESP_OK,
                                          memory_order_acq_rel);
        if (result == ESP_OK &&
                !_ble_nimble_port_timer_enqueue_control(BLE_NIMBLE_PORT_CONTROL_REVOKE, 0U))
        {
            result = ESP_ERR_NO_MEM;
        }
        if (result != ESP_OK)
        {
            atomic_store_explicit(&s_revoke_command_pending, false,
                                  memory_order_release);
        }
    }
    _ble_nimble_port_storage_unlock();
    return result;
}

esp_err_t ble_nimble_port_request_disconnect(void)
{
    if (s_timer_command_queue == NULL || s_timer_owner_task == NULL ||
            !s_port.started || s_port.quiescing || !ble_hs_synced())
    {
        return ESP_ERR_INVALID_STATE;
    }
    ble_gap_manager_snapshot_t snapshot;

    if (_ble_nimble_port_gap_snapshot(&snapshot) != ESP_OK ||
            !snapshot.connected || snapshot.generation == 0U)
    {
        return ESP_ERR_INVALID_STATE;
    }
    const ble_link_operation_identity_t identity =
    {
        .generation = snapshot.generation,
        .kind = BLE_LINK_OPERATION_TERMINATE,
        .conn_handle = snapshot.conn_handle,
    };

    ble_stream_abort(identity.generation);
    return _ble_nimble_port_retain_terminate(&identity) ?
           ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t ble_nimble_port_wait_for_host_sync(uint32_t timeout_ms)
{
    const TickType_t started = xTaskGetTickCount();
    const TickType_t timeout = pdMS_TO_TICKS(timeout_ms);

    for (;;)
    {
        if (!s_port.started || s_port.quiescing)
        {
            return ESP_ERR_INVALID_STATE;
        }
        if (atomic_load_explicit(&s_adv_host_ready,
                                 memory_order_acquire) &&
                ble_hs_synced())
        {
            return ESP_OK;
        }
        if (xTaskGetTickCount() - started >= timeout)
        {
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(pdMS_TO_TICKS(10U));
    }
}

esp_err_t ble_nimble_port_begin_cleanup_drain(void)
{
    if (s_cleanup_drain_ack == NULL || s_cleanup_drain_lock == NULL ||
            !s_port.started || s_port.quiescing || !ble_hs_synced())
    {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_smp_io_initialized)
    {
        ble_nimble_smp_io_close(&s_smp_io);
        _ble_nimble_port_wake_timer_owner(NULL);
    }
    atomic_store_explicit(&s_cleanup_draining, true, memory_order_release);
    ble_stream_abort(0);
    const esp_err_t stop_result = _ble_nimble_port_wait_for_adv_stopped(
                                      BLE_ADV_MANAGER_PAUSE_REASON_SERVICE_SHUTDOWN);

    if (stop_result != ESP_OK)
    {
        return stop_result;
    }
    (void)xSemaphoreTake(s_cleanup_drain_lock, portMAX_DELAY);
    atomic_store_explicit(&s_cleanup_draining, true, memory_order_release);
    while (xSemaphoreTake(s_cleanup_drain_ack, 0U) == pdTRUE)
    {
        /* Drain a stale acknowledgement from a timed-out caller. */
    }
    uint32_t requested = atomic_load_explicit(
                             &s_cleanup_drain_requested_seq,
                             memory_order_acquire);
    const uint32_t applied = atomic_load_explicit(
                                 &s_cleanup_drain_applied_seq,
                                 memory_order_acquire);
    esp_err_t result = ESP_OK;

    if (requested != applied)
    {
        while (xSemaphoreTake(
                    s_cleanup_drain_ack,
                    pdMS_TO_TICKS(BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS)) == pdTRUE)
        {
            if (atomic_load_explicit(&s_cleanup_drain_applied_seq,
                                     memory_order_acquire) == requested)
            {
                break;
            }
        }
        if (atomic_load_explicit(&s_cleanup_drain_applied_seq,
                                 memory_order_acquire) != requested)
        {
            result = ESP_ERR_TIMEOUT;
        }
    }
    if (result == ESP_OK)
    {
        if (requested == UINT32_MAX)
        {
            result = ESP_ERR_INVALID_STATE;
        }
        else
        {
            requested++;
            atomic_store_explicit(&s_cleanup_drain_requested_seq, requested,
                                  memory_order_release);
            if (atomic_exchange_explicit(&s_cleanup_drain_event_queued, true,
                                         memory_order_acq_rel))
            {
                result = ESP_ERR_INVALID_STATE;
            }
            else
            {
                ble_npl_eventq_put(nimble_port_get_dflt_eventq(),
                                   &s_host.cleanup_drain_event);
                while (xSemaphoreTake(
                            s_cleanup_drain_ack,
                            pdMS_TO_TICKS(BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS)) ==
                        pdTRUE)
                {
                    if (atomic_load_explicit(&s_cleanup_drain_applied_seq,
                                             memory_order_acquire) == requested)
                    {
                        break;
                    }
                }
                if (atomic_load_explicit(&s_cleanup_drain_applied_seq,
                                         memory_order_acquire) != requested)
                {
                    result = ESP_ERR_TIMEOUT;
                }
            }
        }
    }
    (void)xSemaphoreGive(s_cleanup_drain_lock);
    if (result != ESP_OK)
    {
        return result;
    }

    /* The barrier closed new admission. Retain the currently accepted ACL,
     * if any, so the fixed-point drain cannot declare completion before its
     * exact terminal callback. */
    ble_gap_manager_snapshot_t snapshot;

    if (_ble_nimble_port_gap_snapshot(&snapshot) == ESP_OK &&
            snapshot.connected)
    {
        const ble_link_operation_identity_t identity =
        {
            .generation = snapshot.generation,
            .kind = BLE_LINK_OPERATION_TERMINATE,
            .conn_handle = snapshot.conn_handle,
        };

        if (!_ble_nimble_port_retain_terminate(&identity))
        {
            return ESP_ERR_INVALID_STATE;
        }
    }
    return ESP_OK;
}

esp_err_t ble_nimble_port_storage_error(void)
{
    return _ble_nimble_port_storage_error_load();
}

bool ble_nimble_port_cleanup_pending(void)
{
    bool pending = false;
    if (s_link_state_lock != NULL &&
            xSemaphoreTakeRecursive(s_link_state_lock,
                                    portMAX_DELAY) == pdTRUE)
    {
        pending = ble_link_cleanup_pending(&s_cleanup_obligations) ||
                  s_cleanup_obligations.terminal_fence_active ||
                  s_terminate_obligation.pending ||
                  s_rejected_terminate_obligation.pending ||
                  s_rejected_terminate_exhausted;
        xSemaphoreGiveRecursive(s_link_state_lock);
    }
    return pending || (s_smp_io_initialized &&
                       ble_nimble_smp_io_pending(&s_smp_io));
}

esp_err_t ble_nimble_port_set_pairing_window(bool open)
{
    const esp_err_t stop_result = _ble_nimble_port_wait_for_adv_stopped(
                                      BLE_ADV_MANAGER_PAUSE_REASON_WINDOW_TRANSITION);

    if (stop_result != ESP_OK)
    {
        return stop_result;
    }
    return _ble_nimble_port_set_pairing_gate(open);
}

static esp_err_t _ble_nimble_port_reset_peer_store(void)
{
    if (!s_port.started || s_port.quiescing || !ble_hs_synced())
    {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t storage_error = _ble_nimble_port_storage_error_load();

    if (storage_error != ESP_OK)
    {
        return storage_error;
    }
    /* Factory-reset-gated startup journals the revoke before host start.
     * on_sync performs and verifies the bond/CCCD sweep before signaling
     * start completion; the marker may disappear only after that sweep. */
    bool pending = false;
    const esp_err_t result =
        ble_revoke_journal_pending(&pending);

    if (result != ESP_OK)
    {
        return result;
    }
    return pending ? ESP_ERR_INVALID_STATE : ESP_OK;
}

/**
 * @brief Resume an interrupted local revoke before advertising.
 *
 * Runs at host sync when the revoke-intent journal is still present: the
 * location and peer store are cleared before the journal is retired. Idempotent; a failure keeps the journal so the
 * next boot retries (fail closed, no advertising).
 */
static esp_err_t _ble_nimble_port_resume_revoke_locked(void)
{
    bool pending = false;
    const esp_err_t pending_result =
        ble_revoke_journal_pending(&pending);

    if (pending_result != ESP_OK)
    {
        return pending_result;
    }
    if (!pending)
    {
        return ESP_OK;
    }
    return _ble_nimble_port_execute_revoke_locked();
}

static esp_err_t _ble_nimble_port_reconcile_sync_storage(void)
{
    esp_err_t result;
    bool revoke_pending = false;

    _ble_nimble_port_storage_lock();
    result = ble_revoke_journal_pending(&revoke_pending);
    if (result == ESP_OK && revoke_pending)
    {
        /* A journaled revoke intentionally destroys the complete peer store.
         * It does not depend on a successful RAM restore: the namespace erase
         * is verified before the marker is cleared. */
        result = _ble_nimble_port_resume_revoke_locked();
    }
    else if (result == ESP_OK)
    {
        result = _ble_nimble_port_audit_store_restore();
        if (result == ESP_OK)
        {
            result = _ble_nimble_port_reconcile_storage_locked();
        }
    }
    _ble_nimble_port_storage_unlock();
    return result;
}

static int _ble_nimble_port_store_status(
    struct ble_store_status_event *event, void *arg)
{
    (void)arg;
    if (event == NULL || (event->event_code != BLE_STORE_EVENT_FULL &&
                          event->event_code != BLE_STORE_EVENT_OVERFLOW))
    {
        return -1;
    }
    const int object_type = event->event_code == BLE_STORE_EVENT_OVERFLOW ?
                            event->overflow.obj_type : event->full.obj_type;

    if (!_ble_nimble_port_store_object_is_bond(object_type))
    {
        return -1;
    }
    if (event->event_code == BLE_STORE_EVENT_FULL)
    {
        /* FULL is only a capacity warning before the proposed key has been
         * validated. Never mutate the existing authorization or bond here. */
        return _ble_nimble_port_pairing_window_open() ? 0 : -1;
    }
    if (event->event_code != BLE_STORE_EVENT_OVERFLOW ||
            !_ble_nimble_port_pairing_window_open())
    {
        return -1;
    }
    {
        ble_addr_t residual[CONFIG_BT_NIMBLE_MAX_BONDS];
        size_t residual_count = 0U;

        if (_ble_nimble_port_collect_residuals(
                    BLE_STORE_OBJ_TYPE_PEER_SEC, residual, &residual_count,
                    CONFIG_BT_NIMBLE_MAX_BONDS) != ESP_OK)
        {
            return -1;
        }
        for (size_t i = 0U; i < residual_count; ++i)
        {
            if (_ble_nimble_port_unpair_peer(&residual[i]) != 0)
            {
                return -1;
            }
        }
        return residual_count > 0U ? 0 : -1;
    }
}

static bool _ble_nimble_port_store_object_is_bond(int object_type)
{
    switch (object_type)
    {
    case BLE_STORE_OBJ_TYPE_OUR_SEC:
    case BLE_STORE_OBJ_TYPE_PEER_SEC:
    case BLE_STORE_OBJ_TYPE_PEER_ADDR:
        return true;
    default:
        return false;
    }
}

void ble_nimble_port_numeric_comparison_cancel(void)
{
    if (s_smp_io_initialized)
    {
        ble_nimble_smp_io_cancel(&s_smp_io);
    }
}

esp_err_t ble_nimble_port_numeric_comparison_reply(
    uint64_t token, bool accept)
{
    if (token == 0U)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_smp_io_initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    return ble_nimble_smp_io_reply(&s_smp_io, token, accept,
                                   BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS);
}

#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
/* Preserve the debug transfer build's event-driven samples without adding
 * a periodic wake. Every new generation is eligible for its first sample. */
static void _ble_nimble_port_link_diag_maybe_log(void)
{
    static uint32_t last_generation;
    static uint64_t last_us;
    const uint64_t now_us = esp_timer_get_time();
    if (s_metrics.generation != last_generation || now_us - last_us >= UINT64_C(10000000))
    {
        last_generation = s_metrics.generation;
        last_us = now_us;
        LOG_I("link diag gen=%" PRIu32 " elapsed_ms=%" PRIu64 " interval_us=%" PRId32
              " latency=%" PRId32 " timeout_ms=%" PRId32 " octets=%d/%d time_us=%d/%d phy=%d/%d",
              last_generation, (now_us - s_metrics.start_us) / 1000U, s_metrics.interval_us,
              s_metrics.latency, s_metrics.timeout_ms, s_metrics.dle_tx, s_metrics.dle_rx,
              s_metrics.dle_tx_us, s_metrics.dle_rx_us, s_metrics.phy_tx, s_metrics.phy_rx);
    }
}
#endif

static void _ble_nimble_port_finish_metrics(uint32_t generation, const char *event, int reason)
{
    if (!generation || s_metrics.generation != generation)
    {
        return;
    }
#if DBG_LVL >= DBG_INFO
    const ble_link_session_status_t link = ble_link_session_get_status(generation);
    const uint64_t duration_ms = (esp_timer_get_time() - s_metrics.start_us) / 1000U;
    LOG_I("link summary gen=%" PRIu32 " end=%s reason=%d duration_ms=%" PRIu64
          " first_att_ms=%" PRId32 " auth_ms=%" PRId32 " mtu_ms=%" PRId32 " control_ms=%" PRId32
          " mtu=%u activity=0x%02x seen=0x%02x recoveries=%" PRIu32,
          generation, event, reason, duration_ms, s_metrics.first_att_ms, s_metrics.auth_ms, s_metrics.mtu_ms,
          s_metrics.control_ms, s_metrics.mtu, link.activity_flags, link.activity_seen, s_recovery.recoveries);
    LOG_I("link radio gen=%" PRIu32 " interval_us=%" PRId32 " latency=%" PRId32 " timeout_ms=%" PRId32
          " dle_rc=%d octets=%d/%d time_us=%d/%d phy=%d/%d",
          generation, s_metrics.interval_us, s_metrics.latency, s_metrics.timeout_ms, s_metrics.dle_result,
          s_metrics.dle_tx, s_metrics.dle_rx, s_metrics.dle_tx_us, s_metrics.dle_rx_us, s_metrics.phy_tx, s_metrics.phy_rx);
#endif
    s_metrics.generation = 0U;
}

static void _ble_nimble_port_log_params(const char *event, const ble_gap_manager_snapshot_t *link,
                                        int status, int lookup, const struct ble_gap_conn_desc *desc)
{
    if (lookup != 0)
    {
        LOG_W("%s gen=%" PRIu32 " handle=%u status=%d lookup=%d",
              event, link->generation, link->conn_handle, status, lookup);
        return;
    }
    LOG_I("%s gen=%" PRIu32 " handle=%u interval_us=%u latency=%u timeout_ms=%u status=%d",
          event, link->generation, link->conn_handle, desc->conn_itvl * 1250U,
          desc->conn_latency, desc->supervision_timeout * 10U, status);
    if (s_metrics.generation == link->generation)
    {
        s_metrics.interval_us = desc->conn_itvl * 1250U;
        s_metrics.latency = desc->conn_latency;
        s_metrics.timeout_ms = desc->supervision_timeout * 10U;
    }
}

static int _ble_nimble_port_gap_event(
    struct ble_gap_event *event, void *arg)
{
    (void)arg;
    ble_port_event_t port_event;

    memset(&port_event, 0, sizeof(port_event));
    switch (event->type)
    {
    case BLE_GAP_EVENT_CONNECT:
        port_event.type = BLE_PORT_EVENT_CONNECT;
        port_event.conn_handle = event->connect.conn_handle;
        port_event.status = event->connect.status;
        if (event->connect.status == 0)
        {
            /* Admission runs before any per-connection state is touched: a
             * rejected ACL must never reset the security reducer or the
             * connection identity of the active connection. */
            const uint64_t connected_us = esp_timer_get_time();
            const uint32_t prior_generation = s_timer_generation;
            const uint16_t prior_conn_handle = s_link_conn_handle;
            ble_gap_manager_event_t manager_event;

            memset(&manager_event, 0, sizeof(manager_event));
            manager_event.type = BLE_GAP_MANAGER_EVENT_CONNECT;
            manager_event.conn_handle = event->connect.conn_handle;
            manager_event.status = 0;
            const esp_err_t admit_result =
                _ble_nimble_port_gap_handle_event(&manager_event);

            port_event.accepted = admit_result == ESP_OK;
            if (!port_event.accepted)
            {
                _ble_nimble_port_dispatch(&port_event);
                ESP_LOGW(TAG, "connection admission rejected handle=%u "
                              "result=%d", event->connect.conn_handle,
                         admit_result);
                if (!_ble_nimble_port_retain_rejected_terminate(
                            event->connect.conn_handle))
                {
                    /* The callback is already on the host queue, so retain
                     * failure still gets one exact immediate attempt. Token
                     * exhaustion remains fail-closed through the pause and
                     * admission fence. */
                    const int terminate_result = ble_gap_terminate(
                                                     event->connect.conn_handle,
                                                     BLE_ERR_CONN_TERM_LOCAL);

                    if (terminate_result != 0 &&
                            terminate_result != BLE_HS_EALREADY &&
                            terminate_result != BLE_HS_ENOTCONN)
                    {
                        LOG_W("rejected connection terminate retain failed "
                              "result=%d", terminate_result);
                    }
                }
                return 0;
            }
            if (s_smp_io_initialized && prior_generation != 0U)
            {
                ble_nimble_smp_io_forget_connection(
                    &s_smp_io, prior_generation, prior_conn_handle);
                _ble_nimble_port_wake_timer_owner(NULL);
            }
            (void)_ble_nimble_port_capture_connection_identity(
                &port_event, BLE_LINK_OPERATION_CONNECT);
            struct ble_gap_conn_desc desc;

            ble_hs_cfg.sm_sc_only = 1;
            ble_link_sec_state_reset(&s_link_sec_state);
            atomic_store_explicit(&s_acl_pairing_attempted, false,
                                  memory_order_release);
            s_link_sec_conn = event->connect.conn_handle;
            /* The controller supplies peer_id_addr when a stored IRK
             * resolves the OTA address. Any unresolved or non-identity
             * address defers admission until normalized Identity Information
             * arrives. */
            bool identity_ready = false;
            bool conn_bonded = false;
            bool bond_verified = false;
            bool had_bond = false;
            bool found = false;
            uint32_t replay_actions = BLE_LINK_SEC_ACTION_NONE;

            const int lookup = ble_gap_conn_find(event->connect.conn_handle, &desc);
            if (lookup == 0)
            {
                found = true;
                /* Controller privacy reports the normalized identity in
                 * peer_id_addr during a restored bond; peer_ota_addr may
                 * remain the current RPA for the lifetime of the ACL. */
                identity_ready =
                    ble_nimble_peer_identity_valid(
                        desc.peer_id_addr.type, desc.peer_id_addr.val);
                conn_bonded = desc.sec_state.bonded;
                bond_verified = _ble_nimble_port_bond_store_verified(&desc);
                had_bond = conn_bonded ||
                           (identity_ready &&
                            _ble_nimble_port_peer_has_bond(&desc));
            }
            LOG_I("connect security handle=%u found=%u ota_rpa=%u id_rpa=%u "
                  "identity=%u bonded=%u verified=%u had_bond=%u window=%u",
                  event->connect.conn_handle, found,
                  found && BLE_ADDR_IS_RPA(&desc.peer_ota_addr),
                  found && BLE_ADDR_IS_RPA(&desc.peer_id_addr),
                  identity_ready, conn_bonded, bond_verified, had_bond,
                  _ble_nimble_port_pairing_window_open());
            (void)ble_link_sec_state_on_connect(
                &s_link_sec_state,
                _ble_nimble_port_pairing_window_open(),
                identity_ready,
                had_bond,
                conn_bonded, bond_verified);
            if (found && desc.sec_state.encrypted)
            {
                /* ENC_CHANGE can precede this delayed CONNECT callback.
                 * Replay the descriptor's current encryption facts so the
                 * reducer cannot miss a restored-bond admission. */
                replay_actions = ble_link_sec_state_reconcile_snapshot(
                                     &s_link_sec_state, identity_ready, true,
                                     desc.sec_state.bonded, bond_verified,
                                     false, false);
            }
            /* Establish the accepted ACL generation before replaying security
             * facts from the descriptor. Applying them first makes the session
             * reducer correctly reject them as pre-CONNECT stale events. */
            _ble_nimble_port_dispatch(&port_event);
            ble_gap_manager_snapshot_t snapshot;

            if (_ble_nimble_port_gap_snapshot(&snapshot) == ESP_OK)
            {
                ble_link_metrics_start(&s_metrics, snapshot.generation, event->connect.conn_handle, connected_us);
                _ble_nimble_port_log_params("link", &snapshot, 0, lookup, &desc);
                /* Install the exact candidate before replay publishes verified
                 * bond actions. ENC_CHANGE can precede a delayed CONNECT, and
                 * the publication must be able to mark this ACL provisional. */
                _ble_nimble_port_track_provisional_candidate(
                    snapshot.generation, event->connect.conn_handle,
                    had_bond,
                    atomic_load_explicit(&s_acl_pairing_attempted,
                                         memory_order_acquire),
                    identity_ready,
                    found ? &desc.peer_id_addr : NULL);
            }
            _ble_nimble_port_apply_sec_actions(
                replay_actions, event->connect.conn_handle);
            return 0;
        }
        break;
    case BLE_GAP_EVENT_TERM_FAILURE:
        _ble_nimble_port_termination_failed(event->term_failure.conn_handle, event->term_failure.status);
        return 0;
    case BLE_GAP_EVENT_DISCONNECT:
    {
        /* A rejected ACL never received a connection generation. Its raw
         * terminal callback is therefore retired by the independent
         * boot-token state before normal accepted-ACL capture runs. */
        _ble_nimble_port_retire_rejected_terminate(
            event->disconnect.conn.conn_handle);
        port_event.type = BLE_PORT_EVENT_DISCONNECT;
        port_event.conn_handle = event->disconnect.conn.conn_handle;
        port_event.reason = event->disconnect.reason;
        const bool disconnect_current =
            _ble_nimble_port_capture_connection_identity(
                &port_event, BLE_LINK_OPERATION_DISCONNECT);

        if (disconnect_current && s_link_state_lock &&
                xSemaphoreTakeRecursive(s_link_state_lock, portMAX_DELAY) == pdTRUE)
        {
            const bool timeout = port_event.reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO) ||
                                 port_event.reason == BLE_HS_HCI_ERR(BLE_ERR_LMP_LL_RSP_TMO);
            const bool local = port_event.reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_TERM_LOCAL);
            const uint64_t now = esp_timer_get_time();
            port_event.fast_reconnect = ble_link_recovery_disconnected(&s_recovery,
                port_event.identity.generation, port_event.conn_handle,
                _ble_nimble_port_allows_recovery(ble_link_session_get_state_flags()),
                timeout, local, now);
            if (port_event.fast_reconnect)
            {
                ble_link_recovery_fast_started(&s_recovery, now);
            }
            xSemaphoreGiveRecursive(s_link_state_lock);
            _ble_nimble_port_wake_timer_owner(NULL);
        }
        LOG_I("disconnect handle=%u reason=%d current=%u fast=%u",
              event->disconnect.conn.conn_handle, event->disconnect.reason,
              disconnect_current, port_event.fast_reconnect);
        if (disconnect_current)
        {
            _ble_nimble_port_finish_metrics(port_event.identity.generation, "disconnect", port_event.reason);
            ble_stream_abort(port_event.identity.generation);
        }
        if (disconnect_current && s_smp_io_initialized)
        {
            ble_nimble_smp_io_forget_connection(
                &s_smp_io, port_event.identity.generation,
                port_event.conn_handle);
            _ble_nimble_port_wake_timer_owner(NULL);
        }
        if (disconnect_current &&
                s_link_sec_conn == event->disconnect.conn.conn_handle)
        {
            /* Provisional cleanup is queued by the DISCONNECT consumer after
             * it has closed the application session. This callback only
             * retires the security reducer for the accepted ACL. */
            ble_hs_cfg.sm_sc_only = 1;
            ble_link_sec_state_on_disconnect(&s_link_sec_state);
            s_link_sec_conn = 0U;
        }
        break;
    }
    case BLE_GAP_EVENT_DATA_LEN_CHG:
        if (s_metrics.generation && s_metrics.handle == event->data_len_chg.conn_handle)
        {
            s_metrics.dle_tx = event->data_len_chg.max_tx_octets;
            s_metrics.dle_rx = event->data_len_chg.max_rx_octets;
            s_metrics.dle_tx_us = event->data_len_chg.max_tx_time;
            s_metrics.dle_rx_us = event->data_len_chg.max_rx_time;
            LOG_I("DLE actual gen=%" PRIu32 " octets=%d/%d time_us=%d/%d", s_metrics.generation,
                  s_metrics.dle_tx, s_metrics.dle_rx, s_metrics.dle_tx_us, s_metrics.dle_rx_us);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
            _ble_nimble_port_link_diag_maybe_log();
#endif
        }
        return 0;
    case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
        if (s_metrics.generation && s_metrics.handle == event->phy_updated.conn_handle)
        {
            if (!event->phy_updated.status)
            {
                s_metrics.phy_tx = event->phy_updated.tx_phy;
                s_metrics.phy_rx = event->phy_updated.rx_phy;
            }
            LOG_I("PHY update gen=%" PRIu32 " status=%d tx=%d rx=%d", s_metrics.generation,
                  event->phy_updated.status, s_metrics.phy_tx, s_metrics.phy_rx);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
            _ble_nimble_port_link_diag_maybe_log();
#endif
        }
        return 0;
    case BLE_GAP_EVENT_CONN_UPDATE:
    {
        ble_gap_manager_snapshot_t snapshot;
        if (_ble_nimble_port_gap_snapshot(&snapshot) != ESP_OK || !snapshot.connected ||
                snapshot.conn_handle != event->conn_update.conn_handle)
        {
            return 0;
        }
        struct ble_gap_conn_desc desc;
        const int lookup = ble_gap_conn_find(snapshot.conn_handle, &desc);
        _ble_nimble_port_log_params("update", &snapshot, event->conn_update.status, lookup, &desc);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
        _ble_nimble_port_link_diag_maybe_log();
#endif
        return 0;
    }
    case BLE_GAP_EVENT_MTU:
        if (event->mtu.channel_id != BLE_L2CAP_CID_ATT)
        {
            return 0;
        }
        port_event.type = BLE_PORT_EVENT_MTU;
        port_event.conn_handle = event->mtu.conn_handle;
        port_event.mtu = event->mtu.value;
        (void)_ble_nimble_port_capture_connection_identity(
            &port_event, BLE_LINK_OPERATION_MTU);
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        port_event.type = BLE_PORT_EVENT_ENC_CHANGE;
        port_event.conn_handle = event->enc_change.conn_handle;
        if (!_ble_nimble_port_capture_connection_identity(
                    &port_event, BLE_LINK_OPERATION_ENCRYPT_CHANGE))
        {
            return 0;
        }
        if (event->enc_change.status != 0 && s_smp_io_initialized)
        {
            ble_nimble_smp_io_forget_connection(
                &s_smp_io, port_event.identity.generation,
                port_event.conn_handle);
            _ble_nimble_port_wake_timer_owner(NULL);
        }
        {
            struct ble_gap_conn_desc description;
            const bool found = event->enc_change.status == 0 &&
                               ble_gap_conn_find(
                                   event->enc_change.conn_handle,
                                   &description) == 0;
            const bool bond_verified = found &&
                                       _ble_nimble_port_bond_store_verified(
                                           &description);

            port_event.encrypted = found && description.sec_state.encrypted;
            if (!port_event.encrypted)
            {
                ble_stream_abort(port_event.identity.generation);
            }
            /* SC-only enforces SC and a 16-byte key during SMP, but NimBLE
             * also upgrades every secured ATT attribute to authenticated
             * Level 4. With one connection, clear it only for an encrypted,
             * verified SC bond; reconnect and teardown restore it. */
            ble_hs_cfg.sm_sc_only =
                port_event.encrypted && bond_verified ? 0 : 1;
        }
        if (s_link_sec_conn != event->enc_change.conn_handle)
        {
            break;
        }
        /* Feed the admission reducer with the current bond facts and
         * apply its actions. The identity may not be resolved yet; the
         * reducer holds the decision until it is. */
        {
            struct ble_gap_conn_desc desc;

            if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0)
            {
                const bool identity_ready =
                    ble_nimble_peer_identity_valid(
                        desc.peer_id_addr.type, desc.peer_id_addr.val);
                const bool bond_verified =
                    _ble_nimble_port_bond_store_verified(&desc);

                if (identity_ready)
                {
                    (void)ble_link_gatt_update_identity(
                        s_timer_generation, event->enc_change.conn_handle,
                        desc.peer_id_addr.type, desc.peer_id_addr.val);
                    _ble_nimble_port_update_provisional_identity(
                        s_timer_generation, event->enc_change.conn_handle,
                        &desc.peer_id_addr);
                }
                const bool refresh_had_bond = !atomic_load_explicit(
                                                  &s_acl_pairing_attempted,
                                                  memory_order_acquire);
                const uint32_t actions =
                    ble_link_sec_state_reconcile_snapshot(
                        &s_link_sec_state, identity_ready,
                        desc.sec_state.encrypted, desc.sec_state.bonded,
                        bond_verified, refresh_had_bond,
                        identity_ready &&
                        _ble_nimble_port_peer_has_bond(&desc));

                _ble_nimble_port_apply_sec_actions(
                    actions, event->enc_change.conn_handle);
                LOG_I("encryption security handle=%u status=%d encrypted=%u "
                      "identity=%u bonded=%u verified=%u actions=0x%lx",
                      event->enc_change.conn_handle, event->enc_change.status,
                      desc.sec_state.encrypted, identity_ready,
                      desc.sec_state.bonded, bond_verified,
                      (unsigned long)actions);
            }
        }
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        port_event.type = BLE_PORT_EVENT_SUBSCRIBE;
        port_event.conn_handle = event->subscribe.conn_handle;
        port_event.attr_handle = event->subscribe.attr_handle;
        port_event.subscribed = event->subscribe.cur_notify ||
                                event->subscribe.cur_indicate;
        port_event.notify = event->subscribe.cur_notify;
        port_event.indicate = event->subscribe.cur_indicate;
        if (_ble_nimble_port_capture_connection_identity(
                    &port_event, BLE_LINK_OPERATION_SUBSCRIBE))
        {
            if (event->subscribe.reason == BLE_GAP_SUBSCRIBE_REASON_WRITE)
            {
                ble_link_metrics_att(&s_metrics, port_event.conn_handle, esp_timer_get_time());
            }
            ble_stream_subscription(port_event.conn_handle, port_event.attr_handle,
                                    port_event.identity.generation, port_event.notify);
        }
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        port_event.type = BLE_PORT_EVENT_ADV_COMPLETE;
        port_event.status = event->adv_complete.reason;
        port_event.host_reset_pending = !ble_hs_synced();
        if (port_event.host_reset_pending)
        {
            /* ble_hs_reset() emits ADV_COMPLETE before reset_cb. Fence the
             * independent ADV task now, before it can execute a command queued
             * by the retiring host generation. */
            atomic_store_explicit(&s_adv_host_ready, false,
                                  memory_order_release);
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_TX:
        port_event.type = BLE_PORT_EVENT_NOTIFY_TX;
        port_event.conn_handle = event->notify_tx.conn_handle;
        port_event.attr_handle = event->notify_tx.attr_handle;
        port_event.status = event->notify_tx.status;
        port_event.indication = event->notify_tx.indication != 0;
        if (_ble_nimble_port_tx_tracker_translate(
                    event->notify_tx.conn_handle, event->notify_tx.attr_handle,
                    port_event.indication, event->notify_tx.status != 0,
                    &port_event.identity) && port_event.indication &&
                event->notify_tx.status != 0)
        {
            ble_link_service_wake_owner();
        }
        if (event->notify_tx.status == 0)
        {
            port_event.tx_result = BLE_PORT_TX_SENT;
        }
        else if (event->notify_tx.status == BLE_HS_EDONE)
        {
            port_event.tx_result = BLE_PORT_TX_CONFIRMED;
        }
        else if (event->notify_tx.status == BLE_HS_ETIMEOUT)
        {
            port_event.tx_result = BLE_PORT_TX_TIMEOUT;
        }
        else
        {
            port_event.tx_result = BLE_PORT_TX_ERROR;
        }
        break;
    default:
        return 0;
    }
    _ble_nimble_port_dispatch(&port_event);
    return 0;
}

/* Direct identity and passkey events can reach both callbacks in IDF 6.1.1.
 * Deferred passkey events and repeat-pairing decisions use the connection
 * callback alone. Handle each event here once. */
static int _ble_nimble_port_gap_connection_event(
    struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event == NULL)
    {
        return 0;
    }
    switch (event->type)
    {
    case BLE_GAP_EVENT_IDENTITY_RESOLVED:
        /* The peer RPA resolved to a stored identity: the identity
         * address is now known and the admission decision can run. */
        if (s_link_sec_conn != event->identity_resolved.conn_handle)
        {
            return 0;
        }
        {
            struct ble_gap_conn_desc desc;

            if (ble_gap_conn_find(event->identity_resolved.conn_handle,
                                  &desc) != 0)
            {
                return 0;
            }
            if (!ble_nimble_peer_identity_valid(
                        desc.peer_id_addr.type, desc.peer_id_addr.val))
            {
                LOG_W("identity resolution produced non-identity address");
                return 0;
            }
            (void)ble_link_gatt_update_identity(
                s_timer_generation, event->identity_resolved.conn_handle,
                desc.peer_id_addr.type, desc.peer_id_addr.val);
            _ble_nimble_port_update_provisional_identity(
                s_timer_generation, event->identity_resolved.conn_handle,
                &desc.peer_id_addr);
            const bool bond_verified =
                _ble_nimble_port_bond_store_verified(&desc);

            if (desc.sec_state.encrypted && bond_verified)
            {
                ble_hs_cfg.sm_sc_only = 0;
            }
            const bool refresh_had_bond = !atomic_load_explicit(
                                              &s_acl_pairing_attempted,
                                              memory_order_acquire);
            const uint32_t actions = ble_link_sec_state_on_identity(
                                         &s_link_sec_state,
                                         desc.sec_state.bonded,
                                         bond_verified,
                                         refresh_had_bond,
                                         _ble_nimble_port_peer_has_bond(&desc));

            _ble_nimble_port_apply_sec_actions(
                actions, event->identity_resolved.conn_handle);
            LOG_I("identity resolved security handle=%u encrypted=%u bonded=%u "
                  "verified=%u actions=0x%lx",
                  event->identity_resolved.conn_handle,
                  desc.sec_state.encrypted, desc.sec_state.bonded,
                  bond_verified, (unsigned long)actions);
        }
        return 0;
    case BLE_GAP_EVENT_REPEAT_PAIRING:
    {
        ble_gap_manager_snapshot_t snapshot;

        if (_ble_nimble_port_gap_snapshot(&snapshot) != ESP_OK ||
                !snapshot.connected ||
                snapshot.conn_handle != event->repeat_pairing.conn_handle)
        {
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        atomic_store_explicit(&s_acl_pairing_attempted, true,
                              memory_order_release);
        if (ble_nimble_smp_repeat_decide(
                    event->repeat_pairing.new_sc,
                    event->repeat_pairing.new_bonding,
                    event->repeat_pairing.new_authenticated,
                    event->repeat_pairing.new_key_size,
                    _ble_nimble_port_pairing_window_open(),
                    _ble_nimble_port_durable_bond_present()) !=
                BLE_NIMBLE_SMP_REPEAT_RETRY)
        {
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        {
            struct ble_gap_conn_desc desc;

            if (ble_gap_conn_find(event->repeat_pairing.conn_handle,
                                  &desc) != 0 ||
                    _ble_nimble_port_unpair_peer(&desc.peer_id_addr) != 0)
            {
                return BLE_GAP_REPEAT_PAIRING_IGNORE;
            }
            _ble_nimble_port_mark_provisional_pairing(
                event->repeat_pairing.conn_handle, true);
            ble_link_sec_state_on_prior_bond_removed(&s_link_sec_state);
            /* The durable store no longer contains the old peer. Clear the
             * global BOUND fact before retrying SMP so the open window is not
             * mistaken for an already completed pairing. */
            (void)ble_link_session_set_authorization(false, 0U);
            ble_link_service_wake_owner();
            ble_hs_cfg.sm_sc_only = 1;
            return BLE_GAP_REPEAT_PAIRING_RETRY;
        }
    }
    case BLE_GAP_EVENT_PASSKEY_ACTION:
    {
        ble_gap_manager_snapshot_t snapshot;
        const esp_err_t snapshot_result =
            _ble_nimble_port_gap_snapshot(&snapshot);

        LOG_I("passkey action received handle=%u action=%u",
              event->passkey.conn_handle, event->passkey.params.action);

        if (snapshot_result != ESP_OK ||
                !snapshot.connected ||
                snapshot.conn_handle != event->passkey.conn_handle)
        {
            LOG_W("passkey action dropped handle=%u snapshot_result=%d "
                  "connected=%u current_handle=%u",
                  event->passkey.conn_handle, snapshot_result,
                  snapshot_result == ESP_OK && snapshot.connected,
                  snapshot_result == ESP_OK ? snapshot.conn_handle
                  : BLE_NIMBLE_SMP_CONN_HANDLE_NONE);
#ifndef UNIT_TEST_HOST
            (void)ble_gap_terminate(event->passkey.conn_handle,
                                    BLE_ERR_CONN_TERM_LOCAL);
#endif
            return 0;
        }
        atomic_store_explicit(&s_acl_pairing_attempted, true,
                              memory_order_release);
        if (ble_nimble_smp_passkey_decide(event->passkey.params.action) ==
                BLE_NIMBLE_SMP_PASSKEY_ACCEPT_NUMCMP)
        {
            uint64_t token = 0U;
            _ble_nimble_port_mark_provisional_pairing(
                event->passkey.conn_handle, false);
            esp_err_t offer_result =
                ble_link_service_allocate_confirmation_token(&token);
            if (offer_result == ESP_OK)
            {
                offer_result = ble_nimble_smp_io_offer(
                                   &s_smp_io, snapshot.generation,
                                   event->passkey.conn_handle, token,
                                   event->passkey.params.numcmp);
            }
            if (offer_result != ESP_OK)
            {
#ifndef UNIT_TEST_HOST
                (void)ble_gap_terminate(event->passkey.conn_handle,
                                        BLE_ERR_CONN_TERM_LOCAL);
#endif
            }
            LOG_I("numeric comparison offer handle=%u result=%d",
                  event->passkey.conn_handle, offer_result);
            return 0;
        }
        if (s_smp_io_initialized)
        {
            ble_nimble_smp_io_forget_connection(
                &s_smp_io, snapshot.generation,
                event->passkey.conn_handle);
            _ble_nimble_port_wake_timer_owner(NULL);
        }
#ifndef UNIT_TEST_HOST
        (void)ble_gap_terminate(event->passkey.conn_handle,
                                BLE_ERR_CONN_TERM_LOCAL);
#endif
        return 0;
    }
    default:
        return 0;
    }
}

static void _ble_nimble_port_on_sync(void)
{
    if (ble_hs_synced())
    {
        ble_port_event_t event;

        ble_nimble_pairing_gate_request(&s_pairing_gate_state, false);
        ble_hs_cfg.sm_sec_lvl = 1;
        LOG_I("host synchronized");
        /* Privacy startup may retain the guard across a host reset. Reinstall
         * it only if the original store writer is present again. */
        const esp_err_t guard_result =
            _ble_nimble_port_reconcile_store_write_guard();

        if (guard_result != ESP_OK)
        {
            _ble_nimble_port_latch_storage_error(guard_result);
            LOG_E("store write guard unavailable result=%d", guard_result);
        }
        /* IDF v6.1 logs and discards config-store restore failures. Under
         * one storage transaction, either resume a journaled full-store erase
         * or audit the durable counts before destructive reconciliation. */
        if (_ble_nimble_port_storage_error_load() == ESP_OK)
        {
            const esp_err_t reconcile =
                _ble_nimble_port_reconcile_sync_storage();

            _ble_nimble_port_latch_storage_error(reconcile);
            if (reconcile != ESP_OK)
            {
                ESP_LOGE(TAG, "storage reconciliation failed (%d)",
                         reconcile);
            }
        }
        if (_ble_nimble_port_storage_error_load() != ESP_OK)
        {
            /* Do not publish SYNC after reconciliation failed. Advertising
             * remains stopped and the start caller receives the latched
             * storage error; a runtime reset stays fail-closed as well. */
            xSemaphoreGive(s_port.sync_semaphore);
            return;
        }
        /* Visibility opens only after reconciliation. A queued command also
         * validates its manager generation, so work retained across RESET
         * cannot become current merely because the host synchronized again. */
        atomic_store_explicit(&s_adv_host_ready, true, memory_order_release);
        if (s_smp_io_initialized &&
                !atomic_load_explicit(&s_cleanup_draining,
                                      memory_order_acquire) &&
                !atomic_load_explicit(&s_port.quiescing,
                                      memory_order_acquire))
        {
            ble_nimble_smp_io_open(&s_smp_io);
        }
        xSemaphoreGive(s_port.sync_semaphore);
        memset(&event, 0, sizeof(event));
        event.type = BLE_PORT_EVENT_SYNC;
        _ble_nimble_port_dispatch(&event);
    }
}

static void _ble_nimble_port_on_reset(int reason)
{
    ble_port_event_t event;

    _ble_nimble_port_finish_metrics(s_metrics.generation, "reset", reason);
    ble_stream_abort(0);
    atomic_store_explicit(&s_adv_host_ready, false, memory_order_release);
    if (s_smp_io_initialized)
    {
        ble_nimble_smp_io_close(&s_smp_io);
        _ble_nimble_port_wake_timer_owner(NULL);
    }
    ble_hs_cfg.sm_sc_only = 1;
    ble_nimble_pairing_gate_request(&s_pairing_gate_state, false);
    ble_hs_cfg.sm_sec_lvl = 1;
    LOG_E("host reset reason=%d", reason);
    memset(&event, 0, sizeof(event));
    event.type = BLE_PORT_EVENT_RESET;
    event.status = reason;
    _ble_nimble_port_dispatch(&event);
    /* The matching RESET consumer first gives the service owner a chance to
     * retain a provisional cleanup from these facts. The helper owns the
     * copied payload after dispatch, so volatile connection tracking can now
     * be cleared. */
    _ble_nimble_port_clear_provisional_tracking();
}

static bool _ble_nimble_port_link_rx_channel(
    const ble_gatt_registry_characteristic_t *characteristic)
{
    static const uint8_t command_rx_uuid[16] =
    {
        0x31, 0x6a, 0x7b, 0x2f, 0x4c, 0x9c, 0x04, 0x9c,
        0x44, 0x4f, 0xf6, 0x65, 0x11, 0x8c, 0x2a, 0x8f,
    };

    return memcmp(characteristic->uuid, command_rx_uuid, 16U) == 0;
}

static int _ble_nimble_port_access_bridge(
    uint16_t conn_handle, uint16_t attr_handle,
    struct ble_gatt_access_ctxt *context, void *arg)
{
    (void)arg;
    const ble_gatt_registry_characteristic_t *characteristic = NULL;
    uint8_t access_buffer[BLE_NIMBLE_PORT_ACCESS_BUFFER_BYTES];
    ble_gatt_registry_access_context_t port_context;
    uint16_t read_len = 0U;

    if (ble_gatt_registry_lookup_by_handle(attr_handle, &characteristic) !=
            ESP_OK)
    {
        return BLE_ATT_ERR_ATTR_NOT_FOUND;
    }
    if (s_metrics.first_att_ms < 0)
    {
        ble_link_metrics_att(&s_metrics, conn_handle, esp_timer_get_time());
    }
    const bool link_rx = _ble_nimble_port_link_rx_channel(characteristic);

    memset(&port_context, 0, sizeof(port_context));
    port_context.read_out = access_buffer;
    port_context.read_capacity = sizeof(access_buffer);
    port_context.read_len = &read_len;
    switch (context->op)
    {
    case BLE_GATT_ACCESS_OP_READ_CHR:
        port_context.op = BLE_GATT_REGISTRY_OP_READ_CHR;
        port_context.offset = context->offset;
        break;
    case BLE_GATT_ACCESS_OP_WRITE_CHR:
        port_context.op = BLE_GATT_REGISTRY_OP_WRITE_CHR;
        if (link_rx)
        {
            bool terminal_fenced = true;

            if (s_link_state_lock != NULL &&
                    xSemaphoreTakeRecursive(
                        s_link_state_lock, portMAX_DELAY) == pdTRUE)
            {
                terminal_fenced =
                    ble_link_cleanup_terminal_fence_matches(
                        &s_cleanup_obligations, s_timer_generation,
                        conn_handle);
                xSemaphoreGiveRecursive(s_link_state_lock);
            }
            if (terminal_fenced)
            {
                /* Terminal cleanup owns every Device Link command write until
                 * this exact ACL is retired by DISCONNECT or RESET. */
                return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
            }
        }
        if (context->om != NULL)
        {
            uint16_t write_len = 0U;

            if (ble_hs_mbuf_to_flat(context->om, access_buffer,
                                    sizeof(access_buffer),
                                    &write_len) != 0)
            {
                return BLE_ATT_ERR_UNLIKELY;
            }
            if (write_len > BLE_NIMBLE_PORT_MAX_ATT_VALUE_BYTES)
            {
                /* One characteristic value must fit the 495-byte framing
                 * budget; reject cleanly instead of relying on the
                 * negotiated MTU alone. */
                return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
            }
            port_context.write_data = access_buffer;
            port_context.write_len = write_len;
        }
        break;
    case BLE_GATT_ACCESS_OP_READ_DSC:
        port_context.op = BLE_GATT_REGISTRY_OP_READ_DSC;
        break;
    case BLE_GATT_ACCESS_OP_WRITE_DSC:
        port_context.op = BLE_GATT_REGISTRY_OP_WRITE_DSC;
        break;
    default:
        return BLE_ATT_ERR_UNLIKELY;
    }
    int result;
    result = characteristic->access_cb(
                 conn_handle, attr_handle, &port_context,
                 characteristic->arg);
    if (result == 0 &&
            port_context.op == BLE_GATT_REGISTRY_OP_READ_CHR &&
            read_len > 0U)
    {
        if (read_len > port_context.read_capacity)
        {
            return BLE_ATT_ERR_UNLIKELY;
        }
        if (os_mbuf_append(context->om, access_buffer, read_len) != 0)
        {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        return 0;
    }
    return result;
}

static esp_err_t _ble_nimble_port_production_adv_start(
    const ble_port_adv_config_t *config)
{
    ble_nimble_port_adv_cmd_t cmd;

    if (config == NULL || s_port.adv_queue == NULL ||
            s_port.adv_task == NULL || s_port.quiescing)
    {
        LOG_I("port adv start invalid queue=%p task=%p quiescing=%d",
              (void *)s_port.adv_queue, (void *)s_port.adv_task,
              s_port.quiescing ? 1 : 0);
        return ESP_ERR_INVALID_STATE;
    }
    if (_ble_nimble_port_storage_error_load() != ESP_OK)
    {
        /* A failed startup/reset reconciliation is terminal for this host
         * run. Do not reopen advertising with an unverified bond store. */
        return _ble_nimble_port_storage_error_load();
    }
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = BLE_NIMBLE_PORT_ADV_CMD_START;
    cmd.config = *config;
    if (xQueueSend(s_port.adv_queue, &cmd, 0U) != pdTRUE)
    {
        return ESP_ERR_NO_MEM;
    }
    xTaskNotifyGive(s_port.adv_task);
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_production_adv_stop(uint32_t generation)
{
    ble_nimble_port_adv_cmd_t cmd;

    if (s_port.adv_queue == NULL || s_port.adv_task == NULL ||
            s_port.quiescing)
    {
        return ESP_ERR_INVALID_STATE;
    }
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = BLE_NIMBLE_PORT_ADV_CMD_STOP;
    cmd.config.generation = generation;
    if (xQueueSend(s_port.adv_queue, &cmd, 0U) != pdTRUE)
    {
        return ESP_ERR_NO_MEM;
    }
    xTaskNotifyGive(s_port.adv_task);
    return ESP_OK;
}

static int _ble_nimble_port_adv_start_execute(
    const ble_nimble_port_adv_cmd_t *cmd)
{
    const ble_port_adv_config_t *config = &cmd->config;
    uint8_t adv_data[BLE_NIMBLE_ADV_DATA_MAX_BYTES];
    size_t len;
    int result;

    const esp_err_t encode_result = ble_nimble_adv_encode(
                                        config, adv_data, &len);

    if (encode_result != ESP_OK)
    {
        LOG_E("adv encode failed result=%d", encode_result);
        return (int)encode_result;
    }
    result = ble_gap_adv_set_data(adv_data, (int)len);
    if (result != 0)
    {
        LOG_E("adv data failed result=%d", result);
        return result;
    }
    struct ble_gap_adv_params params;

    memset(&params, 0, sizeof(params));
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    params.itvl_min = (uint16_t)(config->interval_ms * 16U / 10U);
    params.itvl_max = params.itvl_min;
    result = ble_gap_adv_start(
                 BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &params,
                 _ble_nimble_port_gap_connection_event, NULL);
    if (result != 0)
    {
        LOG_E("adv start failed result=%d", result);
    }
    return result;
}

static bool _ble_nimble_port_adv_host_ready(void *arg)
{
    (void)arg;
    return atomic_load_explicit(&s_adv_host_ready, memory_order_acquire) &&
           ble_hs_synced();
}

static esp_err_t _ble_nimble_port_adv_set_pairing_gate(bool open, void *arg)
{
    (void)arg;
    return _ble_nimble_port_set_pairing_gate(open);
}

static int _ble_nimble_port_adv_start_guarded(void *arg)
{
    return _ble_nimble_port_adv_start_execute(
               (const ble_nimble_port_adv_cmd_t *)arg);
}

static int _ble_nimble_port_adv_stop_stale(void *arg)
{
    (void)arg;
    const int result = ble_gap_adv_stop();

    return result == BLE_HS_EALREADY ? 0 : result;
}

static void _ble_nimble_port_adv_task(void *param)
{
    (void)param;
    for (;;)
    {
        ble_nimble_port_adv_cmd_t cmd;
        while (xQueueReceive(s_port.adv_queue, &cmd, 0U) == pdTRUE)
        {
            if (cmd.type == BLE_NIMBLE_PORT_ADV_CMD_START)
            {
                const ble_nimble_adv_start_ops_t start_ops =
                {
                    .host_ready = _ble_nimble_port_adv_host_ready,
                    .set_pairing_gate =
                    _ble_nimble_port_adv_set_pairing_gate,
                    .start = _ble_nimble_port_adv_start_guarded,
                    .stop = _ble_nimble_port_adv_stop_stale,
                    .arg = &cmd,
                };
                const int result = ble_nimble_adv_start_execute(
                                       cmd.config.generation,
                                       cmd.config.bindable,
                                       &start_ops);

                LOG_I("adv task start gen=%lu result=%d",
                      (unsigned long)cmd.config.generation, result);
                ble_nimble_adv_report_result(
                    BLE_PORT_EVENT_ADV_STARTED, result, cmd.config.generation);
            }
            else if (cmd.type == BLE_NIMBLE_PORT_ADV_CMD_STOP)
            {
                const bool command_current =
                    ble_adv_manager_stop_command_current(
                        cmd.config.generation);
                const bool host_ready = atomic_load_explicit(
                                            &s_adv_host_ready,
                                            memory_order_acquire) &&
                                        ble_hs_synced();
                /* During service teardown the host is about to be
                 * deinitialized, so waiting for a pairing-gate host event can
                 * only stall the STOP. The gate state is reset on the next
                 * init; keep the STOP completion successful. */
                const bool shutdown_active =
                    s_port.quiescing ||
                    ble_adv_manager_pause_reason_active(
                        BLE_ADV_MANAGER_PAUSE_REASON_SERVICE_SHUTDOWN);

                if (!command_current || !host_ready)
                {
                    ble_nimble_adv_report_result(
                        BLE_PORT_EVENT_ADV_STOPPED,
                        ESP_ERR_INVALID_STATE, cmd.config.generation);
                    continue;
                }
                const int result = ble_gap_adv_stop();
                int completion_result = result == BLE_HS_EALREADY ? 0 : result;

                if (result != 0 && result != BLE_HS_EALREADY)
                {
                    LOG_E("adv stop failed result=%d", result);
                }
                if (!shutdown_active &&
                        !ble_adv_manager_bindable_requested())
                {
                    const esp_err_t gate_result =
                        _ble_nimble_port_set_pairing_gate(false);

                    if (gate_result != ESP_OK)
                    {
                        LOG_E("pairing gate close failed result=%d",
                              gate_result);
                        /* Physical STOP and the closed SMP gate form one
                         * convergence boundary. Report the combined action
                         * as failed so the manager retains its STOP
                         * obligation and retries with backoff; otherwise a
                         * last-lease close could leave pairing admitted
                         * indefinitely with no later START to repair it. */
                        if (completion_result == 0)
                        {
                            completion_result = (int)gate_result;
                        }
                    }
                }
                ble_nimble_adv_report_result(
                    BLE_PORT_EVENT_ADV_STOPPED,
                    completion_result, cmd.config.generation);
            }
            else if (cmd.type == BLE_NIMBLE_PORT_ADV_CMD_QUIT)
            {
                xSemaphoreGive(s_port.adv_exit_semaphore);
                vTaskDelete(NULL);
            }
        }
        uint32_t fast_remaining =
            ble_adv_manager_get_fast_window_remaining_ms();

        if (fast_remaining == 0U)
        {
            (void)ble_adv_manager_handle_fast_window_expired();
        }
        ble_adv_manager_poll();
        fast_remaining = ble_adv_manager_get_fast_window_remaining_ms();
        const uint32_t retry_remaining =
            ble_adv_manager_get_retry_remaining_ms();
        uint32_t wait_ms = fast_remaining;

        if (wait_ms == UINT32_MAX ||
                (retry_remaining != UINT32_MAX &&
                 retry_remaining < wait_ms))
        {
            wait_ms = retry_remaining;
        }
        TickType_t wait = portMAX_DELAY;

        if (wait_ms != UINT32_MAX)
        {
            wait = pdMS_TO_TICKS(wait_ms);
            if (wait == 0U && wait_ms > 0U)
            {
                wait = 1U;
            }
        }
        (void)ulTaskNotifyTake(pdTRUE, wait);
    }
}

static esp_err_t _ble_nimble_port_production_notify(
    uint16_t conn_handle, uint16_t value_handle,
    const uint8_t *data, size_t len)
{
    if (len > UINT16_MAX)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    int result;

    if (om == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    ble_link_operation_identity_t identity;

    if (ble_tx_scheduler_get_in_flight_identity(&identity) != ESP_OK ||
            identity.conn_handle != conn_handle ||
            _ble_nimble_port_tx_tracker_retain(
                &identity, value_handle, false) != ESP_OK)
    {
        os_mbuf_free_chain(om);
        return ESP_FAIL;
    }
    result = ble_gatts_notify_custom(conn_handle, value_handle, om);
    /* Notification completion is the synchronous host submit result. A
     * callback delivered inside the call already consumed the tracker entry;
     * a later callback must stay unmatched instead of targeting a newer send. */
    _ble_nimble_port_tx_tracker_remove_identity(&identity);
    return result == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t _ble_nimble_port_production_indicate(
    uint16_t conn_handle, uint16_t value_handle,
    const uint8_t *data, size_t len)
{
    if (len > UINT16_MAX)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, len);
    int result;

    if (om == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    /* The 2000 ms confirmation window starts at submission, bound to the
     * scheduler's complete immutable in-flight identity. */
    ble_link_operation_identity_t identity;

    if (ble_tx_scheduler_get_in_flight_identity(&identity) != ESP_OK)
    {
        os_mbuf_free_chain(om);
        return ESP_FAIL;
    }
    if (identity.generation == 0U || identity.token == 0U ||
            identity.kind != BLE_LINK_OPERATION_TX_INDICATE ||
            identity.conn_handle != conn_handle ||
            _ble_nimble_port_tx_tracker_retain(
                &identity, value_handle, true) != ESP_OK ||
            !_ble_nimble_port_arm_indication_timeout(true, &identity))
    {
        /* The confirmation timer could not be armed: do not send an
         * indication that can never time out, and release the mbuf. */
        _ble_nimble_port_tx_tracker_remove_identity(&identity);
        os_mbuf_free_chain(om);
        return ESP_FAIL;
    }
    result = ble_gatts_indicate_custom(conn_handle, value_handle, om);
    if (result != 0)
    {
        (void)_ble_nimble_port_arm_indication_timeout(false, &identity);
        _ble_nimble_port_tx_tracker_remove_identity(&identity);
    }
    return result == 0 ? ESP_OK : ESP_FAIL;
}

static esp_err_t _ble_nimble_port_quiesce_adv(void)
{
    if (s_port.adv_lock != NULL)
    {
        (void)xSemaphoreTake(s_port.adv_lock, portMAX_DELAY);
    }
    s_port.quiescing = true;
    if (s_port.adv_lock != NULL)
    {
        (void)xSemaphoreGive(s_port.adv_lock);
    }
    if (s_port.adv_task == NULL)
    {
        return ESP_OK;
    }
    if (!s_port.adv_quit_pending)
    {
        const ble_nimble_port_adv_cmd_t quit =
        {
            .type = BLE_NIMBLE_PORT_ADV_CMD_QUIT,
        };

        if (xQueueSend(s_port.adv_queue, &quit,
                       pdMS_TO_TICKS(BLE_NIMBLE_PORT_ADV_QUIT_TIMEOUT_MS)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        s_port.adv_quit_pending = true;
        xTaskNotifyGive(s_port.adv_task);
    }
    if (xSemaphoreTake(s_port.adv_exit_semaphore,
                       pdMS_TO_TICKS(BLE_NIMBLE_PORT_ADV_QUIT_TIMEOUT_MS)) !=
            pdTRUE)
    {
        ESP_LOGE(TAG, "adv task quit timeout");
        return ESP_ERR_TIMEOUT;
    }
    s_port.adv_task = NULL;
    s_port.adv_quit_pending = false;
    return ESP_OK;
}

/**
 * @brief Quit the timer owner task and wait for its confirmed exit.
 *
 * The owner may be inside an NVS, GAP, or manager call when the quit is
 * queued; it must never be force-deleted (vTaskDelete from another task
 * while it holds an internal lock corrupts the lock or frees memory
 * underneath it). On timeout every resource is kept so the caller can
 * retry: the owner eventually processes the quit and self-deletes, after
 * which the exit semaphore holds the token.
 */
static esp_err_t _ble_nimble_port_owner_quit(uint32_t wait_ms)
{
    if (s_timer_owner_task == NULL)
    {
        return ESP_OK;
    }
    if (s_timer_command_queue == NULL)
    {
        s_timer_owner_task = NULL;
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_port.owner_quit_pending)
    {
        if (ble_nimble_port_cleanup_pending())
        {
            return ESP_ERR_NOT_FINISHED;
        }
        if (!_ble_nimble_port_timer_enqueue_control(
                    BLE_NIMBLE_PORT_CONTROL_QUIT, pdMS_TO_TICKS(BLE_NIMBLE_PORT_OWNER_QUIT_SEND_MS)))
        {
            return ESP_ERR_TIMEOUT;
        }
        s_port.owner_quit_pending = true;
    }
    if (s_timer_exit == NULL ||
            xSemaphoreTake(s_timer_exit, pdMS_TO_TICKS(wait_ms)) != pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    s_timer_owner_task = NULL;
    s_port.owner_quit_pending = false;
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_rollback_init(
    esp_err_t original_error, bool listener_registered, bool with_queue,
    bool with_task)
{
    if (listener_registered)
    {
        (void)ble_gap_event_listener_unregister(&s_port.listener);
        s_port.listener_registered = false;
    }
    if (with_task && s_port.adv_task != NULL)
    {
        const esp_err_t quiesce = _ble_nimble_port_quiesce_adv();

        if (quiesce != ESP_OK)
        {
            return quiesce;
        }
    }
    if (with_queue && s_port.adv_queue != NULL)
    {
        vQueueDelete(s_port.adv_queue);
        s_port.adv_queue = NULL;
    }
    if (s_port.adv_exit_semaphore != NULL)
    {
        vSemaphoreDelete(s_port.adv_exit_semaphore);
        s_port.adv_exit_semaphore = NULL;
    }
    if (s_timer_owner_task != NULL)
    {
        const esp_err_t quit_result =
            _ble_nimble_port_owner_quit(BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS);

        if (quit_result != ESP_OK)
        {
            /* The owner is still alive and may hold the queue, lock, or
             * exit semaphore: keep them all and let a later init retry the
             * quit instead of tearing resources out from under the task. */
            return quit_result;
        }
    }
    _ble_nimble_port_timer_teardown();
    /* Undo manager initialisation in reverse order. These calls tolerate a
     * manager that was never initialised, so partial init failures do not
     * leak the TX scheduler pending pool or ADV state. */
    ble_tx_scheduler_deinit();
    ble_adv_manager_deinit();
    /* The command queue is statically allocated and stays for the module
     * lifetime; the lock and exit semaphore are recycled. */
    if (s_link_state_lock != NULL)
    {
        vSemaphoreDelete(s_link_state_lock);
        s_link_state_lock = NULL;
    }
    if (s_storage_lock != NULL)
    {
        vSemaphoreDelete(s_storage_lock);
        s_storage_lock = NULL;
    }
    if (s_timer_exit != NULL)
    {
        vSemaphoreDelete(s_timer_exit);
        s_timer_exit = NULL;
    }
    const esp_err_t event_cleanup = ble_nimble_host_release(&s_host);

    if (event_cleanup != ESP_OK)
    {
        return event_cleanup;
    }
    ble_stream_release();
    _ble_nimble_port_restore_store_write();
    const esp_err_t cleanup = s_port.nimble_init_attempted
                              ? nimble_port_deinit()
                              : ESP_OK;

    s_port.nimble_init_attempted = false;
    s_port.deinitialized = true;
    if (cleanup != ESP_OK)
    {
        s_port.deinit_failed = true;
        s_port.deinit_error = cleanup;
        return cleanup;
    }
#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
    if (s_hosted_bt_ready)
    {
        (void)esp_hosted_bt_host_stack_teardown();
        s_hosted_bt_ready = false;
    }
#endif
    return original_error;
}

static esp_err_t _ble_nimble_port_link_security_init(void)
{
    s_port.link_security_initialized = true;
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_init(void)
{
    esp_err_t result;

    if (s_port.deinit_failed)
    {
        return s_port.deinit_error;
    }
    s_port.deinitialized = false;
    s_port.nimble_init_attempted = false;
    s_port.quiescing = false;
    atomic_store_explicit(&s_adv_host_ready, false, memory_order_release);
    ble_nimble_store_guard_reset(&s_port.storage_guard);
    memset(&s_adv_event_state, 0, sizeof(s_adv_event_state));
    _ble_nimble_port_clear_provisional_tracking();
    result = ble_event_router_register(_ble_nimble_port_gap_consumer, NULL);
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    result = ble_event_router_register(ble_nimble_link_events_adv_consumer, &s_adv_event_state);
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    result = ble_event_router_register(_ble_nimble_port_tx_consumer, NULL);
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    if (s_timer_command_queue == NULL)
    {
        /* Statically allocated for retained security-control events. Timer
         * callbacks use the independently fenced task notification. */
        s_timer_command_queue = xQueueCreateStatic(
                                    sizeof(s_timer_queue_items) / sizeof(s_timer_queue_items[0]),
                                    sizeof(s_timer_queue_items[0]),
                                    (uint8_t *)s_timer_queue_items, &s_timer_queue_storage);
        if (s_timer_command_queue == NULL)
        {
            return _ble_nimble_port_rollback_init(
                       ESP_ERR_NO_MEM, false, false, false);
        }
    }
    if (s_timer_exit == NULL)
    {
        s_timer_exit = xSemaphoreCreateBinary();
        if (s_timer_exit == NULL)
        {
            return _ble_nimble_port_rollback_init(
                       ESP_ERR_NO_MEM, false, false, false);
        }
    }
    if (s_link_state_lock == NULL)
    {
        /* Recursive: the bridge holds the lock while feeding, and NimBLE
         * may deliver NOTIFY_TX synchronously inside the same ops call, so
         * the TX consumer and the rearm path re-enter the same task. */
        s_link_state_lock = xSemaphoreCreateRecursiveMutex();
        if (s_link_state_lock == NULL)
        {
            return _ble_nimble_port_rollback_init(
                       ESP_ERR_NO_MEM, false, false, false);
        }
    }
    ble_nimble_tx_tracker_init(
        &s_tx_tracker, s_tx_tracker_entries,
        BLE_NIMBLE_PORT_TX_TRACKER_CAPACITY);
    if (s_storage_lock == NULL)
    {
        s_storage_lock = xSemaphoreCreateMutex();
        if (s_storage_lock == NULL)
        {
            return _ble_nimble_port_rollback_init(
                       ESP_ERR_NO_MEM, false, false, false);
        }
    }
    if (s_timer_owner_task == NULL)
    {
        if (xTaskCreatePinnedToCore(
                    _ble_nimble_port_timer_owner,
                    "ble_link_timer",
                    BLE_NIMBLE_PORT_LINK_TIMER_STACK_BYTES,
                    NULL, BLE_NIMBLE_PORT_LINK_TIMER_PRIORITY,
                    &s_timer_owner_task,
                    BLE_NIMBLE_PORT_HOST_CORE) != pdPASS)
        {
            return _ble_nimble_port_rollback_init(
                       ESP_ERR_NO_MEM, false, false, false);
        }
    }
    atomic_store_explicit(&s_timer_wake_task,
                          (uintptr_t)s_timer_owner_task,
                          memory_order_release);
    result = ble_event_router_register(
                 _ble_nimble_port_link_gatt_consumer, NULL);
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    if (s_port.ops == NULL)
    {
        s_port.ops = &s_production_ops;
    }
    ble_gap_manager_init();
    ble_gap_manager_set_admission_cb(
        _ble_nimble_port_cleanup_admission, NULL);
    result = _ble_nimble_port_adv_manager_init();
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    result = _ble_nimble_port_tx_manager_init();
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    result = _ble_nimble_port_link_security_init();
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    if (!s_port.link_gatt_initialized)
    {
        static ble_link_gatt_config_t gatt_config;

        memset(&gatt_config, 0, sizeof(gatt_config));
        gatt_config.boot_id = esp_random();
        if (gatt_config.boot_id == 0U)
        {
            gatt_config.boot_id = 1U;
        }
        gatt_config.att_mtu = 23U;
        ble_link_service_set_indication_pending(_ble_nimble_port_indication_pending);
        result = ble_link_gatt_init(&gatt_config);
        if (result != ESP_OK)
        {
            return _ble_nimble_port_rollback_init(
                       result, false, false, false);
        }
        if (!ble_gatt_registry_is_sealed())
        {
            result = ble_stream_register();
            if (result != ESP_OK)
            {
                return _ble_nimble_port_rollback_init(result, false, false, false);
            }
            const esp_err_t seal_result = ble_gatt_registry_seal();

            if (seal_result != ESP_OK)
            {
                return _ble_nimble_port_rollback_init(
                           seal_result, false, false, false);
            }
        }
        s_port.link_gatt_initialized = true;
    }
    else
    {
        /* A runtime restart re-initializes the transport service (the
         * deinit cleared its per-connection state and dispatcher) and
         * clears the connection facts so the fresh GAP generation is
         * accepted. The boot id, epoch allocator, and registry services
         * are preserved. */
        result = ble_link_gatt_restart();
        if (result != ESP_OK)
        {
            return _ble_nimble_port_rollback_init(
                       result, false, false, false);
        }
    }
#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
    {
        esp_hosted_bt_host_stack_cfg_t hosted_config =
            ESP_HOSTED_BT_HOST_STACK_CONFIG_DEFAULT();
        result = esp_hosted_bt_host_stack_setup(&hosted_config);
        if (result != ESP_OK)
        {
            return _ble_nimble_port_rollback_init(result, false, false, false);
        }
        s_hosted_bt_ready = true;
    }
#endif
    result = nimble_port_init();
    if (result != ESP_OK)
    {
        /* ESP-IDF's nimble_port_init() already rolled back the controller
         * and host on failure, so nimble_port_deinit() must not run again:
         * the flag stays false and only the project-owned resources are
         * cleaned by the rollback. */
        return _ble_nimble_port_rollback_init(result, false, false, false);
    }
    s_port.nimble_init_attempted = true;
    /* Cap the negotiated ATT MTU at the profile's preferred value (498)
     * so one inbound characteristic value never exceeds the 495-byte
     * framing budget, matching the outbound fragment cap. */
    (void)ble_att_set_preferred_mtu(BLE_NIMBLE_PORT_PREFERRED_ATT_MTU);
    result = _ble_nimble_port_install_store_write_guard();
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(
                   result, false, false, false);
    }
    result = ble_nimble_smp_io_init(&s_smp_io, &s_smp_io_ops);
    if (result != ESP_OK)
    {
        return _ble_nimble_port_rollback_init(
                   result, true, false, false);
    }
    s_smp_io_initialized = true;
    _ble_nimble_port_reset_static_host_events();
    if (s_pairing_gate_ack == NULL || s_pairing_gate_lock == NULL ||
            s_cleanup_drain_ack == NULL || s_cleanup_drain_lock == NULL)
    {
        return _ble_nimble_port_rollback_init(
                   ESP_ERR_NO_MEM, true, false, false);
    }
    ble_hs_cfg.reset_cb = _ble_nimble_port_on_reset;
    ble_hs_cfg.sync_cb = _ble_nimble_port_on_sync;
    ble_hs_cfg.gatts_register_cb = ble_nimble_gatt_handle_registered;
    ble_hs_cfg.store_status_cb = _ble_nimble_port_store_status;
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_YES_NO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_sc_only = 1;
    ble_hs_cfg.sm_sec_lvl = 1;
    /* Identity keys let the GAP reducer verify the peer's SC bond against
     * the NimBLE store before admitting the Device Link session. */
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC |
                                 BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC |
                                   BLE_SM_PAIR_KEY_DIST_ID;
    if (!s_port.listener_registered)
    {
        const int register_result = ble_gap_event_listener_register(
                                        &s_port.listener,
                                        _ble_nimble_port_gap_event, NULL);

        if (register_result != 0 && register_result != BLE_HS_EALREADY)
        {
            return _ble_nimble_port_rollback_init(
                       register_result == BLE_HS_ENOMEM ? ESP_ERR_NO_MEM
                       : ESP_FAIL,
                       false, false, false);
        }
        s_port.listener_registered = true;
    }
    if (s_port.adv_queue == NULL)
    {
        s_port.adv_queue = xQueueCreate(BLE_NIMBLE_PORT_ADV_QUEUE_DEPTH,
                                        sizeof(ble_nimble_port_adv_cmd_t));
        if (s_port.adv_queue == NULL)
        {
            return _ble_nimble_port_rollback_init(ESP_ERR_NO_MEM, true, false,
                                                  false);
        }
    }
    if (s_port.adv_exit_semaphore == NULL)
    {
        s_port.adv_exit_semaphore = xSemaphoreCreateBinary();
        if (s_port.adv_exit_semaphore == NULL)
        {
            return _ble_nimble_port_rollback_init(ESP_ERR_NO_MEM, true, true,
                                                  false);
        }
    }
    if (s_port.adv_task == NULL)
    {
        if (xTaskCreatePinnedToCore(
                    _ble_nimble_port_adv_task, "ble_adv_ctrl",
                    BLE_NIMBLE_PORT_ADV_TASK_STACK, NULL,
                    BLE_NIMBLE_PORT_ADV_TASK_PRIORITY,
                    &s_port.adv_task,
                    BLE_NIMBLE_PORT_HOST_CORE) != pdPASS)
        {
            return _ble_nimble_port_rollback_init(ESP_ERR_NO_MEM, true, true,
                                                  false);
        }
    }

    result = ble_nimble_gatt_database_register(_ble_nimble_port_access_bridge);
    if (result == ESP_OK)
    {
        result = ble_stream_start();
    }
    if (result != ESP_OK)
    {
        const esp_err_t cleanup = _ble_nimble_port_rollback_init(
                                      result, true, true, true);

        if (cleanup != ESP_OK && cleanup != result)
        {
            LOG_E("database registration cleanup failed result=%d", cleanup);
        }
        return cleanup;
    }
    return ESP_OK;
}

static void _ble_nimble_port_drain_sync(void)
{
    while (xSemaphoreTake(s_port.sync_semaphore, 0U) == pdTRUE)
    {
        /* Discard stale sync tokens from a previous run. */
    }
}

static esp_err_t _ble_nimble_port_start(void)
{
    if (s_port.sync_semaphore == NULL)
    {
        s_port.sync_semaphore = xSemaphoreCreateBinary();
    }
    if (s_port.sync_semaphore == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    _ble_nimble_port_drain_sync();
    if (s_pairing_gate_ack == NULL || s_pairing_gate_lock == NULL ||
            s_cleanup_drain_ack == NULL || s_cleanup_drain_lock == NULL)
    {
        return ESP_ERR_NO_MEM;
    }
    s_port.quiescing = false;
    atomic_store_explicit(&s_adv_host_ready, false, memory_order_release);
    s_port.started = true;
    const esp_err_t enable_result =
        ble_nimble_host_start(&s_host, CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE,
                              BLE_NIMBLE_PORT_HOST_CORE);

    if (enable_result != ESP_OK)
    {
        s_port.started = false;
        return enable_result;
    }
    if (xSemaphoreTake(s_port.sync_semaphore,
                       pdMS_TO_TICKS(BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS)) !=
            pdTRUE)
    {
        return ESP_ERR_TIMEOUT;
    }
    if (_ble_nimble_port_storage_error_load() != ESP_OK)
    {
        return _ble_nimble_port_storage_error_load();
    }
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_stop(void)
{
    if (s_port.deinit_failed)
    {
        return s_port.deinit_error;
    }
    const esp_err_t stream_result = ble_stream_stop();
    if (stream_result != ESP_OK)
    {
        return stream_result;
    }
    if (s_smp_io_initialized)
    {
        ble_nimble_smp_io_close(&s_smp_io);
        _ble_nimble_port_wake_timer_owner(NULL);
    }
    /* The live cleanup owner must finish before QUIT can discard its state. */
    if (ble_nimble_port_cleanup_pending())
    {
        return ESP_ERR_NOT_FINISHED;
    }
    const esp_err_t quiesce = _ble_nimble_port_quiesce_adv();

    if (quiesce != ESP_OK)
    {
        return quiesce;
    }
    const esp_err_t owner_quit =
        _ble_nimble_port_owner_quit(BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS);

    if (owner_quit != ESP_OK)
    {
        return owner_quit;
    }
    const esp_err_t result = ble_nimble_host_stop(
                                 &s_host, BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS,
                                 BLE_NIMBLE_PORT_HOST_CORE);

    if (result != ESP_OK)
    {
        return result;
    }
    if (s_smp_io_initialized)
    {
        ble_nimble_smp_io_host_exited(&s_smp_io);
    }
    s_port.started = false;
    return ESP_OK;
}

static esp_err_t _ble_nimble_port_deinit(void)
{
    if (s_port.deinit_failed)
    {
        return s_port.deinit_error;
    }
    if (ble_nimble_port_cleanup_pending())
    {
        return ESP_ERR_NOT_FINISHED;
    }
    const esp_err_t quiesce = _ble_nimble_port_quiesce_adv();

    if (quiesce != ESP_OK)
    {
        return quiesce;
    }
    if (s_port.adv_queue != NULL)
    {
        vQueueDelete(s_port.adv_queue);
        s_port.adv_queue = NULL;
    }
    if (s_port.adv_exit_semaphore != NULL)
    {
        vSemaphoreDelete(s_port.adv_exit_semaphore);
        s_port.adv_exit_semaphore = NULL;
    }
    if (s_port.listener_registered)
    {
        (void)ble_gap_event_listener_unregister(&s_port.listener);
        s_port.listener_registered = false;
    }
    /* Stop the command owner while the NimBLE host and store are still
     * valid. Its teardown drains queued security commands before a restart. */
    if (s_timer_owner_task != NULL)
    {
        const esp_err_t quit_result =
            _ble_nimble_port_owner_quit(BLE_NIMBLE_PORT_SYNC_TIMEOUT_MS);

        if (quit_result != ESP_OK)
        {
            /* The owner is still alive: keep the queue, lock, exit
             * semaphore, and NimBLE so a retry can wait for the confirmed
             * exit again. Forcing a delete could free memory underneath a
             * task inside an NVS or manager call. */
            LOG_E("timer owner quit timeout");
            return quit_result;
        }
    }
    _ble_nimble_port_timer_teardown();
    if (!s_port.deinitialized)
    {
        const esp_err_t event_cleanup = ble_nimble_host_release(&s_host);

        if (event_cleanup != ESP_OK)
        {
            return event_cleanup;
        }
        ble_stream_release();
        _ble_nimble_port_restore_store_write();
        const esp_err_t result = s_port.nimble_init_attempted
                                 ? nimble_port_deinit()
                                 : ESP_OK;

        s_port.nimble_init_attempted = false;
        s_port.deinitialized = true;
        if (result != ESP_OK)
        {
            s_port.deinit_failed = true;
            s_port.deinit_error = result;
            return result;
        }
#if CONFIG_ESP_HOSTED_HOST_FEAT_BT
        if (s_hosted_bt_ready)
        {
            const esp_err_t hosted_result =
                esp_hosted_bt_host_stack_teardown();
            if (hosted_result != ESP_OK)
            {
                s_port.deinit_failed = true;
                s_port.deinit_error = hosted_result;
                return hosted_result;
            }
            s_hosted_bt_ready = false;
        }
#endif
    }
    if (s_port.sync_semaphore != NULL)
    {
        vSemaphoreDelete(s_port.sync_semaphore);
        s_port.sync_semaphore = NULL;
    }
    /* Runtime restart: clear per-connection transport state (partial
     * frames, subscriptions, transactions, feed generation) while keeping
     * the boot-scoped session facts and epoch allocator. */
    ble_link_gatt_reset();
    ble_link_session_reset();
    s_port.link_security_initialized = false;
    memset(&s_adv_event_state, 0, sizeof(s_adv_event_state));
    _ble_nimble_port_clear_provisional_tracking();
    if (s_link_state_lock != NULL)
    {
        vSemaphoreDelete(s_link_state_lock);
        s_link_state_lock = NULL;
    }
    if (s_storage_lock != NULL)
    {
        vSemaphoreDelete(s_storage_lock);
        s_storage_lock = NULL;
    }
    /* The static queue and exit semaphore live for the module lifetime. */
    if (s_timer_exit != NULL)
    {
        vSemaphoreDelete(s_timer_exit);
        s_timer_exit = NULL;
    }
    ble_tx_scheduler_deinit();
    ble_adv_manager_deinit();
    atomic_store_explicit(&s_adv_host_ready, false, memory_order_release);
    if (s_port.adv_lock != NULL)
    {
        vSemaphoreDelete(s_port.adv_lock);
        s_port.adv_lock = NULL;
    }
    return ESP_OK;
}

static const ble_runtime_host_port_t s_nimble_port =
{
    .wait_for_host_sync = ble_nimble_port_wait_for_host_sync,
    .begin_cleanup_drain = ble_nimble_port_begin_cleanup_drain,
    .cleanup_pending = ble_nimble_port_cleanup_pending,
    .storage_error = ble_nimble_port_storage_error,
    .request_disconnect = ble_nimble_port_request_disconnect,
    .numeric_comparison_reply = ble_nimble_port_numeric_comparison_reply,
    .numeric_comparison_cancel = ble_nimble_port_numeric_comparison_cancel,
    .revoke_binding = ble_nimble_port_revoke_binding,
    .init = _ble_nimble_port_init,
    .start = _ble_nimble_port_start,
    .set_pairing_gate = ble_nimble_port_set_pairing_window,
    .reset_peer_store = _ble_nimble_port_reset_peer_store,
    .stop = _ble_nimble_port_stop,
    .deinit = _ble_nimble_port_deinit,
    .configure_recovery = _ble_nimble_port_configure_recovery,
};

esp_err_t ble_nimble_port_set_ops(const ble_port_ops_t *ops)
{
    if (s_port.started)
    {
        return ESP_ERR_INVALID_STATE;
    }
    s_port.ops = ops;
    return ESP_OK;
}

esp_err_t ble_nimble_port_register_event_cb(
    ble_port_event_cb_t callback, void *arg)
{
    return ble_event_router_register(callback, arg);
}

esp_err_t ble_nimble_port_unregister_event_cb(
    ble_port_event_cb_t callback, void *arg)
{
    return ble_event_router_unregister(callback, arg);
}

const ble_port_ops_t *ble_nimble_port_get_ops(void)
{
    return s_port.ops != NULL ? s_port.ops : &s_production_ops;
}

const ble_runtime_host_port_t *ble_runtime_port_get(void)
{
    return &s_nimble_port;
}
