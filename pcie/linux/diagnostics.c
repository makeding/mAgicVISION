// SPDX-License-Identifier: GPL-2.0
#include <linux/version.h>
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 9, 0)
#include <linux/hex.h>
#endif
#include <linux/completion.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "mb86H/protocol.h"
#include "mb86H/pcie/receive.h"
#include "mb86H/regs.h"
#include "capture.h"
#include "diagnostics.h"
#include "../../device/gv_mvp_xsw/pci.h"

static bool native_ping;
static bool persistent_batches;
static DEFINE_MUTEX(persistent_lock);
static struct mb86H_pcie_diagnostics *persistent_context;
static u64 persistent_capture_generation;
static bool persistent_fenced;
static unsigned int persistent_boots,persistent_count;
static int persistent_result;
module_param(persistent_batches,bool,0400);
MODULE_PARM_DESC(persistent_batches,"Explicit single-bound-owner runtime diagnostics; see persistent-batch.md");
static bool stock_idle_inspect;
module_param(stock_idle_inspect,bool,0400);
MODULE_PARM_DESC(stock_idle_inspect,"One explicit primary stock609 idle boot and snapshots; cold boot only, physical recovery required");
static char *native_debug;
module_param(native_debug,charp,0400);
MODULE_PARM_DESC(native_debug,"One existing debug or semantic packet as 128 hex digits; semantic clock supplied by host; no replay");
static char *native_debug_batch;
module_param(native_debug_batch,charp,0400);
MODULE_PARM_DESC(native_debug_batch,"Firmware file of consecutive existing 64-byte debug packets; bounded, stop on first error, no replay");
static bool attach_input_dump;
module_param(attach_input_dump,bool,0400);
MODULE_PARM_DESC(attach_input_dump,"Read an already-stopped chip0 INPUT_PROBE sample; no capture, DMA, tune, or stream start");
static unsigned int attach_receive_probe_bytes;
static char *attach_receive_observe;
module_param(attach_receive_observe,charp,0400);
MODULE_PARM_DESC(attach_receive_observe,"Read-only debug batch after probe wait and before stop; no command replay");
module_param_named(attach_receive_probe,attach_receive_probe_bytes,uint,0400);
MODULE_PARM_DESC(attach_receive_probe,"One bounded chip0 DMA receive; optional native_debug_batch runs once after arm; no automatic tune or continuous stream");
static unsigned int attach_sniff_bytes;
module_param_named(attach_sniff,attach_sniff_bytes,uint,0400);
MODULE_PARM_DESC(attach_sniff,"Bounded four-channel XSW RX sniff; arms all channels before one native_debug_batch");
static unsigned int sniff_timeout_ms=2000;
module_param(sniff_timeout_ms,uint,0400);
MODULE_PARM_DESC(sniff_timeout_ms,"attach_sniff observation time in milliseconds (1..10000, default 2000)");
static char *attach_update;
module_param(attach_update,charp,0400);
MODULE_PARM_DESC(attach_update,"Update an existing resident/stub from firmware file without native boot");
static unsigned int attach_update_chip;
module_param(attach_update_chip,uint,0400);
MODULE_PARM_DESC(attach_update_chip,"Explicit existing resident update target: chip0 or chip1");
module_param(native_ping, bool, 0400);
MODULE_PARM_DESC(native_ping, "Explicit selected-chip own-resident upload/version attempt");
static unsigned int native_ping_chip;
module_param(native_ping_chip, uint, 0400);
MODULE_PARM_DESC(native_ping_chip, "Native PING target: 0 (direct) or 1 (windowed); requires native_ping=1");
static bool inspect_boot;
static bool inspect_native;
module_param(inspect_native, bool, 0400);
MODULE_PARM_DESC(inspect_native, "Read selected-chip native status without upload or start");
module_param(inspect_boot, bool, 0400);
MODULE_PARM_DESC(inspect_boot, "Read fixed boot signature candidates without starting firmware");

struct pcie_attach_receive_probe {
    struct completion done;
    struct pcie_chip *chip;
    size_t expected;
    int callback_rc;
};

