// SPDX-License-Identifier: GPL-2.0
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
#include <linux/hex.h>
#endif
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/jiffies.h>
#include <linux/random.h>
#include <linux/printk.h>
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/firmware.h>
#include <linux/sched.h>
#include "transport.h"
#include "mb86H/protocol.h"
#include "mb86H/resident_image.h"
#include "mb86H/regs.h"
#include "native_header.h"

#define WINDOW_BANK 0x90000u
#define BOOT_DOORBELL 0x90070u
#define BOOT_EVENT MB86H_REG_BOOT_STATE
#define BOOT_IRQ MB86H_REG_BOOT_IRQ

static u32 native_word(const u8 *p)
{
    return mb86H_debug_u32be_get(p);
}

/* The native bundle starts with one container header followed by the exact
 * resident segment. Validate both additive checksums before trusting its
 * build ID as the resume identity. */
static int embedded_resident(struct pcie_chip *c,const u8 **resident)
{
    const u8 *image,*segment;
    size_t size,offset;
    u32 sum=0,bytes;

    if(!c || !resident || c->index>=c->profile->chips)return -EINVAL;
    image=c->profile->image;
    size=c->profile->image_end-image;
    if(size<64u+MB86H_RESIDENT_BYTES+4u)return -EINVAL;
    for(offset=0;offset<32;offset+=4)sum+=native_word(image+offset);
    if(sum || memcmp(image,"MB8AC018",8) || native_word(image+8)!=0 ||
       native_word(image+12)!=0xa0u ||
       native_word(image+16)!=MB86H_PCIE_BOOTSTRAP_ENTRY*4u ||
       native_word(image+20)!=2u ||
       native_word(image+24))return -EINVAL;
    segment=image+32;
    sum=0;
    for(offset=0;offset<32;offset+=4)sum+=native_word(segment+offset);
    bytes=native_word(segment+20);
    if(sum || memcmp(segment,"MB8AC018",8) || native_word(segment+8) ||
       native_word(segment+12) || native_word(segment+16)!=MB86H_RESIDENT_BASE ||
       bytes!=MB86H_RESIDENT_BYTES || native_word(segment+24) ||
       64u+(size_t)bytes+4u>size)return -EINVAL;
    *resident=segment+32;
    sum=0;
    for(offset=0;offset<(size_t)bytes+4u;offset+=4)
        sum+=native_word(*resident+offset);
    if(sum)return -EBADMSG;
    return mb86H_resident_image_validate(*resident);
}
static bool native_primary_dma;
module_param(native_primary_dma,bool,0400);
MODULE_PARM_DESC(native_primary_dma,"Explicit primary native upload by exact609 boot DMA; persistent_batches only");
bool mb86H_pcie_primary_dma_requested(void) { return native_primary_dma; }

static int read_word(struct pcie_chip *c,u32 address,u32 *value)
{
    struct mb86H_pcie_access_result result={0};
    int rc=mb86H_pcie_chip_read(c,address,value,&result);
    if (rc) pr_err("mb86H_pcie: chip=%u read addr=%#x rc=%d restore=%d\n",c->index,address,rc,result.restore_error);
    return rc;
}
static int write_word(struct pcie_chip *c,u32 address,u32 value)
{
    struct mb86H_pcie_access_result result={0};
    int rc=mb86H_pcie_chip_write(c,address,value,&result);
    if (rc) pr_err("mb86H_pcie: chip=%u write addr=%#x rc=%d restore=%d\n",c->index,address,rc,result.restore_error);
    return rc;
}
static int wait_commit_observed(struct pcie_chip *c,u32 expected,
                                bool observe,u32 before)
{
    unsigned long deadline=jiffies+msecs_to_jiffies(2000);
    u32 value=0,first=0;
    bool sampled=false,saw_request=false;
    int rc;
    do {
        rc=read_word(c,MB86H_PCIE_COMMIT_INTERNAL,&value);
        if (rc) return rc;
        if(!sampled) {first=value;sampled=true;}
        if((value&0xffffu)==MB86H_PCIE_REQUEST_COMMIT)saw_request=true;
        if ((value&0xffffu)==expected) {
            if(observe && !c->dvb && !c->child_dvb)
                pr_info("mb86H_pcie: chip=%u commit before=%#x first=%#x final=%#x saw_request=%u\n",
                        c->index,before,first,value,saw_request);
            return 0;
        }
        usleep_range(500,1000);
    } while (time_before(jiffies,deadline));
    pr_err("mb86H_pcie: chip=%u commit timeout expected=%#x observed=%#x\n",c->index,expected,value);
    if(observe)
        pr_err("mb86H_pcie: chip=%u commit before=%#x first=%#x final=%#x saw_request=%u\n",
               c->index,before,first,value,saw_request);
    return -ETIMEDOUT;
}
static int wait_commit(struct pcie_chip *c,u32 expected)
{
    return wait_commit_observed(c,expected,false,0);
}

