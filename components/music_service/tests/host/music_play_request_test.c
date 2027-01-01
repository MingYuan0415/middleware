#include <assert.h>
#include <stdlib.h>

#include "../../src/music_service.c"

static bool s_locked;
static bool s_full;
static music_api_command_t s_request;
static unsigned s_player_events;
static unsigned s_stops;
static const struct audio_service_output *s_output;
static uint32_t s_output_hold;
static unsigned s_output_calls;
static unsigned s_audio_releases;
static unsigned s_pause_calls;
static bool s_pause;
static uint32_t s_finished_generation;

uint32_t esp_random(void)
{
    return 1;
}

int64_t esp_timer_get_time(void)
{
    return 1000000;
}

BaseType_t xSemaphoreTake(SemaphoreHandle_t semaphore, TickType_t timeout)
{
    assert(semaphore == s_music.lock && timeout == portMAX_DELAY && !s_locked);
    s_locked = true;
    return pdTRUE;
}

BaseType_t xSemaphoreGive(SemaphoreHandle_t semaphore)
{
    assert(semaphore == s_music.lock && s_locked);
    s_locked = false;
    return pdTRUE;
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t timeout)
{
    const music_api_command_t *command = item;
    assert(queue == s_music.api_queue);
    if (command->type == MUSIC_API_CMD_TOGGLE)
    {
        assert(!s_locked && timeout == pdMS_TO_TICKS(100));
    }
    else if (command->type != MUSIC_API_CMD_QUEUE_REMOVE)
    {
        assert(s_locked && timeout == 0U);
    }
    if (s_full)
    {
        return pdFALSE;
    }
    s_request = *command;
    return pdTRUE;
}

esp_err_t event_bus_publish(event_bus_msg_id_t msg_id, uint32_t sub_type,
                            const void *payload, size_t size, uint32_t flags)
{
    assert(!s_locked && msg_id == MUSIC_SERVICE_MSG);
    assert(payload != NULL && size == sizeof(music_service_event_t));
    assert(flags == EVENT_BUS_PUBLISH_FLAG_UI_LATEST);
    if (sub_type == MUSIC_SERVICE_MSG_SUB_TYPE_PLAYER)
    {
        ++s_player_events;
    }
    return ESP_OK;
}

esp_err_t music_stream_stop(void)
{
    assert(!s_locked);
    ++s_stops;
    return ESP_OK;
}

bool music_stream_set_output(const struct audio_service_output *output, uint32_t hold_generation)
{
    s_output = output;
    s_output_hold = hold_generation;
    ++s_output_calls;
    return hold_generation && s_music.play_valid;
}

bool music_stream_set_paused(uint32_t generation, bool paused)
{
    assert(s_locked && generation == s_music.player.play_generation);
    ++s_pause_calls;
    s_pause = paused;
    s_output_hold = paused ? generation : 0;
    return paused && s_music.play_valid;
}

void music_stream_release_paused_audio(void)
{
    assert(!s_locked);
    ++s_audio_releases;
}

bool music_stream_is_playing(void)
{
    return false;
}

esp_err_t music_stream_get_status(music_stream_status_t *status)
{
    *status = (music_stream_status_t)
    {
        .generation = s_finished_generation, .state = MUSIC_PLAYBACK_IDLE
    };
    return s_finished_generation ? ESP_OK : ESP_ERR_INVALID_STATE;
}

void *heap_caps_calloc(size_t count, size_t size, uint32_t caps)
{
    (void)caps;
    return calloc(count, size);
}

void heap_caps_free(void *memory)
{
    free(memory);
}