static int attach_receive_callback(void *opaque,int rc,const u8 *data,size_t bytes)
{
    struct pcie_attach_receive_probe *probe=opaque;
    if(!rc && (!data || bytes!=probe->expected))rc=-EMSGSIZE;
    probe->callback_rc=rc;
    complete(&probe->done);
    /* This probe accepts one completion only; never resubmit from receive.c. */
    return 1;
}

static int pcie_attach_receive_probe(struct pcie_chip *chip,size_t bytes,
                                     bool *retained,const char *batch,
                                     const char *observer,bool *uncertain)
{
    struct pcie_attach_receive_probe probe;
    u8 *buffer;
    void *handle=NULL;
    unsigned long waited;
    bool armed;
    int rc,stop_rc=0,trigger_rc=0,observe_rc=0;

    *retained=false;*uncertain=false;
    if(!chip || chip->index || bytes<4 || bytes>65536 || (bytes&3))return -EINVAL;
    buffer=kzalloc(bytes,GFP_KERNEL);
    if(!buffer)return -ENOMEM;
    init_completion(&probe.done);
    probe.chip=chip;probe.expected=bytes;probe.callback_rc=-ETIMEDOUT;
    rc=mb86H_pcie_receive_probe_start(chip,buffer,bytes,
                                      attach_receive_callback,&probe,&handle);
    armed=!rc;
    if(!rc && batch) {
        dev_info(chip->device,"receive-probe chip=0 armed-before-debug-batch bytes=%zu\n",bytes);
        trigger_rc=mb86H_pcie_debug_batch(chip,batch);
        dev_info(chip->device,"receive-probe chip=0 trigger_rc=%d (no replay)\n",trigger_rc);
    }
    if(!rc && !trigger_rc) {
        waited=wait_for_completion_timeout(&probe.done,msecs_to_jiffies(2000));
        rc=waited?probe.callback_rc:-ETIMEDOUT;
    }
    if(trigger_rc)rc=trigger_rc;
    if(armed && handle && !trigger_rc && observer) {
        dev_info(chip->device,"receive-probe chip=0 observe-before-stop begin\n");
        observe_rc=mb86H_pcie_debug_read_batch(chip,observer);
        dev_info(chip->device,"receive-probe chip=0 observe-before-stop result=%d\n",observe_rc);
    }
    if(handle)stop_rc=mb86H_pcie_receive_probe_stop(chip,handle,bytes);
    dev_info(chip->device,"receive-probe chip=0 bytes=%zu rc=%d stop_rc=%d\n",
             bytes,rc,stop_rc);
    *uncertain=stop_rc || (trigger_rc && trigger_rc!=-EREMOTEIO) ||
               (observe_rc && observe_rc!=-EREMOTEIO);
    if(stop_rc) {
        /* receive.c still owns buffer and coherent DMA after failed stop. */
        chip->probe_buffer=buffer;*retained=true;return 0;
    }
    kfree(buffer);
    return rc;
}

static bool persistent_name(const char *name)
{
    size_t i,n=strlen(name);
    if(!n || n>63 || !strcmp(name,".") || !strcmp(name,".."))return false;
    for(i=0;i<n;++i)
        if(!((name[i]>='a' && name[i]<='z') || (name[i]>='A' && name[i]<='Z') ||
             (name[i]>='0' && name[i]<='9') || strchr("_.-",name[i])))return false;
    return true;
}

