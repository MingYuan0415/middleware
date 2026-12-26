#ifndef __CONNECTIVITY_MANAGER_INTERNAL_H__
#define __CONNECTIVITY_MANAGER_INTERNAL_H__

#include "connectivity_profile_store.h"
#include "freertos/FreeRTOS.h"
#include "wifi_service.h"

#ifndef CONNECTIVITY_MANAGER_ATTEMPT_RETRY_DELAY_MS
    #define CONNECTIVITY_MANAGER_ATTEMPT_RETRY_DELAY_MS 1000U
#endif
#ifndef CONNECTIVITY_MANAGER_SCAN_RETRY_DELAY_MS
    #define CONNECTIVITY_MANAGER_SCAN_RETRY_DELAY_MS 1000U
#endif
#ifndef CONNECTIVITY_MANAGER_CYCLE_MAX_MS
    #define CONNECTIVITY_MANAGER_CYCLE_MAX_MS 360000U
#endif

#define CONNECTIVITY_MANAGER_SCAN_ATTEMPTS  2U
#define CONNECTIVITY_MANAGER_FALLBACK_POLL_MS 1000U
#ifndef CONNECTIVITY_MANAGER_RADIO_WAIT_MS
    #define CONNECTIVITY_MANAGER_RADIO_WAIT_MS  2000U
#endif
#define CONNECTIVITY_MANAGER_RADIO_STOP_WAIT_MS 5000U
#ifndef CONNECTIVITY_MANAGER_RADIO_INIT_WAIT_MS
    #define CONNECTIVITY_MANAGER_RADIO_INIT_WAIT_MS 5000U
#endif
/* Retry and phase budgets of one policy attempt: the manager owns candidate
 * ordering, so a single attempt must not consume the executor's retries. */
#define CONNECTIVITY_MANAGER_ATTEMPT_BUDGET_RETRY_LIMIT 0U
#define CONNECTIVITY_MANAGER_ATTEMPT_BUDGET_ASSOCIATION_TIMEOUT_MS 8000U
#define CONNECTIVITY_MANAGER_ATTEMPT_BUDGET_DHCP_TIMEOUT_MS 10000U
/** Reported when no fallback sweep is running. */
#define CONNECTIVITY_MANAGER_NO_ATTEMPT UINT8_MAX
typedef enum
{
    MANAGER_COMMAND_INIT = 0,
    MANAGER_COMMAND_SCAN,
    MANAGER_COMMAND_CONNECT,
    MANAGER_COMMAND_SAVE_PROFILE,
    MANAGER_COMMAND_DISCONNECT,
    MANAGER_COMMAND_RECONNECT,
    MANAGER_COMMAND_POWER_ON,
    MANAGER_COMMAND_FORGET,
    MANAGER_COMMAND_CONNECT_NETWORK,
    MANAGER_COMMAND_FORGET_NETWORK,
    MANAGER_COMMAND_AUTO,
    MANAGER_COMMAND_CANCEL,
    MANAGER_COMMAND_SUSPEND,
    MANAGER_COMMAND_RESUME,
    MANAGER_COMMAND_DEINIT,
} manager_command_type_t;

typedef enum
{
    MANAGER_OPERATION_NONE = 0,
    MANAGER_OPERATION_SCAN,
    MANAGER_OPERATION_CONNECT,
    MANAGER_OPERATION_DISCONNECT,
} manager_operation_kind_t;

typedef enum
{
    MANAGER_CANCEL_NONE,
    MANAGER_CANCEL_END,
    MANAGER_CANCEL_PAUSE,
    MANAGER_CANCEL_RESELECT,
} manager_cancel_intent_t;

typedef enum
{
    MANAGER_MODE_NONE,
    MANAGER_MODE_MANUAL,
    MANAGER_MODE_FOREGROUND,
    MANAGER_MODE_AUTO,
    MANAGER_MODE_PROBE,
} manager_mode_t;

