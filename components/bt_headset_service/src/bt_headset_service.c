#define DBG_TAG "bt_headset"
#include "mt_log.h"

#include "bt_headset_service.h"
#include "bt_headset_host.h"
#include "bt_headset_audio.h"
#include "bt_headset_list.h"
#include "bt_headset_link.h"
#include "bt_headset_media.h"
#include "music_service.h"
#include "nv_storage.h"

#include <stdatomic.h>
#include <string.h>

#include "esp_a2dp_api.h"
#include "esp_a2dp_legacy_api.h"
#include "esp_avrc_api.h"
#include "esp_check.h"
#include "esp_gap_bt_api.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"

#define SAVED_KEY "bt.headsets"
#define QUEUE_DEPTH 24U
#define QUEUE_RESERVED 6U
#define TERMINAL_SLOTS 2U
#define PROFILE_TIMEOUT_MS 5000U
#define BOND_RETRY_MS 3000U
#define INQUIRY_LENGTH 8U /* 1.28 second units. */
#define INQUIRY_TIMEOUT_MS (INQUIRY_LENGTH * 1280U + 5000U)
#define CANCEL_RETRY_MS 500U
#define CANCEL_ATTEMPTS 3U
#define TARGET_READY BIT0
#define SOURCE_READY BIT1
#define TARGET_STOPPED BIT2
#define SOURCE_STOPPED BIT3
#define WORKER_STOPPED BIT4
#define RESET_DONE BIT5
#define BOND_REMOVED BIT6

EVENT_BUS_DEFINE_ID(BT_HEADSET_MSG);

typedef enum
{
    PROFILE_OFF,
    PROFILE_STARTING,
    PROFILE_READY,
    PROFILE_STOPPING,
} profile_state_t;

typedef enum
{
    REQUEST_SCAN,
    REQUEST_CONNECT,
    REQUEST_DISCONNECT,
    REQUEST_FORGET,
    REQUEST_RESET,
    REQUEST_STOP,
    DEVICE_FOUND,
    INQUIRY_STARTED,
    INQUIRY_ENDED,
    SOURCE_CONNECTED,
    SOURCE_DISCONNECTED,
    SOURCE_FORMAT,
    MEDIA_STATE,
    MEDIA_ACK,
    MEDIA_CHANGED,
    TARGET_CONNECTION,
    TARGET_BUTTON,
    TARGET_VOLUME,
    TARGET_SUBSCRIBE,
} event_kind_t;

typedef struct headset_event
{
    event_kind_t kind;
    bt_headset_device_t peer;
    uint32_t value;
    uint8_t detail;
} headset_event_t;

typedef struct headset_worker
{
    bt_headset_link_t link;
    bool route_active;
    bool forget;
    uint32_t bond_retry_at;
    uint32_t inquiry_deadline;
    uint32_t cancel_due;
    uint8_t cancel_attempts;
    bool await_start;
    bt_headset_media_t media;
    bool pause_pending;
    uint32_t pause_retry_at;
    bool volume_subscribed;
    uint8_t remote_volume;
    uint8_t channels;
    uint32_t rate;
} headset_worker_t;

static headset_worker_t s_worker;
static bt_headset_status_t s_public;
static StaticQueue_t s_queue_buffer;
static uint8_t s_storage[QUEUE_DEPTH * sizeof(headset_event_t)];
static QueueHandle_t s_queue;
static StaticEventGroup_t s_event_buffer;
static EventGroupHandle_t s_events;
static StaticSemaphore_t s_lock_buffer;
static SemaphoreHandle_t s_lock;
static atomic_bool s_enabled;
static atomic_bool s_busy;
static bool s_pairing;
static profile_state_t s_task;
static profile_state_t s_source;
static profile_state_t s_target;
/* Only one inquiry and one source peer can be active. Keep their final
 * states if the worker is blocked and the callback queue fills. */
static bool s_inquiry_ended;
static bool s_link_pending;
static headset_event_t s_link_event;
static esp_err_t s_reset_result;
static bt_headset_address_t s_removing;
static esp_bt_status_t s_removed_status;

