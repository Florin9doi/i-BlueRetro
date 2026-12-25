/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * Runs in the port ISR on core 1: everything is in IRAM, nothing may touch flash or call into FreeRTOS.
 */

#include <string.h>
#include "imode_dev.h"
#include "imode_port.h"

#define ACKNOWLEDGE 0x5a

/* Offsets in the replies of 14h and 15h: [block] message length, message, XOR checksum, 2 bytes status. */
#define DATA_OFFSET 2
#define BLOCK_MESSAGE_OFFSET (DATA_OFFSET + IMODE_BLOCK_SIZE)
#define BLOCK_MESSAGE_CAPACITY 2
#define MESSAGE_CAPACITY 0x19

struct imode_shared imode_shared;

IMODE_IRAM uint32_t imode_isr_cmd_len(uint8_t cmd) {
    switch (cmd) {
        case IMODE_CMD_QUERY:
        case IMODE_CMD_WAKE_UP:
        case IMODE_CMD_SET_MODE:
        case IMODE_CMD_RESET:
            return 5;
        case IMODE_CMD_SET_PARAMETERS:
            return 7;
        case IMODE_CMD_EXCHANGE_BLOCK:
            return 0x88;
        case IMODE_CMD_EXCHANGE_MESSAGE:
            return 0x1f;
        case IMODE_CMD_EXCHANGE_BYTE:
            return 6;
        default:
            return 0;
    }
}

static IMODE_IRAM uint8_t xor_sum(const uint8_t *data, uint32_t len) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) {
        sum ^= data[i];
    }
    return sum;
}

/* Message length, message and checksum (from DATA_OFFSET up to the message) at offset. */
static IMODE_IRAM void fill_message(uint8_t *tx, uint32_t offset, uint32_t capacity) {
    memset(tx + offset + 1, 0, capacity);
    tx[offset] = (uint8_t)imode_ring_pop(&imode_shared.msg, tx + offset + 1, capacity);
    const uint32_t checksum_offset = offset + 1 + capacity;
    tx[checksum_offset] = xor_sum(tx + DATA_OFFSET, checksum_offset - DATA_OFFSET);
}

IMODE_IRAM void imode_isr_build_reply(uint8_t cmd, uint8_t *tx) {
    const uint32_t len = imode_isr_cmd_len(cmd);
    tx[1] = ACKNOWLEDGE;
    memset(tx + 2, 0, len - 2);

    switch (cmd) {
        case IMODE_CMD_QUERY:
            tx[2] = 0x8e;
            break;
        case IMODE_CMD_SET_PARAMETERS:
            tx[2] = 0x6f; /* the parameters are echoed by imode_isr_byte */
            break;
        case IMODE_CMD_WAKE_UP:
            tx[2] = 0xc0;
            break;
        case IMODE_CMD_SET_MODE:
            tx[2] = 0x4a;
            break;
        case IMODE_CMD_RESET:
            tx[2] = 0x56;
            break;
        case IMODE_CMD_EXCHANGE_BLOCK:
            if (imode_shared.block_ready) {
                imode_ring_barrier();
                memcpy(tx + DATA_OFFSET, imode_shared.block, IMODE_BLOCK_SIZE);
                imode_ring_barrier();
                imode_shared.block_ready = 0;
            }
            fill_message(tx, BLOCK_MESSAGE_OFFSET, BLOCK_MESSAGE_CAPACITY);
            break;
        case IMODE_CMD_EXCHANGE_MESSAGE:
            fill_message(tx, DATA_OFFSET, MESSAGE_CAPACITY);
            break;
        case IMODE_CMD_EXCHANGE_BYTE:
            /* Not used by the driver of Check-i-TV, needs proper testing. */
            tx[2] = (uint8_t)imode_ring_pop(&imode_shared.msg, tx + 3, 1);
            break;
    }

    tx[len - 2] = imode_shared.status;
    tx[len - 1] = 0;
}

IMODE_IRAM void imode_isr_byte(uint8_t cmd, uint32_t idx, const uint8_t *rx, uint8_t *tx) {
    if (cmd != IMODE_CMD_SET_PARAMETERS) {
        return;
    }
    if (idx == 2) {
        tx[3] = rx[2];
    }
    else if (idx == 3) {
        tx[4] = (rx[3] > 4) ? 0 : rx[3];
    }
}

IMODE_IRAM void imode_isr_queue_cmd(const uint8_t *rx, uint32_t len) {
    const uint32_t wr = imode_shared.cmd_wr;
    if (wr - imode_shared.cmd_rd >= IMODE_CMD_QUEUE_SIZE || len > IMODE_MAX_CMD_LEN) {
        imode_shared.cmd_dropped++;
        return;
    }
    const uint32_t slot = wr % IMODE_CMD_QUEUE_SIZE;
    memcpy(imode_shared.cmd[slot].data, rx, len);
    imode_shared.cmd[slot].len = (uint8_t)len;
    imode_ring_barrier();
    imode_shared.cmd_wr = wr + 1;
}
