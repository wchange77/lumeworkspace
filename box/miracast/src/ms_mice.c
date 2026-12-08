/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_mice.h"
#include "miracast_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ---- Clean-room FIPS 180-4 SHA-256 (self-contained, zero external deps) ---- */

typedef struct {
    uint32_t state[8];
    uint64_t bit_count;
    uint8_t buf[64];
    size_t buf_len;
} LumeSha256Ctx;

static const uint32_t k_sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

static inline uint32_t sha_rotr(uint32_t x, unsigned int n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_transform(LumeSha256Ctx *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (size_t i = 0u; i < 16u; i++) {
        w[i] = lume_mc_get_be32(block + i * 4u);
    }
    for (size_t i = 16u; i < 64u; i++) {
        uint32_t s0 = sha_rotr(w[i - 15u], 7u) ^ sha_rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = sha_rotr(w[i - 2u], 17u) ^ sha_rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->state[0];
    uint32_t b = ctx->state[1];
    uint32_t c = ctx->state[2];
    uint32_t d = ctx->state[3];
    uint32_t e = ctx->state[4];
    uint32_t f = ctx->state[5];
    uint32_t g = ctx->state[6];
    uint32_t h = ctx->state[7];

    for (size_t i = 0u; i < 64u; i++) {
        uint32_t s1 = sha_rotr(e, 6u) ^ sha_rotr(e, 11u) ^ sha_rotr(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + k_sha256_k[i] + w[i];
        uint32_t s0 = sha_rotr(a, 2u) ^ sha_rotr(a, 13u) ^ sha_rotr(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
    lume_mc_secure_zero(w, sizeof(w));
}

static void sha256_init(LumeSha256Ctx *ctx) {
    ctx->state[0] = 0x6a09e667u;
    ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u;
    ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu;
    ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu;
    ctx->state[7] = 0x5be0cd19u;
    ctx->bit_count = 0u;
    ctx->buf_len = 0u;
}

static void sha256_update(LumeSha256Ctx *ctx, const uint8_t *data, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        ctx->buf[ctx->buf_len++] = data[i];
        ctx->bit_count += 8u;
        if (ctx->buf_len == 64u) {
            sha256_transform(ctx, ctx->buf);
            ctx->buf_len = 0u;
        }
    }
}

static void sha256_final(LumeSha256Ctx *ctx, uint8_t out[32]) {
    uint64_t total_bits = ctx->bit_count;
    ctx->buf[ctx->buf_len++] = 0x80u;
    if (ctx->buf_len > 56u) {
        while (ctx->buf_len < 64u) {
            ctx->buf[ctx->buf_len++] = 0x00u;
        }
        sha256_transform(ctx, ctx->buf);
        ctx->buf_len = 0u;
    }
    while (ctx->buf_len < 56u) {
        ctx->buf[ctx->buf_len++] = 0x00u;
    }
    lume_mc_put_be64(ctx->buf + 56u, total_bits);
    sha256_transform(ctx, ctx->buf);
    for (size_t i = 0u; i < 8u; i++) {
        lume_mc_put_be32(out + i * 4u, ctx->state[i]);
    }
    lume_mc_secure_zero(ctx, sizeof(*ctx));
}

static bool mice_valid_command(uint8_t cmd) {
    return cmd >= LUME_MICE_CMD_SOURCE_READY && cmd <= LUME_MICE_CMD_PIN_RESPONSE;
}

/* Decodes a [MS-MICE] UTF-16LE FriendlyName payload into validated UTF-8 (no control chars). */
static int utf16le_to_utf8(const uint8_t *src, size_t src_len, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0u || src_len == 0u || (src_len % 2u) != 0u) {
        return -EBADMSG;
    }
    size_t units = src_len / 2u;
    /* Allow a single optional trailing NUL code unit per Windows UTF-16LE conventions. */
    if (units > 0u) {
        uint16_t last = (uint16_t)src[(units - 1u) * 2u] |
                        (uint16_t)((uint16_t)src[(units - 1u) * 2u + 1u] << 8);
        if (last == 0u) {
            units--;
        }
    }
    if (units == 0u) {
        return -EBADMSG;
    }

    size_t out = 0u;
    bool has_non_space = false;
    for (size_t i = 0u; i < units; i++) {
        uint16_t u1 = (uint16_t)src[i * 2u] |
                      (uint16_t)((uint16_t)src[i * 2u + 1u] << 8);
        uint32_t cp = u1;
        if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
            if (i + 1u >= units) {
                return -EBADMSG;
            }
            i++;
            uint16_t u2 = (uint16_t)src[i * 2u] |
                          (uint16_t)((uint16_t)src[i * 2u + 1u] << 8);
            if (u2 < 0xDC00u || u2 > 0xDFFFu) {
                return -EBADMSG;
            }
            cp = 0x10000u + (((uint32_t)(u1 - 0xD800u) << 10) | (uint32_t)(u2 - 0xDC00u));
        } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
            return -EBADMSG;
        }

        if (cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu)) {
            return -EBADMSG;
        }
        if (cp != 0x20u) {
            has_non_space = true;
        }

        uint8_t enc[4];
        size_t n = 0u;
        if (cp < 0x80u) {
            enc[0] = (uint8_t)cp;
            n = 1u;
        } else if (cp < 0x800u) {
            enc[0] = (uint8_t)(0xC0u | (cp >> 6));
            enc[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
            n = 2u;
        } else if (cp < 0x10000u) {
            enc[0] = (uint8_t)(0xE0u | (cp >> 12));
            enc[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            enc[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
            n = 3u;
        } else {
            enc[0] = (uint8_t)(0xF0u | (cp >> 18));
            enc[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
            enc[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            enc[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
            n = 4u;
        }
        if (out + n >= dst_cap) {
            return -EMSGSIZE;
        }
        memcpy(dst + out, enc, n);
        out += n;
    }
    if (!has_non_space) {
        return -EBADMSG;
    }
    dst[out] = '\0';
    return 0;
}

/* Encodes validated UTF-8 into [MS-MICE] UTF-16LE bytes (without trailing NUL). */
static int utf8_to_utf16le(const char *src, uint8_t *dst, size_t dst_cap, size_t *out_len) {
    if (!src || src[0] == '\0' || !dst || !out_len) {
        return -EINVAL;
    }
    size_t slen = strlen(src);
    if (slen > LUME_MICE_FRIENDLY_NAME_MAX || !lume_mc_is_valid_utf8(src, slen)) {
        return -EINVAL;
    }

    size_t pos = 0u;
    size_t out = 0u;
    bool has_non_space = false;
    while (pos < slen) {
        const unsigned char *p = (const unsigned char *)src + pos;
        size_t seq_len = 0u;
        if (!lume_mc_is_valid_utf8_seq(p, slen - pos, &seq_len)) {
            return -EINVAL;
        }
        uint32_t cp = 0u;
        if (seq_len == 1u) {
            cp = p[0];
        } else if (seq_len == 2u) {
            cp = ((uint32_t)(p[0] & 0x1Fu) << 6) | (uint32_t)(p[1] & 0x3Fu);
        } else if (seq_len == 3u) {
            cp = ((uint32_t)(p[0] & 0x0Fu) << 12) |
                 ((uint32_t)(p[1] & 0x3Fu) << 6) |
                 (uint32_t)(p[2] & 0x3Fu);
        } else {
            cp = ((uint32_t)(p[0] & 0x07u) << 18) |
                 ((uint32_t)(p[1] & 0x3Fu) << 12) |
                 ((uint32_t)(p[2] & 0x3Fu) << 6) |
                 (uint32_t)(p[3] & 0x3Fu);
        }
        if (cp < 0x20u || cp == 0x7Fu || (cp >= 0x80u && cp <= 0x9Fu)) {
            return -EINVAL;
        }
        if (cp != 0x20u) {
            has_non_space = true;
        }

        if (cp < 0x10000u) {
            if (out + 2u > dst_cap) {
                return -ENOBUFS;
            }
            dst[out++] = (uint8_t)(cp & 0xFFu);
            dst[out++] = (uint8_t)((cp >> 8) & 0xFFu);
        } else {
            if (out + 4u > dst_cap) {
                return -ENOBUFS;
            }
            uint32_t v = cp - 0x10000u;
            uint16_t hi = (uint16_t)(0xD800u + (v >> 10));
            uint16_t lo = (uint16_t)(0xDC00u + (v & 0x3FFu));
            dst[out++] = (uint8_t)(hi & 0xFFu);
            dst[out++] = (uint8_t)((hi >> 8) & 0xFFu);
            dst[out++] = (uint8_t)(lo & 0xFFu);
            dst[out++] = (uint8_t)((lo >> 8) & 0xFFu);
        }
        pos += seq_len;
    }
    if (!has_non_space) {
        return -EINVAL;
    }
    *out_len = out;
    return 0;
}

int lume_mice_peek_header(const uint8_t *buf, size_t buf_len, uint16_t *out_total_size) {
    if (!buf || !out_total_size) {
        return -EINVAL;
    }
    if (buf_len < LUME_MICE_HEADER_SIZE) {
        return -EAGAIN;
    }
    uint16_t size = lume_mc_get_be16(buf + 0);
    uint8_t version = buf[2];
    uint8_t command = buf[3];

    if (size < LUME_MICE_HEADER_SIZE) {
        return -EBADMSG;
    }
    if (size > LUME_MICE_MAX_MSG_SIZE) {
        return -EMSGSIZE;
    }
    if (version != LUME_MICE_VERSION_1 || !mice_valid_command(command)) {
        return -EBADMSG;
    }
    *out_total_size = size;
    return 0;
}

int lume_mice_parse_message(const uint8_t *buf, size_t buf_len, LumeMiceMessage *out) {
    if (!buf || !out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    uint16_t total_size = 0u;
    int rc = lume_mice_peek_header(buf, buf_len, &total_size);
    if (rc != 0) {
        return (rc == -EAGAIN) ? -EBADMSG : rc;
    }
    if (buf_len != (size_t)total_size) {
        return -EBADMSG;
    }

    out->total_size = total_size;
    out->version = buf[2];
    out->command = buf[3];

    size_t pos = LUME_MICE_HEADER_SIZE;
    while (pos < (size_t)total_size) {
        size_t rem = (size_t)total_size - pos;
        if (rem < LUME_MICE_TLV_HEADER_SIZE) {
            return -EBADMSG;
        }
        uint8_t tag = buf[pos];
        uint16_t tlv_len = lume_mc_get_be16(buf + pos + 1u);
        /* Overflow-safe bounds check: rem >= 3 is guaranteed above. */
        if ((size_t)tlv_len > rem - LUME_MICE_TLV_HEADER_SIZE) {
            return -EBADMSG;
        }
        if (out->raw_tlv_count >= LUME_MICE_MAX_TLVS) {
            return -E2BIG;
        }

        const uint8_t *val = buf + pos + LUME_MICE_TLV_HEADER_SIZE;
        out->raw_tlvs[out->raw_tlv_count].tag = tag;
        out->raw_tlvs[out->raw_tlv_count].length = tlv_len;
        out->raw_tlvs[out->raw_tlv_count].value = val;
        out->raw_tlv_count++;

        switch (tag) {
            case LUME_MICE_TLV_FRIENDLY_NAME:
                if (out->has_friendly_name) {
                    return -EBADMSG;
                }
                rc = utf16le_to_utf8(val, (size_t)tlv_len,
                                     out->friendly_name_utf8, sizeof(out->friendly_name_utf8));
                if (rc != 0) {
                    return rc;
                }
                out->has_friendly_name = true;
                break;

            case LUME_MICE_TLV_RESERVED_01:
                /* Reserved/undefined tag in [MS-MICE] Section 2.2.7: reject explicitly. */
                return -EBADMSG;

            case LUME_MICE_TLV_RTSP_PORT:
                if (out->has_rtsp_port || tlv_len != 2u) {
                    return -EBADMSG;
                }
                out->rtsp_port = lume_mc_get_be16(val);
                if (out->rtsp_port == 0u) {
                    return -EBADMSG;
                }
                out->has_rtsp_port = true;
                break;

            case LUME_MICE_TLV_SOURCE_ID:
                if (out->has_source_id || tlv_len == 0u || tlv_len > LUME_MICE_SOURCE_ID_MAX) {
                    return -EBADMSG;
                }
                memcpy(out->source_id, val, (size_t)tlv_len);
                out->source_id_len = (size_t)tlv_len;
                out->has_source_id = true;
                break;

            case LUME_MICE_TLV_SECURITY_TOKEN:
                if (out->has_security_token || tlv_len == 0u || tlv_len > LUME_MICE_SECURITY_TOKEN_MAX) {
                    return -EBADMSG;
                }
                memcpy(out->security_token, val, (size_t)tlv_len);
                out->security_token_len = (size_t)tlv_len;
                out->has_security_token = true;
                break;

            case LUME_MICE_TLV_SECURITY_OPTIONS:
                if (out->has_security_options || tlv_len == 0u) {
                    return -EBADMSG;
                }
                out->security_options = val[0];
                out->has_security_options = true;
                break;

            case LUME_MICE_TLV_PIN_CHALLENGE:
                if (out->has_pin_challenge ||
                    (tlv_len != LUME_MICE_PIN_NONCE_BYTES && tlv_len != LUME_MICE_PIN_HASH_BYTES)) {
                    return -EBADMSG;
                }
                memcpy(out->pin_challenge, val, (size_t)tlv_len);
                out->pin_challenge_len = (size_t)tlv_len;
                out->has_pin_challenge = true;
                break;

            case LUME_MICE_TLV_PIN_RESPONSE_REASON:
                if (out->has_pin_response_reason || tlv_len != 1u) {
                    return -EBADMSG;
                }
                out->pin_response_reason = val[0];
                out->has_pin_response_reason = true;
                break;

            default:
                /* Forward-compatible skip of unknown TLV tags (already bounds-checked). */
                break;
        }

        pos += LUME_MICE_TLV_HEADER_SIZE + (size_t)tlv_len;
    }

    return 0;
}

static int append_tlv(uint8_t *out,
                      size_t out_cap,
                      size_t *pos,
                      uint8_t tag,
                      const uint8_t *val,
                      size_t val_len) {
    if (val_len > UINT16_MAX) {
        return -EMSGSIZE;
    }
    if (*pos > LUME_MICE_MAX_MSG_SIZE ||
        LUME_MICE_TLV_HEADER_SIZE > LUME_MICE_MAX_MSG_SIZE - *pos ||
        val_len > LUME_MICE_MAX_MSG_SIZE - *pos - LUME_MICE_TLV_HEADER_SIZE) {
        return -EMSGSIZE;
    }
    size_t need = LUME_MICE_TLV_HEADER_SIZE + val_len;
    if (*pos > out_cap || need > out_cap - *pos) {
        return -ENOBUFS;
    }
    out[*pos] = tag;
    lume_mc_put_be16(out + *pos + 1u, (uint16_t)val_len);
    if (val_len > 0u) {
        memcpy(out + *pos + LUME_MICE_TLV_HEADER_SIZE, val, val_len);
    }
    *pos += need;
    return 0;
}

int lume_mice_build_message(const LumeMiceMessage *msg,
                            uint8_t *out,
                            size_t out_cap,
                            size_t *out_len) {
    if (!msg || !out || !out_len || out_cap < LUME_MICE_HEADER_SIZE) {
        return -EINVAL;
    }
    uint8_t version = (msg->version == 0u) ? LUME_MICE_VERSION_1 : msg->version;
    if (version != LUME_MICE_VERSION_1 || !mice_valid_command(msg->command)) {
        return -EINVAL;
    }

    size_t pos = LUME_MICE_HEADER_SIZE;
    int rc = 0;

    if (msg->has_friendly_name) {
        uint8_t utf16_buf[LUME_MICE_FRIENDLY_NAME_MAX * 4u];
        size_t utf16_len = 0u;
        rc = utf8_to_utf16le(msg->friendly_name_utf8, utf16_buf, sizeof(utf16_buf), &utf16_len);
        if (rc != 0) {
            return rc;
        }
        rc = append_tlv(out, out_cap, &pos, LUME_MICE_TLV_FRIENDLY_NAME, utf16_buf, utf16_len);
        if (rc != 0) {
            return rc;
        }
    }

    if (msg->has_rtsp_port) {
        if (msg->rtsp_port == 0u) {
            return -EINVAL;
        }
        uint8_t pbuf[2];
        lume_mc_put_be16(pbuf, msg->rtsp_port);
        rc = append_tlv(out, out_cap, &pos, LUME_MICE_TLV_RTSP_PORT, pbuf, sizeof(pbuf));
        if (rc != 0) {
            return rc;
        }
    }

    if (msg->has_source_id) {
        if (msg->source_id_len == 0u || msg->source_id_len > LUME_MICE_SOURCE_ID_MAX) {
            return -EINVAL;
        }
        rc = append_tlv(out, out_cap, &pos, LUME_MICE_TLV_SOURCE_ID,
                        msg->source_id, msg->source_id_len);
        if (rc != 0) {
            return rc;
        }
    }

    if (msg->has_security_token) {
        if (msg->security_token_len == 0u || msg->security_token_len > LUME_MICE_SECURITY_TOKEN_MAX) {
            return -EINVAL;
        }
        rc = append_tlv(out, out_cap, &pos, LUME_MICE_TLV_SECURITY_TOKEN,
                        msg->security_token, msg->security_token_len);
        if (rc != 0) {
            return rc;
        }
    }

    if (msg->has_security_options) {
        rc = append_tlv(out, out_cap, &pos, LUME_MICE_TLV_SECURITY_OPTIONS,
                        &msg->security_options, 1u);
        if (rc != 0) {
            return rc;
        }
    }

    if (msg->has_pin_challenge) {
        if (msg->pin_challenge_len != LUME_MICE_PIN_NONCE_BYTES &&
            msg->pin_challenge_len != LUME_MICE_PIN_HASH_BYTES) {
            return -EINVAL;
        }
        rc = append_tlv(out, out_cap, &pos, LUME_MICE_TLV_PIN_CHALLENGE,
                        msg->pin_challenge, msg->pin_challenge_len);
        if (rc != 0) {
            return rc;
        }
    }

    if (msg->has_pin_response_reason) {
        rc = append_tlv(out, out_cap, &pos, LUME_MICE_TLV_PIN_RESPONSE_REASON,
                        &msg->pin_response_reason, 1u);
        if (rc != 0) {
            return rc;
        }
    }

    if (pos > LUME_MICE_MAX_MSG_SIZE) {
        return -EMSGSIZE;
    }
    lume_mc_put_be16(out + 0, (uint16_t)pos);
    out[2] = version;
    out[3] = msg->command;
    *out_len = pos;
    return 0;
}

int lume_mice_build_stop_projection(const uint8_t *source_id,
                                    size_t source_id_len,
                                    uint8_t *out,
                                    size_t out_cap,
                                    size_t *out_len) {
    if (source_id_len > LUME_MICE_SOURCE_ID_MAX || (source_id_len > 0u && !source_id)) {
        return -EINVAL;
    }
    LumeMiceMessage msg;
    memset(&msg, 0, sizeof(msg));
    msg.version = LUME_MICE_VERSION_1;
    msg.command = LUME_MICE_CMD_STOP_PROJECTION;
    if (source_id_len > 0u) {
        msg.has_source_id = true;
        memcpy(msg.source_id, source_id, source_id_len);
        msg.source_id_len = source_id_len;
    }
    return lume_mice_build_message(&msg, out, out_cap, out_len);
}

int lume_mice_compute_pin_hash(const uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES],
                               const char *pin,
                               uint8_t out_hash[LUME_MICE_PIN_HASH_BYTES]) {
    if (!nonce || !pin || pin[0] == '\0' || !out_hash) {
        return -EINVAL;
    }
    size_t pin_len = strlen(pin);
    if (pin_len > 64u) {
        return -EINVAL;
    }
    for (size_t i = 0u; i < pin_len; i++) {
        unsigned char c = (unsigned char)pin[i];
        if (c < 0x21u || c > 0x7Eu) {
            return -EINVAL;
        }
    }

    static const uint8_t k_domain[] = "lume-mice-pin-v1:";
    static const uint8_t k_sep = ':';

    LumeSha256Ctx ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, k_domain, sizeof(k_domain) - 1u);
    sha256_update(&ctx, nonce, LUME_MICE_PIN_NONCE_BYTES);
    sha256_update(&ctx, &k_sep, 1u);
    sha256_update(&ctx, (const uint8_t *)pin, pin_len);
    sha256_final(&ctx, out_hash);
    lume_mc_secure_zero(&ctx, sizeof(ctx));
    return 0;
}

bool lume_mice_verify_pin_hash(const uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES],
                               const char *expected_pin,
                               const uint8_t candidate_hash[LUME_MICE_PIN_HASH_BYTES]) {
    if (!nonce || !expected_pin || !candidate_hash) {
        return false;
    }
    uint8_t expected_hash[LUME_MICE_PIN_HASH_BYTES];
    if (lume_mice_compute_pin_hash(nonce, expected_pin, expected_hash) != 0) {
        lume_mc_secure_zero(expected_hash, sizeof(expected_hash));
        return false;
    }
    volatile uint8_t diff = 0u;
    for (size_t i = 0u; i < LUME_MICE_PIN_HASH_BYTES; i++) {
        diff |= (uint8_t)(expected_hash[i] ^ candidate_hash[i]);
    }
    lume_mc_secure_zero(expected_hash, sizeof(expected_hash));
    return diff == 0u;
}

int lume_mice_format_peer_id(const uint8_t *source_id,
                             size_t source_id_len,
                             char *out,
                             size_t out_cap) {
    if (!source_id || source_id_len == 0u || source_id_len > LUME_MICE_SOURCE_ID_MAX || !out) {
        return -EINVAL;
    }
    static const char k_hex[] = "0123456789abcdef";

    const uint8_t *bytes = source_id;
    size_t blen = source_id_len;
    uint8_t digest[32];

    /* Contract 3 peer_id max is 128 chars. "mice-" + 2*N <= 128 holds for N <= 61.
     * For 62..64 byte source_ids, hash cleanly with SHA-256 into fixed 69-char "mice-<64-hex>". */
    if (source_id_len > 61u) {
        static const uint8_t k_sid_dom[] = "lume-mice-sid-v1:";
        LumeSha256Ctx ctx;
        sha256_init(&ctx);
        sha256_update(&ctx, k_sid_dom, sizeof(k_sid_dom) - 1u);
        sha256_update(&ctx, source_id, source_id_len);
        sha256_final(&ctx, digest);
        bytes = digest;
        blen = sizeof(digest);
    }

    size_t needed = 5u + blen * 2u + 1u;
    if (out_cap < needed) {
        return -ENOBUFS;
    }
    memcpy(out, "mice-", 5u);
    size_t w = 5u;
    for (size_t i = 0u; i < blen; i++) {
        out[w++] = k_hex[(bytes[i] >> 4) & 0x0Fu];
        out[w++] = k_hex[bytes[i] & 0x0Fu];
    }
    out[w] = '\0';
    return 0;
}

/* ---- Framed Non-Blocking-Poll [MS-MICE] Connection I/O & PIN Handshake ---- */

static int read_exact_timeout(int fd, uint8_t *buf, size_t need, uint64_t deadline_ms) {
    size_t got = 0u;
    while (got < need) {
        uint64_t now = lume_mc_mono_ms();
        if (now >= deadline_ms) {
            return -ETIMEDOUT;
        }
        int rem_ms = (int)(deadline_ms - now);
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, rem_ms);
        if (pr < 0) {
            if (errno == EINTR) {
                return -EINTR;
            }
            return -errno;
        }
        if (pr == 0) {
            return -ETIMEDOUT;
        }
        ssize_t n = recv(fd, buf + got, need - got, 0);
        if (n < 0) {
            if (errno == EINTR) {
                return -EINTR;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }
        got += (size_t)n;
    }
    return 0;
}

int lume_mice_read_frame_fd(int fd,
                            uint8_t *buf,
                            size_t buf_cap,
                            size_t *out_len,
                            int timeout_ms) {
    if (fd < 0 || !buf || !out_len || buf_cap < LUME_MICE_HEADER_SIZE || timeout_ms <= 0) {
        return -EINVAL;
    }
    *out_len = 0u;
    uint64_t deadline = lume_mc_mono_ms() + (uint64_t)timeout_ms;

    int rc = read_exact_timeout(fd, buf, LUME_MICE_HEADER_SIZE, deadline);
    if (rc != 0) {
        return rc;
    }
    uint16_t total_size = 0u;
    rc = lume_mice_peek_header(buf, LUME_MICE_HEADER_SIZE, &total_size);
    if (rc != 0) {
        return rc;
    }
    if ((size_t)total_size > buf_cap) {
        return -EMSGSIZE;
    }
    if (total_size > LUME_MICE_HEADER_SIZE) {
        rc = read_exact_timeout(fd, buf + LUME_MICE_HEADER_SIZE,
                                (size_t)total_size - LUME_MICE_HEADER_SIZE, deadline);
        if (rc != 0) {
            return rc;
        }
    }
    *out_len = (size_t)total_size;
    return 0;
}

int lume_mc_send_all(int fd, const uint8_t *buf, size_t len, int timeout_ms) {
    if (fd < 0 || !buf || len == 0u || timeout_ms <= 0) {
        return -EINVAL;
    }
    uint64_t deadline = lume_mc_mono_ms() + (uint64_t)timeout_ms;
    size_t sent = 0u;
    while (sent < len) {
        uint64_t now = lume_mc_mono_ms();
        if (now >= deadline) {
            return -ETIMEDOUT;
        }
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, (int)(deadline - now));
        if (pr < 0) {
            return (errno == EINTR) ? -EINTR : -errno;
        }
        if (pr == 0) {
            return -ETIMEDOUT;
        }
        ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL | MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR) return -EINTR;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }
        sent += (size_t)n;
    }
    return 0;
}

int lume_mice_write_frame_fd(int fd,
                             const uint8_t *buf,
                             size_t len,
                             int timeout_ms) {
    return lume_mc_send_all(fd, buf, len, timeout_ms);
}

static int read_csprng_nonce(uint8_t out[LUME_MICE_PIN_NONCE_BYTES]) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) {
        return -errno;
    }
    size_t got = 0u;
    while (got < LUME_MICE_PIN_NONCE_BYTES) {
        ssize_t n = read(fd, out + got, LUME_MICE_PIN_NONCE_BYTES - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            int err = errno;
            close(fd);
            return -err;
        }
        if (n == 0) {
            close(fd);
            return -EIO;
        }
        got += (size_t)n;
    }
    close(fd);
    return 0;
}

