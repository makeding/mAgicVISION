/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_LINUX_DEVICE_H
#define MB86H_PCIE_LINUX_DEVICE_H
#define MB86H_PCIE_MAX_CHIPS 2
struct mb86H_pcie_device {
    const char *name;
    unsigned int chips;
    unsigned int revision;
    unsigned int primary_dma;
    unsigned int child_dvb;
    const unsigned char *image;
    const unsigned char *image_end;
    unsigned int role[MB86H_PCIE_MAX_CHIPS];
};
#endif
