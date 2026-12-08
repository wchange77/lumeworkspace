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
#include "ml_internal.h"

#include <errno.h>
#include <fcntl.h>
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

static int test_sha256_and_hex(void) {
    uint8_t digest[LUME_ML_SHA256_BYTES];
    char hex[LUME_ML_SHA256_HEX_LEN + 1u];
    lume_ml_sha256((const uint8_t *)"abc", 3u, digest);
    lume_ml_hex_encode(digest, sizeof(digest), hex);
    CHECK(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    /* NIST: the empty message, and a multi-block message (56 bytes forces a second block). */
    lume_ml_sha256(NULL, 0u, digest);
    lume_ml_hex_encode(digest, sizeof(digest), hex);
    CHECK(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    const char *two_block = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    lume_ml_sha256((const uint8_t *)two_block, strlen(two_block), digest);
    lume_ml_hex_encode(digest, sizeof(digest), hex);
    CHECK(strcmp(hex, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1") == 0);

    uint8_t back[4];
    CHECK(lume_ml_hex_decode("00ff10Ab", 8u, back, sizeof(back)) == 0);
    CHECK(back[0] == 0x00u && back[1] == 0xffu && back[2] == 0x10u && back[3] == 0xabu);
    CHECK(lume_ml_hex_decode("0g", 2u, back, sizeof(back)) == -EINVAL);
    CHECK(lume_ml_hex_decode("abc", 3u, back, sizeof(back)) == -EINVAL);
    CHECK(lume_ml_hex_decode("0011223344", 10u, back, sizeof(back)) == -ENOBUFS);

    CHECK(lume_ml_consttime_eq((const uint8_t *)"abcd", (const uint8_t *)"abcd", 4u));
    CHECK(!lume_ml_consttime_eq((const uint8_t *)"abcd", (const uint8_t *)"abce", 4u));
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
    /* AUTO is always resolved locally without DNS; 127.0.0.1 is LOCAL. */
    CHECK(out.streaming_remotely == LUME_ML_STREAM_CFG_LOCAL);

    /* Out-of-range packet_size rejected; local addresses keep larger valid packet sizes. */
    in.packet_size = 100u;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == -EINVAL);
    in.packet_size = 1392u;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
    CHECK(out.streaming_remotely == LUME_ML_STREAM_CFG_LOCAL);
    CHECK(out.packet_size == 1392u);

    /* Invalid streaming_remotely value rejected fail-closed. */
    in.streaming_remotely = 99;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == -EINVAL);
    in.streaming_remotely = LUME_ML_STREAM_CFG_AUTO;

    /* IPv4 & IPv4-mapped IPv6 zero-DNS classification (formatted from octets so tracked test
     * sources contain no literal RFC 1918 LAN IP strings for audit-public.sh). */
    static const struct {
        uint8_t o[4];
        bool v4mapped;
        int want_mode;
        uint32_t want_pkt;
    } k_v4_cases[] = {
        /* IPv4 local (loopback, RFC 1918, RFC 3927 link-local) */
        { { 127, 0, 0, 1 }, false, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { { 10, 0, 0, 5 }, false, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { { 172, 16, 0, 1 }, false, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { { 172, 31, 255, 254 }, false, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { { 192, 168, 1, 42 }, false, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { { 169, 254, 1, 2 }, false, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        /* IPv4 remote (boundaries, CGNAT/Tailscale, public) -> capped at 1024 */
        { { 172, 15, 255, 255 }, false, LUME_ML_STREAM_CFG_REMOTE, 1024u },
        { { 172, 32, 0, 1 }, false, LUME_ML_STREAM_CFG_REMOTE, 1024u },
        { { 100, 64, 0, 1 }, false, LUME_ML_STREAM_CFG_REMOTE, 1024u },
        { { 8, 8, 8, 8 }, false, LUME_ML_STREAM_CFG_REMOTE, 1024u },
        /* IPv4-mapped IPv6 */
        { { 127, 0, 0, 1 }, true, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { { 192, 168, 1, 10 }, true, LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { { 8, 8, 8, 8 }, true, LUME_ML_STREAM_CFG_REMOTE, 1024u },
    };
    for (size_t i = 0u; i < sizeof(k_v4_cases) / sizeof(k_v4_cases[0]); i++) {
        char addr_buf[48];
        snprintf(addr_buf, sizeof(addr_buf), "%s%u.%u.%u.%u",
                 k_v4_cases[i].v4mapped ? "::ffff:" : "",
                 (unsigned)k_v4_cases[i].o[0], (unsigned)k_v4_cases[i].o[1],
                 (unsigned)k_v4_cases[i].o[2], (unsigned)k_v4_cases[i].o[3]);
        in.server_address = addr_buf;
        in.streaming_remotely = LUME_ML_STREAM_CFG_AUTO;
        in.packet_size = 1392u;
        CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
        CHECK(out.streaming_remotely != LUME_ML_STREAM_CFG_AUTO);
        CHECK(out.streaming_remotely == k_v4_cases[i].want_mode);
        CHECK(out.packet_size == k_v4_cases[i].want_pkt);
    }

    /* IPv6 & non-numeric zero-DNS classification and remote MTU capping (never leaves AUTO). */
    static const struct {
        const char *addr;
        int want_mode;
        uint32_t want_pkt;
    } k_v6_cases[] = {
        /* IPv6 local (loopback, link-local plain & scoped, site-local, ULA) */
        { "::1", LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { "fe80::1", LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { "fe80::1%lo0", LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { "febf::1234", LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { "fec0::1", LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { "fc00::1", LUME_ML_STREAM_CFG_LOCAL, 1392u },
        { "fd12:3456:789a::1", LUME_ML_STREAM_CFG_LOCAL, 1392u },
        /* IPv6 NAT64 well-known / local-use prefixes -> REMOTE + 1024 IPv4-safe cap */
        { "64:ff9b::192.0.2.1", LUME_ML_STREAM_CFG_REMOTE, 1024u },
        { "64:ff9b:1::1", LUME_ML_STREAM_CFG_REMOTE, 1024u },
        /* IPv6 global -> REMOTE + 1184 IPv6 MTU cap */
        { "2001:db8::1", LUME_ML_STREAM_CFG_REMOTE, 1184u },
        { "2606:4700::1", LUME_ML_STREAM_CFG_REMOTE, 1184u },
        /* Malformed scope or non-numeric hostname -> conservative REMOTE + 1024 (never AUTO) */
        { "fe80::1%", LUME_ML_STREAM_CFG_REMOTE, 1024u },
        { "fe80::1%eth0%extra", LUME_ML_STREAM_CFG_REMOTE, 1024u },
        { "host.lume.invalid", LUME_ML_STREAM_CFG_REMOTE, 1024u },
    };
    for (size_t i = 0u; i < sizeof(k_v6_cases) / sizeof(k_v6_cases[0]); i++) {
        in.server_address = k_v6_cases[i].addr;
        in.streaming_remotely = LUME_ML_STREAM_CFG_AUTO;
        in.packet_size = 1392u;
        CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
        CHECK(out.streaming_remotely != LUME_ML_STREAM_CFG_AUTO);
        CHECK(out.streaming_remotely == k_v6_cases[i].want_mode);
        CHECK(out.packet_size == k_v6_cases[i].want_pkt);
    }

    /* Remote cap never increases a smaller requested packet_size. */
    in.server_address = "2001:db8::1";
    in.streaming_remotely = LUME_ML_STREAM_CFG_AUTO;
    in.packet_size = 512u;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
    CHECK(out.streaming_remotely == LUME_ML_STREAM_CFG_REMOTE);
    CHECK(out.packet_size == 512u);

    /* Explicit LOCAL / REMOTE modes and caller packet_size are preserved verbatim. */
    in.server_address = "2001:db8::1";
    in.streaming_remotely = LUME_ML_STREAM_CFG_LOCAL;
    in.packet_size = 1392u;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
    CHECK(out.streaming_remotely == LUME_ML_STREAM_CFG_LOCAL);
    CHECK(out.packet_size == 1392u);
    in.server_address = "::1";
    in.streaming_remotely = LUME_ML_STREAM_CFG_REMOTE;
    in.packet_size = 1392u;
    CHECK(lume_ml_stream_config_prepare(&in, &out) == 0);
    CHECK(out.streaming_remotely == LUME_ML_STREAM_CFG_REMOTE);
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
    CHECK(!lume_ml_valid_pin(NULL));
    CHECK(!lume_ml_valid_host_id(""));
    CHECK(!lume_ml_valid_host_id(".."));
    CHECK(!lume_ml_valid_host_id("a..b"));
    CHECK(lume_ml_valid_host_id("7F0E5C4A-1B2C-4D3E-8F90-A1B2C3D4E5F6"));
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

    /* Unpaired host: nothing to verify against. */
    CHECK(lume_ml_trust_store_find(&store, "host-alpha") == NULL);
    CHECK(lume_ml_trust_verify_server_cert(&store, "host-alpha", k_srv_cert,
                                           sizeof(k_srv_cert) - 1u, NULL) == -EACCES);

    /* Malformed entries are refused before anything is written. */
    LumeMlTrustedHost entry;
    memset(&entry, 0, sizeof(entry));
    snprintf(entry.host_id, sizeof(entry.host_id), "%s", "host-alpha");
    snprintf(entry.label, sizeof(entry.label), "%s", "Gaming\tPC\nX");
    CHECK(lume_ml_trust_store_upsert(&store, &entry) == -EINVAL); /* fingerprints missing */
    CHECK(lume_ml_cert_fingerprint_hex(k_cli_cert, sizeof(k_cli_cert) - 1u, entry.client_cert_fp) == 0);
    CHECK(lume_ml_cert_fingerprint_hex(k_srv_cert, sizeof(k_srv_cert) - 1u, entry.server_cert_fp) == 0);
    entry.paired_epoch_sec = 1733356800ULL;
    snprintf(entry.host_id, sizeof(entry.host_id), "%s", "../escape");
    CHECK(lume_ml_trust_store_upsert(&store, &entry) == -EINVAL);
    CHECK(store.count == 0u);
    CHECK(stat(store.store_file, &st) != 0); /* nothing persisted */

    /* A valid entry is persisted; tabs and newlines cannot leak into the TSV label. */
    snprintf(entry.host_id, sizeof(entry.host_id), "%s", "host-alpha");
    CHECK(lume_ml_trust_store_upsert(&store, &entry) == 0);
    CHECK(store.count == 1u);
    CHECK(strchr(lume_ml_trust_store_find(&store, "host-alpha")->label, '\t') == NULL);
    CHECK(strchr(lume_ml_trust_store_find(&store, "host-alpha")->label, '\n') == NULL);

    /* Re-pairing the same host replaces the entry instead of adding a second one. */
    entry.paired_epoch_sec = 1733356900ULL;
    CHECK(lume_ml_trust_store_upsert(&store, &entry) == 0);
    CHECK(store.count == 1u);
    CHECK(lume_ml_trust_store_find(&store, "host-alpha")->paired_epoch_sec == 1733356900ULL);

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
    CHECK(strcmp(reloaded.entries[0].server_cert_fp, entry.server_cert_fp) == 0);
    CHECK(reloaded.entries[0].paired_epoch_sec == 1733356900ULL);

    /* The file is not followed when it is a symlink (load and save both refuse). */
    {
        char real_file[LUME_ML_STORE_PATH_MAX + 8u];
        snprintf(real_file, sizeof(real_file), "%s.real", store.store_file);
        CHECK(rename(store.store_file, real_file) == 0);
        CHECK(symlink(real_file, store.store_file) == 0);
        CHECK(lume_ml_trust_store_load(&reloaded) == -EPERM);
        CHECK(lume_ml_trust_store_save(&reloaded) == -EPERM);
        CHECK(unlink(store.store_file) == 0);
        CHECK(rename(real_file, store.store_file) == 0);
        CHECK(lume_ml_trust_store_load(&reloaded) == 0);
        CHECK(reloaded.count == 1u);
    }

    char verified_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-alpha", k_srv_cert,
                                           sizeof(k_srv_cert) - 1u, verified_fp) == 0);
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-alpha", k_mitm_cert,
                                           sizeof(k_mitm_cert) - 1u, NULL) == -EACCES);
    CHECK(strcmp(verified_fp, entry.server_cert_fp) == 0);
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-unknown", k_srv_cert,
                                           sizeof(k_srv_cert) - 1u, NULL) == -EACCES);
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-alpha", NULL, 0u, NULL) == -EINVAL);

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
    CHECK(lume_ml_trust_store_revoke(&reloaded, "nobody") == -ENOENT);
    CHECK(lume_ml_trust_store_revoke(&reloaded, "host-alpha") == 0);
    CHECK(lume_ml_trust_verify_server_cert(&reloaded, "host-alpha", k_srv_cert,
                                           sizeof(k_srv_cert) - 1u, NULL) == -EACCES);
    {
        LumeMlTrustStore after;
        CHECK(lume_ml_trust_store_init(&after, store_dir) == 0);
        CHECK(lume_ml_trust_store_load(&after) == 0);
        CHECK(after.count == 0u); /* the revocation is on disk, not only in memory */
    }

    /* Locked RMW: an upsert on a stale in-memory snapshot must not resurrect a concurrently revoked entry. */
    {
        LumeMlTrustStore snap_a, snap_b, verify;
        LumeMlTrustedHost e1 = entry, e2 = entry, e3 = entry;
        snprintf(e1.host_id, sizeof(e1.host_id), "host-one");
        snprintf(e2.host_id, sizeof(e2.host_id), "host-two");
        snprintf(e3.host_id, sizeof(e3.host_id), "host-three");

        CHECK(lume_ml_trust_store_init(&snap_a, store_dir) == 0);
        CHECK(lume_ml_trust_store_upsert(&snap_a, &e1) == 0);
        CHECK(lume_ml_trust_store_upsert(&snap_a, &e2) == 0);

        CHECK(lume_ml_trust_store_init(&snap_b, store_dir) == 0);
        CHECK(lume_ml_trust_store_load(&snap_b) == 0);
        /* Revoke host-one through snap_b while snap_a still holds the stale [host-one, host-two] snapshot. */
        CHECK(lume_ml_trust_store_revoke(&snap_b, "host-one") == 0);
        /* Upsert host-three through stale snap_a: host-one must remain revoked. */
        CHECK(lume_ml_trust_store_upsert(&snap_a, &e3) == 0);
        CHECK(snap_a.count == 2u);
        CHECK(lume_ml_trust_store_find(&snap_a, "host-one") == NULL);
        CHECK(lume_ml_trust_store_find(&snap_a, "host-two") != NULL);
        CHECK(lume_ml_trust_store_find(&snap_a, "host-three") != NULL);

        CHECK(lume_ml_trust_store_init(&verify, store_dir) == 0);
        CHECK(lume_ml_trust_store_load(&verify) == 0);
        CHECK(verify.count == 2u);
        CHECK(lume_ml_trust_store_find(&verify, "host-one") == NULL);
        CHECK(lume_ml_trust_store_find(&verify, "host-two") != NULL);
        CHECK(lume_ml_trust_store_find(&verify, "host-three") != NULL);
    }

    lume_ml_adapter_teardown(&ad, LUME_ML_STOP_SIGNAL, 5020ULL);
    lume_ml_adapter_destroy(&ad);
    lume_ml_mock_backend_destroy(&mock);

    (void)unlink(reloaded.store_file);
    (void)rmdir(store_dir);
    (void)rmdir(tmp_dir);
    return 0;
}

#if defined(__APPLE__) || defined(__linux__)
typedef struct FailingStreamCtx {
    const char *chunk1;
    size_t chunk1_len;
    const char *chunk2;
    size_t chunk2_len;
    bool fail_on_second;
    int step;
} FailingStreamCtx;

#if defined(__APPLE__)
static int failing_stream_read(void *cookie, char *buf, int n) {
    FailingStreamCtx *c = (FailingStreamCtx *)cookie;
    if (n <= 0) return 0;
    if (c->step == 0) {
        c->step = 1;
        size_t cp = c->chunk1_len < (size_t)n ? c->chunk1_len : (size_t)n;
        memcpy(buf, c->chunk1, cp);
        return (int)cp;
    }
    if (c->step == 1) {
        c->step = 2;
        if (c->fail_on_second) {
            errno = EIO;
            return -1;
        }
        size_t cp = c->chunk2_len < (size_t)n ? c->chunk2_len : (size_t)n;
        memcpy(buf, c->chunk2, cp);
        return (int)cp;
    }
    return 0;
}
#else
static ssize_t failing_stream_read(void *cookie, char *buf, size_t n) {
    FailingStreamCtx *c = (FailingStreamCtx *)cookie;
    if (n == 0u) return 0;
    if (c->step == 0) {
        c->step = 1;
        size_t cp = c->chunk1_len < n ? c->chunk1_len : n;
        memcpy(buf, c->chunk1, cp);
        return (ssize_t)cp;
    }
    if (c->step == 1) {
        c->step = 2;
        if (c->fail_on_second) {
            errno = EIO;
            return -1;
        }
        size_t cp = c->chunk2_len < n ? c->chunk2_len : n;
        memcpy(buf, c->chunk2, cp);
        return (ssize_t)cp;
    }
    return 0;
}
#endif

static FILE *open_failing_stream(FailingStreamCtx *ctx) {
#if defined(__APPLE__)
    return funopen(ctx, failing_stream_read, NULL, NULL, NULL);
#else
    cookie_io_functions_t funcs = {0};
    funcs.read = failing_stream_read;
    return fopencookie(ctx, "r", funcs);
#endif
}
#endif

static int read_entire_file(const char *path, char *buf, size_t cap, size_t *out_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    size_t total = 0u;
    for (;;) {
        if (total + 1u >= cap) {
            close(fd);
            return -1;
        }
        ssize_t n = read(fd, buf + total, cap - 1u - total);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            close(fd);
            return -1;
        }
        if (n == 0) break;
        total += (size_t)n;
    }
    close(fd);
    buf[total] = '\0';
    *out_len = total;
    return 0;
}

static int test_trust_store_read_error_aborts_without_truncation(void) {
    char cli_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    char srv_fp[LUME_ML_SHA256_HEX_LEN + 1u];
    CHECK(lume_ml_cert_fingerprint_hex((const uint8_t *)"CLI-READ-ERR", 12u, cli_fp) == 0);
    CHECK(lume_ml_cert_fingerprint_hex((const uint8_t *)"SRV-READ-ERR", 12u, srv_fp) == 0);

    /* 1. Simulated mid-file read error on FILE* (first row succeeds, second read returns EIO)
     * MUST return -EIO and clear the store instead of treating the error as EOF. */
#if defined(__APPLE__) || defined(__linux__)
    char chunk1[512], chunk2[512];
    int n1 = snprintf(chunk1, sizeof(chunk1),
                      "# host_id\tclient_cert_sha256\tserver_cert_sha256\tpaired_epoch\tlabel\n"
                      "host-one\t%s\t%s\t1733356800\tPC One\n",
                      cli_fp, srv_fp);
    int n2 = snprintf(chunk2, sizeof(chunk2),
                      "host-two\t%s\t%s\t1733356801\tPC Two\n",
                      cli_fp, srv_fp);
    CHECK(n1 > 0 && (size_t)n1 < sizeof(chunk1));
    CHECK(n2 > 0 && (size_t)n2 < sizeof(chunk2));

    /* Control: clean EOF across both chunks loads both hosts. */
    {
        FailingStreamCtx ctx = {chunk1, (size_t)n1, chunk2, (size_t)n2, false, 0};
        FILE *fp = open_failing_stream(&ctx);
        CHECK(fp != NULL);
        LumeMlTrustStore s;
        memset(&s, 0, sizeof(s));
        CHECK(lume_ml_trust_store_load_stream(fp, &s) == 0);
        CHECK(s.count == 2u);
        CHECK(lume_ml_trust_store_find(&s, "host-one") != NULL);
        CHECK(lume_ml_trust_store_find(&s, "host-two") != NULL);
        CHECK(fclose(fp) == 0);
    }

    /* Fault: EIO after reading host-one aborts fail-closed with -EIO and zero entries. */
    {
        FailingStreamCtx ctx = {chunk1, (size_t)n1, chunk2, (size_t)n2, true, 0};
        FILE *fp = open_failing_stream(&ctx);
        CHECK(fp != NULL);
        LumeMlTrustStore s;
        memset(&s, 0, sizeof(s));
        CHECK(lume_ml_trust_store_load_stream(fp, &s) == -EIO);
        CHECK(s.count == 0u);
        CHECK(lume_ml_trust_store_find(&s, "host-one") == NULL);
        (void)fclose(fp);
    }
#endif

    /* Unreadable write-only FILE* also fails closed on ferror(). */
    {
        FILE *fp = fopen("/dev/null", "w");
        CHECK(fp != NULL);
        LumeMlTrustStore s;
        memset(&s, 0, sizeof(s));
        CHECK(lume_ml_trust_store_load_stream(fp, &s) < 0);
        CHECK(s.count == 0u);
        CHECK(fclose(fp) == 0);
    }

    /* 2. On-disk protection: when locked re-read fails (e.g. unreadable 0000 or bad mode 0644),
     * neither upsert nor revoke may write back a partial/empty trust store. */
    char dir_tmpl[] = "/tmp/lume_ml_rerr_test_XXXXXX";
    char *tmp_dir = mkdtemp(dir_tmpl);
    CHECK(tmp_dir != NULL);
    char store_dir[256];
    snprintf(store_dir, sizeof(store_dir), "%s/trust", tmp_dir);

    LumeMlTrustStore store;
    CHECK(lume_ml_trust_store_init(&store, store_dir) == 0);
    LumeMlTrustedHost e1, e2, e3;
    memset(&e1, 0, sizeof(e1));
    snprintf(e1.host_id, sizeof(e1.host_id), "host-keep-a");
    snprintf(e1.label, sizeof(e1.label), "Keep A");
    memcpy(e1.client_cert_fp, cli_fp, sizeof(e1.client_cert_fp));
    memcpy(e1.server_cert_fp, srv_fp, sizeof(e1.server_cert_fp));
    e1.paired_epoch_sec = 1733356800ULL;
    e2 = e1;
    snprintf(e2.host_id, sizeof(e2.host_id), "host-keep-b");
    snprintf(e2.label, sizeof(e2.label), "Keep B");
    e3 = e1;
    snprintf(e3.host_id, sizeof(e3.host_id), "host-new-c");
    snprintf(e3.label, sizeof(e3.label), "New C");

    CHECK(lume_ml_trust_store_upsert(&store, &e1) == 0);
    CHECK(lume_ml_trust_store_upsert(&store, &e2) == 0);
    CHECK(store.count == 2u);

    char before_bytes[4096], after_bytes[4096];
    size_t before_len = 0u, after_len = 0u;
    CHECK(read_entire_file(store.store_file, before_bytes, sizeof(before_bytes), &before_len) == 0);

    static const mode_t k_bad_modes[] = {0644, 0000};
    for (size_t i = 0u; i < sizeof(k_bad_modes) / sizeof(k_bad_modes[0]); i++) {
        if (k_bad_modes[i] == 0000 && geteuid() == 0) continue; /* root bypasses DAC read bits */
        CHECK(chmod(store.store_file, k_bad_modes[i]) == 0);

        LumeMlTrustStore probe;
        CHECK(lume_ml_trust_store_init(&probe, store_dir) == 0);
        CHECK(lume_ml_trust_store_load(&probe) < 0);
        CHECK(probe.count == 0u);
        CHECK(lume_ml_trust_store_upsert(&store, &e3) < 0);
        CHECK(lume_ml_trust_store_revoke(&store, "host-keep-a") < 0);
        CHECK(store.count == 2u); /* in-memory snapshot untouched on error */

        CHECK(chmod(store.store_file, 0600) == 0);
        CHECK(read_entire_file(store.store_file, after_bytes, sizeof(after_bytes), &after_len) == 0);
        CHECK(after_len == before_len && memcmp(after_bytes, before_bytes, before_len) == 0);
    }

    LumeMlTrustStore verify;
    CHECK(lume_ml_trust_store_init(&verify, store_dir) == 0);
    CHECK(lume_ml_trust_store_load(&verify) == 0);
    CHECK(verify.count == 2u);
    CHECK(lume_ml_trust_store_find(&verify, "host-keep-a") != NULL);
    CHECK(lume_ml_trust_store_find(&verify, "host-keep-b") != NULL);
    CHECK(lume_ml_trust_store_find(&verify, "host-new-c") == NULL);

    (void)unlink(store.store_file);
    (void)rmdir(store_dir);
    (void)rmdir(tmp_dir);
    return 0;
}

int main(void) {
    if (test_sha256_and_hex() != 0) return 1;
    if (test_stream_config_prepare() != 0) return 1;
    if (test_pairing_trust_store_and_fail_closed() != 0) return 1;
    if (test_trust_store_read_error_aborts_without_truncation() != 0) return 1;
    printf("test_pairing_crypto: PASS\n");
    return 0;
}
