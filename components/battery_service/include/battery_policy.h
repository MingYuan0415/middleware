#ifndef __BATTERY_POLICY_H__
#define __BATTERY_POLICY_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief User preferences. Manual saving is independent of automatic saving. */
typedef struct battery_preferences
{
    bool manual;
    bool automatic;
    uint8_t threshold;
    bool low_alert;
    bool full_alert;
    bool track_apps;
} battery_preferences_t;

/** @brief At most one currently relevant reminder is queued for the screen. */
typedef enum
{
    BATTERY_ALERT_NONE,
    BATTERY_ALERT_LOW,
    BATTERY_ALERT_CRITICAL,
    BATTERY_ALERT_FULL,
} battery_alert_t;

/** @brief A new observation. A valid sample with percent -1 means no cell. */
typedef struct battery_observation
{
    bool valid;
    int8_t percent;
    bool charging;
    bool discharging;
    bool full;
    bool external;
} battery_observation_t;

/** @brief Pure policy state owned and serialized by the battery service. */
typedef struct battery_policy
{
    battery_preferences_t prefs;
    battery_observation_t last;
    battery_alert_t pending;
    battery_alert_t condition; /**< Current condition, even after a reminder is consumed. */
    bool automatic_active;
    bool suppressed;
    bool charge_seen;
    bool low_sent;
    bool critical_sent;
    uint8_t enter_count;
    uint8_t leave_count;
    uint8_t low_count;
    uint8_t critical_count;
    uint8_t full_count;
} battery_policy_t;

/**
 * @brief Defaults are automatic at 20%, low alerts and app tracking enabled.
 * @return The initial preference set.
 */
battery_preferences_t battery_policy_defaults(void);

/**
 * @brief Initialize from saved preferences, or defaults if NULL or invalid.
 * @param state Policy state to initialize. Must not be NULL.
 * @param prefs Saved preferences or NULL to select defaults.
 */
void battery_policy_init(battery_policy_t *state, const battery_preferences_t *prefs);

/**
 * @brief Update preferences. A manual off request can suppress the current low interval.
 * @param state Policy state to update. Must not be NULL.
 * @param prefs New preferences with a threshold of 10, 15, 20 or 30 percent.
 * @param manual_off True when manual saving was just turned off.
 * @return True if preferences were applied, false if prefs was NULL or invalid.
 */
bool battery_policy_configure(battery_policy_t *state, const battery_preferences_t *prefs,
                              bool manual_off);

/**
 * @brief Consume exactly one new hardware result. Duplicate cache reads are not samples.
 * @param state Policy state to update. Must not be NULL.
 * @param sample Observation with percent from 0 to 100, or -1 for no cell.
 */
void battery_policy_sample(battery_policy_t *state, battery_observation_t sample);

/**
 * @brief True if either manual or automatic saving is in effect.
 * @param state Policy state to query. Must not be NULL.
 * @return True if manual or automatic saving is active, false otherwise.
 */
bool battery_policy_active(const battery_policy_t *state);

/**
 * @brief Acknowledge a queued alert only if it is still current when shown.
 * @param state Policy state to update. Must not be NULL.
 * @param alert Alert to acknowledge. Ignored unless it matches the pending alert.
 */
void battery_policy_ack(battery_policy_t *state, battery_alert_t alert);

#ifdef __cplusplus
}
#endif

#endif
