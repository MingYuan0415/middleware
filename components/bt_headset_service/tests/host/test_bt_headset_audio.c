#include "bt_headset_audio.h"

#include <assert.h>
#include <stdint.h>
#include <string.h>

enum
{
    FRAME_BYTES = 2 * sizeof(int16_t),
    MAX_FRAMES = 256,
    RING_BYTES = 24 * 1024
};

static unsigned s_media_changed;
static const audio_service_config_t s_config =
{
    .sample_rate_hz = 44100,
    .channels = 2,
    .bits_per_sample = 16,
};

void bt_headset_media_changed(void)
{
    s_media_changed++;
}

static void _pattern(int16_t *pcm, size_t frames, int16_t seed)
{
    for (size_t i = 0; i < frames * 2; i++)
    {
        pcm[i] = (int16_t)((int)seed + (int)(i % 50U));
    }
}

static void _write_ok(void *data, size_t bytes)
{
    size_t written = 0;
    assert(bt_headset_output.write(data, bytes, &written, 0) == ESP_OK);
    assert(written == bytes);
}

static void _read_ok(void *data, size_t bytes)
{
    assert(bt_headset_audio_read((uint8_t *)data, (int32_t)bytes) == (int32_t)bytes);
}

static void _roundtrip(int16_t *in, int16_t *out, size_t frames)
{
    _write_ok(in, frames * FRAME_BYTES);
    _read_ok(out, frames * FRAME_BYTES);
    assert(memcmp(out, in, frames * FRAME_BYTES) == 0);
}

static void _begin(void)
{
    s_media_changed = 0;
    bt_headset_audio_configure(44100, 2);
    assert(bt_headset_output.start(&s_config) == ESP_OK);
    static uint32_t previous;
    const uint32_t request = bt_headset_audio_request_id();
    assert(request && request != previous);
    previous = request;
    assert(!bt_headset_output.buffered());
    assert(s_media_changed == 1);
    bt_headset_output.set_gain(100, false);
}

static void _end(void)
{
    const unsigned changed = s_media_changed;
    bt_headset_output.stop();
    assert(!bt_headset_audio_request_id());
    assert(!bt_headset_output.buffered());
    assert(s_media_changed == changed + 1);
    s_media_changed = 0;
}

static void test_rate_converter_failure(void)
{
    s_media_changed = 0;
    bt_headset_audio_configure(48000, 2);
    assert(bt_headset_output.start(&s_config) == ESP_ERR_NOT_SUPPORTED);
    assert(!bt_headset_audio_request_id());
    assert(!bt_headset_output.buffered());
    assert(s_media_changed == 0);
    _end();
}

static void test_write_limit_and_padding(void)
{
    int16_t in[300 * 2];
    int16_t out[MAX_FRAMES * 2 + 8];
    size_t written = 0;
    _begin();
    _pattern(in, 300, 100);
    assert(bt_headset_output.write(in, sizeof(in), &written, 0) == ESP_OK);
    assert(written == MAX_FRAMES * FRAME_BYTES);
    assert(bt_headset_output.buffered());
    memset(out, 0xAA, sizeof(out));
    _read_ok(out, sizeof(out));
    assert(memcmp(out, in, MAX_FRAMES * FRAME_BYTES) == 0);
    for (size_t i = MAX_FRAMES * 2; i < sizeof(out) / sizeof(out[0]); i++)
    {
        assert(out[i] == 0);
    }
    assert(!bt_headset_output.buffered());
    _end();
}

static void test_gain(void)
{
    int16_t in[8] = {1000, -2000, 400, -600, 200, 0, -800, 1200};
    int16_t out[8];
    _begin();
    const unsigned changed = s_media_changed;
    bt_headset_output.set_gain(50, false);
    assert(s_media_changed == changed + 1);
    _write_ok(in, sizeof(in));
    _read_ok(out, sizeof(out));
    for (size_t i = 0; i < 8; i++)
    {
        assert(out[i] == in[i] / 2);
    }
    _write_ok(in, sizeof(in));
    bt_headset_output.set_gain(70, true);
    memset(out, 0x7F, sizeof(out));
    _read_ok(out, sizeof(out));
    for (size_t i = 0; i < 8; i++)
    {
        assert(out[i] == 0);
    }
    _end();
}

static void test_full_ring_timeout(void)
{
    int16_t in[MAX_FRAMES * 2];
    int16_t blocked[2 * 2];
    int16_t out[RING_BYTES / sizeof(int16_t)];
    size_t written = 0;
    _begin();
    for (unsigned chunk = 0; chunk < RING_BYTES / (MAX_FRAMES * FRAME_BYTES); chunk++)
    {
        _pattern(in, MAX_FRAMES, (int16_t)(chunk * 10));
        _write_ok(in, sizeof(in));
    }
    _pattern(blocked, 2, 500);
    assert(bt_headset_output.write(blocked, sizeof(blocked), &written, 0) == ESP_ERR_TIMEOUT);
    assert(written == 0);
    assert(bt_headset_output.buffered());
    _read_ok(out, sizeof(out));
    for (unsigned chunk = 0; chunk < RING_BYTES / (MAX_FRAMES * FRAME_BYTES); chunk++)
    {
        _pattern(in, MAX_FRAMES, (int16_t)(chunk * 10));
        assert(memcmp(out + chunk * MAX_FRAMES * 2, in, sizeof(in)) == 0);
    }
    assert(!bt_headset_output.buffered());
    _end();
}

static void test_wrap(void)
{
    int16_t in[250 * 2];
    int16_t out[250 * 2];
    _begin();
    /* 25 writes of 250 frames cross the end of the 6144-frame ring. */
    for (unsigned i = 0; i < 25; i++)
    {
        _pattern(in, 250, (int16_t)(i * 20));
        _roundtrip(in, out, 250);
    }
    assert(!bt_headset_output.buffered());
    _end();
}

static void test_flush(void)
{
    int16_t old[4 * 2];
    int16_t fresh[3 * 2];
    int16_t out[3 * 2];
    _begin();
    _pattern(old, 4, 100);
    _write_ok(old, sizeof(old));
    assert(bt_headset_audio_read(NULL, -1) == 0);
    assert(!bt_headset_output.buffered());
    _pattern(fresh, 3, 400);
    _roundtrip(fresh, out, 3);
    assert(!bt_headset_output.buffered());
    _end();
}

static void test_disconnect_restart(void)
{
    int16_t in[2 * 2];
    int16_t out[2 * 2];
    size_t written = 0;
    _begin();
    _pattern(in, 2, 100);
    _write_ok(in, sizeof(in));
    bt_headset_audio_configure(0, 0);
    assert(bt_headset_output.write(in, sizeof(in), &written, 0) == ESP_ERR_INVALID_STATE);
    assert(written == 0);
    _end();
    _begin();
    memset(out, 0xAA, sizeof(out));
    _read_ok(out, sizeof(out));
    assert(!memcmp(out, (int16_t[4])
    {
        0
    }, sizeof(out)));
    _pattern(in, 2, 500);
    _roundtrip(in, out, 2);
    _end();
}

int main(void)
{
    test_rate_converter_failure();
    test_write_limit_and_padding();
    test_gain();
    test_full_ring_timeout();
    test_wrap();
    test_flush();
    test_disconnect_restart();
    return 0;
}
