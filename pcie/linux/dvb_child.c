// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include "transport.h"
#include "dvb.h"
#include "../../linux/dvb.h"
#include "../../device/gv_mvp_xsw/pci.h"
#include "mb86H/device_query.h"
#include "mb86H/pcie/receive.h"
#include "mb86H/pcie/xsw_control.h"

#define CHILD_NATIVE_RECORDS 20u

/* Enable only for a matching hardware-accepted FW/kmod pair. The code has no
 * effect on the established primary DVB adapter while this is false. */

static bool trace_child_start;
module_param(trace_child_start,bool,0400);
MODULE_PARM_DESC(trace_child_start,"Record one OUT2 pre-grant RX/RF/input snapshot");

struct mb86H_pcie_child_dvb;
struct child_endpoint {
    struct mb86H_pcie_child_dvb *owner;
    struct pcie_chip *chip;
};
struct mb86H_pcie_child_dvb {
    struct pcie_chip *parent,*child;
    struct child_endpoint parent_endpoint,child_endpoint;
    /* This session belongs only to the OUT2 parent-control route.  It must
     * never borrow or shut down the primary DVB session. */
    struct mb86H_session parent_control_session;
    struct mb86H_dvb *dvb;
    struct delayed_work work;
    struct mb86H_dvb_caps caps[MB86H_CHANNEL_COUNT];
    u8 *buffer;
    void *receiver;
    atomic64_t completed;
    atomic_t receive_error;
    u32 generation,window_sequence,frequency_khz;
    unsigned window_records;
    size_t bytes;
    unsigned long status_due;
    unsigned source;
    bool tuned,streaming,stopping,halting,command_failed,cold_required,suspended,handoff_owned;
    bool retained_reference;
    bool autonomous,receive_timeout_drained,error_reporting;
    bool parent_port_started,child_port_started,child_capture_started;
    int error,halt_error;
};

