/* SPDX-License-Identifier: GPL-3.0-only */

#include "lume_ehid_frame.h"

#include <string.h>

size_t lume_ehid_frame_build(uint8_t cmd,
                             const uint8_t* data,
                             size_t len,
                             uint8_t* out,
                             size_t cap)
{
    if (out == NULL || len > LUME_EHID_MAX_PAYLOAD) {
        return 0;
    }
    if (len > 0 && data == NULL) {
        return 0;
    }
    size_t total = LUME_EHID_FRAME_OVERHEAD + len;
    if (cap < total) {
        return 0;
    }

    out[0] = 0x57u;
    out[1] = 0xABu;
    out[2] = 0x00u;
    out[3] = cmd;
    out[4] = (uint8_t)len;
    if (len > 0) {
        memcpy(out + 5, data, len);
    }

    uint8_t sum = 0;
    for (size_t i = 0; i < 5u + len; ++i) {
        sum = (uint8_t)(sum + out[i]);
    }
    out[5u + len] = sum;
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
    if (n < LUME_EHID_FRAME_OVERHEAD) {
        return 0;
    }
    if (buf[0] != 0x57u || buf[1] != 0xABu || buf[2] != 0x00u) {
        return -1;
    }
    size_t len = buf[4];
    size_t total = LUME_EHID_FRAME_OVERHEAD + len;
    if (n < total) {
        return 0;
    }

    uint8_t sum = 0;
    for (size_t i = 0; i < total - 1u; ++i) {
        sum = (uint8_t)(sum + buf[i]);
    }
    if (sum != buf[total - 1u]) {
        return -1;
    }

    *out_cmd = buf[3];
    *out_data = buf + 5;
    *out_len = len;
    return (int)total;
}
