/*
 * SPDX-License-Identifier: GPL-3.0+
 */

#include <string.h>
#include "imode_link.h"
#include "imode_port.h"

/* LAPB addresses. The DCE sends commands to A and responses with B, the DTE does it the other way round. */
#define ADDRESS_A 0x03
#define ADDRESS_B 0x01

#define POLL_FINAL 0x10

#define CONTROL_RR 0x01
#define CONTROL_RNR 0x05
#define CONTROL_REJ 0x09
#define CONTROL_SABM 0x2f
#define CONTROL_DISC 0x43
#define CONTROL_UA 0x63
#define CONTROL_DM 0x0f
#define CONTROL_FRMR 0x87

/* Third byte of every I frame. The driver ignores packets for any other channel. */
#define CHANNEL 0x01

/* The modulo 8 limit is 7, but there is nothing to gain from a full window. */
#define WINDOW_SIZE 4

/* In blocks, which the driver exchanges once per vblank. */
#define ACK_TIMEOUT 180

static void handle_frame(struct imode_link *link, const uint8_t *frame, size_t len);

void imode_link_init(struct imode_link *link, imode_link_packet_cb on_packet, imode_link_down_cb on_down, void *ctx) {
    link->on_packet = on_packet;
    link->on_down = on_down;
    link->ctx = ctx;
    imode_link_reset(link);
}

void imode_link_reset(struct imode_link *link) {
    link->up = false;
    link->peer_busy = false;
    link->adaptor_hold = false;
    link->reject_sent = false;
    link->vs = 0;
    link->va = 0;
    link->vr = 0;
    link->ack_timer = 0;
    link->pkt_head = 0;
    link->pkt_count = 0;
    link->pkt_sent = 0;
    link->frame_head = 0;
    link->frame_used = 0;
    link->frame_pos = 0;
    link->rx_len = 0;
}

uint16_t imode_link_fcs(const uint8_t *data, size_t len) {
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) {
            crc = (crc & 1) ? ((crc >> 1) ^ 0x8408) : (crc >> 1);
        }
    }
    return (uint16_t)~crc;
}

/* Frame ring */

static uint8_t ring_get(const struct imode_link *link, size_t offset) {
    return link->frames[(link->frame_head + offset) % IMODE_LINK_FRAME_RING_SIZE];
}

static void ring_put(struct imode_link *link, uint8_t value) {
    link->frames[(link->frame_head + link->frame_used) % IMODE_LINK_FRAME_RING_SIZE] = value;
    link->frame_used++;
}

static bool frame_fits(const struct imode_link *link, size_t len) {
    /* Length prefix and FCS */
    return link->frame_used + 2 + len + 2 <= IMODE_LINK_FRAME_RING_SIZE;
}

/* Queues header + data (either part may be empty) as one frame and appends the FCS. */
static bool queue_frame(struct imode_link *link, const uint8_t *header, size_t header_len, const uint8_t *data,
        size_t data_len) {
    const size_t len = header_len + data_len;
    if (!frame_fits(link, len)) {
        imode_log("i-mode: Link frame queue is full, dropping a frame.\n");
        return false;
    }

    uint16_t crc = 0xffff;
    ring_put(link, (uint8_t)(len + 2));
    ring_put(link, (uint8_t)((len + 2) >> 8));
    for (size_t i = 0; i < len; i++) {
        const uint8_t value = (i < header_len) ? header[i] : data[i - header_len];
        ring_put(link, value);
        crc ^= value;
        for (int j = 0; j < 8; j++) {
            crc = (crc & 1) ? ((crc >> 1) ^ 0x8408) : (crc >> 1);
        }
    }
    crc = (uint16_t)~crc;
    ring_put(link, (uint8_t)crc);
    ring_put(link, (uint8_t)(crc >> 8));
    return true;
}

static void send_control(struct imode_link *link, uint8_t address, uint8_t control) {
    const uint8_t frame[2] = {address, control};
    queue_frame(link, frame, sizeof(frame), NULL, 0);
}

/* Packets */

