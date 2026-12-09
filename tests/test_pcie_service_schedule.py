#!/usr/bin/env python3
"""Run the actual two PCIe workers against RX/clock/firmware mocks."""
import argparse
from pathlib import Path
import subprocess
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--out',type=Path,required=True)
p.add_argument('--cc',default='cc')
a=p.parse_args();root=Path(__file__).resolve().parents[1]
sources=[]
for file,start,end in [('dvb.c','static void service(','static int tune('),('dvb_child.c','static void child_work(','static int child_tune(')]:
 s=(root/'pcie/linux'/file).read_text();sources.append(s[s.index(start):s.index(end)])
prefix=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include "mb86H/protocol/device_query.h"
struct work_struct {int unused;};
struct delayed_work {struct work_struct work;};
struct chip {void *device;int *control_lock;bool command_failed;struct {unsigned generation,source;} session;};
struct adapter {
 struct chip *chip,*child,*parent;void *dvb;struct delayed_work work;
 bool stopping,halting,suspended,streaming,autonomous,error_reporting;
 bool recoverable_error,receive_timeout_drained,command_failed;
 int receive_error,error,child_endpoint;unsigned generation;unsigned long status_due;
};
#define mb86H_pcie_dvb adapter
#define mb86H_pcie_child_dvb adapter
struct mb86H_xsw_child_status {int error;unsigned phase,generation;};
static unsigned long jiffies;
static unsigned grants,services,queries,stops;
static struct mb86H_source_state observed;
static int service_error;
#define READ_ONCE(x) (x)
#define WRITE_ONCE(x,y) ((x)=(y))
#define to_delayed_work(x) ((struct delayed_work *)(x))
#define container_of(x,t,m) ((t *)((char *)(x)-offsetof(t,m)))
#define mutex_lock(x) ((void)(x))
#define mutex_unlock(x) ((void)(x))
#define atomic_read(x) (*(x))
#define time_after_eq(a,b) ((long)((a)-(b))>=0)
#define msecs_to_jiffies(x) (x)
#define mod_delayed_work(q,w,t) ((void)(w),(void)(t))
#define grant_locked(d) (++grants,0)
#define grant_child(d) (++grants,0)
#define mb86H_session_service(s,o,d) (++services,service_error)
#define service_endpoint(e) (++services,service_error)
#define mb86H_device_query_state(s,o,d,c,out) (++queries,*(out)=observed,0)
#define mb86H_dvb_stream_error(d,e) ((void)(d),(void)(e))
#define child_failure_snapshot(d) ((void)(d))
#define drain_child_locked(d) (++stops,0)
#define stop_locked(d) (++stops,0)
static void dev_err(void *dev,const char *format,...){(void)dev;(void)format;}
static int child_action(struct adapter *d,unsigned action,struct mb86H_xsw_child_status *s)
{(void)action;*s=(struct mb86H_xsw_child_status){.phase=3,.generation=d->generation};return 0;}
'''
prefix+='\n'+next(line for line in (root/'pcie/linux/transport.h').read_text().splitlines()
                    if line.startswith('#define MB86H_PCIE_STREAM_STATUS_PERIOD_MS'))+'\n'
main=r'''
static void run(void (*worker)(struct work_struct *))
{
 struct chip chip={.session={.generation=7}};
 struct adapter d={.chip=&chip,.child=&chip,.streaming=true,.autonomous=true,
                   .generation=7,.status_due=100};
 observed=(struct mb86H_source_state){.generation=7,.capture_generation=7,
    .flags=MB86H_DEVICE_STATE_AUTONOMOUS_STREAM|MB86H_DEVICE_STATE_STREAM_READY|
           MB86H_DEVICE_STATE_CAPTURING};
 services=grants=queries=stops=0;jiffies=50;
 worker(&d.work.work);assert(grants==1 && !services && !queries);
 jiffies=100;worker(&d.work.work);
 assert(grants==2 && services==1 && queries==1 && d.autonomous && !stops);
 d.autonomous=false;jiffies=101;worker(&d.work.work);
 assert(grants==3 && services==2 && queries==1);
 d.autonomous=true;observed.flags&=~MB86H_DEVICE_STATE_AUTONOMOUS_STREAM;
 jiffies=d.status_due;worker(&d.work.work);assert(!d.autonomous && queries==2);
 ++jiffies;worker(&d.work.work);assert(services==4 && grants==5);
 d.receive_error=-EIO;worker(&d.work.work);
 assert(services==4 && grants==5 && stops==1 && d.stopping && d.error==-EIO);
}
int main(void){run(service);run(child_work);return 0;}
'''
a.out.mkdir(parents=True,exist_ok=True)
c=a.out/'pcie-service-schedule.c';binary=a.out/'pcie-service-schedule'
c.write_text(prefix+'\n'.join(sources)+main)
subprocess.run([a.cc,'-std=c11','-Wall','-Wextra','-Werror','-I',str(root/'include'),str(c),'-o',str(binary)],check=True)
subprocess.run([str(binary)],check=True)