static u32 child_now(void *opaque)
{(void)opaque;return (u32)jiffies_to_msecs(jiffies);}
static void child_delay(void *opaque,unsigned ms)
{
    struct child_endpoint *ep=opaque;
    /* The board lock serializes one MMIO/packet exchange.  Do not hold it
     * through a firmware poll delay: OUT1 must be able to service RX0. */
    mutex_unlock(ep->owner->child->control_lock);
    msleep(ms);
    mutex_lock(ep->owner->child->control_lock);
}
static void child_poll_yield(struct mb86H_pcie_child_dvb *d,unsigned ms)
{
    mutex_unlock(d->child->control_lock);
    msleep(ms);
    mutex_lock(d->child->control_lock);
}
static int child_exchange(void *opaque,const u8 request[64],u8 response[64])
{
    struct child_endpoint *ep=opaque;
    int rc;
    if(ep->owner->command_failed || ep->chip->command_failed)
        return ep->chip->command_error?ep->chip->command_error:
            ep->owner->error?ep->owner->error:-EIO;
    rc=mb86H_pcie_transport_ops.exchange(ep->chip,request,response);
    if(rc) {
        ep->owner->command_failed=ep->chip->command_failed=true;
        ep->chip->command_error=rc;
        if(!ep->owner->error)ep->owner->error=rc;
    }
    return rc;
}
static void child_observe(void *opaque,const u8 request[64],const u8 *response,int rc)
{
    struct child_endpoint *ep=opaque;
    u32 command=mb86H_debug_u32be_get(request+12);
    if(rc || command==MB86H_RESIDENT_COMMAND_STREAM_WINDOW ||
       (response && mb86H_debug_u32be_get(response+8)!=MB86H_DEBUG_OK))
        dev_info(ep->chip->device,"XSW child command chip=%u address=%#x transport=%d request=%*phN response=%*phN\n",
                ep->chip->index,command,rc,
                64,request,response?64:0,response);
}
static const struct mb86H_session_ops child_session_ops={
    .exchange=child_exchange,.observe=child_observe,
    .now_ms=child_now,.delay_ms=child_delay,
};
int mb86H_pcie_child_observe_stream(struct pcie_chip *chip,unsigned page,unsigned offset,u8 response[64])
{
    struct mb86H_pcie_child_dvb *d=chip?chip->child_dvb:NULL;
    u8 data[40]={0};
    if(!d || !response || (page && page!=6 && page!=11 &&
                          page!=MB86H_XSW_STATUS_PAGE_SOURCE_DIGEST &&
                          page!=MB86H_XSW_STATUS_PAGE_INPUT_ERROR &&
                          page!=MB86H_XSW_STATUS_PAGE_INPUT_ROUTING))return -EINVAL;
    if(offset && (page!=MB86H_XSW_STATUS_PAGE_INPUT_ERROR || offset!=32))return -EINVAL;
    if(d->halting || d->suspended)return -EBUSY;
    if(d->command_failed || chip->command_failed)
        return chip->command_error?chip->command_error:d->error?d->error:-EIO;
    if(!page)data[0]=MB86H_DEVICE_QUERY_STATE;
    else if(page==MB86H_XSW_STATUS_PAGE_INPUT_ERROR)mb86H_debug_u32be_put(data,offset);
    return mb86H_session_command(&chip->session,&child_session_ops,&d->child_endpoint,
        page?MB86H_RESIDENT_COMMAND_STATUS:MB86H_RESIDENT_COMMAND_DEVICE_QUERY,
        page?page:MB86H_DEVICE_QUERY_STATE,
        !page || page==MB86H_XSW_STATUS_PAGE_INPUT_ERROR?data:NULL,response);
}
static int child_set_window(struct mb86H_pcie_child_dvb *d,
                             const struct mb86H_source_descriptor source[MB86H_CHANNEL_COUNT])
{
    unsigned records=source[0].window_records;
    size_t bytes;
    u8 *buffer;
    if(!records || records%CHILD_NATIVE_RECORDS ||
       records>MB86H_PCIE_RECEIVE_MAX_BYTES/MB86H_TS_PACKET_BYTES)return -EPROTO;
    for(unsigned i=0;i<MB86H_CHANNEL_COUNT;++i) {
        if(source[i].window_records!=records || source[i].record_size!=MB86H_TS_PACKET_BYTES ||
           source[i].stream_format!=MB86H_STREAM_FORMAT_RAW_TS)return -EPROTO;
        if(d->caps[i].present &&
           (source[i].frequency_min!=d->caps[i].frequency_min ||
            source[i].frequency_max!=d->caps[i].frequency_max ||
            !!(source[i].flags&MB86H_DEVICE_QUERY_AUTO_TSID)!=d->caps[i].auto_tsid))return -ESTALE;
    }
    bytes=records*MB86H_TS_PACKET_BYTES;
    if(d->receiver)return -EBUSY;
    if(!d->buffer || bytes!=d->bytes) {
        buffer=kmalloc(bytes,GFP_KERNEL);if(!buffer)return -ENOMEM;
        kfree(d->buffer);d->buffer=buffer;
    }
    d->window_records=records;d->bytes=bytes;return 0;
}
static void child_parent_rf_failure_snapshot(struct mb86H_pcie_child_dvb *d);
static void child_failure_snapshot(struct mb86H_pcie_child_dvb *d)
{
    /* XSW release STATUS pages: output, input flow, input error, input MMIO.
     * One read per page after a child worker failure; a transport failure
     * ends observation without replaying any request. */
    static const unsigned pages[]={2,6,7,11,MB86H_XSW_STATUS_PAGE_INPUT_ROUTING};
    u8 response[64];
    int rc=0;
    if(d->command_failed || d->child->command_failed)return;
    for(unsigned i=0;i<ARRAY_SIZE(pages);++i) {
        rc=mb86H_session_command(&d->child->session,&child_session_ops,
            &d->child_endpoint,MB86H_RESIDENT_COMMAND_STATUS,pages[i],NULL,response);
        dev_err(d->child->device,"XSW RX1 failure snapshot page=%u transport=%d response=%*phN\n",
                pages[i],rc,rc?0:64,response);
        if(rc)break;
    }
    if(!rc && !d->parent->command_failed)
        child_parent_rf_failure_snapshot(d);
}
static void child_retain(struct mb86H_pcie_child_dvb *d)
{
    if(!d->retained_reference && try_module_get(THIS_MODULE))
        d->retained_reference=true;
}
static int parent_action(struct mb86H_pcie_child_dvb *d,unsigned action,
                         const struct mb86H_dvb_request *request,unsigned page,
                         struct mb86H_xsw_parent_status *out)
{
    u8 data[40],response[64];
    int rc;
    rc=mb86H_xsw_parent_request(data,action,request,page);
    if(rc)return rc;
    rc=mb86H_session_command(&d->parent_control_session,&child_session_ops,
        &d->parent_endpoint,MB86H_PCIE_COMMAND_SECONDARY,action,data,response);
    if(rc)return rc;
    if(trace_child_start && !d->window_sequence && action==MB86H_PCIE_SECONDARY_RF_STATUS)
        dev_info(d->parent->device,"XSW pre-grant parent RF response=%*phN\n",64,response);
    rc=mb86H_xsw_parent_reply(response,action,out);
    return rc?rc:out->fw_result;
}
static void child_parent_rf_failure_snapshot(struct mb86H_pcie_child_dvb *d)
{
    struct mb86H_xsw_parent_status status={0};
    u8 data[40],response[64];
    int rc=mb86H_xsw_parent_request(data,MB86H_PCIE_SECONDARY_RF_STATUS,NULL,0);
    if(!rc)rc=mb86H_session_command(&d->parent_control_session,&child_session_ops,
        &d->parent_endpoint,MB86H_PCIE_COMMAND_SECONDARY,
        MB86H_PCIE_SECONDARY_RF_STATUS,data,response);
    dev_err(d->parent->device,"XSW RX1 failure parent RF status transport=%d response=%*phN\n",
            rc,rc?0:64,rc?NULL:response);
    if(!rc) {
        rc=mb86H_xsw_parent_reply(response,MB86H_PCIE_SECONDARY_RF_STATUS,&status);
        dev_err(d->parent->device,
            "XSW RX1 failure parent RF parsed=%d phase=%u system=%u locked=%u generation=%u frequency=%u selected_tsid=%#x output_tsid=%#x error=%d fw=%d\n",
            rc,status.phase,status.system,status.locked,status.generation,
            status.frequency_khz,status.selected_tsid,status.output_tsid,
            status.error,status.fw_result);
    }
}
static int child_action(struct mb86H_pcie_child_dvb *d,unsigned action,
                        struct mb86H_xsw_child_status *out)
{
    u8 data[40],response[64];
    int rc;
    rc=mb86H_xsw_child_request(data,action);
    if(rc)return rc;
    rc=mb86H_session_command(&d->child->session,&child_session_ops,
        &d->child_endpoint,MB86H_PCIE_COMMAND_CHILD_STREAM,action,data,response);
    if(rc)return rc;
    rc=mb86H_xsw_child_reply(response,action,out);
    return rc?rc:out->fw_result;
}
static int service_endpoint(struct child_endpoint *ep)
{
    u8 response[64];
    struct mb86H_session *session=ep==&ep->owner->parent_endpoint ?
        &ep->owner->parent_control_session:&ep->chip->session;
    int rc=mb86H_session_command(session,&child_session_ops,ep,
        MB86H_RESIDENT_COMMAND_SERVICE,0,NULL,response);
    if(rc)return rc;
    if(mb86H_debug_u32be_get(response+8)==MB86H_DEBUG_FATAL) {
        rc=(s32)mb86H_debug_u32be_get(response+20);
        return rc<0?rc:-EPROTO;
    }
    if(mb86H_debug_u32be_get(response+8)!=MB86H_DEBUG_OK)return -EPROTO;
    rc=(s32)mb86H_debug_u32be_get(response+20);
    return rc==0 || rc==MB86H_FE_WAIT?rc:-EPROTO;
}
static int wait_parent_port(struct mb86H_pcie_child_dvb *d)
{
    struct mb86H_xsw_parent_status status;
    u8 output[64];
    u32 start=child_now(NULL);
    int rc;
    for(;;) {
        rc=parent_action(d,MB86H_PCIE_SECONDARY_PARENT_PORT_STATUS,NULL,0,&status);
        if(rc<0)return rc;
        if(status.port_phase==2 && status.port_owned)return 0;
        if(status.port_phase==3 || (u32)(child_now(NULL)-start)>30000u) {
            int observation=mb86H_session_command(&d->parent_control_session,
                &child_session_ops,&d->parent_endpoint,
                MB86H_RESIDENT_COMMAND_STATUS,2,NULL,output);
            dev_err(d->parent->device,
                "XSW parent port wait failed phase=%u owned=%u elapsed=%u output_status=%d response=%*phN\n",
                status.port_phase,status.port_owned,(u32)(child_now(NULL)-start),
                observation,observation?0:64,observation?NULL:output);
            return status.port_phase==3?-EOPNOTSUPP:-ETIMEDOUT;
        }
        rc=service_endpoint(&d->parent_endpoint);
        if(rc<0)return rc;
        child_poll_yield(d,2);
    }
}
/* A READY parent port can be retained by OUT1.  In that state OUT2 borrows
 * the physical port; it must not send PREPARE again and it must never own the
 * corresponding firmware shutdown. */
