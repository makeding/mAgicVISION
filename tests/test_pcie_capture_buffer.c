/* SPDX-License-Identifier: MIT */
#include <assert.h>
#include <stdint.h>
#include <string.h>
#include "../pcie/linux/capture_buffer.h"
int main(void)
{
    unsigned char storage[12]={0},out[20],original[12];
    struct mb86H_capture_buffer b={.data=storage,.capacity=sizeof(storage)};
    assert(!mb86H_capture_buffer_put(&b,"abcdefgh",8));
    memcpy(original,storage,12);
    assert(mb86H_capture_buffer_put(&b,"OVERWRITE",9)==-ENOSPC);
    assert(b.produced==8 && !memcmp(original,storage,12));
    assert(mb86H_capture_buffer_consume(&b,9,4)==-EINVAL);
    assert(mb86H_capture_buffer_consume(&b,6,4)==-EINVAL);
    assert(!mb86H_capture_buffer_consume(&b,4,4));
    assert(!mb86H_capture_buffer_put(&b,"ijklmnop",8));
    size_t count=sizeof(out);
    assert(!mb86H_capture_buffer_read(&b,4,out,&count));
    assert(count==12 && !memcmp(out,"efghijklmnop",12));
    assert(mb86H_capture_buffer_read(&b,0,out,&count)==-EOVERFLOW);
    assert(mb86H_capture_buffer_consume(&b,0,4)==-EINVAL);
    assert(!mb86H_capture_buffer_consume(&b,16,4));
    /* More than 32-bit lifetime bytes, without a correspondingly large allocation. */
    b.produced=b.consumed=(UINT64_C(1)<<32)+8;
    assert(!mb86H_capture_buffer_put(&b,"qrstuvwx",8));
    count=sizeof(out);
    assert(!mb86H_capture_buffer_read(&b,b.consumed,out,&count));
    assert(count==8 && !memcmp(out,"qrstuvwx",8));
    count=4;assert(!mb86H_capture_buffer_read(&b,b.produced,out,&count) && !count);
    b.produced=b.consumed=UINT64_C(0x7ffffffffffffffc);
    assert(mb86H_capture_buffer_put(&b,"abcd",4)==-EOVERFLOW);
    return 0;
}
