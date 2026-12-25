/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * Transport layer of the i-mode adaptor (TLP), the phone/gateway side. Carries one byte stream in each direction over
 * the packets of the link layer. Only the normal communication mode (1) is implemented, where one segment is
 * acknowledged at a time. That is the only mode seen in games so far.
 */

#ifndef _IMODE_TRANSPORT_H_
#define _IMODE_TRANSPORT_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define IMODE_COMM_PARAMS_SIZE 7

struct imode_transport_cbs {
    void (*send)(void *ctx, const uint8_t *packet, size_t len); /* passes a packet to the link layer */
    void (*open)(void *ctx);                                    /* the PS2 opened a connection */
    void (*data)(void *ctx, const uint8_t *data, size_t len);  /* the PS2 sent stream data */
    void (*close)(void *ctx);                                   /* the PS2 closed the connection */
    void *ctx;
};

enum imode_transport_state {
    IMODE_TLP_CLOSED,
    IMODE_TLP_CONNECTING, /* the connect request is not answered yet */
    IMODE_TLP_OPEN,
    IMODE_TLP_CLOSING,    /* waiting for the acknowledgement of our disconnect request */
};

struct imode_transport {
    struct imode_transport_cbs cbs;

    enum imode_transport_state state;
    uint8_t connection;
    uint8_t rx_segment; /* next segment expected from the PS2 */
    uint8_t tx_segment; /* segment that is being sent */
    size_t max_segment_size;
    uint8_t connect_ack[3 + IMODE_COMM_PARAMS_SIZE + 2];
    size_t connect_ack_len;
    uint8_t *response; /* owned, freed on reset */
    size_t response_len;
    size_t response_pos;
    size_t segment_size; /* size of the unacknowledged segment, zero if there is none */
    bool has_response;
    uint8_t disconnect_reason;
    uint32_t timer;
};

void imode_transport_init(struct imode_transport *tp, const struct imode_transport_cbs *cbs);
void imode_transport_reset(struct imode_transport *tp);
void imode_transport_receive_packet(struct imode_transport *tp, const uint8_t *packet, size_t len);

/* Accepts the connection, if that did not happen yet. Has to be called if the PS2 should send more data before there
 * is a response. */
void imode_transport_accept(struct imode_transport *tp);

/* Sends the response and closes the connection afterwards. Takes ownership of data (malloc'ed). */
void imode_transport_send_response(struct imode_transport *tp, uint8_t *data, size_t len);

/* Rejects or closes the connection without a response, the driver reports an error to the game. */
void imode_transport_abort(struct imode_transport *tp);

/* Drives the retransmission timer. Call once per block exchange. */
void imode_transport_tick(struct imode_transport *tp);

/* Ones' complement sum of big endian words, like the IP checksum. Zero for a valid packet. */
uint16_t imode_transport_checksum(const uint8_t *data, size_t len);

#endif /* _IMODE_TRANSPORT_H_ */
