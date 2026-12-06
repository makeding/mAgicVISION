/* SPDX-License-Identifier: MIT */
#include "pci.h"
#include "../../pcie/linux/device.h"
extern const unsigned char pcie_native_data[],pcie_native_end[];
static const struct mb86H_pcie_device gv_mvp_xsw_pcie = {
    .name=GV_MVP_XSW_NAME, .chips=GV_MVP_XSW_CHIPS,
    .revision=GV_MVP_XSW_REVISION,.primary_dma=1,.child_dvb=1,
    .image=pcie_native_data,.image_end=pcie_native_end,.role={2,1},
};
