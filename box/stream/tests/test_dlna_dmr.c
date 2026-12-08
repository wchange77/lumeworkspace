/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_dlna.h"
#include "stream_internal.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

typedef struct MockDlnaEnv {
    char bus_msgs[8][1024];
    size_t bus_count;
    int start_calls;
    int pause_calls;
    int stop_calls;
    char started_url[LUME_STREAM_URL_MAX + 1u];
} MockDlnaEnv;

static int cb_emit_bus(void *ctx, const char *line, size_t len) {
    MockDlnaEnv *e = (MockDlnaEnv *)ctx;
    if (e->bus_count < 8u) {
        size_t copy = len < sizeof(e->bus_msgs[0]) - 1u ? len : sizeof(e->bus_msgs[0]) - 1u;
        memcpy(e->bus_msgs[e->bus_count], line, copy);
        e->bus_msgs[e->bus_count][copy] = '\0';
    }
    e->bus_count++;
    return 0;
}

static int cb_start(void *ctx, uint32_t tile_id, const char *url, const char *title) {
    (void)tile_id;
    (void)title;
    MockDlnaEnv *e = (MockDlnaEnv *)ctx;
    e->start_calls++;
    snprintf(e->started_url, sizeof(e->started_url), "%s", url);
    return 0;
}

static int cb_pause(void *ctx, uint32_t tile_id) {
    (void)tile_id;
    ((MockDlnaEnv *)ctx)->pause_calls++;
    return 0;
}

static int cb_stop(void *ctx, uint32_t tile_id) {
    (void)tile_id;
    ((MockDlnaEnv *)ctx)->stop_calls++;
    return 0;
}

static void test_ssdp_and_description(void) {
    LumeDlnaDeviceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "LumeWorkspace Box");
    snprintf(cfg.udn, sizeof(cfg.udn), "uuid:lume-test-dmr-1");
    snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "198.51.100.20");
    cfg.http_port = 49152u;
    cfg.tile_id = 3u;

    char desc[4096];
    size_t dlen = 0u;
    CHECK(lume_dlna_build_description_xml(&cfg, desc, sizeof(desc), &dlen) == 0);
    CHECK(strstr(desc, "urn:schemas-upnp-org:device:MediaRenderer:1") != NULL);
    CHECK(strstr(desc, "urn:schemas-upnp-org:service:AVTransport:1") != NULL);
    CHECK(strstr(desc, "urn:schemas-upnp-org:service:RenderingControl:1") != NULL);

    const char *msearch =
        "M-SEARCH * HTTP/1.1\r\n"
        "HOST: 239.255.255.250:1900\r\n"
        "MAN: \"ssdp:discover\"\r\n"
        "MX: 2\r\n"
        "ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n";
    char resp[1024];
    size_t rlen = 0u;
    CHECK(lume_dlna_ssdp_handle_msearch(&cfg, msearch, strlen(msearch), resp, sizeof(resp), &rlen) == 1);
    CHECK(strstr(resp, "HTTP/1.1 200 OK") != NULL);
    CHECK(strstr(resp, "LOCATION: http://198.51.100.20:49152/description.xml") != NULL);
    CHECK(strstr(resp, "ST: urn:schemas-upnp-org:device:MediaRenderer:1") != NULL);

    char notify[1024];
    size_t nlen = 0u;
    CHECK(lume_dlna_ssdp_build_notify(&cfg, "urn:schemas-upnp-org:service:AVTransport:1",
                                      true, notify, sizeof(notify), &nlen) == 0);
    CHECK(strstr(notify, "NTS: ssdp:alive") != NULL);
    CHECK(lume_dlna_ssdp_build_notify(&cfg, "urn:schemas-upnp-org:service:AVTransport:1",
                                      false, notify, sizeof(notify), &nlen) == 0);
    CHECK(strstr(notify, "NTS: ssdp:byebye") != NULL);

    /* IPv6 advertise_host must be bracketed and UDN with CR/LF rejected. */
    LumeDlnaDeviceConfig cfg6 = cfg;
    snprintf(cfg6.advertise_host, sizeof(cfg6.advertise_host), "2001:db8::1");
    CHECK(lume_dlna_ssdp_build_notify(&cfg6, "urn:schemas-upnp-org:service:AVTransport:1",
                                      true, notify, sizeof(notify), &nlen) == 0);
    CHECK(strstr(notify, "LOCATION: http://[2001:db8::1]:49152/description.xml") != NULL);

    LumeDlnaDeviceConfig bad_udn = cfg;
    snprintf(bad_udn.udn, sizeof(bad_udn.udn), "uuid:bad\r\nInjected: 1");
    CHECK(lume_dlna_ssdp_build_notify(&bad_udn, "urn:schemas-upnp-org:service:AVTransport:1",
                                      true, notify, sizeof(notify), &nlen) == -EINVAL);
}

