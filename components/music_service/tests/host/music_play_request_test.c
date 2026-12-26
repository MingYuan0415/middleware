#include <assert.h>
#include <stdlib.h>

#include "../../src/music_service.c"

static bool s_locked;
static bool s_full;
static music_api_command_t s_request;
static unsigned s_player_events;
static unsigned s_stops;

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
    if (command->type != MUSIC_API_CMD_QUEUE_REMOVE)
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

bool music_stream_is_playing(void)
{
    return false;
}

esp_err_t music_stream_get_status(music_stream_status_t *status)
{
    (void)status;
    return ESP_ERR_INVALID_STATE;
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
    assert(music_service_queue_play(0U) == ESP_OK);
    assert(s_request.token != interrupted && _music_service_playback_current(s_request.token));
    return 0;
}
