#include <assert.h>
#include <stddef.h>
#include <stdint.h>

#include "compass_service.h"
#include "esp_timer.h"
#include "imu_service.h"
#include "power_service.h"

static esp_err_t s_power_ret;
static esp_err_t s_imu_ret;
static int64_t s_now_us;
static power_service_diagnostics_t s_diagnostics;
static imu_service_snapshot_t s_snapshot;

esp_err_t power_service_get_diagnostics(power_service_diagnostics_t *out)
{
    *out = s_diagnostics;
    return s_power_ret;
}

esp_err_t imu_service_get_snapshot(imu_service_snapshot_t *out)
{
    *out = s_snapshot;
    return s_imu_ret;
}

int64_t esp_timer_get_time(void)
{
    return s_now_us;
}

static void _fixture_valid(int64_t field_us, int64_t imu_us, int64_t now)
{
    s_power_ret = ESP_OK;
    s_imu_ret = ESP_OK;
    s_now_us = now;
    s_diagnostics = (power_service_diagnostics_t)
    {
        .sampled_at_us = field_us, .field_ut = {{0.0F, 50.0F, 0.0F}}, .valid = {true, false},
    };
    s_snapshot = (imu_service_snapshot_t)
    {
        .valid = true, .available = true, .sampled_at_us = imu_us,
        .sample = {.sampled_at_us = imu_us, .acceleration_mps2.z = 9.81F},
    };
}

static void _fixture_probe(int64_t t, uint8_t overflow_mask)
{
    _fixture_valid(t, t, t);
    s_diagnostics.valid[0] = !(overflow_mask & 1U);
    s_diagnostics.valid[1] = !(overflow_mask & 2U);
    s_diagnostics.field_ut[1][1] = 50.0F;
    s_diagnostics.overflow_mask = overflow_mask;
}

static void _poll_sweep(compass_reader_t *reader, compass_sweep_t *sweep,
                        compass_profile_t *candidate)
{
    assert(compass_service_poll(reader, NULL, sweep, candidate) ==
           COMPASS_READING_CALIBRATING);
}

static void _test_pairing(void)
{
    compass_reader_t reader = {0};
    const compass_profile_t profile = {.sensor[0].strength_ut = 50.0F};
    _fixture_valid(1000000, 1000000, 1000000);
    s_power_ret = ESP_ERR_NOT_SUPPORTED;
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_UNAVAILABLE);
    s_power_ret = ESP_OK;
    s_diagnostics.sampled_at_us = 0;
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_NO_FIELD);
    s_diagnostics.sampled_at_us = s_now_us;
    s_diagnostics.valid[0] = false;
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_NO_FIELD);
    s_diagnostics.valid[0] = true;
    s_imu_ret = ESP_FAIL;
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_NO_ATTITUDE);
    _fixture_valid(1000000, 849999, 1000000);
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_NO_ATTITUDE);
    _fixture_valid(1000001, 1000000, 1000000);
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_STALE);
    _fixture_valid(1000000, 1400001, 1400001);
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_STALE);
    _fixture_valid(1000000, 1250000, 1400000);
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_READY);
    assert(reader.fix.status == COMPASS_OK && reader.fix.sensors == 1U);
    assert(compass_degrees(reader.fix.heading_deg) == 0U);
}

static void _test_sweep(void)
{
    compass_sweep_t *sweep = compass_sweep_create();
    compass_profile_t candidate = {0};
    compass_reader_t reader = {0};
    assert(sweep != NULL);
    _fixture_valid(1500000, 1499999, 1600000);
    assert(compass_service_poll(&reader, NULL, sweep, &candidate) == COMPASS_READING_CALIBRATING);
    assert(compass_sweep_faces(sweep) == 0U);
    _fixture_valid(1600000, 1600000, 1600000);
    s_snapshot.sample.angular_velocity_dps.x = 126.0F;
    assert(compass_service_poll(&reader, NULL, sweep, &candidate) == COMPASS_READING_CALIBRATING);
    assert(compass_sweep_faces(sweep) == 0U);
    _fixture_valid(1699999, 1699999, 1699999);
    assert(compass_service_poll(&reader, NULL, sweep, &candidate) == COMPASS_READING_CALIBRATING);
    assert(compass_sweep_faces(sweep) == 0U);
    _fixture_valid(1700000, 1700000, 1700000);
    assert(compass_service_poll(&reader, NULL, sweep, &candidate) == COMPASS_READING_CALIBRATING);
    assert(compass_sweep_faces(sweep) == (1U << 4));
    /* A different attitude must not reuse the same magnetic observation. */
    s_snapshot.sample.acceleration_mps2.z = -9.81F;
    assert(compass_service_poll(&reader, NULL, sweep, &candidate) == COMPASS_READING_CALIBRATING);
    assert(compass_sweep_faces(sweep) == (1U << 4));
    s_snapshot.valid = false;
    assert(compass_service_poll(&reader, NULL, sweep, &candidate) == COMPASS_READING_NO_ATTITUDE);
    s_snapshot.valid = true;
    assert(compass_service_poll(&reader, NULL, sweep, &candidate) == COMPASS_READING_CALIBRATING);
    assert(compass_sweep_faces(sweep) == (1U << 4));
    compass_sweep_destroy(sweep);
}

static void _test_overflow_bearing(void)
{
    compass_reader_t reader = {0};
    const compass_profile_t profile = {.sensor[0].strength_ut = 50.0F};
    _fixture_probe(1000000, 2U);
    assert(compass_service_poll(&reader, &profile, NULL, NULL) == COMPASS_READING_READY);
    assert(reader.fix.status == COMPASS_OK && reader.fix.sensors == 1U);
    assert(compass_degrees(reader.fix.heading_deg) == 0U);
}

static void _test_sweep_overflow_recovery(void)
{
    compass_sweep_t *sweep = compass_sweep_create();
    compass_reader_t reader = {0};
    compass_profile_t candidate = {0};
    assert(sweep != NULL);
    const compass_progress_t *progress = compass_sweep_progress(sweep);
    _fixture_probe(2100000, 2U);
    _poll_sweep(&reader, sweep, &candidate);
    _poll_sweep(&reader, sweep, &candidate);
    assert(reader.overflow_samples == 1U && reader.overflow_since_us == 2100000);
    assert(compass_sweep_faces(sweep) == (1U << 4));
    assert(progress->sensor[0].samples == 1U && progress->sensor[1].samples == 0U);

    /* A matching paired reading upgrades the pose without double counting. */
    _fixture_probe(2200000, 0U);
    _poll_sweep(&reader, sweep, &candidate);
    assert(reader.overflow_since_us == 0 && reader.fallback_deadline_us == 0);
    assert(progress->sensor[0].samples == 1U && progress->sensor[1].samples == 1U);

    _fixture_probe(2300000, 1U);
    s_snapshot.sample.acceleration_mps2.z = -9.81F;
    _poll_sweep(&reader, sweep, &candidate);
    assert(compass_sweep_faces(sweep) == ((1U << 4) | (1U << 5)));
    assert(progress->sensor[0].samples == 1U && progress->sensor[1].samples == 2U);
    assert(reader.overflow_samples == 2U && reader.overflow_since_us == 2300000);
    compass_sweep_destroy(sweep);
}

int main(void)
{
    _test_pairing();
    _test_sweep();
    _test_overflow_bearing();
    _test_sweep_overflow_recovery();
    return 0;
}
