#include "music_http.h"
#include "music_service_internal.h"
#include "music_stream_format.h"
#include "network_http_fake.h"
#include "network_request.h"
#include "time_service.h"
#include "esp_random.h"
#include "esp_timer.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

music_service_runtime_t s_music =
{
    .credential_state = MUSIC_CREDENTIAL_VALIDATED,
    .credential_generation = 1U,
    .credential.musicid = "1",
};

static char s_response_body[1024];
static struct weather_host_http_client
{
    const char *url;
} s_client;

esp_err_t music_service_lock(void)
{
    return ESP_OK;
}

void music_service_unlock(void)
{
}

uint32_t esp_random(void)
{
    return 0U;
}

int64_t esp_timer_get_time(void)
{
    return 0;
}

time_service_quality_t time_service_get_quality(void)
{
    return TIME_SERVICE_QUALITY_PHONE;
}

esp_err_t music_http_post(const char *url, const char *body,
                          music_http_result_t *result, size_t max_body)
{
    (void)url;
    (void)body;
    assert(strlen(s_response_body) < max_body);
    *result = (music_http_result_t)
    {
        .status = 200, .body = s_response_body, .length = strlen(s_response_body),
    };
    return ESP_OK;
}

void music_http_result_free(music_http_result_t *result)
{
    result->body = NULL;
    result->length = 0U;
}

esp_http_client_handle_t esp_http_client_init(const esp_http_client_config_t *config)
{
    assert(s_client.url == NULL);
    s_client.url = config->url;
    return &s_client;
}

esp_err_t esp_http_client_cleanup(esp_http_client_handle_t client)
{
    assert(client == &s_client);
    s_client.url = NULL;
    return ESP_OK;
}

int esp_http_client_get_status_code(esp_http_client_handle_t client)
{
    assert(client == &s_client);
    return 200;
}

static void _mock_urls(const char *purl, const char *wifiurl, const char *sip)
{
    const int length = snprintf(s_response_body, sizeof(s_response_body),
                                "{\"req_0\":{\"code\":0,\"data\":{\"midurlinfo\":[{"
                                "\"purl\":\"%s\",\"wifiurl\":\"%s\"}],\"sip\":%s}}}",
                                purl, wifiurl, sip);
    assert(length > 0 && (size_t)length < sizeof(s_response_body));
}

static esp_err_t _fetch(char *url, size_t size)
{
    const music_song_t song = {.songmid = "sample"};
    return music_net_fetch_song_url(1U, &song, MUSIC_QUALITY_STANDARD, url, size, NULL);
}

static void _expect_route(const char *url, const char *expected, network_route_t route)
{
    network_http_fake_expect(route == NETWORK_ROUTE_PHONE, ESP_OK);
    esp_http_client_config_t config = {.url = url};
    network_request_t request;
    assert(network_request_init(&request, &config, true) == ESP_OK);
    assert(request.path.route == route);
    assert(request.client == &s_client && strcmp(s_client.url, expected) == 0);
    network_request_finish(&request, ESP_OK);
}

static void test_playback_routes(void)
{
    network_service_reset();
    network_service_set_phone(true, false);
    esp_http_client_config_t plain = {.url = "http://cdn.example/track.mp3"};
    network_request_t request;
    network_http_fake_expect(true, ESP_OK);
    assert(network_request_init(&request, &plain, true) == ESP_ERR_INVALID_STATE);
    assert(s_client.url == NULL);

    char url[MUSIC_SERVICE_URL_BYTES];
    _mock_urls("a//b.mp3?sign=abc%2Bdef&v=1+2", "", "[\"http://cdn.example/\"]");
    assert(_fetch(url, sizeof(url)) == ESP_OK);
    const char *expected = "https://cdn.example/a//b.mp3?sign=abc%2Bdef&v=1+2";
    _expect_route(url, expected, NETWORK_ROUTE_PHONE);
    network_service_set_wifi(1U);
    _expect_route(url, expected, NETWORK_ROUTE_WIFI);
    _expect_route(plain.url, plain.url, NETWORK_ROUTE_WIFI);

    network_service_set_wifi(0U);
    _mock_urls("/track.mp3", "", "[\"http://first.example/\",\"https://secure.example\"]");
    assert(_fetch(url, sizeof(url)) == ESP_OK);
    _expect_route(url, "https://secure.example/track.mp3", NETWORK_ROUTE_PHONE);
}

static void _expect_url(const char *expected)
{
    char url[MUSIC_SERVICE_URL_BYTES];
    assert(_fetch(url, sizeof(url)) == ESP_OK);
    assert(strcmp(url, expected) == 0);
}