static int ensure_parent_port(struct mb86H_pcie_child_dvb *d)
{
    struct mb86H_xsw_parent_status status;
    int rc;

    if(d->parent_port_started)return 0;
    rc=parent_action(d,MB86H_PCIE_SECONDARY_PARENT_PORT_STATUS,NULL,0,&status);
    if(rc<0)return rc;
    if(status.port_phase==2 && status.port_owned) {
        d->parent_port_started=true;
        return 0;
    }
    rc=parent_action(d,MB86H_PCIE_SECONDARY_PARENT_PORT_PREPARE,NULL,0,&status);
    if(rc<0)return rc;
    d->parent_port_started=true;
    return wait_parent_port(d);
}
static int wait_parent_rf(struct mb86H_pcie_child_dvb *d,bool ready)
{
    struct mb86H_xsw_parent_status status;
    u32 start=child_now(NULL);
    int rc;
    for(;;) {
        rc=parent_action(d,MB86H_PCIE_SECONDARY_RF_STATUS,NULL,0,&status);
        if(rc<0)return rc;
        if(status.error)return status.error;
        if(ready && status.phase==3 && status.locked &&
           status.system==d->source && status.frequency_khz==d->frequency_khz)return 0;
        if(!ready && status.phase==0)return 0;
        if(status.phase==5 || (u32)(child_now(NULL)-start)>30000u)
            return status.phase==5?-EIO:-ETIMEDOUT;
        rc=service_endpoint(&d->parent_endpoint);
        if(rc<0)return rc;
        child_poll_yield(d,2);
    }
}
static int wait_child_port(struct mb86H_pcie_child_dvb *d)
{
    struct mb86H_xsw_child_status status;
    u32 start=child_now(NULL);
    int rc;
    for(;;) {
        rc=child_action(d,MB86H_PCIE_CHILD_STREAM_STATUS,&status);
        if(rc<0)return rc;
        if(status.phase==2 && !status.engine_started)return 0;
        if(status.phase>=5 || status.error ||
           (u32)(child_now(NULL)-start)>30000u)
            return status.error?status.error:-ETIMEDOUT;
        rc=service_endpoint(&d->child_endpoint);
        if(rc<0)return rc;
        child_poll_yield(d,2);
    }
}
static int stop_parent_rf(struct mb86H_pcie_child_dvb *d)
{
    struct mb86H_xsw_parent_status status;
    int rc;
    if(!d->tuned || d->command_failed)
        return d->command_failed?(d->error?d->error:-EIO):0;
    rc=parent_action(d,MB86H_PCIE_SECONDARY_RF_STOP,NULL,0,&status);
    if(rc<0)return rc;
    rc=wait_parent_rf(d,false);
    if(!rc)d->tuned=false;
    return rc;
}
static int stop_child_capture(struct mb86H_pcie_child_dvb *d)
{
    struct mb86H_xsw_child_status status;
    u32 start=child_now(NULL);
    int rc;
    if(!d->child_port_started || d->command_failed)
        return d->command_failed?(d->error?d->error:-EIO):0;
    if(d->cold_required)return -EOPNOTSUPP;
    rc=child_action(d,MB86H_PCIE_CHILD_STREAM_STOP,&status);
    if(rc<0)return rc;
    for(;;) {
        rc=child_action(d,MB86H_PCIE_CHILD_STREAM_STATUS,&status);
        if(rc<0)return rc;
        if(status.phase==0){d->child_port_started=d->child_capture_started=false;return 0;}
        if(status.phase==5) {
            if(!status.cold_required)return -EPROTO;
            d->cold_required=true;
            return -EOPNOTSUPP;
        }
        if(status.phase==6 || (u32)(child_now(NULL)-start)>30000u)
            return status.error?status.error:-ETIMEDOUT;
        rc=service_endpoint(&d->child_endpoint);
        if(rc<0) {
            if(rc==MB86H_FE_UNSUPPORTED) {
                rc=child_action(d,MB86H_PCIE_CHILD_STREAM_STATUS,&status);
                if(!rc && status.phase==5 && status.cold_required){d->cold_required=true;return -EOPNOTSUPP;}
            }
            return rc;
        }
        child_poll_yield(d,2);
    }
}
static int receive_child(void *opaque,int status,const u8 *data,size_t bytes)
{
    struct mb86H_pcie_child_dvb *d=opaque;
    int rc=status;
    if(READ_ONCE(d->stopping))return -ECANCELED;
    if(!rc && bytes!=d->bytes)rc=-EPROTO;
    if(!rc)rc=mb86H_dvb_receive(d->dvb,d->source,data,bytes);
    if(rc)atomic_cmpxchg(&d->receive_error,0,rc);
    else atomic64_inc(&d->completed);
    mod_delayed_work(system_wq,&d->work,0);
    return rc;
}
/* Read-only evidence before the first grant can trigger input startup.
 * Never run this after an ambiguous command, and never acknowledge RX here. */
