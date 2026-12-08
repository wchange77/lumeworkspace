/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * GameStream (NVHTTP) client: pairing, /serverinfo, /applist, /launch and /resume against
 * Sunshine and Apollo hosts. Follows moonlight-qt's NvPairingManager / NvHTTP; the wire format
 * is in include/lume_ml_gamestream.h and docs in box/moonlight/README.md.
 */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "gs_internal.h"
#include "ml_internal.h"

#include <openssl/asn1.h>
#include <openssl/err.h>
#include <openssl/pem.h>

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>

#define CHALLENGE_BYTES 16u
#define SECRET_BYTES 16u
#define SIG_MAX 512u
#define SERVER_CERT_SIG_MAX 1024u
#define UNPAIR_TIMEOUT_MS 3000u
#define DEFAULT_APP_TITLE "Desktop"

/* ---- crypto helpers ---- */

void gs_derive_aes_key(const uint8_t salt[GS_SALT_BYTES], const char pin[LUME_ML_PIN_LEN],
                       uint8_t key[GS_AES_KEY_BYTES]) {
    uint8_t material[GS_SALT_BYTES + LUME_ML_PIN_LEN];
    uint8_t digest[LUME_ML_SHA256_BYTES];
    memcpy(material, salt, GS_SALT_BYTES);
    memcpy(material + GS_SALT_BYTES, pin, LUME_ML_PIN_LEN);
    lume_ml_sha256(material, sizeof(material), digest);
    memcpy(key, digest, GS_AES_KEY_BYTES);
    lume_ml_secure_zero(material, sizeof(material));
    lume_ml_secure_zero(digest, sizeof(digest));
}

int gs_aes128_ecb(const uint8_t key[GS_AES_KEY_BYTES], const uint8_t *in, size_t len, uint8_t *out, bool encrypt) {
    if (!key || !in || !out || len == 0u || (len % 16u) != 0u || len > 1024u) return -EINVAL;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return -ENOMEM;
    int outl = 0, finl = 0, rc = -EIO;
    if (EVP_CipherInit_ex(ctx, EVP_aes_128_ecb(), NULL, key, NULL, encrypt ? 1 : 0) == 1 &&
        EVP_CIPHER_CTX_set_padding(ctx, 0) == 1 &&
        EVP_CipherUpdate(ctx, out, &outl, in, (int)len) == 1 &&
        EVP_CipherFinal_ex(ctx, out + outl, &finl) == 1 &&
        (size_t)(outl + finl) == len) {
        rc = 0;
    }
    EVP_CIPHER_CTX_free(ctx);
    ERR_clear_error();
    return rc;
}

/* RSASSA-PKCS1-v1_5 with SHA-256. */
static int rsa_sign(EVP_PKEY *key, const uint8_t *msg, size_t len, uint8_t *sig, size_t cap, size_t *sig_len) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return -ENOMEM;
    int rc = -EIO;
    size_t n = cap;
    if (EVP_DigestSignInit(ctx, NULL, EVP_sha256(), NULL, key) == 1 &&
        EVP_DigestSign(ctx, sig, &n, msg, len) == 1) {
        *sig_len = n;
        rc = 0;
    }
    EVP_MD_CTX_free(ctx);
    ERR_clear_error();
    return rc;
}

/* 0 valid, -EBADMSG invalid, other negative = local failure. */
static int rsa_verify(EVP_PKEY *key, const uint8_t *msg, size_t len, const uint8_t *sig, size_t sig_len) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    if (!ctx) return -ENOMEM;
    int rc = -EIO;
    if (EVP_DigestVerifyInit(ctx, NULL, EVP_sha256(), NULL, key) == 1) {
        rc = EVP_DigestVerify(ctx, sig, sig_len, msg, len) == 1 ? 0 : -EBADMSG;
    }
    EVP_MD_CTX_free(ctx);
    ERR_clear_error();
    return rc;
}

static int cert_signature(X509 *cert, const uint8_t **sig, size_t *len) {
    const ASN1_BIT_STRING *bits = NULL;
    X509_get0_signature(&bits, NULL, cert);
    if (!bits) return -EIO;
    int n = ASN1_STRING_length(bits);
    const unsigned char *d = ASN1_STRING_get0_data(bits);
    if (!d || n <= 0) return -EIO;
    *sig = d;
    *len = (size_t)n;
    return 0;
}

/* ---- requests ---- */

static bool is_canceled(const volatile int *flag) {
    return flag && __atomic_load_n(flag, __ATOMIC_ACQUIRE) != 0;
}

