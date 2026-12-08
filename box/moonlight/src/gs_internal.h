/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Private pieces of the GameStream client (gs_identity.c, gs_xml.c, gs_http.c, gamestream.c).
 * Not part of the adapter's public surface; tests include it to check the pure helpers.
 */
#ifndef LUME_ML_GS_INTERNAL_H
#define LUME_ML_GS_INTERNAL_H

#include "lume_ml_gamestream.h"

#include <openssl/evp.h>
#include <openssl/x509.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GS_CLIENT_UNIQUE_ID "0123456789ABCDEF"
#define GS_PEM_MAX 6144u              /* a PEM-encoded certificate of at most LUME_ML_GS_MAX_CERT_DER bytes */
#define GS_HTTP_HEADER_MAX 16384u
#define GS_HTTP_BODY_MAX (1024u * 1024u)
#define GS_AES_KEY_BYTES 16u
#define GS_SALT_BYTES 16u

/* ---- identity (gs_identity.c) ---- */
struct LumeMlGsIdentity {
    EVP_PKEY *key;
    X509 *cert;
    char cert_pem[GS_PEM_MAX];     /* canonical PEM of cert, NUL-terminated */
    size_t cert_pem_len;
    uint8_t cert_der[LUME_ML_GS_MAX_CERT_DER];
    size_t cert_der_len;
    char fp_hex[LUME_ML_SHA256_HEX_LEN + 1u];
};

/* ---- XML and URL helpers (gs_xml.c); every byte they see comes from the host ---- */

/* Checks that the document is `<root status_code="NNN" ...> ... </root>` and returns NNN. */
int gs_xml_root_status(const char *xml, size_t len, int *status_code);

/* Raw (not entity-decoded) content of the first <tag>...</tag> or <tag/>. 0 found (*content may
 * be empty), -ENOENT absent, -EBADMSG unterminated. */
int gs_xml_raw(const char *xml, size_t len, const char *tag, const char **content, size_t *content_len);

/* Entity-decoded text of the first <tag>. Decodes &amp; &lt; &gt; &quot; &apos; &#N; &#xN; (ASCII
 * 0x20..0x7e only). 0 found, -ENOENT absent, -EBADMSG bad entity / control character / raw '<' /
 * invalid UTF-8, -EOVERFLOW does not fit in cap (a NUL is always added). */
int gs_xml_text(const char *xml, size_t len, const char *tag, char *out, size_t cap);

/* Next <tag>...</tag> block at or after *cursor; advances *cursor past it. 0 found, -ENOENT none,
 * -EBADMSG unterminated. */
int gs_xml_next_block(const char *xml, size_t len, const char *tag, size_t *cursor,
                      const char **inner, size_t *inner_len);

/* Strict decimal: digits only, no sign or spaces, fits uint32_t. */
int gs_parse_u32(const char *s, uint32_t *out);

/* Percent-encodes everything but A-Za-z0-9-._~ . Returns the length or -ENOBUFS. */
int gs_url_encode(const char *in, char *out, size_t cap);

/* ---- HTTP(S) client (gs_http.c) ---- */
typedef struct GsHttpRequest {
    const LumeMlGsHost *host;
    bool https;
    const char *target;            /* path and query, starts with '/' */
    const LumeMlGsIdentity *id;    /* https: client certificate and key */
    const char *pin_fp;            /* https: expected SHA-256 of the host certificate DER, lowercase hex */
    uint32_t timeout_ms;           /* connect + TLS + send + response; 0 = host timeout / default */
    uint32_t response_wait_ms;     /* nonzero: once the request is sent, wait this long for the answer */
    const volatile int *cancel;    /* may be NULL */
} GsHttpRequest;

typedef struct GsHttpResponse {
    int http_status;
    char *body;                    /* malloc'ed, NUL-terminated */
    size_t body_len;
    uint8_t cert_der[LUME_ML_GS_MAX_CERT_DER]; /* https: the certificate that matched the pin */
    size_t cert_der_len;
    char peer_ip[LUME_ML_GS_IP_MAX];           /* numeric peer IP connected to, empty if unknown */
} GsHttpResponse;

/* One GET over a fresh connection. Errors: -EINVAL, -ECONNREFUSED (cannot connect), -ETIMEDOUT,
 * -ECANCELED, -EPERM (certificate does not match the pin; nothing was sent), -EACCES (the host
 * rejected our client certificate at TLS level), -EPROTO (other TLS failure), -EBADMSG (malformed
 * HTTP, oversized body, chunked encoding), -ECONNRESET. */
int gs_http_get(const GsHttpRequest *rq, GsHttpResponse *out);
void gs_http_response_free(GsHttpResponse *r);

/* Host argument checks shared by the entry points; resolves the 0 defaults. */
int gs_host_resolve(const LumeMlGsHost *host, uint16_t *http_port, uint16_t *https_port, uint32_t *timeout_ms);

/* ---- pairing crypto (gamestream.c) ---- */
/* aes_key = SHA256(salt || pin as 4 ASCII bytes)[0..16) */
void gs_derive_aes_key(const uint8_t salt[GS_SALT_BYTES], const char pin[LUME_ML_PIN_LEN],
                       uint8_t key[GS_AES_KEY_BYTES]);
/* AES-128-ECB without padding; len must be a multiple of 16. 0 or -EIO / -EINVAL. */
int gs_aes128_ecb(const uint8_t key[GS_AES_KEY_BYTES], const uint8_t *in, size_t len, uint8_t *out, bool encrypt);

#endif /* LUME_ML_GS_INTERNAL_H */
