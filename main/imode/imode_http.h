/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * The i-mode gateway: takes the HTTP request of the game from the transport layer, fetches the page from the
 * replacement server and builds the response. Requests run in their own task, the port commands never wait for them.
 * A small HTTP/1.0 client on BSD sockets does the requests.
 */

#ifndef _IMODE_HTTP_H_
#define _IMODE_HTTP_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

enum imode_http_result {
    IMODE_HTTP_PENDING,  /* nothing yet */
    IMODE_HTTP_RESPONSE, /* a response for the PS2 */
    IMODE_HTTP_FAILED,   /* no response: the server can't be reached or the request is not usable */
};

struct imode_http_job;

struct imode_http {
    uint8_t *request;
    size_t request_len;
    size_t request_cap;
    bool started;
    enum imode_http_result result;
    uint8_t *response;
    size_t response_len;
    struct imode_http_job *job;
};

void imode_http_init(struct imode_http *http);

/* Drops the current request. */
void imode_http_reset(struct imode_http *http);

/* Adds request data. Starts the transfer as soon as the request is complete. */
void imode_http_receive(struct imode_http *http, const uint8_t *data, size_t len);

/* Whether the request is complete. More data is needed otherwise. */
static inline bool imode_http_is_started(const struct imode_http *http) {
    return http->started;
}

/* Returns the result once, when it is available. For IMODE_HTTP_RESPONSE, *data (malloc'ed) and *len receive the
 * response, the caller owns it. */
enum imode_http_result imode_http_poll(struct imode_http *http, uint8_t **data, size_t *len);

/* Builds "HTTP/1.0 status reason", Content-Type, Content-Length and the body. Some games skip a fixed number of header
 * bytes, so this format must not change. Returns a malloc'ed buffer. */
uint8_t *imode_http_build_response(int status_code, const char *content_type, const uint8_t *body, size_t body_len,
    size_t *out_len);

#endif /* _IMODE_HTTP_H_ */