typedef enum
{
    MANAGER_PHASE_IDLE,
    MANAGER_PHASE_SCANNING,
    MANAGER_PHASE_SCAN_RETRY,
    MANAGER_PHASE_CONNECTING,
    MANAGER_PHASE_WAITING_IP,
    MANAGER_PHASE_ATTEMPT_RETRY,
    MANAGER_PHASE_RECOVERY_WAIT,
    MANAGER_PHASE_PAUSED,
    MANAGER_PHASE_CONNECTED,
} manager_phase_t;

typedef enum
{
    MANAGER_RADIO_OFF,
    MANAGER_RADIO_TRANSIENT_SCAN,
    MANAGER_RADIO_IDLE_WINDOW,
    MANAGER_RADIO_ACTIVE,
    MANAGER_RADIO_PARKED,
} manager_radio_use_t;

typedef enum
{
    MANAGER_RUNNING,
    MANAGER_SUSPENDING,
    MANAGER_ROLLBACK_PENDING,
    MANAGER_SUSPENDED,
    MANAGER_RESUMING,
    MANAGER_STOPPING,
} manager_run_state_t;

typedef enum
{
    MANAGER_END_CONNECTED,
    MANAGER_END_CANCELED,
    MANAGER_END_FAILURE,
    MANAGER_END_EXPIRED,
    MANAGER_END_DISABLED,
} manager_end_t;

typedef enum
{
    MANAGER_KEEP_LINK,
    MANAGER_IDLE_RADIO,
    MANAGER_BACKOFF,
    MANAGER_STOP_RADIO,
} manager_disposition_t;

typedef enum
{
    MANAGER_TARGET_NONE,
    MANAGER_TARGET_SAVED,
    MANAGER_TARGET_CANDIDATE,
} manager_target_kind_t;

typedef struct manager_command
{
    manager_command_type_t type;
    uint64_t expected_generation;
    union
    {
        connectivity_manager_operation_id_t operation_id;
        uint64_t control_generation;
    };
    union
    {
        struct
        {
            uint32_t timeout_ms;
            TickType_t submitted_at;
        };
        manager_profile_entry_t credentials;
    };
} manager_command_t;

typedef struct manager_worker
{
    const connectivity_manager_config_t *config;
    wifi_service_session_id_t session_id;
    wifi_service_operation_id_t service_operation_id;
    manager_operation_kind_t operation_kind;
    manager_command_type_t active_command;
    connectivity_manager_operation_id_t operation_id;
    manager_cancel_intent_t cancel_intent;
    TickType_t handoff_deadline;
    uint64_t service_status_generation;
    uint64_t service_scan_generation;
    uint64_t profile_generation;
    /* Saved networks; index 0..profile_count-1 are valid entries. */
    manager_profile_entry_t profiles[CONNECTIVITY_MANAGER_MAX_PROFILES];
    uint8_t profile_count;
    uint8_t active_index;
    /* Full persisted width: the order survives a rerun with fewer active
     * profiles, and only entries below profile_count are consulted. */
    uint8_t attempt_order[CONNECTIVITY_MANAGER_PERSISTED_PROFILES];
    manager_profile_entry_t target;
    manager_target_kind_t target_kind;
    manager_profile_entry_t link;
    uint32_t ipv4;
    /* Deferred single-entry removal applied at the disconnect terminal. */
    uint8_t pending_removal;
    uint64_t profile_revision;
    bool desired_enabled;
    bool persisted_enabled;
    /* Round-robin attempt over the saved networks. */
    uint8_t candidate_order[CONNECTIVITY_MANAGER_MAX_PROFILES];
    uint8_t attempt_position;
    uint8_t attempt_ordinal;
    wifi_service_lifecycle_t radio;
    TickType_t radio_retry_deadline;
    uint32_t radio_retry_ms;
    bool radio_fault;
    manager_run_state_t lifecycle;
    manager_radio_use_t radio_use;
    manager_mode_t mode;
    manager_phase_t phase;
    manager_phase_t resume_phase;
    uint64_t cycle_profile_generation;
    esp_err_t cycle_result;
    connectivity_manager_failure_t cycle_failure;
    uint8_t scan_matched_mask;
    uint8_t cycle_attempt_count;
    uint8_t cycle_start_index;
    uint8_t cycle_scan_attempts;
    connectivity_manager_operation_id_t cycle_operation_id;
    TickType_t cycle_retry_deadline;
    uint8_t rejected_profiles;
    uint32_t recovery_delay_ms;
    TickType_t recovery_next_scan;
    TickType_t suspended_at;
    bool pending_command_valid;
    manager_command_t pending_command;
    TickType_t retry_deadline;
    TickType_t radio_idle_deadline;
    UBaseType_t reported_stack_minimum_free;
    bool stack_minimum_reported;
    connectivity_manager_status_snapshot_t status;
    connectivity_manager_scan_snapshot_t scan;
} manager_worker_t;