static int new_uuid_hex(char out[33]) {
    uint8_t rnd[16];
    if (lume_ml_random_bytes(rnd, sizeof(rnd)) != 0) return -EIO;
    lume_ml_hex_encode(rnd, sizeof(rnd), out);
    return 0;
}

static int check_fp(const char *fp_in, char fp_out[LUME_ML_SHA256_HEX_LEN + 1u]) {
    if (!fp_in || strlen(fp_in) != LUME_ML_SHA256_HEX_LEN) return -EINVAL;
    for (size_t i = 0u; i < LUME_ML_SHA256_HEX_LEN; i++) {
        char c = fp_in[i];
        if (c >= 'A' && c <= 'F') c = (char)(c - 'A' + 'a');
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return -EINVAL;
        fp_out[i] = c;
    }
    fp_out[LUME_ML_SHA256_HEX_LEN] = '\0';
    return 0;
}

/* One request to /<path>?uniqueid&uuid<extra>; maps the HTTP and XML status to an errno.
 * extra may carry secrets (the remote-input key): the assembled target is wiped before return. */
static int xml_call(const LumeMlGsHost *host, bool https, const LumeMlGsIdentity *id, const char *pin_fp,
                    const char *path, const char *extra, uint32_t response_wait_ms,
                    const volatile int *cancel, GsHttpResponse *resp) {
    char uuid[33];
    if (new_uuid_hex(uuid) != 0) return -EIO;
    size_t cap = strlen(path) + strlen(extra) + 96u;
    char *target = malloc(cap);
    if (!target) return -ENOMEM;
    int n = snprintf(target, cap, "/%s?uniqueid=" GS_CLIENT_UNIQUE_ID "&uuid=%s%s", path, uuid, extra);
    if (n <= 0 || (size_t)n >= cap) {
        free(target);
        return -EIO;
    }
    GsHttpRequest rq;
    memset(&rq, 0, sizeof(rq));
    rq.host = host;
    rq.https = https;
    rq.target = target;
    rq.id = id;
    rq.pin_fp = pin_fp;
    rq.response_wait_ms = response_wait_ms;
    rq.cancel = cancel;
    int rc = gs_http_get(&rq, resp);
    lume_ml_secure_zero(target, cap);
    free(target);
    if (rc != 0) return rc;

    int status = 0;
    if (resp->http_status == 401) rc = -EACCES;
    else if (resp->http_status != 200) rc = -EPROTO;
    else if (gs_xml_root_status(resp->body, resp->body_len, &status) != 0) rc = -EBADMSG;
    else if (status == 401) rc = -EACCES;
    else if (status != 200) rc = -EPROTO;
    if (rc != 0) gs_http_response_free(resp);
    return rc;
}

static void best_effort_unpair(const LumeMlGsHost *host) {
    LumeMlGsHost h = *host;
    uint32_t t = host->timeout_ms ? host->timeout_ms : LUME_ML_GS_DEFAULT_TIMEOUT_MS;
    h.timeout_ms = t < UNPAIR_TIMEOUT_MS ? t : UNPAIR_TIMEOUT_MS;
    GsHttpResponse resp;
    memset(&resp, 0, sizeof(resp));
    if (xml_call(&h, false, NULL, NULL, "unpair", "", 0u, NULL, &resp) == 0) gs_http_response_free(&resp);
}

/* ---- serverinfo ---- */

static int copy_small(const char *xml, size_t len, const char *tag, char *out, size_t cap, bool required) {
    int rc = gs_xml_text(xml, len, tag, out, cap);
    if (rc == -ENOENT) {
        out[0] = '\0';
        return required ? -EBADMSG : 0;
    }
    return rc == 0 ? 0 : -EBADMSG;
}

static int opt_u32(const char *xml, size_t len, const char *tag, uint32_t *out) {
    char t[16];
    *out = 0u;
    int rc = gs_xml_text(xml, len, tag, t, sizeof(t));
    if (rc == -ENOENT) return 0;
    if (rc != 0 || gs_parse_u32(t, out) != 0) return -EBADMSG;
    return 0;
}

