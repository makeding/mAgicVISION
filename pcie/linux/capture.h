/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_LINUX_CAPTURE_H
#define MB86H_PCIE_LINUX_CAPTURE_H

#include <linux/types.h>
#define MB86H_PCIE_CAPTURE_MAX_BYTES (8U * 1024U * 1024U)

struct pcie_chip;
struct mb86H_pcie_capture;

struct mb86H_pcie_capture_status {
    size_t block_bytes;
    size_t capacity_bytes;
    u64 generation, bytes, consumed;
    size_t retained, free_bytes;
    u64 blocks;
    u64 armed;
    int first_error;
    int start_status;
    int stop_status;
    bool active;
    bool completed;
    bool stop_confirmed;
};

int mb86H_pcie_capture_start(struct pcie_chip *, size_t, size_t, u64,
                              struct mb86H_pcie_capture **);
int mb86H_pcie_capture_start_diagnostic(struct pcie_chip *,size_t,size_t,u64,
                              struct mb86H_pcie_capture **);
int mb86H_pcie_capture_stop(struct mb86H_pcie_capture *);
int mb86H_pcie_capture_consume(struct mb86H_pcie_capture *,u64,u64);
void mb86H_pcie_capture_receiver_stopped(struct mb86H_pcie_capture *);
void mb86H_pcie_capture_status(struct mb86H_pcie_capture *,
                                struct mb86H_pcie_capture_status *);
void mb86H_pcie_capture_cleanup(struct mb86H_pcie_capture *);

#endif
