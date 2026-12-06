#!/usr/bin/env python3
"""Exercise the real persistent-RX predicate without kernel or device access."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--cc', default='cc')
parser.add_argument('--out', required=True, type=Path)
args = parser.parse_args()
root = Path(__file__).resolve().parents[1]
source = (root / 'pcie/linux/diagnostics.c').read_text()
begin = source.index('static bool capture_raw_allowed(')
end = source.index('\nstatic int persistent_set(', begin)
harness = '''#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include "mb86H/protocol.h"
typedef uint8_t u8;
typedef uint32_t u32;
''' + source[begin:end] + r'''
int main(void)
{
    u8 p[MB86H_DEBUG_PACKET_SIZE],data[40]={0};
    const bool input[3][6]={{0,0,0,0,0,0},{0,1,1,0,1,0},{0,0,0,0,0,0}};
    const u32 existing[]={MB86H_RESIDENT_COMMAND_SERVICE,
        MB86H_RESIDENT_COMMAND_STATUS,MB86H_RESIDENT_COMMAND_DEVICE_QUERY,
        MB86H_RESIDENT_COMMAND_STREAM_WINDOW,MB86H_RESIDENT_COMMAND_STOP,
        MB86H_RESIDENT_COMMAND_SHUTDOWN};
    for(unsigned chip=0;chip<3;++chip)
        for(unsigned action=0;action<6;++action) {
            mb86H_debug_packet_pack(p,MB86H_DEBUG_MAGIC,1,
                MB86H_DEBUG_RESIDENT_DISPATCH,MB86H_RESIDENT_COMMAND_INPUT_PROBE,
                action,0,data);
            assert(capture_raw_allowed(p,chip,false,false)==input[chip][action]);
        }
    for(unsigned chip=0;chip<2;++chip) {
        for(unsigned i=0;i<sizeof(existing)/sizeof(existing[0]);++i) {
            mb86H_debug_packet_pack(p,MB86H_DEBUG_MAGIC,1,
                MB86H_DEBUG_RESIDENT_DISPATCH,existing[i],0,0,data);
            assert(capture_raw_allowed(p,chip,false,false));
        }
        for(unsigned op=2;op<=3;++op) {
            mb86H_debug_packet_pack(p,MB86H_DEBUG_MAGIC,1,op,0x80a90000,4,0,data);
            assert(!capture_raw_allowed(p,chip,false,false));
        }
    }
    mb86H_debug_packet_pack(p,0,1,MB86H_DEBUG_RESIDENT_DISPATCH,
        MB86H_RESIDENT_COMMAND_INPUT_PROBE,2,0,data);
    assert(!capture_raw_allowed(p,1,false,false));
    mb86H_debug_packet_pack(p,MB86H_DEBUG_MAGIC,1,MB86H_DEBUG_RESIDENT_DISPATCH,
        MB86H_PCIE_COMMAND_SECONDARY,MB86H_PCIE_SECONDARY_BRIDGE_STOP,0,data);
    assert(capture_raw_allowed(p,0,false,false));
    assert(capture_raw_allowed(p,0,true,true));

    mb86H_debug_packet_pack(p,MB86H_DEBUG_MAGIC,1,MB86H_DEBUG_RESIDENT_DISPATCH,
        MB86H_PCIE_COMMAND_SECONDARY,MB86H_PCIE_SECONDARY_RF_STOP,0,data);
    assert(capture_raw_allowed(p,0,false,false));
    assert(!capture_raw_allowed(p,0,false,true));

    mb86H_debug_packet_pack(p,MB86H_DEBUG_MAGIC,1,MB86H_DEBUG_RESIDENT_DISPATCH,
        MB86H_PCIE_COMMAND_CHILD_STREAM,MB86H_PCIE_CHILD_STREAM_STOP,0,data);
    assert(capture_raw_allowed(p,1,false,false));
    assert(!capture_raw_allowed(p,1,true,true));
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
print('persistent RX admission matrix passed')