static int parse_serverinfo(const GsHttpResponse *r, LumeMlGsServerInfo *out) {
    memset(out, 0, sizeof(*out));
    const char *x = r->body;
    size_t n = r->body_len;
    char id[LUME_ML_HOST_ID_MAX + 2u];
    if (copy_small(x, n, "uniqueid", id, sizeof(id), true) != 0 || !lume_ml_valid_host_id(id)) return -EBADMSG;
    memcpy(out->unique_id, id, strlen(id) + 1u);

    char host[512];
    int rc = gs_xml_text(x, n, "hostname", host, sizeof(host));
    if (rc == -ENOENT) host[0] = '\0';
    else if (rc != 0) return -EBADMSG;
    size_t hl = strlen(host);
    if (hl > LUME_ML_GS_HOSTNAME_MAX) {
        hl = LUME_ML_GS_HOSTNAME_MAX;
        while (hl > 0u && !lume_ml_is_valid_utf8(host, hl)) hl--; /* do not cut a multi-byte character */
    }
    memcpy(out->hostname, host, hl);
    out->hostname[hl] = '\0';

    if (copy_small(x, n, "appversion", out->app_version, sizeof(out->app_version), true) != 0 ||
        out->app_version[0] == '\0') {
        return -EBADMSG;
    }
    for (const char *p = out->app_version; *p; p++) {
        if (!((*p >= '0' && *p <= '9') || *p == '.' || *p == '-')) return -EBADMSG;
    }
    if (copy_small(x, n, "GfeVersion", out->gfe_version, sizeof(out->gfe_version), false) != 0) return -EBADMSG;

    uint32_t port = 0u, pair = 0u;
    if (opt_u32(x, n, "ServerCodecModeSupport", &out->codec_mode_support) != 0 ||
        opt_u32(x, n, "currentgame", &out->current_game) != 0 ||
        opt_u32(x, n, "HttpsPort", &port) != 0 || port > 65535u ||
        opt_u32(x, n, "PairStatus", &pair) != 0) {
        return -EBADMSG;
    }
    out->https_port = (uint16_t)port;
    out->paired = (pair == 1u);

    char state[64];
    rc = gs_xml_text(x, n, "state", state, sizeof(state));
    if (rc == 0) {
        size_t sl = strlen(state);
        out->busy = sl >= 5u && strcmp(state + sl - 5u, "_BUSY") == 0;
    } else if (rc != -ENOENT) {
        return -EBADMSG;
    }
    return 0;
}

static unsigned app_version_major(const char *v) {
    unsigned m = 0u;
    for (; *v >= '0' && *v <= '9'; v++) {
        m = m * 10u + (unsigned)(*v - '0');
        if (m > 1000u) break;
    }
    return m;
}

int lume_ml_gs_serverinfo(const LumeMlGsHost *host, const LumeMlGsIdentity *id,
                          const char *expected_server_fp, LumeMlGsServerInfo *out) {
    char fp[LUME_ML_SHA256_HEX_LEN + 1u];
    if (!host || !id || !out || check_fp(expected_server_fp, fp) != 0 || gs_host_resolve(host, NULL, NULL, NULL) != 0) {
        return -EINVAL;
    }
    GsHttpResponse resp;
    memset(&resp, 0, sizeof(resp));
    int rc = xml_call(host, true, id, fp, "serverinfo", "", 0u, NULL, &resp);
    if (rc != 0) return rc;
    rc = parse_serverinfo(&resp, out);
    if (rc == 0) {
        memcpy(out->server_cert_der, resp.cert_der, resp.cert_der_len);
        out->server_cert_der_len = resp.cert_der_len;
        snprintf(out->resolved_ip, sizeof(out->resolved_ip), "%s", resp.peer_ip);
    }
    gs_http_response_free(&resp);
    return rc;
}

/* ---- applist ---- */

int lume_ml_gs_find_app(const LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *expected_server_fp,
                        const char *title, uint32_t *app_id_out) {
    char fp[LUME_ML_SHA256_HEX_LEN + 1u];
    if (!host || !id || !app_id_out || check_fp(expected_server_fp, fp) != 0 ||
        gs_host_resolve(host, NULL, NULL, NULL) != 0) {
        return -EINVAL;
    }
    if (!title) title = DEFAULT_APP_TITLE;
    size_t tl = strlen(title);
    if (tl == 0u || tl >= LUME_ML_GS_APP_TITLE_MAX) return -EINVAL;

    GsHttpResponse resp;
    memset(&resp, 0, sizeof(resp));
    int rc = xml_call(host, true, id, fp, "applist", "", 0u, NULL, &resp);
    if (rc != 0) return rc;

    rc = -ENOENT;
    size_t cursor = 0u;
    for (;;) {
        const char *blk;
        size_t blk_len;
        int brc = gs_xml_next_block(resp.body, resp.body_len, "App", &cursor, &blk, &blk_len);
        if (brc == -ENOENT) break;
        if (brc != 0) {
            rc = -EBADMSG;
            break;
        }
        char t[LUME_ML_GS_APP_TITLE_MAX * 2u];
        if (gs_xml_text(blk, blk_len, "AppTitle", t, sizeof(t)) != 0) continue; /* odd title: cannot match */
        if (strcmp(t, title) != 0) continue;
        char idtxt[16];
        uint32_t app_id;
        if (gs_xml_text(blk, blk_len, "ID", idtxt, sizeof(idtxt)) != 0 || gs_parse_u32(idtxt, &app_id) != 0) {
            rc = -EBADMSG;
        } else {
            *app_id_out = app_id;
            rc = 0;
        }
        break;
    }
    gs_http_response_free(&resp);
    return rc;
}

