/* SPDX-License-Identifier: MIT */
#include "mb86H/pcie/xsw_control.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

static void clear(uint8_t *data)
{for(unsigned i=0;i<40;++i)data[i]=0;}
static int zero_tail(const uint8_t *data,unsigned start)
{
    for(unsigned i=start;i<40;++i)if(data[i])return 0;
    return 1;
}
static int reply_result(const uint8_t *response,int *result)
{
    uint32_t operation=mb86H_debug_u32be_get(response+8);
    int code=(int)mb86H_debug_u32be_get(response+20);
    if((code<0 && operation!=MB86H_DEBUG_FATAL) ||
       (code>=0 && operation!=MB86H_DEBUG_OK))return -EPROTO;
    *result=code;
    return 0;
}

int mb86H_xsw_parent_request(uint8_t data[40],unsigned action,
                              const struct mb86H_dvb_request *request,
                              unsigned status_page)
{
    uint32_t frequency_khz;
    if(!data || action<MB86H_PCIE_SECONDARY_RF_TUNE ||
       action>MB86H_PCIE_SECONDARY_PARENT_PORT_STATUS ||
       (action==MB86H_PCIE_SECONDARY_RF_TUNE && !request) ||
       (action!=MB86H_PCIE_SECONDARY_RF_TUNE && request) ||
       (action!=MB86H_PCIE_SECONDARY_RF_STATUS && status_page))
        return -EINVAL;
    clear(data);
    if(action==MB86H_PCIE_SECONDARY_RF_TUNE) {
        if(request->system!=MB86H_DVB_GR && request->system!=MB86H_DVB_BSCS)
            return -EINVAL;
        /* The semantic request carries GR in Hz and BS/CS LNB IF in kHz. */
        frequency_khz=request->system==MB86H_DVB_GR?
            (request->frequency+500u)/1000u:request->frequency+10678000u;
        if(!frequency_khz)return -EINVAL;
        data[0]=(uint8_t)request->system;
        data[1]=request->stream_id!=(uint32_t)-1u;
        data[2]=request->system==MB86H_DVB_GR?
            (uint8_t)(((request->layers&1u)<<7)|((request->layers&2u)<<5)|
                      ((request->layers&4u)<<3)):0;
        if(data[1]) {
            if(request->stream_id>0xffffu)return -EINVAL;
            data[4]=(uint8_t)(request->stream_id>>8);
            data[5]=(uint8_t)request->stream_id;
        }
        mb86H_debug_u32be_put(data+8,frequency_khz);
    } else if(action==MB86H_PCIE_SECONDARY_RF_STATUS) {
        if(status_page>1)return -EINVAL;
        data[0]=(uint8_t)status_page;
    }
    return 0;
}
int mb86H_xsw_parent_reply(const uint8_t response[64],unsigned action,
                            struct mb86H_xsw_parent_status *out)
{
    const uint8_t *data;
    int rc;
    if(!response || !out || action<MB86H_PCIE_SECONDARY_RF_TUNE ||
       action>MB86H_PCIE_SECONDARY_PARENT_PORT_STATUS)return -EINVAL;
    data=response+24;
    if(mb86H_debug_u32be_get(response+12) ||
       mb86H_debug_u32be_get(response+16)!=action)
        return -EPROTO;
    *out=(struct mb86H_xsw_parent_status){0};
    rc=reply_result(response,&out->fw_result);
    if(rc)return rc;
    if(action==MB86H_PCIE_SECONDARY_PARENT_PORT_PREPARE ||
       action==MB86H_PCIE_SECONDARY_PARENT_PORT_STATUS) {
        if(data[0]>3 || data[1]>1 || !zero_tail(data,2))return -EPROTO;
        out->port_phase=data[0];out->port_owned=data[1];
    } else {
        if(data[0]>5 || data[1]>MB86H_DVB_BSCS || data[2]>1 ||
           data[3]>3)return -EPROTO;
        out->phase=data[0];out->system=data[1];out->target_flags=data[2];
        out->locked=data[3]&1u;
        out->generation=mb86H_debug_u32be_get(data+4);
        out->error=(int)mb86H_debug_u32be_get(data+8);
        out->frequency_khz=mb86H_debug_u32be_get(data+12);
        out->selected_tsid=((uint16_t)data[16]<<8)|data[17];
        out->output_tsid=((uint16_t)data[18]<<8)|data[19];
        if(out->system==MB86H_DVB_GR) {
            out->reg80=data[21];out->regb0=data[22];out->reg96=data[23];
            out->valid_mask=data[24];out->tmcc_valid=data[25];
            out->present_layers=data[26];out->acquisition_class=data[27];
            for(unsigned i=0;i<8;++i)out->tmcc[i]=data[28+i];
        } else {
            out->reg80=data[22];out->regb0=data[23];out->reg96=data[21];
            out->valid_mask=data[24];out->tmcc_valid=data[25];
            out->present_layers=data[26];
        }
    }
    return 0;
}
int mb86H_xsw_child_request(uint8_t data[40],unsigned action)
{
    if(!data || action>MB86H_PCIE_CHILD_STREAM_STOP)return -EINVAL;
    clear(data);
    return 0;
}
int mb86H_xsw_child_reply(const uint8_t response[64],unsigned action,
                           struct mb86H_xsw_child_status *out)
{
    const uint8_t *data;
    int rc;
    if(!response || !out || action>MB86H_PCIE_CHILD_STREAM_STOP)return -EINVAL;
    data=response+24;
    if(mb86H_debug_u32be_get(response+12)!=MB86H_PCIE_COMMAND_CHILD_STREAM ||
       mb86H_debug_u32be_get(response+16)!=action ||
       data[0]>6 || data[1]>1 || data[2]>1 || data[3] ||
       data[20]>11 || data[21]>9 ||
       data[22]>8 || data[23]>1)return -EPROTO;
    *out=(struct mb86H_xsw_child_status){0};
    rc=reply_result(response,&out->fw_result);
    if(rc)return rc;
    out->phase=data[0];out->engine_started=data[1];
    out->cold_required=data[2];
    out->generation=mb86H_debug_u32be_get(data+4);
    out->error=(int)mb86H_debug_u32be_get(data+8);
    out->window_sequence=mb86H_debug_u32be_get(data+12);
    out->records=mb86H_debug_u32be_get(data+16);
    out->raw_phase=data[20];out->aux_phase=data[21];
    out->open_failure_stage=data[22];out->image_complete=data[23];
    out->image_offset=mb86H_debug_u32be_get(data+24);
    out->open_failure_address=mb86H_debug_u32be_get(data+28);
    out->open_failure_expected=mb86H_debug_u32be_get(data+32);
    out->open_failure_observed=mb86H_debug_u32be_get(data+36);
    return 0;
}
