/*
 * SPDX-License-Identifier: GPL-3.0+
 */

#include <stdlib.h>
#include <string.h>
#include "imode_link.h"
#include "imode_transport.h"
#include "imode_port.h"

#define TYPE_CONNECT_REQ 0x10
#define TYPE_CONNECT_ACK 0x11
#define TYPE_CONNECT_REJECT 0x12
#define TYPE_DISCONNECT_REQ 0x20
#define TYPE_DISCONNECT_ACK 0x21
#define TYPE_DATA 0x30
#define TYPE_SEGMENT_REQUEST 0x31 /* "DATA_EOF" in psx-spx, works like an acknowledgement */
#define TYPE_INFO_ACK 0x41

/* Bits of the "logic state" byte, they tell which optional fields follow. */
#define LOGIC_TRANSMIT_SEGMENT 0x01
#define LOGIC_REQUESTED_SEGMENT 0x02
#define LOGIC_REQUEST_VALID 0x04 /* the driver only looks at the requested segment if this is set too */
#define LOGIC_OPERATOR_INFO 0x08

#define SERVICE_HTTP 0x0a
#define MODE_NORMAL 0x01
#define REASON_NORMAL 0x00
/* The meaning of the other reasons (up to 8) is not known, the driver reports the same error for all of them. */
#define REASON_FAILED 0x01
#define REASON_REJECTED 0x01 /* needs proper testing */

#define SEGMENT_MASK 0x3f
#define SEGMENT_FLAGS 0xc0 /* first and last, always both in normal mode */

#define MAX_SEGMENT_SIZE 1400
#define DATA_HEADER_SIZE 7

/* The driver silently drops segments while its receive buffer is full, so they have to be repeated. */
#define RETRANSMIT_TIMEOUT 120

static void handle_segment(struct imode_transport *tp, const uint8_t *packet, size_t len, size_t logic_offset);

/* Sends a packet given without its checksum. */
static void send_packet(struct imode_transport *tp, const uint8_t *header, size_t header_len, const uint8_t *data,
        size_t data_len) {
    static uint8_t buf[2 + DATA_HEADER_SIZE + MAX_SEGMENT_SIZE];
    const size_t len = 2 + header_len + data_len;
    if (len > sizeof(buf)) {
        return;
    }

    buf[0] = 0;
    buf[1] = 0;
    memcpy(buf + 2, header, header_len);
    if (data_len) {
        memcpy(buf + 2 + header_len, data, data_len);
    }
    const uint16_t checksum = imode_transport_checksum(buf, len);
    buf[0] = (uint8_t)(checksum >> 8);
    buf[1] = (uint8_t)checksum;
    tp->cbs.send(tp->cbs.ctx, buf, len);
}

static void send4(struct imode_transport *tp, uint8_t a, uint8_t b, uint8_t c, uint8_t d, size_t len) {
    const uint8_t header[4] = {a, b, c, d};
    send_packet(tp, header, len, NULL, 0);
}

void imode_transport_init(struct imode_transport *tp, const struct imode_transport_cbs *cbs) {
    memset(tp, 0, sizeof(*tp));
    tp->cbs = *cbs;
    imode_transport_reset(tp);
}

void imode_transport_reset(struct imode_transport *tp) {
    tp->state = IMODE_TLP_CLOSED;
    tp->rx_segment = 0;
    tp->tx_segment = 0;
    tp->connect_ack_len = 0;
    free(tp->response);
    tp->response = NULL;
    tp->response_len = 0;
    tp->response_pos = 0;
    tp->segment_size = 0;
    tp->has_response = false;
    tp->disconnect_reason = REASON_NORMAL;
    tp->timer = 0;
}

uint16_t imode_transport_checksum(const uint8_t *data, size_t len) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum += (i & 1) ? data[i] : (data[i] << 8);
        sum = (sum & 0xffff) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

static void send_disconnect(struct imode_transport *tp, uint8_t type) {
    send4(tp, type, tp->connection, tp->disconnect_reason, 0, 4);
}

static void send_segment_request(struct imode_transport *tp) {
    send4(tp, TYPE_SEGMENT_REQUEST, tp->connection, tp->rx_segment, 0, 3);
}

static void send_segment(struct imode_transport *tp) {
    const uint8_t header[DATA_HEADER_SIZE] = {TYPE_DATA, tp->connection,
        LOGIC_TRANSMIT_SEGMENT | LOGIC_REQUESTED_SEGMENT, tp->rx_segment,
        (uint8_t)(SEGMENT_FLAGS | tp->tx_segment), (uint8_t)(tp->segment_size >> 8), (uint8_t)tp->segment_size};
    send_packet(tp, header, sizeof(header), tp->response + tp->response_pos, tp->segment_size);
}

