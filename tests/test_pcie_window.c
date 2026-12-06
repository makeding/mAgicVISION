/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "mb86H/pcie/window.h"
#include "mb86H/protocol/constants.h"

struct mock {
    uint32_t selector, seen_offset, value;
    unsigned calls, fail_at, locked, locks, unlocks;
    int mismatch_restore;
};
static void lock(void *p, unsigned long *f)
{struct mock *m=p;assert(!m->locked);m->locked=1;++m->locks;*f=42;}
static void unlock(void *p, unsigned long f)
{struct mock *m=p;assert(m->locked && f==42);m->locked=0;++m->unlocks;}
static int read32(void *p,uint32_t offset,uint32_t *v)
{
    struct mock *m=p;assert(m->locked);
    if (++m->calls==m->fail_at) return -EIO;
    if (offset==MB86H_PCIE_SELECTOR) *v=m->selector;
    else {m->seen_offset=offset;*v=m->value;}
    return 0;
}
static int write32(void *p,uint32_t offset,uint32_t v)
{
    struct mock *m=p;assert(m->locked);
    /* Failure may follow a write taking effect. */
    if (offset==MB86H_PCIE_SELECTOR) {
        m->selector=(m->mismatch_restore && v==7)?8:v;
    } else {m->seen_offset=offset;m->value=v;}
    return ++m->calls==m->fail_at ? -EIO : 0;
}
static const struct mb86H_pcie_io io={read32,write32,lock,unlock};
int main(void)
{
    uint32_t offset,selector,value;
    struct mock m={.selector=7,.value=0x12345678};
    struct mb86H_pcie_window w={&io,&m,MB86H_PCIE_BAR2_BYTES,0};
    struct mb86H_pcie_access_result r;
    assert(!mb86H_pcie_offset(MB86H_PCIE_DIRECT,0x90070,0x200000,&offset,&selector));
    assert(offset==0x1200e0);
    assert(!mb86H_pcie_offset(MB86H_PCIE_WINDOWED,0x90070,0x200000,&offset,&selector));
    assert(offset==0x1800e0 && selector==1);
    assert(!mb86H_pcie_offset(MB86H_PCIE_WINDOWED,0x40000,0x200000,&offset,&selector));
    assert(offset==0x160000 && selector==0);
    assert(!mb86H_pcie_offset(MB86H_PCIE_DIRECT,0xffffe,0x200000,&offset,&selector));
    assert(offset==0x1ffffc);
    assert(mb86H_pcie_offset(MB86H_PCIE_DIRECT,1,0x200000,&offset,&selector)==-EINVAL);
    assert(mb86H_pcie_offset(MB86H_PCIE_DIRECT,0x100000,0x200000,&offset,&selector)==-EINVAL);
    assert(mb86H_pcie_offset(MB86H_PCIE_WINDOWED,0x90070,0x1800e3,&offset,&selector)==-ERANGE);
    assert(!mb86H_pcie_read(&w,MB86H_PCIE_DIRECT,0x90070,&value,&r));
    assert(value==m.value && m.seen_offset==0x1200e0 && m.calls==1 && m.selector==7);
    m.calls=0;
    assert(!mb86H_pcie_read(&w,MB86H_PCIE_WINDOWED,0x90070,&value,&r));
    assert(value==m.value && m.seen_offset==0x1800e0 && m.calls==6 && m.selector==7);
    assert(!mb86H_pcie_write(&w,MB86H_PCIE_WINDOWED,0x90070,0xabcdef,&r));
    assert(m.value==0xabcdef && m.selector==7);
    /* Chip1 upload bank, payload endpoints, READY/packet mailbox and doorbell
     * must use the window aperture, restoring the shared selector each time. */
    {
        static const uint32_t addresses[] = {
            0x90000, 0, 0x1fffe, MB86H_PCIE_COMMIT_INTERNAL,
            MB86H_PCIE_PACKET_INTERNAL,
            MB86H_PCIE_PACKET_INTERNAL + 62, 0x90070,
        };
        static const uint32_t offsets[] = {
            0x180000, 0x140000, 0x15fffc, 0x18017c,
            0x180180, 0x1801fc, 0x1800e0,
        };
        for (unsigned i=0;i<sizeof(addresses)/sizeof(addresses[0]);++i) {
            m=(struct mock){.selector=7};
            assert(!mb86H_pcie_write(&w,MB86H_PCIE_WINDOWED,
                                       addresses[i],0x5800+i,&r));
            assert(m.seen_offset==offsets[i] && m.value==0x5800+i);
            assert(m.selector==7 && m.locks==1 && m.unlocks==1);
            assert(m.seen_offset!=addresses[i]*2); /* never chip0 direct */
        }
    }
    /* Inject each failing access: save, select, verify, data, restore, verify. */
    for (unsigned fail=1;fail<=6;++fail) {
        m=(struct mock){.selector=7,.fail_at=fail};w.restore_error=0;
        assert(mb86H_pcie_read(&w,MB86H_PCIE_WINDOWED,0x90070,&value,&r)==-EIO);
        assert(!m.locked && m.locks==1 && m.unlocks==1 && m.selector==7);
        if (fail<=4) assert(r.access_error==-EIO && r.restore_error==0);
        else {
            unsigned before=m.calls;
            assert(r.access_error==0 && r.restore_error==-EIO);
            assert(mb86H_pcie_read(&w,MB86H_PCIE_DIRECT,0,&value,&r)==-EIO);
            assert(m.calls==before); /* Both chip paths are fenced. */
        }
    }
    m=(struct mock){.selector=7,.mismatch_restore=1};w.restore_error=0;
    assert(mb86H_pcie_read(&w,MB86H_PCIE_WINDOWED,0,&value,&r)==-EIO);
    assert(r.restore_error==-EIO && w.restore_error==-EIO);
    puts("pcie window: mapping, transaction locking, failure restoration and fencing passed");
    return 0;
}
