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

#include "cli.h"
#include "lume_ml_adapter.h"
#include "ml_internal.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* Offline self-test: mock backend, made-up certificates, no network. */
int lume_ml_run_self_test(void) {
    /* 1. Contract 6 manifest & lifecycle idle-timeout verification. */
    LumeMlAdapterManifest mf;
    lume_ml_manifest_init_default(&mf);
    if (lume_ml_manifest_validate(&mf) != 0) {
        fprintf(stderr, "self-test: default manifest invalid\n");
        return 1;
    }

    char mf_json[512];
    LumeMlAdapterManifest parsed_mf;
    if (lume_ml_manifest_format_json(&mf, mf_json, sizeof(mf_json), NULL) != 0 ||
        lume_ml_manifest_parse_json(mf_json, strlen(mf_json), &parsed_mf) != 0 ||
        strcmp(parsed_mf.adapter, "moonlight") != 0 ||
        strcmp(parsed_mf.isolation, "separate_process") != 0 ||
        strcmp(parsed_mf.auth_strength, "cryptographic") != 0) {
        fprintf(stderr, "self-test: manifest roundtrip failed\n");
        return 1;
    }

    /* 2. 0700/0600 trust store + SHA-256 certificate pinning + fail-closed mismatch rejection.
     * The certificates are made-up byte strings and nothing touches the network: this checks
     * the store and the pin comparison, not a real pairing (that needs a host, see --pair). */
    char dir_tmpl[] = "/tmp/lume_ml_selftest_XXXXXX";
    char *tmp_dir = mkdtemp(dir_tmpl);
    if (!tmp_dir) {
        fprintf(stderr, "self-test: mkdtemp failed\n");
        return 1;
    }

    int rc = 1;
    LumeMlTrustStore store;

    static const uint8_t k_client_cert[] = "LUME-SELFTEST-CLIENT-CERT-DER-V1";
    static const uint8_t k_server_cert[] = "LUME-SELFTEST-SERVER-CERT-DER-V1";
    static const uint8_t k_rogue_cert[]  = "LUME-SELFTEST-ROGUE-CERT-DER-V1!";

    if (lume_ml_trust_store_init(&store, tmp_dir) != 0) goto cleanup_dir;

    LumeMlTrustedHost th;
    memset(&th, 0, sizeof(th));
    snprintf(th.host_id, sizeof(th.host_id), "%s", "sunshine-selftest");
    snprintf(th.label, sizeof(th.label), "%s", "DevPC");
    th.paired_epoch_sec = 1733356800ULL;
    if (lume_ml_cert_fingerprint_hex(k_client_cert, sizeof(k_client_cert) - 1u, th.client_cert_fp) != 0 ||
        lume_ml_cert_fingerprint_hex(k_server_cert, sizeof(k_server_cert) - 1u, th.server_cert_fp) != 0 ||
        lume_ml_trust_store_upsert(&store, &th) != 0) {
        fprintf(stderr, "self-test: trust store write failed\n");
        goto cleanup_dir;
    }
    {
        LumeMlTrustStore reread;
        if (lume_ml_trust_store_init(&reread, tmp_dir) != 0 || lume_ml_trust_store_load(&reread) != 0 ||
            lume_ml_trust_verify_server_cert(&reread, "sunshine-selftest", k_server_cert,
                                             sizeof(k_server_cert) - 1u, NULL) != 0 ||
            lume_ml_trust_verify_server_cert(&reread, "sunshine-selftest", k_rogue_cert,
                                             sizeof(k_rogue_cert) - 1u, NULL) != -EACCES ||
            lume_ml_trust_verify_server_cert(&reread, "other-host", k_server_cert,
                                             sizeof(k_server_cert) - 1u, NULL) != -EACCES) {
            fprintf(stderr, "self-test: certificate pinning check failed\n");
            goto cleanup_dir;
        }
    }

    /* 3. Adapter fail-closed open + input.release_all before source.evict + dual-fence reclaim. */
    uint64_t shared_seq = 0u;
    LumeMlMockBackend mock;
    LumeMlBackendOps ops;
    lume_ml_mock_backend_init(&mock, &shared_seq, &ops);

    LumeMlAdapterConfig acfg;
    memset(&acfg, 0, sizeof(acfg));
    acfg.tile_id = 3u;
    acfg.width = 1920u;
    acfg.height = 1080u;
    acfg.fps = 120u;
    acfg.trust_store = &store;
    acfg.backend = &ops;
    acfg.shared_seq_counter = &shared_seq;

    LumeMlAdapter ad;
    uint64_t t0 = 10000ULL;
    if (lume_ml_adapter_init(&ad, &acfg, t0) != 0) {
        lume_ml_mock_backend_destroy(&mock);
        goto cleanup_dir;
    }

    char req_json[512];
    if (lume_ml_adapter_open_session(&ad, "req-rogue", "sunshine-selftest", "DevPC",
                                     "127.0.0.1", k_rogue_cert, sizeof(k_rogue_cert) - 1u,
                                     LUME_ML_CODEC_H265, t0, req_json, sizeof(req_json)) != -EACCES) {
        fprintf(stderr, "self-test: rogue cert was not rejected fail-closed\n");
        goto cleanup_ad;
    }

    if (lume_ml_adapter_open_session(&ad, "req-ok", "sunshine-selftest", "DevPC",
                                     "127.0.0.1", k_server_cert, sizeof(k_server_cert) - 1u,
                                     LUME_ML_CODEC_H265, t0, req_json, sizeof(req_json)) != 0) {
        fprintf(stderr, "self-test: verified session request failed\n");
        goto cleanup_ad;
    }
    if (ad.session_connected) {
        fprintf(stderr, "self-test: session connected before Contract 3 consent decision\n");
        goto cleanup_ad;
    }
    const char *allow_msg = "{\"v\":1,\"type\":\"source.decision\",\"req_id\":\"req-ok\",\"action\":\"allow\",\"base_rev\":0}";
    if (lume_ml_adapter_handle_bus_line(&ad, allow_msg, strlen(allow_msg), t0 + 5u) != 0 ||
        !ad.session_connected) {
        fprintf(stderr, "self-test: session failed to start after allow decision\n");
        goto cleanup_ad;
    }

    const char *key_down = "{\"v\":1,\"type\":\"input.event\",\"tile_id\":3,\"kind\":\"key\",\"nx\":0,\"ny\":0,\"code\":65,\"down\":true}";
    const char *evict_msg = "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":3,\"reason\":\"operator_close\",\"replaced_by_tile_id\":0}";
    if (lume_ml_adapter_handle_bus_line(&ad, key_down, strlen(key_down), t0 + 10u) != 0 ||
        lume_ml_adapter_handle_bus_line(&ad, evict_msg, strlen(evict_msg), t0 + 20u) != 0) {
        fprintf(stderr, "self-test: input/evict bus flow failed\n");
        goto cleanup_ad;
    }

    if (lume_ml_adapter_try_reclaim(&ad) != -EBUSY) {
        fprintf(stderr, "self-test: dual-fence reclaimed prematurely with single fence\n");
        goto cleanup_ad;
    }
    (void)lume_ml_adapter_mark_render_frames_released(&ad);
    if (lume_ml_adapter_try_reclaim(&ad) != 0 || !ad.reclaimed) {
        fprintf(stderr, "self-test: dual-fence failed deterministic reclamation\n");
        goto cleanup_ad;
    }

    /* 4. Contract 5 audio bus push & render smoke check. */
    LumeAudioBus *bus = NULL;
    if (lume_audio_bus_create(NULL, &bus) != 0) goto cleanup_ad;
    if (lume_audio_bus_attach_tile(bus, 3u) != 0 ||
        lume_audio_bus_set_focused_tile(bus, 3u) != 0) {
        lume_audio_bus_destroy(bus);
        goto cleanup_ad;
    }
    LumeMlAudioConfig aucfg;
    memset(&aucfg, 0, sizeof(aucfg));
    aucfg.tile_id = 3u;
    aucfg.audio_bus = bus;
    LumeMlAudioPipeline ap = {0};
    int16_t pcm[240 * 2];
    for (size_t i = 0u; i < 240u * 2u; i++) pcm[i] = 1000;
    LumeAudioFrame af;
    if (lume_ml_audio_init(&ap, &aucfg) != 0 ||
        lume_ml_audio_submit_pcm_s16(&ap, pcm, 240u, lume_ml_mono_us(), &af) != 0 ||
        af.sample_rate_hz != LUME_AUDIO_SAMPLE_RATE || af.channels != LUME_AUDIO_CHANNELS) {
        lume_ml_audio_destroy(&ap);
        lume_audio_bus_destroy(bus);
        goto cleanup_ad;
    }
    lume_ml_audio_destroy(&ap);
    lume_audio_bus_destroy(bus);

    /* 5. Contract 6 idle timeout -> draining -> stopped. */
    bool hb_due = false;
    LumeMlHeartbeat hb;
    uint32_t rss_mb = 0u, open_fds = 0u;
    (void)lume_ml_sample_resources(&rss_mb, &open_fds);
    if (lume_ml_lifecycle_tick(&ad.lifecycle, t0 + 20u + mf.idle_timeout_ms,
                               rss_mb, open_fds, &hb_due, &hb) != 0 ||
        ad.lifecycle.state != LUME_ML_STATE_DRAINING) {
        fprintf(stderr, "self-test: idle timeout did not transition to draining\n");
        goto cleanup_ad;
    }
    lume_ml_lifecycle_mark_stopped(&ad.lifecycle);

    /* The session above ran on the mock backend with certificates this test made up: the
     * pairing and fence logic passed, but no host was authenticated. Report it that way. */
    printf("{\"ok\":true,\"adapter\":\"moonlight\",\"enabled\":false,\"backend\":\"%s\","
           "\"limelight_linked\":%s,\"auth_strength\":\"none\",\"pairing_selftest\":true,"
           "\"dual_fence\":true}\n",
           ops.name, lume_ml_has_limelight_backend() ? "true" : "false");
    rc = 0;

cleanup_ad:
    lume_ml_adapter_destroy(&ad);
    lume_ml_mock_backend_destroy(&mock);
cleanup_dir:
    {
        char fpath[256];
        snprintf(fpath, sizeof(fpath), "%s/trusted_hosts.tsv", tmp_dir);
        (void)unlink(fpath);
        (void)rmdir(tmp_dir);
    }
    return rc;
}
