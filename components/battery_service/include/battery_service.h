#ifndef __BATTERY_SERVICE_H__
#define __BATTERY_SERVICE_H__

#include "battery_policy.h"
#include "power_service.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BATTERY_BUCKETS 288
#define BATTERY_DAYS 7
#define BATTERY_APPS 24
#define BATTERY_ID_BYTES 32
#define BATTERY_ALL_DAYS (-1)
#define BATTERY_TODAY (BATTERY_DAYS - 1)
#define BATTERY_NO_POWER UINT16_MAX

/** @brief One five-minute interval. A negative level denotes a gap. */
typedef struct battery_point
{
    int8_t level;
    bool charging;
    uint16_t power_mw; /**< Absolute cell power, or BATTERY_NO_POWER. */
} battery_point_t;

/** @brief Recorded time and valid samples in one local calendar day. */
typedef struct battery_day
{
    int32_t day; /**< Days since the Unix epoch in local time, zero when undated. */
    uint32_t mode_ms[POWER_MODE_COUNT];
    uint32_t charging_ms;
    uint32_t samples;
    int8_t minimum;
    int8_t maximum;
    int8_t average; /**< Sample mean of the battery percentage. */
    uint16_t average_mw; /**< Sample mean over available power readings. */
} battery_day_t;

/** @brief Screen-on foreground time, never an estimate of app energy. */
typedef struct battery_app_time
{
    char id[BATTERY_ID_BYTES];
    uint32_t milliseconds;
} battery_app_time_t;

/** @brief All charts are oldest first. Allocate outside the UI task stack. */
typedef struct battery_usage
{
    bool dated;
    battery_point_t points[BATTERY_BUCKETS];
    battery_day_t days[BATTERY_DAYS];
    battery_day_t selected;
    battery_app_time_t apps[BATTERY_APPS];
    unsigned app_count;
} battery_usage_t;

/** @brief Live policy and storage state. */
typedef struct battery_status
{
    battery_preferences_t prefs;
    bool saving;
    bool automatic;
    bool suppressed;
    bool dated;
    bool previous_available; /**< Separate undated window recovered at startup. */
    bool save_pending;
    bool save_failed;
    bool history_unavailable; /**< Restore pending. An unreadable archive is preserved until clear. */
    battery_alert_t alert;
    battery_alert_t condition;
    int8_t percent;
} battery_status_t;

/**
 * @brief Load settings and history, then register the background storage job.
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE on repeated initialization,
 *         ESP_ERR_NO_MEM on allocation failure or the job submission error.
 */
esp_err_t battery_service_init(void);

/**
 * @brief Stop callbacks before releasing the history cache.
 * @return ESP_OK on success or the job cancellation error.
 */
esp_err_t battery_service_deinit(void);

/**
 * @brief Restore defaults during the existing factory reset transaction.
 * @return ESP_OK on success (including missing key) or the storage erase error.
 */
esp_err_t battery_service_reset_preferences(void);

/**
 * @brief Cache a new result on the power worker. No I/O or UI calls.
 * @param sample Power snapshot, may be NULL to ignore.
 */
void battery_service_observe(const power_service_snapshot_t *sample);

/** @brief Request a background clock check after a time quality change. */
void battery_service_time_changed(void);

/**
 * @brief Report committed foreground changes. NULL stops attributing time.
 * @param app_id Foreground app identifier, may be NULL to stop attributing time.
 */
void battery_service_foreground(const char *app_id);

/**
 * @brief Record an active, dim or screen-off transition.
 * @param mode New power mode.
 */
void battery_service_display(power_mode_t mode);

/**
 * @brief Reclassify only measured light sleep time within screen-off intervals.
 * @param sleep_us Measured sleep duration in microseconds.
 */
void battery_service_sleep(int64_t sleep_us);

/**
 * @brief Read the effective saver flag, including manual preference.
 * @return true if the saver is active, false otherwise.
 */
bool battery_service_saving(void);

/**
 * @brief Copy the current status without storage access.
 * @param status Output status buffer, must not be NULL.
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for a NULL pointer or
 *         ESP_ERR_INVALID_STATE if preferences are unavailable.
 */
esp_err_t battery_service_status(battery_status_t *status);

/**
 * @brief Update preferences and request an asynchronous save. Pass manual_off for an explicit off tap.
 * @param prefs New preferences, must not be NULL.
 * @param manual_off true for an explicit manual off tap.
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for invalid preferences or
 *         ESP_ERR_INVALID_STATE if preferences are unavailable.
 */
esp_err_t battery_service_configure(const battery_preferences_t *prefs, bool manual_off);

/**
 * @brief Consume the pending reminder when it has actually been displayed.
 * @param alert Alert to acknowledge.
 */
void battery_service_ack(battery_alert_t alert);

/**
 * @brief Query one day (0 oldest to 6 today), or BATTERY_ALL_DAYS.
 * @param day Day index from 0 to 6, or BATTERY_ALL_DAYS.
 * @param usage Output usage buffer, must not be NULL.
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG for invalid arguments or
 *         ESP_ERR_INVALID_STATE if uninitialized.
 */
esp_err_t battery_service_usage(int day, battery_usage_t *usage);

/**
 * @brief Query a saved undated boot using the same day indices.
 * @param day Day index from 0 to 6, or BATTERY_ALL_DAYS.
 * @param usage Output usage buffer, must not be NULL.
 * @return ESP_ERR_NOT_FOUND if no undated boot is saved. Other results match battery_service_usage().
 */
esp_err_t battery_service_previous_usage(int day, battery_usage_t *usage);

/**
 * @brief Clear history after confirmation, preserving user preferences.
 * @return ESP_OK on success or ESP_ERR_INVALID_STATE if preferences are unavailable.
 */
esp_err_t battery_service_clear(void);

/**
 * @brief Best effort bounded save before a controlled shutdown. Task context only.
 * @param timeout_ms Maximum wait in milliseconds.
 * @return ESP_OK on success, ESP_ERR_TIMEOUT when the deadline expires, ESP_FAIL on save
 *         failure, ESP_ERR_INVALID_STATE if preferences are unavailable or a job submission error.
 */
esp_err_t battery_service_flush(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif
