/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * The i-mode adaptor (SCPH-10180) on the controller port. It only answers to its own address (41h), so games see an
 * empty port when they look for a controller there.
 *
 * Like the real adaptor, a reply is shifted out while the command comes in, so it can't depend on that command. The
 * port ISR (core 1) builds each reply from state prepared in advance: the next 80h byte block and a ring of message
 * bytes. After the command ends it is queued, and core 0 processes it and prepares the block for the next exchange.
 * Everything the PS2 sends is therefore answered one exchange later, which the protocols handle like any delay.
 */

#ifndef _IMODE_DEV_H_
#define _IMODE_DEV_H_

#include <stdint.h>
#include <stdbool.h>
#include "imode_link.h"
#include "imode_ring.h"

#define IMODE_ADDRESS 0x41
#define IMODE_MAX_CMD_LEN 0x88
#define IMODE_CMD_QUEUE_SIZE 8 /* power of 2 */

#define IMODE_CMD_QUERY 0x11
#define IMODE_CMD_SET_PARAMETERS 0x12 /* probably the baud rate and protocol of the phone's port */
#define IMODE_CMD_WAKE_UP 0x13
#define IMODE_CMD_EXCHANGE_BLOCK 0x14
#define IMODE_CMD_EXCHANGE_MESSAGE 0x15
#define IMODE_CMD_SET_MODE 0x16 /* which one of the two exchange commands is used from now on */
#define IMODE_CMD_RESET 0x17
#define IMODE_CMD_EXCHANGE_BYTE 0x18

struct imode_shared {
    volatile uint8_t status;      /* Stat[0] of every reply */
    volatile uint8_t block_ready; /* set by core 0 when block holds the next block, cleared by the ISR */
    uint8_t block[IMODE_BLOCK_SIZE];
    struct imode_ring msg;        /* message bytes for the PS2 */

    /* Commands from the ISR to core 0 */
    volatile uint32_t cmd_wr;
    volatile uint32_t cmd_rd;
    volatile uint32_t cmd_dropped;
    struct {
        uint8_t len;
        uint8_t data[IMODE_MAX_CMD_LEN];
    } cmd[IMODE_CMD_QUEUE_SIZE];

};

extern struct imode_shared imode_shared;

/* ISR side (core 1, IRAM). tx is the whole reply buffer, index 0 is the byte sent with the address. */

/* Length of a command including the address, 0 if the command is unknown. */
uint32_t imode_isr_cmd_len(uint8_t cmd);

/* Fills tx[2..len-1] after the command byte was received. */
void imode_isr_build_reply(uint8_t cmd, uint8_t *tx);

/* Called after each later byte idx was received, for the replies which echo parameters. */
void imode_isr_byte(uint8_t cmd, uint32_t idx, const uint8_t *rx, uint8_t *tx);

/* Queues a complete command for core 0. */
void imode_isr_queue_cmd(const uint8_t *rx, uint32_t len);

/* Core 0 side */

void imode_dev_init(void);

/* Processes the queued commands. Returns true if there were any. */
bool imode_dev_process(void);

#endif /* _IMODE_DEV_H_ */