static bool capture_raw_allowed(const u8 packet[MB86H_DEBUG_PACKET_SIZE],
                                unsigned chip,bool capture_active,
                                bool any_capture_active)
{
    u32 command;
    if(mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_MAGIC_OFFSET)!=MB86H_DEBUG_MAGIC ||
       mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_OPERATION_OFFSET)!=
           MB86H_DEBUG_RESIDENT_DISPATCH)return false;
    command=mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_ADDRESS_OFFSET);
    if(command==MB86H_PCIE_COMMAND_SECONDARY &&
       (mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_ARGUMENT_OFFSET)==MB86H_PCIE_SECONDARY_BRIDGE_STOP ||
        mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_ARGUMENT_OFFSET)==MB86H_PCIE_SECONDARY_BRIDGE_STATUS))
        return true; /* Existing owner: explicit quiescence and observation only. */
    if(command==MB86H_PCIE_COMMAND_SECONDARY && chip==0) {
        u32 action=mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_ARGUMENT_OFFSET);
        if(action==MB86H_PCIE_SECONDARY_RF_STATUS)return true;
        if(action==MB86H_PCIE_SECONDARY_RF_STOP && !any_capture_active)return true;
    }
    if(command==MB86H_RESIDENT_COMMAND_INPUT_PROBE) {
        u32 action=mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_ARGUMENT_OFFSET);
        /* Existing child owner: typed read/stop or retained publication.
         * START and parent input operations remain fenced during RX. */
        return chip==1 && (action==1 || action==2 || action==4);
    }
    if(command==MB86H_PCIE_COMMAND_CHILD_STREAM && chip==1) {
        u32 action=mb86H_debug_u32be_get(packet+MB86H_DEBUG_PACKET_ARGUMENT_OFFSET);
        unsigned i;
        for(i=0;i<MB86H_DEBUG_PACKET_DATA_SIZE;++i)
            if(packet[MB86H_DEBUG_PACKET_DATA_OFFSET+i])return false;
        return action==MB86H_PCIE_CHILD_STREAM_STATUS ||
               (action==MB86H_PCIE_CHILD_STREAM_STOP && !capture_active);
    }
    return command==MB86H_RESIDENT_COMMAND_STREAM_WINDOW ||
           command==MB86H_RESIDENT_COMMAND_SERVICE ||
           command==MB86H_RESIDENT_COMMAND_STATUS ||
           command==MB86H_RESIDENT_COMMAND_DEVICE_QUERY ||
           command==MB86H_RESIDENT_COMMAND_STOP ||
           command==MB86H_RESIDENT_COMMAND_SHUTDOWN;
}

