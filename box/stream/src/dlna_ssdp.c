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
#include <string.h>

static const char *k_urn_device = "urn:schemas-upnp-org:device:MediaRenderer:1";
static const char *k_urn_avt    = "urn:schemas-upnp-org:service:AVTransport:1";
static const char *k_urn_rc     = "urn:schemas-upnp-org:service:RenderingControl:1";

static bool ci_prefix(const char *line, size_t len, const char *prefix) {
    size_t plen = strlen(prefix);
    if (len < plen) return false;
    for (size_t i = 0u; i < plen; i++) {
        if (tolower((unsigned char)line[i]) != tolower((unsigned char)prefix[i])) {
            return false;
        }
    }
    return true;
}

static bool ci_equals(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool valid_udn(const char *u) {
    if (!u || u[0] == '\0') return false;
    size_t len = strlen(u);
    if (len > 64u) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)u[i];
        if (c < 0x21u || c > 0x7Eu) return false;
    }
    return true;
}

static void format_location_host(const char *host, char out[80]) {
    if (strchr(host, ':') != NULL) {
        snprintf(out, 80u, "[%.64s]", host);
    } else {
        snprintf(out, 80u, "%.64s", host);
    }
}

int lume_dlna_build_description_xml(const LumeDlnaDeviceConfig *cfg,
                                    char *out,
                                    size_t out_cap,
                                    size_t *out_len) {
    if (!cfg || !out || out_cap == 0u) return -EINVAL;
    if (cfg->friendly_name[0] == '\0' || !valid_udn(cfg->udn)) return -EINVAL;

    char esc_name[256];
    char esc_udn[256];
    (void)lume_stream_xml_escape(esc_name, sizeof(esc_name),
                                 cfg->friendly_name, strlen(cfg->friendly_name));
    (void)lume_stream_xml_escape(esc_udn, sizeof(esc_udn),
                                 cfg->udn, strlen(cfg->udn));

    int n = snprintf(
        out,
        out_cap,
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
        "<root xmlns=\"urn:schemas-upnp-org:device-1-0\">\n"
        "  <specVersion><major>1</major><minor>0</minor></specVersion>\n"
        "  <device>\n"
        "    <deviceType>%s</deviceType>\n"
        "    <friendlyName>%s</friendlyName>\n"
        "    <manufacturer>LumeWorkspace</manufacturer>\n"
        "    <modelName>LumeWorkspace DLNA Renderer</modelName>\n"
        "    <modelNumber>1.0</modelNumber>\n"
        "    <UDN>%s</UDN>\n"
        "    <serviceList>\n"
        "      <service>\n"
        "        <serviceType>%s</serviceType>\n"
        "        <serviceId>urn:upnp-org:serviceId:AVTransport</serviceId>\n"
        "        <SCPDURL>/AVTransport/scpd.xml</SCPDURL>\n"
        "        <controlURL>/AVTransport/control</controlURL>\n"
        "        <eventSubURL>/AVTransport/event</eventSubURL>\n"
        "      </service>\n"
        "      <service>\n"
        "        <serviceType>%s</serviceType>\n"
        "        <serviceId>urn:upnp-org:serviceId:RenderingControl</serviceId>\n"
        "        <SCPDURL>/RenderingControl/scpd.xml</SCPDURL>\n"
        "        <controlURL>/RenderingControl/control</controlURL>\n"
        "        <eventSubURL>/RenderingControl/event</eventSubURL>\n"
        "      </service>\n"
        "    </serviceList>\n"
        "  </device>\n"
        "</root>\n",
        k_urn_device,
        esc_name,
        esc_udn,
        k_urn_avt,
        k_urn_rc);
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}

static bool valid_advertise_host(const char *h) {
    if (!h || h[0] == '\0') return false;
    for (size_t i = 0u; h[i] != '\0'; i++) {
        unsigned char c = (unsigned char)h[i];
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') || c == '.' || c == '-' || c == ':';
        if (!ok) return false;
    }
    return true;
}

