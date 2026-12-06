/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_SNIFF_MAP_H
#define MB86H_PCIE_SNIFF_MAP_H

#ifdef __KERNEL__
#include <linux/types.h>
typedef u32 mb86H_sniff_u32;
#else
#include <stdint.h>
typedef uint32_t mb86H_sniff_u32;
#endif

struct mb86H_sniff_role2_map {
    mb86H_sniff_u32 descriptor;
    mb86H_sniff_u32 control;
    mb86H_sniff_u32 request;
    mb86H_sniff_u32 completion;
    mb86H_sniff_u32 descriptor_word1;
    mb86H_sniff_u32 selector;
};

static const struct mb86H_sniff_role2_map mb86H_sniff_role2_maps[2]={
    {0x1e0a8c,0x1e08a0,0x1e0224,0x800,0x1400,35},
    {0x1e0a78,0x1e0880,0x1e0284,0x200,0x1000,30},
};

#endif
