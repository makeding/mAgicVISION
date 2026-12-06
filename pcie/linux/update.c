// SPDX-License-Identifier: GPL-2.0
#include <linux/firmware.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/errno.h>
#include <linux/printk.h>
#include <linux/string.h>
#include "transport.h"
#include "mb86H/protocol.h"
#include "mb86H/resident_image.h"
#include "mb86H/device_query.h"
#include "mb86H/protocol/update_handoff.h"

static int exchange(void *context,const u8 request[64],u8 response[64])
{return mb86H_pcie_packet_exchange(context,request,response);}
static u32 now_ms(void *context) {(void)context;return jiffies_to_msecs(jiffies);}
static void delay_ms(void *context,unsigned ms) {(void)context;msleep(ms);}
static void observe_update(void *context,const u8 request[64],const u8 *response,int rc)
{
    struct pcie_chip *c=context;
    if(!rc)return;
    c->command_failed=true;c->command_error=rc;
    pr_err("mb86H_pcie: chip=%u update transport=%d request=%*phN response=%*phN\n",
        c->index,rc,64,request,response?64:0,response);
}
static const struct mb86H_session_ops session_ops={
    .exchange=exchange,.observe=observe_update,.now_ms=now_ms,.delay_ms=delay_ms
};
static void mismatch(void *context,u32 address,u32 expected,u32 observed)
{
    struct pcie_chip *c=context;
    pr_err("mb86H_pcie: chip=%u update mismatch addr=%#x expected=%#x observed=%#x\n",
           c->index,address,expected,observed);
}
static int updated_identity(const u8 reply[64],const u8 *image)
{
    const u8 *build=image+MB86H_RESIDENT_BUILD_ID-MB86H_RESIDENT_BASE;
    if(mb86H_debug_u32be_get(reply+8)==MB86H_DEBUG_FATAL &&
       (int32_t)mb86H_debug_u32be_get(reply+20)<0)return (int32_t)mb86H_debug_u32be_get(reply+20);
    if(mb86H_debug_u32be_get(reply+8)!=MB86H_DEBUG_OK ||
       mb86H_debug_u32be_get(reply+16)!=MB86H_MIN_SUPPORTED_ABI ||
       mb86H_debug_u32be_get(reply+20) ||
       memcmp(reply+24,MB86H_FIRMWARE_IDENTITY,MB86H_FIRMWARE_IDENTITY_BYTES))
        return -EPROTO;
    if(memcmp(reply+40,build,8) || memcmp(reply+48,build,8))return -ESTALE;
    return 0;
}

