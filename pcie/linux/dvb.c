// SPDX-License-Identifier: GPL-2.0
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/workqueue.h>
#include "transport.h"
#include "dvb.h"
#include "../../linux/dvb.h"
#include "../../linux/ccid.h"
#include "mb86H/card.h"
#include "mb86H/device_query.h"
#include "mb86H/protocol.h"
#include "mb86H/pcie/receive.h"


/* One semantic adapter borrows the existing chip session and RX worker.
 * The board mutex owns all FW exchanges; callbacks never take it or issue RPC. */
struct mb86H_pcie_dvb {
    struct pcie_chip *chip;
    struct mb86H_dvb *dvb;
    struct mb86H_dvb_caps caps[MB86H_CHANNEL_COUNT];
    struct mb86H_source_descriptor source[MB86H_CHANNEL_COUNT];
    unsigned int stream_mask;
    struct mb86H_card card;
    struct delayed_work work;
    u8 *buffer;
    size_t bytes;
    void *receiver;
    atomic64_t completed;
    atomic_t receive_error;
    u32 window_sequence;
    unsigned long status_due;
    u8 start_request[64],start_response[64];
    bool start_observing,start_response_valid;
    bool streaming,stopping,halting,suspended,tune_wait_yield;
    bool autonomous,recoverable_error,error_reporting;
    bool command_failed,shutdown_attempted,retained_reference,ccid_registered,handoff_owned;
    int error,halt_error;
};
static uint32_t now_ms(void *opaque)
{(void)opaque;return (uint32_t)jiffies_to_msecs(jiffies);}
static void plain_delay_ms(void *opaque,unsigned ms)
{(void)opaque;msleep(ms);}
static void session_delay_ms(void *opaque,unsigned ms)
{
    struct mb86H_pcie_dvb *d=opaque;
    if(!READ_ONCE(d->tune_wait_yield)){msleep(ms);return;}
    mutex_unlock(d->chip->control_lock);
    msleep(ms);
    mutex_lock(d->chip->control_lock);
}
static int exchange(void *opaque,const u8 request[64],u8 response[64])
{
    struct mb86H_pcie_dvb *d=opaque;
    int rc;
    if(d->command_failed || d->chip->command_failed)
        return d->chip->command_error?d->chip->command_error:d->error?d->error:-EIO;
    rc=mb86H_pcie_transport_ops.exchange(d->chip,request,response);
    if(rc) {
        d->command_failed=d->chip->command_failed=true;
        d->chip->command_error=rc;
        if(!d->error)d->error=rc;
    }
    return rc;
}
static void observe(void *opaque,const u8 request[64],const u8 *response,int rc)
{
    struct mb86H_pcie_dvb *d=opaque;
    u32 command=mb86H_debug_u32be_get(request+12);
    if(d->start_observing) {
        memcpy(d->start_request,request,sizeof(d->start_request));
        d->start_response_valid=response!=NULL;
        if(response)memcpy(d->start_response,response,sizeof(d->start_response));
    }
    bool descriptor=command==MB86H_RESIDENT_COMMAND_DEVICE_QUERY &&
        mb86H_debug_u32be_get(request+16)!=MB86H_DEVICE_QUERY_STATE;
    if(descriptor || rc || (response && mb86H_debug_u32be_get(response+8)!=MB86H_DEBUG_OK))
        dev_info(d->chip->device,"normal FW command=%#x transport=%d request=%*phN response=%*phN\n",
            command,rc,64,request,response?64:0,response);
}
static const struct mb86H_session_ops session_ops={
    .exchange=exchange,.observe=observe,.now_ms=now_ms,.delay_ms=session_delay_ms,
};
int mb86H_pcie_dvb_observe_stream(struct pcie_chip *chip,unsigned page,unsigned offset,u8 response[64])
{
    struct mb86H_pcie_dvb *d=chip?chip->dvb:NULL;
    u8 data[40]={0};
    if(!d || !response || (page && page!=2 && page!=3 && page!=6 && page!=11 &&
                          page!=MB86H_XSW_STATUS_PAGE_SOURCE_DIGEST &&
                          page!=MB86H_XSW_STATUS_PAGE_INPUT_ERROR &&
                          page!=MB86H_XSW_STATUS_PAGE_INPUT_ROUTING))return -EINVAL;
    if(offset && (page!=MB86H_XSW_STATUS_PAGE_INPUT_ERROR || offset!=32))return -EINVAL;
    if(d->halting || d->suspended)return -EBUSY;
    if(d->command_failed || chip->command_failed)
        return chip->command_error?chip->command_error:d->error?d->error:-EIO;
    if(!page){data[0]=MB86H_DEVICE_QUERY_STATE;data[1]=(u8)chip->session.source;}
    else if(page==MB86H_XSW_STATUS_PAGE_INPUT_ERROR)mb86H_debug_u32be_put(data,offset);
    return mb86H_session_command(&chip->session,&session_ops,d,
        page?MB86H_RESIDENT_COMMAND_STATUS:MB86H_RESIDENT_COMMAND_DEVICE_QUERY,
        page?page:MB86H_DEVICE_QUERY_STATE,
        !page || page==MB86H_XSW_STATUS_PAGE_INPUT_ERROR?data:NULL,response);
}
static int pcie_card_command(void *opaque,unsigned operation,const u8 data[40],u8 response[64])
{
    struct mb86H_pcie_dvb *d=opaque;
    int rc;
    mutex_lock(d->chip->control_lock);
    /* tune_wait_yield is deliberately allowed here.  This mutex serializes
     * one wire packet and the shared sequence increment; CARD commands do not
     * mutate the DVB request/generation owned by mb86H_session_tune(). */
    if(d->halting || d->suspended || d->command_failed)
        rc=-EBUSY;
    else
        rc=mb86H_session_command(&d->chip->session,&session_ops,d,
            MB86H_RESIDENT_COMMAND_CARD,operation,data,response);
    mutex_unlock(d->chip->control_lock);
    return rc;
}
static const struct mb86H_card_ops pcie_card_ops={
    .command=pcie_card_command,.now_ms=now_ms,.delay_ms=plain_delay_ms,
};
static int pcie_card_status(void *opaque,u8 *status)
{return mb86H_card_status(&((struct mb86H_pcie_dvb *)opaque)->card,status);}
static int pcie_card_power_on(void *opaque,u8 *atr,size_t *length)
{
    struct mb86H_pcie_dvb *d=opaque;
    return d->card.active?mb86H_card_reset(&d->card,atr,length):mb86H_card_power_on(&d->card,atr,length);
}
static int pcie_card_power_off(void *opaque)
{return mb86H_card_power_off(&((struct mb86H_pcie_dvb *)opaque)->card);}
static int pcie_card_transfer(void *opaque,const u8 *tx,size_t tx_length,u8 *rx,size_t *rx_length)
{return mb86H_card_transfer(&((struct mb86H_pcie_dvb *)opaque)->card,tx,tx_length,rx,rx_length);}
static const struct mb86H_ccid_ops pcie_ccid_ops={
    .status=pcie_card_status,.power_on=pcie_card_power_on,.power_off=pcie_card_power_off,.transfer=pcie_card_transfer,
};
static void pcie_unregister_reader(struct mb86H_pcie_dvb *d)
{if(d->ccid_registered){mb86H_ccid_release(d);d->ccid_registered=false;}}
static int pcie_register_reader(struct mb86H_pcie_dvb *d)
{
    char serial[48];
    int rc;
    if(d->ccid_registered)return 0;
    snprintf(serial,sizeof(serial),"pcie:%s",pci_name(to_pci_dev(d->chip->device)));
    rc=mb86H_ccid_try_register(&pcie_ccid_ops,d,d->chip->profile->name,serial);
    if(!rc)d->ccid_registered=true;
    return rc;
}
static void retain(struct mb86H_pcie_dvb *d)
{
    if(!d->retained_reference && try_module_get(THIS_MODULE))d->retained_reference=true;
}
static int receive(void *opaque,int status,const u8 *data,size_t bytes)
{
    struct mb86H_pcie_dvb *d=opaque;
    int rc=status;
    if(READ_ONCE(d->stopping))return -ECANCELED;
    if(!rc && bytes!=d->bytes)rc=-EPROTO;
    if(!rc)rc=mb86H_dvb_receive(d->dvb,READ_ONCE(d->chip->session.source),data,bytes);
    if(rc)atomic_cmpxchg(&d->receive_error,0,rc);
    else atomic64_inc(&d->completed);
    mod_delayed_work(system_wq,&d->work,0);
    return rc;
}
/* A failed logical stop is fenced. Capture its existing read-only output
 * page and stopped-core registers once; never replay STOP or mutate MMIO. */
