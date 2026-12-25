/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * Link layer of the i-mode adaptor: the 80h byte blocks of command 14h, and the frames they carry.
 *
 * The frames are LAPB (X.25 layer 2): modulo 8 I/RR/RNR/REJ/SABM/DISC/UA/DM frames with the X.25 FCS. Checked against
 * the driver of Check-i-TV (IMODEMAN.IRX, "Access TLm"). The PS2 is the DTE, this is the DCE (phone) side.
 * Fixed size buffers, nothing is allocated.
 */

#ifndef _IMODE_LINK_H_
#define _IMODE_LINK_H_

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define IMODE_BLOCK_SIZE 0x80
#define IMODE_MAX_FRAGMENT_SIZE 0x58

/* Largest transport packet: checksum, data header and a segment of 1400 bytes. */
#define IMODE_MAX_PACKET_SIZE 1412
#define IMODE_LINK_PACKET_SLOTS 6
#define IMODE_LINK_FRAME_RING_SIZE 3072
/* The largest frame the driver can reassemble. */
#define IMODE_MAX_FRAME_SIZE 0xbc8

typedef void (*imode_link_packet_cb)(void *ctx, const uint8_t *packet, size_t len);
typedef void (*imode_link_down_cb)(void *ctx);

struct imode_link {
    imode_link_packet_cb on_packet;
    imode_link_down_cb on_down;
    void *ctx;

    bool up;
    bool peer_busy;    /* RNR received */
    bool adaptor_hold; /* busy flag in the last block from the PS2 */
    bool reject_sent;
    uint8_t vs; /* next sequence number to send */
    uint8_t va; /* oldest unacknowledged sequence number */
    uint8_t vr; /* next sequence number expected */
    uint32_t ack_timer;

    /* Packets in order: the first pkt_sent ones are sent and not acknowledged (V(A) is at pkt_head), the rest is not
     * sent yet. Going back N only resets pkt_sent. */
    uint8_t pkt_head;
    uint8_t pkt_count;
    uint8_t pkt_sent;
    uint16_t pkt_len[IMODE_LINK_PACKET_SLOTS];
    uint8_t pkt[IMODE_LINK_PACKET_SLOTS][IMODE_MAX_PACKET_SIZE];

    /* Frames with FCS waiting to be fragmented, each one stored as a 16 bit length and its bytes. */
    uint8_t frames[IMODE_LINK_FRAME_RING_SIZE];
    size_t frame_head;
    size_t frame_used;
    size_t frame_pos; /* bytes of the first frame already sent */

    uint8_t rx_frame[IMODE_MAX_FRAME_SIZE];
    size_t rx_len;
};

void imode_link_init(struct imode_link *link, imode_link_packet_cb on_packet, imode_link_down_cb on_down, void *ctx);
void imode_link_reset(struct imode_link *link);

/* Handles a block sent by the PS2. */
void imode_link_receive_block(struct imode_link *link, const uint8_t *block);

/* Fills the next block for the PS2. Also drives the retransmission timer, so call it once per exchange. */
void imode_link_transmit_block(struct imode_link *link, uint8_t *block);

/* Queues a transport layer packet. */
void imode_link_send_packet(struct imode_link *link, const uint8_t *packet, size_t len);

/* X.25 FCS: CRC16-CCITT, reflected, init FFFFh, result inverted. */
uint16_t imode_link_fcs(const uint8_t *data, size_t len);

#endif /* _IMODE_LINK_H_ */
