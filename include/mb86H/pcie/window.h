/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_WINDOW_H
#define MB86H_PCIE_WINDOW_H
#ifdef __KERNEL__
#include <linux/types.h>
typedef u32 uint32_t;
#else
#include <stdint.h>
#endif
/* BAR2 byte offsets, not FR CPU addresses. XSW 4.18 address evidence:
 * read 0x18718, write 0x18678. No vendor command policy lives here. */
#define MB86H_PCIE_SELECTOR 0x1201d8u
#define MB86H_PCIE_WINDOW_BASE 0x140000u
#define MB86H_PCIE_INTERNAL_MAX 0xffffeu
#define MB86H_PCIE_BAR2_BYTES 0x200000u

enum mb86H_pcie_path { MB86H_PCIE_DIRECT, MB86H_PCIE_WINDOWED };
struct mb86H_pcie_io {
    int (*read32)(void *, uint32_t offset, uint32_t *value);
    /* Complete posted writes before returning. */
    int (*write32)(void *, uint32_t offset, uint32_t value);
    void (*lock)(void *, unsigned long *flags);
    void (*unlock)(void *, unsigned long flags);
};
struct mb86H_pcie_window {
    const struct mb86H_pcie_io *io;
    void *opaque;
    uint32_t bar_bytes;
    /* Access only under the board lock. Failed restoration fences both chips. */
    int restore_error;
};
struct mb86H_pcie_access_result { int access_error, restore_error; };
int mb86H_pcie_offset(enum mb86H_pcie_path, uint32_t address,
                         uint32_t bar_bytes, uint32_t *offset, uint32_t *selector);
int mb86H_pcie_read(struct mb86H_pcie_window *, enum mb86H_pcie_path,
                       uint32_t address, uint32_t *value,
                       struct mb86H_pcie_access_result *);
int mb86H_pcie_write(struct mb86H_pcie_window *, enum mb86H_pcie_path,
                        uint32_t address, uint32_t value,
                        struct mb86H_pcie_access_result *);
#endif