int lume_dlna_ssdp_handle_msearch(const LumeDlnaDeviceConfig *cfg,
                                  const char *packet,
                                  size_t packet_len,
                                  char *resp_out,
                                  size_t resp_cap,
                                  size_t *resp_len) {
    if (!cfg || !packet || packet_len == 0u || !resp_out || resp_cap == 0u) return -EINVAL;
    if (!valid_advertise_host(cfg->advertise_host) || cfg->http_port == 0u || !valid_udn(cfg->udn)) {
        return -EINVAL;
    }
    if (packet_len > 4096u) return -EMSGSIZE;

    const char *p = packet;
    const char *end = packet + packet_len;
    const char *eol = memchr(p, '\n', (size_t)(end - p));
    if (!eol) return -EINVAL;
    size_t req_len = (size_t)(eol - p);
    if (req_len > 0u && p[req_len - 1u] == '\r') req_len--;
    if (!ci_prefix(p, req_len, "M-SEARCH * HTTP/1.1")) {
        return 0; /* not an M-SEARCH */
    }

    bool has_man = false;
    char st[128] = {0};

    p = eol + 1;
    while (p < end) {
        eol = memchr(p, '\n', (size_t)(end - p));
        size_t llen = eol ? (size_t)(eol - p) : (size_t)(end - p);
        if (llen > 0u && p[llen - 1u] == '\r') llen--;
        if (llen == 0u) break;

        if (ci_prefix(p, llen, "MAN:")) {
            const char *v = p + 4;
            const char *vend = p + llen;
            while (v < vend && (*v == ' ' || *v == '\t')) v++;
            while (vend > v && (vend[-1] == ' ' || vend[-1] == '\t')) vend--;
            if ((size_t)(vend - v) == 15u && memcmp(v, "\"ssdp:discover\"", 15u) == 0) {
                has_man = true;
            }
        } else if (ci_prefix(p, llen, "ST:")) {
            const char *v = p + 3;
            const char *vend = p + llen;
            while (v < vend && (*v == ' ' || *v == '\t')) v++;
            while (vend > v && (vend[-1] == ' ' || vend[-1] == '\t')) vend--;
            size_t vlen = (size_t)(vend - v);
            if (vlen > 0u && vlen < sizeof(st)) {
                memcpy(st, v, vlen);
                st[vlen] = '\0';
            }
        }

        if (!eol) break;
        p = eol + 1;
    }

    if (!has_man || st[0] == '\0') {
        return -EINVAL;
    }

    const char *reply_st = NULL;
    char usn[256];
    if (ci_equals(st, "ssdp:all") || ci_equals(st, k_urn_device)) {
        reply_st = k_urn_device;
        snprintf(usn, sizeof(usn), "%s::%s", cfg->udn, k_urn_device);
    } else if (ci_equals(st, "upnp:rootdevice")) {
        reply_st = "upnp:rootdevice";
        snprintf(usn, sizeof(usn), "%s::upnp:rootdevice", cfg->udn);
    } else if (ci_equals(st, cfg->udn)) {
        reply_st = cfg->udn;
        snprintf(usn, sizeof(usn), "%s", cfg->udn);
    } else if (ci_equals(st, k_urn_avt)) {
        reply_st = k_urn_avt;
        snprintf(usn, sizeof(usn), "%s::%s", cfg->udn, k_urn_avt);
    } else if (ci_equals(st, k_urn_rc)) {
        reply_st = k_urn_rc;
        snprintf(usn, sizeof(usn), "%s::%s", cfg->udn, k_urn_rc);
    } else {
        return 0; /* unrelated ST */
    }

    char loc_host[80];
    format_location_host(cfg->advertise_host, loc_host);

    int n = snprintf(
        resp_out,
        resp_cap,
        "HTTP/1.1 200 OK\r\n"
        "CACHE-CONTROL: max-age=1800\r\n"
        "EXT:\r\n"
        "LOCATION: http://%s:%u/description.xml\r\n"
        "SERVER: Linux/UPnP/1.0 LumeWorkspace-DLNA/1.0\r\n"
        "ST: %s\r\n"
        "USN: %s\r\n"
        "\r\n",
        loc_host,
        (unsigned)cfg->http_port,
        reply_st,
        usn);
    if (n < 0 || (size_t)n >= resp_cap) {
        resp_out[0] = '\0';
        return -ENOBUFS;
    }
    if (resp_len) *resp_len = (size_t)n;
    return 1;
}

int lume_dlna_ssdp_build_notify(const LumeDlnaDeviceConfig *cfg,
                                const char *nt,
                                bool alive,
                                char *out,
                                size_t out_cap,
                                size_t *out_len) {
    if (!cfg || !nt || nt[0] == '\0' || !out || out_cap == 0u) return -EINVAL;
    if (!valid_advertise_host(cfg->advertise_host) || cfg->http_port == 0u || !valid_udn(cfg->udn)) {
        return -EINVAL;
    }
    for (size_t i = 0u; nt[i] != '\0'; i++) {
        unsigned char c = (unsigned char)nt[i];
        if (c <= 0x20u || c == 0x7Fu) return -EINVAL;
    }

    char usn[256];
    if (strcmp(nt, cfg->udn) == 0) {
        snprintf(usn, sizeof(usn), "%s", cfg->udn);
    } else {
        snprintf(usn, sizeof(usn), "%s::%s", cfg->udn, nt);
    }

    int n;
    if (alive) {
        char loc_host[80];
        format_location_host(cfg->advertise_host, loc_host);
        n = snprintf(
            out,
            out_cap,
            "NOTIFY * HTTP/1.1\r\n"
            "HOST: %s:%u\r\n"
            "CACHE-CONTROL: max-age=1800\r\n"
            "LOCATION: http://%s:%u/description.xml\r\n"
            "NT: %s\r\n"
            "NTS: ssdp:alive\r\n"
            "SERVER: Linux/UPnP/1.0 LumeWorkspace-DLNA/1.0\r\n"
            "USN: %s\r\n"
            "\r\n",
            LUME_DLNA_SSDP_MCAST_ADDR,
            (unsigned)LUME_DLNA_SSDP_PORT,
            loc_host,
            (unsigned)cfg->http_port,
            nt,
            usn);
    } else {
        n = snprintf(
            out,
            out_cap,
            "NOTIFY * HTTP/1.1\r\n"
            "HOST: %s:%u\r\n"
            "NT: %s\r\n"
            "NTS: ssdp:byebye\r\n"
            "USN: %s\r\n"
            "\r\n",
            LUME_DLNA_SSDP_MCAST_ADDR,
            (unsigned)LUME_DLNA_SSDP_PORT,
            nt,
            usn);
    }
    if (n < 0 || (size_t)n >= out_cap) {
        out[0] = '\0';
        return -ENOBUFS;
    }
    if (out_len) *out_len = (size_t)n;
    return 0;
}
