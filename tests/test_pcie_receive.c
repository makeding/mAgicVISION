/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <string.h>
#include "mb86H/pcie/receive.h"
struct mock { uint32_t r[0x200],address[32],value[32]; unsigned writes,reads,delays,fail_write; };
static int rd(void *p,uint32_t a,uint32_t *v){struct mock*m=p;++m->reads;*v=m->r[(a>>2)&0x1ff];return 0;}
static int wr(void *p,uint32_t a,uint32_t v){struct mock*m=p;assert(m->writes<32);m->address[m->writes]=a;m->value[m->writes]=v;m->r[(a>>2)&0x1ff]=v;++m->writes;return m->writes==m->fail_write?-EIO:0;}
static void delay(void*p,unsigned u){(void)u;++((struct mock*)p)->delays;}
static const struct mb86H_pcie_receive_io io={rd,wr,delay};
int main(void){
 struct mock m={0};struct mb86H_pcie_receive r={&io,&m,0,0,0};struct mb86H_pcie_receive_result o;
 m.r[(0x1e010c>>2)&0x1ff]=0xc00f0000u; /* disabled board-event sources */
 assert(!mb86H_pcie_receive_submit(&r,0x12340000,188*10,&o));
 assert(r.active&&m.r[(0x1e0a28>>2)&0x1ff]==0x40000000u);
 assert(m.r[(0x1e0a30>>2)&0x1ff]==0x12340002u&&m.r[(0x1e0a34>>2)&0x1ff]==(1880u|3u));
 m=(struct mock){0};r=(struct mb86H_pcie_receive){&io,&m,0,0,0};
 assert(!mb86H_pcie_receive_submit(&r,0x12340000,240640,&o));
 assert(r.active&&m.r[(0x1e0a34>>2)&0x1ff]==(240640u|3u));
 m=(struct mock){0};r=(struct mb86H_pcie_receive){&io,&m,0,0,0};
 assert(mb86H_pcie_receive_submit(&r,0x12340000,
        MB86H_PCIE_RECEIVE_MAX_BYTES+4u,&o)==-EINVAL);
 assert(!m.reads&&!m.writes&&!r.active);
 m.r[(0x1e010c>>2)&0x1ff]=0x80000002u;m.r[(0x1e0110>>2)&0x1ff]=2;
 m.r[(0x1e0800>>2)&0x1ff]=0;
 assert(mb86H_pcie_receive_poll(&r,&o)==1&&o.acknowledged==2);
 r.active=1;m.r[(0x1e0818>>2)&0x1ff]=2;m.r[(0x1e0800>>2)&0x1ff]=0;
 assert(!mb86H_pcie_receive_stop(&r,&o)&&!r.active&&o.acknowledged==2);
 r.chip=1;assert(!mb86H_pcie_receive_submit(&r,0x12340000ULL,188,&o));
 assert(m.r[(0x1e0a3c>>2)&0x1ff]==0x40000000u&&m.r[(0x1e0a40>>2)&0x1ff]==0x400u);
 r.active=0;assert(mb86H_pcie_receive_submit(&r,0xffffffffULL-3u,8,&o)==-EINVAL);
 m=(struct mock){.fail_write=1};r=(struct mb86H_pcie_receive){&io,&m,0,0,0};
 assert(mb86H_pcie_receive_submit(&r,0x12340000,188,&o)==-EIO&&r.active);
 m=(struct mock){0};r=(struct mb86H_pcie_receive){&io,&m,0,1,0};
 m.r[(0x1e010c>>2)&0x1ff]=2;m.r[(0x1e0800>>2)&0x1ff]=0x8000;
 assert(mb86H_pcie_receive_poll(&r,&o)==0&&r.active);
 m.r[(0x1e0800>>2)&0x1ff]=0;
 assert(mb86H_pcie_receive_poll(&r,&o)==1&&!r.active);
 r.active=1;m.r[(0x1e0818>>2)&0x1ff]=3;m.r[(0x1e0800>>2)&0x1ff]=0x8000;
 assert(mb86H_pcie_receive_stop(&r,&o)==-ETIMEDOUT&&r.active);
 m=(struct mock){0};r=(struct mb86H_pcie_receive){&io,&m,0,0,0};
 m.r[(0x1e010c>>2)&0x1ff]=m.r[(0x1e0110>>2)&0x1ff]=0x80000000u;
 assert(mb86H_pcie_receive_submit(&r,0x12340000,188,&o)==-EAGAIN);
 assert(!r.active&&!m.writes);
 /* Sibling control start must discard prior control bits, use the same
  * descriptor/selector, and retain the one existing owner on every failure. */
 for(unsigned chip=0;chip<2;++chip) {
  uint32_t ctl=chip?0x1e0820u:0x1e0800u,slot=chip?0x3cu:0x28u;
  m=(struct mock){0};r=(struct mb86H_pcie_receive){&io,&m,chip,0,MB86H_PCIE_RX_CONTROL_PIXELA};
  m.r[(ctl>>2)&0x1ff]=0x80380000u;
  assert(!mb86H_pcie_receive_submit(&r,0x12340000,192,&o));
  assert(r.active&&m.writes==8&&m.reads==3);
  for(unsigned i=5;i<8;++i)assert(m.address[i]==ctl);
  assert(m.value[5]==(0x40001000u|slot)&&m.value[6]==slot&&m.value[7]==(0x8000u|slot));
  assert(o.control==(0x8000u|slot));
 }
 for(unsigned failure=6;failure<=8;++failure) {
  m=(struct mock){.fail_write=failure};r=(struct mb86H_pcie_receive){&io,&m,0,0,MB86H_PCIE_RX_CONTROL_PIXELA};
  assert(mb86H_pcie_receive_submit(&r,0x12340000,192,&o)==-EIO);
  assert(r.active&&m.writes==failure);
  m.fail_write=0;m.r[(0x1e0818>>2)&0x1ff]=2;m.r[(0x1e0800>>2)&0x1ff]=0;
  assert(!mb86H_pcie_receive_stop(&r,&o)&&!r.active);
 }
 m=(struct mock){0};r=(struct mb86H_pcie_receive){&io,&m,0,0,2};
 assert(mb86H_pcie_receive_submit(&r,0x12340000,192,&o)==-EINVAL);
 assert(!m.reads&&!m.writes&&!r.active);
 /* One completed DMA has been rearmed, but its callback is not published. */
 assert(mb86H_pcie_receive_credit_ready(13,15,14)==0);
 assert(mb86H_pcie_receive_credit_ready(14,15,14)==1);
 /* Completion published before a stale arm snapshot: wait, do not grant. */
 assert(mb86H_pcie_receive_credit_ready(14,14,14)==0);
 assert(mb86H_pcie_receive_credit_ready(15,16,14)==-1);
 assert(mb86H_pcie_receive_credit_ready(14,16,14)==-1);
 assert(mb86H_pcie_receive_credit_ready(0,1,0)==1);
 assert(mb86H_pcie_receive_credit_ready(0xffffffffu,0x100000000ull,0xffffffffu)==1);
 return 0;
}
