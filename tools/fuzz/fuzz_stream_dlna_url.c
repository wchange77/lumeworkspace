/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for box/stream untrusted LAN parsers:
 *   - SSDP M-SEARCH datagrams (box/stream/src/dlna_ssdp.c)
 *   - UPnP AVTransport/RenderingControl SOAP XML + XXE/DTD guard (dlna_soap.c, dlna_dmr.c)
 *   - Stream URL validator & SSRF/injection filter (url_validate.c)
 *   - MediaMTX /v3/paths/list HTTP JSON parser (mediamtx_mgr.c)
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_stream_dlna.h"
#include "lume_stream_mediamtx.h"
#include "lume_stream_url.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int noop_emit_bus(void *ctx, const char *line, size_t len) {
    (void)ctx;
    (void)line;
    (void)len;
    return 0;
}

static int noop_start(void *ctx, uint32_t tile_id, const char *url, const char *title) {
    (void)ctx;
    (void)tile_id;
    (void)url;
    (void)title;
    return 0;
}

static int noop_pause_stop(void *ctx, uint32_t tile_id) {
    (void)ctx;
    (void)tile_id;
    return 0;
}

static const char *const k_soap_actions[] = {
    "\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
    "\"urn:schemas-upnp-org:service:AVTransport:1#Play\"",
    "\"urn:schemas-upnp-org:service:AVTransport:1#Pause\"",
    "\"urn:schemas-upnp-org:service:AVTransport:1#Stop\"",
    "\"urn:schemas-upnp-org:service:AVTransport:1#GetTransportInfo\"",
    "\"urn:schemas-upnp-org:service:AVTransport:1#GetPositionInfo\"",
    "\"urn:schemas-upnp-org:service:RenderingControl:1#GetVolume\"",
    "\"urn:schemas-upnp-org:service:RenderingControl:1#SetVolume\"",
    "\"urn:schemas-upnp-org:service:RenderingControl:1#GetMute\"",
    "\"urn:schemas-upnp-org:service:RenderingControl:1#SetMute\"",
};

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL || size == 0) {
        return 0;
    }

    LumeDlnaDeviceConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    snprintf(cfg.friendly_name, sizeof cfg.friendly_name, "LumeWorkspace Fuzz DMR");
    snprintf(cfg.udn, sizeof cfg.udn, "uuid:lume-fuzz-dmr-1");
    snprintf(cfg.advertise_host, sizeof cfg.advertise_host, "198.51.100.20");
    cfg.http_port = 49152u;
    cfg.tile_id = 3u;
    cfg.url_flags = LUME_URL_FLAG_DENY_METADATA;

    /* 1. SSDP M-SEARCH UDP parser. */
    char ssdp_resp[1024];
    size_t ssdp_rlen = 0;
    (void)lume_dlna_ssdp_handle_msearch(&cfg, (const char *)data, size, ssdp_resp, sizeof ssdp_resp, &ssdp_rlen);

    /* 2. SOAP XML XXE guard, request parser, and DMR state handler.
     * Byte 0 picks either a known SOAPAction header or splits on the first '\n' to fuzz SOAPAction too. */
    uint8_t sel = data[0];
    const uint8_t *body = data + 1;
    size_t body_len = size - 1u;
    char custom_action[256];
    const char *action_hdr = NULL;

    if (sel < (sizeof k_soap_actions / sizeof k_soap_actions[0])) {
        action_hdr = k_soap_actions[sel];
    } else {
        const uint8_t *nl = memchr(body, '\n', body_len);
        if (nl != NULL) {
            size_t alen = (size_t)(nl - body);
            if (alen >= sizeof custom_action) {
                alen = sizeof custom_action - 1u;
            }
            memcpy(custom_action, body, alen);
            custom_action[alen] = '\0';
            action_hdr = custom_action;
            body_len -= (size_t)(nl - body) + 1u;
            body = nl + 1;
        } else {
            action_hdr = k_soap_actions[sel % (sizeof k_soap_actions / sizeof k_soap_actions[0])];
        }
    }

    (void)lume_dlna_xml_security_check((const char *)body, body_len);

    LumeDlnaSoapRequest req;
    memset(&req, 0, sizeof req);
    (void)lume_dlna_parse_soap_request(action_hdr, (const char *)body, body_len,
                                       LUME_URL_FLAG_DENY_METADATA, &req);

    LumeDlnaCallbacks cb = {NULL, noop_emit_bus, noop_start, noop_pause_stop, noop_pause_stop};
    LumeDlnaDmr dmr;
    if (lume_dlna_dmr_init(&dmr, &cfg, &cb) == 0) {
        int http_status = 0;
        char soap_resp[2048];
        size_t soap_rlen = 0;
        (void)lume_dlna_dmr_handle_soap(&dmr, "198.51.100.99", action_hdr,
                                        (const char *)body, body_len,
                                        &http_status, soap_resp, sizeof soap_resp, &soap_rlen);
    }

    /* 3. Stream URL validator & title derivation (NUL-terminated copy). */
    size_t ulen = size < 2048u ? size : 2048u;
    char url_buf[2049];
    memcpy(url_buf, data, ulen);
    url_buf[ulen] = '\0';

    LumeStreamParsedUrl parsed;
    if (lume_stream_validate_url(url_buf, LUME_URL_MASK_ALL_PULL,
                                 LUME_URL_FLAG_DENY_LOOPBACK | LUME_URL_FLAG_DENY_METADATA,
                                 0u, &parsed) == 0) {
        char title[128];
        (void)lume_stream_derive_title(parsed.normalized, title, sizeof title);
    }
    (void)lume_stream_validate_url(url_buf, LUME_URL_MASK_HTTP_ONLY, 0u, LUME_STREAM_FAV_URL_MAX, &parsed);

    /* 4. MediaMTX /v3/paths/list JSON parser. */
    LumeMediaMtxPath paths[8];
    size_t path_count = 0;
    (void)lume_mediamtx_parse_paths_json((const char *)data, size, "127.0.0.1", 8554u, paths, 8u, &path_count);

    return 0;
}
