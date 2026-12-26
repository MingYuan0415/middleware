#include <assert.h>
#include <errno.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/socket.h>

#include "device_link_network.h"
#include "device_stream_network.h"
#include "dln_host.h"
#include "host_freertos.h"

#define GENERATION 0x10203040U
#define LIMIT CONFIG_DEVICE_LINK_NETWORK_MAX_CONNECTIONS
#define WINDOW 16384U

static struct
{
    uint8_t state[22];
    uint8_t reject[10];
    uint8_t time[13];
    uint8_t diagnostic[10];
    uint8_t connect[23];
    uint8_t connected[10];
    uint8_t data[9];
    uint8_t update[14];
    uint8_t fin[6];
    uint8_t reset[6];
    uint8_t error[7];
} s_vectors;

struct device_stream
{
    int device;
    int phone;
    pthread_t task;
    atomic_int budget;
    atomic_uint stalled;
};

typedef struct test_call
{
    pthread_t task;
    dln_connection_t *conn;
    esp_err_t result;
    uint32_t timeout;
    bool writing;
} test_call_t;

static device_stream_t s_stream;
static const device_stream_network_t *s_provider;
static pthread_t s_control;
static void (*s_entry)(void *);
static atomic_uint s_online;
static atomic_uint s_offline;
static atomic_uint s_times;
static atomic_uint s_tests;
static bool s_fail_task;

static void *_test_run(void *arg)
{
    s_entry(arg);
    return NULL;
}

BaseType_t xTaskCreatePinnedToCore(void (*entry)(void *), const char *name, uint32_t depth,
                                   void *arg, UBaseType_t priority, TaskHandle_t *task, BaseType_t core)
{
    assert(name && depth && priority && !task && core == CONFIG_MAIN_PROJECT_TASK_CORE_ID);
    s_entry = entry;
    if (s_fail_task)
    {
        return pdFAIL;
    }
    assert(!pthread_create(&s_control, NULL, _test_run, arg));
    return pdPASS;
}

esp_err_t device_stream_set_network(const device_stream_network_t *provider)
{
    if (provider && s_provider)
    {
        return ESP_ERR_INVALID_STATE;
    }
    s_provider = provider;
    return ESP_OK;
}

void device_stream_network_changed(void)
{
}

esp_err_t device_stream_read(device_stream_t *stream, void *buffer, size_t capacity,
                             size_t *received, uint32_t timeout_ms)
{
    assert(!timeout_ms && capacity);
    ssize_t n = recv(stream->device, buffer, capacity > 37 ? 37 : capacity, MSG_DONTWAIT);
    if (n <= 0)
    {
        *received = 0;
        return n < 0 && errno == EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
    }
    *received = (size_t)n;
    return ESP_OK;
}

esp_err_t device_stream_network_send(device_stream_t *stream, const uint8_t *bytes,
                                     size_t size, size_t *sent)
{
    const int budget = stream->budget;
    if (!budget)
    {
        stream->stalled = 1;
        *sent = 0;
        return ESP_ERR_TIMEOUT;
    }
    if (budget > 0 && (size_t)budget < size)
    {
        size = (size_t)budget;
    }
    ssize_t n = send(stream->device, bytes, size > 61 ? 61 : size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n <= 0)
    {
        *sent = 0;
        return errno == EAGAIN ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_STATE;
    }
    *sent = (size_t)n;
    if (budget > 0)
    {
        stream->budget -= (int)n;
    }
    return ESP_OK;
}

static void _test_wait(atomic_uint *value, unsigned expected)
{
    TickType_t start = xTaskGetTickCount();
    while (*value != expected)
    {
        assert(xTaskGetTickCount() - start < 1000);
        vTaskDelay(1);
    }
}

static void _test_state(bool available, bool metered)
{
    assert(available == metered);
    dln_set_route(available ? 2 : 0);
    if (available)
    {
        ++s_online;
    }
    else
    {
        ++s_offline;
    }
}