static uint32_t _now(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static bool _due(uint32_t deadline)
{
    return (int32_t)(_now() - deadline) >= 0;
}

static void _publish(void)
{
    bt_headset_status_t *status = &s_worker.link.status;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    status->generation = s_public.generation + 1U;
    s_public = *status;
    s_pairing = s_worker.link.opening;
    xSemaphoreGive(s_lock);
    atomic_store(&s_busy, status->scanning || status->state != BT_HEADSET_IDLE);
    event_bus_publish_ex(BT_HEADSET_MSG, 0, NULL, 0, EVENT_BUS_PUBLISH_FLAG_UI_LATEST, NULL);
}

esp_err_t bt_headset_get_status(bt_headset_status_t *status)
{
    if (!status)
    {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_lock)
    {
        memset(status, 0, sizeof(*status));
        return ESP_OK;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *status = s_public;
    xSemaphoreGive(s_lock);
    return ESP_OK;
}

bool bt_headset_is_busy(void)
{
    return atomic_load(&s_busy);
}

static esp_err_t _submit(event_kind_t kind, const bt_headset_address_t *address, uint32_t value)
{
    if (!atomic_load(&s_enabled))
    {
        return ESP_ERR_INVALID_STATE;
    }
    /* A page exit and a manual disconnect must get through during inquiry. */
    const bool urgent = (kind == REQUEST_SCAN && !value) || kind == REQUEST_DISCONNECT;
    if (uxQueueSpacesAvailable(s_queue) <= (urgent ? TERMINAL_SLOTS : QUEUE_RESERVED))
    {
        return ESP_ERR_TIMEOUT;
    }
    headset_event_t event = { .kind = kind, .value = value };
    if (address)
    {
        event.peer.address = *address;
    }
    return xQueueSend(s_queue, &event, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t bt_headset_scan(bool active)
{
    return _submit(REQUEST_SCAN, NULL, active);
}

esp_err_t bt_headset_connect(const bt_headset_address_t *address)
{
    return address ? _submit(REQUEST_CONNECT, address, 0) : ESP_ERR_INVALID_ARG;
}

esp_err_t bt_headset_disconnect(void)
{
    return _submit(REQUEST_DISCONNECT, NULL, 0);
}

esp_err_t bt_headset_forget(const bt_headset_address_t *address)
{
    return address ? _submit(REQUEST_FORGET, address, 0) : ESP_ERR_INVALID_ARG;
}

void bt_headset_media_changed(void)
{
    _submit(MEDIA_CHANGED, NULL, 0);
}

static void _post(const headset_event_t *event)
{
    const bool link = event->kind == SOURCE_CONNECTED || event->kind == SOURCE_DISCONNECTED;
    if (link || event->kind == INQUIRY_ENDED)
    {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if ((link ? s_link_pending : s_inquiry_ended) || xQueueSend(s_queue, event, 0) != pdTRUE)
        {
            if (link)
            {
                s_link_event = *event;
                s_link_pending = true;
            }
            else
            {
                s_inquiry_ended = true;
            }
        }
        xSemaphoreGive(s_lock);
        return;
    }
    if (!atomic_load(&s_enabled))
    {
        return;
    }
    if ((event->kind == TARGET_BUTTON || event->kind == TARGET_VOLUME ||
            event->kind == TARGET_SUBSCRIBE) &&
            uxQueueSpacesAvailable(s_queue) <= QUEUE_RESERVED)
    {
        return;
    }
    if (xQueueSend(s_queue, event, 0) != pdTRUE)
    {
        LOG_W("profile event queue full kind=%d", event->kind);
    }
}

static void _restore_events(void)
{
    /* Append after the older callbacks as soon as a receive frees a slot. */
    static const headset_event_t ended = { .kind = INQUIRY_ENDED };
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_link_pending && xQueueSend(s_queue, &s_link_event, 0) == pdTRUE)
    {
        s_link_pending = false;
    }
    if (s_inquiry_ended && xQueueSend(s_queue, &ended, 0) == pdTRUE)
    {
        s_inquiry_ended = false;
    }
    xSemaphoreGive(s_lock);
}

static void _found(const struct disc_res_param *result)
{
    if (uxQueueSpacesAvailable(s_queue) <= QUEUE_RESERVED)
    {
        return;
    }
    headset_event_t event = { .kind = DEVICE_FOUND };
    memcpy(event.peer.address.bytes, result->bda, ESP_BD_ADDR_LEN);
    uint32_t cod = 0;
    for (int i = 0; i < result->num_prop; ++i)
    {
        const esp_bt_gap_dev_prop_t *property = &result->prop[i];
        if (!property->val || property->len <= 0)
        {
            continue;
        }
        if (property->type == ESP_BT_GAP_DEV_PROP_COD && property->len >= (int)sizeof(cod))
        {
            memcpy(&cod, property->val, sizeof(cod));
        }
        else if (property->type == ESP_BT_GAP_DEV_PROP_BDNAME)
        {
            bt_headset_set_name(&event.peer, property->val, property->len);
        }
        else if (property->type == ESP_BT_GAP_DEV_PROP_EIR)
        {
            uint8_t length;
            uint8_t *name = esp_bt_gap_resolve_eir_data(property->val, ESP_BT_EIR_TYPE_CMPL_LOCAL_NAME, &length);
            if (!name && !event.peer.name[0])
            {
                name = esp_bt_gap_resolve_eir_data(property->val, ESP_BT_EIR_TYPE_SHORT_LOCAL_NAME, &length);
            }
            if (name)
            {
                bt_headset_set_name(&event.peer, name, length);
            }
        }
    }
    /* A later name-only inquiry response may update an already filtered
     * result. A2DP Source performs remote Audio Sink SDP on connection. */
    const uint32_t minor = esp_bt_gap_get_cod_minor_dev(cod);
    event.value = esp_bt_gap_get_cod_major_dev(cod) == ESP_BT_COD_MAJOR_DEV_AV &&
                  ((esp_bt_gap_get_cod_srvc(cod) & ESP_BT_COD_SRVC_RENDERING) ||
                   minor == 1 || minor == 2 || minor == 6);
    if (event.value || (!cod && event.peer.name[0]))
    {
        _post(&event);
    }
}

static bool _selected(const uint8_t *address)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool selected = s_pairing &&
                    !memcmp(s_public.target.address.bytes, address, ESP_BD_ADDR_LEN);
    xSemaphoreGive(s_lock);
    return selected && atomic_load(&s_enabled);
}

static void _gap(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event)
    {
    case ESP_BT_GAP_DISC_RES_EVT:
        _found(&param->disc_res);
        break;
    case ESP_BT_GAP_DISC_STATE_CHANGED_EVT:
        _post(&(headset_event_t)
        {
            .kind = param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED ?
                    INQUIRY_ENDED : INQUIRY_STARTED
        });
        break;
    case ESP_BT_GAP_CFM_REQ_EVT:
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, _selected(param->cfm_req.bda));
        break;
    case ESP_BT_GAP_PIN_REQ_EVT:
    {
        esp_bt_pin_code_t pin = {0};
        esp_bt_gap_pin_reply(param->pin_req.bda, false, 0, pin);
        break;
    }
    case ESP_BT_GAP_KEY_REQ_EVT:
        esp_bt_gap_ssp_passkey_reply(param->key_req.bda, false, 0);
        break;
    case ESP_BT_GAP_REMOVE_BOND_DEV_COMPLETE_EVT:
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (!memcmp(param->remove_bond_dev_cmpl.bda, s_removing.bytes, ESP_BD_ADDR_LEN))
        {
            s_removed_status = param->remove_bond_dev_cmpl.status;
            xEventGroupSetBits(s_events, BOND_REMOVED);
        }
        xSemaphoreGive(s_lock);
        break;
    default:
        break;
    }
}

