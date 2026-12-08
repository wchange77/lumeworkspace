/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef LUME_ML_TEST_FAKE_HUB_H
#define LUME_ML_TEST_FAKE_HUB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A stand-in for the Hub's TileControlBus: an AF_UNIX server in a test-owned directory that really
 * verifies the adapter's Ed25519 signature (auth.challenge -> nonce, auth.verify over
 * "lume-bus-v1\n<device_id>\n<nonce>"), acks every request, records every line it receives (with the
 * connection it came on) and can push commands (tile.qos, input.event, source.evict, ...) on the
 * connection that sent source.attach. */

typedef struct FakeHub FakeHub;

typedef struct FakeHubOptions {
    bool reject_auth;           /* answer auth.verify with ok:false whatever the signature */
    bool nack_source_request;   /* answer source.request with ok:false */
    bool hold_acks;             /* never answer anything after auth (a hub that stopped listening) */
} FakeHubOptions;

/* Binds socket_path (any stale file is removed). seed: the 32-byte Ed25519 seed the adapter must hold. */
FakeHub *fake_hub_start(const char *socket_path, const uint8_t seed[32], const FakeHubOptions *opts);
void fake_hub_stop(FakeHub *hub);

/* Every line received so far whose text contains needle ("\"type\":\"source.request\"", ...). */
size_t fake_hub_count(FakeHub *hub, const char *needle);
bool fake_hub_wait(FakeHub *hub, const char *needle, size_t at_least, int timeout_ms);
/* The nth (0-based) matching line, and the connection index it arrived on (both optional outputs). */
bool fake_hub_nth(FakeHub *hub, const char *needle, size_t nth, char *out, size_t cap, int *conn_out);
/* Index of the first line matching needle in arrival order, or -1. */
long fake_hub_first_index(FakeHub *hub, const char *needle);

/* Connections accepted so far (authenticated or not). */
size_t fake_hub_connections(FakeHub *hub);
/* Pushes a command on the attach connection; false when no source.attach was seen or it is closed. */
bool fake_hub_send_attach(FakeHub *hub, const char *json_line);
/* Acks {"type":"ack","ok":true} the adapter sent on the attach connection (answers to our pushes). */
size_t fake_hub_attach_acks(FakeHub *hub);
bool fake_hub_wait_attach_acks(FakeHub *hub, size_t at_least, int timeout_ms);
/* True once the attach connection was closed by the adapter. */
bool fake_hub_attach_closed(FakeHub *hub);

#endif /* LUME_ML_TEST_FAKE_HUB_H */