static void _test_time(uint64_t ms)
{
    assert(ms == UINT64_C(1735689600000));
    ++s_times;
}

static void _test_diagnostic(uint8_t id, uint32_t param)
{
    assert(id == 1 && param == 100);
    ++s_tests;
}

static device_stream_network_status_t _test_snapshot(void)
{
    device_stream_network_status_t status;
    s_provider->snapshot(GENERATION, &status);
    return status;
}

static void *_test_session(void *arg)
{
    s_provider->session(arg, GENERATION, s_provider->ticket(GENERATION));
    return NULL;
}

static void _test_start_stream(void)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    s_stream.device = pair[0];
    s_stream.phone = pair[1];
    s_stream.budget = -1;
    assert(!pthread_create(&s_stream.task, NULL, _test_session, &s_stream));
}

static void _test_stop_stream(void)
{
    shutdown(s_stream.phone, SHUT_RDWR);
    s_provider->wake();
    assert(!pthread_join(s_stream.task, NULL));
    close(s_stream.device);
    close(s_stream.phone);
}

static void _test_push(const void *bytes, size_t size)
{
    assert(send(s_stream.phone, bytes, size, MSG_NOSIGNAL) == (ssize_t)size);
    s_provider->wake();
}

static void _test_pull(void *bytes, size_t size)
{
    assert(recv(s_stream.phone, bytes, size, MSG_WAITALL) == (ssize_t)size);
}

static void _test_in(const uint8_t *example, size_t size, uint16_t id)
{
    uint8_t bytes[32];
    assert(size <= sizeof(bytes));
    memcpy(bytes, example, size);
    bytes[2] = (uint8_t)id;
    bytes[3] = (uint8_t)(id >> 8);
    _test_push(bytes, size);
}

static void _test_out(const uint8_t *example, size_t size, uint16_t id)
{
    uint8_t bytes[32];
    assert(size <= sizeof(bytes));
    _test_pull(bytes, size);
    assert(bytes[2] == (uint8_t)id && bytes[3] == (id >> 8));
    bytes[2] = example[2];
    bytes[3] = example[3];
    for (size_t i = 0; i < size; ++i)
    {
        if (bytes[i] != example[i])
        {
            fprintf(stderr, "frame %u index %zu expected %u received %u\n",
                    example[0], i, example[i], bytes[i]);
            assert(false);
        }
    }
}

static void *_test_connect(void *arg)
{
    test_call_t *call = arg;
    call->result = dln_connect("example.com", 443, true, call->timeout, &call->conn);
    return NULL;
}

static void _test_begin(test_call_t *call, uint32_t ms)
{
    call->timeout = ms;
    assert(!pthread_create(&call->task, NULL, _test_connect, call));
}

static void _test_join(test_call_t *call, esp_err_t result)
{
    assert(!pthread_join(call->task, NULL));
    if (call->result != result)
    {
        fprintf(stderr, "expected %d, received %d while writing=%d timeout=%u\n",
                result, call->result, call->writing, (unsigned)call->timeout);
        assert(false);
    }
}

static dln_connection_t *_test_open(uint16_t id)
{
    test_call_t call = {0};
    _test_begin(&call, 2000);
    _test_out(s_vectors.connect, sizeof(s_vectors.connect), id);
    _test_in(s_vectors.connected, sizeof(s_vectors.connected), id);
    _test_join(&call, ESP_OK);
    assert(call.conn);
    return call.conn;
}