/* ---- launch / resume ---- */

static bool extra_query_ok(const char *q) {
    if (!q || q[0] == '\0') return true;
    size_t n = strnlen(q, LUME_ML_GS_QUERY_EXTRA_MAX + 1u);
    if (n > LUME_ML_GS_QUERY_EXTRA_MAX || q[0] != '&') return false;
    for (size_t i = 0u; i < n; i++) {
        char c = q[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                  c == '&' || c == '=' || c == '%' || c == '.' || c == '_' || c == '~' || c == '-' ||
                  c == '+' || c == ',' || c == ':' || c == '@';
        if (!ok) return false;
    }
    return true;
}

static bool rtsp_url_ok(const char *u) {
    size_t n = strlen(u);
    if (n == 0u) return true;
    if (n >= LUME_ML_GS_RTSP_URL_MAX) return false;
    if (strncmp(u, "rtsp://", 7) != 0 && strncmp(u, "rtspenc://", 10) != 0) return false;
    for (size_t i = 0u; i < n; i++) {
        if ((unsigned char)u[i] <= 0x20u || (unsigned char)u[i] >= 0x7Fu) return false;
    }
    return true;
}

int lume_ml_gs_launch(const LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *expected_server_fp,
                      const LumeMlGsLaunchRequest *req, LumeMlGsLaunchResult *out) {
    char fp[LUME_ML_SHA256_HEX_LEN + 1u];
    if (!host || !id || !req || !out || check_fp(expected_server_fp, fp) != 0 ||
        gs_host_resolve(host, NULL, NULL, NULL) != 0) {
        return -EINVAL;
    }
    if (req->width == 0u || req->height == 0u || req->fps == 0u ||
        req->width > 16384u || req->height > 16384u || req->fps > 1000u || !extra_query_ok(req->extra_query)) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));
    if (is_canceled(req->cancel_flag)) return -ECANCELED;

    char key_hex[2u * sizeof(req->ri_key) + 1u];
    lume_ml_hex_encode(req->ri_key, sizeof(req->ri_key), key_hex);
    /* moonlight-qt prints the key id as a signed int; the IV is rebuilt from it on the host. */
    long long key_id = (req->ri_key_id >= 0x80000000u) ? (long long)req->ri_key_id - 4294967296ll
                                                        : (long long)req->ri_key_id;
    char extra[LUME_ML_GS_QUERY_EXTRA_MAX + 320u];
    int n = snprintf(extra, sizeof(extra),
                     "&appid=%u&mode=%ux%ux%u&additionalStates=1&sops=0&rikey=%s&rikeyid=%lld"
                     "&localAudioPlayMode=0&surroundAudioInfo=%u&remoteControllersBitmap=0&gcmap=0&gcpersist=0%s",
                     (unsigned)req->app_id, (unsigned)req->width, (unsigned)req->height, (unsigned)req->fps,
                     key_hex, key_id,
                     (unsigned)(req->surround_audio_info ? req->surround_audio_info : LUME_ML_GS_SURROUND_INFO_STEREO),
                     req->extra_query ? req->extra_query : "");
    lume_ml_secure_zero(key_hex, sizeof(key_hex));
    if (n <= 0 || (size_t)n >= sizeof(extra)) {
        lume_ml_secure_zero(extra, sizeof(extra));
        return -EINVAL;
    }

    GsHttpResponse resp;
    memset(&resp, 0, sizeof(resp));
    int rc = xml_call(host, true, id, fp, req->resume ? "resume" : "launch", extra, 0u, req->cancel_flag, &resp);
    lume_ml_secure_zero(extra, sizeof(extra));
    if (rc != 0) return rc;

    char flag[16];
    uint32_t started = 0u;
    if (gs_xml_text(resp.body, resp.body_len, req->resume ? "resume" : "gamesession", flag, sizeof(flag)) != 0 ||
        gs_parse_u32(flag, &started) != 0 || started == 0u) {
        gs_http_response_free(&resp);
        return -EPROTO;
    }
    char url[LUME_ML_GS_RTSP_URL_MAX + 8u];
    int urc = gs_xml_text(resp.body, resp.body_len, "sessionUrl0", url, sizeof(url));
    if (urc == -ENOENT) {
        url[0] = '\0';
    } else if (urc != 0 || !rtsp_url_ok(url)) {
        gs_http_response_free(&resp);
        return -EBADMSG;
    }
    memcpy(out->rtsp_session_url, url, strlen(url) + 1u);
    gs_http_response_free(&resp);
    return 0;
}

