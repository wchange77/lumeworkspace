/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_scrcpy_adb.h"
#include "lume_scrcpy_protocol.h"
#include "scrcpy_internal.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void set_err(char *err_out, size_t err_cap, const char *msg) {
    if (!err_out || err_cap == 0u) {
        return;
    }
    if (!msg) {
        err_out[0] = '\0';
        return;
    }
    (void)lume_scrcpy_utf8_sanitize(msg, strlen(msg), err_out, err_cap);
}

static bool is_ascii_alnum(unsigned char c) {
    return (c >= '0' && c <= '9') ||
           (c >= 'A' && c <= 'Z') ||
           (c >= 'a' && c <= 'z');
}

static bool is_ascii_digit(unsigned char c) {
    return c >= '0' && c <= '9';
}

static bool is_ipv6_char(unsigned char c) {
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F') ||
           c == ':' || c == '.';
}

static bool parse_strict_port(const char *s, size_t len, uint16_t *out_port) {
    if (!s || len == 0u || len > 5u) {
        return false;
    }
    /* Disallow leading zero (e.g. "0" or "05555"). */
    if (s[0] < '1' || s[0] > '9') {
        return false;
    }
    unsigned long v = 0ul;
    for (size_t i = 0u; i < len; i++) {
        if (!is_ascii_digit((unsigned char)s[i])) {
            return false;
        }
        v = v * 10ul + (unsigned long)(s[i] - '0');
        if (v > 65535ul) {
            return false;
        }
    }
    if (out_port) {
        *out_port = (uint16_t)v;
    }
    return true;
}

static bool validate_ipv6_literal(const char *s, size_t len) {
    if (!s || len < 2u || len >= INET6_ADDRSTRLEN) {
        return false;
    }
    char buf[INET6_ADDRSTRLEN];
    for (size_t i = 0u; i < len; i++) {
        if (!is_ipv6_char((unsigned char)s[i])) {
            return false;
        }
        buf[i] = s[i];
    }
    buf[len] = '\0';
    struct in6_addr addr6;
    return inet_pton(AF_INET6, buf, &addr6) == 1;
}

static bool validate_non_ipv6_host_slice(const char *s, size_t len) {
    if (!s || len == 0u || len >= LUME_SCRCPY_SERIAL_MAX) {
        return false;
    }
    if (!is_ascii_alnum((unsigned char)s[0]) || !is_ascii_alnum((unsigned char)s[len - 1u])) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        bool ok = is_ascii_alnum(c) || c == '.' || c == '-';
        if (!ok) {
            return false;
        }
        if (c == '.' && i + 1u < len && s[i + 1u] == '.') {
            return false;
        }
    }
    return true;
}

static int parse_hex4(const char s[4], uint32_t *out) {
    uint32_t v = 0u;
    for (size_t i = 0u; i < 4u; i++) {
        unsigned char c = (unsigned char)s[i];
        uint32_t nib;
        if (c >= '0' && c <= '9') {
            nib = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            nib = (uint32_t)(c - 'a' + 10u);
        } else if (c >= 'A' && c <= 'F') {
            nib = (uint32_t)(c - 'A' + 10u);
        } else {
            return -EBADMSG;
        }
        v = (v << 4) | nib;
    }
    *out = v;
    return 0;
}

bool lume_scrcpy_validate_host(const char *host) {
    if (!host || host[0] == '\0') {
        return false;
    }
    size_t len = strlen(host);
    if (len >= LUME_SCRCPY_SERIAL_MAX) {
        return false;
    }
    if (strchr(host, ':') != NULL) {
        return validate_ipv6_literal(host, len);
    }
    return validate_non_ipv6_host_slice(host, len);
}

bool lume_scrcpy_validate_serial(const char *serial) {
    if (!serial || serial[0] == '\0') {
        return false;
    }
    size_t len = strlen(serial);
    if (len >= LUME_SCRCPY_SERIAL_MAX) {
        return false;
    }

    /* Case (c): [<valid_ipv6>]:<port> */
    if (serial[0] == '[') {
        const char *rb = strchr(serial + 1, ']');
        if (!rb || rb == serial + 1 || rb[1] != ':') {
            return false;
        }
        size_t ipv6_len = (size_t)(rb - (serial + 1));
        if (!validate_ipv6_literal(serial + 1, ipv6_len)) {
            return false;
        }
        const char *port_str = rb + 2;
        size_t port_len = len - (size_t)(port_str - serial);
        return parse_strict_port(port_str, port_len, NULL);
    }

    /* Case (b): <valid_host>:<port> with exactly one colon and strict decimal port 1..65535 */
    const char *colon = strchr(serial, ':');
    if (colon != NULL) {
        if (strchr(colon + 1, ':') != NULL) {
            return false;
        }
        size_t host_len = (size_t)(colon - serial);
        size_t port_len = len - host_len - 1u;
        return validate_non_ipv6_host_slice(serial, host_len) &&
               parse_strict_port(colon + 1, port_len, NULL);
    }

    /* Case (a): USB serial or mDNS service name (zero colons, strict [A-Za-z0-9._-]) */
    if (serial[0] == '-' || serial[0] == '.') {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)serial[i];
        bool ok = is_ascii_alnum(c) || c == '.' || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
        if (c == '.' && i + 1u < len && serial[i + 1u] == '.') {
            return false;
        }
    }
    return true;
}

