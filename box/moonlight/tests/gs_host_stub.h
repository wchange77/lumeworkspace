/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * In-process stand-in for a Sunshine / Apollo host, for tests (client, --pair, --run).
 *
 * It listens on 127.0.0.1 only: plain HTTP (the pairing port, 47989 on a real host) and HTTPS
 * (47984) with its own RSA-2048 self-signed certificate. The HTTPS side demands a client
 * certificate at TLS level but accepts any, then authorizes the way Sunshine does: a request from
 * a certificate that is not in the paired list gets HTTP 200 with <root status_code="401" .../>.
 *
 * The server side of the protocol is written from the protocol description, independently of the
 * client in src/gamestream.c (no client helper is called), so a client bug cannot hide behind a
 * matching stub bug. The stub also rejects requests that do not look like moonlight-qt's
 * (uniqueid / uuid / Host / User-Agent, malformed launch parameters): those answer
 * status_code="400" and are counted in gs_stub_bad_requests().
 *
 * Threads: one accept thread per listener, one short-lived thread per connection. Everything is
 * joined and freed by gs_stub_stop(). gs_stub_start() makes the process ignore SIGPIPE.
 */
#ifndef LUME_ML_GS_HOST_STUB_H
#define LUME_ML_GS_HOST_STUB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct GsStub GsStub;

/* What /serverinfo reports as <uniqueid>, and the apps /applist lists. */
#define GS_STUB_UNIQUE_ID "7F0E5C4A-1B2C-4D3E-8F90-A1B2C3D4E5F6"
#define GS_STUB_APP_DESKTOP_ID 881448767u
#define GS_STUB_APP_STEAM_ID 1093255277u
/* A title that needs entity decoding: the XML text on the wire and what it must decode to. */
#define GS_STUB_APP_ENTITY_ID 4242u
#define GS_STUB_APP_ENTITY_TITLE_XML "Tom &amp; Jerry&apos;s &quot;Quiz&quot; &lt;3 &#x41;&#66;"
#define GS_STUB_APP_ENTITY_TITLE "Tom & Jerry's \"Quiz\" <3 AB"
/* A title with raw (valid UTF-8) non-ASCII bytes. */
#define GS_STUB_APP_UTF8_ID 5151u
#define GS_STUB_APP_UTF8_TITLE "Caf\xc3\xa9 Racer"
#define GS_STUB_RTSP_URL "rtsp://127.0.0.1:48010"

typedef struct GsStubConfig {
    const char *typed_pin;     /* the PIN the host's user "types" (4 digits); NULL = "1234". It may differ
                                * from the client's PIN: that is how the wrong-PIN case is made. */
    uint32_t pin_delay_ms;     /* getservercert answers this long after it arrived (the user typing) */
    const char *hostname;      /* NULL = "StubHost" */
    const char *app_version;   /* NULL = "7.1.431.-1" */
    const char *http_unique_id;  /* NULL = GS_STUB_UNIQUE_ID (plain HTTP /serverinfo only) */
    const char *http_hostname;   /* NULL = hostname (plain HTTP /serverinfo only) */
    const char *https_unique_id; /* NULL = GS_STUB_UNIQUE_ID (HTTPS /serverinfo only) */
    uint32_t current_game;     /* <currentgame>; nonzero also makes <state> SUNSHINE_SERVER_BUSY */
    bool tls12_only;           /* HTTPS speaks at most TLS 1.2 (default: 1.2 and 1.3) */
} GsStubConfig;

typedef enum GsStubFault {
    GS_STUB_FAULT_NONE = 0,
    GS_STUB_FAULT_FORGED_SERVER_SIGNATURE, /* pairing step 3: sign the server secret with another key (MITM) */
    GS_STUB_FAULT_HTTPS_CERT_DIFFERS,      /* TLS presents a certificate other than the paired plaincert */
    GS_STUB_FAULT_BUSY,                    /* getservercert: <paired>0</paired> and no plaincert */
    GS_STUB_FAULT_STALL,                   /* read the request, never answer (until stop) */
    GS_STUB_FAULT_MALFORMED_XML,           /* 200 with an unterminated document */
    GS_STUB_FAULT_OVERSIZED_BODY,          /* arg 0: Content-Length 2 MiB; arg 1: no length, endless 2 MiB */
    GS_STUB_FAULT_STATUS_CODE,             /* arg = status_code in the XML root */
    GS_STUB_FAULT_OLD_APPVERSION,          /* /serverinfo reports appversion 6.0.0.0 */
    GS_STUB_FAULT_TRUNCATED_BODY,          /* Content-Length promises more than is sent, then close */
    GS_STUB_FAULT_CHUNKED,                 /* Transfer-Encoding: chunked */
    GS_STUB_FAULT_PAIR_REFUSE,             /* arg = pairing step (2 clientchallenge, 3 serverchallengeresp,
                                            * 5 clientpairingsecret, 6 pairchallenge): <paired>0</paired> */
    GS_STUB_FAULT_LAUNCH_REPLY,            /* arg 1: gamesession/resume 0; 2: sessionUrl0 not rtsp;
                                            * 3: no sessionUrl0; 4: sessionUrl0 over 255 bytes */
    GS_STUB_FAULT_RAW_REPLY,               /* arg 1: not HTTP at all; 2: two different Content-Length;
                                            * 3: HTTP 404 around a valid answer; 4: 20 KiB of headers;
                                            * 5: slow loris (one body byte per 100 ms); 6: close without
                                            * answering; 7: HTTP 401; 8: Content-Length: abc */
    GS_STUB_FAULT_BIG_APPLIST              /* /applist gets arg filler apps in front (about 115 bytes each) */
} GsStubFault;