static uint32_t _sample_rate(uint8_t frequency)
{
    switch (frequency)
    {
    case ESP_A2D_SBC_CIE_SF_48K:
        return 48000;
    case ESP_A2D_SBC_CIE_SF_44K:
        return 44100;
    case ESP_A2D_SBC_CIE_SF_32K:
        return 32000;
    case ESP_A2D_SBC_CIE_SF_16K:
        return 16000;
    default:
        return 0;
    }
}

static void _source(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    headset_event_t message = {0};
    switch (event)
    {
    case ESP_A2D_PROF_STATE_EVT:
        xEventGroupSetBits(s_events, param->a2d_prof_stat.init_state == ESP_A2D_INIT_SUCCESS ?
                           SOURCE_READY : SOURCE_STOPPED);
        return;
    case ESP_A2D_CONNECTION_STATE_EVT:
        if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED)
        {
            message.kind = SOURCE_CONNECTED;
        }
        else if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED)
        {
            message.kind = SOURCE_DISCONNECTED;
            message.value = param->conn_stat.disc_rsn;
        }
        else
        {
            return;
        }
        memcpy(message.peer.address.bytes, param->conn_stat.remote_bda, ESP_BD_ADDR_LEN);
        break;
    case ESP_A2D_AUDIO_CFG_EVT:
        if (param->audio_cfg.mcc.type != ESP_A2D_MCT_SBC)
        {
            return;
        }
        message.kind = SOURCE_FORMAT;
        message.value = _sample_rate(param->audio_cfg.mcc.cie.sbc_info.samp_freq);
        message.detail = param->audio_cfg.mcc.cie.sbc_info.ch_mode == ESP_A2D_SBC_CIE_CH_MODE_MONO ? 1 : 2;
        memcpy(message.peer.address.bytes, param->audio_cfg.remote_bda, ESP_BD_ADDR_LEN);
        break;
    case ESP_A2D_AUDIO_STATE_EVT:
        message.kind = MEDIA_STATE;
        message.value = param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED;
        memcpy(message.peer.address.bytes, param->audio_stat.remote_bda, ESP_BD_ADDR_LEN);
        break;
    case ESP_A2D_MEDIA_CTRL_ACK_EVT:
        message.kind = MEDIA_ACK;
        message.value = param->media_ctrl_stat.cmd;
        message.detail = param->media_ctrl_stat.status;
        break;
    default:
        return;
    }
    _post(&message);
}

static void _target(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    headset_event_t message = {0};
    switch (event)
    {
    case ESP_AVRC_TG_PROF_STATE_EVT:
        if (param->avrc_tg_init_stat.state == ESP_AVRC_INIT_SUCCESS ||
                param->avrc_tg_init_stat.state == ESP_AVRC_INIT_ALREADY)
        {
            xEventGroupSetBits(s_events, TARGET_READY);
        }
        else if (param->avrc_tg_init_stat.state == ESP_AVRC_DEINIT_SUCCESS ||
                 param->avrc_tg_init_stat.state == ESP_AVRC_DEINIT_ALREADY)
        {
            xEventGroupSetBits(s_events, TARGET_STOPPED);
        }
        return;
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
        message.kind = TARGET_CONNECTION;
        message.value = param->conn_stat.connected;
        memcpy(message.peer.address.bytes, param->conn_stat.remote_bda, ESP_BD_ADDR_LEN);
        break;
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT:
        if (param->psth_cmd.key_state != ESP_AVRC_PT_CMD_STATE_PRESSED)
        {
            return;
        }
        message.kind = TARGET_BUTTON;
        message.value = param->psth_cmd.key_code;
        break;
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
        message.kind = TARGET_VOLUME;
        message.value = param->set_abs_vol.volume;
        break;
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
        if (param->reg_ntf.event_id != ESP_AVRC_RN_VOLUME_CHANGE)
        {
            return;
        }
        message.kind = TARGET_SUBSCRIBE;
        break;
    default:
        return;
    }
    _post(&message);
}

