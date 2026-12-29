#include "weather_service.h"

#include <string.h>
#include <strings.h>

/** @brief Recognize terminal provider statuses even when a future end time is still present. */
static weather_service_alert_phase_t _weather_service_alert_terminal(const char *status)
{
    static const struct
    {
        const char *status;
        weather_service_alert_phase_t phase;
    } terminal[] =
    {
        {"cancel", WEATHER_SERVICE_ALERT_CANCELLED},
        {"canceled", WEATHER_SERVICE_ALERT_CANCELLED},
        {"cancelled", WEATHER_SERVICE_ALERT_CANCELLED},
        {"解除", WEATHER_SERVICE_ALERT_CANCELLED},
        {"已解除", WEATHER_SERVICE_ALERT_CANCELLED},
        {"取消", WEATHER_SERVICE_ALERT_CANCELLED},
        {"已取消", WEATHER_SERVICE_ALERT_CANCELLED},
        {"expire", WEATHER_SERVICE_ALERT_ENDED},
        {"expired", WEATHER_SERVICE_ALERT_ENDED},
        {"过期", WEATHER_SERVICE_ALERT_ENDED},
        {"已过期", WEATHER_SERVICE_ALERT_ENDED},
        {"已结束", WEATHER_SERVICE_ALERT_ENDED},
    };
    status += strspn(status, " \t\r\n");
    size_t length = strlen(status);
    while (length > 0U && strchr(" \t\r\n", status[length - 1U]) != NULL)
    {
        --length;
    }
    for (size_t i = 0; i < sizeof(terminal) / sizeof(terminal[0]); ++i)
    {
        if (strlen(terminal[i].status) == length && strncasecmp(status, terminal[i].status, length) == 0)
        {
            return terminal[i].phase;
        }
    }
    return WEATHER_SERVICE_ALERT_UNKNOWN;
}

weather_service_alert_window_t weather_service_alert_window(
    const weather_service_alert_t *alert,
    const weather_service_dataset_meta_t *meta, int64_t now)
{
    weather_service_alert_window_t window = {WEATHER_SERVICE_ALERT_UNKNOWN, 0};
    if (alert == NULL || meta == NULL)
    {
        return window;
    }
    window.phase = _weather_service_alert_terminal(alert->status);
    if (window.phase != WEATHER_SERVICE_ALERT_UNKNOWN || !meta->available ||
            meta->expired || meta->stale || now <= 0)
    {
        return window;
    }
    const int64_t start = alert->starts_at.epoch_seconds > 0 ?
                          alert->starts_at.epoch_seconds : alert->issued_at.epoch_seconds;
    const int64_t end = alert->ends_at.epoch_seconds;
    if (end > 0 && end <= now)
    {
        window.phase = WEATHER_SERVICE_ALERT_ENDED;
    }
    else if (start > 0 && (end == 0 || end > start))
    {
        window.phase = start > now ? WEATHER_SERVICE_ALERT_UPCOMING : WEATHER_SERVICE_ALERT_ACTIVE;
        window.next_change = start > now ? start : end;
    }
    return window;
}

weather_service_alert_summary_t weather_service_alert_summary(
    const weather_service_alerts_t *alerts, int64_t now)
{
    weather_service_alert_summary_t summary = {0};
    if (alerts == NULL || alerts->count > WEATHER_SERVICE_MAX_ALERTS)
    {
        return summary;
    }
    for (size_t index = 0; index < alerts->count; ++index)
    {
        const weather_service_alert_t *alert = &alerts->items[index];
        const weather_service_alert_window_t window = weather_service_alert_window(alert, &alerts->meta, now);
        summary.phases[index] = window.phase;
        const int64_t boundary = window.next_change;
        if (boundary > now && (!summary.next_change || boundary < summary.next_change))
        {
            summary.next_change = boundary;
        }
        if (window.phase == WEATHER_SERVICE_ALERT_ACTIVE)
        {
            if (summary.first == NULL)
            {
                summary.first = alert;
            }
            ++summary.count;
        }
    }
    return summary;
}