static int bootstrap_write_ready(struct pcie_chip *c,bool *ready)
{
    u8 reply[64],data[40]={0};
    int rc=mb86H_session_exchange(&c->session,&session_ops,c,
        MB86H_DEBUG_PING,0,0,0,data,reply);
    if(rc)return rc;
    if(mb86H_debug_u32be_get(reply+8)!=MB86H_DEBUG_OK ||
       mb86H_debug_u32be_get(reply+12)!=1 ||
       mb86H_debug_u32be_get(reply+20)!=MB86H_MIN_SUPPORTED_ABI ||
       mb86H_debug_u32be_get(reply+16)>1)return -EPROTO;
    *ready=mb86H_debug_u32be_get(reply+16)==1;return 0;
}
int mb86H_pcie_prepare_update(struct pcie_chip *c)
{
    struct mb86H_source_state state;
    struct mb86H_update_handoff handoff;
    u8 reply[64],data[40]={0},old_build[8];
    u32 start;
    bool ready;
    int rc;
    if(!c || c->index>=c->profile->chips)return -EINVAL;
    if(c->command_failed)return c->command_error?c->command_error:-EIO;
    rc=bootstrap_write_ready(c,&ready);if(rc || ready)return rc;
    rc=mb86H_device_query_state(&c->session,&session_ops,c,
        c->session.request_valid?c->session.source:0,&state);
    if(rc)return rc;
    if(!(state.flags&MB86H_DEVICE_STATE_COLD_REQUIRED)) {
        rc=mb86H_session_shutdown(&c->session,&session_ops,c);
        if(rc)return rc;
    } else {
        rc=mb86H_session_command(&c->session,&session_ops,c,
            MB86H_RESIDENT_COMMAND_CAPABILITIES,0,data,reply);
        if(rc)return rc;
        if(mb86H_debug_u32be_get(reply+8)!=MB86H_DEBUG_OK ||
           mb86H_debug_u32be_get(reply+16)!=MB86H_MIN_SUPPORTED_ABI ||
           mb86H_debug_u32be_get(reply+20) ||
           memcmp(reply+24,MB86H_FIRMWARE_IDENTITY,MB86H_FIRMWARE_IDENTITY_BYTES) ||
           memcmp(reply+40,reply+48,8))return -EPROTO;
        memcpy(old_build,reply+40,8);
        start=now_ms(c);
        rc=mb86H_session_command(&c->session,&session_ops,c,
            MB86H_RESIDENT_COMMAND_UPDATE_PREPARE,0,data,reply);
        while(!rc) {
            u32 operation=mb86H_debug_u32be_get(reply+8);
            int result=(s32)mb86H_debug_u32be_get(reply+20);
            if(operation!=MB86H_DEBUG_OK)return result<0?result:-EPROTO;
            if(result<0)return result;
            if(mb86H_debug_u32be_get(reply+12)!=MB86H_RESIDENT_COMMAND_UPDATE_PREPARE ||
               (result!=0 && result!=MB86H_FE_WAIT))return -EPROTO;
            if(!result && mb86H_debug_u32be_get(reply+16)==1) {
                if(!mb86H_update_handoff_decode(reply+24,&handoff) ||
                   handoff.role!=(c->index?1:2) ||
                   memcmp(reply+56,old_build,8))return -ESTALE;
                break;
            }
            if((u32)(now_ms(c)-start)>MB86H_INIT_TIMEOUT_MS)return -ETIMEDOUT;
            delay_ms(c,1);
            rc=mb86H_session_command(&c->session,&session_ops,c,
                MB86H_RESIDENT_COMMAND_SERVICE,0,data,reply);
        }
        if(rc)return rc;
    }
    rc=bootstrap_write_ready(c,&ready);
    return rc?rc:ready?0:-EBUSY;
}

int mb86H_pcie_hot_update_image(struct pcie_chip *c,const u8 *image,size_t bytes,u32 *sequence)
{
    struct mb86H_resident_image_ops ops;
    u8 reply[64],data[40]={0};
    const char *stage="validate";
    int rc;
    if(!c || !image || !sequence || c->index>=c->profile->chips)return -EINVAL;
    if(bytes!=MB86H_RESIDENT_BYTES)return -EINVAL;
    rc=mb86H_resident_image_validate(image);if(rc)return rc;
    ops=(struct mb86H_resident_image_ops){.session=&c->session,
        .session_ops=&session_ops,.mismatch=mismatch};
    c->session.sequence=*sequence;
    stage="prepare";rc=mb86H_pcie_prepare_update(c);if(rc)goto out;
    stage="shared-image-program";
    rc=mb86H_resident_image_program(&ops,c,image);if(rc)goto out;
    stage="new-code-caps";
    rc=mb86H_session_command(&c->session,&session_ops,c,
        MB86H_RESIDENT_COMMAND_CAPABILITIES,0,data,reply);
    if(!rc)rc=updated_identity(reply,image);
    if(!rc) {
        memcpy(c->resident_build,reply+40,8);c->resident_build_valid=true;
        pr_info("mb86H_pcie: chip=%u updated running build=%*phN\n",c->index,8,reply+40);
    }
out:
    *sequence=c->session.sequence;
    if(rc && (rc==-ETIMEDOUT || rc==-EIO || rc==-ENODEV)) {
        c->command_failed=true;c->command_error=rc;
    }
    pr_info("mb86H_pcie: chip=%u common update stage=%s result=%d (no replay)\n",c->index,stage,rc);
    return rc;
}

int mb86H_pcie_hot_update(struct pcie_chip *c,const char *name,u32 *sequence)
{
    const struct firmware *fw;
    int rc;
    if(!c || !sequence || c->index>=c->profile->chips)return -EINVAL;
    rc=request_firmware_direct(&fw,name,c->device);if(rc)return rc;
    rc=mb86H_pcie_hot_update_image(c,fw->data,fw->size,sequence);
    release_firmware(fw);return rc;
}
