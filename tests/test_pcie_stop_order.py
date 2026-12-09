#!/usr/bin/env python3
"""Exercise actual DVB retirement before RX cancellation and dirty-owner waits."""
import argparse
from pathlib import Path
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--out', type=Path, required=True)
p.add_argument('--cc', default='cc')
a = p.parse_args()
root = Path(__file__).resolve().parents[1]
primary = (root/'pcie/linux/dvb.c').read_text()
primary = primary[primary.index('static int drain_locked('):primary.index('static int stop_locked(')]
child = (root/'pcie/linux/dvb_child.c').read_text()
stop = child[child.index('static int stop_child_capture('):child.index('static int receive_child(')]
drain = child[child.index('static int drain_child_locked('):child.index('static void child_work(')]
prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <stddef.h>
#include "mb86H/protocol/constants.h"
typedef uint32_t u32;
#define WRITE_ONCE(v,x) ((v)=(x))
struct mb86H_session {bool request_valid;unsigned source,generation;};
struct pcie_chip {void *device;struct mb86H_session session;};
struct mb86H_pcie_dvb {struct pcie_chip *chip;void *receiver;bool streaming,command_failed,recoverable_error;int error;};
struct child_endpoint {int unused;};
struct mb86H_pcie_child_dvb {
    struct pcie_chip *child;struct child_endpoint child_endpoint;
    void *receiver,*dvb;bool streaming,command_failed,child_port_started,child_capture_started,cold_required,receive_timeout_drained;
    int error;
};
struct mb86H_xsw_child_status {unsigned phase,cold_required;int error;};
static unsigned stop_calls,wait_calls,rx_calls,services,parent_calls,retained,queries;
static int fw_error,rx_error,child_error;
static bool retired,require_retired,unsupported_service;
static void reset(void)
{stop_calls=wait_calls=rx_calls=services=parent_calls=retained=queries=0;
 fw_error=rx_error=child_error=0;retired=false;require_retired=true;unsupported_service=false;}
static int rx_stop(void *chip,void *receiver)
{assert(chip && receiver);assert(!require_retired || retired);++rx_calls;return rx_error;}
static const struct {int (*receive_stop)(void *,void *);} mb86H_pcie_transport_ops={rx_stop};
static const int session_ops=0;
static int mb86H_session_stop(struct mb86H_session *s,const int *ops,void *d,unsigned source)
{(void)s;(void)ops;(void)d;assert(source==1);++stop_calls;return fw_error;}
static int mb86H_session_wait_stopped(struct mb86H_session *s,const int *ops,void *d)
{(void)s;(void)ops;(void)d;++wait_calls;retired=true;return 0;}
static void retain(struct mb86H_pcie_dvb *d){(void)d;++retained;}
static void observe_stop_failure(struct mb86H_pcie_dvb *d){assert(!d->command_failed);}
static void dev_err(void *d,const char *format,...){(void)d;(void)format;}
static void dev_info(void *d,const char *format,...){(void)d;(void)format;}
static u32 child_now(void *d){(void)d;return services*10;}
static void child_poll_yield(struct mb86H_pcie_child_dvb *d,unsigned ms){(void)d;assert(ms==2);}
static int child_action(struct mb86H_pcie_child_dvb *d,unsigned action,struct mb86H_xsw_child_status *s)
{
    if(action==MB86H_PCIE_CHILD_STREAM_STOP) {
        ++stop_calls;
        if(child_error){d->command_failed=true;d->error=child_error;return child_error;}
    } else {assert(action==MB86H_PCIE_CHILD_STREAM_STATUS);++queries;}
    /* Dirty throughout STOPPING: this is not yet retirement. */
    *s=(struct mb86H_xsw_child_status){.phase=services<2?4:5,.cold_required=1};
    if(s->phase==5)retired=true;
    return 0;
}
static int service_endpoint(struct child_endpoint *e)
{(void)e;++services;return unsupported_service && services==2?MB86H_FE_UNSUPPORTED:0;}
static int stop_parent_rf(struct mb86H_pcie_child_dvb *d){(void)d;assert(rx_calls==1);++parent_calls;return 0;}
static void child_retain(struct mb86H_pcie_child_dvb *d){(void)d;++retained;}
static void mb86H_dvb_stream_error(void *d,int rc){assert(d && rc);}
'''
suffix = r'''
int main(void)
{
    struct pcie_chip chip={.session={.request_valid=true,.source=1}};
    struct mb86H_pcie_dvb p;
    struct mb86H_pcie_child_dvb c;
    reset();p=(struct mb86H_pcie_dvb){.chip=&chip,.receiver=&chip,.streaming=true};
    assert(!drain_locked(&p,true) && !p.receiver && !p.streaming);
    assert(stop_calls==1 && wait_calls==1 && rx_calls==1 && !retained);
    reset();fw_error=-EIO;require_retired=false;
    p=(struct mb86H_pcie_dvb){.chip=&chip,.receiver=&chip,.streaming=true};
    assert(drain_locked(&p,true)==-EIO && !p.receiver && retained==1);
    assert(stop_calls==1 && !wait_calls && rx_calls==1);
    reset();rx_error=-EIO;
    p=(struct mb86H_pcie_dvb){.chip=&chip,.receiver=&chip,.streaming=true};
    assert(drain_locked(&p,true)==-EIO && p.receiver && retired && retained==1);
    for(unsigned unsupported=0;unsupported<2;++unsupported) {
        reset();unsupported_service=unsupported;
        c=(struct mb86H_pcie_child_dvb){.child=&chip,.receiver=&chip,.dvb=&chip,
            .streaming=true,.child_port_started=true,.child_capture_started=true};
        assert(drain_child_locked(&c)==-EOPNOTSUPP);
        assert(c.cold_required && !c.receiver && !c.streaming && retained==1);
        assert(stop_calls==1 && services==2 && rx_calls==1 && parent_calls==1);
        unsigned before=stop_calls;assert(stop_child_capture(&c)==-EOPNOTSUPP && stop_calls==before);
    }
    reset();child_error=-EIO;require_retired=false;
    c=(struct mb86H_pcie_child_dvb){.child=&chip,.receiver=&chip,.dvb=&chip,
        .streaming=true,.child_port_started=true};
    assert(drain_child_locked(&c)==-EIO && !c.receiver && retained==1);
    assert(stop_calls==1 && !services && !queries && rx_calls==1 && !parent_calls);
    return 0;
}
'''
a.out.parent.mkdir(parents=True, exist_ok=True)
source = a.out.with_suffix('.c')
source.write_text(prefix+primary+stop+drain+suffix)
subprocess.run([a.cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-I'+str(root/'include'), str(source), '-o', str(a.out)], check=True)
subprocess.run([str(a.out.resolve())], check=True)
print('firmware retirement, RX cancellation, and retained-error ordering passed')
