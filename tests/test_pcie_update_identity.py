#!/usr/bin/env python3
"""Compile the PCIe updater's actual CAPS validator against ABI identity cases."""
import argparse
from pathlib import Path
import subprocess
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--out',type=Path,required=True)
p.add_argument('--cc',default='cc')
a=p.parse_args();root=Path(__file__).resolve().parents[1]
s=(root/'pcie/linux/update.c').read_text()
validator=s[s.index('static int updated_identity('):s.index('\nstatic int bootstrap_write_ready(')]
code='''#include <assert.h>
#include <errno.h>
#include <string.h>
#include "mb86H/protocol.h"
typedef uint8_t u8;
'''+validator+'''
int main(void)
{
    static u8 image[MB86H_RESIDENT_BYTES];
    u8 reply[64]={0};
    u8 *build=image+MB86H_RESIDENT_BUILD_ID-MB86H_RESIDENT_BASE;
    memcpy(build,"build123",8);
    mb86H_debug_u32be_put(reply+8,MB86H_DEBUG_OK);
    mb86H_debug_u32be_put(reply+16,MB86H_MIN_SUPPORTED_ABI);
    memcpy(reply+24,MB86H_FIRMWARE_IDENTITY,MB86H_FIRMWARE_IDENTITY_BYTES);
    memcpy(reply+40,build,8);memcpy(reply+48,build,8);
    assert(!updated_identity(reply,image));
    reply[40]^=1;assert(updated_identity(reply,image)==-ESTALE);reply[40]^=1;
    reply[48]^=1;assert(updated_identity(reply,image)==-ESTALE);reply[48]^=1;
    mb86H_debug_u32be_put(reply+20,1);assert(updated_identity(reply,image)==-EPROTO);
    mb86H_debug_u32be_put(reply+20,0);reply[24]^=1;
    assert(updated_identity(reply,image)==-EPROTO);reply[24]^=1;
    mb86H_debug_u32be_put(reply+16,MB86H_MIN_SUPPORTED_ABI-1);
    assert(updated_identity(reply,image)==-EPROTO);
    mb86H_debug_u32be_put(reply+8,MB86H_DEBUG_FATAL);
    mb86H_debug_u32be_put(reply+20,(uint32_t)MB86H_FE_IO);
    assert(updated_identity(reply,image)==MB86H_FE_IO);
    return 0;
}
'''
a.out.parent.mkdir(parents=True,exist_ok=True)
source=a.out.with_suffix('.c');source.write_text(code)
subprocess.run([a.cc,'-std=c11','-Wall','-Wextra','-Werror','-I'+str(root/'include'),str(source),str(root/'core/protocol.c'),'-o',str(a.out)],check=True)
subprocess.run([str(a.out)],check=True)
print('PCIe OTA ABI identity regression passed')
