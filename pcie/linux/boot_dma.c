// SPDX-License-Identifier: GPL-2.0
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include "transport.h"
#include "mb86H/regs.h"

#define BOOT_CHUNK 65536u
#define BOOT_DESC  0x1e0a00u
#define BOOT_CTRL  0x1e0840u
#define BOOT_STATUS MB86H_REG_RX_STATUS
#define BOOT_DONE  0x20u

struct pcie_boot_upload {
    void *cpu;
    dma_addr_t dma;
    bool active,submitted;
};

static int tx_write(struct pcie_chip *c,u32 address,u32 value,const char *phase)
{
    int rc;
    dev_info(c->device,"stock-dma write phase=%s BAR2=%#x value=%#x\n",phase,address,value);
    rc=mb86H_pcie_raw_write(c,address,value);
    if(rc)dev_err(c->device,"stock-dma write failed BAR2=%#x rc=%d\n",address,rc);
    return rc;
}

static int tx_control(struct pcie_chip *c,u32 clear,u32 set,const char *phase)
{
    u32 value;
    int rc=mb86H_pcie_raw_read(c,BOOT_CTRL,&value);
    if(rc)return rc;
    return tx_write(c,BOOT_CTRL,(value&~clear)|set,phase);
}

/* Exact609 20EA4 primary low32 branch. No inferred stop/abort command. */
static int tx_chunk(struct pcie_chip *c,struct pcie_boot_upload *u,
                    const u8 *data,size_t offset,u32 bytes,const u8 *header)
{
    u32 words[5]={0,0x800,(u32)u->dma|2u,bytes|3u,0};
    u32 status,control;
    unsigned int i,polls=0;
    unsigned long deadline;
    int rc;
    rc=mb86H_pcie_raw_read(c,BOOT_STATUS,&status);
    if(rc){u->active=u->submitted;return rc;}
    rc=mb86H_pcie_raw_read(c,BOOT_CTRL,&control);
    if(rc){u->active=u->submitted;return rc;}
    dev_info(c->device,"stock-dma before offset=%zu bytes=%u status=%#x control=%#x dma=%pad\n",
             offset,bytes,status,control,&u->dma);
    if(u->active || (control&0x8000u)) {
        u->active=u->submitted;
        return -EBUSY;
    }
    if(status&BOOT_DONE)return -EBUSY;
    memset(u->cpu,0,BOOT_CHUNK);
    memcpy(u->cpu,data+offset,bytes);
    if(header && !offset)memcpy(u->cpu,header,32);
    dma_wmb();
    /* A posted write can take effect even if its callback reports failure. */
    u->active=true;u->submitted=true;
    for(i=0;i<ARRAY_SIZE(words);++i) {
        rc=tx_write(c,BOOT_DESC+4u*i,words[i],"descriptor");if(rc)return rc;
    }
    rc=tx_control(c,0x7fu<<2,0,"selector0");if(rc)return rc;
    rc=tx_control(c,0,0x40000000u,"clear-error");if(rc)return rc;
    rc=tx_control(c,0x8000u,0,"clear-arm");if(rc)return rc;
    rc=tx_control(c,0x4000u,0,"clear14");if(rc)return rc;
    rc=tx_control(c,0x2000u,0,"clear13");if(rc)return rc;
    rc=tx_control(c,0,0x1000u,"reset-set");if(rc)return rc;
    rc=tx_control(c,0x1000u,0,"reset-clear");if(rc)return rc;
    rc=tx_control(c,0,0x8000u,"arm");if(rc)return rc;
    deadline=jiffies+msecs_to_jiffies(300);
    do {
        rc=mb86H_pcie_raw_read(c,BOOT_STATUS,&status);if(rc)return rc;
        ++polls;
        if(status&BOOT_DONE)break;
        usleep_range(500,1000);
    } while(time_before(jiffies,deadline));
    rc=mb86H_pcie_raw_read(c,BOOT_CTRL,&control);if(rc)return rc;
    dev_info(c->device,"stock-dma observed offset=%zu bytes=%u polls=%u status=%#x control=%#x\n",
             offset,bytes,polls,status,control);
    if(!(status&BOOT_DONE))return -ETIMEDOUT;
    if(control&0x8000u)return -EBUSY;
    if(control&0x40000000u)return -EIO;
    rc=tx_write(c,BOOT_STATUS,BOOT_DONE,"ack-completion");if(rc)return rc;
    u->active=false;
    dev_info(c->device,"stock-dma completed offset=%zu bytes=%u\n",offset,bytes);
    return 0;
}

int mb86H_pcie_boot_dma_upload(struct pcie_chip *c,const u8 *data,size_t bytes,const u8 *header)
{
    struct pcie_boot_upload *u;
    struct pci_dev *pdev;
    size_t offset=0;
    u16 command;
    int rc;
    if(!c || !data || c->index || !bytes || bytes>0x80000u || (bytes&3u))return -EINVAL;
    if(c->boot_upload)return -EBUSY;
    rc=dma_set_mask_and_coherent(c->device,DMA_BIT_MASK(32));if(rc)return rc;
    u=kzalloc(sizeof(*u),GFP_KERNEL);if(!u)return -ENOMEM;
    u->cpu=dma_alloc_coherent(c->device,BOOT_CHUNK,&u->dma,GFP_KERNEL);
    if(!u->cpu){kfree(u);return -ENOMEM;}
    if((u->dma&3u) || u->dma>0xffffffffULL ||
       u->dma+BOOT_CHUNK>0x100000000ULL) {
        rc=-ERANGE;goto free_buffer;
    }
    if(!try_module_get(THIS_MODULE)){rc=-ENODEV;goto free_buffer;}
    c->boot_upload=u;
    pdev=to_pci_dev(c->device);
    pci_set_master(pdev);
    rc=pci_read_config_word(pdev,PCI_COMMAND,&command);
    if(rc){rc=-EIO;goto finish;}
    dev_info(c->device,"stock-dma PCI command=%#x\n",command);
    if(!(command&PCI_COMMAND_MASTER)){rc=-EIO;goto finish;}
    while(offset<bytes) {
        u32 count=min_t(size_t,BOOT_CHUNK,bytes-offset);
        rc=tx_chunk(c,u,data,offset,count,header);
        if(rc)goto finish;
        offset+=count;
    }
    rc=0;
finish:
    if(u->active) {
        dev_err(c->device,"stock-dma retained offset=%zu total=%zu rc=%d dma=%pad bytes=%u; physical recovery required\n",
                offset,bytes,rc,&u->dma,BOOT_CHUNK);
        return rc;
    }
    c->boot_upload=NULL;
    dma_free_coherent(c->device,BOOT_CHUNK,u->cpu,u->dma);
    kfree(u);
    module_put(THIS_MODULE);
    return rc;
free_buffer:
    dma_free_coherent(c->device,BOOT_CHUNK,u->cpu,u->dma);
    kfree(u);
    return rc;
}
