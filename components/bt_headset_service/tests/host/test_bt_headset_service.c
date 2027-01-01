#include <assert.h>
#include <stdatomic.h>
#include <string.h>

#include "bt_headset_audio.h"
#include "bt_headset_host.h"
#include "bt_headset_service.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "esp_gap_bt_api.h"
#include "esp_timer.h"
#include "freertos/event_groups.h"
#include "host_freertos.h"
#include "music_service.h"
#include "nv_storage.h"

#define WAIT_FOR(condition) do { \
    for (unsigned i = 0; i < 1500 && !(condition); ++i) vTaskDelay(1); \
    assert(condition); \
} while (0)

static StaticTask_t s_worker;
static esp_bt_gap_cb_t s_gap;
static esp_a2d_cb_t s_source;
static esp_avrc_tg_cb_t s_target;
static bt_headset_address_t s_peer = { .bytes = {1, 2, 3, 4, 5, 6} };
static atomic_uint s_now;
static atomic_uint s_cancels;
static atomic_uint s_opens;
static atomic_uint s_starts;
static atomic_uint s_pauses;
static atomic_uint s_request;
static atomic_bool s_routed;
static atomic_bool s_fail_save = true;
static atomic_bool s_fail_erase;
static bool s_no_init_callback;
static bool s_initialized;
static bool s_late_stop;
static bool s_skip_wait;
static unsigned s_stops;

int64_t esp_timer_get_time(void)
{
    return atomic_load(&s_now) * 1000LL;
}

BaseType_t xTaskCreatePinnedToCore(void (*entry)(void *), const char *name, uint32_t size, void *ctx,
                                   UBaseType_t priority, TaskHandle_t *out, BaseType_t core)
{
    assert(!out);
    return xTaskCreateStaticPinnedToCore(entry, name, size, ctx, priority, NULL, &s_worker, core) ?
           pdPASS : pdFAIL;
}

EventBits_t xEventGroupWaitBits(EventGroupHandle_t group, EventBits_t bits, BaseType_t clear,
                                BaseType_t all, TickType_t timeout)
{
    assert(clear && all && timeout);
    if (s_skip_wait)
    {
        s_skip_wait = false;
        return 0;
    }
    WAIT_FOR((atomic_load(group) & bits) == bits);
    return xEventGroupClearBits(group, bits);
}

esp_err_t event_bus_publish_ex(event_bus_msg_id_t id, uint32_t type, const void *data, size_t size,
                               uint32_t flags, event_bus_publish_report_t *report)
{
    assert(id == BT_HEADSET_MSG && !type && !data && !size && flags && !report);
    return ESP_OK;
}

