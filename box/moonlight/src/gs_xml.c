/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Just enough XML for the GameStream answers: `<root status_code="200"><tag>text</tag>...</root>`.
 * No library, no recursion, no allocation. The input is whatever the host sent, so every read is
 * bounded by the given length and every extracted string is checked before it is used.
 */
#include "gs_internal.h"
#include "ml_internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static const char *find_bytes(const char *p, const char *end, const char *needle, size_t nlen) {
    if (nlen == 0u || (size_t)(end - p) < nlen) return NULL;
    const char *last = end - nlen;
    for (; p <= last; p++) {
        p = memchr(p, needle[0], (size_t)(last - p) + 1u);
        if (!p) return NULL;
        if (memcmp(p, needle, nlen) == 0) return p;
    }
    return NULL;
}

static bool tag_name_ok(const char *tag) {
    size_t n = strlen(tag);
    if (n == 0u || n > 32u) return false;
    for (size_t i = 0u; i < n; i++) {
        char c = tag[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return true;
}

/* Finds `<tag>` or `<tag/>` at or after from. On success *content_begin points after '>' and
 * *self_closing says there is no content. */
static bool find_open(const char *from, const char *end, const char *tag,
                      const char **elem_begin, const char **content_begin, bool *self_closing) {
    size_t tlen = strlen(tag);
    const char *p = from;
    while (p < end) {
        p = memchr(p, '<', (size_t)(end - p));
        if (!p) return false;
        if ((size_t)(end - p) >= tlen + 2u && memcmp(p + 1, tag, tlen) == 0) {
            if (p[1 + tlen] == '>') {
                *elem_begin = p;
                *content_begin = p + tlen + 2u;
                *self_closing = false;
                return true;
            }
            if (p[1 + tlen] == '/' && (size_t)(end - p) >= tlen + 3u && p[2 + tlen] == '>') {
                *elem_begin = p;
                *content_begin = p + tlen + 3u;
                *self_closing = true;
                return true;
            }
        }
        p++;
    }
    return false;
}

int gs_xml_raw(const char *xml, size_t len, const char *tag, const char **content, size_t *content_len) {
    if (!xml || !tag || !content || !content_len || !tag_name_ok(tag)) return -EINVAL;
    const char *end = xml + len;
    const char *elem, *begin;
    bool self_closing;
    if (!find_open(xml, end, tag, &elem, &begin, &self_closing)) return -ENOENT;
    if (self_closing) {
        *content = begin;
        *content_len = 0u;
        return 0;
    }
    char close_tag[40];
    int n = snprintf(close_tag, sizeof(close_tag), "</%s>", tag);
    if (n <= 0 || (size_t)n >= sizeof(close_tag)) return -EINVAL;
    const char *close = find_bytes(begin, end, close_tag, (size_t)n);
    if (!close) return -EBADMSG;
    *content = begin;
    *content_len = (size_t)(close - begin);
    return 0;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

/* Decodes one entity body (between '&' and ';') to a printable ASCII byte. */
static int decode_entity(const char *e, size_t n) {
    if (n == 3u && memcmp(e, "amp", 3) == 0) return '&';
    if (n == 2u && memcmp(e, "lt", 2) == 0) return '<';
    if (n == 2u && memcmp(e, "gt", 2) == 0) return '>';
    if (n == 4u && memcmp(e, "quot", 4) == 0) return '"';
    if (n == 4u && memcmp(e, "apos", 4) == 0) return '\'';
    if (n >= 2u && e[0] == '#') {
        unsigned long v = 0u;
        size_t i = 1u;
        unsigned base = 10u;
        if (e[1] == 'x') {
            base = 16u;
            i = 2u;
            if (n == 2u) return -1;
        }
        for (; i < n; i++) {
            int d = (base == 16u) ? hex_digit(e[i]) : ((e[i] >= '0' && e[i] <= '9') ? e[i] - '0' : -1);
            if (d < 0) return -1;
            v = v * base + (unsigned long)d;
            if (v > 0x7Fu) return -1;
        }
        if (v < 0x20u || v > 0x7Eu) return -1;
        return (int)v;
    }
    return -1;
}

int gs_xml_text(const char *xml, size_t len, const char *tag, char *out, size_t cap) {
    if (!out || cap == 0u) return -EINVAL;
    out[0] = '\0';
    const char *raw;
    size_t raw_len;
    int rc = gs_xml_raw(xml, len, tag, &raw, &raw_len);
    if (rc != 0) return rc;

    size_t o = 0u;
    for (size_t i = 0u; i < raw_len; i++) {
        unsigned char c = (unsigned char)raw[i];
        int v;
        if (c == '&') {
            size_t j = i + 1u;
            while (j < raw_len && raw[j] != ';' && j - i <= 10u) j++;
            if (j >= raw_len || raw[j] != ';') return -EBADMSG;
            v = decode_entity(raw + i + 1u, j - i - 1u);
            if (v < 0) return -EBADMSG;
            i = j;
        } else if (c < 0x20u || c == 0x7Fu || c == '<') {
            return -EBADMSG;
        } else {
            v = (int)c;
        }
        if (o + 1u >= cap) return -EOVERFLOW;
        out[o++] = (char)v;
    }
    out[o] = '\0';
    if (!lume_ml_is_valid_utf8(out, o)) {
        out[0] = '\0';
        return -EBADMSG;
    }
    return 0;
}

int gs_xml_next_block(const char *xml, size_t len, const char *tag, size_t *cursor,
                      const char **inner, size_t *inner_len) {
    if (!xml || !tag || !cursor || !inner || !inner_len || *cursor > len || !tag_name_ok(tag)) return -EINVAL;
    const char *end = xml + len;
    const char *elem, *begin;
    bool self_closing;
    if (!find_open(xml + *cursor, end, tag, &elem, &begin, &self_closing)) return -ENOENT;
    if (self_closing) {
        *inner = begin;
        *inner_len = 0u;
        *cursor = (size_t)(begin - xml);
        return 0;
    }
    char close_tag[40];
    int n = snprintf(close_tag, sizeof(close_tag), "</%s>", tag);
    if (n <= 0 || (size_t)n >= sizeof(close_tag)) return -EINVAL;
    const char *close = find_bytes(begin, end, close_tag, (size_t)n);
    if (!close) return -EBADMSG;
    *inner = begin;
    *inner_len = (size_t)(close - begin);
    *cursor = (size_t)(close - xml) + (size_t)n;
    return 0;
}

int gs_xml_root_status(const char *xml, size_t len, int *status_code) {
    if (!xml || !status_code) return -EINVAL;
    const char *end = xml + len;
    const char *root = find_bytes(xml, end, "<root", 5u);
    if (!root || root + 5 >= end || (root[5] != ' ' && root[5] != '>')) return -EBADMSG;
    const char *tag_end = memchr(root, '>', (size_t)(end - root));
    if (!tag_end) return -EBADMSG;
    const char *attr = find_bytes(root, tag_end, " status_code=\"", 14u);
    if (!attr) return -EBADMSG;
    const char *v = attr + 14;
    int status = 0;
    size_t digits = 0u;
    while (v < tag_end && *v >= '0' && *v <= '9' && digits < 4u) {
        status = status * 10 + (*v - '0');
        v++;
        digits++;
    }
    if (digits == 0u || v >= tag_end || *v != '"') return -EBADMSG;
    /* A body cut short by a dropped connection must not look like an answer: the root element is
     * either self-closing (`<root status_code="401" status_message="..."/>`, how Sunshine reports
     * errors) or the document ends with </root>. */
    if (tag_end[-1] != '/') {
        const char *tail = end;
        while (tail > xml && (tail[-1] == '\n' || tail[-1] == '\r' || tail[-1] == ' ' || tail[-1] == '\t')) tail--;
        if ((size_t)(tail - xml) < 7u || memcmp(tail - 7, "</root>", 7) != 0) return -EBADMSG;
    }
    *status_code = status;
    return 0;
}

int gs_parse_u32(const char *s, uint32_t *out) {
    if (!s || !out || s[0] == '\0') return -EINVAL;
    uint64_t v = 0u;
    size_t n = 0u;
    for (; s[n] != '\0'; n++) {
        if (s[n] < '0' || s[n] > '9' || n >= 10u) return -EINVAL;
        v = v * 10u + (uint64_t)(s[n] - '0');
    }
    if (v > UINT32_MAX) return -EINVAL;
    *out = (uint32_t)v;
    return 0;
}

int gs_url_encode(const char *in, char *out, size_t cap) {
    static const char k_hex[] = "0123456789ABCDEF";
    if (!in || !out || cap == 0u) return -EINVAL;
    size_t o = 0u;
    for (const unsigned char *p = (const unsigned char *)in; *p != '\0'; p++) {
        bool plain = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') ||
                     *p == '-' || *p == '.' || *p == '_' || *p == '~';
        if (o + (plain ? 1u : 3u) >= cap) return -ENOBUFS;
        if (plain) {
            out[o++] = (char)*p;
        } else {
            out[o++] = '%';
            out[o++] = k_hex[*p >> 4];
            out[o++] = k_hex[*p & 0x0Fu];
        }
    }
    out[o] = '\0';
    return (int)o;
}