/* Fixed primary cold-boot observations. BAR2 controller registers are shared
 * board offsets, so these snapshots must not be labelled as chip1 state.
 * Read only configuration words: no pending acknowledgement or reset pulse. */
static int boot_route_snapshot(struct pcie_chip *c,const char *stage)
{
    static const u32 internal[]={0x1000,0x1002,0x1004,0x1006,
        0x1008,0x100a,0x100c,0x100e};
    static const u32 offsets[]={0x1e00a4,0x1e0010,0x1e0014,
        0x1e0200,0x1e0204,0x1e0220,0x1e0224,0x1e0300,0x1e0304};
    u32 value;
    unsigned int i;
    int rc;
    if(c->index)return 0;
    rc=read_word(c,0x90004,&value);
    if(rc)return rc;
    pr_info("mb86H_pcie: boot-route stage=%s chip=0 internal=0x90004 value=%#x\n",stage,value);
    /* CPU word1004 bit15 is the low halfword1006, not halfword1004 bit15.
     * Retain unknown/raw values; see pcie/boot-observe.md. */
    for(i=0;i<ARRAY_SIZE(internal);++i) {
        rc=read_word(c,internal[i],&value);
        if(rc)return rc;
        pr_info("mb86H_pcie: boot-route stage=%s chip=0 internal=%#x value=%#x\n",stage,internal[i],value);
    }
    for(i=0;i<ARRAY_SIZE(offsets);++i) {
        rc=mb86H_pcie_raw_read(c,offsets[i],&value);
        if(rc)return rc;
        pr_info("mb86H_pcie: boot-route stage=%s chip=0 BAR2=%#x value=%#x\n",stage,offsets[i],value);
    }
    return 0;
}

