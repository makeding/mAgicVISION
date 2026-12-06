/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include "../pcie/linux/sniff_map.h"

int main(void)
{
    const struct mb86H_sniff_role2_map *chip0=&mb86H_sniff_role2_maps[0];
    const struct mb86H_sniff_role2_map *chip1=&mb86H_sniff_role2_maps[1];

    assert(chip0->descriptor==0x1e0a8c && chip0->control==0x1e08a0);
    assert(chip0->request==0x1e0224 && chip0->completion==0x800);
    assert(chip0->descriptor_word1==5u<<10 && chip0->selector==35);
    assert(chip1->descriptor==0x1e0a78 && chip1->control==0x1e0880);
    assert(chip1->request==0x1e0284 && chip1->completion==0x200);
    assert(chip1->descriptor_word1==4u<<10 && chip1->selector==30);
    return 0;
}