static void send_pin_reject_stop(int client_fd, int timeout_ms) {
    LumeMiceMessage rej;
    memset(&rej, 0, sizeof(rej));
    rej.version = LUME_MICE_VERSION_1;
    rej.command = LUME_MICE_CMD_STOP_PROJECTION;
    rej.has_pin_response_reason = true;
    rej.pin_response_reason = LUME_MICE_PIN_REASON_REJECTED;
    uint8_t wire[32];
    size_t wlen = 0u;
    if (lume_mice_build_message(&rej, wire, sizeof(wire), &wlen) == 0) {
        (void)lume_mice_write_frame_fd(client_fd, wire, wlen, timeout_ms);
    }
}

int lume_mice_server_handle_conn(int client_fd,
                                 const char *expected_pin,
                                 int frame_timeout_ms,
                                 LumeMiceSessionResult *out) {
    if (client_fd < 0 || !out || frame_timeout_ms <= 0) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    bool pin_required = (expected_pin != NULL && expected_pin[0] != '\0');

    uint8_t wire[LUME_MICE_MAX_MSG_SIZE];
    size_t wlen = 0u;
    LumeMiceMessage msg;

    int rc = lume_mice_read_frame_fd(client_fd, wire, sizeof(wire), &wlen, frame_timeout_ms);
    if (rc != 0) {
        return rc;
    }
    rc = lume_mice_parse_message(wire, wlen, &msg);
    if (rc != 0) {
        return rc;
    }

    bool pin_verified = false;
    if (pin_required) {
        /* When PIN auth is configured, peer MUST initiate handshake and complete
         * verified PIN_CHALLENGE -> PIN_RESPONSE before SOURCE_READY is accepted. */
        if (msg.command != LUME_MICE_CMD_SESSION_REQUEST &&
            msg.command != LUME_MICE_CMD_SECURITY_HANDSHAKE) {
            send_pin_reject_stop(client_fd, frame_timeout_ms);
            return -EACCES;
        }

        uint8_t nonce[LUME_MICE_PIN_NONCE_BYTES];
        rc = read_csprng_nonce(nonce);
        if (rc != 0) {
            send_pin_reject_stop(client_fd, frame_timeout_ms);
            return rc;
        }

        LumeMiceMessage ch;
        memset(&ch, 0, sizeof(ch));
        ch.version = LUME_MICE_VERSION_1;
        ch.command = LUME_MICE_CMD_PIN_CHALLENGE;
        ch.has_security_options = true;
        ch.security_options = LUME_MICE_SEC_OPT_PIN_REQUIRED;
        ch.has_pin_challenge = true;
        memcpy(ch.pin_challenge, nonce, LUME_MICE_PIN_NONCE_BYTES);
        ch.pin_challenge_len = LUME_MICE_PIN_NONCE_BYTES;

        uint8_t ch_wire[64];
        size_t ch_len = 0u;
        rc = lume_mice_build_message(&ch, ch_wire, sizeof(ch_wire), &ch_len);
        if (rc == 0) {
            rc = lume_mice_write_frame_fd(client_fd, ch_wire, ch_len, frame_timeout_ms);
        }
        if (rc != 0) {
            lume_mc_secure_zero(nonce, sizeof(nonce));
            return rc;
        }

        rc = lume_mice_read_frame_fd(client_fd, wire, sizeof(wire), &wlen, frame_timeout_ms);
        if (rc != 0) {
            lume_mc_secure_zero(nonce, sizeof(nonce));
            return rc;
        }
        LumeMiceMessage resp;
        rc = lume_mice_parse_message(wire, wlen, &resp);
        if (rc != 0 || resp.command != LUME_MICE_CMD_PIN_RESPONSE ||
            !resp.has_pin_challenge || resp.pin_challenge_len != LUME_MICE_PIN_HASH_BYTES) {
            lume_mc_secure_zero(nonce, sizeof(nonce));
            send_pin_reject_stop(client_fd, frame_timeout_ms);
            return -EACCES;
        }

        bool ok = lume_mice_verify_pin_hash(nonce, expected_pin, resp.pin_challenge);
        lume_mc_secure_zero(nonce, sizeof(nonce));
        if (!ok) {
            send_pin_reject_stop(client_fd, frame_timeout_ms);
            return -EACCES;
        }

        /* Send PIN_RESPONSE OK confirmation, then await SOURCE_READY on the same socket. */
        LumeMiceMessage ack;
        memset(&ack, 0, sizeof(ack));
        ack.version = LUME_MICE_VERSION_1;
        ack.command = LUME_MICE_CMD_PIN_RESPONSE;
        ack.has_pin_response_reason = true;
        ack.pin_response_reason = LUME_MICE_PIN_REASON_OK;
        uint8_t ack_wire[32];
        size_t ack_len = 0u;
        rc = lume_mice_build_message(&ack, ack_wire, sizeof(ack_wire), &ack_len);
        if (rc == 0) {
            rc = lume_mice_write_frame_fd(client_fd, ack_wire, ack_len, frame_timeout_ms);
        }
        if (rc != 0) {
            return rc;
        }

        rc = lume_mice_read_frame_fd(client_fd, wire, sizeof(wire), &wlen, frame_timeout_ms);
        if (rc != 0) {
            return rc;
        }
        rc = lume_mice_parse_message(wire, wlen, &msg);
        if (rc != 0) {
            return rc;
        }
        pin_verified = true;
    } else if (msg.command == LUME_MICE_CMD_SESSION_REQUEST) {
        /* Open mode allows optional SESSION_REQUEST followed by SOURCE_READY. */
        rc = lume_mice_read_frame_fd(client_fd, wire, sizeof(wire), &wlen, frame_timeout_ms);
        if (rc != 0) {
            return rc;
        }
        rc = lume_mice_parse_message(wire, wlen, &msg);
        if (rc != 0) {
            return rc;
        }
    }

    if (msg.command != LUME_MICE_CMD_SOURCE_READY) {
        return -EPROTO;
    }

    out->pin_verified = pin_verified;
    out->rtsp_port = msg.has_rtsp_port ? msg.rtsp_port : 7236u;
    snprintf(out->friendly_name_utf8, sizeof(out->friendly_name_utf8), "%s",
             msg.has_friendly_name ? msg.friendly_name_utf8 : "Miracast Source");

    if (msg.has_source_id) {
        memcpy(out->source_id, msg.source_id, msg.source_id_len);
        out->source_id_len = msg.source_id_len;
        out->has_source_id = true;
        if (lume_mice_format_peer_id(msg.source_id, msg.source_id_len,
                                     out->peer_id, sizeof(out->peer_id)) != 0) {
            snprintf(out->peer_id, sizeof(out->peer_id), "mice-unknown");
        }
    } else {
        snprintf(out->peer_id, sizeof(out->peer_id), "mice-anonymous");
    }

    return 0;
}