esp_err_t nv_storage_get_blob(const char *key, void *data, size_t *size)
{
    assert(!strcmp(key, "bt.headsets") && data && *size);
    return ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nv_storage_set_blob(const char *key, const void *data, size_t size)
{
    assert(!strcmp(key, "bt.headsets") && data && size);
    return s_fail_save ? ESP_FAIL : ESP_OK;
}

esp_err_t nv_storage_erase_key(const char *key)
{
    assert(key);
    return s_fail_erase ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_bt_gap_register_callback(esp_bt_gap_cb_t callback)
{
    s_gap = callback;
    return ESP_OK;
}

esp_err_t esp_a2d_register_callback(esp_a2d_cb_t callback)
{
    s_source = callback;
    return ESP_OK;
}

esp_err_t esp_avrc_tg_register_callback(esp_avrc_tg_cb_t callback)
{
    s_target = callback;
    return ESP_OK;
}

esp_err_t esp_bt_gap_set_device_name(const char *name)
{
    assert(name);
    return ESP_OK;
}

esp_err_t esp_bt_gap_set_scan_mode(esp_bt_connection_mode_t mode, esp_bt_discovery_mode_t discovery)
{
    assert(mode == ESP_BT_NON_CONNECTABLE && discovery == ESP_BT_NON_DISCOVERABLE);
    return ESP_OK;
}

esp_err_t esp_bt_gap_set_security_param(esp_bt_sp_param_t type, void *value, uint8_t size)
{
    assert(type == ESP_BT_SP_IOCAP_MODE && size == 1 && *(uint8_t *)value == ESP_BT_IO_CAP_NONE);
    return ESP_OK;
}

esp_err_t esp_avrc_tg_init(void)
{
    esp_avrc_tg_cb_param_t param = { .avrc_tg_init_stat.state = ESP_AVRC_INIT_SUCCESS };
    s_target(ESP_AVRC_TG_PROF_STATE_EVT, &param);
    return ESP_OK;
}

esp_err_t esp_avrc_tg_deinit(void)
{
    esp_avrc_tg_cb_param_t param = { .avrc_tg_init_stat.state = ESP_AVRC_DEINIT_SUCCESS };
    s_target(ESP_AVRC_TG_PROF_STATE_EVT, &param);
    return ESP_OK;
}

static void _source_complete(esp_a2d_init_state_t state)
{
    esp_a2d_cb_param_t param = { .a2d_prof_stat.init_state = state };
    s_initialized = state == ESP_A2D_INIT_SUCCESS;
    s_source(ESP_A2D_PROF_STATE_EVT, &param);
}

esp_err_t esp_a2d_source_init(void)
{
    s_skip_wait = s_no_init_callback;
    if (!s_no_init_callback)
    {
        _source_complete(ESP_A2D_INIT_SUCCESS);
    }
    return ESP_OK;
}

esp_err_t esp_a2d_get_profile_status(esp_a2d_profile_status_t *profile)
{
    profile->a2d_src_inited = s_initialized;
    return ESP_OK;
}

esp_err_t esp_a2d_source_deinit(void)
{
    ++s_stops;
    if (!s_initialized)
    {
        return ESP_ERR_INVALID_STATE;
    }
    s_skip_wait = s_late_stop;
    if (!s_late_stop)
    {
        _source_complete(ESP_A2D_DEINIT_SUCCESS);
    }
    return ESP_OK;
}

esp_err_t esp_a2d_source_register_data_callback(esp_a2d_source_data_cb_t callback)
{
    assert(callback == bt_headset_audio_read);
    return ESP_OK;
}

bool esp_avrc_psth_bit_mask_operation(esp_avrc_bit_mask_op_t op, esp_avrc_psth_bit_mask_t *mask,
                                      esp_avrc_pt_cmd_t cmd)
{
    assert(op == ESP_AVRC_BIT_MASK_OP_SET && mask && cmd);
    return true;
}

bool esp_avrc_rn_evt_bit_mask_operation(esp_avrc_bit_mask_op_t op, esp_avrc_rn_evt_cap_mask_t *mask,
                                        esp_avrc_rn_event_ids_t id)
{
    assert(op == ESP_AVRC_BIT_MASK_OP_SET && mask && id == ESP_AVRC_RN_VOLUME_CHANGE);
    return true;
}

esp_err_t esp_avrc_tg_set_rn_evt_cap(const esp_avrc_rn_evt_cap_mask_t *mask)
{
    assert(mask);
    return ESP_OK;
}

esp_err_t esp_avrc_tg_set_psth_cmd_filter(esp_avrc_psth_filter_t filter, const esp_avrc_psth_bit_mask_t *mask)
{
    assert(filter == ESP_AVRC_PSTH_FILTER_SUPPORTED_CMD && mask);
    return ESP_OK;
}

esp_err_t esp_avrc_tg_send_rn_rsp(esp_avrc_rn_event_ids_t id, esp_avrc_rn_rsp_t type, esp_avrc_rn_param_t *param)
{
    assert(id == ESP_AVRC_RN_VOLUME_CHANGE && type == ESP_AVRC_RN_RSP_INTERIM && param);
    return ESP_OK;
}

esp_err_t esp_bt_gap_start_discovery(esp_bt_inq_mode_t mode, uint8_t length, uint8_t limit)
{
    assert(mode == ESP_BT_INQ_MODE_GENERAL_INQUIRY && length && !limit);
    return ESP_OK;
}

esp_err_t esp_bt_gap_cancel_discovery(void)
{
    return ++s_cancels == 1 ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_bt_gap_get_profile_status(esp_bt_gap_profile_status_t *profile)
{
    profile->disc_stat = ESP_BT_GAP_DISCOVERY_STOPPED;
    return ESP_OK;
}

uint8_t *esp_bt_gap_resolve_eir_data(uint8_t *eir, esp_bt_eir_type_t type, uint8_t *size)
{
    assert(eir && type && size);
    return NULL;
}

esp_err_t esp_bt_gap_ssp_confirm_reply(esp_bd_addr_t peer, bool accept)
{
    assert(peer && !accept);
    return ESP_OK;
}

esp_err_t esp_bt_gap_ssp_passkey_reply(esp_bd_addr_t peer, bool accept, uint32_t key)
{
    assert(peer && !accept && !key);
    return ESP_OK;
}

esp_err_t esp_bt_gap_pin_reply(esp_bd_addr_t peer, bool accept, uint8_t length, esp_bt_pin_code_t code)
{
    assert(peer && !accept && !length && code);
    return ESP_OK;
}

int esp_bt_gap_get_bond_device_num(void)
{
    return 0;
}

esp_err_t esp_bt_gap_get_bond_device_list(int *count, esp_bd_addr_t *peers)
{
    assert(count && peers);
    return ESP_FAIL;
}

esp_err_t esp_bt_gap_remove_bond_device(esp_bd_addr_t peer)
{
    assert(peer);
    return ESP_FAIL;
}

esp_err_t esp_a2d_source_connect(esp_bd_addr_t peer)
{
    assert(!memcmp(peer, s_peer.bytes, sizeof(s_peer.bytes)));
    ++s_opens;
    return ESP_OK;
}

esp_err_t esp_a2d_source_disconnect(esp_bd_addr_t peer)
{
    assert(peer);
    return ESP_OK;
}

esp_err_t esp_a2d_media_ctrl(esp_a2d_media_ctrl_t cmd)
{
    esp_a2d_cb_param_t param = {0};
    param.media_ctrl_stat.cmd = cmd;
    param.media_ctrl_stat.status = ESP_A2D_MEDIA_CTRL_ACK_SUCCESS;
    s_source(ESP_A2D_MEDIA_CTRL_ACK_EVT, &param);
    if (cmd == ESP_A2D_MEDIA_CTRL_START)
    {
        ++s_starts;
    }
    return ESP_OK;
}

const audio_service_output_t bt_headset_output = {0};

void bt_headset_audio_configure(uint32_t rate, uint8_t channels)
{
    assert((!rate && !channels) || (rate == 44100 && channels == 2));
}

int32_t bt_headset_audio_read(uint8_t *data, int32_t length)
{
    assert(data);
    return length;
}

uint32_t bt_headset_audio_request_id(void)
{
    return s_request;
}

void music_service_set_output(const struct audio_service_output *output)
{
    s_routed = output == &bt_headset_output;
}

esp_err_t music_service_set_paused(bool paused)
{
    assert(paused);
    ++s_pauses;
    return ESP_OK;
}

esp_err_t music_service_next(void)
{
    return ESP_OK;
}

esp_err_t music_service_prev(void)
{
    return ESP_OK;
}

esp_err_t audio_service_set_volume_persisted(uint8_t percent)
{
    assert(percent <= 100);
    return ESP_OK;
}

esp_err_t audio_service_get_volume(uint8_t *volume)
{
    *volume = 50;
    return ESP_OK;
}

esp_err_t audio_service_set_mute(bool muted)
{
    (void)muted;
    return ESP_OK;
}

esp_err_t audio_service_get_mute(bool *muted)
{
    *muted = false;
    return ESP_OK;
}

static bt_headset_status_t _status(void)
{
    bt_headset_status_t status;
    assert(bt_headset_get_status(&status) == ESP_OK);
    return status;
}

/* Park the worker between iterations before changing its monotonic clock. */
static void _advance(uint32_t delta)
{
    host_freertos_defer_queue_delivery(true);
    bt_headset_media_changed();
    assert(host_freertos_wait_queue_delivery_deferred(1000));
    s_now += delta;
    host_freertos_defer_queue_delivery(false);
    bt_headset_media_changed();
}

static void _scan_event(esp_bt_gap_discovery_state_t state)
{
    esp_bt_gap_cb_param_t event = { .disc_st_chg.state = state };
    s_gap(ESP_BT_GAP_DISC_STATE_CHANGED_EVT, &event);
}

static void _connection(esp_a2d_connection_state_t state)
{
    esp_a2d_cb_param_t event = { .conn_stat.state = state };
    memcpy(event.conn_stat.remote_bda, s_peer.bytes, sizeof(s_peer.bytes));
    event.conn_stat.disc_rsn = ESP_A2D_DISC_RSN_NORMAL;
    s_source(ESP_A2D_CONNECTION_STATE_EVT, &event);
}

static void _find_peer(void)
{
    uint32_t cod = (ESP_BT_COD_MAJOR_DEV_AV << 8) | (6 << 2);
    esp_bt_gap_dev_prop_t prop = { .type = ESP_BT_GAP_DEV_PROP_COD, .len = sizeof(cod), .val = &cod };
    esp_bt_gap_cb_param_t event = {0};
    memcpy(event.disc_res.bda, s_peer.bytes, sizeof(s_peer.bytes));
    event.disc_res.prop = &prop;
    event.disc_res.num_prop = 1;
    s_gap(ESP_BT_GAP_DISC_RES_EVT, &event);
}

static void test_profile_rollback(void)
{
    s_no_init_callback = true;
    assert(bt_headset_host_start() == ESP_ERR_TIMEOUT);
    assert(bt_headset_host_stop() == ESP_OK && !s_stops);
    /* Initialization finished inside BTC but the app never saw READY. */
    s_initialized = true;
    assert(bt_headset_host_start() == ESP_ERR_TIMEOUT);
    assert(bt_headset_host_stop() == ESP_OK && s_stops == 1);
    s_no_init_callback = false;
    assert(bt_headset_host_start() == ESP_OK);
    s_late_stop = true;
    assert(bt_headset_host_stop() == ESP_ERR_TIMEOUT && s_stops == 2);
    s_skip_wait = true;
    assert(bt_headset_host_stop() == ESP_ERR_TIMEOUT && s_stops == 2);
    _source_complete(ESP_A2D_DEINIT_SUCCESS);
    assert(bt_headset_host_stop() == ESP_OK && s_stops == 2);
    vTaskDelete(&s_worker);
    s_late_stop = false;
}

static void test_discovery_recovery(void)
{
    assert(bt_headset_scan(true) == ESP_OK);
    WAIT_FOR(_status().scanning);
    _advance(60000);
    WAIT_FOR(s_cancels == 1);
    _advance(500);
    WAIT_FOR(s_cancels == 2);
    _advance(500);
    WAIT_FOR(s_cancels == 3);
    _advance(500);
    WAIT_FOR(!bt_headset_is_busy());
    assert(!_status().scanning && _status().last_error == ESP_ERR_TIMEOUT);
    assert(_status().failed_operation == BT_HEADSET_OP_SCAN);

    assert(bt_headset_scan(true) == ESP_OK);
    WAIT_FOR(_status().scanning);
    _scan_event(ESP_BT_GAP_DISCOVERY_STOPPED);
    _scan_event(ESP_BT_GAP_DISCOVERY_STARTED);
    _find_peer();
    WAIT_FOR(_status().nearby_count == 1);
    assert(_status().scanning);
    assert(bt_headset_connect(&s_peer) == ESP_OK);
    WAIT_FOR(s_cancels == 4);
    _scan_event(ESP_BT_GAP_DISCOVERY_STOPPED);
    WAIT_FOR(s_opens == 1);
    host_freertos_fail_next_queue_sends(1);
    _connection(ESP_A2D_CONNECTION_STATE_CONNECTED);
    WAIT_FOR(_status().state == BT_HEADSET_CONNECTED);
    assert(s_routed && _status().last_error == ESP_FAIL && !_status().saved_count);
    assert(bt_headset_scan(true) == ESP_OK);
    WAIT_FOR(_status().scanning);
    _scan_event(ESP_BT_GAP_DISCOVERY_STOPPED);
    WAIT_FOR(!_status().scanning);
    assert(s_routed && !_status().nearby_count && !_status().saved_count);
    assert(_status().last_error == ESP_FAIL && _status().failed_operation == BT_HEADSET_OP_SAVE);
    assert(!memcmp(_status().target.address.bytes, s_peer.bytes, sizeof(s_peer.bytes)));
}

static void test_remote_pause(void)
{
    /* AVRCP can pause a pending playlist before there is any PCM lease. */
    esp_avrc_tg_cb_param_t link = { .conn_stat.connected = true };
    memcpy(link.conn_stat.remote_bda, s_peer.bytes, sizeof(s_peer.bytes));
    s_target(ESP_AVRC_TG_CONNECTION_STATE_EVT, &link);
    WAIT_FOR(_status().avrcp);
    esp_avrc_tg_cb_param_t key =
    {
        .psth_cmd = {.key_code = ESP_AVRC_PT_CMD_PAUSE, .key_state = ESP_AVRC_PT_CMD_STATE_PRESSED}
    };
    s_target(ESP_AVRC_TG_PASSTHROUGH_CMD_EVT, &key);
    WAIT_FOR(s_pauses == 1);
    assert(!s_request && !s_starts);
    s_request = 1;
    bt_headset_media_changed();
    WAIT_FOR(s_starts == 1);
    esp_a2d_cb_param_t event = {0};
    memcpy(event.audio_stat.remote_bda, s_peer.bytes, sizeof(s_peer.bytes));
    event.audio_stat.state = ESP_A2D_AUDIO_STATE_STARTED;
    s_source(ESP_A2D_AUDIO_STATE_EVT, &event);
    event.audio_stat.state = ESP_A2D_AUDIO_STATE_SUSPEND;
    s_source(ESP_A2D_AUDIO_STATE_EVT, &event);
    WAIT_FOR(s_pauses == 2);
    _advance(60000);
    assert(host_freertos_wait_queues_empty(1000));
    _advance(0);
    assert(s_starts == 1 && s_pauses == 2);
    s_request = 2;
    bt_headset_media_changed();
    WAIT_FOR(s_starts == 2);
}

static void test_queue_pressure(void)
{
    assert(bt_headset_scan(true) == ESP_OK);
    WAIT_FOR(_status().scanning);
    host_freertos_pause_queue_receive(true);
    esp_avrc_tg_cb_param_t subscription = { .reg_ntf.event_id = ESP_AVRC_RN_VOLUME_CHANGE };
    esp_a2d_cb_param_t ack = {0};
    for (unsigned i = 0; i < 24; ++i)
    {
        s_target(ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT, &subscription);
    }
    assert(bt_headset_scan(false) == ESP_OK);
    for (unsigned i = 0; i < 6; ++i)
    {
        s_source(ESP_A2D_MEDIA_CTRL_ACK_EVT, &ack);
    }
    _scan_event(ESP_BT_GAP_DISCOVERY_STOPPED);
    _connection(ESP_A2D_CONNECTION_STATE_DISCONNECTED);
    host_freertos_pause_queue_receive(false);
    WAIT_FOR(!bt_headset_is_busy());
    assert(!s_routed && !_status().scanning && _status().state == BT_HEADSET_IDLE);
}

static void test_forget_failure(void)
{
    s_request = 0;
    s_fail_save = false;
    assert(bt_headset_scan(true) == ESP_OK);
    WAIT_FOR(_status().scanning);
    _scan_event(ESP_BT_GAP_DISCOVERY_STARTED);
    _find_peer();
    _scan_event(ESP_BT_GAP_DISCOVERY_STOPPED);
    WAIT_FOR(!_status().scanning && _status().nearby_count);
    assert(bt_headset_connect(&s_peer) == ESP_OK);
    WAIT_FOR(s_opens == 2);
    _connection(ESP_A2D_CONNECTION_STATE_CONNECTED);
    WAIT_FOR(_status().saved_count == 1);
    _connection(ESP_A2D_CONNECTION_STATE_DISCONNECTED);
    WAIT_FOR(_status().state == BT_HEADSET_IDLE);
    s_fail_erase = true;
    assert(bt_headset_forget(&s_peer) == ESP_OK);
    WAIT_FOR(_status().failed_operation == BT_HEADSET_OP_FORGET);
    assert(_status().last_error == ESP_FAIL && _status().saved_count == 1);
    s_fail_erase = false;
    assert(bt_headset_forget(&s_peer) == ESP_OK);
    WAIT_FOR(!_status().saved_count);
    assert(_status().last_error == ESP_OK && _status().failed_operation == BT_HEADSET_OP_NONE);
}

int main(void)
{
    test_profile_rollback();
    assert(bt_headset_host_start() == ESP_OK);
    test_discovery_recovery();
    test_remote_pause();
    test_queue_pressure();
    test_forget_failure();
    assert(bt_headset_host_stop() == ESP_OK && !s_initialized);
    vTaskDelete(&s_worker);
    return 0;
}