static void observe_stop_failure(struct mb86H_pcie_dvb *d)
{
    u8 response[MB86H_DEBUG_PACKET_SIZE];
    int rc;
    if(d->command_failed)return;
    rc=mb86H_session_command(&d->chip->session,&session_ops,d,
        MB86H_RESIDENT_COMMAND_STATUS,2,NULL,response);
    dev_info(d->chip->device,"PCIe DVB failed stop output status transport=%d response=%*phN\n",
        rc,rc?0:MB86H_DEBUG_PACKET_SIZE,response);
    if(d->command_failed)return;
    rc=mb86H_session_command(&d->chip->session,&session_ops,d,
        MB86H_RESIDENT_COMMAND_STATUS,8,NULL,response);
    dev_info(d->chip->device,"PCIe DVB failed stop core status transport=%d response=%*phN\n",
        rc,rc?0:MB86H_DEBUG_PACKET_SIZE,response);
}
/* Called with the board lock held and no service worker running. Local RX
 * drain is unconditional; a failed FW transaction is never replayed. */
static int drain_locked(struct mb86H_pcie_dvb *d,bool stop_firmware)
{
    struct mb86H_session *s=&d->chip->session;
    int rc=0,fw=0;
    WRITE_ONCE(d->streaming,false);
    if(stop_firmware && !d->command_failed && s->request_valid) {
        fw=mb86H_session_stop(s,&session_ops,d,s->source);
        if(!fw)fw=mb86H_session_wait_stopped(s,&session_ops,d);
    } else if(d->command_failed)fw=d->error?d->error:-EIO;
    /* A granted native block may still need the last armed descriptor. */
    if(d->receiver) {
        rc=mb86H_pcie_transport_ops.receive_stop(d->chip,d->receiver);
        if(!rc)d->receiver=NULL;
    }
    if(!rc)rc=fw;
    if(rc) {
        d->recoverable_error=false;
        if(!d->error)observe_stop_failure(d);
        if(!d->error)d->error=rc;
        retain(d);
        dev_err(d->chip->device,"PCIe DVB stop rc=%d; owner retained, physical recovery required\n",rc);
    } else if(stop_firmware && s->request_valid)
        dev_info(d->chip->device,"PCIe DVB logical stop complete generation=%u\n",s->generation);
    return rc;
}
static int stop_locked(struct mb86H_pcie_dvb *d)
{return drain_locked(d,true);}
static int grant_locked(struct mb86H_pcie_dvb *d)
{
    u64 completed=atomic64_read(&d->completed);
    u64 armed=mb86H_pcie_receive_armed(d->chip,d->receiver);
    u32 next;
    int rc;
    rc=mb86H_pcie_receive_credit_ready(completed,armed,d->window_sequence);
    if(rc<0)return -EPROTO;
    if(!rc)return 0;
    if(d->window_sequence==U32_MAX)return -EOVERFLOW;
    next=d->window_sequence+1;
    rc=mb86H_device_stream_window(&d->chip->session,&session_ops,d,d->chip->session.source,
        d->chip->session.generation,next,d->source[d->chip->session.source].window_records);
    if(!rc)d->window_sequence=next;
    return rc;
}
static void service(struct work_struct *work)
{
    struct mb86H_pcie_dvb *d=container_of(to_delayed_work(work),struct mb86H_pcie_dvb,work);
    struct mb86H_source_state state;
    int rc=0,stopped;
    if(READ_ONCE(d->error_reporting)) {
        mb86H_dvb_stream_error(d->dvb,READ_ONCE(d->error));
        if(READ_ONCE(d->error_reporting))
            mod_delayed_work(system_wq,&d->work,msecs_to_jiffies(100));
        return;
    }
    if(READ_ONCE(d->stopping) || READ_ONCE(d->halting) || READ_ONCE(d->suspended))return;
    mutex_lock(d->chip->control_lock);
    if(d->stopping || d->halting || d->suspended)goto out;
    rc=atomic_read(&d->receive_error);
    if(!rc && d->streaming)rc=grant_locked(d);
    if(!rc && !READ_ONCE(d->stopping) &&
       (!d->streaming || !d->autonomous || time_after_eq(jiffies,d->status_due))) {
        rc=mb86H_session_service(&d->chip->session,&session_ops,d);
        if(atomic_read(&d->receive_error))rc=atomic_read(&d->receive_error);
    }
    if(!rc && !d->stopping &&
       (!d->streaming || time_after_eq(jiffies,d->status_due))) {
        d->status_due=jiffies+msecs_to_jiffies(MB86H_PCIE_STREAM_STATUS_PERIOD_MS);
        rc=mb86H_device_query_state(&d->chip->session,&session_ops,d,d->chip->session.source,&state);
        if(!rc)rc=state.error?state.error:state.owner_error;
        if(!rc)d->autonomous=!!(state.flags&MB86H_DEVICE_STATE_AUTONOMOUS_STREAM);
        if(!rc && d->streaming &&
           (state.generation!=d->chip->session.generation ||
            state.capture_generation!=d->chip->session.generation ||
            !(state.flags&MB86H_DEVICE_STATE_STREAM_READY) ||
            !(state.flags&MB86H_DEVICE_STATE_CAPTURING)))rc=-ENOLCK;
    }
    if(rc) {
        bool report=d->streaming;
        if(!d->error)d->error=rc;
        WRITE_ONCE(d->stopping,true);
        mb86H_dvb_stream_error(d->dvb,d->error);
        stopped=stop_locked(d);
        d->recoverable_error=!stopped && !d->command_failed &&
            !d->chip->command_failed &&
            (rc==MB86H_FE_TIMEOUT ||
             (rc==-ETIMEDOUT && atomic_read(&d->receive_error)==rc));
        if(report) {
            WRITE_ONCE(d->error_reporting,true);
            mod_delayed_work(system_wq,&d->work,msecs_to_jiffies(100));
        }
        dev_err(d->chip->device,"PCIe DVB terminal error=%d stop=%d; no command replay\n",d->error,stopped);
    } else if(!d->stopping && !d->halting && !d->suspended)
        mod_delayed_work(system_wq,&d->work,d->streaming?1:msecs_to_jiffies(100));
out:
    mutex_unlock(d->chip->control_lock);
}
static int tune(void *opaque,unsigned source,const struct mb86H_dvb_request *request)
{
    struct mb86H_pcie_dvb *d=opaque;
    int rc;
    if(source>=MB86H_CHANNEL_COUNT || !d->caps[source].present)return -EOPNOTSUPP;
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->stopping,true);
    cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    mutex_lock(d->chip->control_lock);
    if(d->recoverable_error) {
        d->recoverable_error=false;
        d->error=0;
        atomic_set(&d->receive_error,0);
    }
    rc=d->halting?-ESHUTDOWN:d->suspended?-EHOSTDOWN:d->error;
    if(!rc && d->receiver)rc=-EBUSY;
    if(!rc) {
        WRITE_ONCE(d->tune_wait_yield,true);
        rc=mb86H_session_tune(&d->chip->session,&session_ops,d,source,request,false);
        WRITE_ONCE(d->tune_wait_yield,false);
    }
    if(!rc) {
        WRITE_ONCE(d->stopping,false);
        mod_delayed_work(system_wq,&d->work,msecs_to_jiffies(100));
    }
    mutex_unlock(d->chip->control_lock);
    return rc;
}
static int stream(void *opaque,unsigned source,bool enable)
{
    struct mb86H_pcie_dvb *d=opaque;
    struct mb86H_source_state state;
    int rc;
    const char *stage="stream-request";
    if(source>=MB86H_CHANNEL_COUNT || !d->caps[source].present)return -EOPNOTSUPP;
    if(enable && !(d->stream_mask&(1u<<source)))return -EOPNOTSUPP;
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->stopping,true);
    cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    mutex_lock(d->chip->control_lock);
    if(!enable) {rc=d->suspended?-EHOSTDOWN:stop_locked(d);goto out;}
    rc=d->halting?-ESHUTDOWN:d->suspended?-EHOSTDOWN:d->error;
    if(rc)goto out;
    if(!mb86H_session_matches(&d->chip->session,source)){rc=-EINVAL;goto out;}
    if(d->receiver){rc=-EBUSY;goto out;}
    /* FW capture receives no output credit until the host buffer is armed. */
    d->start_observing=true;d->start_response_valid=false;
    rc=mb86H_session_stream(&d->chip->session,&session_ops,d,source,true);
    if(rc)goto failed;
    retain(d);d->handoff_owned=true;
    atomic_set(&d->receive_error,0);atomic64_set(&d->completed,0);d->window_sequence=0;
    d->status_due=jiffies;d->autonomous=false;
    WRITE_ONCE(d->stopping,false);
    stage="host-rx-arm";
    rc=mb86H_pcie_transport_ops.receive_start(d->chip,d->buffer,d->bytes,receive,d,&d->receiver);
    if(rc)goto failed;
    WRITE_ONCE(d->streaming,true);
    stage="first-window";
    rc=grant_locked(d);
    if(rc)goto failed;
    dev_info(d->chip->device,"PCIe DVB stream started generation=%u window=%u\n",
        d->chip->session.generation,d->window_sequence);
    mod_delayed_work(system_wq,&d->work,0);
    goto out;
