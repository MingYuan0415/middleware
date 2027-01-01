#include <assert.h>
#include <stdint.h>

#include "bt_headset_media.h"

static esp_a2d_media_ctrl_t s_last;
static unsigned s_calls;
static bool s_reject;

esp_err_t esp_a2d_media_ctrl(esp_a2d_media_ctrl_t ctrl)
{
    s_last = ctrl;
    s_calls++;
    if (s_reject)
    {
        s_reject = false;
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void _to_streaming(bt_headset_media_t *media, uint32_t now)
{
    s_calls = 0;
    assert(!bt_headset_media_poll(media, true, now));
    assert(s_calls == 1);
    assert(s_last == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
    bt_headset_media_ack(media, ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY,
                         ESP_A2D_MEDIA_CTRL_ACK_SUCCESS, true, now);
    assert(s_calls == 2);
    assert(s_last == ESP_A2D_MEDIA_CTRL_START);
    bt_headset_media_ack(media, ESP_A2D_MEDIA_CTRL_START,
                         ESP_A2D_MEDIA_CTRL_ACK_SUCCESS, true, now);
    assert(media->streaming);
    s_calls = 0;
}

static void _test_cancel_and_timeout(void)
{
    bt_headset_media_t media = {0};
    assert(!bt_headset_media_poll(&media, true, 100));
    assert(s_last == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
    bt_headset_media_ack(&media, ESP_A2D_MEDIA_CTRL_START, ESP_A2D_MEDIA_CTRL_ACK_SUCCESS, true, 200);
    assert(!media.streaming && media.pending == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
    assert(!bt_headset_media_poll(&media, true, 1099));
    assert(s_calls == 1);
    assert(!bt_headset_media_poll(&media, true, 1100));
    assert(s_calls == 2 && media.failures == 1);

    /* The lease disappeared while readiness was outstanding. */
    bt_headset_media_ack(&media, ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY,
                         ESP_A2D_MEDIA_CTRL_ACK_SUCCESS, false, 1110);
    assert(!bt_headset_media_poll(&media, false, 1120));
    assert(!media.pending && !media.failures && s_calls == 2);
}

static void _test_retry_and_backoff(void)
{
    bt_headset_media_t media = {0};
    uint32_t now = UINT32_MAX - 100U;
    s_calls = 0;
    s_reject = true;
    assert(!bt_headset_media_poll(&media, true, now));
    assert(!bt_headset_media_poll(&media, true, now + 149U));
    assert(s_calls == 1);
    for (unsigned i = 1; i < 5; ++i)
    {
        now += 150;
        assert(!bt_headset_media_poll(&media, true, now));
        assert(s_last == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
        bt_headset_media_ack(&media, ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY,
                             ESP_A2D_MEDIA_CTRL_ACK_SUCCESS, true, now);
        assert(s_last == ESP_A2D_MEDIA_CTRL_START);
        bt_headset_media_ack(&media, ESP_A2D_MEDIA_CTRL_START,
                             i == 1 ? ESP_A2D_MEDIA_CTRL_ACK_BUSY : ESP_A2D_MEDIA_CTRL_ACK_FAILURE,
                             true, now);
    }
    assert(bt_headset_media_poll(&media, true, now + 150));
    assert(!bt_headset_media_poll(&media, true, now + 151));
    assert(s_calls == 9 && !media.failures);
}

static void _test_suspend_orders(void)
{
    for (unsigned order = 0; order < 2; ++order)
    {
        uint32_t now = 5000 + (uint32_t)order * 1000;
        bt_headset_media_t media = {0};
        _to_streaming(&media, now);
        assert(!bt_headset_media_poll(&media, false, now + 10));
        assert(s_last == ESP_A2D_MEDIA_CTRL_SUSPEND);
        assert(!bt_headset_media_poll(&media, true, now + 20));
        if (order == 0)
        {
            assert(!bt_headset_media_state(&media, false, 1));
            bt_headset_media_ack(&media, ESP_A2D_MEDIA_CTRL_SUSPEND,
                                 ESP_A2D_MEDIA_CTRL_ACK_SUCCESS, true, now + 30);
        }
        else
        {
            bt_headset_media_ack(&media, ESP_A2D_MEDIA_CTRL_SUSPEND,
                                 ESP_A2D_MEDIA_CTRL_ACK_SUCCESS, true, now + 30);
            assert(!bt_headset_media_state(&media, false, 1));
        }
        assert(!bt_headset_media_poll(&media, true, now + 40));
        assert(s_calls > 1);
    }
}

static void _test_remote_suspend_latch(void)
{
    bt_headset_media_t media = {0};
    _to_streaming(&media, 1000);

    assert(bt_headset_media_state(&media, false, 1));
    assert(!bt_headset_media_state(&media, false, 1));
    const unsigned count = s_calls;
    assert(!bt_headset_media_poll(&media, 1, 1200));
    assert(!bt_headset_media_poll(&media, 1, 61100));
    assert(s_calls == count);
    assert(!bt_headset_media_poll(&media, 2, 61200));
    assert(s_calls == count + 1 && s_last == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);

    media = (bt_headset_media_t)
    {
        0
    };
    _to_streaming(&media, 62000);
    assert(bt_headset_media_state(&media, false, 2));
    assert(!bt_headset_media_poll(&media, 0, 62100));
    assert(!media.paused_request && !s_calls);
    assert(!bt_headset_media_poll(&media, 3, 62200));
    assert(s_calls == 1 && s_last == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY);
}

int main(void)
{
    _test_cancel_and_timeout();
    _test_retry_and_backoff();
    _test_suspend_orders();
    _test_remote_suspend_latch();
    return 0;
}