static void close_connection(struct imode_transport *tp, uint8_t reason) {
    tp->timer = 0;
    tp->segment_size = 0;
    tp->disconnect_reason = reason;
    tp->state = IMODE_TLP_CLOSING;
    send_disconnect(tp, TYPE_DISCONNECT_REQ);
}

static void send_next_segment(struct imode_transport *tp) {
    tp->timer = 0;
    tp->segment_size = tp->response_len - tp->response_pos;
    if (tp->segment_size > tp->max_segment_size) {
        tp->segment_size = tp->max_segment_size;
    }
    if (tp->segment_size > 0) {
        send_segment(tp);
        return;
    }

    close_connection(tp, REASON_NORMAL);
}

static void handle_requested_segment(struct imode_transport *tp, uint8_t segment) {
    if (tp->state != IMODE_TLP_OPEN || tp->segment_size == 0 || segment != ((tp->tx_segment + 1) & SEGMENT_MASK)) {
        return;
    }

    tp->response_pos += tp->segment_size;
    tp->segment_size = 0;
    tp->tx_segment = segment;
    send_next_segment(tp);
}

static void handle_connect(struct imode_transport *tp, const uint8_t *packet, size_t len) {
    const size_t logic_offset = 13;
    if (len <= logic_offset) {
        return;
    }

    const uint8_t connection = packet[4] & 0x7f;
    if (tp->state != IMODE_TLP_CLOSED) {
        /* The driver is still waiting for the reply. */
        if (connection == tp->connection && tp->state == IMODE_TLP_CONNECTING) {
            return;
        }

        /* A repeated request means that our reply got lost. */
        if (connection == tp->connection && tp->state == IMODE_TLP_OPEN) {
            handle_segment(tp, packet, len, logic_offset);
            return;
        }
        imode_transport_reset(tp);
        tp->cbs.close(tp->cbs.ctx);
    }

    const uint8_t *params = packet + 6;
    const uint8_t mode = packet[5] & 3;
    if (packet[3] != SERVICE_HTTP || mode != MODE_NORMAL || params[2] == 0) {
        imode_log("i-mode: Rejecting a connection (service %02X, mode %u).\n", packet[3], mode);
        send4(tp, TYPE_CONNECT_REJECT, connection, REASON_REJECTED, 0, 3);
        return;
    }

    tp->state = IMODE_TLP_CONNECTING;
    tp->connection = connection;
    tp->max_segment_size = params[2] * 10;
    if (tp->max_segment_size > MAX_SEGMENT_SIZE) {
        tp->max_segment_size = MAX_SEGMENT_SIZE;
    }
    tp->cbs.open(tp->cbs.ctx);

    /* The reply repeats the parameters, which accepts them. */
    tp->connect_ack[0] = TYPE_CONNECT_ACK;
    tp->connect_ack[1] = connection;
    tp->connect_ack[2] = packet[5];
    memcpy(tp->connect_ack + 3, params, IMODE_COMM_PARAMS_SIZE);
    tp->connect_ack_len = 3 + IMODE_COMM_PARAMS_SIZE;

    /* Take the first segment number from the request and deliver the data that came with it. The reply has to wait
     * until the server was reached, because Gallop Racer 5 only handles errors before the connection is accepted. The
     * driver gives up by itself after 20 to 30 seconds. */
    size_t pos = logic_offset + 1;
    const uint8_t logic = packet[logic_offset];
    pos += (logic & LOGIC_OPERATOR_INFO) ? 2 : 0;
    pos += (logic & LOGIC_REQUESTED_SEGMENT) ? 1 : 0;
    if ((logic & LOGIC_TRANSMIT_SEGMENT) && pos < len) {
        tp->rx_segment = packet[pos] & SEGMENT_MASK;
        handle_segment(tp, packet, len, logic_offset);
    }
    else {
        imode_transport_accept(tp);
    }
}

void imode_transport_accept(struct imode_transport *tp) {
    if (tp->state != IMODE_TLP_CONNECTING) {
        return;
    }

    tp->state = IMODE_TLP_OPEN;
    tp->timer = 0;
    tp->connect_ack[tp->connect_ack_len++] = LOGIC_REQUESTED_SEGMENT | LOGIC_REQUEST_VALID;
    tp->connect_ack[tp->connect_ack_len++] = tp->rx_segment;
    send_packet(tp, tp->connect_ack, tp->connect_ack_len, NULL, 0);
    tp->connect_ack_len = 0;
}