static esp_err_t _wait(EventBits_t bit)
{
    EventBits_t done = xEventGroupWaitBits(s_events, bit, pdTRUE, pdTRUE, pdMS_TO_TICKS(PROFILE_TIMEOUT_MS));
    return done & bit ? ESP_OK : ESP_ERR_TIMEOUT;
}

static esp_err_t _remove_bond(const bt_headset_address_t *address)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_removing = *address;
    xEventGroupClearBits(s_events, BOND_REMOVED);
    xSemaphoreGive(s_lock);
    esp_err_t result = esp_bt_gap_remove_bond_device(s_removing.bytes);
    if (result == ESP_OK)
    {
        result = _wait(BOND_REMOVED);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        if (result == ESP_OK && s_removed_status != ESP_BT_STATUS_SUCCESS)
        {
            result = ESP_FAIL;
        }
        xSemaphoreGive(s_lock);
    }
    return result;
}

static esp_err_t _sync_bonds(bool recover)
{
    bt_headset_status_t *status = &s_worker.link.status;
    esp_bd_addr_t bonds[CONFIG_BT_SMP_MAX_BONDS];
    int count = esp_bt_gap_get_bond_device_num();
    if (count < 0 || count > CONFIG_BT_SMP_MAX_BONDS)
    {
        return ESP_ERR_INVALID_SIZE;
    }
    if (count)
    {
        ESP_RETURN_ON_ERROR(esp_bt_gap_get_bond_device_list(&count, bonds), DBG_TAG, "list classic bonds");
    }
    for (int i = 0; i < count; ++i)
    {
        bt_headset_address_t address;
        memcpy(address.bytes, bonds[i], ESP_BD_ADDR_LEN);
        if (recover)
        {
            /* Broken MRU metadata must not block the phone or retire valid
             * link keys. Display the bonded peers by address until resaved. */
            if (status->saved_count < BT_HEADSET_SAVED_MAX)
            {
                status->saved[status->saved_count++] = (bt_headset_device_t)
                {
                    .address = address
                };
            }
            continue;
        }
        if (status->state != BT_HEADSET_IDLE && bt_headset_address_equal(&status->target.address, &address))
        {
            continue;
        }
        if (bt_headset_find(status->saved, status->saved_count, &address) < 0)
        {
            ESP_RETURN_ON_ERROR(_remove_bond(&address), DBG_TAG, "retire headset bond");
        }
    }
    return ESP_OK;
}

/* The committed MRU is the durable list of keys to keep. Until the
 * sweep succeeds, a rediscovered peer could still reuse its retired key. */
static esp_err_t _prune_bonds(void)
{
    const esp_err_t result = _sync_bonds(false);
    s_worker.link.status.bond_cleanup_pending = result != ESP_OK;
    if (result != ESP_OK)
    {
        s_worker.bond_retry_at = _now() + BOND_RETRY_MS;
    }
    return result;
}

static esp_err_t _load_history(void)
{
    bt_headset_status_t *status = &s_worker.link.status;
    size_t size = sizeof(status->saved);
    esp_err_t result = nv_storage_get_blob(SAVED_KEY, status->saved, &size);
    if (result == ESP_ERR_NVS_INVALID_LENGTH ||
            (result == ESP_OK && (size > sizeof(status->saved) || size % sizeof(status->saved[0]))))
    {
        LOG_W("invalid headset history, recovering bonded addresses");
        return _sync_bonds(true);
    }
    if (result == ESP_OK)
    {
        status->saved_count = size / sizeof(status->saved[0]);
        for (unsigned i = 0; i < status->saved_count; ++i)
        {
            status->saved[i].name[BT_HEADSET_NAME_BYTES - 1] = 0;
        }
    }
    else if (result != ESP_ERR_NVS_NOT_FOUND)
    {
        return result;
    }
    /* A power loss after saving the list may leave a retired link key. */
    status->last_error = _prune_bonds();
    return ESP_OK;
}

static esp_err_t _save_history(bool prune)
{
    bt_headset_status_t *status = &s_worker.link.status;
    esp_err_t result;
    if (status->saved_count)
    {
        result = nv_storage_set_blob(SAVED_KEY, status->saved, status->saved_count * sizeof(status->saved[0]));
    }
    else
    {
        result = nv_storage_erase_key(SAVED_KEY);
        if (result == ESP_ERR_NVS_NOT_FOUND)
        {
            result = ESP_OK;
        }
    }
    if (result != ESP_OK)
    {
        /* This worker is the only publisher. Restore the last committed lists
         * before publishing the new connection state or retiring any key. */
        status->saved_count = s_public.saved_count;
        memcpy(status->saved, s_public.saved, sizeof(status->saved));
        status->nearby_count = s_public.nearby_count;
        memcpy(status->nearby, s_public.nearby, sizeof(status->nearby));
        return result;
    }
    return prune ? _prune_bonds() : ESP_OK;
}

static esp_err_t _reset_history(void)
{
    bt_headset_status_t *status = &s_worker.link.status;
    status->saved_count = 0;
    memset(status->saved, 0, sizeof(status->saved));
    ESP_RETURN_ON_ERROR(_save_history(true), DBG_TAG, "reset headset bonds");
    return esp_bt_gap_get_bond_device_num() ? ESP_FAIL : ESP_OK;
}

