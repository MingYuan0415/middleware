#include "weather_service.h"

#include <assert.h>
#include <string.h>

static void test_alert_phases(void)
{
    weather_service_alerts_t alerts =
    {
        .meta.available = true,
        .count = 1U,
        .items =
        {
            {
                .issued_at.epoch_seconds = 10, .starts_at.epoch_seconds = 20, .ends_at.epoch_seconds = 30,
                .status = "active"
            },
        },
    };
    weather_service_alert_t *item = &alerts.items[0];
    assert(weather_service_alert_window(item, &alerts.meta, 0).phase == WEATHER_SERVICE_ALERT_UNKNOWN);
    assert(weather_service_alert_window(item, &alerts.meta, 19).phase == WEATHER_SERVICE_ALERT_UPCOMING);
    assert(weather_service_alert_window(item, &alerts.meta, 19).next_change == 20);
    assert(weather_service_alert_window(item, &alerts.meta, 20).phase == WEATHER_SERVICE_ALERT_ACTIVE);
    assert(weather_service_alert_window(item, &alerts.meta, 20).next_change == 30);
    assert(weather_service_alert_window(item, &alerts.meta, 30).phase == WEATHER_SERVICE_ALERT_ENDED);
    assert(weather_service_alert_window(item, &alerts.meta, 30).next_change == 0);
    alerts.meta.stale = true;
    assert(weather_service_alert_window(item, &alerts.meta, 21).phase == WEATHER_SERVICE_ALERT_UNKNOWN);
    alerts.meta.stale = false;
    alerts.meta.expired = true;
    assert(weather_service_alert_window(item, &alerts.meta, 21).phase == WEATHER_SERVICE_ALERT_UNKNOWN);
    alerts.meta.expired = false;
    static const char *const cancelled[] = {"  CANCELED ", "cancelled", "已解除", "取消"};
    for (size_t i = 0; i < sizeof(cancelled) / sizeof(cancelled[0]); ++i)
    {
        strcpy(item->status, cancelled[i]);
        assert(weather_service_alert_window(item, &alerts.meta, 19).phase == WEATHER_SERVICE_ALERT_CANCELLED);
        assert(weather_service_alert_summary(&alerts, 19).next_change == 0);
        assert(weather_service_alert_summary(&alerts, 20).count == 0U);
        assert(weather_service_alert_summary(&alerts, 20).first == NULL);
    }
    static const char *const ended[] = {"Expired", "expire", "已过期", "已结束"};
    for (size_t i = 0; i < sizeof(ended) / sizeof(ended[0]); ++i)
    {
        strcpy(item->status, ended[i]);
        assert(weather_service_alert_window(item, &alerts.meta, 20).phase == WEATHER_SERVICE_ALERT_ENDED);
        assert(weather_service_alert_summary(&alerts, 20).count == 0U);
        assert(weather_service_alert_summary(&alerts, 20).first == NULL);
    }
    strcpy(item->status, "updated");
    item->starts_at.epoch_seconds = 0;
    assert(weather_service_alert_window(item, &alerts.meta, 10).phase == WEATHER_SERVICE_ALERT_ACTIVE);
    item->issued_at.epoch_seconds = 0;
    assert(weather_service_alert_window(item, &alerts.meta, 10).phase == WEATHER_SERVICE_ALERT_UNKNOWN);
    item->starts_at.epoch_seconds = 31;
    assert(weather_service_alert_summary(&alerts, 10).next_change == 0);
}

static void test_empty_title_first_pointer(void)
{
    weather_service_alerts_t alerts =
    {
        .meta.available = true,
        .count = 1U,
        .items =
        {
            {
                .issued_at.epoch_seconds = 10,
                .status = "active",
                .title = "",
            },
        },
    };
    const weather_service_alert_summary_t summary = weather_service_alert_summary(&alerts, 10);
    assert(summary.first == &alerts.items[0]);
    assert(summary.count == 1U);
    assert(summary.next_change == 0);
}

int main(void)
{
    test_alert_phases();
    test_empty_title_first_pointer();
    weather_service_alerts_t alerts =
    {
        .meta.available = true,
        .count = 4U,
        .items =
        {
            {.starts_at.epoch_seconds = 10, .status = "解除"},
            {.starts_at.epoch_seconds = 10, .status = "cancel"},
            {.issued_at.epoch_seconds = 20, .ends_at.epoch_seconds = 40, .title = "Rain"},
            {.issued_at.epoch_seconds = 10, .starts_at.epoch_seconds = 30, .title = "Wind"},
        },
    };
    weather_service_alert_summary_t summary = weather_service_alert_summary(&alerts, 15);
    assert(summary.first == NULL && summary.count == 0U && summary.next_change == 20);
    summary = weather_service_alert_summary(&alerts, 20);
    assert(summary.first == &alerts.items[2] && summary.count == 1U && summary.next_change == 30);
    assert(summary.phases[0] == WEATHER_SERVICE_ALERT_CANCELLED);
    assert(summary.phases[1] == WEATHER_SERVICE_ALERT_CANCELLED);
    assert(summary.phases[2] == WEATHER_SERVICE_ALERT_ACTIVE);
    assert(summary.phases[3] == WEATHER_SERVICE_ALERT_UPCOMING);
    summary = weather_service_alert_summary(&alerts, 30);
    assert(summary.first == &alerts.items[2] && summary.count == 2U && summary.next_change == 40);
    summary = weather_service_alert_summary(&alerts, 40);
    assert(summary.first == &alerts.items[3] && summary.count == 1U && summary.next_change == 0);
    assert(summary.phases[2] == WEATHER_SERVICE_ALERT_ENDED);
    alerts.meta.stale = true;
    assert(weather_service_alert_summary(&alerts, 30).count == 0U);
    assert(weather_service_alert_summary(&alerts, 30).first == NULL);
    alerts.meta.stale = false;
    alerts.meta.expired = true;
    assert(weather_service_alert_summary(&alerts, 30).count == 0U);
    alerts.meta.expired = false;
    alerts.meta.available = false;
    assert(weather_service_alert_summary(&alerts, 30).count == 0U);
    return 0;
}
