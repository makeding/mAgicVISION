#!/usr/bin/env python3
"""Run actual RX work with separate coherent/output buffers and mocked DMA."""
import argparse,subprocess
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--out',type=Path,required=True);p.add_argument('--cc',default='cc')
a=p.parse_args();root=Path(__file__).resolve().parents[1]
s=(root/'pcie/linux/receive.c').read_text();body=s[s.index('static void receive_work('):s.index('static void release(')]
prefix=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <errno.h>
struct work_struct {int unused;};
struct delayed_work {struct work_struct work;};
struct chip {void *device;unsigned index;};
struct mb86H_pcie_receive {bool active;};
struct mb86H_pcie_receive_result {unsigned status,control;};
struct pcie_receive_worker {
 struct chip *chip;struct mb86H_pcie_receive receive;struct delayed_work work;
 void *cpu;uint8_t *output;size_t bytes;unsigned long deadline;
 bool stopping,probe,stop_snapshot;unsigned armed;
 int (*callback)(void *,int,const uint8_t *,size_t);void *opaque;
};
static unsigned long jiffies;
static int poll_result=1,submit_error,callback_result;
static bool stop_callback;
static unsigned submits,calls,valid_calls,scheduled;
static uint8_t expected[8];
#define READ_ONCE(x) (x)
#define time_after_eq(a,b) ((long)((a)-(b))>=0)
#define container_of(x,t,m) ((t *)((char *)(x)-offsetof(t,m)))
#define to_delayed_work(x) ((struct delayed_work *)(x))
#define dma_rmb() ((void)0)
#define schedule_delayed_work(w,t) (++scheduled)
static int mb86H_pcie_receive_poll(struct mb86H_pcie_receive *r,struct mb86H_pcie_receive_result *v)
{(void)r;*v=(struct mb86H_pcie_receive_result){0};return poll_result;}
static int submit(struct pcie_receive_worker *r)
{++submits;if(submit_error)return submit_error;++r->armed;r->receive.active=true;
 memset(r->cpu,0xee,r->bytes);return 0;}
static void dev_err(void *dev,const char *format,...){(void)dev;(void)format;}
static int callback(void *ctx,int status,const uint8_t *data,size_t bytes)
{
 struct pcie_receive_worker *r=ctx;++calls;
 if(status){assert(status==-EIO && !data && !bytes);return status;}
 ++valid_calls;assert(bytes==sizeof(expected) && !memcmp(data,expected,bytes));
 if(r->probe || r->stop_snapshot)assert(!submits);
 else assert(submits==1 && (submit_error || r->armed==1));
 if(stop_callback)r->stopping=true;
 return callback_result;
}
'''
main=r'''
static void run(bool probe,bool snapshot,int fail,int cancel,bool stop)
{
 struct chip chip={0};uint8_t coherent[8],output[8];
 memcpy(coherent,expected,8);memset(output,0,8);
 struct pcie_receive_worker r={.chip=&chip,.cpu=coherent,.output=output,.bytes=8,
  .deadline=100,.probe=probe,.stop_snapshot=snapshot,.callback=callback};r.opaque=&r;
 submits=calls=valid_calls=scheduled=0;submit_error=fail;callback_result=cancel;stop_callback=stop;
 receive_work(&r.work.work);assert(valid_calls==1);
 if(probe || snapshot){assert(submits==(!cancel && !stop));}
 else assert(submits==1);
 if(fail)assert(calls==2 && submits==1 && !scheduled);
 else if(cancel || stop)assert(calls==1 && !scheduled);
 else assert(calls==1 && scheduled==1 && r.armed==1);
}
int main(void)
{
 for(unsigned i=0;i<8;++i)expected[i]=(uint8_t)(i+1);
 run(false,false,0,0,false);run(false,false,-EIO,0,false);
 run(false,false,0,-ECANCELED,false);run(false,false,0,0,true);
 run(true,false,0,0,false);run(true,false,0,-ECANCELED,false);
 run(false,true,0,0,false);run(false,true,0,0,true);
 return 0;
}
'''
a.out.mkdir(parents=True,exist_ok=True);c=a.out/'receive-order.c';exe=a.out/'receive-order';c.write_text(prefix+body+main)
subprocess.run([a.cc,'-std=c11','-Wall','-Wextra','-Werror',str(c),'-o',str(exe)],check=True);subprocess.run([str(exe)],check=True)
