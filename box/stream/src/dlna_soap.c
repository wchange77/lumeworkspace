/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_dlna.h"
#include "stream_internal.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool ci_has_token(const char *buf, size_t len, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0u || nlen > len) return false;
    for (size_t i = 0u; i + nlen <= len; i++) {
        size_t j = 0u;
        while (j < nlen && tolower((unsigned char)buf[i + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nlen) return true;
    }
    return false;
}

static int validate_entity_refs(const char *xml, size_t len) {
    for (size_t i = 0u; i < len; i++) {
        if (xml[i] != '&') continue;
        size_t semi = i + 1u;
        while (semi < len && semi - i <= 12u && xml[semi] != ';') {
            semi++;
        }
        if (semi >= len || xml[semi] != ';') {
            return -EACCES;
        }
        size_t elen = semi - (i + 1u);
        const char *ent = xml + i + 1u;
        bool ok = false;
        if ((elen == 3u && memcmp(ent, "amp", 3u) == 0) ||
            (elen == 2u && memcmp(ent, "lt", 2u) == 0) ||
            (elen == 2u && memcmp(ent, "gt", 2u) == 0) ||
            (elen == 4u && memcmp(ent, "quot", 4u) == 0) ||
            (elen == 4u && memcmp(ent, "apos", 4u) == 0)) {
            ok = true;
        } else if (elen >= 2u && ent[0] == '#') {
            uint32_t cp = 0u;
            bool valid_num = true;
            if (ent[1] == 'x' || ent[1] == 'X') {
                if (elen < 3u || elen > 8u) valid_num = false;
                for (size_t k = 2u; k < elen && valid_num; k++) {
                    char ch = ent[k];
                    uint32_t d = 0u;
                    if (ch >= '0' && ch <= '9') d = (uint32_t)(ch - '0');
                    else if (ch >= 'a' && ch <= 'f') d = (uint32_t)(ch - 'a' + 10);
                    else if (ch >= 'A' && ch <= 'F') d = (uint32_t)(ch - 'A' + 10);
                    else valid_num = false;
                    cp = (cp << 4) | d;
                }
            } else {
                if (elen > 8u) valid_num = false;
                for (size_t k = 1u; k < elen && valid_num; k++) {
                    if (ent[k] < '0' || ent[k] > '9') valid_num = false;
                    else cp = cp * 10u + (uint32_t)(ent[k] - '0');
                }
            }
            if (valid_num && cp >= 0x20u && cp != 0x7Fu && cp <= 0x10FFFFu) {
                ok = true;
            }
        }
        if (!ok) {
            return -EACCES; /* Reject custom / external / malformed entity expansion */
        }
        i = semi;
    }
    return 0;
}

int lume_dlna_xml_security_check(const char *xml, size_t xml_len) {
    if (!xml || xml_len == 0u) return -EINVAL;
    if (xml_len > LUME_DLNA_MAX_SOAP_BYTES) return -EMSGSIZE;

    for (size_t i = 0u; i < xml_len; i++) {
        unsigned char c = (unsigned char)xml[i];
        if (c == 0u || c == 0x7Fu || (c < 0x20u && c != '\t' && c != '\r' && c != '\n')) {
            return -EINVAL;
        }
    }
    if (!lume_stream_is_valid_utf8(xml, xml_len)) {
        return -EINVAL;
    }

    /* Unconditionally reject DTD / XXE / entity declarations and stylesheet PIs. */
    if (ci_has_token(xml, xml_len, "<!doctype") ||
        ci_has_token(xml, xml_len, "<!entity") ||
        ci_has_token(xml, xml_len, "<!element") ||
        ci_has_token(xml, xml_len, "<!attlist") ||
        ci_has_token(xml, xml_len, "<!notation") ||
        ci_has_token(xml, xml_len, "<?xml-stylesheet")) {
        return -EACCES;
    }

    return validate_entity_refs(xml, xml_len);
}

static int decode_xml_entities(const char *src,
                               size_t src_len,
                               char *dst,
                               size_t dst_cap,
                               size_t *out_len) {
    if (!dst || dst_cap == 0u) return -EINVAL;
    size_t w = 0u;
    for (size_t i = 0u; i < src_len; i++) {
        char ch = src[i];
        if (ch == '&') {
            if (i + 5u <= src_len && memcmp(src + i, "&amp;", 5u) == 0) {
                ch = '&';
                i += 4u;
            } else if (i + 4u <= src_len && memcmp(src + i, "&lt;", 4u) == 0) {
                ch = '<';
                i += 3u;
            } else if (i + 4u <= src_len && memcmp(src + i, "&gt;", 4u) == 0) {
                ch = '>';
                i += 3u;
            } else if (i + 6u <= src_len && memcmp(src + i, "&quot;", 6u) == 0) {
                ch = '"';
                i += 5u;
            } else if (i + 6u <= src_len && memcmp(src + i, "&apos;", 6u) == 0) {
                ch = '\'';
                i += 5u;
            }
        }
        if (w + 1u >= dst_cap) {
            dst[w] = '\0';
            if (out_len) *out_len = w;
            return -EMSGSIZE;
        }
        dst[w++] = ch;
    }
    dst[w] = '\0';
    if (out_len) *out_len = w;
    return 0;
}

/* Extracts inner text of the first XML element matching local name `tag` (ignoring namespace prefix).
 * Returns 1 if found and decoded completely, 0 if not found, or -EMSGSIZE on buffer truncation. */
static int extract_xml_tag(const char *xml,
                           size_t xml_len,
                           const char *tag,
                           char *out,
                           size_t out_cap) {
    size_t tlen = strlen(tag);
    const char *p = xml;
    const char *end = xml + xml_len;

    while (p < end) {
        const char *lt = memchr(p, '<', (size_t)(end - p));
        if (!lt) return 0;
        const char *gt = memchr(lt + 1, '>', (size_t)(end - (lt + 1)));
        if (!gt) return 0;

        if (lt + 1 < gt && lt[1] != '/' && lt[1] != '?' && lt[1] != '!') {
            /* Tag name ends at whitespace, '/', or '>' */
            const char *name_start = lt + 1;
            const char *name_end = name_start;
            while (name_end < gt && *name_end != ' ' && *name_end != '\t' &&
                   *name_end != '\r' && *name_end != '\n' && *name_end != '/') {
                name_end++;
            }
            /* Strip optional namespace prefix "ns:" */
            const char *local = name_start;
            for (const char *q = name_start; q < name_end; q++) {
                if (*q == ':') local = q + 1;
            }
            size_t llen = (size_t)(name_end - local);
            if (llen == tlen && memcmp(local, tag, tlen) == 0) {
                if (gt > lt + 1 && gt[-1] == '/') {
                    if (out && out_cap > 0u) out[0] = '\0';
                    return 1;
                }
                const char *val_start = gt + 1;
                /* Find matching closing tag </[ns:]tag> */
                const char *scan = val_start;
                while (scan < end) {
                    const char *clt = memchr(scan, '<', (size_t)(end - scan));
                    if (!clt) return 0;
                    const char *cgt = memchr(clt + 1, '>', (size_t)(end - (clt + 1)));
                    if (!cgt) return 0;
                    if (clt + 2 < cgt && clt[1] == '/') {
                        const char *cname = clt + 2;
                        const char *cend = cgt;
                        while (cend > cname && (cend[-1] == ' ' || cend[-1] == '\t')) cend--;
                        const char *clocal = cname;
                        for (const char *q = cname; q < cend; q++) {
                            if (*q == ':') clocal = q + 1;
                        }
                        if ((size_t)(cend - clocal) == tlen && memcmp(clocal, tag, tlen) == 0) {
                            int drc = decode_xml_entities(val_start, (size_t)(clt - val_start),
                                                          out, out_cap, NULL);
                            if (drc != 0) return drc;
                            return 1;
                        }
                    }
                    scan = cgt + 1;
                }
                return 0;
            }
        }
        p = gt + 1;
    }
    return 0;
}

static LumeDlnaSoapAction parse_action_name(const char *hdr, const char *body, size_t body_len) {
    char name[64] = {0};
    if (hdr && hdr[0] != '\0') {
        const char *hash = strrchr(hdr, '#');
        const char *start = hash ? hash + 1 : hdr;
        while (*start == '"' || *start == ' ' || *start == '\t') start++;
        size_t n = 0u;
        while (start[n] != '\0' && start[n] != '"' && start[n] != ' ' &&
               start[n] != '\r' && start[n] != '\n' && n + 1u < sizeof(name)) {
            name[n] = start[n];
            n++;
        }
        name[n] = '\0';
    }

    if (name[0] != '\0') {
        if (strcmp(name, "SetAVTransportURI") == 0) return LUME_DLNA_ACTION_SET_AV_URI;
        if (strcmp(name, "Play") == 0)              return LUME_DLNA_ACTION_PLAY;
        if (strcmp(name, "Pause") == 0)             return LUME_DLNA_ACTION_PAUSE;
        if (strcmp(name, "Stop") == 0)              return LUME_DLNA_ACTION_STOP;
        if (strcmp(name, "GetTransportInfo") == 0)  return LUME_DLNA_ACTION_GET_TRANSPORT_INFO;
        if (strcmp(name, "GetPositionInfo") == 0)   return LUME_DLNA_ACTION_GET_POSITION_INFO;
        if (strcmp(name, "GetVolume") == 0)         return LUME_DLNA_ACTION_GET_VOLUME;
        if (strcmp(name, "SetVolume") == 0)         return LUME_DLNA_ACTION_SET_VOLUME;
        if (strcmp(name, "GetMute") == 0)           return LUME_DLNA_ACTION_GET_MUTE;
        if (strcmp(name, "SetMute") == 0)           return LUME_DLNA_ACTION_SET_MUTE;
        return LUME_DLNA_ACTION_UNKNOWN;
    }

    /* Fallback to SOAP body action element if SOAPACTION header was omitted. */
    if (ci_has_token(body, body_len, "SetAVTransportURI")) return LUME_DLNA_ACTION_SET_AV_URI;
    if (ci_has_token(body, body_len, "GetTransportInfo"))  return LUME_DLNA_ACTION_GET_TRANSPORT_INFO;
    if (ci_has_token(body, body_len, "GetPositionInfo"))   return LUME_DLNA_ACTION_GET_POSITION_INFO;
    if (ci_has_token(body, body_len, "SetVolume"))         return LUME_DLNA_ACTION_SET_VOLUME;
    if (ci_has_token(body, body_len, "GetVolume"))         return LUME_DLNA_ACTION_GET_VOLUME;
    if (ci_has_token(body, body_len, "SetMute"))           return LUME_DLNA_ACTION_SET_MUTE;
    if (ci_has_token(body, body_len, "GetMute"))           return LUME_DLNA_ACTION_GET_MUTE;
    if (ci_has_token(body, body_len, ":Play") || ci_has_token(body, body_len, "<Play")) {
        return LUME_DLNA_ACTION_PLAY;
    }
    if (ci_has_token(body, body_len, ":Pause") || ci_has_token(body, body_len, "<Pause")) {
        return LUME_DLNA_ACTION_PAUSE;
    }
    if (ci_has_token(body, body_len, ":Stop") || ci_has_token(body, body_len, "<Stop")) {
        return LUME_DLNA_ACTION_STOP;
    }
    return LUME_DLNA_ACTION_UNKNOWN;
}

static bool parse_u32_str(const char *s, uint32_t *out) {
    if (!s || s[0] == '\0') return false;
    while (*s == ' ' || *s == '\t') s++;
    if (*s < '0' || *s > '9') return false;
    uint64_t v = 0u;
    while (*s >= '0' && *s <= '9') {
        v = v * 10u + (uint64_t)(*s - '0');
        if (v > UINT32_MAX) return false;
        s++;
    }
    while (*s == ' ' || *s == '\t') s++;
    if (*s != '\0') return false;
    *out = (uint32_t)v;
    return true;
}

static void sanitize_title_inplace(char *s, size_t max_len) {
    size_t raw_len = strlen(s);
    size_t i = 0u;
    size_t w = 0u;
    while (i < raw_len && w < max_len) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c == 0x7Fu) {
            i++;
            continue;
        }
        if (c >= 0x80u) {
            size_t seq = 0u;
            if (!lume_stream_is_valid_utf8_seq((const unsigned char *)s + i, raw_len - i, &seq)) {
                i++;
                continue;
            }
            if (w + seq > max_len) break;
            if (w != i) {
                memmove(s + w, s + i, seq);
            }
            w += seq;
            i += seq;
        } else {
            s[w++] = (char)c;
            i++;
        }
    }
    while (w > 0u && s[w - 1u] == ' ') w--;
    s[w] = '\0';
}