bool lume_scrcpy_validate_port(uint16_t port) {
    return port >= 1u;
}

bool lume_scrcpy_validate_package_name(const char *pkg) {
    if (!pkg || pkg[0] == '\0') {
        return false;
    }
    size_t len = strlen(pkg);
    if (len >= LUME_SCRCPY_PACKAGE_MAX) {
        return false;
    }
    /* Strict regex: ^[A-Za-z0-9_]+(\.[A-Za-z0-9_]+)+$ */
    size_t dot_count = 0u;
    size_t seg_len = 0u;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)pkg[i];
        if (c == '.') {
            if (seg_len == 0u) {
                return false;
            }
            dot_count++;
            seg_len = 0u;
        } else if (is_ascii_alnum(c) || c == '_') {
            seg_len++;
        } else {
            return false;
        }
    }
    return dot_count >= 1u && seg_len >= 1u;
}

bool lume_scrcpy_validate_new_display(const char *spec) {
    if (!spec) {
        return false;
    }
    size_t len = strlen(spec);
    if (len >= LUME_SCRCPY_DISPLAY_SPEC_MAX) {
        return false;
    }
    /* Strict regex: ^([0-9]{2,4}x[0-9]{2,4})?(/[0-9]{2,3})?$ */
    const char *p = spec;
    if (*p == '\0') {
        return true;
    }

    if (*p != '/') {
        size_t w_digits = 0u;
        unsigned long w_val = 0ul;
        while (is_ascii_digit((unsigned char)*p)) {
            w_val = w_val * 10ul + (unsigned long)(*p - '0');
            w_digits++;
            p++;
            if (w_digits > 4u) {
                return false;
            }
        }
        if (w_digits < 2u || w_val == 0ul || *p != 'x') {
            return false;
        }
        p++;

        size_t h_digits = 0u;
        unsigned long h_val = 0ul;
        while (is_ascii_digit((unsigned char)*p)) {
            h_val = h_val * 10ul + (unsigned long)(*p - '0');
            h_digits++;
            p++;
            if (h_digits > 4u) {
                return false;
            }
        }
        if (h_digits < 2u || h_val == 0ul) {
            return false;
        }
    }

    if (*p == '/') {
        p++;
        size_t dpi_digits = 0u;
        unsigned long dpi_val = 0ul;
        while (is_ascii_digit((unsigned char)*p)) {
            dpi_val = dpi_val * 10ul + (unsigned long)(*p - '0');
            dpi_digits++;
            p++;
            if (dpi_digits > 3u) {
                return false;
            }
        }
        if (dpi_digits < 2u || dpi_val == 0ul) {
            return false;
        }
    }

    return *p == '\0';
}

bool lume_scrcpy_validate_scid(uint32_t scid) {
    return scid <= 0x7FFFFFFFu;
}

bool lume_scrcpy_validate_server_version(const char *version) {
    if (!version || version[0] == '\0') {
        return false;
    }
    size_t len = strlen(version);
    if (len >= 32u || !is_ascii_digit((unsigned char)version[0])) {
        return false;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)version[i];
        bool ok = is_ascii_alnum(c) || c == '.' || c == '-';
        if (!ok) {
            return false;
        }
        if (c == '.' && i + 1u < len && version[i + 1u] == '.') {
            return false;
        }
    }
    if (version[len - 1u] == '.' || version[len - 1u] == '-') {
        return false;
    }
    return true;
}

LumeScrcpyTransport lume_scrcpy_classify_serial_transport(const char *serial) {
    if (!lume_scrcpy_validate_serial(serial)) {
        return LUME_SCRCPY_TRANSPORT_UNKNOWN;
    }
    if (serial[0] == '[' || strchr(serial, ':') != NULL ||
        strstr(serial, "_adb-tls-connect._tcp") != NULL) {
        return LUME_SCRCPY_TRANSPORT_WIRELESS;
    }
    return LUME_SCRCPY_TRANSPORT_USB;
}

int lume_scrcpy_adb_encode_cmd(const char *cmd, char *out, size_t out_cap, size_t *out_len) {
    if (!cmd || !out || !out_len) {
        return -EINVAL;
    }
    size_t len = strlen(cmd);
    if (len == 0u || len > 0xFFFFu) {
        return -EINVAL;
    }
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)cmd[i];
        if (c == '\r' || c == '\n') {
            return -EINVAL;
        }
    }
    if (len + 5u > out_cap) {
        return -ENOBUFS;
    }
    char hex[16];
    int hdr = snprintf(hex, sizeof(hex), "%04x", (unsigned int)len);
    if (hdr != 4) {
        return -EINVAL;
    }
    memcpy(out, hex, 4u);
    memcpy(out + 4, cmd, len);
    out[4u + len] = '\0';
    *out_len = 4u + len;
    return 0;
}

