#ifndef __DLN_HOST_H__
#define __DLN_HOST_H__

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Validate an untrusted DNS host name byte span.
 *
 * Accepts only ASCII LDH labels (letters, digits and hyphens) with ordinary
 * mixed case and punycode labels. Rejects NULL, spans outside 1..253 bytes,
 * IP literals including numeric or hex TLDs, single-label names, trailing or
 * empty labels, labels over 63 bytes, leading or trailing hyphens, non-ASCII
 * bytes including embedded NUL, and reserved local suffixes at label
 * boundaries. Performs no allocation, locale lookup or DNS call.
 * @param host Untrusted byte span without a terminator.
 * @param length Number of bytes in host.
 * @return true when host is eligible for remote resolution.
 */
bool dln_host_valid(const char *host, size_t length);

#ifdef __cplusplus
}
#endif

#endif /* __DLN_HOST_H__ */
