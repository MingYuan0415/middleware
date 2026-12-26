#include "network_http.h"
#include "sdkconfig.h"

#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS

#define DBG_TAG "dln_probe"
#include "mt_log.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include "device_link_network.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"

#define PROBE_BUFFER 4096U
#define PROBE_PRELOAD (64U * 1024)
#define PROBE_TIMEOUT_MS 12000
#define PROBE_INTERNAL (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define PROBE_SLOTS 4
#define PROBE_PUBLIC_HOST "www.mi.com"
#define PROBE_FIXTURE "https://bench.microtech.test"

typedef struct probe_job
{
    uint8_t id;
    uint32_t param;
    bool cancel;
    network_http_t *http;
    dln_connection_t *tcp;
} probe_job_t;

typedef struct probe_progress
{
    int64_t start;
    int64_t first;
    int64_t playing;
    int64_t next_log;
    uint32_t rate;
    uint32_t count;
    uint32_t underruns;
    size_t min_heap;
    size_t min_largest;
    size_t min_psram;
} probe_progress_t;

static probe_job_t s_jobs[PROBE_SLOTS];
static SemaphoreHandle_t s_lock;

static int64_t _probe_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static uint32_t _probe_idle_us(void)
{
    uint32_t total = 0;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
    for (int core = 0; core < configNUMBER_OF_CORES; ++core)
    {
        TaskStatus_t status;
        vTaskGetInfo(xTaskGetIdleTaskHandleForCore(core), &status, pdFALSE, eInvalid);
        total += (uint32_t)status.ulRunTimeCounter;
    }
#endif
    return total;
}

static void _probe_memory(probe_progress_t *progress)
{
    const size_t heap = heap_caps_get_free_size(PROBE_INTERNAL);
    if (heap < progress->min_heap)
    {
        progress->min_heap = heap;
    }
    const size_t block = heap_caps_get_largest_free_block(PROBE_INTERNAL);
    if (block < progress->min_largest)
    {
        progress->min_largest = block;
    }
    const size_t psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    if (psram < progress->min_psram)
    {
        progress->min_psram = psram;
    }
}

static bool _probe_cancelled(probe_job_t *job)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool cancelled = job->cancel;
    xSemaphoreGive(s_lock);
    return cancelled;
}