int main(void)
{
    StaticSemaphore_t lock = {0};
    StaticQueue_t commands = {0};
    s_music.lock = &lock;
    s_music.api_queue = &commands;
    s_music.initialized = true;
    network_service_set_wifi(1U);
    assert(network_service_wifi_idle(true, 1000));
    network_service_set_wifi(0);
    assert(music_service_lock() == ESP_OK);
    assert(!_music_service_request_network_locked());
    music_service_unlock();
    assert(!network_service_wifi_idle(true, 1000));
    network_service_reset();
    s_music.credential_state = MUSIC_CREDENTIAL_VALIDATED;
    s_music.credential_generation = 1U;
    s_music.status.state = MUSIC_SERVICE_STATE_READY;
    const music_playlist_ref_t playlist = {.id = 123U};
    assert(music_service_play_playlist(&playlist, 0U) == ESP_OK);
    assert(!s_music.play_valid && music_service_is_playing());
    const uint32_t first = s_request.token;
    _music_service_player_error(1U, first, MUSIC_SERVICE_FAILURE_NETWORK);
    music_player_status_t status;
    assert(music_service_get_player_status(&status) == ESP_OK);
    assert(status.state == MUSIC_PLAYBACK_ERROR && status.title[0] == '\0');
    assert(status.failure == MUSIC_SERVICE_FAILURE_NETWORK && status.play_generation == 0U);
    assert(!music_service_is_playing() && s_stops == 1U && s_player_events == 2U);

    music_playlist_snapshot_t *snapshot = music_snapshot_alloc(sizeof(*snapshot), NULL);
    assert(snapshot != NULL);
    snapshot->count = 1U;
    assert(music_service_play_playlist_snapshot(snapshot, 0U) == ESP_OK);
    assert(music_snapshot_refcount(snapshot) == 2U);
    music_snapshot_release(s_request.playlist_snapshot);
    const uint32_t second = s_request.token;
    assert(second != first);
    s_full = true;
    assert(music_service_play_playlist_snapshot(snapshot, 0U) == ESP_ERR_TIMEOUT);
    assert(music_snapshot_refcount(snapshot) == 1U);
    music_snapshot_release(snapshot);
    _music_service_player_error(1U, first, MUSIC_SERVICE_FAILURE_NETWORK);
    _music_service_player_error(2U, second, MUSIC_SERVICE_FAILURE_API);
    assert(music_service_get_player_status(&status) == ESP_OK);
    assert(status.state == MUSIC_PLAYBACK_BUFFERING && status.play_generation == second);
    assert(music_service_is_playing() && s_stops == 1U && s_player_events == 3U);
    _music_service_player_error(1U, second, MUSIC_SERVICE_FAILURE_INTERNAL);
    assert(!music_service_is_playing() && s_stops == 2U && s_player_events == 4U);

    s_full = false;
    music_queue_snapshot_t queue = {.total = 1U, .count = 1U};
    s_music.queue = &queue;
    s_music.queue_total = 1U;
    assert(music_service_queue_play(0U) == ESP_OK);
    assert(_music_service_playback_current(s_request.token));
    assert(music_service_play_playlist(&playlist, 0U) == ESP_OK);
    const uint32_t pending = s_request.token;
    assert(music_service_queue_remove(0U) == ESP_OK);
    assert(s_request.token == pending);
    _music_service_player_error(1U, pending, MUSIC_SERVICE_FAILURE_NETWORK);
    assert(!music_service_is_playing());
    assert(music_service_queue_play(0U) == ESP_OK);
    music_service_stream_failed(MUSIC_SERVICE_FAILURE_DECODE, s_request.token);
    assert(!music_service_is_playing());
    assert(music_service_queue_play(0U) == ESP_OK);
    assert(_music_service_playback_current(s_request.token));
    const uint32_t interrupted = s_request.token;
    music_service_stream_failed(MUSIC_SERVICE_FAILURE_NETWORK, interrupted);
    assert(music_service_get_player_status(&status) == ESP_OK);
    assert(status.state == MUSIC_PLAYBACK_ERROR && status.failure == MUSIC_SERVICE_FAILURE_NETWORK);
    assert(s_music.credential_state == MUSIC_CREDENTIAL_VALIDATED);
    assert(!music_service_is_playing() && s_request.token == interrupted);
    assert(music_service_set_paused(false) == ESP_ERR_INVALID_STATE);
    assert(music_service_queue_play(0U) == ESP_OK);
    assert(s_request.token != interrupted && _music_service_playback_current(s_request.token));

    const uint32_t generation = s_music.player.play_generation;
    assert(music_service_play_pause() == ESP_OK);
    assert(s_request.type == MUSIC_API_CMD_TOGGLE && s_request.token == generation);
    /* A full API queue must not delay a remote pause or allow an older
     * toggle to undo it when the fetch returns. */
    s_full = true;
    assert(music_service_set_paused(true) == ESP_OK);
    assert(s_pause && s_pause_calls == 1U && s_audio_releases == 1U);
    assert(!music_service_is_playing() && s_output_hold == generation);
    assert(_music_service_apply_transport(&s_request, false) == ESP_ERR_INVALID_STATE);
    assert(music_service_set_paused(true) == ESP_OK);
    assert(s_pause_calls == 1U && s_audio_releases == 1U);
    assert(music_service_set_paused(false) == ESP_OK);
    assert(!s_pause && s_pause_calls == 2U && music_service_is_playing());
    s_full = false;
    assert(music_service_play_pause() == ESP_OK);
    const music_api_command_t stale = s_request;

    /* A lost sink also holds a request whose URL has not arrived yet. */
    const audio_service_output_t external = {0};
    for (unsigned ready = 0; ready <= 1; ++ready)
    {
        const unsigned events = s_player_events;
        const unsigned calls = s_output_calls;
        s_music.play_valid = ready;
        s_music.player.state = MUSIC_PLAYBACK_BUFFERING;
        atomic_store(&s_playing, true);
        music_service_set_output(&external);
        assert(s_output == &external && !s_output_hold && s_output_calls == calls + 1);
        assert(music_service_is_playing());
        music_service_set_output(NULL);
        assert(!s_output && s_output_hold == generation && s_output_calls == calls + 2);
        assert(s_music.player.state == MUSIC_PLAYBACK_PAUSED);
        assert(!music_service_is_playing() && s_player_events == events + 1);

        s_music.play_valid = true;
        music_service_set_output(&external);
        assert(_music_service_apply_transport(&stale, false) == ESP_ERR_INVALID_STATE);
        assert(s_pause_calls == 2U && !music_service_is_playing());
        const music_song_t song = { .duration_ms = 30000 };
        _music_service_set_queue_player(&song, 0, 1, generation);
        assert(s_music.player.state == MUSIC_PLAYBACK_PAUSED);
        assert(s_music.player.duration_ms == 30000 && !music_service_is_playing());
    }
    assert(s_audio_releases == 2U);
    /* A natural end racing the disconnect cannot enqueue the next song or
     * discard the queue and paused position. A newer play also wins. */
    s_music.player.mode = MUSIC_PLAY_MODE_REPEAT_ONE;
    const unsigned stopped = s_stops;
    s_finished_generation = generation;
    music_service_stream_finished(generation);
    assert(s_music.play_generation == generation && s_music.player.state == MUSIC_PLAYBACK_PAUSED);
    assert(s_stops == stopped && s_music.queue == &queue);
    assert(music_service_get_player_status(&status) == ESP_OK && status.state == MUSIC_PLAYBACK_PAUSED);
    assert(music_service_set_paused(true) == ESP_OK);
    assert(s_pause_calls == 2U && s_music.play_generation == generation);
    assert(music_service_set_paused(false) == ESP_OK);
    assert(s_pause_calls == 2U && s_request.type == MUSIC_API_CMD_QUEUE_PLAY && s_request.token != generation);
    const uint32_t newer = s_request.token;
    music_service_stream_finished(generation);
    assert(s_music.play_generation == newer && s_stops == stopped);
    s_music.play_skip_count = 1;
    music_service_stream_finished(newer);
    assert(s_request.token != newer && s_request.type == MUSIC_API_CMD_QUEUE_PLAY);
    assert(s_music.play_skip_count == 0 && s_music.player.state == MUSIC_PLAYBACK_BUFFERING);

    /* Leave A in the decoder queue until B is resolving and the sink is lost. */
    const uint32_t queued = s_request.token;
    music_service_set_output(&external);
    assert(music_service_play_playlist(&playlist, 0U) == ESP_OK);
    const uint32_t resolving = s_request.token;
    assert(!s_music.play_valid && music_service_is_playing());
    assert(music_service_set_paused(true) == ESP_OK);
    assert(s_output_hold == resolving && !music_service_is_playing());
    assert(_music_stream_start_state(resolving, queued, s_output_hold) == MUSIC_PLAYBACK_PAUSED);
    assert(s_request.type == MUSIC_API_CMD_PLAY && s_request.token == resolving);
    assert(music_service_set_paused(false) == ESP_OK);
    assert(!s_output_hold && music_service_is_playing());
    music_service_set_output(NULL);
    assert(s_output_hold == resolving && !s_output && !music_service_is_playing());
    assert(_music_stream_start_state(queued, 0, s_output_hold) == MUSIC_PLAYBACK_IDLE);
    assert(_music_stream_start_state(resolving, queued, s_output_hold) == MUSIC_PLAYBACK_PAUSED);
    assert(_music_stream_start_state(resolving, queued, 0) == MUSIC_PLAYBACK_BUFFERING);
    assert(_music_stream_start_state(resolving + 1U, resolving, s_output_hold) == MUSIC_PLAYBACK_BUFFERING);
    assert(_music_stream_start_state(resolving, resolving, 0) == MUSIC_PLAYBACK_IDLE);
    assert(_music_stream_start_state(UINT32_MAX, 0, 1) == MUSIC_PLAYBACK_IDLE);
    assert(_music_stream_start_state(1, UINT32_MAX, 1) == MUSIC_PLAYBACK_PAUSED);
    assert(music_service_play_pause() == ESP_OK);
    assert(_music_service_apply_transport(&s_request, false) == ESP_OK);
    assert(music_service_is_playing() && !s_output_hold);
    return 0;
}
