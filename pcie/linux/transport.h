/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_LINUX_TRANSPORT_H
#define MB86H_PCIE_LINUX_TRANSPORT_H
#include <linux/mutex.h>
#include "mb86H/pcie/window.h"
#include "mb86H/session.h"
#include "mb86H/transport.h"
#include "device.h"
struct pcie_board;
#define MB86H_PCIE_STREAM_STATUS_PERIOD_MS 100U
struct pcie_receive_worker;
struct pcie_sniff_role2;
struct pcie_boot_upload;
struct mb86H_pcie_capture;
struct mb86H_pcie_dvb;
struct mb86H_pcie_child_dvb;
struct pcie_chip {
    struct device *device;
    struct pcie_board *board;
    struct pcie_chip *sibling;
    unsigned int index;
    const struct mb86H_pcie_device *profile;
    enum mb86H_pcie_path path;
    struct mb86H_session session;
    struct pcie_receive_worker *receiver;
    struct mutex receiver_lock;
    struct pcie_sniff_role2 *sniff_role2;
    u8 *probe_buffer;
    struct pcie_boot_upload *boot_upload;
    struct mb86H_pcie_capture *capture;
    struct mb86H_pcie_dvb *dvb;
    struct mb86H_pcie_child_dvb *child_dvb;
    struct mutex *control_lock;
    bool command_failed;
    int command_error;
    u8 resident_build[8];
    bool resident_build_valid;
};
/* Internal kmod entrypoints. Caller owns the bound board lifetime; no raw
 * access is exported through userspace or to unrelated kernel modules. */
int mb86H_pcie_chip_read(struct pcie_chip *, uint32_t, uint32_t *,
                           struct mb86H_pcie_access_result *);
int mb86H_pcie_chip_write(struct pcie_chip *, uint32_t, uint32_t,
                            struct mb86H_pcie_access_result *);
int mb86H_pcie_boot_ping(struct pcie_chip *);
int mb86H_pcie_boot_device(struct pcie_chip *);
/* Read-only resume admission for the stopped bootstrap and the exact
 * resident build embedded in this module.  This never uploads an image. */
int mb86H_pcie_resident_verify_readonly(struct pcie_chip *);
bool mb86H_pcie_boot_diagnostics_requested(void);
bool mb86H_pcie_primary_dma_requested(void);
int mb86H_pcie_stock_idle_inspect(struct pcie_chip *);
int mb86H_pcie_boot_dma_upload(struct pcie_chip *,const u8 *,size_t,const u8 *header);
int mb86H_pcie_secondary_prepare(struct pcie_chip *, struct pcie_chip *);
int mb86H_pcie_prepare_selected(struct pcie_chip *);
int mb86H_pcie_boot_inspect(struct pcie_chip *);
int mb86H_pcie_native_exchange(struct pcie_chip *,u32,u32,u32,const u8 *,u8 *);
int mb86H_pcie_packet_exchange(struct pcie_chip *,const u8 *,u8 *);
int mb86H_pcie_debug(struct pcie_chip *,const char *);
int mb86H_pcie_debug_batch(struct pcie_chip *,const char *);
int mb86H_pcie_debug_read_batch(struct pcie_chip *,const char *);
/* Read a stopped resident INPUT_PROBE sample; never arms capture or DMA. */
int mb86H_pcie_input_dump(struct pcie_chip *);
int mb86H_pcie_hot_update(struct pcie_chip *,const char *,u32 *);
int mb86H_pcie_prepare_update(struct pcie_chip *);
int mb86H_pcie_hot_update_image(struct pcie_chip *,const u8 *,size_t,u32 *);
int mb86H_pcie_raw_read(struct pcie_chip *,u32,u32 *);
int mb86H_pcie_raw_write(struct pcie_chip *,u32,u32);
/* Bounded attach-only DMA diagnostic.  It never changes the public stream
 * transport contract and retains ownership if hardware stop is ambiguous. */
int mb86H_pcie_receive_probe_start(struct pcie_chip *,u8 *,size_t,
                                      mb86H_receive_callback,void *,void **);
int mb86H_pcie_receive_probe_stop(struct pcie_chip *,void *,size_t);
/* Explicit small persistent-capture evidence, through the same RX owner. */
#define MB86H_PCIE_RECEIVE_SNAPSHOT_MAX_BYTES 3760u
int mb86H_pcie_receive_snapshot_start(struct pcie_chip *,u8 *,size_t,
                                      mb86H_receive_callback,void *,void **);
int mb86H_pcie_receive_sniff_stop(struct pcie_chip *,void *,size_t,
                                     unsigned,unsigned,size_t *);
u64 mb86H_pcie_receive_armed(struct pcie_chip *,void *);
int mb86H_pcie_sniff(struct pcie_chip *,unsigned,size_t,unsigned,
                        const char *,unsigned,bool *);
int mb86H_pcie_sniff_primary(struct pcie_chip *,size_t,const char *,const char *,bool *,bool *);
int mb86H_pcie_sniff_retained_stop(struct pcie_chip *);
int mb86H_pcie_role2_probe(struct pcie_chip *,size_t,const char *,const char *,bool *,bool *);
extern const struct mb86H_transport_ops mb86H_pcie_transport_ops;
#endif
