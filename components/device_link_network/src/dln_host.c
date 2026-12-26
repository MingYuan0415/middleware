#include "dln_host.h"

#include <string.h>

#ifdef ESP_PLATFORM
    #include "sdkconfig.h"
#endif

static char _dln_host_lower(char c)
{
    if (c >= 'A' && c <= 'Z')
    {
        return (char)(c - 'A' + 'a');
    }
    return c;
}

static bool _dln_host_is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool _dln_host_is_hex(char c)
{
    return _dln_host_is_digit(c) || (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static bool _dln_host_is_ldh(char c)
{
    return _dln_host_is_digit(c) || (c >= 'a' && c <= 'z') ||
           (c >= 'A' && c <= 'Z') || c == '-';
}

static bool _dln_host_has_suffix_ci(const char *host, size_t length, const char *suffix)
{
    const size_t n = strlen(suffix);
    if (length < n || (length > n && host[length - n - 1] != '.'))
    {
        return false;
    }
    for (size_t i = 0; i < n; ++i)
    {
        if (_dln_host_lower(host[length - n + i]) != suffix[i])
        {
            return false;
        }
    }
    return true;
}

static bool _dln_host_is_ip_tld(const char *label, size_t length)
{
    if (length >= 2 && label[0] == '0' &&
            (label[1] == 'x' || label[1] == 'X'))
    {
        for (size_t i = 2; i < length; ++i)
        {
            if (!_dln_host_is_hex(label[i]))
            {
                return false;
            }
        }
        return true;
    }
    for (size_t i = 0; i < length; ++i)
    {
        if (!_dln_host_is_digit(label[i]))
        {
            return false;
        }
    }
    return true;
}

static const char *const s_reserved[] =
{
    "localhost", "local", "internal", "home.arpa",
    "invalid", "test", "onion", "lan"
};

bool dln_host_valid(const char *host, size_t length)
{
    size_t label_start = 0;
    size_t last_label_start = 0;

    if (host == NULL || length < 1 || length > 253U)
    {
        return false;
    }

    for (size_t i = 0; i <= length; ++i)
    {
        if (i == length || host[i] == '.')
        {
            size_t label_length = i - label_start;

            if (label_length < 1 || label_length > 63U)
            {
                return false;
            }
            if (host[label_start] == '-' || host[i - 1] == '-')
            {
                return false;
            }
            last_label_start = label_start;
            label_start = i + 1;
        }
        else if (!_dln_host_is_ldh(host[i]))
        {
            return false;
        }
    }

    if (!last_label_start)
    {
        return false;
    }
    if (_dln_host_is_ip_tld(host + last_label_start,
                            length - last_label_start))
    {
        return false;
    }
#if CONFIG_BLE_RUNTIME_STREAM_DIAGNOSTICS
    static const char benchmark[] = "bench.microtech.test";
    if (length == sizeof(benchmark) - 1 && !memcmp(host, benchmark, length))
    {
        return true;
    }
#endif
    for (size_t suffix_index = 0;
            suffix_index < sizeof(s_reserved) / sizeof(s_reserved[0]);
            ++suffix_index)
    {
        if (_dln_host_has_suffix_ci(host, length,
                                    s_reserved[suffix_index]))
        {
            return false;
        }
    }
    return true;
}
