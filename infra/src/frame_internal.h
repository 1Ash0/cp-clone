#pragma once
/* Private to infra/src: builds one wire frame into dst.
 * dst must have room for sizeof\(msg_hdr_t) + fixed_len + data_len.
 * Returns the number of bytes written. */

#include <string.h>
#include "protocol_defs.h"

static inline size_t frame_build(uint8_t *dst, uint16_t type, uint32_t req_id,
                                 const void *fixed, uint32_t fixed_len,
                                 const void *data, uint32_t data_len)
{
    msg_hdr_t h;
    h.type   = htons(type);
    h.req_id = htonl(req_id);
    h.length = htonl(fixed_len + data_len);
    memcpy(dst, &h, sizeof h);
    size_t off = sizeof h;
    if (fixed_len) {
        memcpy(dst + off, fixed, fixed_len);
        off += fixed_len;
    }
    if (data_len) {
        memcpy(dst + off, data, data_len);
        off += data_len;
    }
    return off;
}