static uint8_t slot_index(const struct imode_link *link, uint8_t offset) {
    return (uint8_t)((link->pkt_head + offset) % IMODE_LINK_PACKET_SLOTS);
}

static void pump_packets(struct imode_link *link) {
    while (link->up && !link->peer_busy && link->pkt_sent < link->pkt_count && link->pkt_sent < WINDOW_SIZE) {
        const uint8_t slot = slot_index(link, link->pkt_sent);
        const size_t len = link->pkt_len[slot];
        if (!frame_fits(link, 3 + len)) {
            break;
        }

        const uint8_t header[3] = {ADDRESS_A, (uint8_t)((link->vr << 5) | (link->vs << 1)), CHANNEL};
        if (link->pkt_sent == 0) {
            link->ack_timer = 0;
        }
        queue_frame(link, header, sizeof(header), link->pkt[slot], len);
        link->pkt_sent++;
        link->vs = (link->vs + 1) & 7;
    }
}

static void retransmit(struct imode_link *link) {
    /* Go back N: everything that is not acknowledged is unsent again and counted from V(A). */
    link->pkt_sent = 0;
    link->vs = link->va;
    link->ack_timer = 0;
}

static void acknowledge(struct imode_link *link, uint8_t nr) {
    const uint8_t count = (nr - link->va) & 7;
    if (count == 0) {
        return;
    }
    if (count > link->pkt_sent) {
        imode_log("i-mode: Ignoring an acknowledgement for unsent frames (nr=%u va=%u vs=%u).\n", nr, link->va,
            link->vs);
        return;
    }

    link->pkt_head = slot_index(link, count);
    link->pkt_count -= count;
    link->pkt_sent -= count;
    link->va = nr;
    link->ack_timer = 0;
}

static void disconnect(struct imode_link *link) {
    if (!link->up) {
        return;
    }

    imode_log("i-mode: Link is down.\n");
    imode_link_reset(link);
    link->on_down(link->ctx);
}

void imode_link_send_packet(struct imode_link *link, const uint8_t *packet, size_t len) {
    if (!link->up) {
        return;
    }
    if (link->pkt_count >= IMODE_LINK_PACKET_SLOTS || len > IMODE_MAX_PACKET_SIZE) {
        imode_log("i-mode: Link packet queue is full, dropping a packet.\n");
        return;
    }

    const uint8_t slot = slot_index(link, link->pkt_count);
    memcpy(link->pkt[slot], packet, len);
    link->pkt_len[slot] = (uint16_t)len;
    link->pkt_count++;
}

void imode_link_receive_block(struct imode_link *link, const uint8_t *block) {
    /* The last byte holds flags, the rest is a list of fragments: a length byte (bit7: last fragment of the frame)
     * followed by the data. A length of zero ends the list. */
    const size_t end = IMODE_BLOCK_SIZE - 1;
    link->adaptor_hold = (block[end] & 1) != 0;

    size_t pos = 0;
    while (pos < end) {
        const uint8_t header = block[pos++];
        const size_t length = header & 0x7f;
        if (length == 0) {
            break;
        }
        if (pos + length > end) {
            imode_log("i-mode: Fragment exceeds the block, dropping the frame.\n");
            link->rx_len = 0;
            break;
        }

        if (link->rx_len + length > IMODE_MAX_FRAME_SIZE) {
            imode_log("i-mode: Frame is too long, dropping it.\n");
            link->rx_len = 0;
            pos += length;
            continue;
        }

        memcpy(link->rx_frame + link->rx_len, block + pos, length);
        link->rx_len += length;
        pos += length;

        if (header & 0x80) {
            const size_t frame_len = link->rx_len;
            link->rx_len = 0;
            handle_frame(link, link->rx_frame, frame_len);
        }
    }
}

