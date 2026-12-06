// SPDX-License-Identifier: GPL-2.0
#include <linux/delay.h>
#include <linux/atomic.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include "transport.h"
#include "mb86H/pcie/receive.h"

/* Explicit, bounded RX-probe experiment from pxmbh5x.sys 2317E.
 * The XSW default remains unchanged; the bit's hardware meaning is unknown. */
static bool attach_receive_descriptor_bit5;
module_param(attach_receive_descriptor_bit5,bool,0400);
MODULE_PARM_DESC(attach_receive_descriptor_bit5,
    "RX probe only: set descriptor word0 bit5 from the Pixela driver; experimental");
static bool attach_receive_pixela_control;
module_param(attach_receive_pixela_control,bool,0400);
MODULE_PARM_DESC(attach_receive_pixela_control,
    "RX probe only: use the Pixela three-write control start; experimental");

/* Caller serializes start/stop/exchange. One worker owns each chip's DMA
 * transaction. No DVB registration, RF programming or command replay. */
struct pcie_receive_worker {
    struct pcie_chip *chip;
    struct mb86H_pcie_receive receive;
    struct delayed_work work;
    void *cpu;
    dma_addr_t dma;
    u8 *output;
    size_t bytes;
    mb86H_receive_callback callback;
    void *opaque;
    unsigned long deadline;
    atomic64_t armed_transfers;
    bool stopping, probe, stop_snapshot;
};
static int read32(void *opaque,u32 offset,u32 *value)
{
    struct pcie_receive_worker *r=opaque;
    return mb86H_pcie_raw_read(r->chip,offset,value);
}
static int write32(void *opaque,u32 offset,u32 value)
{
    struct pcie_receive_worker *r=opaque;
    u32 descriptor=r->chip->index ? 0x1e0a3c : 0x1e0a28;
    if(r->probe && attach_receive_descriptor_bit5 &&
       offset==descriptor && value==0x40000000) {
        value|=0x20;
        dev_info(r->chip->device,
            "receive-probe chip=%u descriptor-word0 offset=%#x original=0x40000000 value=%#x pixela-bit5=1\n",
            r->chip->index,offset,value);
    }
    if(r->probe && !r->stopping &&
       r->receive.control_mode==MB86H_PCIE_RX_CONTROL_PIXELA &&
       offset==(r->chip->index ? 0x1e0820u : 0x1e0800u))
        dev_info(r->chip->device,
            "receive-probe chip=%u pixela-control-write offset=%#x value=%#x\n",
            r->chip->index,offset,value);
    return mb86H_pcie_raw_write(r->chip,offset,value);
}
static void delay_us(void *opaque,unsigned usec)
{(void)opaque;udelay(usec);}
static const struct mb86H_pcie_receive_io receive_io={read32,write32,delay_us};