failed:
    dev_err(d->chip->device,
        "PCIe DVB start failed stage=%s source=%u generation=%u window=%u rc=%d request=%*phN response=%*phN\n",
        stage,source,d->chip->session.generation,d->window_sequence,rc,
        64,d->start_request,d->start_response_valid?64:0,d->start_response);
    if(!d->error)d->error=rc;
    WRITE_ONCE(d->stopping,true);
    (void)stop_locked(d);
    if(rc==MB86H_FE_TIMEOUT && !d->command_failed && !d->chip->command_failed &&
       !d->chip->session.request_valid &&
       !mb86H_device_query_state(&d->chip->session,&session_ops,d,source,&state) &&
       state.error==MB86H_FE_TIMEOUT && !state.owner_error &&
       state.phase==MB86H_RESIDENT_PHASE_FAILED && !state.capture_mask &&
       !(state.flags&(MB86H_DEVICE_STATE_CAPTURING|MB86H_DEVICE_STATE_RESTORE_PENDING)))
        d->recoverable_error=true;
    mb86H_dvb_stream_error(d->dvb,d->error);
out:
    d->start_observing=false;
    mutex_unlock(d->chip->control_lock);
    /* An RX callback already past its entry guard can enqueue service after
     * the first cancellation. RX is now drained; retire that final enqueue
     * outside the board lock so no queued service can deadlock or outlive us. */
    if(!enable || rc) {
        cancel_delayed_work_sync(&d->work);
        /* A successful logical STOP retains RF until the common controller's
         * grace expires. Keep its validated SERVICE clock advancing without
         * granting a new output window or reviving the old feed. */
        if(!enable && !rc) {
            mutex_lock(d->chip->control_lock);
            if(!d->halting && !d->suspended && !d->error) {
                WRITE_ONCE(d->stopping,false);
                mod_delayed_work(system_wq,&d->work,msecs_to_jiffies(100));
            }
            mutex_unlock(d->chip->control_lock);
        }
    }
    return rc;
}
static int locked(void *opaque,unsigned source,bool *result)
{
    struct mb86H_pcie_dvb *d=opaque;
    int rc;
    if(source>=MB86H_CHANNEL_COUNT || !d->caps[source].present || !result)return -EINVAL;
    mutex_lock(d->chip->control_lock);
    rc=d->halting?-ESHUTDOWN:d->suspended?-EHOSTDOWN:d->error;
    if(!rc)rc=mb86H_session_locked(&d->chip->session,&session_ops,d,source,result);
    mutex_unlock(d->chip->control_lock);return rc;
}
static int signal(void *opaque,unsigned source,struct mb86H_source_signal *out)
{
    struct mb86H_pcie_dvb *d=opaque;
    int rc;
    if(source>=MB86H_CHANNEL_COUNT || !d->caps[source].present || !out)return -EINVAL;
    mutex_lock(d->chip->control_lock);
    rc=d->halting?-ESHUTDOWN:d->suspended?-EHOSTDOWN:d->error;
    if(!rc)rc=mb86H_device_query_signal(&d->chip->session,&session_ops,d,source,out);
    if(!rc && out->generation!=d->chip->session.generation)rc=-ESTALE;
    mutex_unlock(d->chip->control_lock);
    return rc;
}
static void dvb_halt(void *opaque)
{
    struct mb86H_pcie_dvb *d=opaque;
    int rc=0;
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->halting,true);WRITE_ONCE(d->stopping,true);
    cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    pcie_unregister_reader(d);
    mutex_lock(d->chip->control_lock);
    if(d->shutdown_attempted)goto out;
    d->shutdown_attempted=true;
    rc=stop_locked(d);
    if(!rc && !d->command_failed)
        rc=mb86H_session_shutdown(&d->chip->session,&session_ops,d);
    if(rc)retain(d);
    d->halt_error=rc;
