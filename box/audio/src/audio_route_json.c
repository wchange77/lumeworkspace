/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Strict zero-dependency Contract 3 v0.2/v0.3 `audio.route` NDJSON codec.
 *
 * Wire format (docs/CONTRACTS.md):
 *   {"v":1,"type":"audio.route","mode":"focus|mix_all|lock","tile_id":N}
 *   Optional v0.3 field: ,"base_rev":<uint64> (defaults to 0 when omitted)
 *
 * Enforced invariants:
 *   - Exact JSON object syntax (RFC 8259) with optional surrounding whitespace / trailing newline.
 *   - No duplicate keys, no unknown keys, no trailing tokens.
 *   - "v" == 1 (exact unsigned integer, not string/float/bool).
 *   - "type" == "audio.route".
 *   - "mode" in {"focus", "mix_all", "lock"}.
 *   - "tile_id" is a uint32_t satisfying Contract 3 invariants:
 *       focus / mix_all => tile_id == 0
 *       lock            => tile_id > 0
 *   - Optional "base_rev" is a strict uint64_t (0 = skip optimistic concurrency check).
 */

#include "lume_audio_bus.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

int lume_audio_route_validate(LumeAudioRouteMode mode, uint32_t tile_id) {
    switch (mode) {
    case LUME_AUDIO_ROUTE_FOCUS:
    case LUME_AUDIO_ROUTE_MIX_ALL:
        return (tile_id == 0u) ? LUME_AUDIO_OK : LUME_AUDIO_ERR_INVALID;
    case LUME_AUDIO_ROUTE_LOCK:
        return (tile_id > 0u) ? LUME_AUDIO_OK : LUME_AUDIO_ERR_INVALID;
    default:
        return LUME_AUDIO_ERR_INVALID;
    }
}

const char *lume_audio_route_mode_to_str(LumeAudioRouteMode mode) {
    switch (mode) {
    case LUME_AUDIO_ROUTE_FOCUS:
        return "focus";
    case LUME_AUDIO_ROUTE_MIX_ALL:
        return "mix_all";
    case LUME_AUDIO_ROUTE_LOCK:
        return "lock";
    default:
        return NULL;
    }
}

int lume_audio_route_mode_from_str(const char *str, size_t len, LumeAudioRouteMode *out) {
    if (str == NULL || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (len == 5u && memcmp(str, "focus", 5u) == 0) {
        *out = LUME_AUDIO_ROUTE_FOCUS;
        return LUME_AUDIO_OK;
    }
    if (len == 7u && memcmp(str, "mix_all", 7u) == 0) {
        *out = LUME_AUDIO_ROUTE_MIX_ALL;
        return LUME_AUDIO_OK;
    }
    if (len == 4u && memcmp(str, "lock", 4u) == 0) {
        *out = LUME_AUDIO_ROUTE_LOCK;
        return LUME_AUDIO_OK;
    }
    return LUME_AUDIO_ERR_INVALID;
}

int lume_audio_route_format_json(const LumeAudioRoute *route, char *buf,
                                 size_t buf_size, size_t *written_out) {
    if (route == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (lume_audio_route_validate(route->mode, route->tile_id) != LUME_AUDIO_OK) {
        return LUME_AUDIO_ERR_INVALID;
    }
    const char *mode_str = lume_audio_route_mode_to_str(route->mode);
    if (mode_str == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }

    int needed = snprintf(buf, (buf != NULL) ? buf_size : 0u,
                          "{\"v\":1,\"type\":\"audio.route\",\"mode\":\"%s\",\"tile_id\":%u}",
                          mode_str, (unsigned int)route->tile_id);
    if (needed < 0) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (written_out != NULL) {
        *written_out = (size_t)needed;
    }
    if (buf == NULL || (size_t)needed >= buf_size) {
        return LUME_AUDIO_ERR_FULL;
    }
    return LUME_AUDIO_OK;
}

typedef struct JsonCursor {
    const char *p;
    const char *end;
} JsonCursor;

static void skip_ws(JsonCursor *c) {
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->p++;
        } else {
            break;
        }
    }
}

static bool consume_char(JsonCursor *c, char expected) {
    skip_ws(c);
    if (c->p < c->end && *c->p == expected) {
        c->p++;
        return true;
    }
    return false;
}