static int child_start_snapshot(struct mb86H_pcie_child_dvb *d)
{
    static const u32 offsets[]={0x1e010c,0x1e0110,0x1e0800,0x1e0820};
    static const unsigned pages[]={6,11,MB86H_XSW_STATUS_PAGE_INPUT_ROUTING};
    struct mb86H_xsw_parent_status status;
    u8 response[64];
    u32 value;
    int rc;
    if(d->command_failed || d->child->command_failed || d->parent->command_failed)
        return -EIO;
    dev_info(d->child->device,
        "XSW pre-grant generation=%u confirmed_window=%u completed=%llu armed=%llu\n",
        d->generation,d->window_sequence,
        (unsigned long long)atomic64_read(&d->completed),
        (unsigned long long)mb86H_pcie_receive_armed(d->child,d->receiver));
    for(unsigned i=0;i<ARRAY_SIZE(offsets);++i) {
        rc=mb86H_pcie_raw_read(d->parent,offsets[i],&value);
        dev_info(d->parent->device,"XSW pre-grant RX offset=%#x rc=%d value=%#x\n",
                 offsets[i],rc,rc?0:value);
        if(rc)return rc;
    }
    dev_info(d->parent->device,"XSW pre-grant parent RF request\n");
    rc=parent_action(d,MB86H_PCIE_SECONDARY_RF_STATUS,NULL,0,&status);
    if(rc<0)return rc;
    for(unsigned i=0;i<ARRAY_SIZE(pages);++i) {
        dev_info(d->child->device,"XSW pre-grant child STATUS page=%u request\n",pages[i]);
        rc=mb86H_session_command(&d->child->session,&child_session_ops,
            &d->child_endpoint,MB86H_RESIDENT_COMMAND_STATUS,pages[i],NULL,response);
        dev_info(d->child->device,
            "XSW pre-grant child STATUS page=%u transport=%d response=%*phN\n",
            pages[i],rc,rc?0:64,response);
        if(rc)return rc;
        if(mb86H_debug_u32be_get(response+8)!=MB86H_DEBUG_OK)return -EPROTO;
    }
    return 0;
}
static int grant_child(struct mb86H_pcie_child_dvb *d)
{
    struct mb86H_xsw_child_status status;
    u64 completed=atomic64_read(&d->completed);
    u64 armed=mb86H_pcie_receive_armed(d->child,d->receiver);
    u32 next;
    int rc;
    rc=mb86H_pcie_receive_credit_ready(completed,armed,d->window_sequence);
    if(rc<0)return -EPROTO;
    if(!rc)return 0;
    if(d->window_sequence==U32_MAX)return -EOVERFLOW;
    rc=child_action(d,MB86H_PCIE_CHILD_STREAM_STATUS,&status);
    if(rc<0)return rc;
    if(status.error || status.phase!=3 || status.generation!=d->generation ||
       status.window_sequence!=d->window_sequence ||
       status.records>completed*d->window_records)return status.error?status.error:-EPROTO;
    if(status.records<completed*d->window_records)return 0;
    if(trace_child_start && !d->window_sequence) {
        rc=child_start_snapshot(d);
        if(rc)return rc;
    }
    next=d->window_sequence+1;
    rc=mb86H_device_stream_window_deferred_start(&d->child->session,&child_session_ops,
        &d->child_endpoint,0,d->generation,next,d->window_records);
    if(!rc)d->window_sequence=next;
    return rc;
}
static int drain_child_locked(struct mb86H_pcie_child_dvb *d)
{
    int rc=0,fw=0,parent=0;
    WRITE_ONCE(d->streaming,false);
    fw=stop_child_capture(d);
    if(d->receiver) {
        rc=mb86H_pcie_transport_ops.receive_stop(d->child,d->receiver);
        if(!rc)d->receiver=NULL;
    }
    if(!rc && !d->command_failed &&
       (!fw || (fw==-EOPNOTSUPP && d->cold_required)))
        parent=stop_parent_rf(d);
    if(!rc)rc=fw?fw:parent;
    if(rc) {
        d->receive_timeout_drained=false;
        if(!d->error)d->error=rc;
        child_retain(d);
        if(d->dvb)mb86H_dvb_stream_error(d->dvb,rc);
        dev_err(d->child->device,"XSW RX1 stop=%d FW=%d parent=%d cold=%u; owner retained\n",
                rc,fw,parent,d->cold_required);
    }
    return rc;
}
static void child_work(struct work_struct *work)
{
    struct mb86H_pcie_child_dvb *d=container_of(to_delayed_work(work),
                                                 struct mb86H_pcie_child_dvb,work);
    struct mb86H_xsw_child_status status;
    int rc=0,stopped;
    if(READ_ONCE(d->error_reporting)) {
        mb86H_dvb_stream_error(d->dvb,READ_ONCE(d->error));
        if(READ_ONCE(d->error_reporting))
            mod_delayed_work(system_wq,&d->work,msecs_to_jiffies(100));
        return;
    }
    if(READ_ONCE(d->stopping) || READ_ONCE(d->halting) || READ_ONCE(d->suspended))return;
    mutex_lock(d->child->control_lock);
    if(d->stopping || d->halting || d->suspended)goto out;
    rc=atomic_read(&d->receive_error);
    if(!rc && d->streaming)rc=grant_child(d);
    if(!rc && (!d->autonomous || time_after_eq(jiffies,d->status_due))) {
        rc=service_endpoint(&d->child_endpoint);
        if(rc>=0)rc=atomic_read(&d->receive_error);
    }
    if(!rc && d->streaming && time_after_eq(jiffies,d->status_due)) {
        d->status_due=jiffies+msecs_to_jiffies(MB86H_PCIE_STREAM_STATUS_PERIOD_MS);
        rc=child_action(d,MB86H_PCIE_CHILD_STREAM_STATUS,&status);
        if(!rc && (status.error || status.phase!=3 ||
                   status.generation!=d->generation))
            rc=status.error?status.error:-EPROTO;
        if(!rc) {
            struct mb86H_source_state state;
            rc=mb86H_device_query_state(&d->child->session,&child_session_ops,
                &d->child_endpoint,0,&state);
            if(!rc)rc=state.error?state.error:state.owner_error;
            if(!rc)d->autonomous=state.generation==d->generation &&
                state.capture_generation==d->generation &&
                !!(state.flags&MB86H_DEVICE_STATE_AUTONOMOUS_STREAM);
        }
    }
    if(rc) {
        bool report=d->streaming;
        if(!d->error)d->error=rc;
        WRITE_ONCE(d->stopping,true);
        child_failure_snapshot(d);
        if(d->dvb)mb86H_dvb_stream_error(d->dvb,d->error);
        stopped=drain_child_locked(d);
        d->receive_timeout_drained=rc==-ETIMEDOUT &&
            atomic_read(&d->receive_error)==rc &&
            !stopped && !d->command_failed &&
            !d->parent->command_failed && !d->child->command_failed;
        if(report) {
            WRITE_ONCE(d->error_reporting,true);
            mod_delayed_work(system_wq,&d->work,msecs_to_jiffies(100));
        }
    } else if(!d->stopping && d->streaming)
        mod_delayed_work(system_wq,&d->work,1);
out:
    mutex_unlock(d->child->control_lock);
}