int mb86H_pcie_packet_exchange(struct pcie_chip *c,const u8 *request,u8 *response)
{
    u8 observed[64];
    unsigned offset;
    u32 value,before;
    int rc;
    if(!c->dvb && !c->child_dvb)pr_info("mb86H_pcie: chip=%u request=%*phN\n",c->index,64,request);
    rc=read_word(c,MB86H_PCIE_COMMIT_INTERNAL,&before);
    if(rc)return rc;
    for(offset=0;offset<64;offset+=2) {
        rc=write_word(c,MB86H_PCIE_PACKET_INTERNAL+offset,
                      ((u32)request[offset]<<8)|request[offset+1]);
        if(rc)return rc;
    }
    /* The mailbox is RAM. Verify the complete final request through this
     * same window owner before the side-effecting commit; never repair or
     * replay a mismatch. A selector flush alone does not verify target RAM. */
    for(offset=0;offset<64;offset+=2) {
        rc=read_word(c,MB86H_PCIE_PACKET_INTERNAL+offset,&value);
        if(rc)return rc;
        observed[offset]=value>>8;observed[offset+1]=value;
    }
    for(offset=0;offset<64;++offset)if(observed[offset]!=request[offset]) {
        pr_err("mb86H_pcie: chip=%u precommit mismatch offset=%u expected=%*phN observed=%*phN commit_before=%#x (not committed; no replay)\n",
               c->index,offset,64,request,64,observed,before);
        return -EIO;
    }
    rc=write_word(c,MB86H_PCIE_COMMIT_INTERNAL,MB86H_PCIE_REQUEST_COMMIT);
    if(!rc)rc=wait_commit_observed(c,MB86H_PCIE_RESPONSE_COMMIT,true,before);
    if(rc)return rc;
    for(offset=0;offset<64;offset+=2) {
        rc=read_word(c,MB86H_PCIE_PACKET_INTERNAL+offset,&value);
        if(rc)return rc;
        response[offset]=value>>8;response[offset+1]=value;
    }
    /* RESPONSE publishes stable mailbox RAM until our next REQUEST. Keep
     * the first observation authoritative: a second passive read detects
     * instability, never repairs the reply or replays the operation. */
    for(offset=0;offset<64;offset+=2) {
        rc=read_word(c,MB86H_PCIE_PACKET_INTERNAL+offset,&value);
        if(rc)return rc;
        observed[offset]=value>>8;observed[offset+1]=value;
    }
    if(memcmp(response,observed,sizeof(observed))) {
        pr_err("mb86H_pcie: chip=%u unstable response first=%*phN second=%*phN (no replay)\n",
               c->index,64,response,64,observed);
        return -EIO;
    }
    if(!c->dvb && !c->child_dvb)pr_info("mb86H_pcie: chip=%u response=%*phN\n",c->index,64,response);
    return mb86H_debug_response_matches(response,MB86H_DEBUG_MAGIC,
            mb86H_debug_u32be_get(request+4))?0:-EPROTO;
}
int mb86H_pcie_native_exchange(struct pcie_chip *c,u32 command,u32 argument,u32 sequence,
                                 const u8 *data,u8 *response)
{
    u8 request[64];
    mb86H_debug_packet_pack(request,MB86H_DEBUG_MAGIC,sequence,
        MB86H_DEBUG_RESIDENT_DISPATCH,command,argument,jiffies_to_msecs(jiffies),data);
    return mb86H_pcie_packet_exchange(c,request,response);
}
static bool debug_packet_valid(const u8 *request)
{
    u32 op=mb86H_debug_u32be_get(request+8);
    return mb86H_debug_u32be_get(request)==MB86H_DEBUG_MAGIC &&
        ((op>=MB86H_DEBUG_PING && op<=MB86H_DEBUG_I2C) ||
         (op==MB86H_DEBUG_RESIDENT_BLOCK &&
          mb86H_debug_u32be_get(request+16)==0) ||
         op==MB86H_DEBUG_RESIDENT_DISPATCH);
}
static int debug_packet(struct pcie_chip *c,u8 request[64])
{
    u8 response[64];
    int rc;
    /* Semantic requests use the same host clock as native_exchange. */
    if(mb86H_debug_u32be_get(request+8)==MB86H_DEBUG_RESIDENT_DISPATCH)
        mb86H_debug_u32be_put(request+20,jiffies_to_msecs(jiffies));
    rc=mb86H_pcie_packet_exchange(c,request,response);
    if(!rc && mb86H_debug_u32be_get(response+8)!=MB86H_DEBUG_OK)rc=-EREMOTEIO;
    pr_info("mb86H_pcie: chip=%u debug result=%d (no replay)\n",c->index,rc);
    return rc;
}
int mb86H_pcie_debug(struct pcie_chip *c,const char *hex)
{
    u8 request[64];
    if(!hex || strlen(hex)!=128 || hex2bin(request,hex,sizeof(request)) ||
       !debug_packet_valid(request))return -EINVAL;
    return debug_packet(c,request);
}
static int debug_batch(struct pcie_chip *c,const char *name,bool read_only)
{
    const struct firmware *fw;
    unsigned long deadline;
    size_t count=0,i,completed=0;
    u32 first;
    int rc=request_firmware_direct(&fw,name,c->device);
    if(rc)return rc;
    if(!fw->size || fw->size>16384u*64u || fw->size%64u ||
       (read_only && fw->size>64u*64u)) {
        rc=-EINVAL;goto out;
    }
    count=fw->size/64u;
    first=mb86H_debug_u32be_get(fw->data+4);
    for(i=0;i<count;++i)
        if(!debug_packet_valid(fw->data+64u*i) ||
           (read_only && mb86H_debug_u32be_get(fw->data+64u*i+8)!=MB86H_DEBUG_READ) ||
           mb86H_debug_u32be_get(fw->data+64u*i+4)!=first+(u32)i) {
            rc=-EINVAL;goto out;
        }
    deadline=jiffies+msecs_to_jiffies(60000);
    for(i=0;i<count;++i) {
        u8 request[64];
        if(time_after_eq(jiffies,deadline)){rc=-ETIMEDOUT;break;}
        memcpy(request,fw->data+64u*i,sizeof(request));
        rc=debug_packet(c,request);
        if(rc)break;
        ++completed;
        cond_resched();
    }
out:
    pr_info("mb86H_pcie: chip=%u debug-batch completed=%zu count=%zu result=%d (no replay)\n",
            c->index,completed,count,rc);
    release_firmware(fw);
    return rc;
}