static void handle_segment(struct imode_transport *tp, const uint8_t *packet, size_t len, size_t logic_offset) {
    const uint8_t logic = packet[logic_offset];
    size_t pos = logic_offset + 1;
    if (logic & LOGIC_OPERATOR_INFO) {
        pos += 2;
    }
    if (logic & LOGIC_REQUESTED_SEGMENT) {
        if (pos >= len) {
            return;
        }
        if (logic & LOGIC_REQUEST_VALID) {
            handle_requested_segment(tp, packet[pos] & SEGMENT_MASK);
        }
        pos++;
    }

    if (!(logic & LOGIC_TRANSMIT_SEGMENT) || pos + 3 > len) {
        return;
    }

    const uint8_t segment = packet[pos] & SEGMENT_MASK;
    const size_t length = (packet[pos + 1] << 8) | packet[pos + 2];
    pos += 3;
    if (pos + length > len) {
        imode_log("i-mode: Dropping a truncated segment.\n");
        return;
    }

    const bool expected = (segment == tp->rx_segment);
    if (expected) {
        tp->rx_segment = (tp->rx_segment + 1) & SEGMENT_MASK;
    }

    /* The first segment is acknowledged by the connect reply. Repeated segments are acknowledged again. */
    if (tp->state == IMODE_TLP_OPEN) {
        send_segment_request(tp);
    }
    if (expected) {
        tp->cbs.data(tp->cbs.ctx, packet + pos, length);
    }
}

void imode_transport_receive_packet(struct imode_transport *tp, const uint8_t *packet, size_t len) {
    if (len < 4 || imode_transport_checksum(packet, len) != 0) {
        imode_log("i-mode: Dropping a transport packet with a bad checksum.\n");
        return;
    }

    const uint8_t type = packet[2];
    if (type == TYPE_CONNECT_REQ) {
        handle_connect(tp, packet, len);
        return;
    }
    if (type == TYPE_INFO_ACK) {
        return;
    }

    if ((packet[3] & 0x7f) != tp->connection || tp->state == IMODE_TLP_CLOSED) {
        /* Let the driver finish connections we no longer know about. */
        if (type == TYPE_DISCONNECT_REQ) {
            send4(tp, TYPE_DISCONNECT_ACK, packet[3] & 0x7f, REASON_NORMAL, 0, 4);
        }
        return;
    }

    switch (type) {
        case TYPE_DATA:
            if (len > 4) {
                handle_segment(tp, packet, len, 4);
            }
            break;

        case TYPE_SEGMENT_REQUEST:
            if (len > 4) {
                handle_requested_segment(tp, packet[4] & SEGMENT_MASK);
            }
            break;

        case TYPE_DISCONNECT_REQ:
            send_disconnect(tp, TYPE_DISCONNECT_ACK);
            imode_transport_reset(tp);
            tp->cbs.close(tp->cbs.ctx);
            break;

        case TYPE_DISCONNECT_ACK:
            imode_transport_reset(tp);
            tp->cbs.close(tp->cbs.ctx);
            break;

        default:
            imode_log("i-mode: Unknown transport packet type %02X.\n", type);
            break;
    }
}

void imode_transport_send_response(struct imode_transport *tp, uint8_t *data, size_t len) {
    imode_transport_accept(tp);
    if (tp->state != IMODE_TLP_OPEN || tp->has_response) {
        free(data);
        return;
    }

    tp->response = data;
    tp->response_len = len;
    tp->response_pos = 0;
    tp->has_response = true;
    send_next_segment(tp);
}

void imode_transport_abort(struct imode_transport *tp) {
    if (tp->state == IMODE_TLP_CONNECTING) {
        send4(tp, TYPE_CONNECT_REJECT, tp->connection, REASON_FAILED, 0, 3);
        imode_transport_reset(tp);
        tp->cbs.close(tp->cbs.ctx);
        return;
    }

    if (tp->state != IMODE_TLP_OPEN || tp->has_response) {
        return;
    }

    tp->has_response = true;
    close_connection(tp, REASON_FAILED);
}

void imode_transport_tick(struct imode_transport *tp) {
    const bool waiting = (tp->state == IMODE_TLP_CLOSING) || (tp->state == IMODE_TLP_OPEN && tp->segment_size > 0);
    if (!waiting || ++tp->timer < RETRANSMIT_TIMEOUT) {
        return;
    }

    tp->timer = 0;
    if (tp->state == IMODE_TLP_CLOSING) {
        send_disconnect(tp, TYPE_DISCONNECT_REQ);
    }
    else {
        send_segment(tp);
    }
}
