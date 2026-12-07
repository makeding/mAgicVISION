/* SPDX-License-Identifier: MIT */
#include "pci.h"
#include "../../pcie/linux/device.h"
extern const unsigned char pcie_native_data[],pcie_native_end[];
static const struct mb86H_pcie_device gv_mvp_xs_pcie = {
    .name=GV_MVP_XS_NAME, .chips=GV_MVP_XS_CHIPS,
    .revision=0,.image=pcie_native_data,.image_end=pcie_native_end,.role={0},
};
static const struct mb86H_pcie_device gv_mvp_xs_original_pcie = {
    .name=GV_MVP_XS_NAME_MVP, .chips=GV_MVP_XS_CHIPS,
    .revision=0,.image=pcie_native_data,.image_end=pcie_native_end,.role={0},
};