static int parse_hex4(const char *p, uint32_t *out) {
    uint32_t val = 0u;
    for (int i = 0; i < 4; i++) {
        unsigned char ch = (unsigned char)p[i];
        uint32_t d;
        if (ch >= '0' && ch <= '9') {
            d = (uint32_t)(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            d = (uint32_t)(ch - 'a' + 10);
        } else if (ch >= 'A' && ch <= 'F') {
            d = (uint32_t)(ch - 'A' + 10);
        } else {
            return -1;
        }
        val = (val << 4) | d;
    }
    *out = val;
    return 0;
}

/* Parse a short JSON ASCII string into `out_buf` (max 31 chars, sufficient for audio.route). */
static int parse_json_string(JsonCursor *c, char *out_buf, size_t out_cap, size_t *out_len) {
    skip_ws(c);
    if (c->p >= c->end || *c->p != '"') {
        return LUME_AUDIO_ERR_INVALID;
    }
    c->p++; /* opening quote */

    size_t len = 0u;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p++;
        if (ch == '"') {
            out_buf[len] = '\0';
            *out_len = len;
            return LUME_AUDIO_OK;
        }
        if (ch < 0x20u) {
            return LUME_AUDIO_ERR_INVALID; /* Unescaped control character */
        }
        char decoded;
        if (ch == '\\') {
            if (c->p >= c->end) {
                return LUME_AUDIO_ERR_INVALID;
            }
            unsigned char esc = (unsigned char)*c->p++;
            switch (esc) {
            case '"':  decoded = '"';  break;
            case '\\': decoded = '\\'; break;
            case '/':  decoded = '/';  break;
            case 'b':  decoded = '\b'; break;
            case 'f':  decoded = '\f'; break;
            case 'n':  decoded = '\n'; break;
            case 'r':  decoded = '\r'; break;
            case 't':  decoded = '\t'; break;
            case 'u': {
                if ((size_t)(c->end - c->p) < 4u) {
                    return LUME_AUDIO_ERR_INVALID;
                }
                uint32_t cp = 0u;
                if (parse_hex4(c->p, &cp) != 0 || cp == 0u || cp > 0x7Fu) {
                    return LUME_AUDIO_ERR_INVALID;
                }
                c->p += 4;
                decoded = (char)cp;
                break;
            }
            default:
                return LUME_AUDIO_ERR_INVALID;
            }
        } else {
            decoded = (char)ch;
        }

        if (len + 1u >= out_cap) {
            return LUME_AUDIO_ERR_INVALID;
        }
        out_buf[len++] = decoded;
    }
    return LUME_AUDIO_ERR_INVALID; /* Unterminated string */
}