static int persistent_set(const char *value,const struct kernel_param *kp)
{
    char text[256],*cursor,*word,*tokens[7];
    u8 raw_packet[MB86H_DEBUG_PACKET_SIZE];
    unsigned int n=0,chip=0,bytes=0,capacity=0;
    bool retained=false,uncertain=false,receive=false,role2=false,sniff=false,v2=false;
    bool capture_active=false,any_capture_active=false;
    bool capture_start=false,capture_stop=false,capture_consume=false;
    u64 consume_generation=0,consume_end=0;
    struct mb86H_pcie_diagnostics *context;
    struct mb86H_pcie_capture *capture=NULL;
    u16 command=0;
    int rc;
    (void)kp;
    if(!persistent_batches)return -EOPNOTSUPP;
    if(strnlen(value,sizeof(text))>=sizeof(text))return -E2BIG;
    strscpy(text,value,sizeof(text));cursor=strim(text);
    while((word=strsep(&cursor," \t\r\n"))) {
        if(!*word)continue;
        if(n==ARRAY_SIZE(tokens))return -EINVAL;
        tokens[n++]=word;
    }
    if(n>=3 && !strcmp(tokens[0],"v2")) {
        if(strcmp(tokens[1],"0") && strcmp(tokens[1],"1"))return -EINVAL;
        chip=tokens[1][0]-'0';v2=true;tokens[0]="v1";
        memmove(tokens+1,tokens+2,(n-2)*sizeof(*tokens));n-=1;
    } else if(n<2 || strcmp(tokens[0],"v1"))return -EINVAL;
    if(!strcmp(tokens[1],"boot")) {
        if(v2)return -EINVAL;
        if(n!=3 || (strcmp(tokens[2],"0") && strcmp(tokens[2],"1")))return -EINVAL;
        chip=tokens[2][0]-'0';
    } else if(!strcmp(tokens[1],"raw")) {
        if(n!=3 || strlen(tokens[2])!=128 ||
           hex2bin(raw_packet,tokens[2],sizeof(raw_packet)))return -EINVAL;
    } else if(!strcmp(tokens[1],"capture-start")) {
        if(n!=4 || kstrtouint(tokens[2],10,&bytes) ||
           kstrtouint(tokens[3],10,&capacity) || bytes<4 ||
           bytes>MB86H_PCIE_RECEIVE_MAX_BYTES || (bytes&3) || capacity<bytes ||
           capacity>MB86H_PCIE_CAPTURE_MAX_BYTES || (capacity%bytes))return -EINVAL;
        capture_start=true;
    } else if(!strcmp(tokens[1],"capture-stop")) {
        if(n!=2)return -EINVAL;
        capture_stop=true;
    } else if(!strcmp(tokens[1],"capture-consume")) {
        if(n!=4 || kstrtou64(tokens[2],10,&consume_generation) ||
           kstrtou64(tokens[3],10,&consume_end))return -EINVAL;
        capture_consume=true;
    } else if(!strcmp(tokens[1],"batch") || !strcmp(tokens[1],"role2") ||
              !strcmp(tokens[1],"sniff")) {
        if(n!=5 || !persistent_name(tokens[2]) || kstrtouint(tokens[3],10,&bytes) ||
           bytes>65536 || (bytes&3))return -EINVAL;
        receive=bytes!=0;
        role2=!strcmp(tokens[1],"role2");
        sniff=!strcmp(tokens[1],"sniff");
        if((role2 || sniff) && !receive)return -EINVAL;
        if(receive ? !persistent_name(tokens[4]) : strcmp(tokens[4],"-"))return -EINVAL;
    } else return -EINVAL;
    if(v2 && strcmp(tokens[1],"raw") && strcmp(tokens[1],"capture-start") &&
       strcmp(tokens[1],"capture-stop") && strcmp(tokens[1],"capture-consume") && !sniff)
        return -EINVAL;
    if(v2 && sniff && (!receive || strcmp(tokens[4],"-")))return -EINVAL;
    if(!try_module_get(THIS_MODULE))return -ENODEV;
    mutex_lock(&persistent_lock);
    context=persistent_context;
    if(!context || *context->removing) {rc=-ENODEV;goto out;}
    capture=context->chip[chip].capture;
    if(persistent_fenced && !capture_stop) {rc=-EBUSY;goto out;}
    if(capture && !capture_stop) {
        struct mb86H_pcie_capture_status status;
        mb86H_pcie_capture_status(capture,&status);
        capture_active=status.active;
        if(status.first_error && (capture_start || capture_consume ||
           (!strcmp(tokens[1],"raw") &&
            mb86H_debug_u32be_get(raw_packet+MB86H_DEBUG_PACKET_ADDRESS_OFFSET)==
                MB86H_RESIDENT_COMMAND_STREAM_WINDOW))) {rc=-EBUSY;goto out;}
    }
    if(context->chip[1-chip].capture) {
        struct mb86H_pcie_capture_status peer_status;
        mb86H_pcie_capture_status(context->chip[1-chip].capture,&peer_status);
        any_capture_active=capture_active || peer_status.active;
    } else any_capture_active=capture_active;
    if((context->chip[0].capture || context->chip[1].capture) &&
       !capture_start && !capture_stop && !capture_consume) {
        if(!strcmp(tokens[1],"batch")) {
            if(receive) {rc=-EBUSY;goto out;}
        } else if(strcmp(tokens[1],"raw") ||
                  !capture_raw_allowed(raw_packet,chip,capture_active,
                                       any_capture_active)) {
            rc=-EBUSY;goto out;
        }
    }
    rc=pci_read_config_word(context->pdev,PCI_COMMAND,&command);
    if(rc || command==0xffff || (command&6)!=6) {
        rc=-ENODEV;persistent_fenced=true;goto out;
    }
    dev_info(&context->pdev->dev,"persistent-control count=%u kind=%s PCI_COMMAND=%#x\n",
             ++persistent_count,tokens[1],command);
    if(capture_start) {
        if(persistent_capture_generation==~0ULL){rc=-EOVERFLOW;goto record;}
        if(capture) {
            struct mb86H_pcie_capture_status status;
            mb86H_pcie_capture_status(capture,&status);
            if(!status.stop_confirmed) {rc=-EBUSY;goto record;}
            mb86H_pcie_capture_cleanup(capture);context->chip[chip].capture=NULL;
        }
        rc=mb86H_pcie_capture_start_diagnostic(&context->chip[chip],bytes,capacity,
                                     ++persistent_capture_generation,&capture);
        if(capture)context->chip[chip].capture=capture;
        retained=rc && capture;uncertain=retained;
    } else if(capture_stop) {
        if(!capture) {rc=-ENOENT;goto record;}
        rc=mb86H_pcie_capture_stop(capture);retained=rc!=0;uncertain=retained;
    } else if(capture_consume) {
        if(!capture) {rc=-ENOENT;goto record;}
        rc=mb86H_pcie_capture_consume(capture,consume_generation,consume_end);
    } else if(!strcmp(tokens[1],"boot")) {
        if(persistent_boots&BIT(chip)) {rc=-EALREADY;goto out;}
        persistent_boots|=BIT(chip);rc=mb86H_pcie_boot_ping(&context->chip[chip]);
        uncertain=rc!=0;
    } else if(!strcmp(tokens[1],"raw")) {
        rc=mb86H_pcie_debug(&context->chip[chip],tokens[2]);
        uncertain=rc && rc!=-EREMOTEIO;
    } else if(receive) {
        if(v2 && sniff) {
            rc=mb86H_pcie_sniff(context->chip,context->chip_count,bytes,100,
                                 tokens[2],chip,&retained);
            uncertain=rc && rc!=-EREMOTEIO;
        } else rc=sniff?mb86H_pcie_sniff_primary(context->chip,bytes,tokens[2],tokens[4],&retained,&uncertain):
            role2?mb86H_pcie_role2_probe(&context->chip[0],bytes,tokens[2],tokens[4],&retained,&uncertain):
            pcie_attach_receive_probe(&context->chip[0],bytes,&retained,tokens[2],tokens[4],&uncertain);
    } else {
        rc=mb86H_pcie_debug_batch(&context->chip[0],tokens[2]);
        uncertain=rc && rc!=-EREMOTEIO;
    }
record:
    persistent_result=rc;
    persistent_fenced=persistent_fenced || retained || uncertain;
    dev_info(&context->pdev->dev,"persistent-control result=%d fenced=%u retained=%u\n",
             rc,persistent_fenced,retained);
    if(receive && rc==-ETIMEDOUT && !persistent_fenced)rc=0;
out:
    mutex_unlock(&persistent_lock);
    module_put(THIS_MODULE);
    return rc;
}