/* Starts both listeners on ephemeral loopback ports. cfg may be NULL (all defaults).
 * Returns NULL on failure. */
GsStub *gs_stub_start(const GsStubConfig *cfg);
/* Stops the listeners, joins every thread, frees everything. NULL is fine. */
void gs_stub_stop(GsStub *stub);
/* Frees the process-wide RSA keys the stubs share (generated once, they are slow). Optional,
 * only to keep leak checkers quiet at exit; call it with no stub running. */
void gs_stub_release_shared_keys(void);

uint16_t gs_stub_http_port(const GsStub *stub);
uint16_t gs_stub_https_port(const GsStub *stub);

/* One fault at a time, applied to requests whose path starts with path_prefix (NULL or "" = every
 * path), on both listeners. GS_STUB_FAULT_NONE clears it. */
void gs_stub_set_fault(GsStub *stub, GsStubFault fault, int arg, const char *path_prefix);
/* Overrides the <uniqueid> reported by HTTPS /serverinfo (NULL restores GS_STUB_UNIQUE_ID). */
void gs_stub_set_https_unique_id(GsStub *stub, const char *unique_id);

/* Marks a client certificate (SHA-256 of its DER, 64 hex chars, either case) as already paired. */
void gs_stub_add_paired_client_fp(GsStub *stub, const char *cert_sha256_hex);
bool gs_stub_client_is_paired(const GsStub *stub, const char *cert_sha256_hex);
size_t gs_stub_paired_count(const GsStub *stub);

/* SHA-256 (lowercase hex) of the certificate sent as <plaincert> and served on HTTPS, and of the
 * other certificate GS_STUB_FAULT_HTTPS_CERT_DIFFERS serves instead. */
void gs_stub_server_cert_fp(const GsStub *stub, char out_hex[65]);
void gs_stub_other_cert_fp(const GsStub *stub, char out_hex[65]);

/* ---- what the client did ---- */
/* Requests received on path (e.g. "/pair") over HTTP or HTTPS. */
uint32_t gs_stub_request_count(const GsStub *stub, const char *path, bool https);
/* HTTPS requests that got as far as being parsed as HTTP (a client that aborts the TLS handshake
 * adds nothing here). */
uint32_t gs_stub_https_requests_parsed(const GsStub *stub);
uint32_t gs_stub_tls_handshakes(const GsStub *stub);
uint32_t gs_stub_unpair_count(const GsStub *stub);
/* Requests the stub refused as not protocol-conformant (missing uniqueid, bad launch parameters...). */
uint32_t gs_stub_bad_requests(const GsStub *stub);
/* URL-decoded devicename of the last getservercert. */
bool gs_stub_last_device_name(const GsStub *stub, char *out, size_t cap);
/* Value of the Host header received on the last request. */
bool gs_stub_last_host_header(const GsStub *stub, char *out, size_t cap);

typedef struct GsStubLaunch {
    uint32_t count;            /* accepted /launch and /resume requests so far */
    bool resume;               /* the last one was /resume */
    char raw_query[1536];      /* the query string exactly as received */
    char tail[256];            /* whatever followed "&gcpersist=0" (the client's extra_query) */
    uint32_t app_id;
    uint32_t width, height, fps;
    char rikey[40];            /* as sent (32 lowercase hex expected) */
    char rikeyid[16];          /* as sent: signed decimal text */
    int32_t rikeyid_value;
    uint32_t surround_audio_info;
} GsStubLaunch;
/* Copies the last accepted launch / resume; false when there was none. */
bool gs_stub_last_launch(const GsStub *stub, GsStubLaunch *out);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ML_GS_HOST_STUB_H */