static LumeScrcpyDeviceState parse_device_state(const char *tok, size_t tok_len) {
    if (tok_len == 6u && memcmp(tok, "device", 6u) == 0) {
        return LUME_SCRCPY_STATE_DEVICE;
    }
    if (tok_len == 7u && memcmp(tok, "offline", 7u) == 0) {
        return LUME_SCRCPY_STATE_OFFLINE;
    }
    if (tok_len == 12u && memcmp(tok, "unauthorized", 12u) == 0) {
        return LUME_SCRCPY_STATE_UNAUTHORIZED;
    }
    if (tok_len == 8u && memcmp(tok, "recovery", 8u) == 0) {
        return LUME_SCRCPY_STATE_RECOVERY;
    }
    return LUME_SCRCPY_STATE_UNKNOWN;
}

static void copy_sanitized_slice(const char *src, size_t len, char *dst, size_t cap) {
    (void)lume_scrcpy_utf8_sanitize(src, len, dst, cap);
}

int lume_scrcpy_adb_parse_devices_l(const char *text,
                                    LumeScrcpyDevice *out,
                                    size_t max_out,
                                    size_t *out_count) {
    if (!text || !out_count || (max_out > 0u && !out)) {
        return -EINVAL;
    }
    *out_count = 0u;
    size_t count = 0u;

    const char *p = text;
    while (*p != '\0') {
        const char *line_start = p;
        while (*p != '\0' && *p != '\n' && *p != '\r') {
            p++;
        }
        size_t line_len = (size_t)(p - line_start);
        while (*p == '\r' || *p == '\n') {
            p++;
        }

        while (line_len > 0u && (*line_start == ' ' || *line_start == '\t')) {
            line_start++;
            line_len--;
        }
        while (line_len > 0u && (line_start[line_len - 1u] == ' ' || line_start[line_len - 1u] == '\t')) {
            line_len--;
        }
        if (line_len == 0u) {
            continue;
        }
        if (line_len >= 15u && memcmp(line_start, "List of devices", 15u) == 0) {
            continue;
        }

        const char *cur = line_start;
        const char *end = line_start + line_len;

        const char *ser_start = cur;
        while (cur < end && *cur != ' ' && *cur != '\t') {
            cur++;
        }
        size_t ser_len = (size_t)(cur - ser_start);
        if (ser_len == 0u || ser_len >= LUME_SCRCPY_SERIAL_MAX) {
            continue;
        }
        while (cur < end && (*cur == ' ' || *cur == '\t')) {
            cur++;
        }

        const char *st_start = cur;
        while (cur < end && *cur != ' ' && *cur != '\t') {
            cur++;
        }
        size_t st_len = (size_t)(cur - st_start);
        if (st_len == 0u) {
            continue;
        }

        char serial_buf[LUME_SCRCPY_SERIAL_MAX];
        memcpy(serial_buf, ser_start, ser_len);
        serial_buf[ser_len] = '\0';
        if (!lume_scrcpy_validate_serial(serial_buf)) {
            continue;
        }

        if (count >= max_out) {
            continue;
        }

        LumeScrcpyDevice *dev = &out[count];
        memset(dev, 0, sizeof(*dev));
        memcpy(dev->serial, serial_buf, ser_len + 1u);
        dev->state = parse_device_state(st_start, st_len);
        dev->transport = lume_scrcpy_classify_serial_transport(dev->serial);

        while (cur < end) {
            while (cur < end && (*cur == ' ' || *cur == '\t')) {
                cur++;
            }
            const char *tok = cur;
            while (cur < end && *cur != ' ' && *cur != '\t') {
                cur++;
            }
            size_t tok_len = (size_t)(cur - tok);
            if (tok_len > 8u && memcmp(tok, "product:", 8u) == 0) {
                copy_sanitized_slice(tok + 8, tok_len - 8u, dev->product, sizeof(dev->product));
            } else if (tok_len > 6u && memcmp(tok, "model:", 6u) == 0) {
                copy_sanitized_slice(tok + 6, tok_len - 6u, dev->model, sizeof(dev->model));
            } else if (tok_len > 7u && memcmp(tok, "device:", 7u) == 0) {
                copy_sanitized_slice(tok + 7, tok_len - 7u, dev->device, sizeof(dev->device));
            } else if (tok_len > 13u && memcmp(tok, "transport_id:", 13u) == 0) {
                copy_sanitized_slice(tok + 13, tok_len - 13u, dev->transport_id, sizeof(dev->transport_id));
            }
        }
        count++;
    }

    *out_count = count;
    return 0;
}

