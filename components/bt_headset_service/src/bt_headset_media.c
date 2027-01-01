#include "bt_headset_media.h"

#define MEDIA_ACK_MS 1000U
#define MEDIA_RETRY_MS 150U
#define MEDIA_ATTEMPTS 5U

static void _command(bt_headset_media_t *media, esp_a2d_media_ctrl_t command, uint32_t now)
{
    if (esp_a2d_media_ctrl(command) == ESP_OK)
    {
        media->pending = command;
        if (command == ESP_A2D_MEDIA_CTRL_SUSPEND)
        {
            media->suspending = true;
        }
        media->deadline = now + MEDIA_ACK_MS;
    }
    else
    {
        ++media->failures;
        media->deadline = now + MEDIA_RETRY_MS;
    }
}

bool bt_headset_media_poll(bt_headset_media_t *media, uint32_t request, uint32_t now)
{
    if (request != media->paused_request)
    {
        media->paused_request = 0;
    }
    const bool requested = request && !media->paused_request;
    if (!media->pending && requested == media->streaming)
    {
        media->failures = 0;
        media->deadline = 0;
        return false;
    }
    if ((media->pending || media->deadline) && (int32_t)(now - media->deadline) < 0)
    {
        return false;
    }
    if (media->pending)
    {
        /* Resume must probe the SDK if both suspend callbacks were lost.
         * START is idempotent when the stream is already running. */
        if (requested && media->pending == ESP_A2D_MEDIA_CTRL_SUSPEND)
        {
            media->streaming = false;
        }
        media->pending = ESP_A2D_MEDIA_CTRL_NONE;
        ++media->failures;
        if (requested == media->streaming)
        {
            return false;
        }
    }
    if (media->failures >= MEDIA_ATTEMPTS)
    {
        media->failures = 0;
        media->deadline = now + MEDIA_ACK_MS;
        return requested;
    }
    _command(media, requested ? ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY : ESP_A2D_MEDIA_CTRL_SUSPEND, now);
    return false;
}

void bt_headset_media_ack(bt_headset_media_t *media, esp_a2d_media_ctrl_t command,
                          esp_a2d_media_ctrl_ack_t status, uint32_t request, uint32_t now)
{
    if (command != media->pending || command == ESP_A2D_MEDIA_CTRL_NONE)
    {
        return;
    }
    media->pending = ESP_A2D_MEDIA_CTRL_NONE;
    media->deadline = 0;
    if (command == ESP_A2D_MEDIA_CTRL_SUSPEND && status == ESP_A2D_MEDIA_CTRL_ACK_FAILURE)
    {
        media->suspending = false;
    }
    if (status != ESP_A2D_MEDIA_CTRL_ACK_SUCCESS)
    {
        ++media->failures;
        media->deadline = now + MEDIA_RETRY_MS;
    }
    else if (command == ESP_A2D_MEDIA_CTRL_CHECK_SRC_RDY)
    {
        if (request && request != media->paused_request && !media->streaming)
        {
            _command(media, ESP_A2D_MEDIA_CTRL_START, now);
        }
    }
    else
    {
        media->streaming = command == ESP_A2D_MEDIA_CTRL_START;
        media->failures = 0;
    }
}

bool bt_headset_media_state(bt_headset_media_t *media, bool streaming, uint32_t request)
{
    /* Audio states arrive in order. Command ACKs can overtake them, even
     * the ACK for a subsequent START. Retire the local intent on the state
     * event, or when a new STARTED proves the old state was lost. */
    const bool remote = !streaming && media->streaming && !media->suspending;
    media->streaming = streaming;
    if (!streaming || media->pending != ESP_A2D_MEDIA_CTRL_SUSPEND)
    {
        media->suspending = false;
    }
    if (remote)
    {
        /* A rapid release and reacquire can occur between worker polls. */
        media->paused_request = request;
        media->pending = ESP_A2D_MEDIA_CTRL_NONE;
        media->deadline = 0;
    }
    return remote;
}