int lume_dlna_parse_soap_request(const char *soap_action_hdr,
                                 const char *body,
                                 size_t body_len,
                                 uint32_t url_flags,
                                 LumeDlnaSoapRequest *out) {
    if (!body || body_len == 0u || !out) return -EINVAL;
    int sec = lume_dlna_xml_security_check(body, body_len);
    if (sec != 0) return sec;

    LumeDlnaSoapRequest req;
    memset(&req, 0, sizeof(req));
    req.action = parse_action_name(soap_action_hdr, body, body_len);
    if (req.action == LUME_DLNA_ACTION_UNKNOWN) {
        return -EPROTONOSUPPORT;
    }

    char inst_buf[32] = {0};
    int irc = extract_xml_tag(body, body_len, "InstanceID", inst_buf, sizeof(inst_buf));
    if (irc < 0) return irc;
    if (irc > 0) {
        uint32_t iid = 0u;
        if (!parse_u32_str(inst_buf, &iid)) return -EINVAL;
        req.instance_id = iid;
    }

    switch (req.action) {
        case LUME_DLNA_ACTION_SET_AV_URI: {
            char raw_uri[LUME_STREAM_URL_MAX + 1u] = {0};
            int urc = extract_xml_tag(body, body_len, "CurrentURI", raw_uri, sizeof(raw_uri));
            if (urc < 0) return urc;
            if (urc == 0 || raw_uri[0] == '\0') {
                return -EINVAL;
            }
            LumeStreamParsedUrl parsed;
            int rc = lume_stream_validate_url(raw_uri, LUME_URL_MASK_HTTP_ONLY, url_flags,
                                              LUME_STREAM_URL_MAX, &parsed);
            if (rc != 0) return rc;
            snprintf(req.current_uri, sizeof(req.current_uri), "%s", parsed.normalized);

            char meta[LUME_DLNA_MAX_METADATA_LEN + 1u] = {0};
            int mrc = extract_xml_tag(body, body_len, "CurrentURIMetaData", meta, sizeof(meta));
            if (mrc < 0) return mrc;
            if (mrc > 0 && meta[0] != '\0') {
                /* Propagate XXE / DTD / entity security failures immediately (never swallow). */
                int msec = lume_dlna_xml_security_check(meta, strlen(meta));
                if (msec != 0) return msec;

                char title_buf[512] = {0};
                int trc = extract_xml_tag(meta, strlen(meta), "title", title_buf, sizeof(title_buf));
                if (trc > 0 && title_buf[0] != '\0') {
                    sanitize_title_inplace(title_buf, LUME_STREAM_LABEL_MAX);
                    snprintf(req.title, sizeof(req.title), "%.*s",
                             (int)(sizeof(req.title) - 1u), title_buf);
                }
            }
            break;
        }
        case LUME_DLNA_ACTION_PLAY: {
            int src = extract_xml_tag(body, body_len, "Speed", req.speed, sizeof(req.speed));
            if (src < 0) return src;
            if (src == 0 || req.speed[0] == '\0') {
                snprintf(req.speed, sizeof(req.speed), "1");
            }
            break;
        }
        case LUME_DLNA_ACTION_SET_VOLUME: {
            char vol_buf[16] = {0};
            uint32_t vol = 0u;
            int vrc = extract_xml_tag(body, body_len, "DesiredVolume", vol_buf, sizeof(vol_buf));
            if (vrc < 0) return vrc;
            if (vrc == 0 || !parse_u32_str(vol_buf, &vol) || vol > 100u) {
                return -EINVAL;
            }
            req.volume = vol;
            break;
        }
        case LUME_DLNA_ACTION_SET_MUTE: {
            char mute_buf[16] = {0};
            int mtrc = extract_xml_tag(body, body_len, "DesiredMute", mute_buf, sizeof(mute_buf));
            if (mtrc < 0) return mtrc;
            if (mtrc == 0) return -EINVAL;
            if (strcmp(mute_buf, "1") == 0 || strcmp(mute_buf, "true") == 0) {
                req.mute = true;
            } else if (strcmp(mute_buf, "0") == 0 || strcmp(mute_buf, "false") == 0) {
                req.mute = false;
            } else {
                return -EINVAL;
            }
            break;
        }
        default:
            break;
    }

    *out = req;
    return 0;
}