int lume_scrcpy_parse_app_list(const char *text,
                               LumeScrcpyAppEntry *out,
                               size_t max_out,
                               size_t *out_count) {
    if (!text || !out_count || (max_out > 0u && !out)) {
        return -EINVAL;
    }
    *out_count = 0u;
    size_t count = 0u;

    const char *p = text;
    while (*p != '\0') {
        const char *line = p;
        while (*p != '\0' && *p != '\n' && *p != '\r') {
            p++;
        }
        size_t len = (size_t)(p - line);
        while (*p == '\r' || *p == '\n') {
            p++;
        }

        while (len > 0u && (*line == ' ' || *line == '\t')) {
            line++;
            len--;
        }
        while (len > 0u && (line[len - 1u] == ' ' || line[len - 1u] == '\t')) {
            len--;
        }
        if (len == 0u) {
            continue;
        }

        char pkg_buf[LUME_SCRCPY_PACKAGE_MAX];
        char label_buf[LUME_SCRCPY_APP_LABEL_MAX];
        bool is_system = false;
        bool matched = false;

        if (len > 8u && memcmp(line, "package:", 8u) == 0) {
            size_t plen = len - 8u;
            if (plen < sizeof(pkg_buf)) {
                memcpy(pkg_buf, line + 8, plen);
                pkg_buf[plen] = '\0';
                if (lume_scrcpy_validate_package_name(pkg_buf)) {
                    copy_sanitized_slice(pkg_buf, plen, label_buf, sizeof(label_buf));
                    is_system = false;
                    matched = true;
                }
            }
        } else if (len >= 3u && (line[0] == '*' || line[0] == '-') && (line[1] == ' ' || line[1] == '\t')) {
            is_system = (line[0] == '*');
            const char *body = line + 2;
            size_t body_len = len - 2u;
            while (body_len > 0u && (*body == ' ' || *body == '\t')) {
                body++;
                body_len--;
            }

            if (body_len >= 4u && body[body_len - 1u] == ')') {
                const char *open_p = NULL;
                for (size_t i = body_len; i > 0u; i--) {
                    if (body[i - 1u] == '(') {
                        open_p = body + (i - 1u);
                        break;
                    }
                }
                if (open_p && open_p > body) {
                    size_t plen = (size_t)((body + body_len - 1u) - (open_p + 1u));
                    if (plen > 0u && plen < sizeof(pkg_buf)) {
                        memcpy(pkg_buf, open_p + 1u, plen);
                        pkg_buf[plen] = '\0';
                        if (lume_scrcpy_validate_package_name(pkg_buf)) {
                            size_t llen = (size_t)(open_p - body);
                            while (llen > 0u && (body[llen - 1u] == ' ' || body[llen - 1u] == '\t')) {
                                llen--;
                            }
                            copy_sanitized_slice(body, llen, label_buf, sizeof(label_buf));
                            matched = true;
                        }
                    }
                }
            }

            if (!matched && body_len > 0u) {
                size_t pkg_end = body_len;
                size_t pkg_start = pkg_end;
                while (pkg_start > 0u && body[pkg_start - 1u] != ' ' && body[pkg_start - 1u] != '\t') {
                    pkg_start--;
                }
                size_t plen = pkg_end - pkg_start;
                if (plen > 0u && plen < sizeof(pkg_buf)) {
                    memcpy(pkg_buf, body + pkg_start, plen);
                    pkg_buf[plen] = '\0';
                    if (lume_scrcpy_validate_package_name(pkg_buf)) {
                        size_t llen = pkg_start;
                        while (llen > 0u && (body[llen - 1u] == ' ' || body[llen - 1u] == '\t')) {
                            llen--;
                        }
                        copy_sanitized_slice(body, llen, label_buf, sizeof(label_buf));
                        matched = true;
                    }
                }
            }
        }

        if (!matched) {
            continue;
        }
        if (label_buf[0] == '\0') {
            copy_sanitized_slice(pkg_buf, strlen(pkg_buf), label_buf, sizeof(label_buf));
        }
        if (count < max_out) {
            memset(&out[count], 0, sizeof(out[count]));
            memcpy(out[count].package_name, pkg_buf, strlen(pkg_buf) + 1u);
            memcpy(out[count].display_label, label_buf, strlen(label_buf) + 1u);
            out[count].is_system = is_system;
            count++;
        }
    }

    *out_count = count;
    return 0;
}

