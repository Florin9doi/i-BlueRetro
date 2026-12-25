/*
 * SPDX-License-Identifier: GPL-3.0+
 */

#include <string.h>
#include "imode_phone.h"
#include "imode_port.h"

/* In polls. The driver clears its queues right after waking the phone up, so the notification must not come at once. */
#define WAKE_UP_DELAY 30

/* Reported to the driver with every gateway ping. Zero is treated as "out of range". */
#define SIGNAL_STRENGTH 3

#define COMMAND_PING 0x8e
#define COMMAND_LOGIN 0x85
#define COMMAND_GATEWAY 0xf2

/* Returns the length of a message from the PS2. Zero if it is not known yet, or if the message is not known at all. */
static size_t get_message_length(const uint8_t *message, size_t len) {
    switch (message[0]) {
        case COMMAND_PING:
            return 1;

        case COMMAND_GATEWAY:
            return 9;

        case COMMAND_LOGIN:
            if (len < 3) {
                return 0;
            }
            switch (message[2]) {
                case 0x01: /* start */
                    return 17;
                case 0x04: /* answer to the challenge */
                    return 12;
                case 0x05: /* done */
                    return 4;
                case 0x06: /* logout */
                    return 3;
                default:
                    return 0;
            }

        default:
            return 0;
    }
}

static void queue_message(struct imode_phone *phone, const uint8_t *message, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (!imode_ring_push(phone->tx, message[i])) {
            imode_log("i-mode: Message queue is full.\n");
            return;
        }
    }
}

#define QUEUE(...) do { \
        static const uint8_t msg_[] = {__VA_ARGS__}; \
        queue_message(phone, msg_, sizeof(msg_)); \
    } while (0)

/* Layer callbacks */

static void link_packet(void *ctx, const uint8_t *packet, size_t len) {
    struct imode_phone *phone = ctx;
    imode_transport_receive_packet(&phone->transport, packet, len);
}

static void link_down(void *ctx) {
    struct imode_phone *phone = ctx;
    imode_transport_reset(&phone->transport);
    imode_http_reset(&phone->http);
}

static void transport_send(void *ctx, const uint8_t *packet, size_t len) {
    struct imode_phone *phone = ctx;
    imode_link_send_packet(&phone->link, packet, len);
}

static void transport_open(void *ctx) {
    struct imode_phone *phone = ctx;
    imode_http_reset(&phone->http);
}

static void transport_data(void *ctx, const uint8_t *data, size_t len) {
    struct imode_phone *phone = ctx;
    imode_http_receive(&phone->http, data, len);
    if (!imode_http_is_started(&phone->http)) {
        imode_transport_accept(&phone->transport);
    }
}

static void transport_close(void *ctx) {
    struct imode_phone *phone = ctx;
    imode_http_reset(&phone->http);
}

void imode_phone_init(struct imode_phone *phone, struct imode_ring *tx) {
    const struct imode_transport_cbs cbs = {
        .send = transport_send,
        .open = transport_open,
        .data = transport_data,
        .close = transport_close,
        .ctx = phone,
    };

    memset(phone, 0, sizeof(*phone));
    phone->tx = tx;
    imode_http_init(&phone->http);
    imode_link_init(&phone->link, link_packet, link_down, phone);
    imode_transport_init(&phone->transport, &cbs);
}

static void reset_layers(struct imode_phone *phone) {
    imode_link_reset(&phone->link);
    imode_transport_reset(&phone->transport);
    imode_http_reset(&phone->http);
}

void imode_phone_reset(struct imode_phone *phone) {
    phone->awake = false;
    phone->gateway_connected = false;
    phone->wake_up_delay = 0;
    phone->rx_len = 0;
    imode_ring_flush(phone->tx);
    reset_layers(phone);
}

void imode_phone_wake_up(struct imode_phone *phone) {
    /* The driver repeats the command when it connects to the gateway. Reporting a wake up again would make it believe
     * that the phone was restarted. */
    if (phone->awake) {
        return;
    }

    phone->awake = true;
    phone->wake_up_delay = WAKE_UP_DELAY;
}