int mb86H_pcie_debug_batch(struct pcie_chip *c,const char *name)
{return debug_batch(c,name,false);}
int mb86H_pcie_debug_read_batch(struct pcie_chip *c,const char *name)
{return debug_batch(c,name,true);}

int mb86H_pcie_input_dump(struct pcie_chip *c)
{
    u8 request[64], response[64], data[40] = {0};
    u32 offset = 0, total = 0, sequence = get_random_u32();
    int rc;

    if (!c || c->index)
        return -EINVAL;
    for (;;) {
        u32 reported_total, length, expected;

        mb86H_debug_u32be_put(data, offset);
        mb86H_debug_packet_pack(request, MB86H_DEBUG_MAGIC, sequence++,
            MB86H_DEBUG_RESIDENT_DISPATCH,
            MB86H_RESIDENT_COMMAND_INPUT_PROBE, 1,
            jiffies_to_msecs(jiffies), data);
        rc = mb86H_pcie_packet_exchange(c, request, response);
        if (rc)
            return rc;
        if (mb86H_debug_u32be_get(response +
            MB86H_DEBUG_PACKET_OPERATION_OFFSET) != MB86H_DEBUG_OK)
            return -EREMOTEIO;
        if (mb86H_debug_u32be_get(response +
            MB86H_DEBUG_PACKET_BUDGET_OFFSET) != 0)
            return -EREMOTEIO;
        reported_total = mb86H_debug_u32be_get(response +
            MB86H_DEBUG_PACKET_ADDRESS_OFFSET);
        length = mb86H_debug_u32be_get(response +
            MB86H_DEBUG_PACKET_ARGUMENT_OFFSET);
        if (!offset) {
            if (!reported_total || reported_total > 0x3fe00u)
                return -EMSGSIZE;
            total = reported_total;
        } else if (reported_total != total) {
            return -EPROTO;
        }
        if (offset > total || length > 32u ||
            length > total - offset)
            return -EPROTO;
        expected = total - offset;
        if (expected > 32u)
            expected = 32u;
        if (length != expected)
            return -EPROTO;
        dev_info(c->device, "input-dump chip=0 offset=%u bytes=%u data=%*phN\n",
                 offset, length, length,
                 response + MB86H_DEBUG_PACKET_DATA_OFFSET);
        offset += length;
        if (offset == total)
            break;
    }
    dev_info(c->device, "input-dump chip=0 complete bytes=%u\n", total);
    return 0;
}
static char *native_update;
module_param(native_update,charp,0400);
MODULE_PARM_DESC(native_update,"Optional resident firmware file to install after native_ping");
bool mb86H_pcie_boot_diagnostics_requested(void)
{return native_primary_dma || native_update;}
int mb86H_pcie_boot_inspect(struct pcie_chip *c)
{
    static const u32 addresses[] = {WINDOW_BANK, BOOT_EVENT, BOOT_DOORBELL,
        BOOT_IRQ, 0x90004, MB86H_PCIE_COMMIT_INTERNAL,
        0x9010c,0x90114,0x90118,0x9011c,0x90120,0x90124,0x90128,0x9012c,
        0x900e0,0x900e4,0x900e8,0x90014,0x90018,0x90020,0x90024,0x90028};
    unsigned int i;
    u32 value;
    int rc;
    for (i=0;i<sizeof(addresses)/sizeof(addresses[0]);++i) {
        rc=read_word(c,addresses[i],&value);
        if (rc) return rc;
        pr_info("mb86H_pcie: chip=%u native state addr=%#x value=%#x\n",
                c->index,addresses[i],value);
    }
    {
        const u32 dma[] = {MB86H_REG_RX_STATUS,MB86H_REG_RX_MASK,
            c->index?0x1e0820:0x1e0800,
            c->index?0x1e0838:0x1e0818,
            c->index?0x1e0264:0x1e0204};
        for(i=0;i<ARRAY_SIZE(dma);++i) {
            rc=mb86H_pcie_raw_read(c,dma[i],&value);
            if(rc)return rc;
            pr_info("mb86H_pcie: chip=%u RX BAR2=%#x value=%#x\n",c->index,dma[i],value);
        }
    }
    return 0;
}
static int upload_native(struct pcie_chip *c,const u8 *image,const u8 header[32],size_t size)
{
    size_t offset;
    int rc=write_word(c,WINDOW_BANK,0x200);
    if(rc)return rc;
    for(offset=0;offset<size;offset+=2) {
        /* Exact609 20AA4: bank before every PIO halfword; no readback gate. */
        rc=write_word(c,WINDOW_BANK,0x200+8*((u32)offset>>19));
        if(rc)return rc;
        const u8 *source=offset<32?header:image;
        rc=write_word(c,(u32)offset&0x7ffffu,
                      ((u32)source[offset]<<8)|source[offset+1]);
        if(rc)return rc;
    }
    return 0;
}

