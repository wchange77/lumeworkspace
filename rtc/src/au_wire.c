/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "au_wire.h"

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include "lume_rtc_wire.h"
static void put16(uint8_t* p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static void put32(uint8_t* p, uint32_t v) {
    put16(p, (uint16_t)(v >> 16));
    put16(p + 2, (uint16_t)v);
}

static void put64(uint8_t* p, uint64_t v) {
    put32(p, (uint32_t)(v >> 32));
    put32(p + 4, (uint32_t)v);
}

static uint16_t get16(const uint8_t* p) {
    return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t get32(const uint8_t* p) {
    return ((uint32_t)get16(p) << 16) | get16(p + 2);
}

static uint64_t get64(const uint8_t* p) {
    return ((uint64_t)get32(p) << 32) | get32(p + 4);
}

void lume_au_header_encode(const LumeAuHeader* h, uint8_t o[LUME_AU_HEADER_BYTES]) {
    put32(o, LUME_AU_MAGIC);
    o[4] = LUME_AU_VERSION;
    o[5] = h->type;
    o[6] = h->codec;
    o[7] = h->flags;
    put32(o + 8, h->tile_id);
    put32(o + 12, h->stream_id);
    put64(o + 16, h->seq);
    put64(o + 24, h->capture_ts_us);
    put32(o + 32, h->au_len);
    put16(o + 36, h->frag_index);
    put16(o + 38, h->frag_count);
    put16(o + 40, h->frag_size);
    put16(o + 42, 0);
}

/* Fragments tile [0, au_len) exactly: no gaps, no overlaps. */
static bool geometry_ok(const LumeAuHeader* h) {
    if (h->au_len == 0 || h->frag_count == 0 || h->frag_index >= h->frag_count) {
        return false;
    }
    if (h->frag_count == 1) {
        return h->frag_size == 0;
    }
    if (h->frag_size == 0) {
        return false;
    }
    uint64_t before_last = (uint64_t)(h->frag_count - 1u) * h->frag_size;
    return before_last < h->au_len && h->au_len <= before_last + h->frag_size;
}

int lume_au_header_decode(const uint8_t* b, size_t len, LumeAuHeader* h) {
    if (b == NULL || h == NULL || len < LUME_AU_HEADER_BYTES || get32(b) != LUME_AU_MAGIC ||
        b[4] != LUME_AU_VERSION || get16(b + 42) != 0) {
        return -EBADMSG;
    }
    memset(h, 0, sizeof *h);
    h->type = b[5];
    h->codec = b[6];
    h->flags = b[7];
    h->tile_id = get32(b + 8);
    h->stream_id = get32(b + 12);
    h->seq = get64(b + 16);
    h->capture_ts_us = get64(b + 24);
    h->au_len = get32(b + 32);
    h->frag_index = get16(b + 36);
    h->frag_count = get16(b + 38);
    h->frag_size = get16(b + 40);
    if ((h->flags & ~LUME_AU_FLAG_KEY) != 0) {
        return -EBADMSG; /* reserved flag bits must be 0 */
    }
    if (h->type == LUME_AU_PKT_AU) {
        bool codec_ok = h->codec == LUME_CODEC_H264 || h->codec == LUME_CODEC_H265;
        return codec_ok && geometry_ok(h) ? 0 : -EBADMSG;
    }
    if (h->type == LUME_AU_PKT_KEY_REQUEST) {
        bool ok = h->codec == 0 && h->flags == 0 && h->au_len == 8 &&
                  h->frag_count == 1 && h->frag_index == 0 && h->frag_size == 0;
        return ok ? 0 : -EBADMSG;
    }
    return -EBADMSG;
}

uint32_t lume_au_fragment_len(const LumeAuHeader* h) {
    if (h->frag_count <= 1) {
        return h->au_len;
    }
    if (h->frag_index + 1u < h->frag_count) {
        return h->frag_size;
    }
    return h->au_len - (uint32_t)(h->frag_count - 1u) * h->frag_size;
}

static int send_all(int fd, const uint8_t* p, size_t len) {
    while (len > 0) {
        ssize_t n = send(fd, p, len, SEND_FLAGS);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

int lume_au_send(int fd, LumeAuTransport transport, const LumeAuHeader* hin, const uint8_t* au, size_t len,
                 uint32_t frag_size) {
    if (fd < 0 || hin == NULL || au == NULL || len == 0 || len > UINT32_MAX) {
        return -EINVAL;
    }
    LumeAuHeader h = *hin;
    h.type = LUME_AU_PKT_AU;
    h.au_len = (uint32_t)len;
    h.frag_index = 0;
    uint8_t pkt[LUME_AU_MAX_DATAGRAM];
    if (transport == LUME_AU_TRANSPORT_TCP) {
        h.frag_count = 1;
        h.frag_size = 0;
        lume_au_header_encode(&h, pkt);
        int rc = send_all(fd, pkt, LUME_AU_HEADER_BYTES);
        return rc != 0 ? rc : send_all(fd, au, len);
    }
    if (transport != LUME_AU_TRANSPORT_UDP) {
        return -EINVAL;
    }
    if (frag_size == 0) {
        frag_size = LUME_AU_DEFAULT_FRAG;
    }
    if (frag_size > LUME_AU_MAX_DATAGRAM - LUME_AU_HEADER_BYTES) {
        return -EINVAL;
    }
    size_t count = 1u + (len - 1u) / frag_size; /* len >= 1; no overflow near SIZE_MAX */
    if (count > UINT16_MAX) {
        return -EMSGSIZE;
    }
    h.frag_count = (uint16_t)count;
    h.frag_size = count == 1 ? 0 : (uint16_t)frag_size;
    for (size_t i = 0; i < count; ++i) {
        h.frag_index = (uint16_t)i;
        lume_au_header_encode(&h, pkt);
        uint32_t n = lume_au_fragment_len(&h);
        memcpy(pkt + LUME_AU_HEADER_BYTES, au + i * frag_size, n);
        ssize_t sent;
        do {
            sent = send(fd, pkt, LUME_AU_HEADER_BYTES + n, SEND_FLAGS);
        } while (sent < 0 && errno == EINTR);
        if (sent < 0) {
            return -errno;
        }
        if ((size_t)sent != LUME_AU_HEADER_BYTES + n) {
            return -EIO;
        }
    }
    return 0;
}

int lume_au_parse_key_request(const uint8_t* buf, size_t len, LumeAuKeyRequest* out) {
    LumeAuHeader h;
    if (out == NULL || len != KEY_REQUEST_BYTES || lume_au_header_decode(buf, len, &h) != 0 ||
        h.type != LUME_AU_PKT_KEY_REQUEST) {
        return -EBADMSG;
    }
    out->tile_id = h.tile_id;
    out->stream_id = h.stream_id;
    out->last_seq = h.seq;
    out->reason = get32(buf + LUME_AU_HEADER_BYTES);
    out->attempt = get32(buf + LUME_AU_HEADER_BYTES + 4);
    return 0;
}

void lume_au_key_request_encode(const LumeAuKeyRequest* req, uint8_t out[KEY_REQUEST_BYTES]) {
    LumeAuHeader h = {
        .type = LUME_AU_PKT_KEY_REQUEST, .tile_id = req->tile_id, .stream_id = req->stream_id,
        .seq = req->last_seq, .au_len = 8, .frag_count = 1,
    };
    lume_au_header_encode(&h, out);
    put32(out + LUME_AU_HEADER_BYTES, req->reason);
    put32(out + LUME_AU_HEADER_BYTES + 4, req->attempt);
}