out:
    mutex_unlock(d->chip->control_lock);
    cancel_delayed_work_sync(&d->work);
}
static const struct mb86H_dvb_ops dvb_ops={.tune=tune,.stream=stream,.locked=locked,.signal=signal,.halt=dvb_halt};

static bool source_same(const struct mb86H_source_descriptor *a,
                        const struct mb86H_source_descriptor *b,bool window)
{
    return a->frequency_min==b->frequency_min &&
        a->frequency_max==b->frequency_max &&
        a->frequency_step==b->frequency_step && a->record_size==b->record_size &&
        a->stream_format==b->stream_format && (!window || a->window_records==b->window_records) &&
        a->layers==b->layers && a->flags==b->flags;
}

static int resume_contract_locked(struct mb86H_pcie_dvb *d,bool update_window)
{
    struct mb86H_device_overview overview;
    struct mb86H_source_descriptor descriptors[MB86H_CHANNEL_COUNT];
    size_t bytes;
    unsigned source,mask=0;
    int rc;

    rc=mb86H_session_prepare(&d->chip->session,&session_ops,d,&overview);
    if(rc)return rc;
    for(source=0;source<MB86H_CHANNEL_COUNT;++source)
        if(d->caps[source].present)mask|=1u<<source;
    if(overview.rf_mask!=mask || overview.stream_mask!=mask)
        return -ESTALE;
    for(source=0;source<MB86H_CHANNEL_COUNT;++source) {
        if(!(mask&(1u<<source)))continue;
        rc=mb86H_device_query_source(&d->chip->session,&session_ops,d,source,&descriptors[source]);
        if(rc)return rc;
        if(!source_same(&descriptors[source],&d->source[source],!update_window))return -ESTALE;
        if(!descriptors[source].window_records ||
           descriptors[source].window_records>MB86H_PCIE_RECEIVE_MAX_BYTES/MB86H_TS_PACKET_BYTES ||
           (source && descriptors[source].window_records!=descriptors[0].window_records))return -EPROTO;
    }
    bytes=descriptors[0].window_records*MB86H_TS_PACKET_BYTES;
    if(bytes&3u)return -EPROTO;
    if(update_window) {
        u8 *buffer=d->buffer;
        if(bytes!=d->bytes) {
            if(d->receiver || !d->suspended)return -EBUSY;
            buffer=kmalloc(bytes,GFP_KERNEL);if(!buffer)return -ENOMEM;
        }
        if(buffer!=d->buffer){kfree(d->buffer);d->buffer=buffer;}
        d->bytes=bytes;
        for(source=0;source<MB86H_CHANNEL_COUNT;++source)
            if(mask&(1u<<source))d->source[source]=descriptors[source];
    }
    return 0;
}

