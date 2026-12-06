// SPDX-License-Identifier: GPL-2.0
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include "transport.h"
#include "sniff_map.h"
#include "mb86H/regs.h"

#define SNIFF_CHANNELS 4
#define RX_STATUS MB86H_REG_RX_STATUS
#define RX_MASK   MB86H_REG_RX_MASK

struct pcie_sniff_role2 {
    struct pcie_chip *chip;
    const struct mb86H_sniff_role2_map *map;
    void *cpu;
    dma_addr_t dma;
    size_t bytes;
    unsigned channel;
    bool active,module_held,probe,completed;
};

struct pcie_sniff_channel {
    struct completion done;
    struct pcie_chip *chip;
    struct pcie_sniff_role2 *role2_owner;
    u8 *buffer;
    void *handle;
    size_t bytes,changed;
    unsigned id,role;
    int arm_rc,callback_rc,stop_rc;
};

static int raw_read(struct pcie_chip *chip,u32 offset,u32 *value)
{return mb86H_pcie_raw_read(chip,offset,value);}
static int raw_write(struct pcie_chip *chip,u32 offset,u32 value)
{return mb86H_pcie_raw_write(chip,offset,value);}
static int role2_rmw(struct pcie_sniff_role2 *owner,u32 clear,u32 set,u32 *value)
{
    int rc=raw_read(owner->chip,owner->map->control,value);
    if(rc)return rc;
    *value=(*value&~clear)|set;
    return raw_write(owner->chip,owner->map->control,*value);
}

static void role2_snapshot(struct pcie_sniff_role2 *owner,const char *state,
                           size_t *changed_out)
{
    size_t offset,canary=0;

    dma_rmb();
    for(offset=0;offset<owner->bytes;++offset)
        if(((u8 *)owner->cpu)[offset]==0xa5)++canary;
    if(changed_out)*changed_out=owner->bytes-canary;
    if(owner->probe) {
        const char *stage=(!strcmp(state,"stop-failed-retained") || !strcmp(state,"arm-failed"))?
                          state:owner->completed?"completed":"stopped-partial";
        dev_info(owner->chip->device,
                 "receive-probe chip=0 state=%s coherent_bytes=%zu canary_a5_bytes=%zu\n",
                 stage,owner->bytes,canary);
        for(offset=0;offset<owner->bytes;offset+=32) {
            size_t length=min_t(size_t,owner->bytes-offset,32);
            dev_info(owner->chip->device,
                     "receive-probe chip=0 state=%s offset=%zu bytes=%zu data=%*phN\n",
                     stage,offset,length,(int)length,(u8 *)owner->cpu+offset);
        }
        return;
    }
    dev_info(owner->chip->device,
             "receive-sniff channel=%u chip=%u role=2 state=%s bytes=%zu changed_bytes=%zu canary_a5_bytes=%zu\n",
             owner->channel,owner->chip->index,state,owner->bytes,
             owner->bytes-canary,canary);
    for(offset=0;offset<owner->bytes;offset+=32) {
        size_t length=owner->bytes-offset;
        if(length>32)length=32;
        dev_info(owner->chip->device,
                 "receive-sniff channel=%u chip=%u role=2 state=%s offset=%zu bytes=%zu data=%*phN\n",
                 owner->channel,owner->chip->index,state,offset,length,
                 (int)length,(u8 *)owner->cpu+offset);
    }
}

static void role2_release(struct pcie_sniff_role2 *owner)
{
    struct pcie_chip *chip=owner->chip;
    dma_free_coherent(chip->device,owner->bytes,owner->cpu,owner->dma);
    chip->sniff_role2=NULL;
    if(owner->module_held)module_put(THIS_MODULE);
    kfree(owner);
}

static int role2_start(struct pcie_chip *chip,size_t bytes,unsigned channel,
                       struct pcie_sniff_role2 **out)
{
    struct pcie_sniff_role2 *owner;
    u32 status,mask,control,words[5];
    unsigned i;
    int rc;

