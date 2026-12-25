/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * URL redirection for the i-mode adaptor. The original i-mode servers are long gone, so every URL a game asks for is
 * mapped to a replacement server. The table is hardcoded for now.
 */

#ifndef _IMODE_REDIRECT_H_
#define _IMODE_REDIRECT_H_

#include <stddef.h>
#include <stdbool.h>

struct imode_redirect_rule {
    const char *from; /* URL prefix the game asks for, e.g. "http://checkitv.jp.playstation.com/" */
    const char *to;   /* replacement prefix, "{host}" stands for the default host */
};

/* Maps a URL. The longest matching prefix wins. URLs without a matching rule keep their path and go to the default
 * host, so the original domain is only ever contacted if a rule explicitly points to it.
 * default_host is "host[:port]". Returns false if the URL is not http(s) or doesn't fit in out. */
bool imode_redirect_apply(const struct imode_redirect_rule *rules, size_t rule_count, const char *default_host,
    const char *url, char *out, size_t out_size);

/* The rules for the servers used by known games. */
extern const struct imode_redirect_rule imode_default_rules[];
extern const size_t imode_default_rule_count;

#endif /* _IMODE_REDIRECT_H_ */