int lume_scrcpy_build_server_cmd(const LumeScrcpyLaunchConfig *cfg,
                                 char *out,
                                 size_t out_cap,
                                 size_t *out_len) {
    if (!cfg || !out || out_cap == 0u) {
        return -EINVAL;
    }
    const char *ver = cfg->server_version ? cfg->server_version : LUME_SCRCPY_SERVER_DEFAULT_VERSION;
    if (!lume_scrcpy_validate_serial(cfg->serial) ||
        !lume_scrcpy_validate_server_version(ver) ||
        !lume_scrcpy_validate_scid(cfg->scid) ||
        !lume_scrcpy_validate_new_display(cfg->new_display) ||
        !lume_scrcpy_validate_package_name(cfg->start_app)) {
        return -EINVAL;
    }

    const char *codec_str = NULL;
    if (cfg->video_codec == LUME_SCRCPY_VCODEC_H264) {
        codec_str = "h264";
    } else if (cfg->video_codec == LUME_SCRCPY_VCODEC_H265) {
        codec_str = "h265";
    } else {
        return -EINVAL;
    }

    /* Upstream scrcpy-server v3.x launches apps via the control socket (TYPE_START_APP=16)
     * rather than a server CLI key, and omits display_ime_policy so Android 12 untrusted
     * virtual displays do not throw SecurityException in WindowManagerService.
     * cleanup=false prevents scrcpy-server from unlinking /data/local/tmp/scrcpy-server
     * across subsequent launches; clipboard_autosync=false avoids unwanted clipboard reads. */
    int n = snprintf(
        out,
        out_cap,
        "CLASSPATH=" LUME_SCRCPY_SERVER_DEVICE_PATH
        " app_process / com.genymobile.scrcpy.Server %s"
        " scid=%08x"
        " log_level=info"
        " video=true"
        " audio=%s"
        " control=true"
        " video_codec=%s"
        " audio_codec=opus"
        " new_display=%s"
        " vd_destroy_content=true"
        " tunnel_forward=true"
        " send_device_meta=true"
        " send_codec_meta=true"
        " send_frame_meta=true"
        " raw_stream=false"
        " clipboard_autosync=false"
        " cleanup=false",
        ver,
        cfg->scid,
        cfg->audio ? "true" : "false",
        codec_str,
        cfg->new_display);

    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

int lume_scrcpy_build_list_apps_cmd(const char *server_version,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len) {
    if (!out || out_cap == 0u) {
        return -EINVAL;
    }
    const char *ver = server_version ? server_version : LUME_SCRCPY_SERVER_DEFAULT_VERSION;
    if (!lume_scrcpy_validate_server_version(ver)) {
        return -EINVAL;
    }
    int n = snprintf(
        out,
        out_cap,
        "CLASSPATH=" LUME_SCRCPY_SERVER_DEVICE_PATH
        " app_process / com.genymobile.scrcpy.Server %s list_apps=true cleanup=false",
        ver);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}

static void resolve_endpoint(const LumeScrcpyAdbEndpoint *ep,
                             const char **host_out,
                             uint16_t *port_out,
                             uint32_t *timeout_out) {
    *host_out = (ep && ep->host && ep->host[0] != '\0') ? ep->host : LUME_SCRCPY_ADB_DEFAULT_HOST;
    *port_out = (ep && ep->port != 0u) ? ep->port : LUME_SCRCPY_ADB_DEFAULT_PORT;
    *timeout_out = (ep && ep->timeout_ms != 0u) ? ep->timeout_ms : LUME_SCRCPY_ADB_DEFAULT_TIMEOUT_MS;
}

static int adb_read_status(int fd, char *err_out, size_t err_cap) {
    uint8_t status[4];
    int rc = lume_scrcpy_read_exact(fd, status, 4u);
    if (rc != 0) {
        set_err(err_out, err_cap, "ADB server closed connection before status");
        return rc;
    }
    if (memcmp(status, "OKAY", 4u) == 0) {
        return 0;
    }
    if (memcmp(status, "FAIL", 4u) == 0) {
        char len_hex[4];
        if (lume_scrcpy_read_exact(fd, (uint8_t *)len_hex, 4u) != 0) {
            set_err(err_out, err_cap, "ADB FAIL with truncated length");
            return -EPROTO;
        }
        uint32_t msg_len = 0u;
        if (parse_hex4(len_hex, &msg_len) != 0) {
            set_err(err_out, err_cap, "ADB FAIL with invalid hex length");
            return -EBADMSG;
        }
        size_t to_read = msg_len;
        if (to_read > 1024u) {
            to_read = 1024u;
        }
        char msg_buf[1025];
        if (to_read > 0u) {
            if (lume_scrcpy_read_exact(fd, (uint8_t *)msg_buf, to_read) != 0) {
                set_err(err_out, err_cap, "ADB FAIL with truncated message");
                return -EPROTO;
            }
        }
        msg_buf[to_read] = '\0';
        set_err(err_out, err_cap, msg_buf);
        return -EPROTO;
    }
    set_err(err_out, err_cap, "ADB server returned unexpected status frame");
    return -EBADMSG;
}

static int adb_send_cmd_and_check(int fd, const char *cmd, char *err_out, size_t err_cap) {
    char frame[LUME_SCRCPY_CMD_MAX + 32u];
    size_t frame_len = 0u;
    int rc = lume_scrcpy_adb_encode_cmd(cmd, frame, sizeof(frame), &frame_len);
    if (rc != 0) {
        set_err(err_out, err_cap, "Invalid ADB command");
        return rc;
    }
    rc = lume_scrcpy_write_exact(fd, (const uint8_t *)frame, frame_len);
    if (rc != 0) {
        set_err(err_out, err_cap, "Failed sending ADB command");
        return rc;
    }
    return adb_read_status(fd, err_out, err_cap);
}

static int adb_read_length_prefixed(int fd,
                                    char *resp_out,
                                    size_t resp_cap,
                                    size_t *resp_len_out,
                                    char *err_out,
                                    size_t err_cap) {
    if (!resp_out || resp_cap == 0u) {
        return -EINVAL;
    }
    char len_hex[4];
    int rc = lume_scrcpy_read_exact(fd, (uint8_t *)len_hex, 4u);
    if (rc != 0) {
        set_err(err_out, err_cap, "Truncated ADB response length");
        return rc;
    }
    uint32_t body_len = 0u;
    if (parse_hex4(len_hex, &body_len) != 0) {
        set_err(err_out, err_cap, "Invalid hex length in ADB response");
        return -EBADMSG;
    }
    if ((size_t)body_len >= resp_cap || body_len > LUME_SCRCPY_ADB_MAX_RESPONSE) {
        set_err(err_out, err_cap, "ADB response exceeds buffer limit");
        return -EMSGSIZE;
    }
    if (body_len > 0u) {
        rc = lume_scrcpy_read_exact(fd, (uint8_t *)resp_out, (size_t)body_len);
        if (rc != 0) {
            set_err(err_out, err_cap, "Truncated ADB response body");
            return rc;
        }
    }
    resp_out[body_len] = '\0';
    if (resp_len_out) {
        *resp_len_out = (size_t)body_len;
    }
    return 0;
}

int lume_scrcpy_adb_list_devices(const LumeScrcpyAdbEndpoint *ep,
                                 LumeScrcpyDevice *out,
                                 size_t max_out,
                                 size_t *out_count,
                                 char *err_out,
                                 size_t err_cap) {
    if (!out_count || (max_out > 0u && !out)) {
        return -EINVAL;
    }
    *out_count = 0u;
    const char *host = NULL;
    uint16_t port = 0u;
    uint32_t timeout_ms = 0u;
    resolve_endpoint(ep, &host, &port, &timeout_ms);
    if (!lume_scrcpy_validate_host(host) || !lume_scrcpy_validate_port(port)) {
        set_err(err_out, err_cap, "Invalid ADB endpoint");
        return -EINVAL;
    }

    int fd = -1;
    int rc = lume_scrcpy_tcp_connect(host, port, timeout_ms, &fd);
    if (rc != 0) {
        set_err(err_out, err_cap, "Cannot connect to ADB server");
        return rc;
    }

    rc = adb_send_cmd_and_check(fd, "host:devices-l", err_out, err_cap);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    char *buf = (char *)malloc(65536u);
    if (!buf) {
        close(fd);
        return -ENOMEM;
    }
    size_t got = 0u;
    rc = adb_read_length_prefixed(fd, buf, 65536u, &got, err_out, err_cap);
    close(fd);
    if (rc == 0) {
        rc = lume_scrcpy_adb_parse_devices_l(buf, out, max_out, out_count);
    }
    free(buf);
    return rc;
}

static int adb_host_connect_or_disconnect(const LumeScrcpyAdbEndpoint *ep,
                                          bool is_connect,
                                          const char *target_host,
                                          uint16_t target_port,
                                          char *msg_out,
                                          size_t msg_cap) {
    if (!lume_scrcpy_validate_host(target_host) || !lume_scrcpy_validate_port(target_port)) {
        set_err(msg_out, msg_cap, "Invalid target host or port");
        return -EINVAL;
    }

    const char *adb_host = NULL;
    uint16_t adb_port = 0u;
    uint32_t timeout_ms = 0u;
    resolve_endpoint(ep, &adb_host, &adb_port, &timeout_ms);
    if (!lume_scrcpy_validate_host(adb_host) || !lume_scrcpy_validate_port(adb_port)) {
        set_err(msg_out, msg_cap, "Invalid ADB endpoint");
        return -EINVAL;
    }

    char cmd[256];
    const char *verb = is_connect ? "connect" : "disconnect";
    int n;
    if (strchr(target_host, ':') != NULL) {
        n = snprintf(cmd, sizeof(cmd), "host:%s:[%s]:%u", verb, target_host, (unsigned int)target_port);
    } else {
        n = snprintf(cmd, sizeof(cmd), "host:%s:%s:%u", verb, target_host, (unsigned int)target_port);
    }
    if (n <= 0 || (size_t)n >= sizeof(cmd)) {
        return -ENOBUFS;
    }

    int fd = -1;
    int rc = lume_scrcpy_tcp_connect(adb_host, adb_port, timeout_ms, &fd);
    if (rc != 0) {
        set_err(msg_out, msg_cap, "Cannot connect to ADB server");
        return rc;
    }

    rc = adb_send_cmd_and_check(fd, cmd, msg_out, msg_cap);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    char resp[512];
    size_t resp_len = 0u;
    rc = adb_read_length_prefixed(fd, resp, sizeof(resp), &resp_len, msg_out, msg_cap);
    close(fd);
    if (rc != 0) {
        return rc;
    }
    set_err(msg_out, msg_cap, resp);

    if (strncmp(resp, "cannot ", 7u) == 0 ||
        strncmp(resp, "unable ", 7u) == 0 ||
        strncmp(resp, "failed ", 7u) == 0 ||
        strncmp(resp, "error:", 6u) == 0) {
        return -ECONNREFUSED;
    }
    return 0;
}

int lume_scrcpy_adb_connect(const LumeScrcpyAdbEndpoint *ep,
                            const char *host,
                            uint16_t port,
                            char *msg_out,
                            size_t msg_cap) {
    return adb_host_connect_or_disconnect(ep, true, host, port, msg_out, msg_cap);
}

int lume_scrcpy_adb_disconnect(const LumeScrcpyAdbEndpoint *ep,
                               const char *host,
                               uint16_t port,
                               char *msg_out,
                               size_t msg_cap) {
    return adb_host_connect_or_disconnect(ep, false, host, port, msg_out, msg_cap);
}

static int adb_forward_cmd(const LumeScrcpyAdbEndpoint *ep,
                           const char *cmd,
                           char *err_out,
                           size_t err_cap) {
    const char *adb_host = NULL;
    uint16_t adb_port = 0u;
    uint32_t timeout_ms = 0u;
    resolve_endpoint(ep, &adb_host, &adb_port, &timeout_ms);
    if (!lume_scrcpy_validate_host(adb_host) || !lume_scrcpy_validate_port(adb_port)) {
        set_err(err_out, err_cap, "Invalid ADB endpoint");
        return -EINVAL;
    }

    int fd = -1;
    int rc = lume_scrcpy_tcp_connect(adb_host, adb_port, timeout_ms, &fd);
    if (rc != 0) {
        set_err(err_out, err_cap, "Cannot connect to ADB server");
        return rc;
    }

    rc = adb_send_cmd_and_check(fd, cmd, err_out, err_cap);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    /* AOSP adb server sends a second OKAY/FAIL status for host-serial forward commands,
     * whereas single-OKAY servers close immediately after the first OKAY. Wait up to the
     * bounded caller timeout (>= 250 ms) with monotonic deadline & EINTR retry; clean EOF
     * wakes immediately with zero latency while delayed FAIL frames are reliably caught. */
    uint32_t wait_ms = (timeout_ms >= 250u) ? timeout_ms : 250u;
    uint64_t deadline = lume_scrcpy_monotonic_ms() + (uint64_t)wait_ms;

    for (;;) {
        uint64_t now = lume_scrcpy_monotonic_ms();
        int rem_ms = (now < deadline) ? (int)(deadline - now) : 0;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int prc = poll(&pfd, 1, rem_ms);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -errno;
            set_err(err_out, err_cap, "Error waiting for ADB forward status");
            break;
        }
        if (prc == 0) {
            /* No second status arrived before timeout; treat first OKAY as complete. */
            rc = 0;
            break;
        }
        if ((pfd.revents & (POLLERR | POLLNVAL)) != 0) {
            rc = -EIO;
            set_err(err_out, err_cap, "Socket error during ADB forward status check");
            break;
        }
        if ((pfd.revents & (POLLIN | POLLHUP)) != 0) {
            uint8_t peek = 0u;
            ssize_t got;
            do {
                got = recv(fd, &peek, 1u, MSG_PEEK);
            } while (got < 0 && errno == EINTR);
            if (got > 0) {
                rc = adb_read_status(fd, err_out, err_cap);
            } else if (got == 0) {
                /* Clean EOF right after first OKAY (single-OKAY server). */
                rc = 0;
            } else {
                rc = -errno;
                set_err(err_out, err_cap, "Error peeking second ADB forward status");
            }
            break;
        }
    }

    close(fd);
    return rc;
}