void imode_link_transmit_block(struct imode_link *link, uint8_t *block) {
    if (link->pkt_sent > 0 && ++link->ack_timer >= ACK_TIMEOUT) {
        imode_log("i-mode: No acknowledgement, sending %u frame(s) again.\n", link->pkt_sent);
        retransmit(link);
    }

    pump_packets(link);

    memset(block, 0, IMODE_BLOCK_SIZE);
    if (link->frame_used == 0 || link->adaptor_hold) {
        return;
    }

    const size_t frame_len = ring_get(link, 0) | (ring_get(link, 1) << 8);
    size_t length = frame_len - link->frame_pos;
    if (length > IMODE_MAX_FRAGMENT_SIZE) {
        length = IMODE_MAX_FRAGMENT_SIZE;
    }
    const bool last = (link->frame_pos + length) == frame_len;
    block[0] = (uint8_t)(length | (last ? 0x80 : 0));
    for (size_t i = 0; i < length; i++) {
        block[1 + i] = ring_get(link, 2 + link->frame_pos + i);
    }

    if (last) {
        link->frame_head = (link->frame_head + 2 + frame_len) % IMODE_LINK_FRAME_RING_SIZE;
        link->frame_used -= 2 + frame_len;
        link->frame_pos = 0;
    }
    else {
        link->frame_pos += length;
    }
}

static void handle_information(struct imode_link *link, const uint8_t *frame, size_t len) {
    const uint8_t control = frame[1];
    const uint8_t poll = control & POLL_FINAL;
    if (!link->up) {
        send_control(link, ADDRESS_B, CONTROL_DM | poll);
        return;
    }

    acknowledge(link, control >> 5);

    const uint8_t ns = (control >> 1) & 7;
    if (ns != link->vr) {
        /* Only one REJ per gap. Polls still need an answer. */
        if (!link->reject_sent || poll) {
            send_control(link, ADDRESS_B, (link->reject_sent ? CONTROL_RR : CONTROL_REJ) | poll | (link->vr << 5));
        }
        link->reject_sent = true;
        return;
    }

    link->reject_sent = false;
    link->vr = (link->vr + 1) & 7;
    send_control(link, ADDRESS_B, CONTROL_RR | poll | (link->vr << 5));

    if (len > 3 && frame[2] == CHANNEL) {
        link->on_packet(link->ctx, frame + 3, len - 3);
    }
}

static void handle_frame(struct imode_link *link, const uint8_t *frame, size_t len) {
    if (len < 4) {
        return;
    }

    const size_t content_len = len - 2;
    const uint16_t fcs = (uint16_t)(frame[len - 2] | (frame[len - 1] << 8));
    if (imode_link_fcs(frame, content_len) != fcs) {
        imode_log("i-mode: Dropping a frame with a bad FCS.\n");
        return;
    }

    const uint8_t address = frame[0];
    const uint8_t control = frame[1];
    const uint8_t poll = control & POLL_FINAL;

    if ((control & 1) == 0) {
        handle_information(link, frame, content_len);
        return;
    }

    if ((control & 2) == 0) {
        if (!link->up) {
            send_control(link, ADDRESS_B, CONTROL_DM | poll);
            return;
        }

        const uint8_t type = control & 0x0f;
        acknowledge(link, control >> 5);
        link->peer_busy = (type == CONTROL_RNR);
        if (type == CONTROL_REJ) {
            retransmit(link);
        }

        /* An F bit without a preceding P bit is a protocol error for the driver, so only answer real polls. */
        if (address == ADDRESS_B && poll) {
            send_control(link, ADDRESS_B, CONTROL_RR | POLL_FINAL | (link->vr << 5));
        }
        return;
    }

    switch (control & ~POLL_FINAL) {
        case CONTROL_SABM:
            if (link->up) {
                disconnect(link);
            }
            imode_link_reset(link);
            link->up = true;
            send_control(link, ADDRESS_B, CONTROL_UA | poll);
            imode_log("i-mode: Link is up.\n");
            break;

        case CONTROL_DISC:
        {
            const bool was_up = link->up;
            disconnect(link);
            send_control(link, ADDRESS_B, (was_up ? CONTROL_UA : CONTROL_DM) | poll);
            break;
        }

        case CONTROL_DM:
        case CONTROL_FRMR:
            disconnect(link);
            break;

        case CONTROL_UA:
            break;

        default:
            imode_log("i-mode: Unknown link control byte %02X.\n", control);
            break;
    }
}