void imode_phone_clear_receive_queue(struct imode_phone *phone) {
    imode_ring_flush(phone->tx);
}

void imode_phone_clear_send_queue(struct imode_phone *phone) {
    phone->rx_len = 0;
}

static void handle_message(struct imode_phone *phone) {
    const uint8_t *message = phone->rx_message;
    switch (message[0]) {
        case COMMAND_PING:
            QUEUE(0xaa);
            break;

        case COMMAND_LOGIN:
            switch (message[2]) {
                case 0x01:
                    /* Our challenge, followed by our answer to the challenge of the PS2. The driver of Check-i-TV uses
                     * the challenge for its own answer but never checks ours, so there is no need to calculate one.
                     * Needs proper testing with other games. */
                    imode_log("i-mode: Login.\n");
                    QUEUE(0x85, 0x01, 0x04, 0x00, 0x0, 0x1, 0x2, 0x3, 0x4, 0x5, 0x6, 0x7, 0x0, 0x8, 0x0, 0x0, 0x0,
                        0x0, 0x0, 0x0, 0x0, 0x0);
                    break;
                case 0x04:
                    QUEUE(0x85, 0x01, 0x02, 0x00, 0x00, 0x00);
                    break;
                case 0x06:
                    imode_log("i-mode: Logout.\n");
                    QUEUE(0x85, 0x01, 0x07);
                    break;
            }
            break;

        case COMMAND_GATEWAY:
            /* Replies: F2 00 02 xx type LH LL xx code[3] data[L] */
            switch (message[4]) {
                case 0x08:
                    imode_log("i-mode: Connecting to the gateway.\n");
                    phone->gateway_connected = true;
                    reset_layers(phone);
                    imode_network_request();
                    QUEUE(0xf2, 0x00, 0x02, 0x00, 0x08, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00);
                    break;
                case 0x00:
                    imode_log("i-mode: Disconnecting from the gateway.\n");
                    phone->gateway_connected = false;
                    reset_layers(phone);
                    QUEUE(0xf2, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00);
                    break;
                case 0x01:
                    QUEUE(0xf2, 0x00, 0x02, 0x00, 0x01, 0x00, 0x01, 0x00, SIGNAL_STRENGTH);
                    break;
                default:
                    imode_log("i-mode: Unknown gateway command %02X.\n", message[4]);
                    break;
            }
            break;
    }
}

void imode_phone_receive_message_bytes(struct imode_phone *phone, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        const uint8_t value = data[i];
        /* Parameters are 4 bit wide, so anything else starts a new message. */
        if (value & 0xf0) {
            if (phone->rx_len) {
                imode_log("i-mode: Ignoring an unknown message starting with %02X.\n", phone->rx_message[0]);
            }
            phone->rx_len = 0;
        }
        else if (phone->rx_len == 0) {
            continue;
        }

        if (phone->rx_len >= IMODE_MAX_MESSAGE_SIZE) {
            phone->rx_len = 0;
            continue;
        }
        phone->rx_message[phone->rx_len++] = value;
        if (get_message_length(phone->rx_message, phone->rx_len) == phone->rx_len) {
            handle_message(phone);
            phone->rx_len = 0;
        }
    }
}

void imode_phone_receive_block(struct imode_phone *phone, const uint8_t *block) {
    imode_link_receive_block(&phone->link, block);
}

void imode_phone_transmit_block(struct imode_phone *phone, uint8_t *block) {
    imode_link_transmit_block(&phone->link, block);
}

void imode_phone_tick(struct imode_phone *phone) {
    if (phone->wake_up_delay > 0 && --phone->wake_up_delay == 0) {
        QUEUE(0x38, 0x02);
    }

    uint8_t *response = NULL;
    size_t len = 0;
    switch (imode_http_poll(&phone->http, &response, &len)) {
        case IMODE_HTTP_RESPONSE:
            imode_transport_send_response(&phone->transport, response, len);
            break;
        case IMODE_HTTP_FAILED:
            imode_transport_abort(&phone->transport);
            break;
        case IMODE_HTTP_PENDING:
            break;
    }
    imode_transport_tick(&phone->transport);
}