static int persistent_get(char *buffer,const struct kernel_param *kp)
{
    struct mb86H_pcie_diagnostics *context;
    struct mb86H_pcie_capture_status capture,chip1_capture;
    u16 command=0;
    int n;
    (void)kp;
    mutex_lock(&persistent_lock);context=persistent_context;
    if(context && pci_read_config_word(context->pdev,PCI_COMMAND,&command))command=0;
    mb86H_pcie_capture_status(context?context->chip[0].capture:NULL,&capture);
    mb86H_pcie_capture_status(context?context->chip[1].capture:NULL,&chip1_capture);
    n=scnprintf(buffer,PAGE_SIZE,"v1 bound=%u fenced=%u pci=%s command=%#x boots=%u count=%u result=%d capture=%u capture_active=%u capture_completed=%u capture_stop_confirmed=%u capture_generation=%llu capture_block=%zu capture_capacity=%zu capture_bytes=%llu capture_consumed=%llu capture_retained=%zu capture_free=%zu capture_blocks=%llu capture_armed=%llu capture_error=%d capture_start=%d capture_stop=%d chip1_capture=%u chip1_capture_active=%u chip1_capture_completed=%u chip1_capture_stop_confirmed=%u chip1_capture_generation=%llu chip1_capture_block=%zu chip1_capture_capacity=%zu chip1_capture_bytes=%llu chip1_capture_consumed=%llu chip1_capture_retained=%zu chip1_capture_free=%zu chip1_capture_blocks=%llu chip1_capture_armed=%llu chip1_capture_error=%d chip1_capture_start=%d chip1_capture_stop=%d\n",
        !!context,persistent_fenced,context?pci_name(context->pdev):"none",command,
        persistent_boots,persistent_count,persistent_result,
        !!(context&&context->chip[0].capture),capture.active,capture.completed,
        capture.stop_confirmed,(unsigned long long)capture.generation,
        capture.block_bytes,capture.capacity_bytes,(unsigned long long)capture.bytes,
        (unsigned long long)capture.consumed,capture.retained,capture.free_bytes,
        (unsigned long long)capture.blocks,(unsigned long long)capture.armed,
        capture.first_error,capture.start_status,capture.stop_status,
        !!(context&&context->chip[1].capture),chip1_capture.active,
        chip1_capture.completed,chip1_capture.stop_confirmed,
        (unsigned long long)chip1_capture.generation,chip1_capture.block_bytes,
        chip1_capture.capacity_bytes,(unsigned long long)chip1_capture.bytes,
        (unsigned long long)chip1_capture.consumed,chip1_capture.retained,
        chip1_capture.free_bytes,(unsigned long long)chip1_capture.blocks,
        (unsigned long long)chip1_capture.armed,chip1_capture.first_error,
        chip1_capture.start_status,chip1_capture.stop_status);
    mutex_unlock(&persistent_lock);
    return n;
}
static const struct kernel_param_ops persistent_ops={.set=persistent_set,.get=persistent_get};
module_param_cb(persistent_control,&persistent_ops,NULL,0600);

