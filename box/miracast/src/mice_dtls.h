/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_MIRACAST_MICE_DTLS_H
#define LUME_MIRACAST_MICE_DTLS_H

#include "lume_miracast_mice.h"

#include <netinet/in.h>
#include <openssl/ssl.h>

SSL_CTX *lume_mice_dtls_server(void);
SSL *lume_mice_dtls_accept(SSL_CTX *ctx);
int lume_mice_dtls_handshake(SSL *ssl, int fd, const LumeMiceMessage *message);
int lume_mice_dtls_decrypt(SSL *ssl, const uint8_t *cipher, size_t len,
                            uint8_t *out, size_t cap, size_t *written);
int lume_mice_dtls_send(SSL *ssl, int fd, const LumeMiceMessage *message);
int lume_mice_dtls_pin_hash(const char pin[9], struct in_addr sender, uint8_t hash[32]);

#endif