static int child_tune(void *opaque,unsigned source,const struct mb86H_dvb_request *request)
{
    struct mb86H_pcie_child_dvb *d=opaque;
    struct mb86H_xsw_parent_status status;
    u32 frequency;
    const char *stage="entry";
    int rc;
    if(source>=MB86H_CHANNEL_COUNT || source!=request->system || !d->caps[source].present ||
       !mb86H_dvb_request_valid(&d->caps[source],request))return -EINVAL;
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->stopping,true);
    cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    mutex_lock(d->child->control_lock);
    if(d->receive_timeout_drained && !d->command_failed &&
       !d->parent->command_failed && !d->child->command_failed &&
       d->error==-ETIMEDOUT) {
        d->receive_timeout_drained=false;
        d->error=0;
        atomic_set(&d->receive_error,0);
    }
    rc=d->halting?-ESHUTDOWN:d->suspended?-EHOSTDOWN:d->error;
    if(rc)goto out;
    stage="parent_available";
    if(d->receiver || d->child_port_started) {
        rc=-EBUSY;goto out;
    }
    if(d->tuned) {
        stage="previous_rf_stop";
        rc=stop_parent_rf(d);if(rc)goto out;
    }
    stage="parent_port";
    rc=ensure_parent_port(d);if(rc)goto out;
    frequency=request->system==MB86H_DVB_GR?(request->frequency+500u)/1000u:
        request->frequency+10678000u;
    d->frequency_khz=frequency;d->source=source;
    stage="rf_tune";
    rc=parent_action(d,MB86H_PCIE_SECONDARY_RF_TUNE,request,0,&status);
    if(rc<0)goto out;
    d->tuned=true;
    stage="rf_wait";
    rc=wait_parent_rf(d,true);
