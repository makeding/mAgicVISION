/* SPDX-License-Identifier: MIT */
#ifndef MB86H_UPDATE_HANDOFF_WIRE_H
#define MB86H_UPDATE_HANDOFF_WIRE_H
#include "mb86H/protocol/device_query.h"

/* One fixed BE payload, no native C layout or function pointer on the wire. */
struct mb86H_update_handoff {
    uint32_t original[3],image_generation,port_generation;
    uint32_t readable_sum1,readable_sum2,source_build_hi,source_build_lo;
    uint8_t kind,role;
};
static inline void mb86H_update_handoff_encode(uint8_t p[40],
                                               const struct mb86H_update_handoff *h)
{
    for(unsigned i=0;i<40;++i)p[i]=0;
    p[0]=h->kind;p[1]=h->role;
    mb86H_query_set_word(p,0,h->original[0]);mb86H_query_set_word(p,1,h->original[1]);
    mb86H_query_set_word(p,2,h->original[2]);mb86H_query_set_word(p,3,h->image_generation);
    mb86H_query_set_word(p,4,h->port_generation);mb86H_query_set_word(p,5,h->readable_sum1);
    mb86H_query_set_word(p,6,h->readable_sum2);mb86H_query_set_word(p,7,h->source_build_hi);
    mb86H_query_set_word(p,8,h->source_build_lo);
}
static inline int mb86H_update_handoff_decode(const uint8_t p[40],
                                               struct mb86H_update_handoff *h)
{
    if(!p || !h || p[0]!=MB86H_UPDATE_HANDOFF_XSW_CORE16 ||
       (p[1]!=1 && p[1]!=2) || p[2] || p[3])return 0;
    *h=(struct mb86H_update_handoff){.kind=p[0],.role=p[1],
        .original={mb86H_query_word(p,0),mb86H_query_word(p,1),mb86H_query_word(p,2)},
        .image_generation=mb86H_query_word(p,3),.port_generation=mb86H_query_word(p,4),
        .readable_sum1=mb86H_query_word(p,5),.readable_sum2=mb86H_query_word(p,6),
        .source_build_hi=mb86H_query_word(p,7),.source_build_lo=mb86H_query_word(p,8)};
    return h->image_generation && h->image_generation!=(uint32_t)-1 &&
        h->port_generation && h->port_generation!=(uint32_t)-1 &&
        (h->source_build_hi || h->source_build_lo);
}
#endif
