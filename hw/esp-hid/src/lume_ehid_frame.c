/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_frame.h"

#include <string.h>

static uint8_t sum8(const uint8_t* bytes, size_t len)
{
    uint8_t sum = 0u;
    for (size_t i = 0; i < len; ++i) {
        sum = (uint8_t)(sum + bytes[i]);
    }
    return sum;
}

size_t lume_ehid_frame_build(uint8_t cmd,
                             const uint8_t* data,
                             size_t len,
                             uint8_t* out,
                             size_t cap)
{
    if (out == NULL || len > LUME_EHID_MAX_PAYLOAD || (len > 0u && data == NULL)) {
        return 0;
    }
    size_t total = LUME_EHID_FRAME_OVERHEAD + len;
    if (cap < total) {
        return 0;
    }

    if (len > 0u) {
        memmove(out + 5, data, len);
    }
    out[0] = 0x57u;
    out[1] = 0xABu;
    out[2] = 0x00u;
    out[3] = cmd;
    out[4] = (uint8_t)len;
    out[total - 1u] = sum8(out, total - 1u);
    return total;
}

int lume_ehid_frame_parse(const uint8_t* buf,
                          size_t n,
                          uint8_t* out_cmd,
                          const uint8_t** out_data,
                          size_t* out_len)
{
    if (buf == NULL || out_cmd == NULL || out_data == NULL || out_len == NULL) {
        return -1;
    }
    if ((n >= 1u && buf[0] != 0x57u) || (n >= 2u && buf[1] != 0xABu) ||
        (n >= 3u && buf[2] != 0x00u)) {
        return -1;
    }
    if (n < LUME_EHID_FRAME_OVERHEAD) {
        return 0;
    }
    size_t len = buf[4];
    size_t total = LUME_EHID_FRAME_OVERHEAD + len;
    if (n < total) {
        return 0;
    }
    if (sum8(buf, total - 1u) != buf[total - 1u]) {
        return -1;
    }

    *out_cmd = buf[3];
    *out_data = buf + 5;
    *out_len = len;
    return (int)total;
}

int lume_ehid_stream_byte(LumeEhidStream* stream,
                          uint8_t byte,
                          uint8_t* out_cmd,
                          const uint8_t** out_data,
                          size_t* out_len)
{
    if (stream->used == 0u && byte != 0x57u) {
        return -1;
    }
    if (stream->used == 1u && byte != 0xABu) {
        stream->used = byte == 0x57u ? 1u : 0u;
        return -1;
    }
    stream->bytes[stream->used++] = byte;
    if (stream->used < 5u || stream->used < LUME_EHID_FRAME_OVERHEAD + stream->bytes[4]) {
        return 0;
    }

    // Consume the entire candidate even when it fails verification.
    size_t total = stream->used;
    stream->used = 0u;
    return lume_ehid_frame_parse(stream->bytes, total, out_cmd, out_data, out_len);
}