static bool _probe_tcp(probe_job_t *job, probe_progress_t *progress)
{
    for (uint32_t i = 0; i < job->param; ++i)
    {
        dln_connection_t *connection = NULL;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        esp_err_t err = job->cancel ? ESP_ERR_INVALID_STATE :
                        dln_connect_begin(PROBE_PUBLIC_HOST, 443, false, &connection);
        job->tcp = connection;
        xSemaphoreGive(s_lock);
        if (err == ESP_OK)
        {
            err = dln_connect_wait(connection, PROBE_TIMEOUT_MS);
        }
        _probe_memory(progress);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        job->tcp = NULL;
        xSemaphoreGive(s_lock);
        if (err != ESP_OK)
        {
            dln_cancel(connection);
        }
        dln_close(connection);
        if (err != ESP_OK || (i + 1) % 10 == 0)
        {
            LOG_I("DLN_PROBE id=1 cycle=%" PRIu32 " err=%d heap=%u psram=%u", i + 1, err,
                  (unsigned)heap_caps_get_free_size(PROBE_INTERNAL),
                  (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        }
        if (err != ESP_OK)
        {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(600));
    }
    return true;
}

/* Bytes have already been checked. Model a bounded consumer using the original arrival times. */
static void _probe_playback(probe_progress_t *progress, int64_t now)
{
    if (!progress->playing)
    {
        if (progress->count >= PROBE_PRELOAD)
        {
            progress->playing = now;
        }
        return;
    }
    int64_t consumed = (now - progress->playing) * progress->rate / 1000;
    if (consumed > progress->count)
    {
        ++progress->underruns;
        progress->playing = now - (int64_t)progress->count * 1000 / progress->rate;
    }
}

static bool _probe_pace(probe_job_t *job, probe_progress_t *progress, uint32_t reserve)
{
    if (!progress->rate || !progress->playing)
    {
        return true;
    }
    int64_t until = progress->playing +
                    ((int64_t)progress->count - reserve) * 1000 / progress->rate;
    int64_t left = until - _probe_ms();
    while (left > 0)
    {
        if (_probe_cancelled(job))
        {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(left > 100 ? 100 : left) + 1);
        left = until - _probe_ms();
    }
    return true;
}

static bool _probe_download(probe_job_t *job, uint32_t expected, probe_progress_t *progress)
{
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    unsigned char digest[32];
    size_t length = 0;
    bool ok = false;
    unsigned char *buffer = heap_caps_malloc(PROBE_BUFFER, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer || psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS)
    {
        goto exit;
    }
    esp_http_client_handle_t client = network_http_client(job->http);
    while (progress->count < expected)
    {
        if (!_probe_pace(job, progress, PROBE_PRELOAD - PROBE_BUFFER) || _probe_cancelled(job))
        {
            goto exit;
        }
        int n = esp_http_client_read(client, (char *)buffer, PROBE_BUFFER);
        if (n <= 0)
        {
            goto exit;
        }
        int64_t now = _probe_ms();
        if (!progress->first)
        {
            progress->first = now;
        }
        if (progress->rate)
        {
            _probe_playback(progress, now);
        }
        for (int i = 0; i < n; ++i)
        {
            uint32_t index = progress->count + i;
            if (buffer[i] != (uint8_t)(index * 31 + (index >> 8) + 165))
            {
                goto exit;
            }
        }
        if (psa_hash_update(&hash, buffer, n) != PSA_SUCCESS)
        {
            goto exit;
        }
        progress->count += n;
        _probe_memory(progress);
        if (now >= progress->next_log)
        {
            LOG_I("DLN_PROBE id=%u bytes=%" PRIu32 " ms=%" PRId64 " stalls=%" PRIu32 " heap=%u",
                  job->id, progress->count, now - progress->start, progress->underruns,
                  (unsigned)heap_caps_get_free_size(PROBE_INTERNAL));
            progress->next_log = now + 30000;
        }
    }
    if (progress->count != expected || !esp_http_client_is_complete_data_received(client) ||
            psa_hash_finish(&hash, digest, sizeof(digest), &length) != PSA_SUCCESS ||
            length != sizeof(digest) || !_probe_pace(job, progress, 0))
    {
        goto exit;
    }
    char hex[65];
    for (int i = 0; i < sizeof(digest); ++i)
    {
        snprintf(&hex[i * 2], 3, "%02x", digest[i]);
    }
    LOG_I("DLN_PROBE id=%u sha256=%s", job->id, hex);
    ok = true;
exit:
    psa_hash_abort(&hash);
    free(buffer);
    return ok;
}

static bool _probe_https(probe_job_t *job, probe_progress_t *progress)
{
    esp_http_client_config_t config =
    {
        .url = "https://" PROBE_PUBLIC_HOST "/",
        .timeout_ms = PROBE_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .disable_auto_redirect = true,
        .buffer_size = PROBE_BUFFER,
        .buffer_size_tx = 1024,
    };
    uint32_t expected = 0;
#if NETWORK_HTTP_PROBE_CA
    char url[96];
#endif
    if (job->id != 2)
    {
#if NETWORK_HTTP_PROBE_CA
        if (job->id == 4)
        {
            snprintf(url, sizeof(url), PROBE_FIXTURE "/long/%" PRIu32, job->param);
            config.url = url;
            progress->rate = job->param * 125;
            expected = progress->rate * 1800;
        }
        else if (job->id == 9)
        {
            config.url = PROBE_FIXTURE "/delayed";
            config.timeout_ms = 2000;
        }
        else if (job->id == 3)
        {
            config.url = PROBE_FIXTURE "/bytes";
            expected = 10 * 1024 * 1024;
        }
        else
        {
            config.url = PROBE_FIXTURE "/short";
            expected = 65536;
        }
#else
        return false;
#endif
    }
    network_http_t *http = NULL;
    esp_err_t err = network_http_init(&config, true, job->id == 4, &http);
    if (err != ESP_OK)
    {
        return false;
    }
    bool ok = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    job->http = http;
    bool cancelled = job->cancel;
    xSemaphoreGive(s_lock);
    esp_http_client_handle_t client = network_http_client(http);
    esp_http_client_set_header(client, "Connection", "close");
    err = cancelled ? ESP_ERR_INVALID_STATE : esp_http_client_open(client, 0);
    _probe_memory(progress);
    if (job->id == 8)
    {
        ok = err != ESP_OK && network_http_error(http) == ESP_ERR_INVALID_RESPONSE;
        goto exit;
    }
    if (err != ESP_OK)
    {
        goto exit;
    }
    int64_t length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    LOG_I("DLN_PROBE id=%u status=%d length=%" PRId64, job->id, status, length);
    if (job->id == 2)
    {
        ok = length >= 0 && status >= 200 && status < 400;
    }
    else if (job->id == 9)
    {
        const int64_t elapsed = _probe_ms() - progress->start;
        ok = length < 0 && network_http_error(http) == ESP_ERR_TIMEOUT &&
             elapsed >= 1950 && elapsed < 2400;
    }
    else if (status == 200 && length == expected)
    {
        if (job->id == 3 || job->id == 4)
        {
            network_http_stream_body(http);
        }
        ok = _probe_download(job, expected, progress);
    }
exit:
    if (!ok || job->id == 8)
    {
        LOG_I("DLN_PROBE id=%u result=%d cause=%d", job->id, err, network_http_error(http));
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    job->http = NULL;
    xSemaphoreGive(s_lock);
    network_http_cleanup(http);
    return ok;
}

static void _probe_run(void *param)
{
    probe_job_t *job = param;
    probe_progress_t progress =
    {
        .start = _probe_ms(),
        .next_log = _probe_ms() + 30000,
        .min_heap = SIZE_MAX,
        .min_largest = SIZE_MAX,
        .min_psram = SIZE_MAX,
    };
    _probe_memory(&progress);
    const uint32_t idle = _probe_idle_us();
    LOG_I("DLN_PROBE id=%u param=%" PRIu32 " start=1 heap=%u psram=%u", job->id, job->param,
          (unsigned)progress.min_heap, (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    bool ok = job->id == 1 ? _probe_tcp(job, &progress) : _probe_https(job, &progress);
    const uint32_t idle_delta = _probe_idle_us() - idle;
    int load_permille = -1;
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS && CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER
    const int64_t capacity_us = (_probe_ms() - progress.start) * 1000 * configNUMBER_OF_CORES;
    if (capacity_us > 0 && idle_delta <= capacity_us)
    {
        load_permille = 1000 - (int)((uint64_t)idle_delta * 1000 / capacity_us);
    }
#else
    (void)idle_delta;
#endif
    LOG_I("DLN_PROBE id=%u load_permille=%d min_block=%u min_psram=%u", job->id,
          load_permille, (unsigned)progress.min_largest, (unsigned)progress.min_psram);
    LOG_I("DLN_PROBE id=%u done=1 ok=%d bytes=%" PRIu32 " ms=%" PRId64 " first_ms=%" PRId64
          " stalls=%" PRIu32 " min_heap=%u heap=%u psram=%u stack=%u",
          job->id, ok && !progress.underruns, progress.count, _probe_ms() - progress.start,
          progress.first ? progress.first - progress.start : 0, progress.underruns,
          (unsigned)progress.min_heap, (unsigned)heap_caps_get_free_size(PROBE_INTERNAL),
          (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
          (unsigned)uxTaskGetStackHighWaterMark(NULL));
    xSemaphoreTake(s_lock, portMAX_DELAY);
    *job = (probe_job_t)
    {
        0
    };
    xSemaphoreGive(s_lock);
    vTaskDeleteWithCaps(NULL);
}

bool network_http_diagnostic(uint8_t id, uint32_t param)
{
    if (id < 1 || id > 9 || (id == 1 && (param < 1 || param > 100)) ||
            (id == 4 && param != 128 && param != 320))
    {
        return false;
    }
    /* Trigger dispatch is serialized by the Device Link control worker. */
    if (!s_lock)
    {
        s_lock = xSemaphoreCreateMutex();
        if (!s_lock)
        {
            return false;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int needed = id == 7 ? (param == 4 ? 4 : 2) : 1;
    for (size_t i = 0; i < PROBE_SLOTS; ++i)
    {
        probe_job_t *job = &s_jobs[i];
        if (id == 6)
        {
            if (job->id)
            {
                job->cancel = true;
                network_http_cancel(job->http);
                dln_cancel(job->tcp);
            }
        }
        else if (needed && !job->id)
        {
            *job = (probe_job_t)
            {
                .id = id, .param = param
            };
            if (xTaskCreatePinnedToCoreWithCaps(_probe_run, "dln_probe", 9216, job, 5, NULL,
                                                CONFIG_MAIN_PROJECT_TASK_CORE_ID,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS)
            {
                job->id = 0;
                break;
            }
            --needed;
        }
    }
    xSemaphoreGive(s_lock);
    return id == 6 || !needed;
}

void network_http_diagnostic_stop(void)
{
    if (!s_lock)
    {
        return;
    }
    network_http_diagnostic(6, 0);
    for (;;)
    {
        bool active = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (size_t i = 0; i < PROBE_SLOTS; ++i)
        {
            active |= s_jobs[i].id != 0;
        }
        xSemaphoreGive(s_lock);
        if (!active)
        {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

#else

bool network_http_diagnostic(uint8_t id, uint32_t param)
{
    (void)id;
    (void)param;
    return false;
}

void network_http_diagnostic_stop(void)
{
}

#endif /* CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS */
