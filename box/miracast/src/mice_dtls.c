/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "mice_dtls.h"
#include "miracast_internal.h"

#include <errno.h>
#include <openssl/err.h>
#include <openssl/rsa.h>
#include <string.h>

#define DTLS_WRITE_MS 200

SSL_CTX *lume_mice_dtls_server(void) {
    SSL_CTX *ctx = SSL_CTX_new(DTLS_server_method());
    EVP_PKEY *key = EVP_RSA_gen(2048);
    X509 *cert = X509_new();
    bool ok = false;
    if (ctx && key && cert && SSL_CTX_set_min_proto_version(ctx, DTLS1_2_VERSION) == 1) {
        X509_NAME *subject = X509_get_subject_name(cert);
        /* This ephemeral credential only establishes a private channel for PIN proof. */
        ok = subject && X509_set_version(cert, 2) == 1 &&
             ASN1_INTEGER_set(X509_get_serialNumber(cert), 1) == 1 &&
             X509_gmtime_adj(X509_getm_notBefore(cert), -60) &&
             X509_gmtime_adj(X509_getm_notAfter(cert), 24 * 60 * 60) &&
             X509_NAME_add_entry_by_txt(subject, "CN", MBSTRING_ASC,
                                       (const unsigned char *)"LumeWorkspace Miracast", -1, -1, 0) == 1 &&
             X509_set_issuer_name(cert, subject) == 1 && X509_set_pubkey(cert, key) == 1 &&
             X509_sign(cert, key, EVP_sha256()) > 0 &&
             SSL_CTX_use_certificate(ctx, cert) == 1 &&
             SSL_CTX_use_PrivateKey(ctx, key) == 1;
    }
    X509_free(cert);
    EVP_PKEY_free(key);
    if (!ok) {
        SSL_CTX_free(ctx);
        return NULL;
    }
    SSL_CTX_set_session_cache_mode(ctx, SSL_SESS_CACHE_OFF);
    SSL_CTX_set_options(ctx, SSL_OP_NO_RENEGOTIATION | SSL_OP_NO_QUERY_MTU | SSL_OP_NO_TICKET);
    return ctx;
}

SSL *lume_mice_dtls_accept(SSL_CTX *ctx) {
    SSL *ssl = SSL_new(ctx);
    BIO *rx = BIO_new(BIO_s_dgram_mem());
    BIO *tx = BIO_new(BIO_s_dgram_mem());
    if (!ssl || !rx || !tx) {
        SSL_free(ssl);
        BIO_free(rx);
        BIO_free(tx);
        return NULL;
    }
    SSL_set_bio(ssl, rx, tx);
    SSL_set_accept_state(ssl);
    if (SSL_set_mtu(ssl, 1200u) <= 0) {
        SSL_free(ssl);
        return NULL;
    }
    return ssl;
}

static int push_datagram(SSL *ssl, const uint8_t *cipher, size_t len) {
    BIO *rx = SSL_get_rbio(ssl);
    size_t n;
    if (len == 0u || BIO_ctrl_pending(rx) != 0u ||
        !BIO_write_ex(rx, cipher, len, &n) || n != len) {
        return -EBADMSG;
    }
    return 0;
}

static int send_plain(int fd, const LumeMiceMessage *message) {
    uint8_t wire[LUME_MICE_MAX_MSG_SIZE];
    size_t len;
    int rc = lume_mice_build_message(message, wire, sizeof(wire), &len);
    return rc == 0 ? lume_mice_write_frame_fd(fd, wire, len, DTLS_WRITE_MS) : rc;
}

int lume_mice_dtls_handshake(SSL *ssl, int fd, const LumeMiceMessage *message) {
    int rc = push_datagram(ssl, message->security_token, message->security_token_len);
    if (rc != 0) return rc;

    ERR_clear_error();
    int result = SSL_do_handshake(ssl);
    if (result != 1 && SSL_get_error(ssl, result) != SSL_ERROR_WANT_READ) return -EPROTO;

    LumeMiceMessage reply = {
        .version = LUME_MICE_VERSION_1,
        .command = LUME_MICE_CMD_SECURITY_HANDSHAKE,
        .has_source_id = message->has_source_id,
        .source_id_len = message->source_id_len,
        .has_security_token = true
    };
    memcpy(reply.source_id, message->source_id, message->source_id_len);

    BIO *tx = SSL_get_wbio(ssl);
    while (BIO_ctrl_pending(tx) != 0u) {
        if (BIO_ctrl_pending(tx) > sizeof(reply.security_token) ||
            !BIO_read_ex(tx, reply.security_token, sizeof(reply.security_token), &reply.security_token_len)) {
            return -EBADMSG;
        }
        rc = send_plain(fd, &reply);
        if (rc != 0) return rc;
    }
    return result == 1 ? 1 : 0;
}

int lume_mice_dtls_decrypt(SSL *ssl, const uint8_t *cipher, size_t len,
                            uint8_t *out, size_t cap, size_t *written) {
    if (!SSL_is_init_finished(ssl)) return -EPROTO;
    /* One DTLS 1.2 application record carries each encrypted TLV array or RTP packet. */
    if (len < DTLS1_RT_HEADER_LENGTH || cipher[0] != SSL3_RT_APPLICATION_DATA ||
        lume_mc_get_be16(cipher + 1u) != DTLS1_2_VERSION ||
        lume_mc_get_be16(cipher + 3u) == 0u ||
        lume_mc_get_be16(cipher + 11u) != len - DTLS1_RT_HEADER_LENGTH) {
        return -EBADMSG;
    }
    int rc = push_datagram(ssl, cipher, len);
    if (rc != 0) return rc;

    ERR_clear_error();
    int n = SSL_read_ex(ssl, out, cap, written);
    if (n != 1) return SSL_get_error(ssl, n) == SSL_ERROR_WANT_READ ? -EBADMSG : -EPROTO;
    if (*written == 0u || SSL_pending(ssl) != 0 || BIO_ctrl_pending(SSL_get_rbio(ssl)) != 0u) {
        return -EPROTO;
    }
    return 0;
}

int lume_mice_dtls_send(SSL *ssl, int fd, const LumeMiceMessage *message) {
    if (!ssl) return send_plain(fd, message);
    if (!SSL_is_init_finished(ssl)) return -EPROTO;

    uint8_t plain[LUME_MICE_MAX_MSG_SIZE], wire[LUME_MICE_MAX_MSG_SIZE];
    size_t plain_len, n;
    int rc = lume_mice_build_message(message, plain, sizeof(plain), &plain_len);
    if (rc != 0) return rc;
    BIO *tx = SSL_get_wbio(ssl);
    const size_t h = LUME_MICE_HEADER_SIZE;
    ERR_clear_error();
    int written = SSL_write_ex(ssl, plain + h, plain_len - h, &n);
    lume_mc_secure_zero(plain, plain_len);
    if (written != 1 || n != plain_len - h || BIO_ctrl_pending(tx) > sizeof(wire) - h ||
        !BIO_read_ex(tx, wire + h, sizeof(wire) - h, &n) || BIO_ctrl_pending(tx) != 0u) {
        return -EPROTO;
    }
    lume_mc_put_be16(wire, (uint16_t)(n + h));
    wire[2] = LUME_MICE_VERSION_1;
    wire[3] = message->command;
    return lume_mice_write_frame_fd(fd, wire, n + h, DTLS_WRITE_MS);
}

int lume_mice_dtls_pin_hash(const char pin[9], struct in_addr sender, uint8_t hash[32]) {
    /* [MS-MICE] 3.1.5.6.1: eight ASCII digits followed by the sender's binary IP. */
    uint8_t input[8u + sizeof(sender.s_addr)];
    memcpy(input, pin, 8u);
    memcpy(input + 8u, &sender.s_addr, sizeof(sender.s_addr));
    unsigned hash_len = 0u;
    int rc = EVP_Digest(input, sizeof(input), hash, &hash_len, EVP_sha256(), NULL);
    lume_mc_secure_zero(input, sizeof(input));
    return rc == 1 && hash_len == 32u ? 0 : -EIO;
}
