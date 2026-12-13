#ifndef __WEATHER_SERVICE_HOST_H__
#define __WEATHER_SERVICE_HOST_H__

#include "weather_service_internal.h"

#include <stdbool.h>
#include <stdint.h>

/** @brief Reset all weather worker fakes to successful defaults. */
void weather_host_reset(void);
extern bool weather_host_storage_error;
extern unsigned weather_host_commits;
unsigned weather_host_phone_requests(void);
/** @brief Count phone weather requests carrying a resolved location key. */
unsigned weather_host_known_location_requests(void);

/** @brief Set the fake wall clock used by refresh policy. */
void weather_host_set_now(int64_t now);

/** @brief Set only the fake UTC wall clock. */
void weather_host_set_wall_seconds(int64_t now);

/** @brief Set only the fake monotonic clock. */
void weather_host_set_monotonic_milliseconds(int64_t now_ms);

/** @brief Advance the fake monotonic clock used by stabilization policy. */
void weather_host_advance_milliseconds(int64_t milliseconds);

/** @brief Set the deterministic random value used by jitter policies. */
void weather_host_set_random(uint32_t value);

/** @brief Change the location scope: provider, city, and location_key. */
void weather_host_set_location(const char *provider, const char *city);

/** @brief Change the weather echo scope: provider, city, and location_key. */
void weather_host_set_weather_location(const char *provider,
                                       const char *city);

/** @brief Skip the weather echo override for the next parse calls. */
void weather_host_set_weather_location_skip(unsigned count);

/** @brief Alternate the weather echo override between parse calls. */
void weather_host_set_weather_location_alternate(const char *provider,
        const char *city);

/** @brief Return the number of published snapshot events. */
unsigned weather_host_event_count(void);

/** @brief Copy the last snapshot event; false when none was published. */
bool weather_host_last_event(weather_service_event_t *event);

/** @brief Fail the next number of location HTTP requests. */
void weather_host_fail_location_transport(unsigned count);

/** @brief Set the HTTP status returned by the location endpoint. */
void weather_host_set_location_status(int status_code);

/** @brief Set the district on the location returned by the next locate. */
void weather_host_set_location_district(const char *district);

/** @brief Set the district echoed by weather responses. */
void weather_host_set_weather_location_district(const char *district);

/** @brief Fail the next number of dataset HTTP requests. */
void weather_host_fail_weather_transport(weather_service_kind_t kind,
        unsigned count);

/** @brief Set the HTTP status and Retry-After for one dataset. */
void weather_host_set_weather_status(weather_service_kind_t kind,
                                     int status_code,
                                     uint32_t retry_after_seconds);

/** @brief Fail the next number of dataset parse operations. */
void weather_host_fail_weather_parse(weather_service_kind_t kind,
                                     unsigned count);

/** @brief Make the next dataset parse fail with an allocation error. */
void weather_host_fail_weather_parse_no_mem(weather_service_kind_t kind,
        unsigned count);

/** @brief Return the number of location HTTP requests. */
unsigned weather_host_location_requests(void);

/** @brief Return the number of HTTP requests for one dataset. */
unsigned weather_host_weather_requests(weather_service_kind_t kind);

/** @brief Return successful cache writes. */
unsigned weather_host_cache_writes(void);

/** @brief Return snapshot allocations which requested PSRAM. */
unsigned weather_host_psram_allocations(void);

/** @brief Report whether the location endpoint path was requested. */
bool weather_host_location_path_seen(void);

/** @brief Report whether one weather dataset path was requested. */
bool weather_host_weather_path_seen(weather_service_kind_t kind);

/** @brief Report whether a request carried the expected device token. */
bool weather_host_token_seen(void);

/** @brief Report whether any request used an unexpected path or token. */
bool weather_host_unexpected_request(void);

/** @brief Fail one PSRAM allocation after the requested successful calls. */
void weather_host_fail_psram_after(unsigned successful_allocations);

/** @brief Make every subsequent PSRAM allocation fail until cleared. */
void weather_host_exhaust_psram(bool exhausted);

/** @brief Configure cache-load behavior and optional cached snapshot. */
void weather_host_set_cache_load(esp_err_t result,
                                 const weather_service_snapshot_t *snapshot);

/** @brief Block the next fake location parse after its response completes. */
void weather_host_block_next_location_parse(void);

/** @brief Wait until a blocked fake location parse has entered. */
bool weather_host_wait_location_parse_entered(unsigned timeout_ms);

/** @brief Block the next fake weather parse after its response completes. */
void weather_host_block_next_parse(void);

/** @brief Wait until a blocked fake parse has entered. */
bool weather_host_wait_parse_entered(unsigned timeout_ms);

/** @brief Release a parse blocked by weather_host_block_next_parse(). */
void weather_host_release_parse(void);

/** @brief Block the next fake HTTP request until cancellation. */
void weather_host_block_next_http(void);

/** @brief Wait until a blocked fake HTTP request has entered. */
bool weather_host_wait_http_entered(unsigned timeout_ms);

#endif /* __WEATHER_SERVICE_HOST_H__ */
