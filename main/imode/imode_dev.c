/*
 * SPDX-License-Identifier: GPL-3.0+
 */

#include <string.h>
#include "imode_dev.h"
#include "imode_phone.h"
#include "imode_port.h"

/* Flags of the RESET command. */
#define RESET_SEND_QUEUE 0x01
#define RESET_RECEIVE_QUEUE 0x02
#define RESET_SHUT_DOWN 0x10

#define STATUS_AWAKE 0x01
/* The driver of Shutokou Battle 0 (IMODEMAN 2.01) treats the phone as lost if both bits are clear during a gateway
 * connection, newer drivers ignore them. Their exact meaning is not known, needs proper testing. */
#define STATUS_CONNECTED 0x0c

#define DATA_OFFSET 2
#define BLOCK_MESSAGE_OFFSET (DATA_OFFSET + IMODE_BLOCK_SIZE)
#define BLOCK_MESSAGE_CAPACITY 2
#define MESSAGE_CAPACITY 0x19

static struct imode_phone phone;
static uint32_t dropped_reported;

void imode_dev_init(void) {
    /* imode_shared is not cleared, the ISR may already use it. It starts zeroed. */
    imode_phone_init(&phone, &imode_shared.msg);
}

static uint8_t xor_sum(const uint8_t *data, uint32_t len) {
    uint8_t sum = 0;
    for (uint32_t i = 0; i < len; i++) {
        sum ^= data[i];
    }
    return sum;
}

/* Returns true if the checksum is right. */
static bool receive_message(const uint8_t *cmd, uint32_t offset, uint32_t capacity) {
    const uint32_t checksum_offset = offset + 1 + capacity;
    if (xor_sum(cmd + DATA_OFFSET, checksum_offset - DATA_OFFSET) != cmd[checksum_offset]) {
        imode_log("i-mode: Port command %02X has a bad checksum, ignoring its data.\n", cmd[1]);
        return false;
    }

    uint32_t len = cmd[offset];
    if (len > capacity) {
        len = capacity;
    }
    imode_phone_receive_message_bytes(&phone, cmd + offset + 1, len);
    return true;
}

static void prepare_block(void) {
    if (imode_shared.block_ready) {
        return; /* the ISR didn't take the last one yet */
    }
    imode_phone_transmit_block(&phone, imode_shared.block);
    imode_ring_barrier();
    imode_shared.block_ready = 1;
}

static void process_cmd(const uint8_t *cmd, uint32_t len) {
    if (len < 2 || len != imode_isr_cmd_len(cmd[1])) {
        return;
    }

    switch (cmd[1]) {
        case IMODE_CMD_WAKE_UP:
            imode_phone_wake_up(&phone);
            break;

        case IMODE_CMD_RESET:
        {
            const uint8_t flags = cmd[2];
            if (flags & RESET_SHUT_DOWN) {
                imode_phone_reset(&phone);
                /* Drop a prepared block, it belongs to the old link. */
                imode_shared.block_ready = 0;
            }
            if (flags & RESET_SEND_QUEUE) {
                imode_phone_clear_send_queue(&phone);
            }
            if (flags & RESET_RECEIVE_QUEUE) {
                imode_phone_clear_receive_queue(&phone);
            }
            break;
        }

        case IMODE_CMD_EXCHANGE_BLOCK:
            if (receive_message(cmd, BLOCK_MESSAGE_OFFSET, BLOCK_MESSAGE_CAPACITY)) {
                imode_phone_receive_block(&phone, cmd + DATA_OFFSET);
            }
            imode_phone_tick(&phone);
            prepare_block();
            break;

        case IMODE_CMD_EXCHANGE_MESSAGE:
            receive_message(cmd, DATA_OFFSET, MESSAGE_CAPACITY);
            imode_phone_tick(&phone);
            break;

        case IMODE_CMD_EXCHANGE_BYTE:
            if (cmd[2] == 1) {
                imode_phone_receive_message_bytes(&phone, cmd + 3, 1);
            }
            imode_phone_tick(&phone);
            break;

        default:
            break;
    }

    imode_shared.status = (phone.awake ? STATUS_AWAKE : 0) | (phone.gateway_connected ? STATUS_CONNECTED : 0);
}

bool imode_dev_process(void) {
    bool any = false;
    uint32_t rd = imode_shared.cmd_rd;
    while (rd != imode_shared.cmd_wr) {
        imode_ring_barrier();
        const uint32_t slot = rd % IMODE_CMD_QUEUE_SIZE;
        process_cmd(imode_shared.cmd[slot].data, imode_shared.cmd[slot].len);
        rd++;
        imode_ring_barrier();
        imode_shared.cmd_rd = rd;
        any = true;
    }

    if (imode_shared.cmd_dropped != dropped_reported) {
        dropped_reported = imode_shared.cmd_dropped;
        imode_log("i-mode: %u port command(s) dropped so far.\n", (unsigned)dropped_reported);
    }
    return any;
}