int lume_scrcpy_adb_forward_scrcpy(const LumeScrcpyAdbEndpoint *ep,
                                   const char *serial,
                                   uint16_t local_port,
                                   uint32_t scid,
                                   char *err_out,
                                   size_t err_cap) {
    if (!lume_scrcpy_validate_serial(serial) ||
        !lume_scrcpy_validate_port(local_port) ||
        !lume_scrcpy_validate_scid(scid)) {
        set_err(err_out, err_cap, "Invalid forward serial, port, or scid");
        return -EINVAL;
    }
    char cmd[256];
    int n = snprintf(cmd,
                     sizeof(cmd),
                     "host-serial:%s:forward:tcp:%u;localabstract:scrcpy_%08x",
                     serial,
                     (unsigned int)local_port,
                     scid);
    if (n <= 0 || (size_t)n >= sizeof(cmd)) {
        return -ENOBUFS;
    }
    return adb_forward_cmd(ep, cmd, err_out, err_cap);
}

int lume_scrcpy_adb_killforward(const LumeScrcpyAdbEndpoint *ep,
                                const char *serial,
                                uint16_t local_port,
                                char *err_out,
                                size_t err_cap) {
    if (!lume_scrcpy_validate_serial(serial) || !lume_scrcpy_validate_port(local_port)) {
        set_err(err_out, err_cap, "Invalid killforward serial or port");
        return -EINVAL;
    }
    char cmd[256];
    int n = snprintf(cmd,
                     sizeof(cmd),
                     "host-serial:%s:killforward:tcp:%u",
                     serial,
                     (unsigned int)local_port);
    if (n <= 0 || (size_t)n >= sizeof(cmd)) {
        return -ENOBUFS;
    }
    return adb_forward_cmd(ep, cmd, err_out, err_cap);
}

