/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * libFuzzer harness for [MS-MICE] TCP port 7250 binary header, Section 2.2.7 TLV,
 * UTF-16LE Friendly Name decoder, and peer-ID formatting (box/miracast/src/ms_mice.c).
 */
#define _POSIX_C_SOURCE 200809L

#include "lume_miracast_mice.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
    if (data == NULL) {
        return 0;
    }

    uint16_t declared_total = 0;
    (void)lume_mice_peek_header(data, size, &declared_total);

    LumeMiceMessage msg;
    memset(&msg, 0, sizeof msg);
    if (lume_mice_parse_message(data, size, &msg) == 0) {
        uint8_t wire[LUME_MICE_MAX_MSG_SIZE];
        size_t wlen = 0;
        if (lume_mice_build_message(&msg, wire, sizeof wire, &wlen) == 0) {
            LumeMiceMessage rt;
            memset(&rt, 0, sizeof rt);
            if (lume_mice_parse_message(wire, wlen, &rt) != 0) {
                abort();
            }
        }
        if (msg.has_source_id) {
            char peer_id[129];
            (void)lume_mice_format_peer_id(msg.source_id, msg.source_id_len, peer_id, sizeof peer_id);
            size_t slen = 0;
            (void)lume_mice_build_stop_projection(msg.source_id, msg.source_id_len, wire, sizeof wire, &slen);
        }
        if (msg.has_pin_challenge && msg.pin_challenge_len == LUME_MICE_PIN_NONCE_BYTES) {
            uint8_t digest[LUME_MICE_PIN_HASH_BYTES];
            if (lume_mice_compute_pin_hash(msg.pin_challenge, "1234", digest) == 0) {
                (void)lume_mice_verify_pin_hash(msg.pin_challenge, "1234", digest);
            }
        }
    }

    /* Also exercise direct peer_id formatter bounds on raw source_id slices. */
    if (size > 0 && size <= LUME_MICE_SOURCE_ID_MAX + 4u) {
        char peer_id[129];
        (void)lume_mice_format_peer_id(data, size, peer_id, sizeof peer_id);
    }

    return 0;
}
