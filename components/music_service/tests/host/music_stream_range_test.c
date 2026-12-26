#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "music_stream_range.h"

static void _original_headers(music_stream_headers_t *headers)
{
    *headers = (music_stream_headers_t)
    {
        0
    };
    music_stream_header(headers, "Content-Length", "200");
    music_stream_header(headers, "ETag", "\"v1\"");
    music_stream_header(headers, "Content-Encoding", "identity");
}

static music_stream_headers_t _response_headers(void)
{
    music_stream_headers_t headers = {0};
    music_stream_header(&headers, "Content-Length", "100");
    music_stream_header(&headers, "ETag", "\"v1\"");
    music_stream_header(&headers, "Content-Range", "bytes 100-199/200");
    return headers;
}

static bool _can_resume(const char *length, const char *etag, const char *encoding)
{
    music_stream_headers_t headers = {0};
    if (length != NULL)
    {
        music_stream_header(&headers, "Content-Length", length);
    }
    if (etag != NULL)
    {
        music_stream_header(&headers, "ETag", etag);
    }
    if (encoding != NULL)
    {
        music_stream_header(&headers, "Content-Encoding", encoding);
    }
    return music_stream_can_resume(&headers);
}

static bool _range_valid(const music_stream_headers_t *original, const char *length,
                         const char *etag, const char *range, int status, uint64_t offset)
{
    music_stream_headers_t response = {0};
    if (length != NULL)
    {
        music_stream_header(&response, "Content-Length", length);
    }
    if (etag != NULL)
    {
        music_stream_header(&response, "ETag", etag);
    }
    if (range != NULL)
    {
        music_stream_header(&response, "Content-Range", range);
    }
    return music_stream_range_valid(original, &response, status, offset);
}

static void test_can_resume(void)
{
    music_stream_headers_t headers = {0};

    assert(_can_resume("200", "\"v1\"", "identity"));
    assert(_can_resume("1", "\"v1\"", NULL));
    assert(!_can_resume(NULL, "\"v1\"", "identity"));
    assert(!_can_resume("0", "\"v1\"", "identity"));
    assert(!_can_resume("-1", "\"v1\"", "identity"));
    assert(!_can_resume("abc", "\"v1\"", "identity"));
    assert(!_can_resume("200x", "\"v1\"", "identity"));
    assert(!_can_resume("18446744073709551616", "\"v1\"", "identity"));
    assert(!_can_resume("200", NULL, "identity"));
    assert(!_can_resume("200", "v1", "identity"));
    assert(!_can_resume("200", "W/\"v1\"", "identity"));
    assert(!_can_resume("200", "\"v1", "identity"));
    assert(!_can_resume("200", "\"v1\"x", "identity"));
    assert(!_can_resume("200", "\"v1\"", "gzip"));
    assert(!_can_resume("200", "\"v1\"", "br"));

    music_stream_header(&headers, "content-length", "200");
    music_stream_header(&headers, "etag", "\"v1\"");
    music_stream_header(&headers, "CONTENT-ENCODING", "identity");
    assert(music_stream_can_resume(&headers));

    _original_headers(&headers);
    music_stream_header(&headers, "content-length", "200");
    assert(!music_stream_can_resume(&headers));
    _original_headers(&headers);
    music_stream_header(&headers, "ETAG", "\"v1\"");
    assert(!music_stream_can_resume(&headers));
    _original_headers(&headers);
    music_stream_header(&headers, "content-encoding", "identity");
    assert(!music_stream_can_resume(&headers));
}

static void test_range_valid(void)
{
    music_stream_headers_t original;
    _original_headers(&original);

    assert(_range_valid(&original, "100", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "100", "\"v1\"", "bytes 100-199/200", 200, 100U));
    assert(!_range_valid(&original, "100", "\"v1\"", "bytes 100-199/200", 416, 100U));
    assert(!_range_valid(&original, "100", "\"v1\"", "bytes 100-199/200", 204, 100U));

    assert(_range_valid(&original, "199", "\"v1\"", "bytes 1-199/200", 206, 1U));
    assert(_range_valid(&original, "1", "\"v1\"", "bytes 199-199/200", 206, 199U));
    assert(!_range_valid(&original, "200", "\"v1\"", "bytes 0-199/200", 206, 0U));
    assert(!_range_valid(&original, "100", "\"v1\"", "bytes 100-199/200", 206, 200U));
    assert(!_range_valid(&original, "100", "\"v1\"", "bytes 100-199/200", 206, 201U));
}