static void test_host(void)
{
    const char *bad[] = {"", ".", "single", "a..com", ".com", "a.com.", "-a.com", "a-.com",
                         "a_b.com", "127.0.0.1", "127.0x1", "a:443", "[::1]", "a.local",
                         "a.LOCALHOST", "home.arpa", "x.HOME.ARPA", "x.invalid", "a.lan",
                         "x.onion", "a.test", "x.internal", "a.\xff"
                        };
    const char benchmark[] = "bench.microtech.test";
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    assert(dln_host_valid(benchmark, sizeof(benchmark) - 1));
#else
    assert(!dln_host_valid(benchmark, sizeof(benchmark) - 1));
#endif
    assert(!dln_host_valid("x.bench.microtech.test", 22));
    assert(!dln_host_valid(NULL, 1));
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
    {
        assert(!dln_host_valid(bad[i], strlen(bad[i])));
    }
    assert(!dln_host_valid("a.b\0c", 5));
    assert(dln_host_valid("Xn--abc.COM", 11));
    assert(dln_host_valid("a.notlocal", 10));
    char host[254];
    memset(host, 'a', sizeof(host));
    host[63] = host[127] = host[191] = '.';
    assert(dln_host_valid(host, 253));
    assert(!dln_host_valid(host, 254));
    host[63] = 'a';
    assert(!dln_host_valid(host, 253));
    dln_connection_t *conn;
    assert(dln_connect("example.com", 80, false, 0, &conn) == ESP_ERR_INVALID_ARG);
    assert(dln_connect("example.com", 443, false, 0, &conn) == ESP_ERR_INVALID_STATE);
}

static void test_control(void)
{
    s_fail_task = true;
    assert(dln_start(_test_state, NULL, NULL) == ESP_ERR_NO_MEM && !s_provider);
    s_fail_task = false;
    assert(dln_start(_test_state, _test_time, _test_diagnostic) == ESP_OK);
    assert(dln_start(_test_state, NULL, NULL) == ESP_ERR_INVALID_STATE);
    assert(s_provider->control(GENERATION, s_vectors.time, 13) == ESP_ERR_INVALID_STATE);
    s_vectors.state[21] = 2;
    assert(s_provider->control(GENERATION, s_vectors.state, 22) == ESP_ERR_INVALID_ARG);
    s_vectors.state[21] = 3;
    for (unsigned i = 0; i < 3; ++i)
    {
        assert(!s_provider->control(GENERATION, s_vectors.state, 22));
    }
    _test_wait(&s_online, 1);
    assert(_test_snapshot().route == 2);
    assert(s_provider->control(GENERATION, s_vectors.time, 12) == ESP_ERR_INVALID_SIZE);
    assert(!s_provider->control(GENERATION, s_vectors.time, 13));
    _test_wait(&s_times, 1);
    esp_err_t result = s_provider->control(GENERATION, s_vectors.diagnostic, 10);
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    assert(result == ESP_OK);
    _test_wait(&s_tests, 1);
#else
    assert(result == ESP_ERR_NOT_SUPPORTED && !s_tests);
#endif
    assert(s_online == 1);
    const uint32_t epoch = s_provider->ticket(GENERATION);
    assert(epoch);
    s_provider->lost(GENERATION - 1);
    assert(s_provider->ticket(GENERATION) == epoch);
    s_vectors.state[21] = 0;
    assert(!s_provider->control(GENERATION, s_vectors.state, 22));
    _test_wait(&s_offline, 1);
    assert(s_provider->ticket(GENERATION) == 0);
    s_vectors.state[21] = 3;
    assert(!s_provider->control(GENERATION, s_vectors.state, 22));
    _test_wait(&s_online, 2);
    assert(s_provider->ticket(GENERATION) != epoch);
    s_provider->session(NULL, GENERATION, epoch);
}

static void test_waiters(void)
{
    dln_connection_t *conn;
    assert(dln_connect("example.com", 443, false, 0, &conn) == ESP_ERR_TIMEOUT);
    assert(!conn && !_test_snapshot().request);
    dln_connection_t *pending;
    assert(!dln_connect_begin("example.com", 443, true, &pending));
    const uint32_t request = _test_snapshot().request;
    assert(request);
    assert(dln_connect("example.com", 443, false, 10, &conn) == ESP_ERR_TIMEOUT);
    assert(!conn && _test_snapshot().request == request);
    assert(!s_provider->control(GENERATION, s_vectors.reject, 10));
    assert(_test_snapshot().request == request);
    s_vectors.reject[5] = (uint8_t)request;
    s_vectors.reject[9] = 0;
    assert(s_provider->control(GENERATION, s_vectors.reject, 10) == ESP_ERR_INVALID_ARG);
    assert(_test_snapshot().request == request);
    s_vectors.reject[9] = 7;
    assert(!s_provider->control(GENERATION, s_vectors.reject, 10));
    assert(dln_connect_wait(pending, 0) == ESP_ERR_NOT_FINISHED);
    dln_close(pending);
    assert(!_test_snapshot().request);
    assert(dln_connect("example.com", 443, false, 10, &conn) == ESP_ERR_TIMEOUT);
    assert(!_test_snapshot().request);
}

