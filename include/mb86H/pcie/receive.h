/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_RECEIVE_H
#define MB86H_PCIE_RECEIVE_H

#ifdef __KERNEL__
#include <linux/types.h>
typedef u32 uint32_t;
typedef u64 uint64_t;
#else
#include <stdint.h>
#endif

/* Raw PCIe receive role 0.  Memory allocation, ISR registration and buffer
 * ownership stay with the Linux glue; this file only describes the proven
 * target-driver register transaction. */
struct mb86H_pcie_receive_io {
    int (*read32)(void *opaque, uint32_t offset, uint32_t *value);
    int (*write32)(void *opaque, uint32_t offset, uint32_t value);
    void (*delay_us)(void *opaque, unsigned int usec);
};

/* RX may rearm before publishing the preceding completion. The two counters
 * are independent snapshots: validate against the stable granted window,
 * then wait until completion publication and rearm have both caught up.
 * Returns -1 for an impossible epoch, 0 to wait, 1 to grant the next window. */
static inline int mb86H_pcie_receive_credit_ready(uint64_t completed,
                                                 uint64_t armed,uint32_t granted)
{
    if(completed>granted || armed>(uint64_t)granted+1)return -1;
    return completed==granted && armed==completed+1;
}

enum mb86H_pcie_rx_control_mode {
    MB86H_PCIE_RX_CONTROL_XSW = 0,
    MB86H_PCIE_RX_CONTROL_PIXELA = 1,
};

/* Normal continuous capture may use one conservative 256 KiB descriptor.
 * Probe and attach-only paths keep their separate 64 KiB limit. */
#define MB86H_PCIE_RECEIVE_MAX_BYTES 0x40000U

struct mb86H_pcie_receive {
    const struct mb86H_pcie_receive_io *io;
    void *opaque;
    unsigned int chip;             /* target role: 0 or 1 */
    unsigned int active;
    unsigned int control_mode;     /* explicit diagnostic mode; fixed while active */
};

struct mb86H_pcie_receive_result {
    uint32_t status;
    uint32_t mask;
    uint32_t control;
    uint32_t phase;
    uint32_t acknowledged;
};

/* Submit one raw host-DMA destination.  The first implementation accepts the
 * target-proven 32-bit address form only. */
int mb86H_pcie_receive_submit(struct mb86H_pcie_receive *receive,
                                 uint64_t dma, uint32_t bytes,
                                 struct mb86H_pcie_receive_result *result);

/* Return 1 only after one completion has been acknowledged, 0 while pending. */
int mb86H_pcie_receive_poll(struct mb86H_pcie_receive *receive,
                               struct mb86H_pcie_receive_result *result);

/* On failure active remains set: callers must retain the DMA buffer. */
int mb86H_pcie_receive_stop(struct mb86H_pcie_receive *receive,
                               struct mb86H_pcie_receive_result *result);

#endif