out:
    if(rc)dev_err(d->child->device,"XSW OUT2 tune stage=%s rc=%d parent_port=%u tuned=%u cold=%u\n",
                  stage,rc,d->parent_port_started,d->tuned,d->cold_required);
    if(rc && !d->error)d->error=rc;
    if(rc && (d->parent_port_started || d->command_failed))child_retain(d);
    if(!rc)WRITE_ONCE(d->stopping,false);
    mutex_unlock(d->child->control_lock);
    return rc;
}
static int child_stream(void *opaque,unsigned source,bool enable)
{
    struct mb86H_pcie_child_dvb *d=opaque;
    struct mb86H_xsw_child_status status;
    int rc;
    if(source>=MB86H_CHANNEL_COUNT || source!=d->source)return -EINVAL;
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->stopping,true);
    cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    mutex_lock(d->child->control_lock);
    if(!enable){rc=drain_child_locked(d);goto out;}
    rc=d->halting?-ESHUTDOWN:d->suspended?-EHOSTDOWN:d->error;
    if(rc)goto out;
    if(!d->tuned || d->receiver || d->cold_required){rc=-EBUSY;goto out;}
    rc=child_action(d,MB86H_PCIE_CHILD_STREAM_PREPARE,&status);
    if(rc<0)goto failed;
    d->child_port_started=true;
    child_retain(d);d->handoff_owned=true;
    rc=wait_child_port(d);if(rc)goto failed;
    rc=child_action(d,MB86H_PCIE_CHILD_STREAM_START,&status);
    if(rc<0)goto failed;
    if(!status.generation || status.phase!=3){rc=-EPROTO;goto failed;}
    d->generation=status.generation;d->window_sequence=0;d->status_due=jiffies;
    d->autonomous=false;
    d->child_capture_started=true;
    atomic64_set(&d->completed,0);atomic_set(&d->receive_error,0);
    WRITE_ONCE(d->stopping,false);
    rc=mb86H_pcie_transport_ops.receive_start(d->child,d->buffer,d->bytes,
                                                receive_child,d,&d->receiver);
    if(rc)goto failed;
    WRITE_ONCE(d->streaming,true);
    rc=grant_child(d);
    if(rc)goto failed;
    mod_delayed_work(system_wq,&d->work,0);
    goto out;