static void *_test_block(void *arg)
{
    test_call_t *call = arg;
    uint8_t byte = 0;
    size_t n;
    call->result = call->writing ? dln_write(call->conn, &byte, 1, &n, 5000) :
                   dln_read(call->conn, &byte, 1, &n, 5000);
    assert(!n);
    return NULL;
}

static void *_test_wait_connect(void *arg)
{
    test_call_t *call = arg;
    call->result = dln_connect_wait(call->conn, 5000);
    return NULL;
}

static void test_async(void)
{
    test_call_t first = {0};
    dln_connection_t *second;
    assert(!dln_connect_begin("example.com", 443, false, &first.conn));
    const uint32_t request = _test_snapshot().request;
    assert(request && dln_connect_wait(first.conn, 0) == ESP_ERR_TIMEOUT);
    assert(dln_connect_wait(first.conn, 5) == ESP_ERR_TIMEOUT);
    assert(!dln_connect_begin("example.com", 443, true, &second));
    assert(_test_snapshot().request == request);
    assert(!pthread_create(&first.task, NULL, _test_wait_connect, &first));
    vTaskDelay(5);
    dln_cancel(first.conn);
    _test_join(&first, ESP_ERR_INVALID_STATE);
    dln_close(first.conn);
    assert(_test_snapshot().request == request);
    dln_close(second);
    assert(!_test_snapshot().request);

    assert(!dln_connect_begin("example.com", 443, true, &second));
    _test_start_stream();
    _test_out(s_vectors.connect, 23, 1);
    assert(!_test_snapshot().request);
    assert(dln_connect_wait(second, 0) == ESP_ERR_TIMEOUT);
    _test_in(s_vectors.connected, 10, 1);
    assert(!dln_connect_wait(second, 1000));
    assert(!dln_connect_wait(second, 0));
    dln_close(second);
    _test_out(s_vectors.fin, 6, 1);
    assert(!dln_connect_begin("example.com", 443, true, &second));
    _test_out(s_vectors.connect, 23, 2);
    dln_close(second);
    _test_out(s_vectors.reset, 6, 2);

    s_stream.stalled = 0;
    s_stream.budget = 0;
    assert(!dln_connect_begin("example.com", 443, false, &second));
    _test_wait(&s_stream.stalled, 1);
    dln_cancel(second);
    dln_close(second);
    s_stream.budget = -1;
    s_provider->wake();
    second = _test_open(4);
    dln_close(second);
    _test_out(s_vectors.fin, 6, 4);
    _test_stop_stream();
}