static void _forget(const bt_headset_address_t *address)
{
    bt_headset_status_t *status = &s_worker.link.status;
    if (bt_headset_remove(status, address))
    {
        status->last_error = _save_history(true);
    }
}

static void _set_volume(uint8_t volume)
{
    audio_service_set_volume_persisted(volume);
    audio_service_set_mute(false);
}

static void _pause_player(void)
{
    const esp_err_t result = music_service_set_paused(true);
    s_worker.pause_pending = result != ESP_OK && s_worker.media.paused_request;
    if (s_worker.pause_pending)
    {
        s_worker.pause_retry_at = _now() + 250U;
    }
}

static void _button(uint8_t key)
{
    uint8_t volume;
    bool muted;
    switch (key)
    {
    case ESP_AVRC_PT_CMD_PLAY:
        if (music_service_set_paused(false) == ESP_OK)
        {
            s_worker.media.paused_request = 0;
            s_worker.pause_pending = false;
        }
        break;
    case ESP_AVRC_PT_CMD_STOP:
    case ESP_AVRC_PT_CMD_PAUSE:
        s_worker.media.paused_request = bt_headset_audio_request_id();
        _pause_player();
        break;
    case ESP_AVRC_PT_CMD_FORWARD:
        music_service_next();
        break;
    case ESP_AVRC_PT_CMD_BACKWARD:
        music_service_prev();
        break;
    case ESP_AVRC_PT_CMD_VOL_UP:
    case ESP_AVRC_PT_CMD_VOL_DOWN:
        if (audio_service_get_volume(&volume) == ESP_OK)
        {
            int adjusted = volume + (key == ESP_AVRC_PT_CMD_VOL_UP ? 5 : -5);
            _set_volume(adjusted > 100 ? 100 : adjusted < 0 ? 0 : adjusted);
        }
        break;
    case ESP_AVRC_PT_CMD_MUTE:
        if (audio_service_get_mute(&muted) == ESP_OK)
        {
            audio_service_set_mute(!muted);
        }
        break;
    default:
        break;
    }
}

static void _volume(bool subscribe)
{
    uint8_t percent;
    bool muted;
    if (!s_worker.link.status.avrcp || (!subscribe && !s_worker.volume_subscribed) ||
            audio_service_get_volume(&percent) != ESP_OK || audio_service_get_mute(&muted) != ESP_OK)
    {
        return;
    }
    esp_avrc_rn_param_t response = { .volume = muted ? 0 : (percent * 127U + 50U) / 100U };
    if (subscribe || response.volume != s_worker.remote_volume)
    {
        esp_avrc_rn_rsp_t type = subscribe ? ESP_AVRC_RN_RSP_INTERIM : ESP_AVRC_RN_RSP_CHANGED;
        if (esp_avrc_tg_send_rn_rsp(ESP_AVRC_RN_VOLUME_CHANGE, type, &response) == ESP_OK)
        {
            s_worker.volume_subscribed = subscribe;
            s_worker.remote_volume = response.volume;
        }
    }
}

static void _release_route(void)
{
    if (s_worker.route_active)
    {
        music_service_set_output(NULL);
        bt_headset_audio_configure(0, 0);
        s_worker.route_active = false;
    }
    s_worker.media = (bt_headset_media_t)
    {
        0
    };
    s_worker.volume_subscribed = false;
    s_worker.pause_pending = false;
}

static void _cancel_discovery(void)
{
    if (!s_worker.link.status.scanning || s_worker.cancel_attempts >= CANCEL_ATTEMPTS ||
            (s_worker.cancel_attempts && !_due(s_worker.cancel_due)))
    {
        return;
    }
    ++s_worker.cancel_attempts;
    const esp_err_t result = esp_bt_gap_cancel_discovery();
    s_worker.cancel_due = _now() + (result == ESP_OK ? CANCEL_RETRY_MS : 100U);
}

static void _discovery_poll(void)
{
    bt_headset_status_t *status = &s_worker.link.status;
    if (!status->scanning || !_due(s_worker.cancel_attempts ? s_worker.cancel_due : s_worker.inquiry_deadline))
    {
        return;
    }
    if (s_worker.cancel_attempts < CANCEL_ATTEMPTS)
    {
        _cancel_discovery();
        return;
    }
    /* GAP marks inquiry stopped before remote name resolution completes.
     * Give cancellation its own grace period before consulting that flag. */
    esp_bt_gap_profile_status_t gap;
    if (!_due(s_worker.inquiry_deadline) &&
            (esp_bt_gap_get_profile_status(&gap) != ESP_OK || gap.disc_stat != ESP_BT_GAP_DISCOVERY_STOPPED))
    {
        s_worker.cancel_due = s_worker.inquiry_deadline;
        return;
    }
    status->scanning = false;
    status->last_error = ESP_ERR_TIMEOUT;
    s_worker.await_start = true;
    _publish();
}

static void _idle(void)
{
    bt_headset_status_t *status = &s_worker.link.status;
    if (s_worker.forget)
    {
        _forget(&status->target.address);
        s_worker.forget = false;
    }
    else if (status->enabled &&
             bt_headset_find(status->saved, status->saved_count, &status->target.address) < 0)
    {
        /* SSP can complete even if the subsequent A2DP open fails. */
        const esp_err_t result = _prune_bonds();
        if (result != ESP_OK)
        {
            status->last_error = result;
        }
    }
    if (status->last_error == ESP_OK)
    {
        memset(&status->target, 0, sizeof(status->target));
    }
    _publish();
}

