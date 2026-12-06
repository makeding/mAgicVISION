#!/usr/bin/env python3
"""Exercise the real dual-update handler's prepare/drain/program/resume order."""
import argparse
from pathlib import Path
import subprocess
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--out',type=Path,required=True);p.add_argument('--cc',default='cc')
a=p.parse_args();root=Path(__file__).resolve().parents[1]
s=(root/'pcie/linux/transport.c').read_text()
handler=s[s.index('static ssize_t resident_update_store('):s.index('static DEVICE_ATTR_WO(resident_update);')]
prefix=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/types.h>
#include <errno.h>
#include "mb86H/protocol/constants.h"
#define PAGE_SIZE 4096
#define THIS_MODULE 0
#define GFP_KERNEL 0
typedef uint8_t u8;
struct mutex {int held;};
struct device {int unused;};struct device_attribute {int unused;};
struct session {uint32_t sequence;};
struct pcie_chip {unsigned index;void *dvb,*child_dvb;struct session session;};
struct pcie_dual_board {bool removing;struct pcie_chip chip[2];struct mutex control_lock,update_lock;};
struct pci_dev {struct pcie_dual_board *data;};
struct firmware {const u8 *data;size_t size;};
static struct pcie_dual_board board;static struct pci_dev pci;
static const u8 image[]={0};static const struct firmware firmware={image,MB86H_RESIDENT_BYTES};
static int failure,refs,released;static char trace[128],last_log[256];
static void step(char kind,unsigned chip) {size_t n=strlen(trace);trace[n]=kind;trace[n+1]=(char)('0'+chip);trace[n+2]=0;}
static struct pci_dev *to_pci_dev(struct device *d){(void)d;return &pci;}
static struct pcie_dual_board *pci_get_drvdata(struct pci_dev *d){return d->data;}
static int try_module_get(int m){(void)m;++refs;return 1;}
static void module_put(int m){(void)m;--refs;assert(refs>=0);}
static char *kmemdup_nul(const char *s,size_t n,int f){(void)f;char *p=malloc(n+1);memcpy(p,s,n);p[n]=0;return p;}
static void kfree(void *p){free(p);}
static char *strim(char *s){size_t n=strlen(s);while(n && s[n-1]=='\n')s[--n]=0;return s;}
static void mutex_lock(struct mutex *m){assert(!m->held);m->held=1;}
static void mutex_unlock(struct mutex *m){assert(m->held);m->held=0;}
static void dev_info(struct device *d,const char *fmt,...){(void)d;va_list a;va_start(a,fmt);vsnprintf(last_log,sizeof(last_log),fmt,a);va_end(a);}
static int request_firmware_direct(const struct firmware **f,const char *name,struct device *d)
{(void)d;assert(!strcmp(name,"test.bin"));if(failure==1)return -ENOENT;*f=&firmware;return 0;}
static void release_firmware(const struct firmware *f){assert(f==&firmware && !released);released=1;}
static int mb86H_resident_image_validate(const u8 *p){assert(p==image && !trace[0]);return 0;}
static int mb86H_pcie_child_update_freeze(struct pcie_chip *c){assert(!board.control_lock.held);step('F',c->index);return 0;}
static int mb86H_pcie_dvb_update_freeze(struct pcie_chip *c){assert(!board.control_lock.held);step('F',c->index);return 0;}
static int mb86H_pcie_prepare_update(struct pcie_chip *c)
{assert(board.control_lock.held);step('P',c->index);return failure==2 && c->index==0?-EIO:0;}
static int mb86H_pcie_child_update_drain(struct pcie_chip *c){assert(!board.control_lock.held);step('D',c->index);return failure==3?-ETIMEDOUT:0;}
static int mb86H_pcie_dvb_update_drain(struct pcie_chip *c){assert(!board.control_lock.held);step('D',c->index);return 0;}
static int mb86H_pcie_hot_update_image(struct pcie_chip *c,const u8 *p,size_t n,uint32_t *sequence)
{assert(board.control_lock.held && p==image && n==firmware.size && !released && sequence==&c->session.sequence);step('W',c->index);return failure==4 && c->index==0?-EIO:0;}
static int mb86H_pcie_dvb_update_reinitialize(struct pcie_chip *c){assert(board.control_lock.held);step('I',c->index);return 0;}
static int mb86H_pcie_child_update_reinitialize(struct pcie_chip *c){assert(board.control_lock.held);step('I',c->index);return failure==5?-EPROTO:0;}
static void mb86H_pcie_dvb_update_finish(struct pcie_chip *c){assert(!board.control_lock.held);step('R',c->index);}
static void mb86H_pcie_child_update_finish(struct pcie_chip *c){assert(!board.control_lock.held);step('R',c->index);}
'''
suffix=r'''
int main(void)
{
    const char *expected[]={"F1F0P1P0D1D0W1W0I0I1R0R1","","F1F0P1P0D1D0","F1F0P1P0D1D0","F1F0P1P0D1D0W1W0","F1F0P1P0D1D0W1W0I0I1"};
    struct device dev={0};
    for(failure=0;failure<6;++failure) {
        board=(struct pcie_dual_board){0};board.chip[0].index=0;board.chip[1].index=1;
        board.chip[0].dvb=&board;board.chip[1].child_dvb=&board;pci.data=&board;
        trace[0]=last_log[0]=0;refs=released=0;
        ssize_t rc=resident_update_store(&dev,NULL,"test.bin\n",9);
        assert((failure?rc<0:rc==9) && refs==0 && !board.update_lock.held && !board.control_lock.held);
        assert(!strcmp(trace,expected[failure]));
        assert(released==(failure!=1));
        if(failure==1)assert(strstr(last_log,"update not started"));
        else if(failure)assert(strstr(last_log,"DVB remains fenced"));
        else assert(strstr(last_log,"both DVB owners resumed"));
    }
    return 0;
}
'''
a.out.parent.mkdir(parents=True,exist_ok=True);source=a.out.with_suffix('.c');source.write_text(prefix+handler+suffix)
subprocess.run([a.cc,'-std=c11','-Wall','-Wextra','-Werror','-I'+str(root/'include'),str(source),'-o',str(a.out)],check=True)
subprocess.run([str(a.out)],check=True)
print('dual resident update order and failure fences passed')
