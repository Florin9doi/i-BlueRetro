/*
 * SPDX-License-Identifier: GPL-3.0+
 */

#include <ctype.h>
#include <string.h>
#include <strings.h>
#include "imode_redirect.h"

#define HOST_PLACEHOLDER "{host}"

const struct imode_redirect_rule imode_default_rules[] = {
    {"http://checkitv.jp.playstation.com/", "http://{host}/"}, /* Check-i-TV (SCPS-11011) */
    {"http://www.pg-net.co.jp/", "http://{host}/"},            /* America Oudan Ultra Quiz (SLPS-25106) */
    {"http://sb0.genki.co.jp/", "http://{host}/"},             /* Shutokou Battle 0 (SLPS-25028) */
    {"http://moimoi8933.taito.co.jp/", "http://{host}/"},      /* Uchuujin tte Naani? (SLPM-62070) */
    {"http://ps2.gallopracer.net/", "http://{host}/"},         /* Gallop Racer 5 (SLPS-25036) */
    {"http://ps2i.genki.co.jp/", "http://{host}/"},            /* Tamamayu Monogatari 2 (SLPS-25054) */
    {"http://dk-vpachi.isao.net/", "http://{host}/"},          /* Neppachi Gold: CR Monster Mansion (SLPS-20212) */
    {"http://aba.newtype-i.com/", "http://{host}/"},           /* Abarenbou Princess (SLPM-65054) */
    {"http://drecla.bandai.co.jp/", "http://{host}/"},         /* Jitsumei Jikkyou Keiba: Dream Classic (SLPS-25021, SLPS-25068, SLPS-25125) */
};
const size_t imode_default_rule_count = sizeof(imode_default_rules) / sizeof(imode_default_rules[0]);

/* Splits "scheme://rest". The scheme is empty if there is none. */
static void split_scheme(const char *url, const char **scheme, size_t *scheme_len, const char **rest) {
    const char *pos = strstr(url, "://");
    if (!pos) {
        *scheme = url;
        *scheme_len = 0;
        *rest = url;
    }
    else {
        *scheme = url;
        *scheme_len = (size_t)(pos - url);
        *rest = pos + 3;
    }
}

static size_t host_length(const char *rest, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (rest[i] == '/' || rest[i] == '?' || rest[i] == '#') {
            return i;
        }
    }
    return len;
}

static bool scheme_is(const char *scheme, size_t len, const char *name) {
    return len == strlen(name) && strncasecmp(scheme, name, len) == 0;
}

/* Host names are case insensitive, paths are not. */
static bool match_prefix(const char *rest, size_t rest_len, const char *prefix, size_t prefix_len) {
    const size_t host_len = host_length(prefix, prefix_len);
    if (host_len == 0 || rest_len < prefix_len || strncasecmp(rest, prefix, host_len) != 0
            || memcmp(rest + host_len, prefix + host_len, prefix_len - host_len) != 0) {
        return false;
    }

    /* Only match whole hosts and path components: "ne-net.com" must not match "ne-net.com.example". */
    if (rest_len == prefix_len || prefix[prefix_len - 1] == '/') {
        return true;
    }
    const char next = rest[prefix_len];
    return next == '/' || next == '?' || next == '#' || (next == ':' && host_len == prefix_len);
}

struct out_buf {
    char *data;
    size_t size;
    size_t len;
    bool overflow;
};

static void out_append(struct out_buf *out, const char *str, size_t len) {
    if (out->len + len + 1 > out->size) {
        out->overflow = true;
        return;
    }
    memcpy(out->data + out->len, str, len);
    out->len += len;
    out->data[out->len] = '\0';
}

bool imode_redirect_apply(const struct imode_redirect_rule *rules, size_t rule_count, const char *default_host,
        const char *url, char *out_data, size_t out_size) {
    struct out_buf out = {out_data, out_size, 0, false};
    if (out_size == 0) {
        return false;
    }
    out_data[0] = '\0';

    /* Accept "http://host/" as well as "host" for the default host. */
    const char *dh_scheme, *dh_rest;
    size_t dh_scheme_len;
    split_scheme(default_host, &dh_scheme, &dh_scheme_len, &dh_rest);
    const size_t dh_len = host_length(dh_rest, strlen(dh_rest));

    const char *scheme, *rest;
    size_t scheme_len;
    split_scheme(url, &scheme, &scheme_len, &rest);
    const size_t rest_len = strlen(rest);
    if (host_length(rest, rest_len) == 0 || (!scheme_is(scheme, scheme_len, "http") && !scheme_is(scheme, scheme_len, "https"))) {
        return false;
    }

    const struct imode_redirect_rule *best = NULL;
    size_t best_prefix_len = 0;
    for (size_t i = 0; i < rule_count; i++) {
        const char *rule_scheme, *prefix;
        size_t rule_scheme_len;
        split_scheme(rules[i].from, &rule_scheme, &rule_scheme_len, &prefix);
        if (rule_scheme_len && !(rule_scheme_len == scheme_len && strncasecmp(rule_scheme, scheme, scheme_len) == 0)) {
            continue;
        }
        const size_t prefix_len = strlen(prefix);
        if (prefix_len > best_prefix_len && match_prefix(rest, rest_len, prefix, prefix_len)) {
            best = &rules[i];
            best_prefix_len = prefix_len;
        }
    }

    if (!best) {
        const char *path = rest + host_length(rest, rest_len);
        out_append(&out, "http://", 7);
        out_append(&out, dh_rest, dh_len);
        if (path[0] != '/') {
            out_append(&out, "/", 1);
        }
        out_append(&out, path, strlen(path));
        return !out.overflow;
    }

    /* Target with the scheme and the default host filled in. */
    const char *to = best->to;
    if (!strstr(to, "://")) {
        out_append(&out, "http://", 7);
    }
    for (const char *p = to; *p;) {
        const char *ph = strstr(p, HOST_PLACEHOLDER);
        if (!ph) {
            out_append(&out, p, strlen(p));
            break;
        }
        out_append(&out, p, (size_t)(ph - p));
        out_append(&out, dh_rest, dh_len);
        p = ph + strlen(HOST_PLACEHOLDER);
    }

    /* Join without losing or doubling the slash between both parts. */
    const char *tail = rest + best_prefix_len;
    const bool target_slash = out.len > 0 && out.data[out.len - 1] == '/';
    const bool prefix_slash = best_prefix_len > 0 && rest[best_prefix_len - 1] == '/';
    if (target_slash && tail[0] == '/') {
        tail++;
    }
    else if (!target_slash && prefix_slash && tail[0] != '\0') {
        out_append(&out, "/", 1);
    }
    out_append(&out, tail, strlen(tail));
    return !out.overflow;
}