static int stock_idle_snapshot(struct pcie_chip *c,const char *stage)
{
    static const u32 pins[]={0x9010c,0x90114,0x90118,0x9011c,
        0x90120,0x90124,0x90128,0x9012c,0x90180,0x90184};
    u32 value;
    unsigned int i;
    int rc=boot_route_snapshot(c,stage);
    if(rc)return rc;
    for(i=0;i<ARRAY_SIZE(pins);++i) {
        rc=read_word(c,pins[i],&value);if(rc)return rc;
        pr_info("mb86H_pcie: stock-idle stage=%s internal=%#x value=%#x\n",stage,pins[i],value);
    }
    return 0;
}

int mb86H_pcie_stock_idle_inspect(struct pcie_chip *c)
{
    const struct firmware *fw;
    u32 bank,event,doorbell,irq,observed,sum=0;
    unsigned long deadline;
    unsigned int offset;
    int rc,restore;
    if(!c || c->index || c->path!=MB86H_PCIE_DIRECT)return -EINVAL;
    rc=request_firmware_direct(&fw,"mb86H-stock-idle-m-609.bin",c->device);
    if(rc)return rc;
    if(fw->size!=192512 || memcmp(fw->data,"MB8AC018",8) ||
       mb86H_debug_u32be_get(fw->data+8)!=0x02000000u ||
       mb86H_debug_u32be_get(fw->data+12)!=0xa0 ||
       mb86H_debug_u32be_get(fw->data+16)!=0x00380000u ||
       mb86H_debug_u32be_get(fw->data+20)!=9 ||
       mb86H_debug_u32be_get(fw->data+24)!=0x2ede0) {
        rc=-EINVAL;goto release;
    }
    for(offset=0;offset<32;offset+=4)sum+=mb86H_debug_u32be_get(fw->data+offset);
    if(sum){rc=-EINVAL;goto release;}
    rc=read_word(c,WINDOW_BANK,&bank);if(rc)goto release;
    rc=read_word(c,BOOT_EVENT,&event);if(rc)goto release;
    rc=read_word(c,BOOT_DOORBELL,&doorbell);if(rc)goto release;
    rc=read_word(c,BOOT_IRQ,&irq);if(rc)goto release;
    pr_info("mb86H_pcie: stock-idle preflight bank=%#x event=%#x doorbell=%#x irq=%#x bytes=%zu\n",bank,event,doorbell,irq,fw->size);
    if(bank || event || (doorbell&4) || !(irq&4) || (irq&~6u)) {
        rc=-EBUSY;goto release;
    }
    rc=stock_idle_snapshot(c,"stock-rom-before-ack");if(rc)goto release;
    pr_info("mb86H_pcie: stock-idle first side effect; physical recovery required\n");
    /* 204EC acknowledges the old ROM-ready bits before the upload phase. */
    rc=write_word(c,BOOT_IRQ,4);if(rc)goto done;
    rc=write_word(c,BOOT_IRQ,2);if(rc)goto done;
    rc=read_word(c,BOOT_IRQ,&observed);if(rc)goto done;
    pr_info("mb86H_pcie: stock-idle old IRQ acknowledged value=%#x\n",observed);
    if(observed&6u){rc=-EBUSY;goto done;}
    rc=mb86H_pcie_boot_dma_upload(c,fw->data,fw->size,NULL);
    if(c->boot_upload) {
        pr_err("mb86H_pcie: stock-idle upload uncertain rc=%d; no further hardware requests\n",rc);
        goto release;
    }
    if(rc)goto done;
    pr_info("mb86H_pcie: stock-idle DMA upload complete; no automatic replay\n");
    rc=write_word(c,BOOT_DOORBELL,doorbell|4);if(rc)goto done;
    deadline=jiffies+msecs_to_jiffies(2000);
    do {
        rc=read_word(c,BOOT_IRQ,&irq);if(rc)goto done;
        if(irq&4u)break;
        usleep_range(500,1000);
    } while(time_before(jiffies,deadline));
    rc=read_word(c,BOOT_EVENT,&event);if(rc)goto done;
    pr_info("mb86H_pcie: stock-idle boot completion irq=%#x event=%#x\n",irq,event);
    if(!(irq&4u)){rc=-ETIMEDOUT;goto done;}
    /* Exact609 21938: 21A55..21A5D accepts both native boot events. */
    if(event!=0x11 && event!=0x10){rc=-EPROTO;goto done;}
    rc=write_word(c,BOOT_IRQ,4);if(rc)goto done;
    rc=stock_idle_snapshot(c,"stock-event-accepted");
done:
    restore=write_word(c,WINDOW_BANK,bank);
    if(!restore) {
        restore=read_word(c,WINDOW_BANK,&observed);
        if(!restore && observed!=bank)restore=-EIO;
    }
    pr_info("mb86H_pcie: stock-idle bank_restore=%d result=%d; no custom resident/RF/TS receive\n",restore,rc);
    if(!rc)rc=restore;
    if(!rc)rc=stock_idle_snapshot(c,"stock-bank-restored");
release:
    release_firmware(fw);
    return rc;
}