static void test_xxe_and_scheme_rejection(void) {
    /* XXE / <!DOCTYPE / <!ENTITY payloads MUST be unconditionally rejected. */
    const char *xxe_doctype =
        "<?xml version=\"1.0\"?>"
        "<!DOCTYPE foo [<!ENTITY xxe SYSTEM \"file:///etc/passwd\">]>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:SetAVTransportURI><CurrentURI>&xxe;</CurrentURI></u:SetAVTransportURI></s:Body>"
        "</s:Envelope>";
    LumeDlnaSoapRequest req;
    CHECK(lume_dlna_xml_security_check(xxe_doctype, strlen(xxe_doctype)) == -EACCES);
    CHECK(lume_dlna_parse_soap_request("\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                       xxe_doctype, strlen(xxe_doctype), 0u, &req) == -EACCES);

    /* P1 #4: Entity-encoded XXE inside CurrentURIMetaData MUST propagate -EACCES (never swallowed). */
    const char *xxe_meta =
        "<s:Envelope><s:Body><u:SetAVTransportURI>"
        "<InstanceID>0</InstanceID>"
        "<CurrentURI>https://media.example/ok.mp4</CurrentURI>"
        "<CurrentURIMetaData>&lt;!DOCTYPE d [&lt;!ENTITY e SYSTEM &quot;file:///etc/passwd&quot;&gt;]&gt;&lt;x/&gt;</CurrentURIMetaData>"
        "</u:SetAVTransportURI></s:Body></s:Envelope>";
    CHECK(lume_dlna_parse_soap_request("\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                       xxe_meta, strlen(xxe_meta), 0u, &req) == -EACCES);

    /* P1 #4: Truncated CurrentURI / InstanceID / DesiredVolume MUST return -EMSGSIZE. */
    char long_uri_soap[2048];
    char pad[1100];
    memset(pad, 'a', sizeof(pad) - 1u);
    pad[sizeof(pad) - 1u] = '\0';
    snprintf(long_uri_soap, sizeof(long_uri_soap),
             "<s:Envelope><s:Body><u:SetAVTransportURI>"
             "<InstanceID>0</InstanceID>"
             "<CurrentURI>https://media.example/%s</CurrentURI>"
             "</u:SetAVTransportURI></s:Body></s:Envelope>",
             pad);
    CHECK(lume_dlna_parse_soap_request("\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                       long_uri_soap, strlen(long_uri_soap), 0u, &req) == -EMSGSIZE);

    const char *long_inst =
        "<s:Envelope><s:Body><u:Play>"
        "<InstanceID>0000000000000000000000000000000000000000</InstanceID>"
        "</u:Play></s:Body></s:Envelope>";
    CHECK(lume_dlna_parse_soap_request("\"urn:schemas-upnp-org:service:AVTransport:1#Play\"",
                                       long_inst, strlen(long_inst), 0u, &req) == -EMSGSIZE);

    /* Unknown custom entity reference without DOCTYPE also rejected. */
    const char *custom_ent =
        "<s:Envelope><s:Body><u:SetAVTransportURI>"
        "<CurrentURI>http://media.example/&secret;</CurrentURI>"
        "</u:SetAVTransportURI></s:Body></s:Envelope>";
    CHECK(lume_dlna_xml_security_check(custom_ent, strlen(custom_ent)) == -EACCES);

    /* Non-HTTP scheme (file://, pipe:, concat:) rejected in SetAVTransportURI. */
    const char *file_uri =
        "<s:Envelope><s:Body><u:SetAVTransportURI>"
        "<InstanceID>0</InstanceID>"
        "<CurrentURI>file:///etc/passwd</CurrentURI>"
        "</u:SetAVTransportURI></s:Body></s:Envelope>";
    CHECK(lume_dlna_parse_soap_request("\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                       file_uri, strlen(file_uri), 0u, &req) != 0);
}

static void test_contract3_fail_closed_gate_and_eviction(void) {
    LumeDlnaDeviceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "LumeWorkspace Box");
    snprintf(cfg.udn, sizeof(cfg.udn), "uuid:lume-gate-test");
    snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "127.0.0.1");
    cfg.http_port = 49152u;
    cfg.tile_id = 5u;
    cfg.url_flags = LUME_URL_FLAG_DENY_METADATA;

    MockDlnaEnv env;
    memset(&env, 0, sizeof(env));
    LumeDlnaCallbacks cbs = { &env, cb_emit_bus, cb_start, cb_pause, cb_stop };

    LumeDlnaDmr dmr;
    CHECK(lume_dlna_dmr_init(&dmr, &cfg, &cbs) == 0);

    const char *set_uri_soap =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
        "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
        "<s:Body><u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
        "<InstanceID>0</InstanceID>"
        "<CurrentURI>https://media.example/movie.mp4?token=1&amp;fmt=hd</CurrentURI>"
        "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;item&gt;&lt;dc:title&gt;Space Doc&lt;/dc:title&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;</CurrentURIMetaData>"
        "</u:SetAVTransportURI></s:Body></s:Envelope>";

    char resp[4096];
    size_t rlen = 0u;
    int status = 0;
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                    set_uri_soap, strlen(set_uri_soap),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(status == 200);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_PENDING);
    CHECK(env.start_calls == 0); /* MUST remain fail-closed! */
    CHECK(env.bus_count == 1u);
    /* Verify Contract 3 source.request has exact protocol:"dlna" and auth_strength:"none"! */
    CHECK(strstr(env.bus_msgs[0], "\"type\":\"source.request\"") != NULL);
    CHECK(strstr(env.bus_msgs[0], "\"protocol\":\"dlna\"") != NULL);
    CHECK(strstr(env.bus_msgs[0], "\"auth_strength\":\"none\"") != NULL);
    CHECK(strstr(env.bus_msgs[0], "\"label\":\"Space Doc\"") != NULL);
    CHECK(strstr(env.bus_msgs[0], "cryptographic") == NULL);

    /* Phone sends Play while still pending -> MUST remain fail-closed (no playback start). */
    const char *play_soap =
        "<s:Envelope><s:Body><u:Play><InstanceID>0</InstanceID><Speed>1</Speed></u:Play></s:Body></s:Envelope>";
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#Play\"",
                                    play_soap, strlen(play_soap),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(status == 200);
    CHECK(env.start_calls == 0);
    CHECK(dmr.playback_active == false);
    CHECK(dmr.transport_state == LUME_DLNA_STATE_TRANSITIONING);

    /* Attempt allow_remember -> MUST be rejected (-EACCES) and preserve PENDING state! */
    char bad_dec[256];
    snprintf(bad_dec, sizeof(bad_dec),
             "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%s\",\"action\":\"allow_remember\"}",
             dmr.pending_req_id);
    LumeBusEvent ev;
    CHECK(lume_stream_bus_parse_event(bad_dec, strlen(bad_dec), &ev) == 0);
    CHECK(lume_dlna_dmr_on_bus_event(&dmr, &ev) == -EACCES);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_PENDING);
    CHECK(env.start_calls == 0);

    /* Single-use allow -> unlocks playback immediately and emits tile.upsert! */
    char ok_dec[256];
    snprintf(ok_dec, sizeof(ok_dec),
             "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%s\",\"action\":\"allow\"}",
             dmr.pending_req_id);
    CHECK(lume_stream_bus_parse_event(ok_dec, strlen(ok_dec), &ev) == 0);
    CHECK(lume_dlna_dmr_on_bus_event(&dmr, &ev) == 0);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_ALLOWED);
    CHECK(dmr.playback_active == true);
    CHECK(dmr.transport_state == LUME_DLNA_STATE_PLAYING);
    CHECK(env.start_calls == 1);
    CHECK(strcmp(env.started_url, "https://media.example/movie.mp4?token=1&fmt=hd") == 0);

    /* GetTransportInfo & GetPositionInfo reflect PLAYING state & decoded URI. */
    const char *get_info = "<s:Envelope><s:Body><u:GetTransportInfo><InstanceID>0</InstanceID></u:GetTransportInfo></s:Body></s:Envelope>";
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#GetTransportInfo\"",
                                    get_info, strlen(get_info),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(strstr(resp, "<CurrentTransportState>PLAYING</CurrentTransportState>") != NULL);

    const char *get_pos = "<s:Envelope><s:Body><u:GetPositionInfo><InstanceID>0</InstanceID></u:GetPositionInfo></s:Body></s:Envelope>";
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#GetPositionInfo\"",
                                    get_pos, strlen(get_pos),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(strstr(resp, "<TrackURI>https://media.example/movie.mp4?token=1&amp;fmt=hd</TrackURI>") != NULL);

    /* Pause transitions cleanly to PAUSED_PLAYBACK. */
    const char *pause_soap = "<s:Envelope><s:Body><u:Pause><InstanceID>0</InstanceID></u:Pause></s:Body></s:Envelope>";
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#Pause\"",
                                    pause_soap, strlen(pause_soap),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(env.pause_calls == 1);
    CHECK(dmr.transport_state == LUME_DLNA_STATE_PAUSED_PLAYBACK);

    /* P1 #6: Different peer calling Play MUST NOT reuse previous peer's consent! */
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.99",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#Play\"",
                                    play_soap, strlen(play_soap),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_PENDING);
    CHECK(dmr.playback_active == false);
    CHECK(env.stop_calls == 1);
    CHECK(env.start_calls == 1);

    /* Approve new peer, then Stop -> P1 #6: Stop MUST revoke single-use consent! */
    snprintf(ok_dec, sizeof(ok_dec),
             "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%s\",\"action\":\"allow\"}",
             dmr.pending_req_id);
    CHECK(lume_stream_bus_parse_event(ok_dec, strlen(ok_dec), &ev) == 0);
    CHECK(lume_dlna_dmr_on_bus_event(&dmr, &ev) == 0);
    CHECK(dmr.playback_active == true);
    CHECK(env.start_calls == 2);

    const char *stop_soap = "<s:Envelope><s:Body><u:Stop><InstanceID>0</InstanceID></u:Stop></s:Body></s:Envelope>";
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.99",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#Stop\"",
                                    stop_soap, strlen(stop_soap),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_NONE);
    CHECK(dmr.pending_req_id[0] == '\0');
    CHECK(env.stop_calls == 2);

    /* Play after Stop MUST require fresh consent (fail-closed, no playback start). */
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.99",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#Play\"",
                                    play_soap, strlen(play_soap),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_PENDING);
    CHECK(dmr.playback_active == false);
    CHECK(env.start_calls == 2);

    /* Re-approve and test Contract 3 source.evict immediate termination! */
    snprintf(ok_dec, sizeof(ok_dec),
             "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%s\",\"action\":\"allow\"}",
             dmr.pending_req_id);
    CHECK(lume_stream_bus_parse_event(ok_dec, strlen(ok_dec), &ev) == 0);
    CHECK(lume_dlna_dmr_on_bus_event(&dmr, &ev) == 0);
    CHECK(dmr.playback_active == true);
    CHECK(env.start_calls == 3);

    const char *evict_json =
        "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":5,\"reason\":\"fifo_capacity\",\"replaced_by_tile_id\":9}";
    CHECK(lume_stream_bus_parse_event(evict_json, strlen(evict_json), &ev) == 0);
    CHECK(lume_dlna_dmr_on_bus_event(&dmr, &ev) == 0);
    CHECK(dmr.playback_active == false);
    CHECK(dmr.transport_state == LUME_DLNA_STATE_STOPPED);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_EVICTED);
    CHECK(env.stop_calls == 3);

    /* P1 #1 regression: LUME_CONSENT_DENY MUST keep consent_state == DENIED (not clobbered to NONE). */
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                    set_uri_soap, strlen(set_uri_soap),
                                    &status, resp, sizeof(resp), &rlen) == 0);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_PENDING);
    char deny_dec[256];
    snprintf(deny_dec, sizeof(deny_dec),
             "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"%s\",\"action\":\"deny\"}",
             dmr.pending_req_id);
    CHECK(lume_stream_bus_parse_event(deny_dec, strlen(deny_dec), &ev) == 0);
    CHECK(lume_dlna_dmr_on_bus_event(&dmr, &ev) == 0);
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_DENIED);
    CHECK(dmr.playback_active == false);
    CHECK(dmr.current_uri[0] == '\0');

    /* P2 regression: Multi-byte UTF-8 DIDL-Lite title truncation must preserve valid UTF-8. */
    char utf8_title[180];
    utf8_title[0] = '\0';
    for (int i = 0; i < 50; i++) {
        strcat(utf8_title, "\xE4\xB8\xAD"); /* 150 bytes (> 128 byte LUME_STREAM_LABEL_MAX) */
    }
    char utf8_soap[1024];
    snprintf(utf8_soap, sizeof(utf8_soap),
             "<s:Envelope><s:Body><u:SetAVTransportURI>"
             "<InstanceID>0</InstanceID>"
             "<CurrentURI>https://media.example/utf8.mp4</CurrentURI>"
             "<CurrentURIMetaData>&lt;DIDL-Lite&gt;&lt;dc:title&gt;%s&lt;/dc:title&gt;&lt;/DIDL-Lite&gt;</CurrentURIMetaData>"
             "</u:SetAVTransportURI></s:Body></s:Envelope>",
             utf8_title);
    LumeDlnaSoapRequest ureq;
    CHECK(lume_dlna_parse_soap_request("\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                       utf8_soap, strlen(utf8_soap), 0u, &ureq) == 0);
    /* 128 / 3 == 42 whole 3-byte UTF-8 characters == 126 bytes (never sliced mid-codepoint). */
    CHECK(strlen(ureq.title) == 126u);
    CHECK(lume_stream_is_valid_utf8(ureq.title, strlen(ureq.title)) == true);
}

typedef struct DlnaHttpLoopArg {
    LumeDlnaDmr *dmr;
    int count;
} DlnaHttpLoopArg;

static void *dlna_http_thread(void *arg) {
    DlnaHttpLoopArg *a = (DlnaHttpLoopArg *)arg;
    for (int i = 0; i < a->count; i++) {
        (void)lume_dlna_dmr_poll_http_once(a->dmr, 2000);
    }
    return NULL;
}

static void send_http_and_read(uint16_t port, const char *raw_req, char *out, size_t cap) {
    int fd = lume_stream_tcp_connect("127.0.0.1", port, 2000u);
    CHECK(fd >= 0);
    if (fd < 0) {
        out[0] = '\0';
        return;
    }
    CHECK(lume_stream_write_all(fd, raw_req, strlen(raw_req)) == 0);
    size_t total = 0u;
    while (total + 1u < cap) {
        ssize_t n = read(fd, out + total, cap - 1u - total);
        if (n <= 0) break;
        total += (size_t)n;
    }
    out[total] = '\0';
    close(fd);
}

static void test_http_loopback_and_smuggling_hardening(void) {
    LumeDlnaDeviceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "LumeWorkspace Loopback");
    snprintf(cfg.udn, sizeof(cfg.udn), "uuid:lume-http-test");
    snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "127.0.0.1");
    cfg.http_port = 0u;
    cfg.tile_id = 6u;

    MockDlnaEnv env;
    memset(&env, 0, sizeof(env));
    LumeDlnaCallbacks cbs = { &env, cb_emit_bus, cb_start, cb_pause, cb_stop };

    LumeDlnaDmr dmr;
    CHECK(lume_dlna_dmr_init(&dmr, &cfg, &cbs) == 0);
    CHECK(lume_dlna_dmr_bind_http(&dmr, "127.0.0.1", 0u) == 0);
    CHECK(dmr.bound_http_port > 0u);

    DlnaHttpLoopArg larg = { &dmr, 8 };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, dlna_http_thread, &larg) == 0);

    char buf[4096];
    /* 1. GET /description.xml */
    send_http_and_read(dmr.bound_http_port,
                       "GET /description.xml HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
                       buf, sizeof(buf));
    CHECK(strstr(buf, "200 OK") != NULL);
    CHECK(strstr(buf, "MediaRenderer:1") != NULL);

    /* 2. GET /AVTransport/scpd.xml */
    send_http_and_read(dmr.bound_http_port,
                       "GET /AVTransport/scpd.xml HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
                       buf, sizeof(buf));
    CHECK(strstr(buf, "200 OK") != NULL);
    CHECK(strstr(buf, "<scpd") != NULL);

    /* 3. P1 #5: POST without Content-Length -> 411 Length Required */
    send_http_and_read(dmr.bound_http_port,
                       "POST /AVTransport/control HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n",
                       buf, sizeof(buf));
    CHECK(strstr(buf, "411 ") != NULL);

    /* 4. P1 #5: POST with Transfer-Encoding -> 501 Not Implemented */
    send_http_and_read(dmr.bound_http_port,
                       "POST /AVTransport/control HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
                       buf, sizeof(buf));
    CHECK(strstr(buf, "501 ") != NULL);

    /* 5. P1 #5: Duplicate Content-Length -> 400 Bad Request */
    send_http_and_read(dmr.bound_http_port,
                       "POST /AVTransport/control HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 4\r\nContent-Length: 4\r\n\r\ntest",
                       buf, sizeof(buf));
    CHECK(strstr(buf, "400 ") != NULL);

    /* 6. P1 #5: Invalid non-digit Content-Length -> 400 Bad Request */
    send_http_and_read(dmr.bound_http_port,
                       "POST /AVTransport/control HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 5abc\r\n\r\nhello",
                       buf, sizeof(buf));
    CHECK(strstr(buf, "400 ") != NULL);

    /* 7. P1 #5: Content-Length: 0 + smuggled SOAP body MUST pass 0 bytes (never trigger consent!) */
    send_http_and_read(dmr.bound_http_port,
                       "POST /AVTransport/control HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                       "SOAPACTION: \"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"\r\n"
                       "Content-Length: 0\r\n\r\n"
                       "<s:Envelope><s:Body><u:SetAVTransportURI><CurrentURI>https://media.example/smuggled.mp4</CurrentURI></u:SetAVTransportURI></s:Body></s:Envelope>",
                       buf, sizeof(buf));
    CHECK(strstr(buf, "500 ") != NULL);
    CHECK(env.bus_count == 0u);

    /* 8. P1 #5: Oversize header (>4096 bytes) -> 431 */
    char big_hdr[4600];
    memcpy(big_hdr, "GET /description.xml HTTP/1.1\r\nX-Pad: ", 38u);
    memset(big_hdr + 38u, 'A', 4200u);
    memcpy(big_hdr + 4238u, "\r\n\r\n", 5u);
    send_http_and_read(dmr.bound_http_port, big_hdr, buf, sizeof(buf));
    CHECK(strstr(buf, "431 ") != NULL);

    pthread_join(th, NULL);
    lume_dlna_dmr_close(&dmr);
}