int mb86H_pcie_dvb_suspend(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d=chip?chip->dvb:NULL;
    struct mb86H_source_state state;
    unsigned source;
    bool stop_firmware;
    int rc;

    if(!d || !d->dvb)return -ENODEV;
    mutex_lock(chip->control_lock);
    if(d->halting || d->suspended || d->tune_wait_yield) {
        rc=d->halting?-ESHUTDOWN:d->tune_wait_yield?-EBUSY:-EALREADY;
        goto out;
    }
    if(d->command_failed || d->error) {rc=d->error?d->error:-EIO;goto out;}
    source=chip->session.request_valid?chip->session.source:0u;
    /* This observation must precede every PM fence. A device whose physical
     * restore already requires a cold cycle remains fully usable by the
     * current owner; system sleep is refused without changing that owner. */
    rc=mb86H_device_query_state(&chip->session,&session_ops,d,source,&state);
    if(rc)goto out;
    if(state.flags&MB86H_DEVICE_STATE_COLD_REQUIRED) {rc=-EOPNOTSUPP;goto out;}
    if(state.error || state.owner_error) {
        rc=state.error?state.error:state.owner_error;
        if(rc>0)rc=-EIO;
        goto out;
    }
    stop_firmware=!!((state.flags&MB86H_DEVICE_STATE_CAPTURING) || state.capture_mask);
    WRITE_ONCE(d->suspended,true);
    WRITE_ONCE(d->stopping,true);
    mutex_unlock(chip->control_lock);

    /* Fence every public producer before touching RX or firmware. */
    mb86H_dvb_suspend(d->dvb);
    pcie_unregister_reader(d);
    cancel_delayed_work_sync(&d->work);
    mutex_lock(chip->control_lock);
    rc=drain_locked(d,stop_firmware);
    if(!rc && !d->command_failed)
        rc=mb86H_session_shutdown(&chip->session,&session_ops,d);
    if(!rc)
        rc=mb86H_device_query_state(&chip->session,&session_ops,d,0,&state);
    if(!rc && (state.error || state.owner_error || state.flags || state.capture_mask))
        rc=state.error<0?state.error:state.owner_error<0?state.owner_error:-EBUSY;
    if(rc) {
        if(!d->error)d->error=rc;
        retain(d);
        dev_err(chip->device,"PCIe PM suspend fence failed=%d; owner retained\n",rc);
    } else {
        d->shutdown_attempted=true;
        dev_info(chip->device,"PCIe PM firmware/RX ownership drained\n");
    }
    mutex_unlock(chip->control_lock);
    cancel_delayed_work_sync(&d->work);
    return rc;
out:
    mutex_unlock(chip->control_lock);
    return rc;
}

