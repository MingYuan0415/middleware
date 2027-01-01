#ifndef __BT_HEADSET_SERVICE_H__
#define __BT_HEADSET_SERVICE_H__

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "event_bus.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BT_HEADSET_SAVED_MAX 5U
#define BT_HEADSET_NEARBY_MAX 12U
#define BT_HEADSET_NAME_BYTES 64U

/** @brief Snapshot changed. Read the current snapshot instead of queuing the device list. */
EVENT_BUS_DECLARE_ID(BT_HEADSET_MSG);

/** @brief Classic Bluetooth address in Bluedroid byte order. */
typedef struct bt_headset_address
{
    uint8_t bytes[6];
} bt_headset_address_t;

/** @brief Device identity and bounded UTF-8 display name. */
typedef struct bt_headset_device
{
    bt_headset_address_t address;
    char name[BT_HEADSET_NAME_BYTES];
} bt_headset_device_t;

/** @brief State of the one selected audio sink. */
typedef enum
{
    BT_HEADSET_IDLE,
    BT_HEADSET_CONNECTING,
    BT_HEADSET_CONNECTED,
    BT_HEADSET_RECONNECTING,
    BT_HEADSET_DISCONNECTING,
} bt_headset_state_t;

/** @brief Operation responsible for the last reported error. */
typedef enum
{
    BT_HEADSET_OP_NONE,
    BT_HEADSET_OP_SCAN,
    BT_HEADSET_OP_CONNECT,
    BT_HEADSET_OP_SAVE,
    BT_HEADSET_OP_FORGET,
    BT_HEADSET_OP_MEDIA,
    BT_HEADSET_OP_CLEANUP,
} bt_headset_operation_t;

/** @brief Coherent copy of the active peer, saved MRU and unsaved discovery results. */
typedef struct bt_headset_status
{
    uint32_t generation;
    bool enabled;
    bool scanning;
    bool avrcp;
    bool bond_cleanup_pending; /**< An unsaved device may still have a classic link key. */
    bt_headset_state_t state;
    bt_headset_device_t target;
    uint8_t attempt;
    uint8_t saved_count;
    uint8_t nearby_count;
    esp_err_t last_error;
    bt_headset_operation_t failed_operation;
    bt_headset_device_t saved[BT_HEADSET_SAVED_MAX];
    bt_headset_device_t nearby[BT_HEADSET_NEARBY_MAX];
} bt_headset_status_t;

/**
 * @brief Read the most recent snapshot, including the disabled state.
 * @param[out] status Caller-owned storage.
 * @return ESP_OK or ESP_ERR_INVALID_ARG.
 */
esp_err_t bt_headset_get_status(bt_headset_status_t *status);

/**
 * @brief Request one bounded inquiry or cancel the current inquiry.
 * @param active True to start, false to cancel.
 * @return ESP_OK when submitted, otherwise a state or queue error.
 */
esp_err_t bt_headset_scan(bool active);

/**
 * @brief Select a saved or discovered headset. The worker copies the address.
 * @param address Device selected from a snapshot.
 * @return ESP_OK when submitted, otherwise an argument, state or queue error.
 */
esp_err_t bt_headset_connect(const bt_headset_address_t *address);

/**
 * @brief Cancel the selected connection and all its retry attempts.
 * @return ESP_OK when submitted or idle, otherwise a state or queue error.
 */
esp_err_t bt_headset_disconnect(void);

/**
 * @brief Disconnect if selected and remove one classic bond and its MRU entry.
 * @param address Saved device selected from a snapshot.
 * @return ESP_OK when submitted, otherwise an argument, state or queue error.
 */
esp_err_t bt_headset_forget(const bt_headset_address_t *address);

/** @brief Whether an active operation or connection prevents standby. */
bool bt_headset_is_busy(void);

#ifdef __cplusplus
}
#endif

#endif /* __BT_HEADSET_SERVICE_H__ */
