/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_DVB_H
#define MB86H_PCIE_DVB_H
struct pcie_chip;
/* Caller holds the board control lock. Page0 is owner DEVICE_QUERY STATE;
 * pages6/11 are the fixed read-only input observations. */
int mb86H_pcie_dvb_observe_stream(struct pcie_chip *,unsigned,unsigned,unsigned char response[64]);
int mb86H_pcie_child_observe_stream(struct pcie_chip *,unsigned,unsigned,unsigned char response[64]);
int mb86H_pcie_dvb_update_freeze(struct pcie_chip *);
int mb86H_pcie_dvb_update_drain(struct pcie_chip *);
int mb86H_pcie_dvb_update_reinitialize(struct pcie_chip *);
void mb86H_pcie_dvb_update_finish(struct pcie_chip *);
int mb86H_pcie_child_update_freeze(struct pcie_chip *);
int mb86H_pcie_child_update_drain(struct pcie_chip *);
int mb86H_pcie_child_update_reinitialize(struct pcie_chip *);
void mb86H_pcie_child_update_finish(struct pcie_chip *);
int mb86H_pcie_dvb_attach(struct pcie_chip *);
int mb86H_pcie_dvb_suspend(struct pcie_chip *);
int mb86H_pcie_dvb_resume(struct pcie_chip *);
/* Detach always stops readers/callbacks. Nonzero retains the context and
 * shared board resources because firmware or DMA quiescence is unconfirmed. */
int mb86H_pcie_dvb_detach(struct pcie_chip *);
int mb86H_pcie_child_dvb_attach(struct pcie_chip *parent,struct pcie_chip *child);
int mb86H_pcie_child_dvb_detach(struct pcie_chip *child);
#endif