static void test_parallel(void)
{
    _test_start_stream();
    dln_connection_t *conns[LIMIT];
    for (unsigned i = 0; i < LIMIT; ++i)
    {
        conns[i] = _test_open(i + 1);
    }
    dln_connection_t *extra;
    assert(dln_connect("example.com", 443, false, 100, &extra) == ESP_ERR_NO_MEM);
    assert(!_test_snapshot().request && _test_snapshot().flags == 3);
    dln_set_route(1);
    assert(_test_snapshot().route == 1 && _test_snapshot().flags == 3);

    uint8_t bytes[WINDOW + 1];
    for (size_t i = 0; i < sizeof(bytes); ++i)
    {
        bytes[i] = (uint8_t)i;
    }
    size_t n;
    assert(!dln_write(conns[0], bytes, sizeof(bytes), &n, 0) && n == WINDOW);
    assert(dln_write(conns[0], bytes, 1, &n, 5) == ESP_ERR_TIMEOUT && !n);
    assert(dln_poll(conns[0], true, 0) == ESP_ERR_TIMEOUT);
    uint8_t frame[4102];
    for (unsigned i = 0; i < 4; ++i)
    {
        _test_pull(frame, sizeof(frame));
        assert(!memcmp(frame, (uint8_t[])
        {
            3, 0, 1, 0, 0, 16
        }, 6));
        assert(!memcmp(frame + 6, bytes + 4096 * i, 4096));
    }
    /* No credit on socket one. Others can both transmit and receive. */
    for (unsigned i = 1; i < LIMIT; ++i)
    {
        assert(!dln_write(conns[i], "abc", 3, &n, 0) && n == 3);
        _test_out(s_vectors.data, 9, i + 1);
        _test_in(s_vectors.data, 9, i + 1);
        assert(!dln_poll(conns[i], false, 1000));
        assert(!dln_read(conns[i], bytes, 1, &n, 0) && n == 1);
        assert(!dln_read(conns[i], bytes + 1, 3, &n, 0) && n == 2);
        assert(!memcmp(bytes, "abc", 3));
    }

    uint8_t update[14];
    memcpy(update, s_vectors.update, 14);
    update[10] = 0;
    _test_in(update, 14, 1);
    assert(!dln_poll(conns[0], true, 1000));
    _test_in(update, 14, 1);
    assert(!dln_write(conns[0], bytes, sizeof(bytes), &n, 0) && n == 4096);
    _test_pull(frame, sizeof(frame));
    assert(!memcmp(frame + 6, bytes, n));

    test_call_t reader = {.conn = conns[0]};
    test_call_t writer = {.conn = conns[0], .writing = true};
    assert(!pthread_create(&reader.task, NULL, _test_block, &reader));
    assert(!pthread_create(&writer.task, NULL, _test_block, &writer));
    vTaskDelay(10);
    dln_cancel(conns[0]);
    _test_join(&reader, ESP_ERR_INVALID_STATE);
    _test_join(&writer, ESP_ERR_INVALID_STATE);
    _test_out(s_vectors.reset, 6, 1);
    dln_close(conns[0]);
    _test_in(s_vectors.data, 9, 1);
    _test_in(s_vectors.connected, 10, 1);

    /* The first three DATA bytes still count until our first update. */
    frame[2] = 2;
    for (unsigned i = 0; i < 3; ++i)
    {
        _test_push(frame, sizeof(frame));
    }
    assert(!dln_poll(conns[1], false, 1000));
    assert(!dln_read(conns[1], bytes, 4092, &n, 0) && n == 4092);
    assert(!dln_read(conns[1], bytes + 4092, 4, &n, 0) && n == 4);
    update[6] = 3;
    _test_out(update, sizeof(update), 2);
    /* Two unread frames plus two more now fill the advertised window. */
    _test_push(frame, sizeof(frame));
    _test_push(frame, sizeof(frame));
    _test_in(s_vectors.data, 9, 2);
    const uint8_t invalid[] = {7, 0, 2, 0, 1, 0, 1};
    _test_out(invalid, sizeof(invalid), 2);
    assert(dln_poll(conns[1], true, 0) == ESP_ERR_INVALID_RESPONSE);
    dln_close(conns[1]);
    for (unsigned i = 2; i < LIMIT; ++i)
    {
        _test_in(s_vectors.error, 7, i + 1);
        assert(dln_poll(conns[i], false, 1000) == ESP_ERR_NOT_FOUND);
        dln_close(conns[i]);
    }
    _test_stop_stream();
}

