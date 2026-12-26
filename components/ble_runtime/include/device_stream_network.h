#ifndef __DEVICE_STREAM_NETWORK_H__
#define __DEVICE_STREAM_NETWORK_H__

#include <stdbool.h>
#include "device_stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Mutable fields of the Network Control read and notify value. */
typedef struct device_stream_network_status
{
    uint32_t request;
    uint8_t route;
    uint8_t flags;
} device_stream_network_status_t;

/**
 * @brief Network provider installed for a complete host lifetime.
 *
 * The host validates security, binding and generation before control writes.
 * ticket returns a nonzero sharing epoch for admission at ACCEPT and OPEN.
 * session borrows the stream on its worker. Other hooks must return promptly.
 * wake only signals I/O readiness and may be called with the stream lock held.
 * lost invalidates a generation, or all generations for zero.
 */
typedef struct device_stream_network
{
    void (*snapshot)(uint32_t generation, device_stream_network_status_t *status);
    esp_err_t (*control)(uint32_t generation, const uint8_t *bytes, size_t size);
    uint32_t (*ticket)(uint32_t generation);
    void (*session)(device_stream_t *stream, uint32_t generation, uint32_t ticket);
    void (*lost)(uint32_t generation);
    void (*wake)(void);
} device_stream_network_t;

/**
 * @brief Install a static provider before host startup or remove it after shutdown.
 * @param provider Static hooks, or NULL for removal.
 * @return ESP_OK, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE.
 */
esp_err_t device_stream_set_network(const device_stream_network_t *provider);

/** @brief Schedule a coalesced Network Control snapshot on the host task. */
void device_stream_network_changed(void);

/**
 * @brief Queue at most one SDU without waiting, preserving the precise accepted prefix.
 * @param stream Borrowed network stream.
 * @param bytes Source buffer.
 * @param size Positive number of bytes available.
 * @param sent Number queued, zero on failure.
 * @return ESP_OK on progress, ESP_ERR_TIMEOUT if full, or a terminal error.
 */
esp_err_t device_stream_network_send(device_stream_t *stream, const uint8_t *bytes, size_t size,
                                     size_t *sent);

#ifdef __cplusplus
}
#endif

#endif /* __DEVICE_STREAM_NETWORK_H__ */