static int submit(struct pcie_receive_worker *r)
{
    struct mb86H_pcie_receive_result result;
    int rc;
    if(r->stop_snapshot)memset(r->cpu,0xa5,r->bytes);
    dma_wmb();
    rc=mb86H_pcie_receive_submit(&r->receive,r->dma,r->bytes,&result);
    if(!rc)
        atomic64_inc(&r->armed_transfers);
    if(r->probe && attach_receive_pixela_control)
        dev_info(r->chip->device,
            "receive-probe chip=%u control-mode=pixela requested_control=%#x rc=%d\n",
            r->chip->index,result.control,rc);
    r->deadline=jiffies+msecs_to_jiffies(2000);
    return rc;
}
static void receive_work(struct work_struct *work)
{
    struct pcie_receive_worker *r=container_of(to_delayed_work(work),
                                              struct pcie_receive_worker,work);
    struct mb86H_pcie_receive_result result;
    int rc;
    if(READ_ONCE(r->stopping))return;
    rc=mb86H_pcie_receive_poll(&r->receive,&result);
    if(!rc && time_after_eq(jiffies,r->deadline))rc=-ETIMEDOUT;
    if(rc<0) {
        dev_err(r->chip->device,"PCIe RX chip=%u rc=%d status=%#x control=%#x active=%u\n",
                r->chip->index,rc,result.status,result.control,r->receive.active);
        r->callback(r->opaque,rc,NULL,0);
        return;
    }
    if(rc==1) {
        bool prearm=!r->probe && !r->stop_snapshot && !READ_ONCE(r->stopping);
        int next=0;
        dma_rmb();
        memcpy(r->output,r->cpu,r->bytes);
        /* output is independent of coherent DMA storage. Arm before the
         * callback publishes completion to the credit worker. */
        if(prearm)next=submit(r);
        rc=r->callback(r->opaque,0,r->output,r->bytes);
        if(next) {
            dev_err(r->chip->device,"PCIe RX rearm chip=%u rc=%d; no retry\n",
                    r->chip->index,next);
            r->callback(r->opaque,next,NULL,0);return;
        }
        if(rc || READ_ONCE(r->stopping))return;
        if(!prearm) {
            rc=submit(r);
            if(rc) {r->callback(r->opaque,rc,NULL,0);return;}
        }
    }
    if(!READ_ONCE(r->stopping))usleep_range(100,200);
    if(!READ_ONCE(r->stopping))schedule_delayed_work(&r->work,0);
}
static void release(struct pcie_receive_worker *r)
{
    dma_free_coherent(r->chip->device,r->bytes,r->cpu,r->dma);
    mutex_lock(&r->chip->receiver_lock);
    r->chip->receiver=NULL;
    mutex_unlock(&r->chip->receiver_lock);
    kfree(r);
    module_put(THIS_MODULE);
}
static int receive_start_common(void *opaque,u8 *buffer,size_t bytes,
                                mb86H_receive_callback callback,void *context,
                                void **handle,bool probe,bool stop_snapshot)
{
    struct pcie_chip *chip=opaque;
    struct pcie_receive_worker *r;
    int rc;
    if(handle)*handle=NULL;
    if(!chip || !buffer || !callback || !handle || !bytes ||
       bytes>(probe ? 0x10000u : MB86H_PCIE_RECEIVE_MAX_BYTES) ||
       (bytes&3) || (stop_snapshot && bytes>MB86H_PCIE_RECEIVE_SNAPSHOT_MAX_BYTES))
        return -EINVAL;
    mutex_lock(&chip->receiver_lock);
    if(chip->receiver) {
        mutex_unlock(&chip->receiver_lock);
        return -EBUSY;
    }
    mutex_unlock(&chip->receiver_lock);
    rc=dma_set_mask_and_coherent(chip->device,DMA_BIT_MASK(32));
    if(rc)return rc;
    r=kzalloc(sizeof(*r),GFP_KERNEL);
    if(!r)return -ENOMEM;
    r->cpu=dma_alloc_coherent(chip->device,bytes,&r->dma,GFP_KERNEL);
    if(!r->cpu){kfree(r);return -ENOMEM;}
    if(!try_module_get(THIS_MODULE)) {
        dma_free_coherent(chip->device,bytes,r->cpu,r->dma);kfree(r);return -ENODEV;
    }
    r->chip=chip;r->bytes=bytes;r->output=buffer;r->callback=callback;r->opaque=context;
    r->probe=probe;r->stop_snapshot=stop_snapshot;
    if (probe)
        memset(r->cpu,0xa5,bytes);
    r->receive=(struct mb86H_pcie_receive){
        .io=&receive_io,.opaque=r,.chip=chip->index,
        .control_mode=probe && attach_receive_pixela_control ?
            MB86H_PCIE_RX_CONTROL_PIXELA : MB86H_PCIE_RX_CONTROL_XSW};
    INIT_DELAYED_WORK(&r->work,receive_work);
    mutex_lock(&chip->receiver_lock);
    if(chip->receiver) {
        mutex_unlock(&chip->receiver_lock);
        dma_free_coherent(chip->device,bytes,r->cpu,r->dma);
        kfree(r);
        module_put(THIS_MODULE);
        return -EBUSY;
    }
    chip->receiver=r;
    mutex_unlock(&chip->receiver_lock);
    pci_set_master(to_pci_dev(chip->device));
    rc=submit(r);
    if(rc && !r->receive.active){release(r);return rc;}
    /* Even a failed posted arm retains a handle for explicit stop/drain. */
    *handle=r;
    if(!rc)schedule_delayed_work(&r->work,0);
    return rc;
}
static void receive_probe_snapshot(struct pcie_receive_worker *r,const char *state,
                                   bool sniff,unsigned channel,unsigned role,
                                   size_t *changed_out)
{
    size_t offset,canary=0;

    dma_rmb();
    for(offset=0;offset<r->bytes;++offset)
        if(((u8 *)r->cpu)[offset]==0xa5)
            ++canary;
    if(changed_out)*changed_out=r->bytes-canary;
    if(sniff)
        dev_info(r->chip->device,
                 "receive-sniff channel=%u chip=%u role=%u state=%s bytes=%zu changed_bytes=%zu canary_a5_bytes=%zu\n",
                 channel,r->chip->index,role,state,r->bytes,r->bytes-canary,canary);
    else
        dev_info(r->chip->device,
                 "receive-probe chip=%u state=%s coherent_bytes=%zu canary_a5_bytes=%zu\n",
                 r->chip->index,state,r->bytes,canary);
    for(offset=0;offset<r->bytes;offset+=32) {
        size_t length=r->bytes-offset;
        if(length>32)length=32;
        if(sniff)
            dev_info(r->chip->device,
                     "receive-sniff channel=%u chip=%u role=%u state=%s offset=%zu bytes=%zu data=%*phN\n",
                     channel,r->chip->index,role,state,offset,length,(int)length,
                     (u8 *)r->cpu+offset);
        else
            dev_info(r->chip->device,
                     "receive-probe chip=%u state=%s offset=%zu bytes=%zu data=%*phN\n",
                     r->chip->index,state,offset,length,(int)length,
                     (u8 *)r->cpu+offset);
    }
}
static void receive_capture_snapshot(struct pcie_receive_worker *r,bool completed,
                                     u32 stop_acknowledged)
{
    size_t offset,canary=0;

    dma_rmb();
    for(offset=0;offset<r->bytes;++offset)
        if(((u8 *)r->cpu)[offset]==0xa5)++canary;
    dev_info(r->chip->device,
        "receive-capture-snapshot chip=%u stop_confirmed=1 completed_before_stop=%u stop_acknowledged=%#x armed=%llu bytes=%zu changed_bytes=%zu canary_a5_bytes=%zu\n",
        r->chip->index,completed,stop_acknowledged,
        (unsigned long long)atomic64_read(&r->armed_transfers),
        r->bytes,r->bytes-canary,canary);
    for(offset=0;offset<r->bytes;offset+=32) {
        size_t length=r->bytes-offset;
        if(length>32)length=32;
        dev_info(r->chip->device,
            "receive-capture-snapshot chip=%u offset=%zu bytes=%zu data=%*phN\n",
            r->chip->index,offset,length,(int)length,(u8 *)r->cpu+offset);
    }
}
static int receive_stop_common(void *opaque,void *handle,size_t probe_bytes,
                               bool sniff,unsigned channel,unsigned role,
                               size_t *changed)
{
    struct pcie_chip *chip=opaque;
    struct pcie_receive_worker *r=handle;
    struct mb86H_pcie_receive_result result;
    int rc;
    bool completed;
    if(!chip || !r || chip->receiver!=r)return -EINVAL;
    if(probe_bytes && (!r->probe || probe_bytes!=r->bytes))return -EINVAL;
    WRITE_ONCE(r->stopping,true);
    cancel_delayed_work_sync(&r->work);
    completed=!r->receive.active;
    rc=mb86H_pcie_receive_stop(&r->receive,&result);
    if(rc) {
        dev_err(chip->device,"PCIe RX stop chip=%u rc=%d phase=%#x control=%#x; DMA retained\n",
                chip->index,rc,result.phase,result.control);
        if(sniff)
            receive_probe_snapshot(r,"stop-failed-retained",true,channel,role,changed);
        return rc;
    }
    if(probe_bytes)
        receive_probe_snapshot(r,completed?"completed":"stopped-partial",
                               sniff,channel,role,changed);
    if(r->stop_snapshot)receive_capture_snapshot(r,completed,result.acknowledged);
    release(r);
    return 0;
}
static int receive_start(void *opaque,u8 *buffer,size_t bytes,
                         mb86H_receive_callback callback,void *context,void **handle)
{return receive_start_common(opaque,buffer,bytes,callback,context,handle,false,false);}
static int receive_stop(void *opaque,void *handle)
{return receive_stop_common(opaque,handle,0,false,0,0,NULL);}
u64 mb86H_pcie_receive_armed(struct pcie_chip *chip,void *handle)
{
    struct pcie_receive_worker *r=handle;
    u64 armed=0;

    if(!chip || !r)
        return 0;
    mutex_lock(&chip->receiver_lock);
    if(chip->receiver==r)
        armed=atomic64_read(&r->armed_transfers);
    mutex_unlock(&chip->receiver_lock);
    return armed;
}
int mb86H_pcie_receive_probe_start(struct pcie_chip *chip,u8 *buffer,size_t bytes,
                                      mb86H_receive_callback callback,void *context,void **handle)
{return receive_start_common(chip,buffer,bytes,callback,context,handle,true,false);}
int mb86H_pcie_receive_snapshot_start(struct pcie_chip *chip,u8 *buffer,size_t bytes,
                                      mb86H_receive_callback callback,void *context,void **handle)
{return receive_start_common(chip,buffer,bytes,callback,context,handle,false,true);}
int mb86H_pcie_receive_probe_stop(struct pcie_chip *chip,void *handle,size_t bytes)
{return receive_stop_common(chip,handle,bytes,false,0,0,NULL);}
int mb86H_pcie_receive_sniff_stop(struct pcie_chip *chip,void *handle,size_t bytes,
                                     unsigned channel,unsigned role,size_t *changed)
{return receive_stop_common(chip,handle,bytes,true,channel,role,changed);}
static int exchange(void *opaque,const u8 request[MB86H_DEBUG_PACKET_SIZE],
                     u8 response[MB86H_DEBUG_PACKET_SIZE])
{return mb86H_pcie_packet_exchange(opaque,request,response);}
const struct mb86H_transport_ops mb86H_pcie_transport_ops={
    .exchange=exchange,.receive_start=receive_start,.receive_stop=receive_stop,
};
