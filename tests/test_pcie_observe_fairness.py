#!/usr/bin/env python3
"""Run the actual stream observer; require one control-lock hold per RPC."""
import argparse,subprocess
from pathlib import Path
p=argparse.ArgumentParser(description=__doc__);p.add_argument('--out',type=Path,required=True);p.add_argument('--cc',default='cc')
a=p.parse_args();root=Path(__file__).resolve().parents[1]
s=(root/'pcie/linux/transport.c').read_text();body=s[s.index('static ssize_t stream_status_show('):s.index('static DEVICE_ATTR_RO(stream_status);')]
prefix=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <sys/types.h>
#include "mb86H/protocol/constants.h"
#include "device/gv_mvp_xsw/pci.h"
typedef uint8_t u8;
struct device {int unused;};struct device_attribute {int unused;};
struct chip {int unused;};
struct pcie_dual_board {int update_lock,control_lock;bool removing,pm_suspended;struct chip chip[2];};
static struct pcie_dual_board board;
static unsigned update_depth,control_depth,holds,calls,progress,fail_at,source_pages,error_pages;
#define to_pci_dev(d) (d)
#define pci_get_drvdata(d) ((void)(d),&board)
#define ARRAY_SIZE(a) (sizeof(a)/sizeof((a)[0]))
static void mutex_lock(int *lock)
{if(lock==&board.update_lock){assert(!update_depth);++update_depth;}
 else{assert(lock==&board.control_lock && update_depth==1 && !control_depth);++control_depth;++holds;}}
static void mutex_unlock(int *lock)
{if(lock==&board.update_lock){assert(update_depth==1 && !control_depth);--update_depth;}
 else{assert(control_depth==1);--control_depth;++progress;}}
static int observe(struct chip *c,unsigned page,unsigned offset,u8 response[64])
{(void)c;(void)response;assert(!offset || (page==MB86H_XSW_STATUS_PAGE_INPUT_ERROR && offset==32));
 assert(update_depth==1 && control_depth==1 && holds==calls+1);
 ++calls;if(page==MB86H_XSW_STATUS_PAGE_SOURCE_DIGEST)++source_pages;
 if(page==MB86H_XSW_STATUS_PAGE_INPUT_ERROR)++error_pages;
 return calls==fail_at?-EIO:0;}
#define mb86H_pcie_child_observe_stream observe
#define mb86H_pcie_dvb_observe_stream observe
static int sysfs_emit_at(char *buffer,ssize_t at,const char *format,...)
{(void)buffer;(void)at;(void)format;return 10;}
'''
main=r'''
static void reset(void){update_depth=control_depth=holds=calls=progress=fail_at=source_pages=error_pages=0;board.removing=board.pm_suspended=false;}
int main(void){
 struct device dev={0};char buffer[4096];reset();
 assert(stream_status_show(&dev,0,buffer)==140 && calls==14 && holds==14 && progress==14);
 assert(source_pages==2 && error_pages==4 && !update_depth && !control_depth);
 reset();fail_at=2;assert(stream_status_show(&dev,0,buffer)==20 && calls==2 && holds==2);
 assert(!update_depth && !control_depth);
 reset();board.pm_suspended=true;assert(stream_status_show(&dev,0,buffer)==-EBUSY && !calls && !holds);
 assert(!update_depth && !control_depth);return 0;
}
'''
a.out.mkdir(parents=True,exist_ok=True);c=a.out/'observe-fairness.c';exe=a.out/'observe-fairness';c.write_text(prefix+body+main)
subprocess.run([a.cc,'-std=c11','-Wall','-Wextra','-Werror','-I',str(root),'-I',str(root/'include'),str(c),'-o',str(exe)],check=True);subprocess.run([str(exe)],check=True)