failed:
    if(!d->error)d->error=rc;
    WRITE_ONCE(d->stopping,true);
    child_failure_snapshot(d);
    (void)drain_child_locked(d);
out:
    mutex_unlock(d->child->control_lock);
    if(!enable || rc)cancel_delayed_work_sync(&d->work);
    return rc;
}
static int child_locked(void *opaque,unsigned source,bool *locked)
{
    struct mb86H_pcie_child_dvb *d=opaque;
    struct mb86H_xsw_parent_status status;
    int rc;
    if(source>=MB86H_CHANNEL_COUNT || source!=d->source || !locked)return -EINVAL;
    *locked=false;
    mutex_lock(d->child->control_lock);
    rc=d->suspended?-EHOSTDOWN:d->error;
    if(!rc && d->tuned) {
        rc=parent_action(d,MB86H_PCIE_SECONDARY_RF_STATUS,NULL,0,&status);
        if(!rc)*locked=status.phase==3 && status.system==source && status.locked && !status.error;
    }
    mutex_unlock(d->child->control_lock);
    return rc;
}
static void child_halt(void *opaque)
{
    struct mb86H_pcie_child_dvb *d=opaque;
    int rc=0;
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->halting,true);WRITE_ONCE(d->stopping,true);
    cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    mutex_lock(d->child->control_lock);
    if(d->receiver || d->child_port_started || d->tuned)
        rc=drain_child_locked(d);
    if(d->parent_port_started && !d->command_failed &&
       (!rc || (rc==-EOPNOTSUPP && d->cold_required && !d->tuned)))
        /* parent_control_session has no firmware ownership to release.  A
         * SHUTDOWN here would tear down OUT1, so forget only local state. */
        mb86H_session_reset(&d->parent_control_session);
    if(!rc && d->handoff_owned && !d->command_failed)
        rc=mb86H_session_shutdown(&d->child->session,&child_session_ops,&d->child_endpoint);
    d->halt_error=rc;
    if(rc)child_retain(d);
    mutex_unlock(d->child->control_lock);
    cancel_delayed_work_sync(&d->work);
}
static const struct mb86H_dvb_ops child_dvb_ops={
    .tune=child_tune,.stream=child_stream,.locked=child_locked,.halt=child_halt,
};