static int pcie_inspect_boot(struct mb86H_pcie_diagnostics *context)
{
    static const u32 status[]={0x90000,0x90004,MB86H_REG_BOOT_STATE};
    static const u32 signature[]={0xe0000,0xe9a10};
    unsigned int chip,group,word;
    struct mb86H_pcie_access_result result;
    u32 value;
    int rc;
    for(chip=0;chip<context->chip_count;++chip) {
        for(group=0;group<ARRAY_SIZE(status);++group) {
            rc=mb86H_pcie_chip_read(&context->chip[chip],status[group],&value,&result);
            dev_info(&context->pdev->dev,
                "boot-read chip=%u internal=%#x raw=%#x rc=%d access=%d restore=%d\n",
                chip,status[group],rc?0:value,rc,result.access_error,result.restore_error);
            if(rc)return rc;
        }
        for(group=0;group<ARRAY_SIZE(signature);++group)
            for(word=0;word<8;++word) {
                u32 address=signature[group]+word*2;
                rc=mb86H_pcie_chip_read(&context->chip[chip],address,&value,&result);
                dev_info(&context->pdev->dev,
                    "boot-read chip=%u internal=%#x raw=%#x rc=%d access=%d restore=%d\n",
                    chip,address,rc?0:value,rc,result.access_error,result.restore_error);
                if(rc)return rc;
            }
    }
    return 0;
}

int mb86H_pcie_diagnostics_validate(void)
{
    if(attach_update_chip>=GV_MVP_XSW_CHIPS || (attach_update_chip && !attach_update))
        return -EINVAL;
    if(native_ping_chip>=GV_MVP_XSW_CHIPS)return -EINVAL;
    if(mb86H_pcie_primary_dma_requested() && !persistent_batches)return -EINVAL;
    if(persistent_batches && (native_ping || native_ping_chip || stock_idle_inspect ||
       native_debug || native_debug_batch || inspect_boot || inspect_native ||
       attach_update || attach_input_dump || attach_receive_probe_bytes ||
       attach_receive_observe || attach_sniff_bytes))return -EINVAL;
    if(stock_idle_inspect && (native_ping || native_ping_chip || native_debug ||
       native_debug_batch || inspect_boot || inspect_native || attach_update ||
       attach_input_dump || attach_receive_probe_bytes || attach_receive_observe ||
       attach_sniff_bytes))return -EINVAL;
    if(attach_receive_observe && (!attach_receive_probe_bytes || !native_debug_batch ||
       attach_sniff_bytes || native_ping_chip))return -EINVAL;
    if(native_debug_batch && (native_debug || native_ping || inspect_native ||
       inspect_boot || attach_update || attach_input_dump))return -EINVAL;
    if(attach_sniff_bytes && (!native_debug_batch || attach_receive_probe_bytes ||
       native_debug || native_ping || inspect_native || inspect_boot || attach_update ||
       attach_input_dump))return -EINVAL;
    if(attach_sniff_bytes && (attach_sniff_bytes<4 || attach_sniff_bytes>65536 ||
       (attach_sniff_bytes&3) || !sniff_timeout_ms || sniff_timeout_ms>10000))return -EINVAL;
    if(native_debug && (native_ping || inspect_native || inspect_boot || attach_update ||
       attach_input_dump || attach_receive_probe_bytes))return -EINVAL;
    if(inspect_native && (native_ping || inspect_boot))return -EINVAL;
    if(attach_update && (native_ping || inspect_native || inspect_boot || native_ping_chip ||
       attach_input_dump || attach_receive_probe_bytes))return -EINVAL;
    if(attach_input_dump && (native_ping || inspect_native || inspect_boot ||
       native_ping_chip || attach_receive_probe_bytes))return -EINVAL;
    if(attach_receive_probe_bytes && (native_ping || native_debug || inspect_native ||
       inspect_boot || attach_update || attach_input_dump || native_ping_chip))return -EINVAL;
    return 0;
}

