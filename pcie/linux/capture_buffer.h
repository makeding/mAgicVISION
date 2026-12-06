/* SPDX-License-Identifier: MIT */
#ifndef MB86H_PCIE_CAPTURE_BUFFER_H
#define MB86H_PCIE_CAPTURE_BUFFER_H
#include "mb86H/pcie/receive.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#else
#include <errno.h>
#include <stddef.h>
#include <string.h>
#endif

/* Storage inside the existing capture owner. The caller serializes access. */
struct mb86H_capture_buffer {
    unsigned char *data;
    size_t capacity;
    uint64_t produced, consumed;
};
static inline int mb86H_capture_buffer_put(struct mb86H_capture_buffer *b,
                                           const void *data,size_t count)
{
    size_t offset,first;
    if(!b || !data || !b->capacity || b->consumed>b->produced ||
       b->produced-b->consumed>b->capacity)return -EINVAL;
    if(count>b->capacity-(b->produced-b->consumed))return -ENOSPC;
    if(b->produced>0x7fffffffffffffffULL-count)return -EOVERFLOW;
    offset=(size_t)(b->produced%b->capacity);first=b->capacity-offset;
    if(first>count)first=count;
    memcpy(b->data+offset,data,first);
    memcpy(b->data,(const unsigned char *)data+first,count-first);
    b->produced+=count;return 0;
}
static inline int mb86H_capture_buffer_read(const struct mb86H_capture_buffer *b,
                                            uint64_t offset,void *data,size_t *count)
{
    size_t position,first;
    if(!b || !data || !count || !b->capacity)return -EINVAL;
    if(offset<b->consumed)return -EOVERFLOW;
    if(offset>=b->produced){*count=0;return 0;}
    if(*count>b->produced-offset)*count=(size_t)(b->produced-offset);
    position=(size_t)(offset%b->capacity);first=b->capacity-position;
    if(first>*count)first=*count;
    memcpy(data,b->data+position,first);
    memcpy((unsigned char *)data+first,b->data,*count-first);return 0;
}
static inline int mb86H_capture_buffer_consume(struct mb86H_capture_buffer *b,
                                               uint64_t end,size_t block)
{
    if(!b || !block || end<b->consumed || end>b->produced || end%block)
        return -EINVAL;
    b->consumed=end;return 0;
}
#endif
