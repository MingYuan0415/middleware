#include "network_service.h"

#ifdef ESP_PLATFORM
    #include "freertos/FreeRTOS.h"
    static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
    #define NETWORK_LOCK() portENTER_CRITICAL(&s_lock)
    #define NETWORK_UNLOCK() portEXIT_CRITICAL(&s_lock)
#else
    #include <pthread.h>
    static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
    #define NETWORK_LOCK() pthread_mutex_lock(&s_lock)
    #define NETWORK_UNLOCK() pthread_mutex_unlock(&s_lock)
#endif

#define NETWORK_RECHECK_MS INT64_C(60000)
#define NETWORK_REASSOCIATE_MS INT64_C(30000)

typedef struct network_state
{
    network_status_t status;
    uint32_t ipv4;
    unsigned failures;
    int64_t recheck_ms;
    bool probing;
    bool wifi_idle;
    unsigned wifi_requests;
    int64_t demand_until_ms;
    void (*notify)(void);
} network_state_t;

static network_state_t s_network;

static void _network_select(bool lease_changed)
{
    network_status_t *status = &s_network.status;
    network_route_t route = NETWORK_ROUTE_OFFLINE;
    status->wifi_available = s_network.ipv4 != 0U;
    if (status->wifi_available && (s_network.failures < 2U || !status->phone_available))
    {
        route = NETWORK_ROUTE_WIFI;
    }
    else if (status->phone_available)
    {
        route = NETWORK_ROUTE_PHONE;
    }
    if (route != status->route || (lease_changed && route == NETWORK_ROUTE_WIFI))
    {
        status->route = route;
        if (++status->generation == 0U)
        {
            ++status->generation;
        }
        s_network.probing = false;
    }
}

void network_service_reset(void)
{
    NETWORK_LOCK();
    s_network = (network_state_t)
    {
        0
    };
    NETWORK_UNLOCK();
}

void network_service_set_listener(void (*notify)(void))
{
    NETWORK_LOCK();
    s_network.notify = notify;
    NETWORK_UNLOCK();
}

void network_service_set_wifi(uint32_t ipv4)
{
    NETWORK_LOCK();
    const bool changed = s_network.ipv4 != ipv4;
    if (changed)
    {
        s_network.ipv4 = ipv4;
        s_network.failures = 0U;
        _network_select(true);
    }
    void (*notify)(void) = s_network.notify;
    NETWORK_UNLOCK();
    if (changed && notify)
    {
        notify();
    }
}

void network_service_set_phone(bool available, bool metered)
{
    NETWORK_LOCK();
    network_status_t *status = &s_network.status;
    metered = available && metered;
    const bool changed = status->phone_available != available || status->metered != metered;
    status->phone_available = available;
    status->metered = metered;
    _network_select(false);
    void (*notify)(void) = s_network.notify;
    NETWORK_UNLOCK();
    if (changed && notify)
    {
        notify();
    }
}

network_status_t network_service_get_status(void)
{
    NETWORK_LOCK();
    const network_status_t status = s_network.status;
    NETWORK_UNLOCK();
    return status;
}

bool network_service_wifi_idle(bool idle, int64_t now_ms)
{
    NETWORK_LOCK();
    const bool pause = idle && !s_network.wifi_requests && now_ms >= s_network.demand_until_ms;
    s_network.wifi_idle = pause;
    NETWORK_UNLOCK();
    return pause;
}

bool network_service_wifi_parked(void)
{
    NETWORK_LOCK();
    const bool parked = s_network.wifi_idle && !s_network.status.phone_available;
    NETWORK_UNLOCK();
    return parked;
}

static bool _request_wifi_locked(int64_t now_ms)
{
    if (!s_network.wifi_idle || s_network.status.phone_available)
    {
        return false;
    }
    s_network.demand_until_ms = now_ms + NETWORK_REASSOCIATE_MS;
    return true;
}

bool network_service_request_wifi(int64_t now_ms)
{
    NETWORK_LOCK();
    const bool requested = _request_wifi_locked(now_ms);
    NETWORK_UNLOCK();
    return requested;
}

static network_status_t _acquire_locked(int64_t now_ms)
{
    network_status_t request = s_network.status;
    if (s_network.wifi_idle)
    {
        request.route = request.phone_available ? NETWORK_ROUTE_PHONE : NETWORK_ROUTE_OFFLINE;
        request.wifi_available = false;
        return request;
    }
    if (request.route == NETWORK_ROUTE_PHONE && request.wifi_available &&
            !s_network.probing && now_ms >= s_network.recheck_ms)
    {
        s_network.probing = true;
        request.route = NETWORK_ROUTE_WIFI;
    }
    return request;
}

network_status_t network_service_acquire(int64_t now_ms)
{
    NETWORK_LOCK();
    const network_status_t request = _acquire_locked(now_ms);
    NETWORK_UNLOCK();
    return request;
}

network_status_t network_service_request_begin(int64_t now_ms)
{
    NETWORK_LOCK();
    const network_status_t request = _acquire_locked(now_ms);
    if (request.route == NETWORK_ROUTE_WIFI)
    {
        ++s_network.wifi_requests;
    }
    else if (request.route == NETWORK_ROUTE_OFFLINE)
    {
        (void)_request_wifi_locked(now_ms);
    }
    NETWORK_UNLOCK();
    return request;
}

void network_service_request_end(network_route_t route)
{
    if (route == NETWORK_ROUTE_WIFI)
    {
        NETWORK_LOCK();
        --s_network.wifi_requests;
        NETWORK_UNLOCK();
    }
}

void network_service_report(network_status_t request, network_result_t result, int64_t now_ms)
{
    if (request.route != NETWORK_ROUTE_WIFI)
    {
        return;
    }
    NETWORK_LOCK();
    void (*notify)(void) = NULL;
    if (request.generation == s_network.status.generation && s_network.ipv4)
    {
        s_network.probing = false;
        if (result == NETWORK_RESULT_SUCCESS)
        {
            s_network.failures = 0U;
        }
        else if (result == NETWORK_RESULT_FAILURE)
        {
            if (s_network.failures < 2U)
            {
                ++s_network.failures;
            }
            s_network.recheck_ms = now_ms + NETWORK_RECHECK_MS;
        }
        _network_select(false);
        if (request.generation != s_network.status.generation)
        {
            notify = s_network.notify;
        }
    }
    NETWORK_UNLOCK();
    if (notify)
    {
        notify();
    }
}