static void test_late_and_partial(void)
{
    _test_start_stream();
    dln_connection_t *pending;
    assert(!dln_connect_begin("example.com", 443, false, &pending));
    _test_out(s_vectors.connect, sizeof(s_vectors.connect), 1);
    assert(dln_connect_wait(pending, 5) == ESP_ERR_TIMEOUT);
    dln_cancel(pending);
    dln_close(pending);
    _test_out(s_vectors.reset, 6, 1);
    _test_in(s_vectors.connected, 10, 1);
    dln_connection_t *conn = _test_open(2);
    size_t n;
    uint8_t data[3];
    assert(dln_read(conn, data, 3, &n, 1) == ESP_ERR_TIMEOUT && !n);
    s_stream.budget = 3;
    assert(!dln_write(conn, "abc", 3, &n, 0) && n == 3);
    uint8_t frame[9];
    _test_pull(frame, 3);
    _test_in(s_vectors.data, 9, 2);
    _test_in(s_vectors.fin, 6, 2);
    assert(!dln_read(conn, data, 3, &n, 1000) && n == 3 && !memcmp(data, "abc", 3));
    assert(!dln_read(conn, data, 3, &n, 1000) && !n);
    assert(!dln_poll(conn, true, 0));
    s_stream.budget = -1;
    s_provider->wake();
    _test_pull(frame + 3, 6);
    assert(!memcmp(frame, (uint8_t[])
    {
        3, 0, 2, 0, 3, 0, 'a', 'b', 'c'
    }, 9));
    assert(!dln_write(conn, "abc", 3, &n, 0));
    dln_close(conn);
    _test_out(s_vectors.data, 9, 2);
    _test_out(s_vectors.fin, 6, 2);
    conn = _test_open(3);
    s_stream.budget = 3;
    assert(!dln_write(conn, "abc", 3, &n, 0));
    _test_pull(frame, 3);
    host_freertos_advance_ticks(10001);
    s_provider->wake();
    assert(dln_poll(conn, false, 1000) == ESP_ERR_INVALID_STATE);
    assert(recv(s_stream.phone, data, 3, MSG_DONTWAIT) < 0 && errno == EAGAIN);
    dln_close(conn);
    _test_stop_stream();
}

static void test_generation(void)
{
    _test_start_stream();
    dln_connection_t *old = _test_open(1);
    s_provider->lost(GENERATION);
    _test_wait(&s_offline, 2);
    assert(dln_poll(old, true, 0) == ESP_ERR_INVALID_STATE);
    _test_stop_stream();
    assert(!s_provider->control(GENERATION, s_vectors.state, 22));
    _test_start_stream();
    dln_connection_t *fresh = _test_open(1);
    dln_close(old);
    _test_in(s_vectors.update, 14, 1);
    assert(dln_poll(fresh, false, 1000) == ESP_ERR_INVALID_RESPONSE);
    dln_close(fresh);
    _test_stop_stream();
}

static void test_peer_errors(void)
{
    static const esp_err_t expected[] =
    {
        ESP_ERR_INVALID_RESPONSE, ESP_ERR_NOT_ALLOWED, ESP_ERR_INVALID_STATE,
        ESP_ERR_NOT_FOUND, ESP_FAIL, ESP_FAIL, ESP_ERR_NOT_FINISHED, ESP_FAIL, ESP_ERR_NO_MEM
    };
    _test_start_stream();
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i)
    {
        dln_connection_t *conn;
        assert(!dln_connect_begin("example.com", 443, false, &conn));
        _test_out(s_vectors.connect, 23, i + 1);
        uint8_t error[] = {7, 0, 0, 0, 1, 0, (uint8_t)(i + 1)};
        _test_in(error, sizeof(error), i + 1);
        assert(dln_connect_wait(conn, 1000) == expected[i]);
        dln_close(conn);
    }
    _test_stop_stream();
}

