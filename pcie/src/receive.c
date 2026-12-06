/* SPDX-License-Identifier: MIT */
#include "mb86H/pcie/receive.h"
#include "mb86H/regs.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

#define STATUS  MB86H_REG_RX_STATUS
#define MASK    MB86H_REG_RX_MASK

static int valid(const struct mb86H_pcie_receive *r,
                 struct mb86H_pcie_receive_result *out)
{
    return r && out && r->io && r->io->read32 && r->io->write32 &&
           r->io->delay_us && r->chip < 2;
}
static uint32_t control(const struct mb86H_pcie_receive *r)
{ return r->chip ? 0x1e0820u : 0x1e0800u; }
static uint32_t descriptor(const struct mb86H_pcie_receive *r)
{ return r->chip ? 0x1e0a3cu : 0x1e0a28u; }
static uint32_t request(const struct mb86H_pcie_receive *r)
{ return r->chip ? 0x1e0264u : 0x1e0204u; }
static uint32_t completion(const struct mb86H_pcie_receive *r)
{ return r->chip ? 0x8u : 0x2u; }
static int rmw(struct mb86H_pcie_receive *r,uint32_t clear,uint32_t set,
               uint32_t *value)
{
    int rc=r->io->read32(r->opaque,control(r),value);
    if(rc)return rc;
    *value=(*value&~clear)|set;
    return r->io->write32(r->opaque,control(r),*value);
}

static int snapshot(struct mb86H_pcie_receive *r,
                    struct mb86H_pcie_receive_result *out)
{
    int rc;
    *out=(struct mb86H_pcie_receive_result){0};
    rc=r->io->read32(r->opaque,STATUS,&out->status); if(rc)return rc;
    rc=r->io->read32(r->opaque,MASK,&out->mask); if(rc)return rc;
    return r->io->read32(r->opaque,control(r),&out->control);
}

int mb86H_pcie_receive_submit(struct mb86H_pcie_receive *r,
                                 uint64_t dma,uint32_t bytes,
                                 struct mb86H_pcie_receive_result *out)
{
    uint32_t words[5],ctl,base; int rc;
    if(!valid(r,out) || r->control_mode>MB86H_PCIE_RX_CONTROL_PIXELA ||
       !bytes || bytes>MB86H_PCIE_RECEIVE_MAX_BYTES || (bytes&3u) ||
       (dma&3u) || dma>0xffffffffULL || dma+bytes>0x100000000ULL) return -EINVAL;
    rc=snapshot(r,out); if(rc)return rc;
    if(r->active || (out->status&completion(r)) || (out->control&0x8000u))
        return -EBUSY;
    /* Original ISR 1DBBA dispatches bit31 only after STATUS & MASK;
     * it is a separate board-event source, not a raw DMA-fatal flag.
     * Leave its acknowledgement to its owner. Fence an enabled pending
     * board event until that owner handles it. */
    if(out->status&out->mask&0x80000000u) return -EAGAIN;
    /* A posted descriptor write may take effect even when its MMIO callback
     * reports failure.  Retain ownership before issuing the first write. */
    r->active=1;
    words[0]=0x40000000u;
    words[1]=r->chip<<10;
    words[2]=(uint32_t)dma|2u;
    words[3]=bytes|3u;
    words[4]=0;
    base=descriptor(r);
    for(unsigned i=0;i<5;++i) {rc=r->io->write32(r->opaque,base+4u*i,words[i]);if(rc)return rc;}
    if(r->control_mode==MB86H_PCIE_RX_CONTROL_PIXELA) {
        /* pxmbh5x.sys 23586: same slot and owner, explicit three-write start. */
        ctl=(r->chip?15u:10u)<<2;
        rc=r->io->write32(r->opaque,control(r),ctl|0x40001000u);if(rc)return rc;
        rc=r->io->write32(r->opaque,control(r),ctl);if(rc)return rc;
        ctl|=0x8000u;
        rc=r->io->write32(r->opaque,control(r),ctl);if(rc)return rc;
        out->control=ctl;return 0;
    }
    ctl=out->control;
    rc=rmw(r,0x7fu<<2,(r->chip?15u:10u)<<2,&ctl);if(rc)return rc;
    rc=rmw(r,0,0x40000000u,&ctl);if(rc)return rc;
    rc=rmw(r,0x8000u,0,&ctl);if(rc)return rc;
    rc=rmw(r,0x4000u,0,&ctl);if(rc)return rc;
    rc=rmw(r,0x2000u,0,&ctl);if(rc)return rc;
    rc=rmw(r,0,0x1000u,&ctl);if(rc)return rc;
    rc=rmw(r,0x1000u,0,&ctl);if(rc)return rc;
    rc=rmw(r,0,0x8000u,&ctl);if(rc)return rc;
    out->control=ctl;return 0;
}