/* ---- pairing ---- */

/* Everything pairing keeps between steps, on the heap and zeroed (secrets included) at the end. */
typedef struct PairState {
    uint8_t salt[GS_SALT_BYTES];
    uint8_t aes_key[GS_AES_KEY_BYTES];
    uint8_t client_challenge[CHALLENGE_BYTES];
    uint8_t client_secret[SECRET_BYTES];
    uint8_t server_challenge[CHALLENGE_BYTES];
    uint8_t server_secret[SECRET_BYTES];
    uint8_t server_hash[LUME_ML_SHA256_BYTES];
    uint8_t chal_resp[3u * CHALLENGE_BYTES];
    uint8_t secret_blob[SECRET_BYTES + SIG_MAX];
    uint8_t pem[GS_PEM_MAX];
    uint8_t server_der[LUME_ML_GS_MAX_CERT_DER];
    uint8_t msg[CHALLENGE_BYTES + SERVER_CERT_SIG_MAX + SECRET_BYTES];
    char salt_hex[2u * GS_SALT_BYTES + 1u];
    char name_enc[3u * 64u + 1u];
    char hex[2u * (SECRET_BYTES + SIG_MAX) + 1u];
    char server_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    LumeMlGsServerInfo info;
} PairState;

static int get_paired(const GsHttpResponse *r) {
    char t[8];
    if (gs_xml_text(r->body, r->body_len, "paired", t, sizeof(t)) != 0) return -EBADMSG;
    return strcmp(t, "1") == 0 ? 1 : 0;
}

/* Decodes the hex text of <tag>; returns the byte count, -ENOENT when absent or empty,
 * -EBADMSG when it is not hex or does not fit. */
static ssize_t get_hex(const GsHttpResponse *r, const char *tag, uint8_t *out, size_t cap) {
    const char *raw;
    size_t raw_len;
    int rc = gs_xml_raw(r->body, r->body_len, tag, &raw, &raw_len);
    if (rc == -ENOENT || (rc == 0 && raw_len == 0u)) return -ENOENT;
    if (rc != 0 || (raw_len % 2u) != 0u || raw_len / 2u > cap) return -EBADMSG;
    if (lume_ml_hex_decode(raw, raw_len, out, cap) != 0) return -EBADMSG;
    return (ssize_t)(raw_len / 2u);
}

static int pair_step(const LumeMlGsHost *host, const char *extra, uint32_t wait_ms,
                     const volatile int *cancel, GsHttpResponse *resp) {
    return xml_call(host, false, NULL, NULL, "pair", extra, wait_ms, cancel, resp);
}

/* SHA256(first || sig || last) into digest; first and last are 16 bytes, sig is a certificate signature. */
static int challenge_hash(PairState *st, const uint8_t *first, const uint8_t *sig, size_t sig_len,
                          const uint8_t *last, uint8_t digest[LUME_ML_SHA256_BYTES]) {
    if (sig_len > SERVER_CERT_SIG_MAX) return -EBADMSG;
    size_t m = 0u;
    memcpy(st->msg + m, first, CHALLENGE_BYTES);
    m += CHALLENGE_BYTES;
    memcpy(st->msg + m, sig, sig_len);
    m += sig_len;
    memcpy(st->msg + m, last, SECRET_BYTES);
    m += SECRET_BYTES;
    lume_ml_sha256(st->msg, m, digest);
    lume_ml_secure_zero(st->msg, m);
    return 0;
}