/* Strictly parse a JSON non-negative integer fitting into uint64_t (no leading zeros, no float). */
static int parse_json_u64(JsonCursor *c, uint64_t *out) {
    skip_ws(c);
    if (c->p >= c->end) {
        return LUME_AUDIO_ERR_INVALID;
    }
    unsigned char first = (unsigned char)*c->p;
    if (first < '0' || first > '9') {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (first == '0') {
        c->p++;
        /* Leading zero followed by another digit is invalid JSON; fraction/exponent rejected too. */
        if (c->p < c->end) {
            unsigned char next = (unsigned char)*c->p;
            if ((next >= '0' && next <= '9') || next == '.' || next == 'e' || next == 'E') {
                return LUME_AUDIO_ERR_INVALID;
            }
        }
        *out = 0u;
        return LUME_AUDIO_OK;
    }

    uint64_t val = 0u;
    while (c->p < c->end) {
        unsigned char ch = (unsigned char)*c->p;
        if (ch >= '0' && ch <= '9') {
            uint64_t digit = (uint64_t)(ch - '0');
            if (val > (UINT64_MAX - digit) / 10u) {
                return LUME_AUDIO_ERR_INVALID;
            }
            val = val * 10u + digit;
            c->p++;
        } else if (ch == '.' || ch == 'e' || ch == 'E') {
            return LUME_AUDIO_ERR_INVALID;
        } else {
            break;
        }
    }
    *out = val;
    return LUME_AUDIO_OK;
}

/* Strictly parse a JSON non-negative integer fitting into uint32_t (no leading zeros, no float). */
static int parse_json_u32(JsonCursor *c, uint32_t *out) {
    uint64_t val = 0u;
    int rc = parse_json_u64(c, &val);
    if (rc != LUME_AUDIO_OK || val > UINT32_MAX) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = (uint32_t)val;
    return LUME_AUDIO_OK;
}

int lume_audio_route_parse_json(const char *json, size_t json_len, LumeAudioRoute *out) {
    if (json == NULL || json_len == 0u || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }

    JsonCursor c;
    c.p = json;
    c.end = json + json_len;

    if (!consume_char(&c, '{')) {
        return LUME_AUDIO_ERR_INVALID;
    }

    bool seen_v = false;
    bool seen_type = false;
    bool seen_mode = false;
    bool seen_tile_id = false;
    bool seen_base_rev = false;

    uint32_t version = 0u;
    LumeAudioRouteMode mode = LUME_AUDIO_ROUTE_FOCUS;
    uint32_t tile_id = 0u;
    uint64_t base_rev = 0u;

    skip_ws(&c);
    if (c.p >= c.end || *c.p == '}') {
        return LUME_AUDIO_ERR_INVALID; /* Empty object missing required keys */
    }

    for (;;) {
        char key[32];
        size_t key_len = 0u;
        if (parse_json_string(&c, key, sizeof(key), &key_len) != LUME_AUDIO_OK) {
            return LUME_AUDIO_ERR_INVALID;
        }
        if (!consume_char(&c, ':')) {
            return LUME_AUDIO_ERR_INVALID;
        }

        if (key_len == 1u && key[0] == 'v') {
            if (seen_v || parse_json_u32(&c, &version) != LUME_AUDIO_OK) {
                return LUME_AUDIO_ERR_INVALID;
            }
            seen_v = true;
        } else if (key_len == 4u && memcmp(key, "type", 4u) == 0) {
            char val[32];
            size_t val_len = 0u;
            if (seen_type || parse_json_string(&c, val, sizeof(val), &val_len) != LUME_AUDIO_OK) {
                return LUME_AUDIO_ERR_INVALID;
            }
            if (val_len != 11u || memcmp(val, "audio.route", 11u) != 0) {
                return LUME_AUDIO_ERR_INVALID;
            }
            seen_type = true;
        } else if (key_len == 4u && memcmp(key, "mode", 4u) == 0) {
            char val[32];
            size_t val_len = 0u;
            if (seen_mode || parse_json_string(&c, val, sizeof(val), &val_len) != LUME_AUDIO_OK) {
                return LUME_AUDIO_ERR_INVALID;
            }
            if (lume_audio_route_mode_from_str(val, val_len, &mode) != LUME_AUDIO_OK) {
                return LUME_AUDIO_ERR_INVALID;
            }
            seen_mode = true;
        } else if (key_len == 7u && memcmp(key, "tile_id", 7u) == 0) {
            if (seen_tile_id || parse_json_u32(&c, &tile_id) != LUME_AUDIO_OK) {
                return LUME_AUDIO_ERR_INVALID;
            }
            seen_tile_id = true;
        } else if (key_len == 8u && memcmp(key, "base_rev", 8u) == 0) {
            if (seen_base_rev || parse_json_u64(&c, &base_rev) != LUME_AUDIO_OK) {
                return LUME_AUDIO_ERR_INVALID;
            }
            seen_base_rev = true;
        } else {
            return LUME_AUDIO_ERR_INVALID; /* Unknown key rejected strictly */
        }

        skip_ws(&c);
        if (c.p >= c.end) {
            return LUME_AUDIO_ERR_INVALID;
        }
        if (*c.p == ',') {
            c.p++;
            continue;
        }
        if (*c.p == '}') {
            c.p++;
            break;
        }
        return LUME_AUDIO_ERR_INVALID;
    }

    skip_ws(&c);
    if (c.p != c.end) {
        return LUME_AUDIO_ERR_INVALID; /* Trailing non-whitespace garbage */
    }

    if (!seen_v || !seen_type || !seen_mode || !seen_tile_id) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (version != 1u) {
        return LUME_AUDIO_ERR_INVALID;
    }
    if (lume_audio_route_validate(mode, tile_id) != LUME_AUDIO_OK) {
        return LUME_AUDIO_ERR_INVALID;
    }

    (void)base_rev;
    out->mode = mode;
    out->tile_id = tile_id;
    return LUME_AUDIO_OK;
}