static void test_relative_urls(void)
{
    _mock_urls("track.mp3", "", "[\"http://ws.example/\",\"http://cdn.example:80\"]");
    _expect_url("https://cdn.example/track.mp3");
    _mock_urls("/track.mp3", "", "[\"https://cdn.example/prefix/\"]");
    _expect_url("https://cdn.example/prefix/track.mp3");
    _mock_urls("track.mp3", "", "[\"https://cdn.example:443/prefix\"]");
    _expect_url("https://cdn.example:443/prefix/track.mp3");
    _mock_urls("track.mp3", "", "[null,\"\",\"https://bad.example:8443/\","
               "\"https://192.0.2.1/\",\"http://ws.example/\"]");
    _expect_url("https://ws.example/track.mp3");
}

static void test_absolute_and_wifi_urls(void)
{
    _mock_urls("http://media.example:80/track.mp3?sign=1", "other.mp3", "[]");
    _expect_url("https://media.example/track.mp3?sign=1");
    _mock_urls("https://media.example/a//b.mp3?sign=2", "", "null");
    _expect_url("https://media.example/a//b.mp3?sign=2");
    _mock_urls("", "http://wifi.example/track.mp3?sign=3", "[]");
    _expect_url("https://wifi.example/track.mp3?sign=3");
    _mock_urls("", "https://wifi.example/track.mp3?sign=4", "[]");
    _expect_url("https://wifi.example/track.mp3?sign=4");
    _mock_urls("", "/wifi/track.mp3?sign=5", "[\"http://ignored.example/\"]");
    _expect_url("https://isure.stream.qqmusic.qq.com/wifi/track.mp3?sign=5");
    _mock_urls("", "track.mp3", "[]");
    _expect_url("https://isure.stream.qqmusic.qq.com/track.mp3");
}

static void test_missing_or_invalid_urls(void)
{
    char url[MUSIC_SERVICE_URL_BYTES];
    strcpy(s_response_body, "{\"req_0\":{\"code\":0,\"data\":{\"midurlinfo\":[{}]}}}");
    assert(_fetch(url, sizeof(url)) == ESP_ERR_NOT_FOUND);
    _mock_urls("track.mp3", "", "null");
    assert(_fetch(url, sizeof(url)) == ESP_ERR_INVALID_RESPONSE);
    _mock_urls("track.mp3", "", "[\"ftp://cdn.example/\",\"https://\"]");
    assert(_fetch(url, sizeof(url)) == ESP_ERR_INVALID_RESPONSE);
    _mock_urls("https://cdn.example:8443/track.mp3", "", "[]");
    assert(_fetch(url, sizeof(url)) == ESP_ERR_INVALID_RESPONSE);
}

static void test_url_capacity(void)
{
    char url[MUSIC_SERVICE_URL_BYTES];
    const char expected[] = "https://cdn.example/track.mp3";
    _mock_urls("track.mp3", "", "[\"http://cdn.example/\"]");
    assert(_fetch(url, sizeof(expected)) == ESP_OK && strcmp(url, expected) == 0);
    assert(_fetch(url, sizeof(expected) - 1U) == ESP_ERR_INVALID_SIZE && !url[0]);

    char long_url[MUSIC_SERVICE_URL_BYTES + 1U];
    const char prefix[] = "https://cdn.example/track.mp3?sign=";
    memset(long_url, 'a', sizeof(long_url) - 1U);
    memcpy(long_url, prefix, sizeof(prefix) - 1U);
    long_url[sizeof(long_url) - 1U] = '\0';
    _mock_urls(long_url, "", "[]");
    assert(_fetch(url, sizeof(url)) == ESP_ERR_INVALID_SIZE && !url[0]);
    _mock_urls("", long_url, "[]");
    assert(_fetch(url, sizeof(url)) == ESP_ERR_INVALID_SIZE && !url[0]);
}

static void test_stream_format(void)
{
    assert(_music_stream_is_flac("https://cdn.example/track.flac"));
    assert(_music_stream_is_flac("https://cdn.example/track.FlAc?sign=a#start"));
    assert(_music_stream_is_flac("track.FLAC#fragment"));
    assert(!_music_stream_is_flac("track.flac.mp3?name=other.flac"));
    assert(!_music_stream_is_flac("a"));

    uint8_t samples[] =
    {
        0x00, 0x00, 0x80, 0xFF, 0xFF, 0xFF, 0x00, 0x00, 0x00,
        0xAB, 0x34, 0x12, 0xFF, 0xFF, 0x7F,
    };
    const uint8_t expected[] =
    {
        0x00, 0x80, 0xFF, 0xFF, 0x00, 0x00, 0x34, 0x12, 0xFF, 0x7F,
    };
    assert(_music_stream_pcm24_to_pcm16(samples, sizeof(samples) - 1U) == 0U);
    assert(_music_stream_pcm24_to_pcm16(samples, sizeof(samples)) == sizeof(expected));
    assert(memcmp(samples, expected, sizeof(expected)) == 0);
}

int main(void)
{
    test_stream_format();
    test_playback_routes();
    test_relative_urls();
    test_absolute_and_wifi_urls();
    test_missing_or_invalid_urls();
    test_url_capacity();
    return 0;
}