static void test_malformed(void)
{
    int examples = getchar();
    assert(examples > 0);
    for (int i = 0; i < examples; ++i)
    {
        int n = getchar();
        uint8_t bytes[64];
        assert(n >= 0 && (size_t)n <= sizeof(bytes));
        assert(fread(bytes, 1, n, stdin) == (size_t)n);
        if (n >= 4 && bytes[2] == 0x34 && bytes[3] == 0x12)
        {
            bytes[2] = 1;
            bytes[3] = 0;
        }
        _test_start_stream();
        dln_connection_t *conn = _test_open(1);
        if (n)
        {
            _test_push(bytes, n);
        }
        if (n < 6 || n < 6 + bytes[4] + bytes[5] * 256)
        {
            assert(!shutdown(s_stream.phone, SHUT_WR));
            s_provider->wake();
        }
        const esp_err_t err = dln_poll(conn, false, 1000);
        assert(err == ESP_ERR_INVALID_STATE || err == ESP_ERR_INVALID_RESPONSE || err == ESP_FAIL);
        dln_close(conn);
        _test_stop_stream();
    }
}

static void test_playback(void)
{
    uint8_t state[sizeof(s_vectors.state)];
    memcpy(state, s_vectors.state, sizeof(state));
    dln_connection_t *conn = NULL;

    state[21] = 0;
    assert(!s_provider->control(GENERATION, state, sizeof(state)));
    assert(!dln_playback_id());

    state[21] = 3;
    assert(!s_provider->control(GENERATION, state, sizeof(state)));
    const uint32_t id = dln_playback_id();
    assert(id);
    assert(!s_provider->control(GENERATION, state, sizeof(state)));
    assert(dln_playback_id() == id);

    conn = NULL;
    assert(dln_playback_begin("example.com", 443, 0, &conn) == ESP_ERR_INVALID_STATE && !conn);
    conn = NULL;
    assert(dln_playback_begin("example.com", 443, id + 1, &conn) == ESP_ERR_INVALID_STATE && !conn);

    _test_start_stream();
    assert(!dln_playback_begin("example.com", 443, id, &conn));
    assert(conn);
    _test_out(s_vectors.connect, sizeof(s_vectors.connect), 1);
    assert(dln_connect_wait(conn, 0) == ESP_ERR_TIMEOUT);
    dln_cancel(conn);
    dln_close(conn);
    _test_out(s_vectors.reset, sizeof(s_vectors.reset), 1);
    _test_stop_stream();

    s_provider->lost(GENERATION);
    assert(dln_playback_id() == id);
    conn = NULL;
    assert(dln_playback_begin("example.com", 443, id, &conn) == ESP_ERR_INVALID_STATE && !conn);

    assert(!s_provider->control(GENERATION, state, sizeof(state)));
    assert(dln_playback_id() == id);
    assert(!dln_playback_begin("example.com", 443, id, &conn));
    assert(conn);
    dln_cancel(conn);
    dln_close(conn);

    state[21] = 0;
    assert(!s_provider->control(GENERATION, state, sizeof(state)));
    assert(!dln_playback_id());

    state[21] = 3;
    assert(!s_provider->control(GENERATION, state, sizeof(state)));
    const uint32_t refreshed = dln_playback_id();
    assert(refreshed && refreshed != id);
    conn = NULL;
    assert(dln_playback_begin("example.com", 443, id, &conn) == ESP_ERR_INVALID_STATE && !conn);

    state[20] ^= 1;
    assert(!s_provider->control(GENERATION, state, sizeof(state)));
    const uint32_t rebound = dln_playback_id();
    assert(rebound && rebound != refreshed);
    conn = NULL;
    assert(dln_playback_begin("example.com", 443, refreshed, &conn) == ESP_ERR_INVALID_STATE && !conn);
    assert(!dln_playback_begin("example.com", 443, rebound, &conn));
    assert(conn);
    dln_cancel(conn);
    dln_close(conn);
}

int main(void)
{
    assert(fread(&s_vectors, 1, sizeof(s_vectors), stdin) == sizeof(s_vectors));
    test_host();
    test_control();
    test_waiters();
    test_async();
    test_parallel();
    test_late_and_partial();
    test_generation();
    test_peer_errors();
    test_malformed();
    test_playback();
    dln_stop();
    assert(!dln_playback_id());
    assert(!pthread_join(s_control, NULL));
    assert(!s_provider);
    dln_stop();
    return 0;
}