int lume_scrcpy_adb_shell_open(const LumeScrcpyAdbEndpoint *ep,
                               const char *serial,
                               const char *shell_cmd,
                               int *out_fd,
                               char *err_out,
                               size_t err_cap) {
    if (!lume_scrcpy_validate_serial(serial) || !shell_cmd || shell_cmd[0] == '\0' || !out_fd) {
        set_err(err_out, err_cap, "Invalid shell arguments");
        return -EINVAL;
    }
    *out_fd = -1;

    const char *adb_host = NULL;
    uint16_t adb_port = 0u;
    uint32_t timeout_ms = 0u;
    resolve_endpoint(ep, &adb_host, &adb_port, &timeout_ms);
    if (!lume_scrcpy_validate_host(adb_host) || !lume_scrcpy_validate_port(adb_port)) {
        set_err(err_out, err_cap, "Invalid ADB endpoint");
        return -EINVAL;
    }

    int fd = -1;
    int rc = lume_scrcpy_tcp_connect(adb_host, adb_port, timeout_ms, &fd);
    if (rc != 0) {
        set_err(err_out, err_cap, "Cannot connect to ADB server");
        return rc;
    }

    char transport_cmd[256];
    int n = snprintf(transport_cmd, sizeof(transport_cmd), "host:transport:%s", serial);
    if (n <= 0 || (size_t)n >= sizeof(transport_cmd)) {
        close(fd);
        return -ENOBUFS;
    }
    rc = adb_send_cmd_and_check(fd, transport_cmd, err_out, err_cap);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    char full_shell[LUME_SCRCPY_CMD_MAX + 16u];
    n = snprintf(full_shell, sizeof(full_shell), "shell:%s", shell_cmd);
    if (n <= 0 || (size_t)n >= sizeof(full_shell)) {
        close(fd);
        return -ENOBUFS;
    }
    rc = adb_send_cmd_and_check(fd, full_shell, err_out, err_cap);
    if (rc != 0) {
        close(fd);
        return rc;
    }

    *out_fd = fd;
    return 0;
}