/* ---- Clean-Room mDNS `_display._tcp` Service Descriptor Helper ---- */

static bool valid_printable_token(const char *s, size_t max_len, bool allow_spaces) {
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t len = strlen(s);
    if (len > max_len) {
        return false;
    }
    bool non_space = false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c > 0x7Eu) {
            return false;
        }
        if (!allow_spaces && c == ' ') {
            return false;
        }
        if (c != ' ') {
            non_space = true;
        }
    }
    return non_space;
}

static int append_txt_kv(uint8_t *out, size_t out_cap, size_t *pos, const char *kv) {
    size_t len = strlen(kv);
    if (len == 0u || len > 255u) {
        return -EINVAL;
    }
    if (*pos > out_cap || (1u + len) > out_cap - *pos) {
        return -ENOBUFS;
    }
    out[(*pos)++] = (uint8_t)len;
    memcpy(out + *pos, kv, len);
    *pos += len;
    return 0;
}

int lume_mice_mdns_build_txt_wire(const LumeMiceMdnsDescriptor *desc,
                                  uint8_t *out,
                                  size_t out_cap,
                                  size_t *out_len) {
    if (!desc || !out || !out_len) {
        return -EINVAL;
    }
    uint16_t mice_port = (desc->mice_port != 0u) ? desc->mice_port : LUME_MICE_DEFAULT_PORT;
    uint16_t rtsp_port = (desc->rtsp_port != 0u) ? desc->rtsp_port : 7236u;
    if (!valid_printable_token(desc->instance_name, 63u, true) ||
        !valid_printable_token(desc->container_id, 47u, false)) {
        return -EINVAL;
    }

    char kv_cid[96];
    char kv_auth[16];
    char kv_ver[16];
    char kv_mice[32];
    char kv_rtsp[32];

    snprintf(kv_cid, sizeof(kv_cid), "container_id=%s", desc->container_id);
    snprintf(kv_auth, sizeof(kv_auth), "auth=%u", desc->pin_required ? 1u : 0u);
    snprintf(kv_ver, sizeof(kv_ver), "version=%u", LUME_MICE_VERSION_1);
    snprintf(kv_mice, sizeof(kv_mice), "mice_port=%u", (unsigned)mice_port);
    snprintf(kv_rtsp, sizeof(kv_rtsp), "rtsp_port=%u", (unsigned)rtsp_port);

    size_t pos = 0u;
    int rc = append_txt_kv(out, out_cap, &pos, kv_cid);
    if (rc == 0) rc = append_txt_kv(out, out_cap, &pos, kv_auth);
    if (rc == 0) rc = append_txt_kv(out, out_cap, &pos, kv_ver);
    if (rc == 0) rc = append_txt_kv(out, out_cap, &pos, kv_mice);
    if (rc == 0) rc = append_txt_kv(out, out_cap, &pos, kv_rtsp);
    if (rc != 0) {
        return rc;
    }
    *out_len = pos;
    return 0;
}

