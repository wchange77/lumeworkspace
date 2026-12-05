/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_ml_adapter.h"
#include "lume_ml_crypto.h"
#include "lume_ml_pairing.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

static int failing_rng(uint8_t *out, size_t len) {
    (void)out;
    (void)len;
    return -EIO;
}

static int test_sha256_and_hmac_vectors(void) {
    uint8_t digest[LUME_ML_SHA256_BYTES];
    char hex[LUME_ML_SHA256_HEX_LEN + 1u];
    lume_ml_sha256((const uint8_t *)"abc", 3u, digest);
    lume_ml_hex_encode(digest, sizeof(digest), hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    uint8_t mac[LUME_ML_SHA256_BYTES];
    lume_ml_hmac_sha256((const uint8_t *)"Jefe", 4u,
                        (const uint8_t *)"what do ya want for nothing?", 28u, mac);
    lume_ml_hex_encode(mac, sizeof(mac), hex);
    CHECK(strcmp(hex, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843") == 0);
    return 0;
}

static int test_stream_config_prepare(void) {
    LumeMlStreamConfig in = {0};
    LumeMlStreamConfig out = {0};

    /* Missing server_address, zero dims, or all-zero AES key/IV rejected fail-closed */
    CHECK(lume_ml_stream_config_prepare(&in, &out) == -EINVAL);
    in.server_address = "127.0.0.1";
    in.width = 1920u;
    in.height = 1080u;
    in.fps = 120u;
    in.bitrate_kbps = 25000u;
    in.codec = LUME_ML_CODEC_H265;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == -EINVAL); /* zero AES key/iv */

    memset(in.aes_key, 0x11, sizeof(in.aes_key));
    memset(in.aes_iv, 0x22, sizeof(in.aes_iv));
    CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
    CHECK(strcmp(out.server_app_version, LUME_ML_DEFAULT_APP_VERSION) == 0);
    CHECK((out.server_codec_mode_support & LUME_ML_SCM_HEVC) != 0u);
    CHECK(out.packet_size == LUME_ML_DEFAULT_PACKET_SIZE);
    CHECK(out.encryption_flags == LUME_ML_ENCFLG_ALL);
    CHECK(out.streaming_remotely == LUME_ML_STREAM_CFG_AUTO);

    /* Out-of-range packet_size rejected */
    in.packet_size = 100u;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == -EINVAL);
    in.packet_size = 1392u;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
    CHECK(out.packet_size == 1392u);
    return 0;
}

static int test_pairing_trust_store_and_fail_closed(void) {
    char dir_tmpl[] = "/tmp/lume_ml_pair_test_XXXXXX";
    char *tmp_dir = mkdtemp(dir_tmpl);
    CHECK(tmp_dir != NULL);

    /* Path traversal & trailing slash rejected */
    LumeMlTrustStore bad_store;
    CHECK(lume_ml_trust_store_init(&bad_store, "/tmp/../etc") == -EINVAL);
    CHECK(lume_ml_trust_store_init(&bad_store, "/") == -EINVAL);
    CHECK(!lume_ml_valid_host_id("../escape"));
    CHECK(!lume_ml_valid_host_id("a/b"));
    CHECK(!lume_ml_valid_pin("123"));
    CHECK(!lume_ml_valid_pin("12345"));
    CHECK(!lume_ml_valid_pin("12ab"));
    CHECK(lume_ml_valid_pin("0492"));

    /* Symlink trust directory (both with and without trailing '/') rejected fail-closed */
    char link_path[256];
    char link_path_slash[260];
    snprintf(link_path, sizeof(link_path), "%s/symdir", tmp_dir);
    snprintf(link_path_slash, sizeof(link_path_slash), "%s/symdir/", tmp_dir);
    CHECK(symlink(tmp_dir, link_path) == 0);
    CHECK(lume_ml_trust_store_init(&bad_store, link_path) == -EPERM);
    CHECK(lume_ml_trust_store_init(&bad_store, link_path_slash) == -EINVAL);
    CHECK(unlink(link_path) == 0);

    char store_dir[256];
    snprintf(store_dir, sizeof(store_dir), "%s/trust", tmp_dir);

    LumeMlTrustStore store;
    CHECK(lume_ml_trust_store_init(&store, store_dir) == 0);
    struct stat st;
    CHECK(stat(store_dir, &st) == 0);
    CHECK((st.st_mode & 0777) == 0700);

    static const uint8_t k_cli_cert[] = "CLIENT-X509-DER-BYTES-TEST-001";
    static const uint8_t k_srv_cert[] = "SERVER-X509-DER-BYTES-TEST-001";
    static const uint8_t k_mitm_cert[] = "MITM-ATTACKER-X509-DER-BYTES!!";

    LumeMlPairingCtx pctx;
    lume_ml_pairing_init(&pctx);

    /* Wrong PIN rejected, nothing persisted */
    LumeMlPairingChallenge ch1;
    CHECK(lume_ml_pairing_begin(&pctx, "host-alpha", "Gaming PC", "7391",
                                k_cli_cert, sizeof(k_cli_cert) - 1u, &ch1) == 0);
    uint8_t srv_ch1[LUME_ML_CHALLENGE_BYTES];
    uint8_t bad_hmac[LUME_ML_SHA256_BYTES];
    CHECK(lume_ml_random_bytes(srv_ch1, sizeof(srv_ch1)) == 0);
    CHECK(lume_ml_pairing_compute_server_hmac("0000", &ch1, k_srv_cert, sizeof(k_srv_cert) - 1u,
                                              srv_ch1, bad_hmac) == 0);
    LumeMlPairingResponse bad_resp = {0};
    memcpy(bad_resp.server_response_hmac, bad_hmac, sizeof(bad_hmac));
    memcpy(bad_resp.server_challenge, srv_ch1, sizeof(srv_ch1));
    bad_resp.server_cert_der = k_srv_cert;
    bad_resp.server_cert_der_len = sizeof(k_srv_cert) - 1u;
    bad_resp.nonce = ch1.nonce;
    CHECK(lume_ml_pairing_finish(&pctx, &store, &bad_resp, 1733356800ULL, NULL) == -EACCES);
    CHECK(lume_ml_trust_store_find(&store, "host-alpha") == NULL);

    /* Valid 4-digit PIN pairing succeeds and writes 0600 file */
    LumeMlPairingChallenge ch2;
    CHECK(lume_ml_pairing_begin(&pctx, "host-alpha", "Gaming PC", "7391",
                                k_cli_cert, sizeof(k_cli_cert) - 1u, &ch2) == 0);
    CHECK(ch2.nonce != ch1.nonce);

    uint8_t srv_ch2[LUME_ML_CHALLENGE_BYTES];
    uint8_t good_hmac[LUME_ML_SHA256_BYTES];
    CHECK(lume_ml_random_bytes(srv_ch2, sizeof(srv_ch2)) == 0);
    CHECK(lume_ml_pairing_compute_server_hmac("7391", &ch2, k_srv_cert, sizeof(k_srv_cert) - 1u,
                                              srv_ch2, good_hmac) == 0);

    LumeMlPairingResponse good_resp = {0};
    memcpy(good_resp.server_response_hmac, good_hmac, sizeof(good_hmac));
    memcpy(good_resp.server_challenge, srv_ch2, sizeof(srv_ch2));
    good_resp.server_cert_der = k_srv_cert;
    good_resp.server_cert_der_len = sizeof(k_srv_cert) - 1u;
    good_resp.nonce = ch2.nonce;

    uint8_t cli_proof[LUME_ML_SHA256_BYTES];
    CHECK(lume_ml_pairing_finish(&pctx, &store, &good_resp, 1733356800ULL, cli_proof) == 0);
    CHECK(pctx.state == LUME_ML_PAIR_PAIRED);

    /* Replaying the exact same response MUST fail closed */
    CHECK(lume_ml_pairing_finish(&pctx, &store, &good_resp, 1733356801ULL, NULL) == -EPERM);

    /* Verify persisted file permissions are 0600 */
    CHECK(stat(store.store_file, &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);

    /* Permissive trust file (0644) or permissive trust dir (0755) MUST be rejected on load */
    LumeMlTrustStore reloaded;
    CHECK(lume_ml_trust_store_init(&reloaded, store_dir) == 0);
    CHECK(chmod(store.store_file, 0644) == 0);
    CHECK(lume_ml_trust_store_load(&reloaded) == -EPERM);
    CHECK(chmod(store.store_file, 0600) == 0);
    CHECK(chmod(store_dir, 0755) == 0);
    CHECK(lume_ml_trust_store_load(&reloaded) == -EPERM);
    CHECK(chmod(store_dir, 0700) == 0);

    /* Strict 0700 dir + 0600 file loads cleanly */
    CHECK(lume_ml_trust_store_load(&reloaded) == 0);
    CHECK(reloaded.count == 1u);

    char verified_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-alpha", k_srv_cert,
                                           sizeof(k_srv_cert) - 1u, verified_fp) == 0);
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-alpha", k_mitm_cert,
                                           sizeof(k_mitm_cert) - 1u, NULL) == -EACCES);
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-unknown", k_srv_cert,
                                           sizeof(k_srv_cert) - 1u, NULL) == -EACCES);

    /* Adapter fail-closed consent gate + CSPRNG check + req_id matching */
    LumeMlMockBackend mock;
    LumeMlBackendOps ops;
    lume_ml_mock_backend_init(&mock, NULL, &ops);

    LumeMlAdapterConfig acfg = {0};
    acfg.tile_id = 2u;
    acfg.trust_store = &reloaded;
    acfg.backend = &ops;
    LumeMlAdapter ad;
    CHECK(lume_ml_adapter_init(&ad, &acfg, 5000ULL) == 0);

    char req_json[512];
    CHECK(lume_ml_format_source_request("req-0", "ml-cert:bad", "Gaming PC", false,
                                        req_json, sizeof(req_json), NULL) == -EACCES);
    CHECK(lume_ml_adapter_open_session(&ad, "req-mitm", "host-alpha", "Gaming PC", "127.0.0.1",
                                       k_mitm_cert, sizeof(k_mitm_cert) - 1u, LUME_ML_CODEC_H265,
                                       5000ULL, req_json, sizeof(req_json)) == -EACCES);
    CHECK(!ad.session_connected);
    CHECK(!ad.consent_pending);
    CHECK(ad.lifecycle.active_auth_strength == LUME_ML_AUTH_NONE);

    /* Verified paired cert emits source.request and waits in consent_pending (NOT connected yet!) */
    CHECK(lume_ml_adapter_open_session(&ad, "req-good", "host-alpha", "Gaming PC", "127.0.0.1",
                                       k_srv_cert, sizeof(k_srv_cert) - 1u, LUME_ML_CODEC_H265,
                                       5010ULL, req_json, sizeof(req_json)) == 0);
    CHECK(ad.consent_pending);
    CHECK(!ad.session_connected);
    CHECK(!mock.connected);
    CHECK(ad.lifecycle.active_tiles == 0u);
    CHECK(strstr(req_json, "\"protocol\":\"moonlight\"") != NULL);
    CHECK(strstr(req_json, "\"auth_strength\":\"cryptographic\"") != NULL);
    CHECK(strstr(req_json, verified_fp) != NULL);

    /* Decision for an unrelated req_id MUST be ignored (must not connect or cancel pending req) */
    const char *other_deny = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-unrelated\",\"action\":\"deny\",\"base_rev\":0}";
    CHECK(lume_ml_adapter_handle_bus_line(&ad, other_deny, strlen(other_deny), 5012ULL) == 0);
    CHECK(ad.consent_pending);
    CHECK(!ad.session_connected);

    /* Matching source.decision allow starts backend connection & sets active_tiles = 1 */
    const char *good_allow = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-good\",\"action\":\"allow_remember\",\"base_rev\":1}";
    CHECK(lume_ml_adapter_handle_bus_line(&ad, good_allow, strlen(good_allow), 5015ULL) == 0);
    CHECK(!ad.consent_pending);
    CHECK(ad.session_connected);
    CHECK(mock.connected);
    CHECK(ad.lifecycle.active_tiles == 1u);
    CHECK(ad.lifecycle.active_auth_strength == LUME_ML_AUTH_CRYPTOGRAPHIC);
    CHECK(mock.last_cfg.packet_size == LUME_ML_DEFAULT_PACKET_SIZE);
    CHECK(mock.last_cfg.encryption_flags == LUME_ML_ENCFLG_ALL);

    /* Unrelated source.decision deny while active MUST NOT kill active session */
    CHECK(lume_ml_adapter_handle_bus_line(&ad, other_deny, strlen(other_deny), 5018ULL) == 0);
    CHECK(ad.session_connected);
    CHECK(ad.lifecycle.active_tiles == 1u);

    /* Re-entering open_session while already connected MUST fail with -EBUSY */
    CHECK(lume_ml_adapter_open_session(&ad, "req-reenter", "host-alpha", "Gaming PC", "127.0.0.1",
                                       k_srv_cert, sizeof(k_srv_cert) - 1u, LUME_ML_CODEC_H265,
                                       5019ULL, req_json, sizeof(req_json)) == -EBUSY);
    CHECK(ad.session_connected);

    /* Unexpected remote disconnect resets peer_verified, auth_strength, and active_tiles -> idle */
    lume_ml_mock_inject_disconnect(&mock, -1);
    CHECK(!ad.session_connected);
    CHECK(!ad.peer_verified);
    CHECK(!ad.focused);
    CHECK(ad.lifecycle.active_auth_strength == LUME_ML_AUTH_NONE);
    CHECK(ad.lifecycle.active_tiles == 0u);
    CHECK(ad.lifecycle.state == LUME_ML_STATE_IDLE);

    /* CSPRNG failure MUST abort connection fail-closed (never connect with zeroed AES key) */
    LumeMlAdapter ad_rng;
    acfg.rng_fn = failing_rng;
    CHECK(lume_ml_adapter_init(&ad_rng, &acfg, 6000ULL) == 0);
    CHECK(lume_ml_adapter_open_session(&ad_rng, "req-rng", "host-alpha", "Gaming PC", "127.0.0.1",
                                       k_srv_cert, sizeof(k_srv_cert) - 1u, LUME_ML_CODEC_H265,
                                       6000ULL, req_json, sizeof(req_json)) == 0);
    const char *rng_allow = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-rng\",\"action\":\"allow\",\"base_rev\":0}";
    CHECK(lume_ml_adapter_handle_bus_line(&ad_rng, rng_allow, strlen(rng_allow), 6005ULL) == -EIO);
    CHECK(!ad_rng.session_connected);
    CHECK(!ad_rng.peer_verified);
    CHECK(ad_rng.lifecycle.active_tiles == 0u);
    lume_ml_adapter_destroy(&ad_rng);

    /* Revoke host -> next session attempt fails closed */
    CHECK(lume_ml_trust_store_revoke(&reloaded, "host-alpha") == 0);
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-alpha", k_srv_cert,
                                           sizeof(k_srv_cert) - 1u, NULL) == -EACCES);

    lume_ml_adapter_teardown(&ad, LUME_ML_STOP_SIGNAL, 5020ULL);
    lume_ml_adapter_destroy(&ad);
    lume_ml_mock_backend_destroy(&mock);

    (void)unlink(reloaded.store_file);
    (void)rmdir(store_dir);
    (void)rmdir(tmp_dir);
    return 0;
}

int main(void) {
    if (test_sha256_and_hmac_vectors() != 0) return 1;
    if (test_stream_config_prepare() != 0) return 1;
    if (test_pairing_trust_store_and_fail_closed() != 0) return 1;
    printf("test_pairing_crypto: PASS\n");
    return 0;
}
