#include "connectivity_manager_internal.h"

static unsigned _operation_priority(manager_command_type_t type)
{
    switch (type)
    {
    case MANAGER_COMMAND_FORGET:
    case MANAGER_COMMAND_FORGET_NETWORK:
        return 4U;
    case MANAGER_COMMAND_DISCONNECT:
        return 3U;
    case MANAGER_COMMAND_CONNECT:
    case MANAGER_COMMAND_CONNECT_NETWORK:
    case MANAGER_COMMAND_SAVE_PROFILE:
    case MANAGER_COMMAND_RECONNECT:
    case MANAGER_COMMAND_POWER_ON:
        return 2U;
    case MANAGER_COMMAND_SCAN:
        return 1U;
    default:
        return 0U;
    }
}

bool manager_operation_plan(const manager_worker_t *worker, manager_command_type_t command,
                            manager_cancel_intent_t *intent)
{
    const bool scan = command == MANAGER_COMMAND_SCAN;
    const bool edit = command == MANAGER_COMMAND_SAVE_PROFILE || command == MANAGER_COMMAND_FORGET_NETWORK;
    const bool pause = scan && manager_sweeping(worker) && worker->active_command != MANAGER_COMMAND_SCAN;
    const unsigned priority = _operation_priority(command);
    if ((worker->operation_kind != MANAGER_OPERATION_NONE && !pause &&
            priority < _operation_priority(worker->active_command)) ||
            (worker->pending_command_valid && priority < _operation_priority(worker->pending_command.type)))
    {
        return false;
    }
    if (pause && worker->operation_kind == MANAGER_OPERATION_CONNECT)
    {
        *intent = MANAGER_CANCEL_NONE;
    }
    else if (scan && (pause || worker->operation_kind == MANAGER_OPERATION_NONE))
    {
        *intent = MANAGER_CANCEL_PAUSE;
    }
    else
    {
        *intent = edit && manager_recovering(worker) ? MANAGER_CANCEL_RESELECT : MANAGER_CANCEL_END;
    }
    return true;
}

void manager_operation_retire(manager_worker_t *worker)
{
    worker->operation_kind = MANAGER_OPERATION_NONE;
    worker->active_command = MANAGER_COMMAND_INIT;
    worker->operation_id = 0U;
    worker->service_operation_id = 0U;
    worker->cancel_intent = MANAGER_CANCEL_NONE;
}

void manager_operation_interrupt(manager_worker_t *worker, manager_cancel_intent_t intent,
                                 TickType_t now)
{
    if (worker->cancel_intent == MANAGER_CANCEL_NONE)
    {
        worker->handoff_deadline = now + pdMS_TO_TICKS(CONNECTIVITY_MANAGER_RADIO_STOP_WAIT_MS);
    }
    if (worker->cancel_intent != MANAGER_CANCEL_END)
    {
        worker->cancel_intent = intent;
    }
}

manager_cancel_intent_t manager_operation_outcome(const manager_worker_t *worker,
        const wifi_service_status_snapshot_t *status)
{
    if (status->operation_failure == WIFI_SERVICE_FAILURE_DRIVER ||
            (!status->operation_canceled && status->operation_result == ESP_OK &&
             status->operation_failure == WIFI_SERVICE_FAILURE_NONE))
    {
        return MANAGER_CANCEL_NONE;
    }
    if (worker->cancel_intent == MANAGER_CANCEL_RESELECT)
    {
        return MANAGER_CANCEL_RESELECT;
    }
    return status->operation_canceled || worker->cancel_intent == MANAGER_CANCEL_END ?
           MANAGER_CANCEL_END : MANAGER_CANCEL_NONE;
}