int mb86H_pcie_child_dvb_attach(struct pcie_chip *parent,struct pcie_chip *child)
{
    struct mb86H_pcie_child_dvb *d;
    struct mb86H_device_overview overview;
    struct mb86H_source_descriptor source[MB86H_CHANNEL_COUNT];
    const unsigned int formats[MB86H_CHANNEL_COUNT]={MB86H_STREAM_FORMAT_RAW_TS,
                                                      MB86H_STREAM_FORMAT_RAW_TS};
    int rc;
    if(!parent || !child || parent->index || child->index!=1 ||
       !parent->dvb || child->child_dvb || parent->control_lock!=child->control_lock)
        return -EINVAL;
    d=kzalloc(sizeof(*d),GFP_KERNEL);if(!d)return -ENOMEM;
    d->parent=parent;d->child=child;
    d->parent_endpoint=(struct child_endpoint){d,parent};
    d->child_endpoint=(struct child_endpoint){d,child};
    mb86H_session_reset(&d->parent_control_session);
    INIT_DELAYED_WORK(&d->work,child_work);
    atomic64_set(&d->completed,0);atomic_set(&d->receive_error,0);
    child->child_dvb=d;
    mutex_lock(child->control_lock);
    rc=mb86H_session_prepare(&child->session,&child_session_ops,
                             &d->child_endpoint,&overview);
    if(!rc && (overview.rf_mask || overview.stream_mask))rc=-EOPNOTSUPP;
    for(unsigned i=0;!rc && i<MB86H_CHANNEL_COUNT;++i)
        rc=mb86H_device_query_source(&d->parent_control_session,&child_session_ops,
                                      &d->parent_endpoint,i,&source[i]);
    for(unsigned i=0;!rc && i<MB86H_CHANNEL_COUNT;++i) {
        if(source[i].stream_format!=MB86H_STREAM_FORMAT_RAW_TS ||
           source[i].record_size!=MB86H_TS_PACKET_BYTES) {rc=-EOPNOTSUPP;break;}
        d->caps[i]=(struct mb86H_dvb_caps){
            .frequency_min=source[i].frequency_min,.frequency_max=source[i].frequency_max,
            .present=1,.record_size=MB86H_TS_PACKET_BYTES,
            .auto_tsid=!!(source[i].flags&MB86H_DEVICE_QUERY_AUTO_TSID),.mux_channel=i,
        };
    }
    if(!rc)rc=child_set_window(d,source);
    mutex_unlock(child->control_lock);
    if(rc)goto failed;
    d->dvb=mb86H_dvb_attach(child->device,"XSW ISDB-T/ISDB-S OUT2",d->caps,
                             formats,&child_dvb_ops,d);
    if(IS_ERR(d->dvb)){rc=PTR_ERR(d->dvb);d->dvb=NULL;goto failed;}
    dev_info(child->device,"XSW OUT2 DVB adapter registered: ISDB-T/ISDB-S raw188 window=%u\n",
             d->window_records);
    return 0;
failed:
    if(d->halt_error || d->receiver)return rc;
    child->child_dvb=NULL;
    kfree(d->buffer);kfree(d);
    return rc;
}
int mb86H_pcie_child_update_freeze(struct pcie_chip *chip)
{
    struct mb86H_pcie_child_dvb *d=chip?chip->child_dvb:NULL;
    if(!d || !d->dvb)return -ENODEV;
    mutex_lock(chip->control_lock);
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->suspended,true);WRITE_ONCE(d->stopping,true);
    mutex_unlock(chip->control_lock);
    mb86H_dvb_suspend(d->dvb);cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    mutex_lock(chip->control_lock);WRITE_ONCE(d->stopping,true);
    int rc=d->halting?-ESHUTDOWN:chip->command_failed?chip->command_error:
        d->parent->command_failed?d->parent->command_error:d->command_failed?-EIO:0;
    mutex_unlock(chip->control_lock);return rc;
}
int mb86H_pcie_child_update_drain(struct pcie_chip *chip)
{
    struct mb86H_pcie_child_dvb *d=chip?chip->child_dvb:NULL;
    int rc=0;
    if(!d)return -ENODEV;
    mutex_lock(chip->control_lock);WRITE_ONCE(d->streaming,false);
    if(d->receiver) {
        rc=mb86H_pcie_transport_ops.receive_stop(chip,d->receiver);
        if(!rc)d->receiver=NULL;
    }
    if(rc) {if(!d->error)d->error=rc;child_retain(d);}
    mutex_unlock(chip->control_lock);cancel_delayed_work_sync(&d->work);return rc;
}
int mb86H_pcie_child_update_reinitialize(struct pcie_chip *chip)
{
    struct mb86H_pcie_child_dvb *d=chip?chip->child_dvb:NULL;
    struct mb86H_source_state state;
    struct mb86H_source_descriptor source[MB86H_CHANNEL_COUNT];
    u32 sequence;
    int rc;
    if(!d || !d->suspended || d->receiver || chip->command_failed)return -EBUSY;
    rc=mb86H_device_query_state(&chip->session,&child_session_ops,&d->child_endpoint,0,&state);
    if(rc)return rc;
    if(state.error || state.owner_error || state.capture_mask ||
       (state.flags&(MB86H_DEVICE_STATE_STARTED|MB86H_DEVICE_STATE_INITIALIZED|
                      MB86H_DEVICE_STATE_RESTORE_PENDING)))return -EBUSY;
    d->handoff_owned=(state.flags&(MB86H_DEVICE_STATE_OWNED|MB86H_DEVICE_STATE_COLD_REQUIRED))==
        (MB86H_DEVICE_STATE_OWNED|MB86H_DEVICE_STATE_COLD_REQUIRED);
    if(d->handoff_owned && !(state.flags&MB86H_DEVICE_STATE_REINITIALIZABLE))return -EBUSY;
    for(unsigned i=0;i<MB86H_CHANNEL_COUNT;++i) {
        rc=mb86H_device_query_source(&d->parent_control_session,&child_session_ops,
                                      &d->parent_endpoint,i,&source[i]);
        if(rc)return rc;
    }
    rc=child_set_window(d,source);if(rc)return rc;
    sequence=d->parent_control_session.sequence;mb86H_session_reset(&d->parent_control_session);
    d->parent_control_session.sequence=sequence;
    d->tuned=d->streaming=d->cold_required=d->command_failed=false;
    d->parent_port_started=d->child_port_started=d->child_capture_started=false;
    d->generation=d->window_sequence=0;d->error=d->halt_error=0;
    atomic64_set(&d->completed,0);atomic_set(&d->receive_error,0);return 0;
}
void mb86H_pcie_child_update_finish(struct pcie_chip *chip)
{
    struct mb86H_pcie_child_dvb *d=chip->child_dvb;
    WRITE_ONCE(d->suspended,false);WRITE_ONCE(d->stopping,false);mb86H_dvb_resume(d->dvb);
    if(d->handoff_owned)child_retain(d);
    else if(d->retained_reference) {d->retained_reference=false;module_put(THIS_MODULE);}
}

int mb86H_pcie_child_dvb_detach(struct pcie_chip *child)
{
    struct mb86H_pcie_child_dvb *d=child?child->child_dvb:NULL;
    if(!d)return 0;
    if(d->dvb){mb86H_dvb_detach(d->dvb);d->dvb=NULL;}
    else child_halt(d);
    if(d->halt_error || d->receiver)return d->halt_error?d->halt_error:-EBUSY;
    child->child_dvb=NULL;
    if(d->retained_reference)module_put(THIS_MODULE);
    kfree(d->buffer);kfree(d);
    return 0;
}