    *out=NULL;
    if(!chip || chip->index>1 || chip->sniff_role2)return -EINVAL;
    rc=dma_set_mask_and_coherent(chip->device,DMA_BIT_MASK(32));
    if(rc)return rc;
    owner=kzalloc(sizeof(*owner),GFP_KERNEL);
    if(!owner)return -ENOMEM;
    owner->cpu=dma_alloc_coherent(chip->device,bytes,&owner->dma,GFP_KERNEL);
    if(!owner->cpu){kfree(owner);return -ENOMEM;}
    if(!try_module_get(THIS_MODULE)) {
        dma_free_coherent(chip->device,bytes,owner->cpu,owner->dma);
        kfree(owner);return -ENODEV;
    }
    owner->chip=chip;owner->map=&mb86H_sniff_role2_maps[chip->index];owner->bytes=bytes;
    owner->channel=channel;owner->module_held=true;
    if((owner->dma&3) || owner->dma>0xffffffffULL ||
       (u64)owner->dma+bytes>0x100000000ULL) {
        module_put(THIS_MODULE);
        dma_free_coherent(chip->device,bytes,owner->cpu,owner->dma);
        kfree(owner);return -EINVAL;
    }
    memset(owner->cpu,0xa5,bytes);dma_wmb();
    chip->sniff_role2=owner;*out=owner;
    rc=raw_read(chip,RX_STATUS,&status);if(rc)return rc;
    rc=raw_read(chip,RX_MASK,&mask);if(rc)return rc;
    rc=raw_read(chip,owner->map->control,&control);if(rc)return rc;
    if((status&owner->map->completion)||(control&0x8000u) ||
       (status&mask&0x80000000u))return -EBUSY;
    owner->active=true;
    words[0]=0x40000000;words[1]=owner->map->descriptor_word1;
    words[2]=(u32)owner->dma|2u;words[3]=(u32)bytes|3u;words[4]=0;
    for(i=0;i<ARRAY_SIZE(words);++i) {
        rc=raw_write(chip,owner->map->descriptor+4*i,words[i]);if(rc)return rc;
    }
    rc=role2_rmw(owner,0x7fu<<2,owner->map->selector<<2,&control);if(rc)return rc;
    rc=role2_rmw(owner,0,0x40000000,&control);if(rc)return rc;
    rc=role2_rmw(owner,0x8000,0,&control);if(rc)return rc;
    rc=role2_rmw(owner,0x4000,0,&control);if(rc)return rc;
    rc=role2_rmw(owner,0x2000,0,&control);if(rc)return rc;
    rc=role2_rmw(owner,0,0x1000,&control);if(rc)return rc;
    rc=role2_rmw(owner,0x1000,0,&control);if(rc)return rc;
    rc=role2_rmw(owner,0,0x8000,&control);if(rc)return rc;
    pci_set_master(to_pci_dev(chip->device));
    return 0;
}

