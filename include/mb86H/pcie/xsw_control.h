/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_XSW_CONTROL_H
#define MB86H_PCIE_XSW_CONTROL_H

#include "mb86H/frontend.h"
#include "mb86H/protocol.h"

struct mb86H_xsw_parent_status {
    uint32_t generation,frequency_khz;
    uint16_t selected_tsid,output_tsid;
    int error,fw_result;
    uint8_t phase,system,target_flags,locked,reg80,regb0,reg96,valid_mask,layers;
    uint8_t tmcc[8],tmcc_valid,present_layers,acquisition_class;
    uint8_t port_phase,port_owned;
};
struct mb86H_xsw_child_status {
    uint32_t generation,window_sequence,records;
    uint32_t image_offset,open_failure_address,open_failure_expected,
             open_failure_observed;
    int error,fw_result;
    uint8_t phase,engine_started,cold_required,raw_phase,aux_phase,
            open_failure_stage,image_complete;
};

/* RF_TUNE accepts the normal DVB semantic request: GR frequency is Hz and
 * BS/CS frequency is LNB IF kHz. The wire carries public BS/CS RF kHz, so
 * this single owning conversion adds the 10,678,000 kHz local oscillator. */
int mb86H_xsw_parent_request(uint8_t data[40],unsigned action,
                              const struct mb86H_dvb_request *request,
                              unsigned status_page);
int mb86H_xsw_parent_reply(const uint8_t response[64],unsigned action,
                            struct mb86H_xsw_parent_status *);
int mb86H_xsw_child_request(uint8_t data[40],unsigned action);
int mb86H_xsw_child_reply(const uint8_t response[64],unsigned action,
                           struct mb86H_xsw_child_status *);

#endif
