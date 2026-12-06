// SPDX-License-Identifier: GPL-2.0
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include "transport.h"
#include "mb86H/protocol.h"
#include "mb86H/regs.h"

static int read_internal(struct pcie_chip *c,u32 address,u32 *value)
{
    struct mb86H_pcie_access_result result={0};
    return mb86H_pcie_chip_read(c,address,value,&result);
}
static int write_internal(struct pcie_chip *c,u32 address,u32 value)
{
    struct mb86H_pcie_access_result result={0};
    return mb86H_pcie_chip_write(c,address,value,&result);
}
static int field(struct pcie_chip *c,u32 address,u32 mask,u32 value)
{
    u32 old;int rc=read_internal(c,address,&old);
    return rc?rc:write_internal(c,address,(old&~mask)|(value&mask));
}
static int secondary_command(struct pcie_chip *parent,u32 action,u32 sequence)
{
    u8 data[40]={0},reply[64];
    int rc,fwrc;
    rc=mb86H_pcie_native_exchange(parent,MB86H_PCIE_COMMAND_SECONDARY,action,
                                    sequence,data,reply);
    if(rc)return rc;
    fwrc=(s32)mb86H_debug_u32be_get(reply+20);
    if(mb86H_debug_u32be_get(reply+8)!=MB86H_DEBUG_OK || fwrc<0 ||
       reply[25]!=2)return -EPROTO;
    if(action==MB86H_PCIE_SECONDARY_RELEASE)
        return fwrc==1?1:-EPROTO;
    if(action==MB86H_PCIE_SECONDARY_SERVICE)
        return fwrc==0?0:fwrc==1?1:-EPROTO;
    if(action==MB86H_PCIE_SECONDARY_STATUS)
        return !fwrc?0:-EBUSY;
    if(fwrc)return -EBUSY;
    return 0;
}

/* XSW 4.18 1C672/1C156: parent bridge preparation, semantic FW release,
 * then child-ready ACK. No FR GPIO/I2C sequence lives in this host wrapper. */
int mb86H_pcie_secondary_prepare(struct pcie_chip *parent,struct pcie_chip *child)
{
    u32 sequence=(u32)jiffies,irq=0;
    unsigned bit,attempt;
    const char *stage="parent-status";
    int rc;
    if(!parent || !child || parent->index || child->index!=1 ||
       parent->board!=child->board)return -EINVAL;
    rc=secondary_command(parent,MB86H_PCIE_SECONDARY_STATUS,++sequence);
    if(rc)goto done;
    stage="parent-reset";
    rc=secondary_command(parent,MB86H_PCIE_SECONDARY_RESET,++sequence);
    if(rc)goto done;
    stage="parent-bridge";
    rc=field(parent,0x9019c,1u<<5,0);if(rc)goto done;
    rc=field(parent,0x9019c,1u<<6,0);if(rc)goto done;
    rc=field(parent,0x901b4,1u<<15,0);if(rc)goto done;
    rc=field(parent,0x90194,3u<<10,0);if(rc)goto done;
    rc=field(parent,0x90194,3u<<12,1u<<12);if(rc)goto done;
    rc=write_internal(parent,0x90198,0x20);if(rc)goto done;
    rc=write_internal(parent,0x90198,0x40);if(rc)goto done;
    stage="parent-release";
    rc=secondary_command(parent,MB86H_PCIE_SECONDARY_RELEASE,++sequence);
    if(rc!=1) {if(!rc)rc=-EPROTO;goto done;}
    stage="parent-release-completion";
    for(attempt=0;attempt<2000;++attempt) {
        rc=secondary_command(parent,MB86H_PCIE_SECONDARY_SERVICE,++sequence);
        if(rc<=0)break;
        usleep_range(1000,1500);
    }
    if(rc>0)rc=-ETIMEDOUT;
    if(rc)goto done;
    stage="child-mask";
    for(bit=11;bit>=1;--bit) {rc=field(child,0x90078,1u<<bit,0);if(rc)goto done;}
    for(bit=9;bit>=2;--bit) {rc=field(child,0x901b4,1u<<bit,0);if(rc)goto done;}
    stage="child-ready";
    for(attempt=0;attempt<=100;++attempt) {
        rc=read_internal(child,MB86H_REG_BOOT_IRQ,&irq);if(rc)goto done;
        if(irq&4)break;
        if(attempt<100)usleep_range(1000,1500);
    }
    if(!(irq&4)) {rc=-ETIMEDOUT;goto done;}
    stage="child-ack";
    rc=field(child,MB86H_REG_BOOT_IRQ,4,4);if(rc)goto done;
    rc=field(child,MB86H_REG_BOOT_IRQ,2,2);if(rc)goto done;
    rc=write_internal(parent,0x90198,0x40);
done:
    pr_info("mb86H_pcie: secondary stage=%s rc=%d irq=%#x (no replay)\n",stage,rc,irq);
    return rc;
}