/* A DMR with no playback pipeline (what lume-dlna-dmr is in v0.6.0) must refuse a cast
 * with a UPnP fault before it asks for consent, and must never report a playing tile. */
static void test_no_playback_pipeline_refuses_cast(void) {
    LumeDlnaDeviceConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    snprintf(cfg.friendly_name, sizeof(cfg.friendly_name), "LumeWorkspace Box");
    snprintf(cfg.udn, sizeof(cfg.udn), "uuid:lume-not-enabled-test");
    snprintf(cfg.advertise_host, sizeof(cfg.advertise_host), "127.0.0.1");
    cfg.http_port = 49152u;
    cfg.tile_id = 7u;
    cfg.url_flags = LUME_URL_FLAG_DENY_METADATA;

    MockDlnaEnv env;
    memset(&env, 0, sizeof(env));
    LumeDlnaCallbacks cbs = { &env, cb_emit_bus, NULL, NULL, NULL };

    LumeDlnaDmr dmr;
    CHECK(lume_dlna_dmr_init(&dmr, &cfg, &cbs) == 0);

    const char *set_uri_soap =
        "<s:Envelope><s:Body><u:SetAVTransportURI>"
        "<InstanceID>0</InstanceID>"
        "<CurrentURI>https://media.example/movie.mp4</CurrentURI>"
        "</u:SetAVTransportURI></s:Body></s:Envelope>";
    char resp[4096];
    size_t rlen = 0u;
    int status = 0;
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"",
                                    set_uri_soap, strlen(set_uri_soap),
                                    &status, resp, sizeof(resp), &rlen) == -ENOTSUP);
    CHECK(status == 500);
    CHECK(strstr(resp, "<errorCode>501</errorCode>") != NULL);
    CHECK(strstr(resp, LUME_DLNA_NOT_ENABLED_DESC) != NULL);
    CHECK(env.bus_count == 0u); /* no consent card for media that can never be shown */
    CHECK(dmr.consent_state == LUME_DLNA_CONSENT_NONE);
    CHECK(dmr.current_uri[0] == '\0');

    const char *play_soap =
        "<s:Envelope><s:Body><u:Play><InstanceID>0</InstanceID><Speed>1</Speed></u:Play></s:Body></s:Envelope>";
    status = 0;
    CHECK(lume_dlna_dmr_handle_soap(&dmr, "203.0.113.42",
                                    "\"urn:schemas-upnp-org:service:AVTransport:1#Play\"",
                                    play_soap, strlen(play_soap),
                                    &status, resp, sizeof(resp), &rlen) == -ENOTSUP);
    CHECK(status == 500);
    CHECK(strstr(resp, "<errorCode>501</errorCode>") != NULL);
    CHECK(env.bus_count == 0u);
    CHECK(!dmr.playback_active);
    CHECK(dmr.transport_state == LUME_DLNA_STATE_STOPPED);
}

int main(void) {
    test_ssdp_and_description();
    test_xxe_and_scheme_rejection();
    test_contract3_fail_closed_gate_and_eviction();
    test_http_loopback_and_smuggling_hardening();
    test_no_playback_pipeline_refuses_cast();
    if (g_failures != 0) {
        fprintf(stderr, "test_dlna_dmr: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_dlna_dmr: OK\n");
    return 0;
}