static void _lost(bool abnormal)
{
    _release_route();
    bt_headset_link_lost(&s_worker.link, abnormal, _now());
    if (s_worker.link.status.state == BT_HEADSET_IDLE)
    {
        _idle();
        return;
    }
    _cancel_discovery();
    _publish();
}

static void _disconnect(bool forget)
{
    bt_headset_status_t *status = &s_worker.link.status;
    if (status->state == BT_HEADSET_IDLE)
    {
        return;
    }
    s_worker.forget |= forget;
    _release_route();
    const bool close = bt_headset_link_cancel(&s_worker.link, _now());
    if (status->state == BT_HEADSET_IDLE)
    {
        _idle();
        return;
    }
    _publish();
    if (close)
    {
        esp_a2d_source_disconnect(status->target.address.bytes);
    }
}

static void _connection_poll(void)
{
    bt_headset_status_t *status = &s_worker.link.status;
    switch (bt_headset_link_poll(&s_worker.link, _now()))
    {
    case BT_HEADSET_OPEN:
        s_worker.rate = 44100;
        s_worker.channels = 2;
        _publish();
        if (esp_a2d_source_connect(status->target.address.bytes) != ESP_OK)
        {
            _lost(false);
        }
        break;
    case BT_HEADSET_CLOSE:
        _publish();
        esp_a2d_source_disconnect(status->target.address.bytes);
        break;
    case BT_HEADSET_EXPIRED:
        _idle();
        break;
    case BT_HEADSET_WAIT:
        break;
    }
}

static void _connected(void)
{
    bt_headset_status_t *status = &s_worker.link.status;
    const bool overflow = bt_headset_remember(status, &status->target);
    status->last_error = _save_history(overflow);
    bt_headset_audio_configure(s_worker.rate, s_worker.channels);
    music_service_set_output(&bt_headset_output);
    s_worker.route_active = true;
    _publish();
}

static void _handle(const headset_event_t *event)
{
    bt_headset_status_t *status = &s_worker.link.status;
    const bool selected = status->state != BT_HEADSET_IDLE &&
                          bt_headset_address_equal(&status->target.address, &event->peer.address);
    switch (event->kind)
    {
    case REQUEST_SCAN:
        if (!event->value)
        {
            _cancel_discovery();
        }
        else if (!status->scanning && (status->state == BT_HEADSET_IDLE || status->state == BT_HEADSET_CONNECTED))
        {
            status->nearby_count = 0;
            status->last_error = esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, INQUIRY_LENGTH, 0);
            status->scanning = status->last_error == ESP_OK;
            s_worker.inquiry_deadline = _now() + INQUIRY_TIMEOUT_MS;
            s_worker.cancel_attempts = 0;
            _publish();
        }
        break;
    case INQUIRY_STARTED:
        if (status->scanning)
        {
            s_worker.await_start = false;
        }
        break;
    case INQUIRY_ENDED:
        /* A timed-out inquiry can still report STOPPED before the next STARTED. */
        if (status->scanning && !s_worker.await_start)
        {
            status->scanning = false;
            s_worker.await_start = s_worker.cancel_attempts > 1;
            _publish();
        }
        break;
    case DEVICE_FOUND:
        if (status->scanning && (event->value ||
                                 bt_headset_find(status->nearby, status->nearby_count, &event->peer.address) >= 0) &&
                bt_headset_discover(status, &event->peer))
        {
            _publish();
        }
        break;
    case REQUEST_CONNECT:
        if (status->state == BT_HEADSET_IDLE && status->bond_cleanup_pending)
        {
            status->last_error = _prune_bonds();
        }
        if (bt_headset_link_select(&s_worker.link, &event->peer.address, _now()))
        {
            _cancel_discovery();
            _publish();
        }
        else
        {
            status->last_error = ESP_ERR_INVALID_STATE;
            _publish();
        }
        break;
    case REQUEST_DISCONNECT:
        _disconnect(false);
        break;
    case REQUEST_FORGET:
        if (selected)
        {
            _disconnect(true);
        }
        else
        {
            _forget(&event->peer.address);
            _publish();
        }
        break;
    case SOURCE_CONNECTED:
        if (bt_headset_link_connected(&s_worker.link, &event->peer.address))
        {
            _connected();
        }
        else if (!selected || status->state != BT_HEADSET_CONNECTED)
        {
            esp_a2d_source_disconnect((uint8_t *)event->peer.address.bytes);
        }
        break;
    case SOURCE_DISCONNECTED:
        if (selected && (s_worker.link.opening || status->state == BT_HEADSET_CONNECTED ||
                         status->state == BT_HEADSET_DISCONNECTING))
        {
            _lost(event->value == ESP_A2D_DISC_RSN_ABNORMAL);
        }
        break;
    case SOURCE_FORMAT:
        if (selected && (s_worker.link.opening || status->state == BT_HEADSET_CONNECTED) &&
                event->value && (s_worker.rate != event->value || s_worker.channels != event->detail))
        {
            s_worker.rate = event->value;
            s_worker.channels = event->detail;
            if (s_worker.route_active)
            {
                /* A codec reconfiguration keeps the stream playing. */
                bt_headset_audio_configure(s_worker.rate, s_worker.channels);
                music_service_set_output(&bt_headset_output);
            }
        }
        break;
    case MEDIA_ACK:
        bt_headset_media_ack(&s_worker.media, event->value, event->detail,
                             bt_headset_audio_request_id(), _now());
        break;
    case MEDIA_STATE:
        if (selected && status->state == BT_HEADSET_CONNECTED &&
                bt_headset_media_state(&s_worker.media, event->value, bt_headset_audio_request_id()) &&
                s_worker.media.paused_request)
        {
            _pause_player();
        }
        break;
    case MEDIA_CHANGED:
        break; /* Wake the worker to reconcile the PCM lease and volume. */
    case TARGET_CONNECTION:
        if (selected && (s_worker.link.opening || status->state == BT_HEADSET_CONNECTED))
        {
            status->avrcp = event->value;
            s_worker.volume_subscribed = false;
            _publish();
        }
        break;
    case TARGET_BUTTON:
        if (status->state == BT_HEADSET_CONNECTED && status->avrcp)
        {
            _button(event->value);
        }
        break;
    case TARGET_VOLUME:
        if (status->state == BT_HEADSET_CONNECTED && status->avrcp && event->value <= 127)
        {
            _set_volume((event->value * 100U + 63U) / 127U);
        }
        break;
    case TARGET_SUBSCRIBE:
        _volume(true);
        break;
    case REQUEST_RESET:
        /* Factory reset starts the host behind the startup gate. */
        s_reset_result = _reset_history();
        _publish();
        xEventGroupSetBits(s_events, RESET_DONE);
        break;
    case REQUEST_STOP:
        break;
    }
}

