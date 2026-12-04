/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Strict stream URL validator & SSRF/injection filter for box/stream.
 */
#ifndef LUME_STREAM_URL_H
#define LUME_STREAM_URL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_STREAM_FAV_URL_MAX 512u
#define LUME_STREAM_URL_MAX 1024u

typedef enum LumeStreamScheme {
    LUME_STREAM_SCHEME_UNKNOWN = 0,
    LUME_STREAM_SCHEME_RTSP    = 1,
    LUME_STREAM_SCHEME_RTMP    = 2,
    LUME_STREAM_SCHEME_SRT     = 3,
    LUME_STREAM_SCHEME_HTTP    = 4,
    LUME_STREAM_SCHEME_HTTPS   = 5,
    LUME_STREAM_SCHEME_UDP     = 6,
    LUME_STREAM_SCHEME_MPEGTS  = 7
} LumeStreamScheme;

#define LUME_URL_SCHEME_RTSP   (1u << 0)
#define LUME_URL_SCHEME_RTMP   (1u << 1)
#define LUME_URL_SCHEME_SRT    (1u << 2)
#define LUME_URL_SCHEME_HTTP   (1u << 3)
#define LUME_URL_SCHEME_HTTPS  (1u << 4)
#define LUME_URL_SCHEME_UDP    (1u << 5)
#define LUME_URL_SCHEME_MPEGTS (1u << 6)

#define LUME_URL_MASK_FAVORITES \
    (LUME_URL_SCHEME_RTSP | LUME_URL_SCHEME_RTMP | LUME_URL_SCHEME_SRT | \
     LUME_URL_SCHEME_HTTP | LUME_URL_SCHEME_HTTPS)

#define LUME_URL_MASK_HTTP_ONLY \
    (LUME_URL_SCHEME_HTTP | LUME_URL_SCHEME_HTTPS)

#define LUME_URL_MASK_ALL_PULL \
    (LUME_URL_MASK_FAVORITES | LUME_URL_SCHEME_UDP | LUME_URL_SCHEME_MPEGTS)

/* Optional policy flags for URL validation. */
#define LUME_URL_FLAG_DENY_LOOPBACK (1u << 0) /* Reject 127.0.0.0/8, ::1, localhost, 0.0.0.0 */
#define LUME_URL_FLAG_DENY_METADATA (1u << 1) /* Reject link-local cloud metadata 169.254.169.254 */

typedef struct LumeStreamParsedUrl {
    LumeStreamScheme scheme;
    char normalized[LUME_STREAM_URL_MAX + 1u];
    char host[256];
    uint16_t port; /* 0 if omitted */
    bool is_ipv6;
    bool is_loopback;
    bool is_link_local_metadata;
} LumeStreamParsedUrl;

/*
 * Strictly validates `raw_url` against `allowed_scheme_mask`, `flags`, and `max_len`
 * (0 uses LUME_STREAM_URL_MAX). Unconditionally rejects file://, pipe:, concat:,
 * control chars, whitespace, shell metacharacters, path traversal, and invalid hosts/ports.
 * Normalizes the scheme to lowercase into out->normalized.
 * Returns 0 on success or -EINVAL / -EACCES / -EMSGSIZE on rejection.
 */
int lume_stream_validate_url(const char *raw_url,
                             uint32_t allowed_scheme_mask,
                             uint32_t flags,
                             size_t max_len,
                             LumeStreamParsedUrl *out);

const char *lume_stream_scheme_name(LumeStreamScheme scheme);

/* Derives a compact human-readable title matching box/crates/hud/src/favorites.rs. */
int lume_stream_derive_title(const char *validated_url, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif

#endif /* LUME_STREAM_URL_H */
