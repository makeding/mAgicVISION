/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_LINUX_DIAGNOSTICS_H
#define MB86H_PCIE_LINUX_DIAGNOSTICS_H

#include <linux/io.h>
#include <linux/pci.h>
#include "transport.h"

/* Transport owns this storage and its lifetime.  Diagnostics borrows the
 * already-mapped board and chip owners; it never creates a parallel owner. */
struct mb86H_pcie_diagnostics {
    struct pci_dev *pdev;
    void __iomem *bar0;
    struct pcie_chip *chip;
    unsigned int chip_count;
    bool *removing;
};

int mb86H_pcie_diagnostics_validate(void);
bool mb86H_pcie_diagnostics_requested(void);
bool mb86H_pcie_diagnostics_needs_master(void);
int mb86H_pcie_diagnostics_run(struct mb86H_pcie_diagnostics *,bool *retained);
int mb86H_pcie_diagnostics_bind(struct mb86H_pcie_diagnostics *);
void mb86H_pcie_diagnostics_unbind(struct mb86H_pcie_diagnostics *);

#endif
