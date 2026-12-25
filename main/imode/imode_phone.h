/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * The mobile phone behind the i-mode adaptor. Speaks the phone's message protocol (login, gateway connection, keep
 * alive) and owns the layers which carry the HTTP traffic while the gateway is connected.
 */

#ifndef _IMODE_PHONE_H_
#define _IMODE_PHONE_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "imode_http.h"
#include "imode_link.h"
#include "imode_ring.h"
#include "imode_transport.h"

#define IMODE_MAX_MESSAGE_SIZE 32

struct imode_phone {
    bool awake;
    bool gateway_connected;
    uint32_t wake_up_delay;
    uint8_t rx_message[IMODE_MAX_MESSAGE_SIZE];
    size_t rx_len;
    struct imode_ring *tx; /* message bytes for the PS2 */

    struct imode_http http;
    struct imode_link link;
    struct imode_transport transport;
};

void imode_phone_init(struct imode_phone *phone, struct imode_ring *tx);

/* Powers the phone interface down and drops everything. */
void imode_phone_reset(struct imode_phone *phone);

/* Wakes the phone interface up, it reports back with a message a moment later. */
void imode_phone_wake_up(struct imode_phone *phone);

/* Clears the message queues, without affecting connections. */
void imode_phone_clear_receive_queue(struct imode_phone *phone);
void imode_phone_clear_send_queue(struct imode_phone *phone);

/* Message bytes from the PS2. The other direction goes through the tx ring. */
void imode_phone_receive_message_bytes(struct imode_phone *phone, const uint8_t *data, size_t len);

/* Exchanges the 80h byte blocks of the link layer. */
void imode_phone_receive_block(struct imode_phone *phone, const uint8_t *block);
void imode_phone_transmit_block(struct imode_phone *phone, uint8_t *block);

/* Advances timers and transfers. Call once per polling command. */
void imode_phone_tick(struct imode_phone *phone);

#endif /* _IMODE_PHONE_H_ */
