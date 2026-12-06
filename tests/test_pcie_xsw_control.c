/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include "mb86H/pcie/xsw_control.h"

static void response(uint8_t out[64],unsigned operation,unsigned address,
                     unsigned argument,int result)
{
    memset(out,0,64);
    mb86H_debug_u32be_put(out,MB86H_DEBUG_MAGIC);
    mb86H_debug_u32be_put(out+8,operation);
    mb86H_debug_u32be_put(out+12,address);
    mb86H_debug_u32be_put(out+16,argument);
    mb86H_debug_u32be_put(out+20,(uint32_t)result);
}
int main(void)
{
    uint8_t data[40],reply[64];
    struct mb86H_dvb_request request={
        .system=MB86H_DVB_GR,.frequency=539143000,.stream_id=(uint32_t)-1,.layers=3,
    };
    struct mb86H_xsw_parent_status parent;
    struct mb86H_xsw_child_status child;
    assert(!mb86H_xsw_parent_request(data,MB86H_PCIE_SECONDARY_RF_TUNE,&request,0));
    assert(!data[0] && !data[1] && data[2]==0xc0 &&
           mb86H_debug_u32be_get(data+8)==539143);
    request.system=MB86H_DVB_BSCS;request.frequency=1318000;request.stream_id=0x40f1;
    request.layers=7; /* DVBv5 leaves terrestrial layer defaults on ISDB-S. */
    assert(!mb86H_xsw_parent_request(data,MB86H_PCIE_SECONDARY_RF_TUNE,&request,0));
    assert(data[0]==MB86H_DVB_BSCS && data[1]==1 && !data[2] && !data[3] &&
           data[4]==0x40 && data[5]==0xf1 &&
           mb86H_debug_u32be_get(data+8)==11996000);
    assert(!mb86H_xsw_parent_request(data,MB86H_PCIE_SECONDARY_RF_STATUS,NULL,1));
    assert(data[0]==1 && !data[1] && !data[2]);
    assert(mb86H_xsw_parent_request(data,MB86H_PCIE_SECONDARY_RF_STATUS,NULL,2)==-EINVAL);
    response(reply,MB86H_DEBUG_OK,0,0,MB86H_FE_WAIT);
    mb86H_debug_u32be_put(reply+16,MB86H_PCIE_SECONDARY_RF_TUNE);
    reply[24]=1;reply[25]=MB86H_DVB_GR;reply[26]=0;reply[27]=3;
    mb86H_debug_u32be_put(reply+28,7);mb86H_debug_u32be_put(reply+36,539143);
    reply[44]=1;reply[45]=0x80;reply[46]=0xb0;reply[47]=0x96;
    reply[48]=7;reply[49]=1;reply[50]=3;reply[51]=1;reply[52]=0x3c;
    assert(!mb86H_xsw_parent_reply(reply,MB86H_PCIE_SECONDARY_RF_TUNE,&parent));
    assert(parent.phase==1 && parent.generation==7 &&
           parent.frequency_khz==539143 && parent.fw_result==MB86H_FE_WAIT &&
           parent.tmcc[0]==0x3c && parent.tmcc_valid && parent.present_layers==3);
    reply[27]=4;
    assert(mb86H_xsw_parent_reply(reply,MB86H_PCIE_SECONDARY_RF_TUNE,&parent)==-EPROTO);
    assert(!mb86H_xsw_child_request(data,MB86H_PCIE_CHILD_STREAM_START));
    for(unsigned i=0;i<40;++i)assert(!data[i]);
    response(reply,MB86H_DEBUG_OK,MB86H_PCIE_COMMAND_CHILD_STREAM,
             MB86H_PCIE_CHILD_STREAM_START,MB86H_FE_WAIT);
    reply[24]=3;
    mb86H_debug_u32be_put(reply+28,9);
    assert(!mb86H_xsw_child_reply(reply,MB86H_PCIE_CHILD_STREAM_START,&child));
    assert(child.phase==3 && child.generation==9 && !child.engine_started &&
           child.fw_result==MB86H_FE_WAIT);
    reply[44]=3;reply[45]=7;reply[46]=0;reply[47]=1;
    mb86H_debug_u32be_put(reply+48,31560);
    assert(!mb86H_xsw_child_reply(reply,MB86H_PCIE_CHILD_STREAM_START,&child));
    assert(child.raw_phase==3 && child.aux_phase==7 && child.image_complete &&
           child.image_offset==31560);
    reply[46]=9;
    assert(mb86H_xsw_child_reply(reply,MB86H_PCIE_CHILD_STREAM_START,&child)==-EPROTO);
    return 0;
}
