#include "ble_stream.h"

#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "psa/crypto.h"

#define DIAGNOSTIC_LIMIT (10U * 1024U * 1024U)

enum
{
    DIAGNOSTIC_ECHO = 1,
    DIAGNOSTIC_RECEIVE,
    DIAGNOSTIC_SEND,
    DIAGNOSTIC_DUPLEX,
};

typedef struct diagnostic_tx
{
    device_stream_t *stream;
    uint32_t length;
    SemaphoreHandle_t done;
    esp_err_t result;
} diagnostic_tx_t;

static esp_err_t _diagnostic_send(device_stream_t *stream, uint32_t length)
{
    uint8_t bytes[BLE_STREAM_TX_MAX];

    for (uint32_t offset = 0; offset < length;)
    {
        size_t size = length - offset;
        if (size > sizeof(bytes))
        {
            size = sizeof(bytes);
        }
        for (size_t j = 0; j < size; ++j)
        {
            uint32_t i = offset + j;
            bytes[j] = (uint8_t)(i * 31U + (i >> 8) + 0xa5U);
        }
        esp_err_t result = device_stream_write(stream, bytes, size, BLE_STREAM_IDLE_MS);
        if (result != ESP_OK)
        {
            return result;
        }
        offset += size;
    }
    return ESP_OK;
}

static void _diagnostic_tx(void *arg)
{
    diagnostic_tx_t *tx = arg;

    tx->result = _diagnostic_send(tx->stream, tx->length);
    if (tx->result != ESP_OK)
    {
        device_stream_close(tx->stream);
    }
    xSemaphoreGive(tx->done);
    vTaskDelete(NULL);
}

static esp_err_t _diagnostic_receive(device_stream_t *stream, uint32_t length,
                                     bool echo, psa_hash_operation_t *hash)
{
    uint8_t bytes[BLE_STREAM_MTU];

    while (length)
    {
        const size_t capacity = length < sizeof(bytes) ? length : sizeof(bytes);
        size_t n;
        esp_err_t result = device_stream_read(stream, bytes, capacity, &n, BLE_STREAM_IDLE_MS);
        if (result != ESP_OK)
        {
            return result;
        }
        if (psa_hash_update(hash, bytes, n) != PSA_SUCCESS)
        {
            return ESP_FAIL;
        }
        if (echo)
        {
            result = device_stream_write(stream, bytes, n, BLE_STREAM_IDLE_MS);
            if (result != ESP_OK)
            {
                return result;
            }
        }
        length -= n;
    }
    return ESP_OK;
}

static esp_err_t _diagnostic_transfer(device_stream_t *stream, uint8_t mode,
                                      uint32_t length, psa_hash_operation_t *hash)
{
    if (mode == DIAGNOSTIC_SEND)
    {
        return _diagnostic_send(stream, length);
    }
    if (mode != DIAGNOSTIC_DUPLEX)
    {
        return _diagnostic_receive(stream, length, mode == DIAGNOSTIC_ECHO, hash);
    }

    diagnostic_tx_t tx = {.stream = stream, .length = length, .done = xSemaphoreCreateBinary()};
    if (!tx.done)
    {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(_diagnostic_tx, "stream_tx", 3072U, &tx, 4U, NULL,
                                CONFIG_MAIN_PROJECT_TASK_CORE_ID) != pdPASS)
    {
        vSemaphoreDelete(tx.done);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t result = _diagnostic_receive(stream, length, false, hash);
    if (result != ESP_OK)
    {
        device_stream_close(stream);
    }
    xSemaphoreTake(tx.done, portMAX_DELAY);
    vSemaphoreDelete(tx.done);
    return result == ESP_OK ? tx.result : result;
}

static void _diagnostic_put_u32(uint8_t *bytes, uint32_t value)
{
    for (unsigned i = 0; i < 4; ++i)
    {
        bytes[i] = (uint8_t)(value >> (8U * i));
    }
}

esp_err_t ble_stream_diagnostics(device_stream_t *stream)
{
    uint8_t request[5];
    esp_err_t result = ble_stream_read_exact(stream, request, sizeof(request));
    if (result != ESP_OK)
    {
        return result;
    }
    const uint8_t mode = request[0];
    const uint32_t length = request[1] | ((uint32_t)request[2] << 8) |
                            ((uint32_t)request[3] << 16) | ((uint32_t)request[4] << 24);
    if (mode < DIAGNOSTIC_ECHO || mode > DIAGNOSTIC_DUPLEX || length > DIAGNOSTIC_LIMIT)
    {
        return ESP_ERR_INVALID_ARG;
    }
    psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
    uint8_t trailer[41] = {0};
    size_t digest_size = 0;

    if (psa_crypto_init() != PSA_SUCCESS || psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS)
    {
        return ESP_FAIL;
    }
    result = _diagnostic_transfer(stream, mode, length, &hash);
    if (result != ESP_OK ||
            psa_hash_finish(&hash, trailer + 1, 32, &digest_size) != PSA_SUCCESS ||
            digest_size != 32)
    {
        psa_hash_abort(&hash);
        return ESP_FAIL;
    }
    _diagnostic_put_u32(trailer + 33, heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    _diagnostic_put_u32(trailer + 37, heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    return device_stream_write(stream, trailer, sizeof(trailer), BLE_STREAM_IDLE_MS);
}

#endif
