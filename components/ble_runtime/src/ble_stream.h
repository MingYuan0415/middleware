#ifndef __BLE_STREAM_H__
#define __BLE_STREAM_H__

#include <stdbool.h>
#ifdef ESP_PLATFORM
    #include "sdkconfig.h"
#endif
#include "device_stream_network.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_STREAM_PSM 0xefU
#define BLE_STREAM_MTU 512U
#define BLE_STREAM_LINK_OCTETS 251U
#define BLE_STREAM_RX_MPS (BLE_STREAM_LINK_OCTETS - 4U)
#if CONFIG_BT_BLE_L2CAP_COC_ENABLED
#define BLE_STREAM_RX_SLOTS CONFIG_BT_BLE_L2CAP_COC_INIT_CREDITS
#else
#define BLE_STREAM_RX_SLOTS 24U
#endif
#define BLE_STREAM_TX_MAX (BLE_STREAM_RX_MPS - 2U)
#define BLE_STREAM_IDLE_MS 60000U
#define BLE_STREAM_FILE 1U
#define BLE_STREAM_DIAGNOSTICS 2U
#define BLE_STREAM_NETWORK 4U
#define BLE_STREAM_CONCURRENT_FILES_NETWORK 8U
#define BLE_STREAM_WALLPAPER 16U

#if CONFIG_BT_NIMBLE_L2CAP_COC_MAX_NUM >= 2 || CONFIG_BT_BLE_L2CAP_COC_MAX_CHAN >= 2
#define BLE_STREAM_CHANNELS 2U
#else
#define BLE_STREAM_CHANNELS 1U
#endif

/* Host lifecycle and binding hooks owned by the selected port. */
esp_err_t ble_stream_register(void);
esp_err_t ble_stream_start(void);
void ble_stream_abort(uint32_t generation);
esp_err_t ble_stream_stop(void);
void ble_stream_release(void);
uint32_t ble_stream_authorized_generation(uint16_t handle, bool verify_store);
esp_err_t ble_stream_binding_load(bool fresh, uint8_t id[16], bool *created);
esp_err_t ble_stream_binding_clear(void);
bool ble_stream_database_current(void);
esp_err_t ble_stream_database_mark(void);
void ble_stream_binding_commit(bool fresh);

const uint8_t *ble_stream_binding_id(void);
void ble_stream_binding_release(void);
void ble_stream_database_update(bool fresh, bool created);
uint16_t ble_stream_att_mtu(uint16_t handle);
bool ble_stream_notify(uint16_t handle, uint16_t attr, const uint8_t *value, size_t length);

/* Only host callbacks touch transport channels. */
typedef enum
{
    BLE_STREAM_SENT,
    BLE_STREAM_STALLED,
    BLE_STREAM_NO_CREDITS,
    BLE_STREAM_NO_MEMORY,
    BLE_STREAM_BUSY,
    BLE_STREAM_FAILED,
} ble_stream_send_result_t;

uint8_t ble_stream_capabilities(void);
const device_stream_network_t *ble_stream_network_provider(void);
esp_err_t ble_stream_subscription(uint16_t handle, uint16_t attr, uint32_t generation, bool notify);
esp_err_t ble_stream_network_control(uint16_t handle, uint32_t generation,
                                     const uint8_t *bytes, size_t length);
esp_err_t ble_stream_network_subscribe(uint16_t handle, uint32_t generation, bool notify);
bool ble_stream_network_subscribed(uint16_t handle, uint32_t generation);
/* Milliseconds until retry, or UINT32_MAX until the next state change. */
uint32_t ble_stream_network_notify(uint16_t handle, uint32_t generation);
bool ble_stream_network_notify_failed(uint16_t handle, uint16_t attr, uint32_t generation,
                                      const uint8_t *value, size_t length);
void ble_stream_network_retry(uint16_t handle, uint32_t generation, uint32_t delay_ms);
/* A restored subscription may become usable after authentication or MTU exchange. */
void ble_stream_link_changed(uint32_t generation);
void ble_stream_network_activity(uint32_t generation, uint8_t flags);
void ble_stream_host_online(bool online);
esp_err_t ble_stream_accept(void *channel, uint16_t handle, uint32_t generation,
                            size_t tx_limit, const uint8_t *binding);
void ble_stream_connected(void *channel);
void ble_stream_disconnected(void *channel);
void ble_stream_received(void *channel, const uint8_t *bytes, size_t size);
esp_err_t ble_stream_consumed(uint16_t handle, uint32_t generation, uint16_t stream_id,
                              uint64_t consumed);
void ble_stream_unstalled(void *channel, int status);
#if CONFIG_BT_BLUEDROID_ENABLED
/* Run any due stream work on bt_link. Return milliseconds to the next deadline. */
uint32_t ble_stream_poll(bool scheduled);
#else
void ble_stream_pump(void);
#endif
void ble_stream_schedule(void);
bool ble_stream_arm(void *channel);
unsigned ble_stream_rx_credits(void *channel);
esp_err_t ble_stream_grant(void *channel, unsigned credits);
/* True transfers close ownership to the port, including any retries. */
bool ble_stream_disconnect(void *channel);
ble_stream_send_result_t ble_stream_send(void *channel, const uint8_t *bytes, size_t size);

esp_err_t ble_stream_read_exact(device_stream_t *stream, uint8_t *bytes, size_t size);
esp_err_t ble_stream_diagnostics(device_stream_t *stream);

#ifdef __cplusplus
}
#endif

#endif /* __BLE_STREAM_H__ */