static int boot_ping(struct pcie_chip *c,bool primary_dma)
{
    const u8 *image;
    size_t size,offset;
    u8 request[64],response[64],data[40]={0},header[32];
    u32 bank,doorbell,state,observed,sequence=get_random_u32(),sum=0;
    int rc,restore;
    bool submitted=false;
    unsigned int exchange;
    if (!c || !c->board ||
        (c->path!=MB86H_PCIE_DIRECT && c->path!=MB86H_PCIE_WINDOWED))
        return -EINVAL;
    image=c->profile->image;
    size=c->profile->image_end-image;
    if (size<64 || size>MB86H_PCIE_NATIVE_MAX_BYTES || (size&3)) return -EINVAL;
    if (memcmp(image,"MB8AC018",8) || mb86H_debug_u32be_get(image+16)!=MB86H_PCIE_BOOTSTRAP_ENTRY*4 ||
        mb86H_debug_u32be_get(image+20)!=2 || mb86H_debug_u32be_get(image+24)!=0)
        return -EINVAL;
    for (offset=0;offset<32;offset+=4) sum+=mb86H_debug_u32be_get(image+offset);
    if (sum) return -EINVAL;
    if(mb86H_debug_u32be_get(image+8)!=0)
        return -EINVAL;
    mb86H_pcie_native_header(header,image,c->profile->role[c->index]);
    if(c->index) {
        rc=mb86H_pcie_prepare_selected(c);
        if(rc)return rc;
    }
    rc=read_word(c,WINDOW_BANK,&bank);if(rc)return rc;
    rc=read_word(c,BOOT_EVENT,&state);if(rc)return rc;
    rc=read_word(c,BOOT_DOORBELL,&doorbell);if(rc)return rc;
    pr_info("mb86H_pcie: chip=%u native preflight bank=%#x event=%#x doorbell=%#x bytes=%zu\n",c->index,bank,state,doorbell,size);
    if (!c->index && (bank || state || (doorbell&4))) return -EBUSY;
    rc=boot_route_snapshot(c,"rom-pre-upload");if(rc)return rc;
    if(primary_dma && !c->index) {
        u32 irq;
        pr_info("mb86H_pcie: chip=0 native upload method=DMA bytes=%zu\n",size);
        rc=read_word(c,BOOT_IRQ,&irq);
        if(rc)return rc;
        if(!(irq&4u) || (irq&~6u))return -EBUSY;
        rc=write_word(c,BOOT_IRQ,4);
        if(!rc)rc=write_word(c,BOOT_IRQ,2);
        if(!rc)rc=read_word(c,BOOT_IRQ,&irq);
        if(rc)return rc;
        if(irq&6u)return -EBUSY;
        rc=write_word(c,WINDOW_BANK,0x200);
        if(rc)return rc;
        if(!rc)rc=mb86H_pcie_boot_dma_upload(c,image,size,header);
        if(rc || c->boot_upload) {
            pr_err("mb86H_pcie: chip=0 native DMA unconfirmed; no BOOT or bank restore, physical recovery required\n");
            return rc;
        }
    } else {
        pr_info("mb86H_pcie: chip=%u native upload method=PIO bytes=%zu\n",c->index,size);
        rc=upload_native(c,image,header,size);
    }
    pr_info("mb86H_pcie: chip=%u native upload rc=%d (bank held through startup)\n",c->index,rc);
    if(rc)goto done;
    rc=write_word(c,MB86H_PCIE_COMMIT_INTERNAL,0);
    if(rc)goto done;
    submitted=true;
    rc=write_word(c,BOOT_DOORBELL,doorbell|4);
    if(!rc)rc=wait_commit(c,MB86H_PCIE_READY_COMMIT);
    if(!rc)rc=boot_route_snapshot(c,"bootstrap-ready");
    if(rc)goto done;
    for(exchange=0;exchange<2;++exchange) {
    if(exchange)++sequence;
    mb86H_debug_packet_pack(request,MB86H_DEBUG_MAGIC,sequence,
        MB86H_DEBUG_RESIDENT_DISPATCH,MB86H_RESIDENT_COMMAND_CAPABILITIES,
        0,jiffies_to_msecs(jiffies),data);
    pr_info("mb86H_pcie: chip=%u request=%*phN\n",c->index,64,request);
    for(offset=0;offset<64;offset+=2) {
        rc=write_word(c,MB86H_PCIE_PACKET_INTERNAL+offset,
                      ((u32)request[offset]<<8)|request[offset+1]);
        if(rc)goto done;
    }
    rc=write_word(c,MB86H_PCIE_COMMIT_INTERNAL,MB86H_PCIE_REQUEST_COMMIT);
    if(!rc)rc=wait_commit(c,MB86H_PCIE_RESPONSE_COMMIT);
    if(rc)goto done;
    for(offset=0;offset<64;offset+=2) {
        rc=read_word(c,MB86H_PCIE_PACKET_INTERNAL+offset,&observed);
        if(rc)goto done;
        response[offset]=observed>>8;response[offset+1]=observed;
    }
    pr_info("mb86H_pcie: chip=%u response=%*phN\n",c->index,64,response);
    if (!mb86H_debug_response_matches(response,MB86H_DEBUG_MAGIC,sequence) ||
        mb86H_debug_u32be_get(response+8)!=MB86H_DEBUG_OK ||
        mb86H_debug_u32be_get(response+16)!=MB86H_MIN_SUPPORTED_ABI ||
        mb86H_debug_u32be_get(response+20)!=0 ||
        memcmp(response+24,MB86H_FIRMWARE_IDENTITY,
               MB86H_FIRMWARE_IDENTITY_BYTES))rc=-EPROTO;
    if(!rc)pr_info("mb86H_pcie: chip=%u FW version=%.*s sequence=%#x\n",c->index,
                   MB86H_FIRMWARE_IDENTITY_BYTES,response+24,sequence);
    if(!rc)rc=boot_route_snapshot(c,exchange?"resident-caps-2":"resident-caps-1");
    if(rc)goto done;
    }
    if(!rc && native_update)rc=mb86H_pcie_hot_update(c,native_update,&sequence);
done:
    if(submitted) {
        if(!read_word(c,BOOT_DOORBELL,&observed))pr_info("mb86H_pcie: chip=%u native final doorbell=%#x\n",c->index,observed);
        if(!read_word(c,BOOT_EVENT,&observed))pr_info("mb86H_pcie: chip=%u native final event=%#x\n",c->index,observed);
        if(!read_word(c,BOOT_IRQ,&observed))pr_info("mb86H_pcie: chip=%u native final irq=%#x\n",c->index,observed);
        if(!read_word(c,0x90004,&observed))pr_info("mb86H_pcie: chip=%u native final capability=%#x\n",c->index,observed);
    }
    restore=write_word(c,WINDOW_BANK,bank);
    if(!restore) {
        restore=read_word(c,WINDOW_BANK,&observed);
        if(!restore && observed!=bank)restore=-EIO;
    }
    pr_info("mb86H_pcie: chip=%u native bank_restore=%d\n",c->index,restore);
    if(!rc)rc=restore;
    pr_info("mb86H_pcie: chip=%u native ping result=%d (no automatic replay)\n",c->index,rc);
    return rc;
}
int mb86H_pcie_boot_ping(struct pcie_chip *c)
{return boot_ping(c,native_primary_dma);}
/* Normal primary boot uses the same measured native DMA loader. Child
 * preparation/upload is unchanged and never grants it an RF capability. */