int mb86H_pcie_receive_poll(struct mb86H_pcie_receive *r,
                               struct mb86H_pcie_receive_result *out)
{
    uint32_t pending;int rc;
    if(!valid(r,out))return -EINVAL;
    rc=snapshot(r,out);if(rc)return rc;
    if(out->status&out->mask&0x80000000u)return -EAGAIN;
    /* Raw polling owns its acknowledgement and cannot depend on IRQ masking. */
    pending=out->status&completion(r);
    if(!pending)return 0;
    if(out->control&0x8000u)return 0;
    if(out->control&0x40000000u)return -EIO;
    rc=r->io->write32(r->opaque,STATUS,pending);if(rc)return rc;
    out->acknowledged=pending;r->active=0;return 1;
}

int mb86H_pcie_receive_stop(struct mb86H_pcie_receive *r,
                               struct mb86H_pcie_receive_result *out)
{
    uint32_t value;int rc;
    if(!valid(r,out))return -EINVAL;
    *out=(struct mb86H_pcie_receive_result){0};
    if(!r->active)return 0;
    rc=r->io->read32(r->opaque,request(r),&value);if(rc)return rc;
    rc=r->io->write32(r->opaque,request(r),(value&~0xf000u)|0x8000u);if(rc)return rc;
    unsigned phase_timeout=1;
    for(unsigned i=0;i<100;++i) {
        rc=r->io->read32(r->opaque,control(r)+0x18u,&out->phase);if(rc)return rc;
        if(!(out->phase&0xfu)||(out->phase&0xfu)==2) {phase_timeout=0;break;}
        r->io->delay_us(r->opaque,50);
    }
    rc=r->io->read32(r->opaque,control(r),&out->control);if(rc)return rc;
    rc=r->io->write32(r->opaque,control(r),out->control|0x1000u);if(rc)return rc;
    for(unsigned i=0;i<100;++i) {
        rc=r->io->read32(r->opaque,control(r),&out->control);if(rc)return rc;
        if(!(out->control&0x8000u)) {
            uint32_t pending;
            if(phase_timeout)return -ETIMEDOUT;
            rc=r->io->read32(r->opaque,STATUS,&out->status);if(rc)return rc;
            pending=out->status&completion(r);
            if(pending) {
                rc=r->io->write32(r->opaque,STATUS,pending);if(rc)return rc;
                out->acknowledged=pending;
            }
            /* The stop selector aliases the firmware output-port address.
             * Once RX is idle, return that field to its pre-stop value so
             * a retained output port can serve the next armed descriptor. */
            uint32_t idle_request;
            rc=r->io->read32(r->opaque,request(r),&idle_request);if(rc)return rc;
            rc=r->io->write32(r->opaque,request(r),
                (idle_request&~0xf000u)|(value&0xf000u));if(rc)return rc;
            r->active=0;
            return 0;
        }
        r->io->delay_us(r->opaque,50);
    }
    return -ETIMEDOUT;
}
