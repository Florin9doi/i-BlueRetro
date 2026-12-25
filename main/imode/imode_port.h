/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * Platform services used by the i-mode adaptor emulation. The protocol code only depends on this header and on BSD
 * sockets, so it also builds on a PC (see tools/imode_host/), where it can be tested without the hardware.
 */

#ifndef _IMODE_PORT_H_
#define _IMODE_PORT_H_

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

void imode_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

void imode_sleep_ms(uint32_t ms);

/* Functions which run in the port ISR on core 1 have to be in IRAM. */
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define IMODE_IRAM IRAM_ATTR
#else
#define IMODE_IRAM
#endif

/* Runs fn(arg) in a new thread/task, which ends when fn returns. Returns 0 on success. */
int imode_thread_start(void (*fn)(void *arg), void *arg);

/* "host[:port]" of the server that gets every redirected request ("{host}" in the rules). On the adapter this is
 * CONFIG_BLUERETRO_IMODE_HOST, or if that is empty the gateway of the PAN link (the PC) on port 8080.
 * Returns false if there is none yet. */
bool imode_default_host(char *buf, size_t size);

/* Asks the platform to bring the network up, if it is not. Called when a game connects to the gateway. */
void imode_network_request(void);

#endif /* _IMODE_PORT_H_ */