static int xml_escape(const char *src, char *dst, size_t dst_cap) {
    size_t w = 0u;
    for (size_t i = 0u; src[i] != '\0'; i++) {
        const char *rep = NULL;
        switch (src[i]) {
            case '&':  rep = "&amp;";  break;
            case '<':  rep = "&lt;";   break;
            case '>':  rep = "&gt;";   break;
            case '"':  rep = "&quot;"; break;
            case '\'': rep = "&apos;"; break;
            default:   break;
        }
        if (rep) {
            size_t rlen = strlen(rep);
            if (w + rlen >= dst_cap) {
                return -ENOBUFS;
            }
            memcpy(dst + w, rep, rlen);
            w += rlen;
        } else {
            if (w + 1u >= dst_cap) {
                return -ENOBUFS;
            }
            dst[w++] = src[i];
        }
    }
    dst[w] = '\0';
    return 0;
}

int lume_mice_mdns_render_avahi_xml(const LumeMiceMdnsDescriptor *desc,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len) {
    if (!desc || !out || out_cap == 0u || !out_len) {
        return -EINVAL;
    }
    if (!valid_printable_token(desc->instance_name, 63u, true) ||
        !valid_printable_token(desc->container_id, 47u, false)) {
        return -EINVAL;
    }
    uint16_t mice_port = (desc->mice_port != 0u) ? desc->mice_port : LUME_MICE_DEFAULT_PORT;
    uint16_t rtsp_port = (desc->rtsp_port != 0u) ? desc->rtsp_port : 7236u;

    /* Worst-case XML expansion is 6x ("&quot;" / "&apos;"): 63*6+1=379, 47*6+1=283. */
    char esc_name[384];
    char esc_cid[288];
    if (xml_escape(desc->instance_name, esc_name, sizeof(esc_name)) != 0 ||
        xml_escape(desc->container_id, esc_cid, sizeof(esc_cid)) != 0) {
        return -ENOBUFS;
    }

    int n = snprintf(
        out, out_cap,
        "<?xml version=\"1.0\" standalone='no'?>\n"
        "<!DOCTYPE service-group SYSTEM \"avahi-service.dtd\">\n"
        "<service-group>\n"
        "  <name replace-wildcards=\"no\">%s</name>\n"
        "  <service>\n"
        "    <type>_display._tcp</type>\n"
        "    <port>%u</port>\n"
        "    <txt-record>container_id=%s</txt-record>\n"
        "    <txt-record>auth=%u</txt-record>\n"
        "    <txt-record>version=%u</txt-record>\n"
        "    <txt-record>rtsp_port=%u</txt-record>\n"
        "  </service>\n"
        "</service-group>\n",
        esc_name,
        (unsigned)mice_port,
        esc_cid,
        desc->pin_required ? 1u : 0u,
        LUME_MICE_VERSION_1,
        (unsigned)rtsp_port);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    *out_len = (size_t)n;
    return 0;
}