bool mb86H_pcie_diagnostics_requested(void)
{
    return persistent_batches || stock_idle_inspect || native_ping || native_ping_chip ||
        native_debug || native_debug_batch || inspect_boot || inspect_native || attach_update ||
        attach_input_dump || attach_receive_probe_bytes || attach_receive_observe ||
        attach_sniff_bytes || mb86H_pcie_boot_diagnostics_requested();
}

bool mb86H_pcie_diagnostics_needs_master(void)
{return persistent_batches;}

int mb86H_pcie_diagnostics_run(struct mb86H_pcie_diagnostics *context,bool *retained)
{
    int rc;
    if(!context || !retained || !context->pdev || !context->bar0 ||
       !context->chip || !context->chip_count || !context->removing)
        return -EINVAL;
    if(native_ping_chip>=context->chip_count || attach_update_chip>=context->chip_count)
        return -EINVAL;
    *retained=false;
    if(stock_idle_inspect) {
        rc=mb86H_pcie_stock_idle_inspect(&context->chip[0]);
        if(context->chip[0].boot_upload) {
            *retained=true;
            dev_err(&context->pdev->dev,
                "stock-idle DMA unconfirmed; buffer, board and module retained for physical recovery\n");
            return 0;
        }
        if(rc)return rc;
    }
    if(inspect_boot) {rc=pcie_inspect_boot(context);if(rc)return rc;}
    if(inspect_native) {
        dev_info(&context->pdev->dev,"native BAR0 offset=0x28 width=32 value=%#x\n",
                 readl(context->bar0+0x28));
        rc=mb86H_pcie_boot_inspect(&context->chip[native_ping_chip]);if(rc)return rc;
    }
    if(native_ping) {rc=mb86H_pcie_boot_ping(&context->chip[native_ping_chip]);if(rc)return rc;}
    if(native_debug) {rc=mb86H_pcie_debug(&context->chip[native_ping_chip],native_debug);if(rc)return rc;}
    if(native_debug_batch && !attach_receive_probe_bytes && !attach_sniff_bytes) {
        rc=mb86H_pcie_debug_batch(&context->chip[native_ping_chip],native_debug_batch);
        if(rc)return rc;
    }
    if(attach_input_dump) {rc=mb86H_pcie_input_dump(&context->chip[0]);if(rc)return rc;}
    if(attach_receive_probe_bytes) {
        bool uncertain;
        rc=pcie_attach_receive_probe(&context->chip[0],attach_receive_probe_bytes,
                                     retained,native_debug_batch,attach_receive_observe,&uncertain);
        if(*retained) {
            dev_err(&context->pdev->dev,"receive-probe stop unconfirmed; board and DMA retained\n");
            return 0;
        }
        if(rc)return rc;
    }
    if(attach_sniff_bytes) {
        rc=mb86H_pcie_sniff(&context->chip[0],context->chip_count,
                            attach_sniff_bytes,sniff_timeout_ms,native_debug_batch,
                            native_ping_chip,retained);
        if(*retained)return 0;
        if(rc)return rc;
    }
    if(attach_update) {
        u32 sequence=(u32)jiffies;
        rc=mb86H_pcie_hot_update(&context->chip[attach_update_chip],attach_update,&sequence);
        if(rc)return rc;
    }
    return 0;
}

int mb86H_pcie_diagnostics_bind(struct mb86H_pcie_diagnostics *context)
{
    int rc=0;
    if(!persistent_batches)return 0;
    mutex_lock(&persistent_lock);
    if(persistent_context)rc=-EBUSY;
    else {
        persistent_context=context;persistent_fenced=false;
        persistent_boots=persistent_count=0;persistent_result=0;
    }
    mutex_unlock(&persistent_lock);
    return rc;
}

void mb86H_pcie_diagnostics_unbind(struct mb86H_pcie_diagnostics *context)
{
    mutex_lock(&persistent_lock);
    if(persistent_context==context)persistent_context=NULL;
    mutex_unlock(&persistent_lock);
}