static int do_pair(LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *pin, const char *device_name,
                   uint32_t pin_wait_ms, const volatile int *cancel, LumeMlTrustStore *store,
                   LumeMlGsPairResult *out, bool *started) {
    const size_t extra_cap = 2u * GS_PEM_MAX + 1024u;
    PairState *st = calloc(1u, sizeof(*st));
    char *extra = malloc(extra_cap);
    X509 *server_cert = NULL;
    EVP_PKEY *server_key = NULL; /* borrowed from server_cert */
    const uint8_t *server_sig = NULL, *client_sig = NULL;
    size_t server_sig_len = 0u, client_sig_len = 0u;
    uint8_t digest[LUME_ML_SHA256_BYTES];
    uint8_t enc[LUME_ML_SHA256_BYTES];
    GsHttpResponse resp;
    memset(&resp, 0, sizeof(resp));
    int rc = -EIO;
    if (!st || !extra) {
        rc = -ENOMEM;
        goto done;
    }

    /* 0. The host's identity card: unauthenticated, only used to decide whether to go on and to
     * learn the advertised HTTPS port when the caller left it at 0. Its unique_id and hostname
     * are discarded and re-read over cert-pinned HTTPS in step 6b. */
    rc = xml_call(host, false, NULL, NULL, "serverinfo", "", 0u, cancel, &resp);
    if (rc != 0) goto done;
    if (host->connect_ip[0] == '\0' && resp.peer_ip[0] != '\0') {
        snprintf(host->connect_ip, sizeof(host->connect_ip), "%s", resp.peer_ip);
    }
    rc = parse_serverinfo(&resp, &st->info);
    gs_http_response_free(&resp);
    if (rc != 0) goto done;
    if (app_version_major(st->info.app_version) < 7u) {
        rc = -EPROTO; /* GFE 6 and older pair with SHA-1; Sunshine and Apollo never do */
        goto done;
    }
    uint16_t advertised_https_port = st->info.https_port;
    memset(&st->info, 0, sizeof(st->info));
    if (gs_url_encode(device_name, st->name_enc, sizeof(st->name_enc)) < 0) {
        rc = -EINVAL;
        goto done;
    }

    /* 1. Salt and client certificate; the host answers when its user has typed the PIN. */
    *started = true;
    if (lume_ml_random_bytes(st->salt, sizeof(st->salt)) != 0 ||
        lume_ml_random_bytes(st->client_challenge, sizeof(st->client_challenge)) != 0 ||
        lume_ml_random_bytes(st->client_secret, sizeof(st->client_secret)) != 0) {
        rc = -EIO;
        goto done;
    }
    gs_derive_aes_key(st->salt, pin, st->aes_key);
    lume_ml_hex_encode(st->salt, sizeof(st->salt), st->salt_hex);
    int n = snprintf(extra, extra_cap, "&devicename=%s&updateState=1&phrase=getservercert&salt=%s&clientcert=",
                     st->name_enc, st->salt_hex);
    if (n <= 0 || (size_t)n + 2u * id->cert_pem_len + 1u > extra_cap) {
        rc = -EIO;
        goto done;
    }
    lume_ml_hex_encode((const uint8_t *)id->cert_pem, id->cert_pem_len, extra + n);
    rc = pair_step(host, extra, pin_wait_ms ? pin_wait_ms : LUME_ML_GS_DEFAULT_PIN_WAIT_MS, cancel, &resp);
    if (rc != 0) goto done;

    ssize_t pem_len = get_hex(&resp, "plaincert", st->pem, sizeof(st->pem));
    int paired = get_paired(&resp);
    gs_http_response_free(&resp);
    if (pem_len == -ENOENT) {
        rc = paired < 0 ? -EBADMSG : -EBUSY; /* no certificate: another pairing is in progress */
        goto done;
    }
    if (pem_len < 0 || paired < 0) {
        rc = -EBADMSG;
        goto done;
    }
    if (paired != 1) {
        rc = -EACCES;
        goto done;
    }
    BIO *pem_bio = BIO_new_mem_buf(st->pem, (int)pem_len);
    server_cert = pem_bio ? PEM_read_bio_X509(pem_bio, NULL, NULL, NULL) : NULL;
    BIO_free(pem_bio);
    ERR_clear_error();
    if (!server_cert) {
        rc = -EBADMSG;
        goto done;
    }
    server_key = X509_get0_pubkey(server_cert);
    unsigned char *dp = st->server_der;
    int der_len = i2d_X509(server_cert, NULL);
    if (!server_key || EVP_PKEY_get_base_id(server_key) != EVP_PKEY_RSA || EVP_PKEY_get_bits(server_key) < 2048 ||
        der_len <= 0 || (size_t)der_len > sizeof(st->server_der) || i2d_X509(server_cert, &dp) != der_len ||
        cert_signature(server_cert, &server_sig, &server_sig_len) != 0 || server_sig_len > SERVER_CERT_SIG_MAX ||
        cert_signature(id->cert, &client_sig, &client_sig_len) != 0 || client_sig_len > SERVER_CERT_SIG_MAX ||
        lume_ml_cert_fingerprint_hex(st->server_der, (size_t)der_len, st->server_fp) != 0) {
        rc = -EBADMSG;
        goto done;
    }

    /* 2. Encrypted client challenge; the host proves it knows the PIN by answering under the same key. */
    if (gs_aes128_ecb(st->aes_key, st->client_challenge, CHALLENGE_BYTES, enc, true) != 0) {
        rc = -EIO;
        goto done;
    }
    lume_ml_hex_encode(enc, CHALLENGE_BYTES, st->hex);
    snprintf(extra, extra_cap, "&updateState=1&clientchallenge=%s", st->hex);
    rc = pair_step(host, extra, 0u, cancel, &resp);
    if (rc != 0) goto done;
    ssize_t cr_len = get_hex(&resp, "challengeresponse", st->chal_resp, sizeof(st->chal_resp));
    paired = get_paired(&resp);
    gs_http_response_free(&resp);
    if (paired < 0) {
        rc = -EBADMSG;
        goto done;
    }
    if (paired != 1) {
        rc = -EACCES; /* the host dropped the pairing session */
        goto done;
    }
    if (cr_len != (ssize_t)sizeof(st->chal_resp)) {
        rc = -EBADMSG;
        goto done;
    }
    uint8_t dec[3u * CHALLENGE_BYTES];
    if (gs_aes128_ecb(st->aes_key, st->chal_resp, sizeof(dec), dec, false) != 0) {
        rc = -EIO;
        goto done;
    }
    memcpy(st->server_hash, dec, LUME_ML_SHA256_BYTES);
    memcpy(st->server_challenge, dec + LUME_ML_SHA256_BYTES, CHALLENGE_BYTES);
    lume_ml_secure_zero(dec, sizeof(dec));

    /* 3. Our answer: SHA256(server challenge || our certificate's signature || our secret). */
    rc = challenge_hash(st, st->server_challenge, client_sig, client_sig_len, st->client_secret, digest);
    if (rc != 0) goto done;
    if (gs_aes128_ecb(st->aes_key, digest, sizeof(digest), enc, true) != 0) {
        rc = -EIO;
        goto done;
    }
    lume_ml_hex_encode(enc, sizeof(enc), st->hex);
    snprintf(extra, extra_cap, "&updateState=1&serverchallengeresp=%s", st->hex);
    rc = pair_step(host, extra, 0u, cancel, &resp);
    if (rc != 0) goto done;
    ssize_t sb_len = get_hex(&resp, "pairingsecret", st->secret_blob, sizeof(st->secret_blob));
    paired = get_paired(&resp);
    gs_http_response_free(&resp);
    if (paired < 0) {
        rc = -EBADMSG;
        goto done;
    }
    if (paired != 1) {
        rc = -EACCES;
        goto done;
    }
    if (sb_len < (ssize_t)SECRET_BYTES + 1) {
        rc = -EBADMSG;
        goto done;
    }
    memcpy(st->server_secret, st->secret_blob, SECRET_BYTES);

    /* 4. The host's signature first (a forged one means we are talking to somebody else), then the
     * PIN check: only a host that typed the same PIN derives the same hash. */
    if (rsa_verify(server_key, st->server_secret, SECRET_BYTES, st->secret_blob + SECRET_BYTES,
                   (size_t)sb_len - SECRET_BYTES) != 0) {
        rc = -EBADMSG;
        goto done;
    }
    rc = challenge_hash(st, st->client_challenge, server_sig, server_sig_len, st->server_secret, digest);
    if (rc != 0) goto done;
    if (!lume_ml_consttime_eq(digest, st->server_hash, sizeof(digest))) {
        rc = -EACCES;
        goto done;
    }

    /* 5. Our proof of owning the client key. */
    {
        size_t sig_len = 0u;
        memcpy(st->secret_blob, st->client_secret, SECRET_BYTES);
        if (rsa_sign(id->key, st->client_secret, SECRET_BYTES, st->secret_blob + SECRET_BYTES, SIG_MAX, &sig_len) != 0) {
            rc = -EIO;
            goto done;
        }
        n = snprintf(extra, extra_cap, "&updateState=1&clientpairingsecret=");
        lume_ml_hex_encode(st->secret_blob, SECRET_BYTES + sig_len, extra + n);
    }
    rc = pair_step(host, extra, 0u, cancel, &resp);
    if (rc != 0) goto done;
    paired = get_paired(&resp);
    gs_http_response_free(&resp);
    if (paired != 1) {
        rc = paired < 0 ? -EBADMSG : -EACCES;
        goto done;
    }

    /* 6. First HTTPS request with our certificate; the host's certificate must be the one it handed
     * us in step 1. This is also the pin every later request uses. */
    LumeMlGsHost tls_host = *host;
    if (tls_host.https_port == 0u && advertised_https_port != 0u) tls_host.https_port = advertised_https_port; /* as moonlight-qt */
    rc = xml_call(&tls_host, true, id, st->server_fp, "pair", "&updateState=1&phrase=pairchallenge", 0u, cancel, &resp);
    if (rc != 0) {
        if (rc == -EPROTO) rc = -EACCES; /* handshake refused after a pin match: not paired */
        goto done;
    }
    paired = get_paired(&resp);
    gs_http_response_free(&resp);
    if (paired != 1) {
        rc = paired < 0 ? -EBADMSG : -EACCES;
        goto done;
    }

    /* 6b. Fetch /serverinfo over the cert-pinned HTTPS connection so the host_id (<uniqueid>)
     * and hostname written to the trust store are authenticated by the pinned TLS certificate. */
    rc = xml_call(&tls_host, true, id, st->server_fp, "serverinfo", "", 0u, cancel, &resp);
    if (rc != 0) goto done;
    rc = parse_serverinfo(&resp, &st->info);
    gs_http_response_free(&resp);
    if (rc != 0) goto done;
    if (!st->info.paired) {
        rc = -EACCES;
        goto done;
    }
    if (app_version_major(st->info.app_version) < 7u) {
        rc = -EPROTO;
        goto done;
    }

    /* 7. Remember the host. */
    LumeMlTrustedHost entry;
    memset(&entry, 0, sizeof(entry));
    snprintf(entry.host_id, sizeof(entry.host_id), "%s", st->info.unique_id);
    snprintf(entry.label, sizeof(entry.label), "%s", st->info.hostname);
    memcpy(entry.client_cert_fp, id->fp_hex, sizeof(entry.client_cert_fp));
    memcpy(entry.server_cert_fp, st->server_fp, sizeof(entry.server_cert_fp));
    entry.paired_epoch_sec = (uint64_t)time(NULL);
    if (lume_ml_trust_store_upsert(store, &entry) != 0) {
        rc = -EIO; /* the reason (permissions, symlink) is the store's; "cert_mismatch" would mislead */
        goto done;
    }

    memset(out, 0, sizeof(*out));
    memcpy(out->host_id, st->info.unique_id, sizeof(out->host_id));
    memcpy(out->hostname, st->info.hostname, sizeof(out->hostname));
    memcpy(out->server_cert_fp, st->server_fp, sizeof(out->server_cert_fp));
    rc = 0;

done:
    gs_http_response_free(&resp);
    X509_free(server_cert);
    lume_ml_secure_zero(digest, sizeof(digest));
    lume_ml_secure_zero(enc, sizeof(enc));
    free(extra);
    if (st) {
        lume_ml_secure_zero(st, sizeof(*st));
        free(st);
    }
    return rc;
}