int mb86H_pcie_dvb_resume(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d=chip?chip->dvb:NULL;
    int rc,reader;

    if(!d || !d->dvb)return -ENODEV;
    mutex_lock(chip->control_lock);
    if(d->halting) {rc=-ESHUTDOWN;goto failed;}
    if(!d->suspended) {rc=-EINVAL;goto failed;}
    /* PCI windows are live again, but no state-changing command is admitted
     * until PING/CAPS match the resident embedded in this module. */
    rc=mb86H_pcie_resident_verify_readonly(chip);
    if(rc)goto failed;
    mb86H_session_reset(&chip->session);
    chip->session.tune_timeout_ms=120000u;
    d->command_failed=false;d->error=0;
    chip->command_failed=false;chip->command_error=0;
    rc=resume_contract_locked(d,false);
    if(!rc)rc=mb86H_session_initialize(&chip->session,&session_ops,d);
    if(rc)goto failed;
    mb86H_card_init(&d->card,&pcie_card_ops,d);
    d->shutdown_attempted=false;
    WRITE_ONCE(d->stopping,false);
    WRITE_ONCE(d->suspended,false);
    mutex_unlock(chip->control_lock);
    reader=pcie_register_reader(d);
    if(reader)dev_warn(chip->device,"PCIe CCID resume unavailable=%d; DVB remains available\n",reader);
    mb86H_dvb_resume(d->dvb);
    dev_info(chip->device,"PCIe PM resume initialized a fresh host epoch\n");
    return 0;
failed:
    if(rc!=-EINVAL && rc!=-ESHUTDOWN) {
        if(!d->error)d->error=rc;
        d->command_failed=true;
        retain(d);
        dev_err(chip->device,"PCIe PM resume fenced=%d; DVB remains suspended\n",rc);
    }
    mutex_unlock(chip->control_lock);
    return rc;
}

