/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_NATIVE_HEADER_H
#define MB86H_PCIE_NATIVE_HEADER_H
#include "mb86H/protocol.h"

static inline void mb86H_pcie_native_header(uint8_t header[32],const uint8_t *image,
                                            uint32_t role)
{
    for(unsigned i=0;i<32;++i)header[i]=image[i];
    mb86H_debug_u32be_put(header+8,role<<24);
    mb86H_debug_u32be_put(header+28,mb86H_debug_u32be_get(image+28)-(role<<24));
}
#endif