int lume_ml_gs_pair(const LumeMlGsHost *host, const LumeMlGsIdentity *id, const char *pin, const char *device_name,
                    uint32_t pin_wait_ms, const volatile int *cancel_flag, LumeMlTrustStore *store,
                    LumeMlGsPairResult *out) {
    if (!host || !id || !store || !out || !lume_ml_valid_pin(pin) || !device_name || gs_host_resolve(host, NULL, NULL, NULL) != 0) {
        return -EINVAL;
    }
    size_t nl = strlen(device_name);
    if (nl == 0u || nl > 64u) return -EINVAL;
    for (size_t i = 0u; i < nl; i++) {
        if ((unsigned char)device_name[i] < 0x20u || device_name[i] == 0x7F) return -EINVAL;
    }
    if (is_canceled(cancel_flag)) return -ECANCELED;

    LumeMlGsHost pair_host = *host;
    bool started = false;
    int rc = do_pair(&pair_host, id, pin, device_name, pin_wait_ms, cancel_flag, store, out, &started);
    if (rc != 0) {
        /* Whatever the host half-did (a pending PIN request, a stored client certificate), ask it to
         * forget. Nothing to ask when we never reached it. */
        if (started && rc != -ECONNREFUSED) best_effort_unpair(&pair_host);
        memset(out, 0, sizeof(*out));
    }
    return rc;
}

const char *lume_ml_gs_strerror(int err) {
    if (err > 0) err = -err;
    switch (err) {
    case 0: return "ok";
    case -EACCES: return "wrong_pin_or_unpaired";
    case -EPERM: return "cert_mismatch";
    case -EBADMSG: return "bad_response";
    case -EBUSY: return "busy";
    case -ETIMEDOUT: return "timeout";
    case -ECONNREFUSED: return "unreachable";
    case -ECANCELED: return "canceled";
    case -EPROTO: return "host_refused";
    case -ENOENT: return "not_found";
    case -EINVAL: return "invalid_argument";
    default: return "error";
    }
}