int mb86H_pcie_dvb_update_freeze(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d=chip?chip->dvb:NULL;
    if(!d || !d->dvb)return -ENODEV;
    mutex_lock(chip->control_lock);
    WRITE_ONCE(d->error_reporting,false);
    WRITE_ONCE(d->suspended,true);WRITE_ONCE(d->stopping,true);
    mutex_unlock(chip->control_lock);
    mb86H_dvb_suspend(d->dvb);pcie_unregister_reader(d);
    cancel_delayed_work_sync(&d->work);
    WRITE_ONCE(d->error_reporting,false);
    mutex_lock(chip->control_lock);
    WRITE_ONCE(d->stopping,true);
    int rc=d->halting?-ESHUTDOWN:chip->command_failed?chip->command_error:
        d->command_failed?-EIO:0;
    mutex_unlock(chip->control_lock);return rc;
}
int mb86H_pcie_dvb_update_drain(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d=chip?chip->dvb:NULL;
    int rc=0;
    if(!d)return -ENODEV;
    mutex_lock(chip->control_lock);
    WRITE_ONCE(d->streaming,false);
    if(d->receiver) {
        rc=mb86H_pcie_transport_ops.receive_stop(chip,d->receiver);
        if(!rc)d->receiver=NULL;
    }
    if(rc) {if(!d->error)d->error=rc;retain(d);}
    mutex_unlock(chip->control_lock);
    cancel_delayed_work_sync(&d->work);return rc;
}
int mb86H_pcie_dvb_update_reinitialize(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d=chip?chip->dvb:NULL;
    u32 sequence;
    struct mb86H_source_state state;
    int rc;
    if(!d || !d->suspended || d->receiver || chip->command_failed)return -EBUSY;
    sequence=chip->session.sequence;mb86H_session_reset(&chip->session);
    chip->session.sequence=sequence;chip->session.tune_timeout_ms=120000u;
    rc=resume_contract_locked(d,true);
    if(!rc)rc=mb86H_session_initialize(&chip->session,&session_ops,d);
    if(!rc)rc=mb86H_device_query_state(&chip->session,&session_ops,d,0,&state);
    if(rc)return rc;
    if(state.error || state.owner_error)return state.error?state.error:state.owner_error;
    d->handoff_owned=!!(state.flags&MB86H_DEVICE_STATE_COLD_REQUIRED);
    if(d->handoff_owned && !(state.flags&MB86H_DEVICE_STATE_OWNED))return -EPROTO;
    d->error=0;d->command_failed=false;d->shutdown_attempted=false;
    d->window_sequence=0;atomic64_set(&d->completed,0);atomic_set(&d->receive_error,0);
    mb86H_card_init(&d->card,&pcie_card_ops,d);return 0;
}
void mb86H_pcie_dvb_update_finish(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d=chip->dvb;
    WRITE_ONCE(d->suspended,false);WRITE_ONCE(d->stopping,false);
    mb86H_dvb_resume(d->dvb);
    if(d->handoff_owned)retain(d);
    else if(d->retained_reference) {d->retained_reference=false;module_put(THIS_MODULE);}
    int rc=pcie_register_reader(d);
    if(rc)dev_warn(chip->device,"PCIe update CCID unavailable=%d; DVB remains available\n",rc);
}

