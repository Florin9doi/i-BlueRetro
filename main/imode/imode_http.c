/*
 * SPDX-License-Identifier: GPL-3.0+
 */

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <sys/time.h>
#include "imode_http.h"
#include "imode_redirect.h"
#include "imode_port.h"

/* Requests of the known games are a few hundred bytes. */
#define MAX_REQUEST_SIZE (16 * 1024)
/* The largest known reply is 0x5000 bytes (Tamamayu Monogatari 2), plus the header. */
#define MAX_RESPONSE_SIZE (48 * 1024)
#define MAX_REDIRECTS 3

/* Below the 60 seconds after which the driver gives up. */
#define CONNECT_TIMEOUT_S 10
#define IO_TIMEOUT_S 20

#define URL_SIZE 512

/* How long a request waits for the network (PAN link and DHCP) */
#define HOST_WAIT_MS 15000

struct imode_http_job {
    int refs; /* the gateway and the worker */
    int done;

    /* Request */
    bool post;
    char url[URL_SIZE];
    char user_agent[128];
    char content_type[96];
    uint8_t *body;
    size_t body_len;

    /* Result: status <= 0 if the server can't be reached. */
    int status;
    char reply_type[128];
    uint8_t *data;
    size_t data_len;
};

static void job_release(struct imode_http_job *job) {
    if (__atomic_sub_fetch(&job->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        free(job->body);
        free(job->data);
        free(job);
    }
}

/* Request parsing */

static const uint8_t *find_bytes(const uint8_t *data, size_t len, const char *needle) {
    const size_t needle_len = strlen(needle);
    for (size_t i = 0; i + needle_len <= len; i++) {
        if (memcmp(data + i, needle, needle_len) == 0) {
            return data + i;
        }
    }
    return NULL;
}

/* Copies a trimmed string. */
static void copy_trimmed(char *dst, size_t dst_size, const char *src, size_t len) {
    while (len && (*src == ' ' || *src == '\t')) {
        src++;
        len--;
    }
    while (len && (src[len - 1] == ' ' || src[len - 1] == '\t' || src[len - 1] == '\r')) {
        len--;
    }
    if (len >= dst_size) {
        len = dst_size - 1;
    }
    memcpy(dst, src, len);
    dst[len] = '\0';
}

struct parsed_request {
    char method[8];
    char url[URL_SIZE];
    char user_agent[128];
    char content_type[96];
    const uint8_t *body;
    size_t body_len;
};

/* Returns 1 for a complete request, 0 while it is incomplete, -1 if it is malformed. */
static int parse_request(const uint8_t *data, size_t len, struct parsed_request *req) {
    memset(req, 0, sizeof(*req));
    const uint8_t *header_end = find_bytes(data, len, "\r\n\r\n");
    if (!header_end) {
        return (len > MAX_REQUEST_SIZE) ? -1 : 0;
    }

    const char *header = (const char *)data;
    const size_t header_len = (size_t)(header_end - data);
    const char *line_end = memchr(header, '\r', header_len);
    const size_t request_line_len = line_end ? (size_t)(line_end - header) : header_len;

    const char *url_start = memchr(header, ' ', request_line_len);
    const char *url_end = NULL;
    for (const char *p = header + request_line_len; p > header; p--) {
        if (p[-1] == ' ') {
            url_end = p - 1;
            break;
        }
    }
    if (!url_start || !url_end || url_end <= url_start) {
        return -1;
    }
    copy_trimmed(req->url, sizeof(req->url), url_start, (size_t)(url_end - url_start));

    size_t content_length = 0;
    size_t pos = request_line_len;
    while (pos + 2 <= header_len) {
        pos += 2; /* CRLF */
        const char *line = header + pos;
        const char *end = memchr(line, '\r', header_len - pos);
        const size_t line_len = end ? (size_t)(end - line) : (header_len - pos);
        pos += line_len;

        const char *colon = memchr(line, ':', line_len);
        if (!colon) {
            continue;
        }
        char name[32];
        copy_trimmed(name, sizeof(name), line, (size_t)(colon - line));
        const char *value = colon + 1;
        const size_t value_len = line_len - (size_t)(value - line);
        if (strcasecmp(name, "Content-Length") == 0) {
            char number[16];
            copy_trimmed(number, sizeof(number), value, value_len);
            content_length = strtoul(number, NULL, 10);
        }
        else if (strcasecmp(name, "User-Agent") == 0) {
            copy_trimmed(req->user_agent, sizeof(req->user_agent), value, value_len);
        }
        else if (strcasecmp(name, "Content-Type") == 0) {
            copy_trimmed(req->content_type, sizeof(req->content_type), value, value_len);
        }
    }

    if (content_length > MAX_REQUEST_SIZE) {
        return -1;
    }

    const uint8_t *body = header_end + 4;
    const size_t body_available = len - (size_t)(body - data);
    if (body_available < content_length) {
        return 0;
    }

    req->body = body;
    req->body_len = content_length;
    copy_trimmed(req->method, sizeof(req->method), header, (size_t)(url_start - header));
    return 1;
}

/* Response building */

uint8_t *imode_http_build_response(int status_code, const char *content_type, const uint8_t *body, size_t body_len,
        size_t *out_len) {
    const char *reason = "Error";
    switch (status_code) {
        case 200: reason = "OK"; break;
        case 400: reason = "Bad Request"; break;
        case 404: reason = "Not Found"; break;
        case 500: reason = "Internal Server Error"; break;
        case 502: reason = "Bad Gateway"; break;
        case 504: reason = "Gateway Timeout"; break;
    }

    char header[256];
    int header_len = snprintf(header, sizeof(header), "HTTP/1.0 %d %s\r\n", status_code, reason);
    if (content_type && content_type[0]) {
        header_len += snprintf(header + header_len, sizeof(header) - header_len, "Content-Type: %s\r\n", content_type);
    }
    header_len += snprintf(header + header_len, sizeof(header) - header_len, "Content-Length: %u\r\n\r\n",
        (unsigned)body_len);
    if (header_len >= (int)sizeof(header)) {
        return NULL;
    }

    uint8_t *response = malloc(header_len + body_len);
    if (!response) {
        return NULL;
    }
    memcpy(response, header, header_len);
    if (body_len) {
        memcpy(response + header_len, body, body_len);
    }
    *out_len = header_len + body_len;
    return response;
}

/* HTTP client */

struct url_parts {
    char host[128];
    char port[8];
    const char *path; /* points into the URL */
};

static bool split_url(const char *url, struct url_parts *parts) {
    if (strncasecmp(url, "http://", 7) != 0) {
        return false;
    }
    const char *host = url + 7;
    const char *path = host + strcspn(host, "/?#");
    const char *colon = memchr(host, ':', (size_t)(path - host));
    const char *host_end = colon ? colon : path;
    if (host_end == host || (size_t)(host_end - host) >= sizeof(parts->host)) {
        return false;
    }
    memcpy(parts->host, host, host_end - host);
    parts->host[host_end - host] = '\0';
    if (colon) {
        copy_trimmed(parts->port, sizeof(parts->port), colon + 1, (size_t)(path - colon - 1));
    }
    else {
        strcpy(parts->port, "80");
    }
    parts->path = (*path == '/') ? path : "/";
    return true;
}

static int connect_to(const struct url_parts *parts) {
    struct addrinfo hints = {0};
    struct addrinfo *res = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(parts->host, parts->port, &hints, &res) != 0 || !res) {
        imode_log("i-mode: Can't resolve %s.\n", parts->host);
        return -1;
    }

    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        freeaddrinfo(res);
        return -1;
    }

    const int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int ret = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (ret < 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = {CONNECT_TIMEOUT_S, 0};
        ret = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (ret > 0) {
            int err = 0;
            socklen_t err_len = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &err_len);
            ret = err ? -1 : 0;
        }
        else {
            ret = -1;
        }
    }
    if (ret < 0) {
        imode_log("i-mode: Can't connect to %s:%s.\n", parts->host, parts->port);
        close(fd);
        return -1;
    }

    fcntl(fd, F_SETFL, flags);
    struct timeval tv = {IO_TIMEOUT_S, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    return fd;
}