static int role2_stop(struct pcie_sniff_role2 *owner,size_t *changed)
{
    u32 value,status,pending;
    unsigned i;
    bool phase_timeout=true;
    int rc;

    if(!owner)return 0;
    if(!owner->active) {
        role2_snapshot(owner,"arm-failed",changed);
        role2_release(owner);
        return 0;
    }
    rc=raw_read(owner->chip,owner->map->request,&value);if(rc)goto retain;
    rc=raw_write(owner->chip,owner->map->request,(value&~0xf000u)|0x8000u);
    if(rc)goto retain;
    for(i=0;i<100;++i) {
        rc=raw_read(owner->chip,owner->map->control+0x18,&value);if(rc)goto retain;
        if(!(value&0xf)||(value&0xf)==2) {phase_timeout=false;break;}
        udelay(50);
    }
    rc=raw_read(owner->chip,owner->map->control,&value);if(rc)goto retain;
    rc=raw_write(owner->chip,owner->map->control,value|0x1000u);if(rc)goto retain;
    for(i=0;i<100;++i) {
        rc=raw_read(owner->chip,owner->map->control,&value);if(rc)goto retain;
        if(!(value&0x8000u)) {
            if(phase_timeout){rc=-ETIMEDOUT;goto retain;}
            rc=raw_read(owner->chip,RX_STATUS,&status);if(rc)goto retain;
            pending=status&owner->map->completion;
            if(pending){rc=raw_write(owner->chip,RX_STATUS,pending);if(rc)goto retain;}
            owner->active=false;
            role2_snapshot(owner,"stopped",changed);
            role2_release(owner);
            return 0;
        }
        udelay(50);
    }
    rc=-ETIMEDOUT;
retain:
    role2_snapshot(owner,"stop-failed-retained",changed);
    dev_err(owner->chip->device,
            "PCIe RX stop channel=%u chip=%u role=2 rc=%d; DMA retained\n",
            owner->channel,owner->chip->index,rc);
    return rc;
}

int mb86H_pcie_sniff_retained_stop(struct pcie_chip *chip)
{
    if(!chip || !chip->sniff_role2)return 0;
    return role2_stop(chip->sniff_role2,NULL);
}

/* Single primary consumer discriminator; does not activate the other channels. */
int mb86H_pcie_role2_probe(struct pcie_chip *chip,size_t bytes,
                         const char *batch,const char *observer,
                         bool *retained,bool *uncertain)
{
    struct pcie_sniff_role2 *owner=NULL;
    unsigned long deadline;
    u32 status=0,mask=0,control=0;
    int rc,trigger_rc=0,observe_rc=0,stop_rc=0;
    *retained=false;*uncertain=false;
    if(!chip || chip->index || !batch || !observer || bytes<4 ||
       bytes>65536 || (bytes&3))return -EINVAL;
    dev_info(chip->device,"receive-probe chip=0 host_role=2 descriptor=0x1e0a8c control=0x1e08a0 request=0x1e0224 completion=0x800\n");
    rc=role2_start(chip,bytes,2,&owner);
    if(owner)owner->probe=true;
    if(!rc) {
        dev_info(chip->device,"receive-probe chip=0 armed-before-debug-batch bytes=%zu\n",bytes);
        trigger_rc=mb86H_pcie_debug_batch(chip,batch);
        dev_info(chip->device,"receive-probe chip=0 trigger_rc=%d (no replay)\n",trigger_rc);
        rc=trigger_rc;
    }
    if(!rc) {
        rc=-ETIMEDOUT;deadline=jiffies+msecs_to_jiffies(2000);
        do {
            int read_rc=raw_read(chip,RX_STATUS,&status);
            if(!read_rc)read_rc=raw_read(chip,RX_MASK,&mask);
            if(!read_rc)read_rc=raw_read(chip,owner->map->control,&control);
            if(read_rc){rc=read_rc;*uncertain=true;break;}
            if(status&mask&0x80000000u){rc=-EAGAIN;break;}
            if((status&owner->map->completion) && !(control&0x8000u)) {
                rc=(control&0x40000000u)?-EIO:0;
                owner->completed=!rc;break;
            }
            usleep_range(500,1000);
        } while(time_before(jiffies,deadline));
        dev_info(chip->device,"receive-probe chip=0 host_role=2 status=%#x mask=%#x control=%#x\n",status,mask,control);
    }
    if(owner && owner->active && !trigger_rc && !*uncertain) {
        dev_info(chip->device,"receive-probe chip=0 observe-before-stop begin\n");
        observe_rc=mb86H_pcie_debug_read_batch(chip,observer);
        dev_info(chip->device,"receive-probe chip=0 observe-before-stop result=%d\n",observe_rc);
    }
    if(owner)stop_rc=role2_stop(owner,NULL);
    *retained=stop_rc!=0;
    *uncertain |= stop_rc || (trigger_rc && trigger_rc!=-EREMOTEIO) ||
                  (observe_rc && observe_rc!=-EREMOTEIO);
    dev_info(chip->device,"receive-probe chip=0 bytes=%zu rc=%d stop_rc=%d\n",bytes,rc,stop_rc);
    return rc;
}