int lume_scrcpy_adb_shell(const LumeScrcpyAdbEndpoint *ep,
                          const char *serial,
                          const char *shell_cmd,
                          char *resp_out,
                          size_t resp_cap,
                          size_t *resp_len_out,
                          char *err_out,
                          size_t err_cap) {
    if (!resp_out || resp_cap == 0u) {
        return -EINVAL;
    }
    resp_out[0] = '\0';
    if (resp_len_out) {
        *resp_len_out = 0u;
    }

    int fd = -1;
    int rc = lume_scrcpy_adb_shell_open(ep, serial, shell_cmd, &fd, err_out, err_cap);
    if (rc != 0) {
        return rc;
    }

    size_t total = 0u;
    size_t limit = resp_cap - 1u;
    if (limit > LUME_SCRCPY_ADB_MAX_RESPONSE) {
        limit = LUME_SCRCPY_ADB_MAX_RESPONSE;
    }

    while (total < limit) {
        ssize_t got = recv(fd, resp_out + total, limit - total, 0);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            rc = -errno;
            set_err(err_out, err_cap, "Error reading ADB shell output");
            close(fd);
            resp_out[total] = '\0';
            return rc;
        }
        if (got == 0) {
            break;
        }
        total += (size_t)got;
    }

    close(fd);
    resp_out[total] = '\0';
    if (resp_len_out) {
        *resp_len_out = total;
    }
    return 0;
}

int lume_scrcpy_adb_list_apps(const LumeScrcpyAdbEndpoint *ep,
                              const char *serial,
                              const char *server_version,
                              LumeScrcpyAppEntry *out,
                              size_t max_out,
                              size_t *out_count,
                              char *err_out,
                              size_t err_cap) {
    if (!lume_scrcpy_validate_serial(serial) || !out_count || (max_out > 0u && !out)) {
        set_err(err_out, err_cap, "Invalid list_apps arguments");
        return -EINVAL;
    }
    *out_count = 0u;

    char list_cmd[LUME_SCRCPY_CMD_MAX];
    int rc = lume_scrcpy_build_list_apps_cmd(server_version, list_cmd, sizeof(list_cmd), NULL);
    if (rc != 0) {
        set_err(err_out, err_cap, "Invalid scrcpy server version");
        return rc;
    }

    char *buf = (char *)malloc(LUME_SCRCPY_ADB_MAX_RESPONSE + 1u);
    if (!buf) {
        return -ENOMEM;
    }

    size_t resp_len = 0u;
    rc = lume_scrcpy_adb_shell(ep, serial, list_cmd, buf, LUME_SCRCPY_ADB_MAX_RESPONSE + 1u,
                               &resp_len, err_out, err_cap);
    if (rc == 0) {
        (void)lume_scrcpy_parse_app_list(buf, out, max_out, out_count);
    }

    /* Fallback to "pm list packages -3" if scrcpy-server list_apps returned no entries;
     * propagate fallback failure cleanly rather than masking it with rc == 0. */
    if (*out_count == 0u) {
        int fb_rc = lume_scrcpy_adb_shell(ep, serial, "pm list packages -3", buf,
                                          LUME_SCRCPY_ADB_MAX_RESPONSE + 1u,
                                          &resp_len, err_out, err_cap);
        if (fb_rc == 0) {
            rc = lume_scrcpy_parse_app_list(buf, out, max_out, out_count);
        } else {
            rc = fb_rc;
        }
    }

    free(buf);
    return rc;
}

const char *lume_scrcpy_transport_str(LumeScrcpyTransport transport) {
    switch (transport) {
    case LUME_SCRCPY_TRANSPORT_USB:
        return "usb";
    case LUME_SCRCPY_TRANSPORT_WIRELESS:
        return "wireless";
    default:
        return "unknown";
    }
}

const char *lume_scrcpy_device_state_str(LumeScrcpyDeviceState state) {
    switch (state) {
    case LUME_SCRCPY_STATE_DEVICE:
        return "device";
    case LUME_SCRCPY_STATE_OFFLINE:
        return "offline";
    case LUME_SCRCPY_STATE_UNAUTHORIZED:
        return "unauthorized";
    case LUME_SCRCPY_STATE_RECOVERY:
        return "recovery";
    default:
        return "unknown";
    }
}
