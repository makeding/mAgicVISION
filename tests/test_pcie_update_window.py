#!/usr/bin/env python3
"""Check the actual drained-owner window refresh and allocation failure paths."""
import argparse
from pathlib import Path
import subprocess

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--out', type=Path, required=True)
p.add_argument('--cc', default='cc')
a = p.parse_args()
root = Path(__file__).resolve().parents[1]
primary = (root/'pcie/linux/dvb.c').read_text()
primary = primary[primary.index('static bool source_same('):primary.index('int mb86H_pcie_dvb_suspend(')]
child = (root/'pcie/linux/dvb_child.c').read_text()
child = child[child.index('static int child_set_window('):child.index('static void child_parent_rf_failure_snapshot(')]
prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "mb86H/device_query.h"
#include "mb86H/pcie/receive.h"
typedef uint8_t u8;
#define GFP_KERNEL 0
#define CHILD_NATIVE_RECORDS 20u
struct caps {unsigned present,frequency_min,frequency_max,auto_tsid;};
struct pcie_chip {struct mb86H_session session;};
struct mb86H_pcie_dvb {
    struct pcie_chip *chip;struct caps caps[2];
    struct mb86H_source_descriptor source[2];
    size_t bytes;u8 *buffer;void *receiver;bool suspended;
};
struct mb86H_pcie_child_dvb {
    struct caps caps[2];size_t bytes;u8 *buffer;void *receiver;unsigned window_records;
};
static struct mb86H_source_descriptor advertised[2];
static bool allocation_fails;
static const struct mb86H_session_ops session_ops={0};
static void *kmalloc(size_t n,int flags){(void)flags;return allocation_fails?NULL:malloc(n);}
static void kfree(void *p){free(p);}
int mb86H_session_prepare(struct mb86H_session *s,const struct mb86H_session_ops *o,
                          void *context,struct mb86H_device_overview *v)
{(void)s;(void)o;(void)context;*v=(struct mb86H_device_overview){.rf_mask=3,.stream_mask=3};return 0;}
int mb86H_device_query_source(struct mb86H_session *s,const struct mb86H_session_ops *o,
                              void *context,unsigned source,struct mb86H_source_descriptor *v)
{(void)s;(void)o;(void)context;assert(source<2);*v=advertised[source];return 0;}
'''
suffix = r'''
int main(void)
{
    struct pcie_chip chip={0};
    struct mb86H_pcie_dvb d={.chip=&chip,.suspended=true};
    struct mb86H_pcie_child_dvb c={0};
    struct mb86H_source_descriptor old={.frequency_min=1,.frequency_max=2,
        .frequency_step=1,.record_size=188,.stream_format=MB86H_STREAM_FORMAT_RAW_TS,
        .window_records=1280};
    u8 *saved;
    for(unsigned i=0;i<2;++i){d.caps[i].present=1;d.source[i]=advertised[i]=old;}
    d.bytes=1280*188;d.buffer=malloc(d.bytes);assert(d.buffer);
    assert(!resume_contract_locked(&d,false));
    advertised[0].window_records=advertised[1].window_records=640;
    saved=d.buffer;
    assert(resume_contract_locked(&d,false)==-ESTALE);
    assert(d.buffer==saved && d.bytes==1280*188 && d.source[0].window_records==1280);
    allocation_fails=true;
    assert(resume_contract_locked(&d,true)==-ENOMEM);
    assert(d.buffer==saved && d.bytes==1280*188 && d.source[1].window_records==1280);
    allocation_fails=false;
    assert(!resume_contract_locked(&d,true));
    assert(d.bytes==640*188 && d.source[0].window_records==640 && d.source[1].window_records==640);
    saved=d.buffer;advertised[1].window_records=320;
    assert(resume_contract_locked(&d,true)==-EPROTO && d.buffer==saved && d.bytes==640*188);
    advertised[1].window_records=640;advertised[0].frequency_max=3;
    assert(resume_contract_locked(&d,true)==-ESTALE && d.buffer==saved);
    advertised[0].frequency_max=2;advertised[0].window_records=advertised[1].window_records=1280;
    d.receiver=&chip;
    assert(resume_contract_locked(&d,true)==-EBUSY && d.buffer==saved);
    d.receiver=NULL;assert(!resume_contract_locked(&d,true) && d.bytes==1280*188);
    assert(!child_set_window(&c,advertised) && c.window_records==1280 && c.bytes==1280*188);
    advertised[0].window_records=advertised[1].window_records=640;saved=c.buffer;
    allocation_fails=true;
    assert(child_set_window(&c,advertised)==-ENOMEM && c.buffer==saved && c.window_records==1280);
    allocation_fails=false;assert(!child_set_window(&c,advertised) && c.window_records==640 && c.bytes==640*188);
    saved=c.buffer;advertised[1].window_records=320;
    assert(child_set_window(&c,advertised)==-EPROTO && c.buffer==saved);
    advertised[0].window_records=advertised[1].window_records=21;
    assert(child_set_window(&c,advertised)==-EPROTO && c.buffer==saved);
    advertised[0].window_records=advertised[1].window_records=1280;
    c.receiver=&chip;assert(child_set_window(&c,advertised)==-EBUSY && c.buffer==saved);
    c.receiver=NULL;assert(!child_set_window(&c,advertised) && c.window_records==1280);
    free(d.buffer);free(c.buffer);return 0;
}
'''
a.out.parent.mkdir(parents=True, exist_ok=True)
source = a.out.with_suffix('.c')
source.write_text(prefix+primary+child+suffix)
subprocess.run([a.cc, '-std=c11', '-Wall', '-Wextra', '-Werror',
                '-I'+str(root/'include'), str(source), '-o', str(a.out)], check=True)
subprocess.run([str(a.out.resolve())], check=True)
print('drained owner window refresh and allocation failures passed')