bool manager_operation_plan(const manager_worker_t *worker, manager_command_type_t command,
                            manager_cancel_intent_t *intent);
void manager_operation_retire(manager_worker_t *worker);
void manager_operation_interrupt(manager_worker_t *worker, manager_cancel_intent_t intent,
                                 TickType_t now);
manager_cancel_intent_t manager_operation_outcome(const manager_worker_t *worker,
        const wifi_service_status_snapshot_t *status);
void manager_clear_target(manager_worker_t *worker);
void manager_clear_link(manager_worker_t *worker);
uint8_t manager_find_profile(const manager_worker_t *worker,
                             const uint8_t *ssid, size_t ssid_length);
void manager_set_saved_target_index(manager_worker_t *worker,
                                    uint8_t index);
void manager_worker_clear_profiles(manager_worker_t *worker);
esp_err_t manager_profile_load(manager_worker_t *worker);
esp_err_t manager_commit_policy(manager_worker_t *worker);
esp_err_t manager_save_profile(manager_worker_t *worker, const manager_profile_entry_t *entry, bool *changed);
esp_err_t manager_select_profile(manager_worker_t *worker, bool *changed);
esp_err_t manager_delete_profile(manager_worker_t *worker, uint8_t index, bool disable);
esp_err_t manager_erase_profiles(manager_worker_t *worker);
void manager_build_profile_snapshot(const manager_worker_t *worker,
                                    connectivity_manager_profile_snapshot_t *snapshot);
void manager_project_status(manager_worker_t *worker);
void manager_project_scan(manager_worker_t *worker, const wifi_service_scan_snapshot_t *scan);
void manager_transition(manager_worker_t *worker, manager_phase_t phase);
void manager_pause(manager_worker_t *worker, manager_phase_t resume);
bool manager_sweeping(const manager_worker_t *worker);
bool manager_recovering(const manager_worker_t *worker);
void manager_begin_cycle(manager_worker_t *worker, manager_mode_t mode, uint8_t start,
                         connectivity_manager_operation_id_t operation, TickType_t now);
manager_disposition_t manager_finish_cycle(manager_worker_t *worker, manager_end_t reason,
        connectivity_manager_failure_t failure, TickType_t now);
bool manager_retry_attempt(manager_worker_t *worker, connectivity_manager_failure_t failure, TickType_t now);
bool manager_retry_scan(manager_worker_t *worker, TickType_t now);
uint8_t manager_attempt_next(manager_worker_t *worker);
void manager_attempt_begin(manager_worker_t *worker,
                           uint8_t start_index);
void manager_radio_use(manager_worker_t *worker, manager_radio_use_t use);
void manager_resume_timers(manager_worker_t *worker, TickType_t elapsed);
TickType_t manager_next_wait(const manager_worker_t *worker, TickType_t now);
esp_err_t manager_radio_stop(manager_worker_t *worker,
                             uint32_t timeout_ms);
void manager_radio_observe(manager_worker_t *worker);
void manager_radio_schedule_retry(manager_worker_t *worker);
bool manager_radio_stopped(const manager_worker_t *worker);
esp_err_t manager_radio_start_bounded(manager_worker_t *worker, uint32_t timeout_ms);
esp_err_t manager_radio_start(manager_worker_t *worker);
esp_err_t manager_submit_connect(manager_worker_t *worker);
esp_err_t manager_submit_scan(manager_worker_t *worker);
void manager_refresh_idle_window(manager_worker_t *worker);
bool manager_link_persisted(const manager_worker_t *worker);

#endif