static void _media_poll(void)
{
    const uint32_t request = bt_headset_audio_request_id();
    if (bt_headset_media_poll(&s_worker.media, request, _now()))
    {
        s_worker.media.paused_request = request;
        _pause_player();
        s_worker.link.status.last_error = ESP_ERR_TIMEOUT;
        _publish();
    }
    else if (!s_worker.media.paused_request)
    {
        s_worker.pause_pending = false;
    }
    else if (s_worker.pause_pending && _due(s_worker.pause_retry_at))
    {
        _pause_player();
    }
}

static void _task(void *arg)
{
    (void)arg;
    bt_headset_status_t *status = &s_worker.link.status;
    headset_event_t event;
    uint32_t stop_deadline = 0;
    for (;;)
    {
        const bool idle = status->enabled && status->state == BT_HEADSET_IDLE && !status->scanning &&
                          !status->bond_cleanup_pending;
        const bool received = xQueueReceive(s_queue, &event, idle ? portMAX_DELAY : pdMS_TO_TICKS(100)) == pdTRUE;
        _restore_events();
        if (received)
        {
            if (event.kind == REQUEST_STOP)
            {
                status->enabled = false;
                stop_deadline = _now() + 4000U;
                _cancel_discovery();
                _disconnect(false);
            }
            else if (status->enabled || event.kind == SOURCE_DISCONNECTED ||
                     event.kind == SOURCE_CONNECTED || event.kind == INQUIRY_ENDED)
            {
                _handle(&event);
            }
        }
        _discovery_poll();
        if (!status->enabled)
        {
            if ((!status->scanning && status->state == BT_HEADSET_IDLE) || _due(stop_deadline))
            {
                break;
            }
            continue;
        }
        _connection_poll();
        if (status->state == BT_HEADSET_IDLE && status->bond_cleanup_pending &&
                _due(s_worker.bond_retry_at))
        {
            status->last_error = _prune_bonds();
            if (status->last_error == ESP_OK)
            {
                _publish();
            }
        }
        if (status->state == BT_HEADSET_CONNECTED)
        {
            _media_poll();
        }
        _volume(false);
    }
    status->scanning = false;
    status->nearby_count = 0;
    bt_headset_link_lost(&s_worker.link, false, _now());
    _idle();
    xEventGroupSetBits(s_events, WORKER_STOPPED);
    vTaskDelete(NULL);
}

static esp_err_t _target_start(void)
{
    ESP_RETURN_ON_ERROR(esp_avrc_tg_register_callback(_target), DBG_TAG, "AVRCP TG register");
    ESP_RETURN_ON_ERROR(esp_avrc_tg_init(), DBG_TAG, "AVRCP TG init");
    s_target = PROFILE_STARTING;
    ESP_RETURN_ON_ERROR(_wait(TARGET_READY), DBG_TAG, "AVRCP TG ready");
    s_target = PROFILE_READY;
    static const esp_avrc_pt_cmd_t keys[] =
    {
        ESP_AVRC_PT_CMD_PLAY, ESP_AVRC_PT_CMD_PAUSE, ESP_AVRC_PT_CMD_STOP,
        ESP_AVRC_PT_CMD_FORWARD, ESP_AVRC_PT_CMD_BACKWARD, ESP_AVRC_PT_CMD_VOL_UP,
        ESP_AVRC_PT_CMD_VOL_DOWN, ESP_AVRC_PT_CMD_MUTE,
    };
    esp_avrc_psth_bit_mask_t mask = {0};
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
    {
        esp_avrc_psth_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &mask, keys[i]);
    }
    ESP_RETURN_ON_ERROR(esp_avrc_tg_set_psth_cmd_filter(ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD, &mask),
                        DBG_TAG, "AVRCP TG pass-through");
    esp_avrc_rn_evt_cap_mask_t events = {0};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &events, ESP_AVRC_RN_VOLUME_CHANGE);
    return esp_avrc_tg_set_rn_evt_cap(&events);
}