int mb86H_pcie_boot_device(struct pcie_chip *c)
{return boot_ping(c,c && !c->index && c->profile->primary_dma);}

static int readonly_exchange(void *opaque,const u8 request[64],u8 response[64])
{
    return mb86H_pcie_packet_exchange(opaque,request,response);
}
static u32 readonly_now_ms(void *opaque)
{
    (void)opaque;
    return (u32)jiffies_to_msecs(jiffies);
}
static const struct mb86H_session_ops readonly_ops={
    .exchange=readonly_exchange,.now_ms=readonly_now_ms,
};

int mb86H_pcie_resident_verify_readonly(struct pcie_chip *c)
{
    const u8 *resident;
    const u8 *build;
    u8 data[40]={0},reply[64];
    int rc;

    rc=embedded_resident(c,&resident);
    if(rc)return rc;
    build=c->resident_build_valid?c->resident_build:
        resident+MB86H_RESIDENT_BUILD_ID-MB86H_RESIDENT_BASE;
    rc=mb86H_session_exchange(&c->session,&readonly_ops,c,
        MB86H_DEBUG_PING,0,0,0,data,reply);
    if(rc)return rc;
    /* A clean shutdown makes the bootstrap writable (argument=1).  Any
     * other state means the previous resident epoch was not retired. */
    if(mb86H_debug_u32be_get(reply+8)!=MB86H_DEBUG_OK ||
       mb86H_debug_u32be_get(reply+12)!=1u ||
       mb86H_debug_u32be_get(reply+16)!=1u ||
       mb86H_debug_u32be_get(reply+20)!=MB86H_MIN_SUPPORTED_ABI)
        return -EKEYREJECTED;
    rc=mb86H_session_command(&c->session,&readonly_ops,c,
        MB86H_RESIDENT_COMMAND_CAPABILITIES,0,data,reply);
    if(rc)return rc;
    if(mb86H_debug_u32be_get(reply+8)!=MB86H_DEBUG_OK ||
       mb86H_debug_u32be_get(reply+16)!=MB86H_MIN_SUPPORTED_ABI ||
       mb86H_debug_u32be_get(reply+20) ||
       memcmp(reply+24,MB86H_FIRMWARE_IDENTITY,
              MB86H_FIRMWARE_IDENTITY_BYTES) ||
       memcmp(reply+40,build,8) || memcmp(reply+48,build,8) || reply[39]!=(c->index?0u:3u))
        return -ESTALE;
    dev_info(c->device,"PCIe resume resident verified read-only build=%*phN\n",8,build);
    return 0;
}