int mb86H_pcie_dvb_attach(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d;
    struct mb86H_device_overview overview;
    int rc;
    unsigned source;
    if(!chip || chip->index || !chip->control_lock || chip->dvb)return -EINVAL;
    d=kzalloc(sizeof(*d),GFP_KERNEL);if(!d)return -ENOMEM;
    d->chip=chip;INIT_DELAYED_WORK(&d->work,service);
    atomic64_set(&d->completed,0);atomic_set(&d->receive_error,0);
    mb86H_card_init(&d->card,&pcie_card_ops,d);
    chip->dvb=d;
    mutex_lock(chip->control_lock);
    rc=mb86H_session_prepare(&chip->session,&session_ops,d,&overview);
    if(rc) {d->command_failed=true;d->error=rc;}
    if(!rc && (!(overview.rf_mask&1u) || (overview.rf_mask&~3u) ||
       (overview.stream_mask&~overview.rf_mask)))rc=-EOPNOTSUPP;
    if(!rc)d->stream_mask=overview.stream_mask;
    for(source=0;!rc && source<MB86H_CHANNEL_COUNT;++source) {
        struct mb86H_source_descriptor *desc=&d->source[source];
        if(!(overview.rf_mask&(1u<<source)))continue;
        rc=mb86H_device_query_source(&chip->session,&session_ops,d,source,desc);
        if(!rc && (overview.stream_mask&(1u<<source)) && (desc->record_size!=MB86H_TS_PACKET_BYTES ||
           desc->stream_format!=MB86H_STREAM_FORMAT_RAW_TS || !desc->window_records ||
           desc->window_records>MB86H_PCIE_RECEIVE_MAX_BYTES/MB86H_TS_PACKET_BYTES ||
           (source && desc->window_records!=d->source[0].window_records)))rc=-EOPNOTSUPP;
        if(!rc)d->caps[source]=(struct mb86H_dvb_caps){.frequency_min=desc->frequency_min,
            .frequency_max=desc->frequency_max,.present=1,.record_size=desc->record_size,
            .auto_tsid=!!(desc->flags&MB86H_DEVICE_QUERY_AUTO_TSID),.mux_channel=source};
    }
    if(!rc) {
        d->bytes=overview.stream_mask?d->source[0].window_records*MB86H_TS_PACKET_BYTES:0;
        if(d->bytes&3u)rc=-EPROTO;
    }
    if(!rc) {
        chip->session.tune_timeout_ms=120000u;
        rc=mb86H_session_initialize(&chip->session,&session_ops,d);
    }
    mutex_unlock(chip->control_lock);
    if(rc)goto failed;
    d->buffer=kmalloc(d->bytes,GFP_KERNEL);if(!d->buffer){rc=-ENOMEM;goto failed;}
    {
        const unsigned int stream_formats[MB86H_CHANNEL_COUNT] = {
            MB86H_STREAM_FORMAT_RAW_TS, MB86H_STREAM_FORMAT_RAW_TS,
        };
        d->dvb=mb86H_dvb_attach(chip->device,chip->profile->name,d->caps,
            stream_formats,&dvb_ops,d);
    }
    if(IS_ERR(d->dvb)){rc=PTR_ERR(d->dvb);d->dvb=NULL;goto failed;}
    rc=pcie_register_reader(d);
    if(rc)dev_warn(chip->device,"PCIe CCID unavailable=%d; DVB remains available\n",rc);
    dev_info(chip->device,"PCIe primary DVB registered: raw188 window=%u delivery_mask=%#x\n",
        d->source[0].window_records,overview.rf_mask);
    return 0;
failed:
    dvb_halt(d);
    if(d->halt_error || d->receiver) {
        dev_err(chip->device,"PCIe DVB attach failed=%d cleanup=%d; owner retained\n",rc,d->halt_error);
        return rc;
    }
    chip->dvb=NULL;kfree(d->buffer);kfree(d);return rc;
}
int mb86H_pcie_dvb_detach(struct pcie_chip *chip)
{
    struct mb86H_pcie_dvb *d=chip?chip->dvb:NULL;
    if(!d)return 0;
    if(d->dvb) {mb86H_dvb_detach(d->dvb);d->dvb=NULL;} else dvb_halt(d);
    if(d->halt_error || d->receiver)return d->halt_error?d->halt_error:-EBUSY;
    chip->dvb=NULL;kfree(d->buffer);kfree(d);return 0;
}
