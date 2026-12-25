/*
 * SPDX-License-Identifier: GPL-3.0+
 *
 * Single producer, single consumer byte ring. The producer runs on core 0 (FreeRTOS), the consumer is the port ISR on
 * core 1 (bare metal), so it has no locks. Only the producer writes wr and the flush fields, only the consumer
 * writes rd and flush_ack.
 */

#ifndef _IMODE_RING_H_
#define _IMODE_RING_H_

#include <stdint.h>
#include <stdbool.h>

#define IMODE_RING_SIZE 256 /* power of 2 */

struct imode_ring {
    volatile uint32_t wr;
    volatile uint32_t rd;
    volatile uint32_t flush_seq;
    volatile uint32_t flush_pos;
    volatile uint32_t flush_ack;
    uint8_t buf[IMODE_RING_SIZE];
};

static inline __attribute__((always_inline)) void imode_ring_barrier(void) {
    __sync_synchronize();
}

/* Producer */
static inline __attribute__((always_inline)) bool imode_ring_push(struct imode_ring *ring, uint8_t value) {
    const uint32_t wr = ring->wr;
    if (wr - ring->rd >= IMODE_RING_SIZE) {
        return false;
    }
    ring->buf[wr % IMODE_RING_SIZE] = value;
    imode_ring_barrier();
    ring->wr = wr + 1;
    return true;
}

/* Producer: drops what is queued now. Bytes pushed afterwards are kept. */
static inline __attribute__((always_inline)) void imode_ring_flush(struct imode_ring *ring) {
    ring->flush_pos = ring->wr;
    imode_ring_barrier();
    ring->flush_seq = ring->flush_seq + 1;
}

/* Consumer */
static inline __attribute__((always_inline)) uint32_t imode_ring_pop(struct imode_ring *ring, uint8_t *out, uint32_t max) {
    uint32_t rd = ring->rd;
    const uint32_t seq = ring->flush_seq;
    if (seq != ring->flush_ack) {
        imode_ring_barrier();
        const uint32_t pos = ring->flush_pos;
        if ((int32_t)(pos - rd) > 0) {
            rd = pos;
        }
        ring->flush_ack = seq;
    }

    const uint32_t wr = ring->wr;
    imode_ring_barrier();
    uint32_t count = 0;
    while (count < max && rd != wr) {
        out[count++] = ring->buf[rd % IMODE_RING_SIZE];
        rd++;
    }
    imode_ring_barrier();
    ring->rd = rd;
    return count;
}

#endif /* _IMODE_RING_H_ */