static void test_range_invalid_headers(void)
{
    music_stream_headers_t original;
    _original_headers(&original);

    assert(!_range_valid(&original, NULL, "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "100", NULL, "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "100", "\"v1\"", NULL, 206, 100U));

    static const char *const invalid_ranges[] =
    {
        "bytes 99-199/200",
        "bytes 101-199/200",
        "bytes 100-198/200",
        "bytes 100-200/200",
        "bytes 100-199/199",
        "bytes 100-199/201",
        "bytes  100-199/200",
        "bytes 100-199 /200",
        "bytes 100-199/200 ",
        "bytes 100-199",
        "items 100-199/200",
        "bytes -100-199/200",
        "bytes +100-199/200",
        "bytes 100-+199/200",
        "bytes 100-199/+200",
        "bytes 100-199/200x",
        "bytes 18446744073709551616-199/200",
        "bytes 100-18446744073709551616/200",
        "bytes 100-199/18446744073709551616",
    };
    for (size_t i = 0; i < sizeof(invalid_ranges) / sizeof(invalid_ranges[0]); ++i)
    {
        assert(!_range_valid(&original, "100", "\"v1\"", invalid_ranges[i], 206, 100U));
    }

    assert(!_range_valid(&original, "99", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "101", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "0", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "-100", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "abc", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "100x", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "+100", "\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "18446744073709551616", "\"v1\"",
                         "bytes 100-199/200", 206, 100U));

    assert(!_range_valid(&original, "100", "\"v2\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "100", "W/\"v1\"", "bytes 100-199/200", 206, 100U));
    assert(!_range_valid(&original, "100", "v1", "bytes 100-199/200", 206, 100U));

    music_stream_headers_t response = _response_headers();
    music_stream_header(&response, "Content-Encoding", "identity");
    assert(music_stream_range_valid(&original, &response, 206, 100U));
    music_stream_header(&response, "content-encoding", "identity");
    assert(!music_stream_range_valid(&original, &response, 206, 100U));

    response = _response_headers();
    music_stream_header(&response, "Content-Encoding", "gzip");
    assert(!music_stream_range_valid(&original, &response, 206, 100U));
    response = _response_headers();
    music_stream_header(&response, "Content-Encoding", "br");
    assert(!music_stream_range_valid(&original, &response, 206, 100U));

    response = _response_headers();
    music_stream_header(&response, "Content-Length", "100");
    assert(!music_stream_range_valid(&original, &response, 206, 100U));
    response = _response_headers();
    music_stream_header(&response, "ETag", "\"v1\"");
    assert(!music_stream_range_valid(&original, &response, 206, 100U));
    response = _response_headers();
    music_stream_header(&response, "Content-Range", "bytes 100-199/200");
    assert(!music_stream_range_valid(&original, &response, 206, 100U));
}

static void test_case_insensitive_names(void)
{
    music_stream_headers_t original = {0};
    music_stream_header(&original, "content-length", "200");
    music_stream_header(&original, "etag", "\"v1\"");
    music_stream_header(&original, "CONTENT-ENCODING", "identity");

    music_stream_headers_t response = {0};
    music_stream_header(&response, "CONTENT-RANGE", "bytes 100-199/200");
    music_stream_header(&response, "content-length", "100");
    music_stream_header(&response, "etag", "\"v1\"");
    assert(music_stream_range_valid(&original, &response, 206, 100U));

    music_stream_header(&response, "CONTENT-ENCODING", "gzip");
    assert(!music_stream_range_valid(&original, &response, 206, 100U));
}

int main(void)
{
    test_can_resume();
    test_range_valid();
    test_range_invalid_headers();
    music_stream_headers_t original;
    _original_headers(&original);
    music_stream_header(&original, "Content-Range", "bytes 0-199/200");
    assert(!_range_valid(&original, "100", "\"v1\"", "bytes 100-199/200", 206, 100U));
    test_case_insensitive_names();
    return 0;
}
