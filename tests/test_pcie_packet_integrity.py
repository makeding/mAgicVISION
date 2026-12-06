#!/usr/bin/env python3
"""Exercise the actual kernel mailbox exchange with bounded fake window I/O."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--cc', default='cc')
parser.add_argument('--out', required=True, type=Path)
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
source = (root / 'pcie/linux/boot.c').read_text()
wait = source[source.index('static int wait_commit_observed('):
              source.index('\n/* Fixed primary cold-boot observations.')]
exchange = source[source.index('int mb86H_pcie_packet_exchange('):
                  source.index('\nint mb86H_pcie_native_exchange(')]
valid = source[source.index('static bool debug_packet_valid('):
               source.index('\nstatic int debug_packet(',source.index('static bool debug_packet_valid('))]
harness = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include "mb86H/protocol.h"
typedef uint8_t u8;
typedef uint32_t u32;
struct pcie_chip { unsigned index; void *dvb; void *child_dvb; };
static unsigned long jiffies;
#define msecs_to_jiffies(n) (n)
#define time_before(a,b) ((a)<(b))
static void usleep_range(unsigned a,unsigned b) {(void)a;(void)b;jiffies+=1000;}
static void log_message(const char *format,...) {(void)format;}
#define pr_info log_message
#define pr_err log_message
static u8 mailbox[64];
static unsigned writes,reads,commits;
static int mismatch,read_error,write_error;
static bool timeout_response,bad_response,unstable_response;
static int write_word(struct pcie_chip *c,u32 address,u32 value)
{
    (void)c;
    if(address==MB86H_PCIE_COMMIT_INTERNAL) {
        ++commits;
        mb86H_debug_u32be_put(mailbox+8,MB86H_DEBUG_OK);
        if(bad_response)mailbox[0]^=1;
        return 0;
    }
    unsigned offset=address-MB86H_PCIE_PACKET_INTERNAL;
    assert(offset<64 && !(offset&1));
    ++writes;
    if((int)offset==write_error)return -ENODEV;
    mailbox[offset]=value>>8;mailbox[offset+1]=value;
    return 0;
}
static int read_word(struct pcie_chip *c,u32 address,u32 *value)
{
    (void)c;
    if(address==MB86H_PCIE_COMMIT_INTERNAL) {
        *value=commits && timeout_response ? MB86H_PCIE_REQUEST_COMMIT :
                                            MB86H_PCIE_RESPONSE_COMMIT;
        return 0;
    }
    unsigned offset=address-MB86H_PCIE_PACKET_INTERNAL;
    assert(offset<64 && !(offset&1));
    ++reads;
    if(!commits && (int)offset==read_error)return -ENODEV;
    *value=((u32)mailbox[offset]<<8)|mailbox[offset+1];
    if(!commits && (int)offset==mismatch)*value^=1;
    if(commits && unstable_response && reads==33)*value^=1;
    return 0;
}
''' + wait + exchange + valid + r'''
static void reset(void)
{
    memset(mailbox,0,sizeof(mailbox));writes=reads=commits=0;jiffies=0;
    mismatch=read_error=write_error=-1;timeout_response=bad_response=unstable_response=false;
}
int main(void)
{
    struct pcie_chip chip={.index=1};
    u8 request[64],response[64],data[40];
    mb86H_debug_packet_pack(request,MB86H_DEBUG_MAGIC,1,
        MB86H_DEBUG_RESIDENT_BLOCK,0,0,40,0);
    assert(debug_packet_valid(request));
    mb86H_debug_u32be_put(request+16,1);
    assert(!debug_packet_valid(request));
    mb86H_debug_u32be_put(request+16,0);request[0]^=1;
    assert(!debug_packet_valid(request));
    for(unsigned i=0;i<40;++i)data[i]=(u8)(i+17);
    mb86H_debug_packet_pack(request,MB86H_DEBUG_MAGIC,0x586212ad,
        MB86H_DEBUG_RESIDENT_DISPATCH,36,0,0x29922,data);
    reset();
    assert(!mb86H_pcie_packet_exchange(&chip,request,response));
    assert(writes==32 && reads==96 && commits==1);
    assert(!wait_commit(&chip,MB86H_PCIE_RESPONSE_COMMIT));
    for(int offset=0;offset<64;offset+=2) {
        reset();mismatch=offset;
        assert(mb86H_pcie_packet_exchange(&chip,request,response)==-EIO);
        assert(writes==32 && reads==32 && commits==0);
    }
    reset();read_error=62;
    assert(mb86H_pcie_packet_exchange(&chip,request,response)==-ENODEV);
    assert(writes==32 && reads==32 && commits==0);
    reset();write_error=2;
    assert(mb86H_pcie_packet_exchange(&chip,request,response)==-ENODEV);
    assert(writes==2 && reads==0 && commits==0);
    reset();timeout_response=true;
    assert(mb86H_pcie_packet_exchange(&chip,request,response)==-ETIMEDOUT);
    assert(commits==1 && writes==32 && reads==32);
    reset();bad_response=true;
    assert(mb86H_pcie_packet_exchange(&chip,request,response)==-EPROTO);
    assert(commits==1 && writes==32 && reads==96);
    reset();unstable_response=true;
    assert(mb86H_pcie_packet_exchange(&chip,request,response)==-EIO);
    assert(commits==1 && writes==32 && reads==96);
    return 0;
}
'''
args.out.parent.mkdir(parents=True, exist_ok=True)
generated = args.out.with_suffix('.c')
generated.write_text(harness)
subprocess.run([args.cc, '-std=c11', '-Wall', '-Wextra', '-Werror', '-UNDEBUG',
                '-I' + str(root / 'include'), str(generated),
                str(root / 'core/protocol.c'), '-o', str(args.out)], check=True)
subprocess.run([str(args.out)], check=True)
print('mailbox integrity: full readback, all halfword mismatches, I/O errors, '
      'fast response, timeout and malformed response passed without replay')
