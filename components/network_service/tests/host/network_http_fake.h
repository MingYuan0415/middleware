#ifndef __NETWORK_HTTP_FAKE_H__
#define __NETWORK_HTTP_FAKE_H__

#include "network_http.h"

/** @brief Expect a synthetic route and inject a transport result before starting a request. */
void network_http_fake_expect(bool phone, esp_err_t error);

#endif /* __NETWORK_HTTP_FAKE_H__ */
