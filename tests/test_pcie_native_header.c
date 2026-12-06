/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "../pcie/linux/native_header.h"

int main(void)
{
    static const uint8_t canonical[32]={
        0x4d,0x42,0x38,0x41,0x43,0x30,0x31,0x38,
        0,0,0,0,0,0,0,0xa0,0,0x3a,0x98,0x70,
        0,0,0,2,0,0,0,0,0x6f,0x52,0xfd,0x75
    };
    uint8_t header[32];
    for(unsigned role=0;role<3;++role) {
        uint32_t sum=0;
        mb86H_pcie_native_header(header,canonical,role);
        assert(mb86H_debug_u32be_get(header+8)==role<<24);
        for(unsigned i=0;i<32;i+=4)sum+=mb86H_debug_u32be_get(header+i);
        assert(sum==0);
        for(unsigned i=0;i<32;++i)
            if(i!=8 && i!=28)assert(header[i]==canonical[i]);
        assert(header[28]==(uint8_t)(canonical[28]-role));
    }
    return 0;
}