esp_err_t bt_headset_host_start(void)
{
    if (!s_lock)
    {
        s_lock = xSemaphoreCreateMutexStatic(&s_lock_buffer);
        s_events = xEventGroupCreateStatic(&s_event_buffer);
        s_queue = xQueueCreateStatic(QUEUE_DEPTH, sizeof(headset_event_t), s_storage, &s_queue_buffer);
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    xQueueReset(s_queue);
    s_link_pending = false;
    s_inquiry_ended = false;
    xSemaphoreGive(s_lock);
    xEventGroupClearBits(s_events, TARGET_READY | SOURCE_READY | TARGET_STOPPED | SOURCE_STOPPED |
                         WORKER_STOPPED | RESET_DONE | BOND_REMOVED);
    memset(&s_worker, 0, sizeof(s_worker));
    bt_headset_audio_configure(0, 0);
    ESP_RETURN_ON_ERROR(esp_bt_gap_register_callback(_gap), DBG_TAG, "GAP register");
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_device_name("Mosaico"), DBG_TAG, "classic name");
    uint8_t capability = ESP_BT_IO_CAP_NONE;
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_security_param(ESP_BT_SP_IOCAP_MODE, &capability, sizeof(capability)),
                        DBG_TAG, "SSP");
    ESP_RETURN_ON_ERROR(esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE),
                        DBG_TAG, "classic visibility");
    ESP_RETURN_ON_ERROR(_target_start(), DBG_TAG, "AVRCP TG start");
    ESP_RETURN_ON_ERROR(esp_a2d_register_callback(_source), DBG_TAG, "A2DP register");
    ESP_RETURN_ON_ERROR(esp_a2d_source_init(), DBG_TAG, "A2DP source init");
    s_source = PROFILE_STARTING;
    ESP_RETURN_ON_ERROR(_wait(SOURCE_READY), DBG_TAG, "A2DP source ready");
    s_source = PROFILE_READY;
    ESP_RETURN_ON_ERROR(esp_a2d_source_register_data_callback(bt_headset_audio_read), DBG_TAG, "PCM callback");
    ESP_RETURN_ON_ERROR(_load_history(), DBG_TAG, "headset history");
    s_worker.link.status.enabled = true;
    if (xTaskCreatePinnedToCore(_task, "bt_headset", 6144, NULL, 5, NULL,
                                CONFIG_BT_BLUEDROID_PINNED_TO_CORE) != pdPASS)
    {
        return ESP_ERR_NO_MEM;
    }
    s_task = PROFILE_READY;
    _publish();
    atomic_store(&s_enabled, true);
    return ESP_OK;
}

esp_err_t bt_headset_host_stop(void)
{
    atomic_store(&s_enabled, false);
    if (s_task == PROFILE_READY)
    {
        const headset_event_t stop = { .kind = REQUEST_STOP };
        if (xQueueSendToFront(s_queue, &stop, pdMS_TO_TICKS(500)) != pdTRUE)
        {
            return ESP_ERR_TIMEOUT;
        }
        s_task = PROFILE_STOPPING;
    }
    if (s_task == PROFILE_STOPPING)
    {
        ESP_RETURN_ON_ERROR(_wait(WORKER_STOPPED), DBG_TAG, "headset worker");
        s_task = PROFILE_OFF;
    }
    if (s_target == PROFILE_STARTING || s_target == PROFILE_READY)
    {
        ESP_RETURN_ON_ERROR(esp_avrc_tg_deinit(), DBG_TAG, "AVRCP TG deinit");
        s_target = PROFILE_STOPPING;
    }
    if (s_target == PROFILE_STOPPING)
    {
        ESP_RETURN_ON_ERROR(_wait(TARGET_STOPPED), DBG_TAG, "AVRCP TG stop");
        s_target = PROFILE_OFF;
    }
    if (s_source == PROFILE_STARTING)
    {
        /* The AVRCP stop completion fences the earlier BTC init request.
         * A failed media startup leaves no source to deinitialize. */
        esp_a2d_profile_status_t profile;
        ESP_RETURN_ON_ERROR(esp_a2d_get_profile_status(&profile), DBG_TAG, "A2DP source status");
        s_source = profile.a2d_src_inited ? PROFILE_READY : PROFILE_OFF;
    }
    if (s_source == PROFILE_READY)
    {
        ESP_RETURN_ON_ERROR(esp_a2d_source_deinit(), DBG_TAG, "A2DP source deinit");
        s_source = PROFILE_STOPPING;
    }
    if (s_source == PROFILE_STOPPING)
    {
        ESP_RETURN_ON_ERROR(_wait(SOURCE_STOPPED), DBG_TAG, "A2DP source stop");
        s_source = PROFILE_OFF;
    }
    return ESP_OK;
}

esp_err_t bt_headset_host_reset(void)
{
    ESP_RETURN_ON_ERROR(_submit(REQUEST_RESET, NULL, 0), DBG_TAG, "classic reset");
    ESP_RETURN_ON_ERROR(_wait(RESET_DONE), DBG_TAG, "classic reset completion");
    return s_reset_result;
}