static bool send_all(int fd, const void *data, size_t len) {
    const uint8_t *p = data;
    while (len) {
        const ssize_t n = send(fd, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

/* Finds a header value in the response header (NUL terminated copy). */
static bool get_header(const char *header, const char *name, char *value, size_t value_size) {
    const size_t name_len = strlen(name);
    for (const char *line = strchr(header, '\n'); line; line = strchr(line, '\n')) {
        line++;
        if (strncasecmp(line, name, name_len) == 0 && line[name_len] == ':') {
            const char *v = line + name_len + 1;
            copy_trimmed(value, value_size, v, strcspn(v, "\r\n"));
            return true;
        }
    }
    return false;
}

/* Decodes a chunked body in place, returns the new length. Not expected for HTTP/1.0 requests, but cheap. */
static size_t dechunk(uint8_t *data, size_t len) {
    size_t in = 0, out = 0;
    while (in < len) {
        char *end = NULL;
        const unsigned long size = strtoul((const char *)data + in, &end, 16);
        const uint8_t *line_end = find_bytes(data + in, len - in, "\r\n");
        if (!line_end || size == 0) {
            break;
        }
        in = (size_t)(line_end - data) + 2;
        const size_t n = (size > len - in) ? (len - in) : size;
        memmove(data + out, data + in, n);
        out += n;
        in += n + 2;
    }
    return out;
}

/* Runs one request. Returns the status, or <= 0 if the server can't be reached. On a redirect, location is set. */
static int run_request(struct imode_http_job *job, char *location, size_t location_size) {
    struct url_parts parts;
    location[0] = '\0';
    if (!split_url(job->url, &parts)) {
        imode_log("i-mode: Unsupported URL '%s'.\n", job->url);
        return -1;
    }

    const int fd = connect_to(&parts);
    if (fd < 0) {
        return -1;
    }

    char header[URL_SIZE + 512];
    int header_len = snprintf(header, sizeof(header), "%s %s HTTP/1.0\r\nHost: %s%s%s\r\n", job->post ? "POST" : "GET",
        parts.path, parts.host, strcmp(parts.port, "80") ? ":" : "", strcmp(parts.port, "80") ? parts.port : "");
    if (job->user_agent[0]) {
        header_len += snprintf(header + header_len, sizeof(header) - header_len, "User-Agent: %s\r\n", job->user_agent);
    }
    if (job->post) {
        header_len += snprintf(header + header_len, sizeof(header) - header_len,
            "Content-Type: %s\r\nContent-Length: %u\r\n",
            job->content_type[0] ? job->content_type : "application/x-www-form-urlencoded", (unsigned)job->body_len);
    }
    header_len += snprintf(header + header_len, sizeof(header) - header_len, "Connection: close\r\n\r\n");

    int status = -1;
    size_t cap = 4096, len = 0;
    uint8_t *buf = NULL;
    if (header_len >= (int)sizeof(header) || !send_all(fd, header, header_len)
            || (job->post && job->body_len && !send_all(fd, job->body, job->body_len))) {
        goto end;
    }

    buf = malloc(cap + 1);
    if (!buf) {
        goto end;
    }
    for (;;) {
        if (len == cap) {
            if (cap >= MAX_RESPONSE_SIZE) {
                imode_log("i-mode: The reply is too large.\n");
                goto end;
            }
            cap *= 2;
            uint8_t *bigger = realloc(buf, cap + 1);
            if (!bigger) {
                goto end;
            }
            buf = bigger;
        }
        const ssize_t n = recv(fd, buf + len, cap - len, 0);
        if (n < 0) {
            imode_log("i-mode: Receive error %d.\n", errno);
            goto end;
        }
        if (n == 0) {
            break;
        }
        len += (size_t)n;
    }
    buf[len] = '\0';

    const uint8_t *header_end = find_bytes(buf, len, "\r\n\r\n");
    if (!header_end || len < 12 || strncmp((const char *)buf, "HTTP/", 5) != 0) {
        imode_log("i-mode: Malformed reply.\n");
        goto end;
    }
    const size_t body_start = (size_t)(header_end - buf) + 4;
    buf[body_start - 2] = '\0'; /* end of the header for the string functions */

    const char *space = strchr((const char *)buf, ' ');
    status = space ? atoi(space + 1) : -1;
    if (status <= 0) {
        goto end;
    }

    job->reply_type[0] = '\0';
    get_header((const char *)buf, "Content-Type", job->reply_type, sizeof(job->reply_type));
    get_header((const char *)buf, "Location", location, location_size);

    char encoding[32] = "";
    get_header((const char *)buf, "Transfer-Encoding", encoding, sizeof(encoding));

    size_t body_len = len - body_start;
    memmove(buf, buf + body_start, body_len);
    if (strcasecmp(encoding, "chunked") == 0) {
        body_len = dechunk(buf, body_len);
    }
    job->data = buf;
    job->data_len = body_len;
    buf = NULL;

end:
    free(buf);
    close(fd);
    return status;
}

/* Maps the URL of the game to the replacement server. Waits a while for the network, the game may connect right after
 * the adapter was powered on. */
static bool redirect(struct imode_http_job *job) {
    char host[128];
    bool have_host = false;
    for (uint32_t waited = 0; waited < HOST_WAIT_MS; waited += 250) {
        if ((have_host = imode_default_host(host, sizeof(host)))) {
            break;
        }
        if (waited == 0) {
            imode_log("i-mode: Waiting for the network.\n");
            imode_network_request();
        }
        imode_sleep_ms(250);
    }
    if (!have_host) {
        imode_log("i-mode: The network is not up.\n");
        return false;
    }

    char target[URL_SIZE];
    if (!imode_redirect_apply(imode_default_rules, imode_default_rule_count, host, job->url, target, sizeof(target))) {
        imode_log("i-mode: Can't redirect the URL '%s'.\n", job->url);
        return false;
    }
    imode_log("i-mode: %s %s -> %s\n", job->post ? "POST" : "GET", job->url, target);
    memcpy(job->url, target, sizeof(job->url));
    return true;
}

/* Follows a redirect to location. Like browsers, 301-303 turn a POST into a GET. */
static bool follow(struct imode_http_job *job, const char *location) {
    if (location[0] == '/') {
        struct url_parts parts;
        if (!split_url(job->url, &parts)) {
            return false;
        }
        char base[160];
        const int base_len = snprintf(base, sizeof(base), "http://%s:%s", parts.host, parts.port);
        const size_t location_len = strlen(location);
        if (base_len < 0 || (size_t)base_len + location_len >= sizeof(job->url)) {
            return false;
        }
        memcpy(job->url, base, base_len);
        memcpy(job->url + base_len, location, location_len + 1);
    }
    else {
        if (strlen(location) >= sizeof(job->url)) {
            return false;
        }
        strcpy(job->url, location);
    }
    if (job->status <= 303) {
        job->post = false;
    }
    imode_log("i-mode: Redirected to %s\n", job->url);
    return true;
}

static void worker(void *arg) {
    struct imode_http_job *job = arg;
    char location[URL_SIZE];

    job->status = -1;
    if (redirect(job)) {
        for (int i = 0;; i++) {
            free(job->data);
            job->data = NULL;
            job->data_len = 0;
            job->status = run_request(job, location, sizeof(location));

            const bool moved = job->status == 301 || job->status == 302 || job->status == 303
                || job->status == 307 || job->status == 308;
            if (!moved || !location[0] || i >= MAX_REDIRECTS || !follow(job, location)) {
                break;
            }
        }
    }

    __atomic_store_n(&job->done, 1, __ATOMIC_RELEASE);
    job_release(job);
}

/* Gateway */

void imode_http_init(struct imode_http *http) {
    memset(http, 0, sizeof(*http));
}

void imode_http_reset(struct imode_http *http) {
    if (http->job) {
        job_release(http->job);
        http->job = NULL;
    }
    free(http->request);
    free(http->response);
    http->request = NULL;
    http->request_len = 0;
    http->request_cap = 0;
    http->response = NULL;
    http->response_len = 0;
    http->result = IMODE_HTTP_PENDING;
    http->started = false;
}

static void fail(struct imode_http *http) {
    http->result = IMODE_HTTP_FAILED;
}

static void start(struct imode_http *http, const struct parsed_request *req) {
    const bool post = strcmp(req->method, "POST") == 0;
    if (!post && strcmp(req->method, "GET") != 0) {
        imode_log("i-mode: Unsupported or malformed HTTP request.\n");
        fail(http);
        return;
    }

    struct imode_http_job *job = calloc(1, sizeof(*job));
    if (!job) {
        fail(http);
        return;
    }

    job->post = post;
    snprintf(job->url, sizeof(job->url), "%s", req->url);
    snprintf(job->user_agent, sizeof(job->user_agent), "%s", req->user_agent);
    snprintf(job->content_type, sizeof(job->content_type), "%s", req->content_type);
    if (post && req->body_len) {
        job->body = malloc(req->body_len);
        if (!job->body) {
            free(job);
            fail(http);
            return;
        }
        memcpy(job->body, req->body, req->body_len);
        job->body_len = req->body_len;
    }

    job->refs = 2;
    http->job = job;
    if (imode_thread_start(worker, job) != 0) {
        imode_log("i-mode: Can't start the HTTP task.\n");
        job->refs = 1;
        job_release(job);
        http->job = NULL;
        fail(http);
    }
}

void imode_http_receive(struct imode_http *http, const uint8_t *data, size_t len) {
    if (http->started) {
        return;
    }

    if (http->request_len + len > http->request_cap) {
        size_t cap = http->request_cap ? http->request_cap : 512;
        while (cap < http->request_len + len) {
            cap *= 2;
        }
        if (cap > MAX_REQUEST_SIZE + 4096) {
            imode_log("i-mode: The request is too large.\n");
            http->started = true;
            fail(http);
            return;
        }
        uint8_t *bigger = realloc(http->request, cap);
        if (!bigger) {
            http->started = true;
            fail(http);
            return;
        }
        http->request = bigger;
        http->request_cap = cap;
    }
    memcpy(http->request + http->request_len, data, len);
    http->request_len += len;

    struct parsed_request req;
    const int ret = parse_request(http->request, http->request_len, &req);
    if (ret == 0) {
        return;
    }

    http->started = true;
    if (ret < 0) {
        imode_log("i-mode: Unsupported or malformed HTTP request.\n");
        fail(http);
        return;
    }
    start(http, &req);
}

enum imode_http_result imode_http_poll(struct imode_http *http, uint8_t **data, size_t *len) {
    struct imode_http_job *job = http->job;
    if (job && __atomic_load_n(&job->done, __ATOMIC_ACQUIRE)) {
        imode_log("i-mode: Server replied with status %d, %u bytes.\n", job->status, (unsigned)job->data_len);
        if (job->status <= 0) {
            /* Games may not expect an error page here. Uchuujin tte Naani? crashes if the page is short. */
            imode_log("i-mode: Can't reach the server.\n");
            fail(http);
        }
        else {
            http->response = imode_http_build_response(job->status, job->reply_type, job->data, job->data_len,
                &http->response_len);
            http->result = http->response ? IMODE_HTTP_RESPONSE : IMODE_HTTP_FAILED;
        }
        job_release(job);
        http->job = NULL;
    }

    const enum imode_http_result result = http->result;
    if (result == IMODE_HTTP_RESPONSE) {
        *data = http->response;
        *len = http->response_len;
        http->response = NULL;
        http->response_len = 0;
    }
    http->result = IMODE_HTTP_PENDING;
    return result;
}