static int sniff_callback(void *opaque,int rc,const u8 *data,size_t bytes)
{
    struct pcie_sniff_channel *channel=opaque;
    if(!rc && (!data || bytes!=channel->bytes))rc=-EMSGSIZE;
    channel->callback_rc=rc;complete(&channel->done);return 1;
}

static int sniff_run(struct pcie_chip *chips,unsigned count,size_t bytes,
                     unsigned timeout_ms,const char *batch,unsigned trigger_chip,
                     unsigned channel_mask,const char *observer,
                     bool *retained,bool *uncertain)
{
    struct pcie_sniff_channel channels[SNIFF_CHANNELS];
    unsigned i,armed=0,expected=channel_mask==5u?2u:4u;
    int rc=0,trigger_rc=0;

    if(retained)*retained=false;
    if(uncertain)*uncertain=false;
    if(!chips || count!=2 || !retained || !uncertain || !batch || !*batch || trigger_chip>=count ||
       (channel_mask!=5u && channel_mask!=15u) ||
       bytes<4 || bytes>65536 || (bytes&3) || !timeout_ms || timeout_ms>10000)
        return -EINVAL;
    memset(channels,0,sizeof(channels));
    for(i=0;i<SNIFF_CHANNELS;++i) {
        struct pcie_sniff_channel *channel=&channels[i];
        channel->chip=&chips[i&1];channel->bytes=bytes;channel->id=i;
        channel->role=i<2?0:2;channel->callback_rc=-ETIMEDOUT;
        init_completion(&channel->done);
    }
    for(i=0;i<SNIFF_CHANNELS;++i) {
        struct pcie_sniff_channel *channel=&channels[i];
        if(!(channel_mask & (1u<<i)))continue;
        if(!channel->role) {
            if(channel->chip->receiver || channel->chip->probe_buffer) {rc=-EBUSY;break;}
            channel->buffer=kzalloc(bytes,GFP_KERNEL);
            if(!channel->buffer) {rc=-ENOMEM;break;}
            channel->arm_rc=mb86H_pcie_receive_probe_start(channel->chip,
                                channel->buffer,bytes,sniff_callback,channel,
                                &channel->handle);
            if(channel->handle)++armed;
        } else {
            channel->arm_rc=role2_start(channel->chip,bytes,channel->id,
                                        &channel->role2_owner);
            if(channel->role2_owner)++armed;
        }
        dev_info(channel->chip->device,
                 "receive-sniff channel=%u chip=%u role=%u arm_rc=%d bytes=%zu\n",
                 channel->id,channel->chip->index,channel->role,
                 channel->arm_rc,channel->bytes);
        if(channel->arm_rc) {rc=channel->arm_rc;break;}
    }
    if(!rc && armed==expected) {
        dev_info(chips[trigger_chip].device,
                 "receive-sniff channels=%u armed-before-debug-batch trigger_chip=%u timeout_ms=%u\n",
                 expected,trigger_chip,timeout_ms);
        trigger_rc=mb86H_pcie_debug_batch(&chips[trigger_chip],batch);
        dev_info(chips[trigger_chip].device,
                 "receive-sniff trigger_chip=%u trigger_rc=%d (no replay)\n",
                 trigger_chip,trigger_rc);
        if(trigger_rc)rc=trigger_rc;
        *uncertain=trigger_rc && trigger_rc!=-EREMOTEIO;
    }
    if(!rc)msleep(timeout_ms);
    if(!rc && observer) {
        /* A role2 completion is independent of role0's polling worker. */
        struct pcie_sniff_role2 *owner=channels[2].role2_owner;
        u32 status,control;
        int read_rc=owner?raw_read(owner->chip,RX_STATUS,&status):-EINVAL;
        if(!read_rc)read_rc=raw_read(owner->chip,owner->map->control,&control);
        if(read_rc) {rc=read_rc;*uncertain=true;}
        else {
            owner->completed=(status&owner->map->completion) &&
                             !(control&0x8000u) && !(control&0x40000000u);
            channels[2].callback_rc=owner->completed?0:-ETIMEDOUT;
            dev_info(owner->chip->device,
                     "receive-sniff channel=2 chip=0 role=2 status=%#x control=%#x completion=%u\n",
                     status,control,owner->completed);
            dev_info(chips[0].device,"receive-probe chip=0 observe-before-stop begin\n");
            rc=mb86H_pcie_debug_read_batch(&chips[0],observer);
            dev_info(chips[0].device,"receive-probe chip=0 observe-before-stop result=%d\n",rc);
            *uncertain=rc && rc!=-EREMOTEIO;
        }
    }
    for(i=0;i<SNIFF_CHANNELS;++i) {
        struct pcie_sniff_channel *channel=&channels[i];
        if(!(channel_mask & (1u<<i)))continue;
        if(!channel->role && channel->handle)
            channel->stop_rc=mb86H_pcie_receive_sniff_stop(channel->chip,
                                channel->handle,bytes,channel->id,channel->role,
                                &channel->changed);
        else if(channel->role2_owner)
            channel->stop_rc=role2_stop(channel->role2_owner,&channel->changed);
        dev_info(channel->chip?channel->chip->device:chips[0].device,
                 "receive-sniff channel=%u chip=%u role=%u bytes=%zu changed_bytes=%zu arm_rc=%d callback_rc=%d stop_rc=%d\n",
                 channel->id,channel->chip?channel->chip->index:(i&1),channel->role,
                 channel->bytes,channel->changed,channel->arm_rc,
                 channel->callback_rc,channel->stop_rc);
        if(channel->stop_rc) {
            if(!channel->role) {
                channel->chip->probe_buffer=channel->buffer;channel->buffer=NULL;
            }
            *retained=true;
        } else if(!channel->role) {
            kfree(channel->buffer);channel->buffer=NULL;
        }
        if(!rc && channel->arm_rc)rc=channel->arm_rc;
        if(!rc && !channel->role && channel->callback_rc!=-ETIMEDOUT &&
           channel->callback_rc)rc=channel->callback_rc;
        if(!rc && channel->stop_rc)rc=channel->stop_rc;
    }
    if(*retained) {
        dev_err(chips[0].device,
                "receive-sniff stop unconfirmed; DMA targets and board retained for physical recovery\n");
        if(observer)dev_info(chips[0].device,
            "receive-sniff primary-stop-complete retained=1 uncertain=%u\n",*uncertain);
        return 0;
    }
    if(observer)dev_info(chips[0].device,
        "receive-sniff primary-stop-complete retained=0 uncertain=%u\n",*uncertain);
    return rc;
}

int mb86H_pcie_sniff(struct pcie_chip *chips,unsigned count,size_t bytes,
                    unsigned timeout_ms,const char *batch,unsigned trigger_chip,
                    bool *retained)
{
    bool uncertain;
    return sniff_run(chips,count,bytes,timeout_ms,batch,trigger_chip,15,NULL,
                     retained,&uncertain);
}

int mb86H_pcie_sniff_primary(struct pcie_chip *chips,size_t bytes,
                            const char *batch,const char *observer,
                            bool *retained,bool *uncertain)
{
    if(!observer || !*observer)return -EINVAL;
    return sniff_run(chips,2,bytes,2000,batch,0,5,observer,retained,uncertain);
}
