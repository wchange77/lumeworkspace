/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_remote_plugin.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#define CHECK(cond)                                                                   \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);           \
            return 1;                                                                 \
        }                                                                             \
    } while (0)

static int test_three_manifests_and_specs(void) {
    LumeRemoteManifest m_rdp, m_vnc, m_df;
    CHECK(lume_remote_manifest_load_file("manifests/freerdp-manifest.json", &m_rdp) == 0);
    CHECK(lume_remote_manifest_load_file("manifests/vnc-manifest.json", &m_vnc) == 0);
    CHECK(lume_remote_manifest_load_file("manifests/deskflow-manifest.json", &m_df) == 0);

    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_RDP, &m_rdp) == 0);
    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_VNC, &m_vnc) == 0);
    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_DESKFLOW, &m_df) == 0);

    /* Cross-kind manifest mismatch rejected */
    CHECK(lume_remote_verify_manifest_for_kind(LUME_REMOTE_KIND_RDP, &m_vnc) == -EINVAL);

    /* Verify Deskflow GPL-2.0-only legal isolation policy */
    const LumeRemotePluginSpec *df = lume_remote_get_spec(LUME_REMOTE_KIND_DESKFLOW);
    CHECK(df != NULL);
    CHECK(strcmp(df->license_spdx, "GPL-2.0-only") == 0);
    CHECK(df->gpl3_link_forbidden);
    CHECK(df->separate_process_only);
    CHECK(df->static_link_forbidden);

    /* Verify FreeRDP NLA/TLS fail-closed and safe argv generation */
    static const char *k_pin =
        "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    LumeRemoteLaunchRequest req = {0};
    req.kind = LUME_REMOTE_KIND_RDP;
    req.host = "127.0.0.1";
    req.port = 3389u;
    req.username = "workstation";
    req.tls_cert_sha256_hex = k_pin;
    req.nla_tls_verified = false;
    LumeRemoteLaunchPlan plan;
    CHECK(lume_remote_build_launch_plan(&req, &plan) == -EACCES);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_NONE);

    /* Shell injection host and leading-dash option injection rejected */
    req.nla_tls_verified = true;
    req.host = "127.0.0.1;rm -rf /";
    CHECK(lume_remote_build_launch_plan(&req, &plan) == -EINVAL);
    req.host = "-evil.host";
    CHECK(lume_remote_build_launch_plan(&req, &plan) == -EINVAL);
    req.host = "127.0.0.1";
    req.username = "-admin";
    CHECK(lume_remote_build_launch_plan(&req, &plan) == -EINVAL);

    /* Valid FreeRDP Wayland launch plan: strict /cert:deny + /cert:fingerprint:sha256:<hex>,
     * NEVER /cert:tofu or /cert:ignore. */
    req.username = "workstation";
    req.prefer_wayland = true;
    CHECK(lume_remote_build_launch_plan(&req, &plan) == 0);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_CRYPTOGRAPHIC);
    CHECK(strcmp(plan.argv[0], "wlfreerdp") == 0);
    bool saw_cert_deny = false;
    bool saw_cert_fp = false;
    for (size_t i = 0u; i < plan.argc; i++) {
        CHECK(strstr(plan.argv[i], "ignore") == NULL);
        CHECK(strstr(plan.argv[i], "tofu") == NULL);
        if (strcmp(plan.argv[i], "/cert:deny") == 0) saw_cert_deny = true;
        if (strncmp(plan.argv[i], "/cert:fingerprint:sha256:", 25u) == 0 &&
            strstr(plan.argv[i], k_pin) != NULL) {
            saw_cert_fp = true;
        }
    }
    CHECK(saw_cert_deny);
    CHECK(saw_cert_fp);

    /* IPv6 FreeRDP host MUST be bracketed as /v:[::1]:3389 */
    req.host = "::1";
    CHECK(lume_remote_build_launch_plan(&req, &plan) == 0);
    CHECK(strcmp(plan.argv[1], "/v:[::1]:3389") == 0);
    req.host = "127.0.0.1";

    /* tile.upsert supports rdp and vnc, rejects non-video deskflow and malformed labels */
    char upsert[512];
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_RDP, 10u, "Win11-RDP", 1920u, 1080u,
                                         true, true, upsert, sizeof(upsert)) == 0);
    CHECK(strstr(upsert, "\"kind\":\"rdp\"") != NULL);
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_VNC, 11u, "Linux-VNC", 1280u, 720u,
                                         true, false, upsert, sizeof(upsert)) == 0);
    CHECK(strstr(upsert, "\"kind\":\"vnc\"") != NULL);
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_DESKFLOW, 12u, "Deskflow", 1920u, 1080u,
                                         true, false, upsert, sizeof(upsert)) == -EINVAL);
    /* Contract 3 label validation & JSON escaping */
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_RDP, 10u, "   ", 1920u, 1080u,
                                         true, false, upsert, sizeof(upsert)) == -EINVAL);
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_RDP, 10u, "Win\n11", 1920u, 1080u,
                                         true, false, upsert, sizeof(upsert)) == -EINVAL);
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_RDP, 10u, "\xFF\xFE", 1920u, 1080u,
                                         true, false, upsert, sizeof(upsert)) == -EINVAL);
    char overlong_label[140];
    memset(overlong_label, 'A', sizeof(overlong_label) - 1u);
    overlong_label[sizeof(overlong_label) - 1u] = '\0';
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_RDP, 10u, overlong_label, 1920u, 1080u,
                                         true, false, upsert, sizeof(upsert)) == -EINVAL);
    CHECK(lume_remote_format_tile_upsert(LUME_REMOTE_KIND_RDP, 10u, "Win \"Pro\" \xE6\xB5\x8B\xE8\xAF\x95",
                                         1920u, 1080u, true, false, upsert, sizeof(upsert)) == 0);
    CHECK(strstr(upsert, "\"label\":\"Win \\\"Pro\\\" \xE6\xB5\x8B\xE8\xAF\x95\"") != NULL);

    /* VNC token auth rejects allow_remember, rejects leading-dash host, and emits -- terminator */
    LumeRemoteLaunchRequest vnc_req = {0};
    vnc_req.kind = LUME_REMOTE_KIND_VNC;
    vnc_req.host = "-dash-host";
    vnc_req.port = 5900u;
    vnc_req.token_verified = true;
    CHECK(lume_remote_build_launch_plan(&vnc_req, &plan) == -EINVAL);
    vnc_req.host = "127.0.0.1";
    CHECK(lume_remote_build_launch_plan(&vnc_req, &plan) == 0);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_TOKEN);
    CHECK(plan.argc >= 3u && strcmp(plan.argv[plan.argc - 2u], "--") == 0);
    CHECK(strcmp(plan.argv[plan.argc - 1u], "127.0.0.1") == 0);
    CHECK(lume_remote_check_consent_action(plan.granted_auth_strength, "allow_remember") == -EPERM);
    CHECK(lume_remote_check_consent_action(plan.granted_auth_strength, "allow") == 0);

    /* Deskflow external process launch requires TLS pin, rejects leading-dash host, emits -- terminator */
    LumeRemoteLaunchRequest df_req = {0};
    df_req.kind = LUME_REMOTE_KIND_DESKFLOW;
    df_req.host = "127.0.0.1";
    df_req.port = 24800u;
    CHECK(lume_remote_build_launch_plan(&df_req, &plan) == -EACCES);
    df_req.tls_cert_sha256_hex = k_pin;
    df_req.host = "-dash-deskflow";
    CHECK(lume_remote_build_launch_plan(&df_req, &plan) == -EINVAL);
    df_req.host = "127.0.0.1";
    CHECK(lume_remote_build_launch_plan(&df_req, &plan) == 0);
    CHECK(strcmp(plan.argv[0], "deskflow-core") == 0);
    for (size_t i = 0u; i < plan.argc; i++) {
        CHECK(strstr(plan.argv[i], "--tls-fingerprint") == NULL);
    }
    CHECK(plan.argc >= 3u && strcmp(plan.argv[plan.argc - 2u], "--") == 0);
    CHECK(strcmp(plan.argv[plan.argc - 1u], "127.0.0.1:24800") == 0);
    CHECK(plan.granted_auth_strength == LUME_REMOTE_AUTH_CRYPTOGRAPHIC);

    /* IPv6 Deskflow host MUST be bracketed as [::1]:24800 */
    df_req.host = "::1";
    CHECK(lume_remote_build_launch_plan(&df_req, &plan) == 0);
    CHECK(strcmp(plan.argv[plan.argc - 2u], "--") == 0);
    CHECK(strcmp(plan.argv[plan.argc - 1u], "[::1]:24800") == 0);
    return 0;
}

static int test_zero_forbidden_links_guard(void) {
    /* Real box/remote/CMakeLists.txt must pass zero-forbidden-link audit */
    FILE *fp = fopen("CMakeLists.txt", "rb");
    CHECK(fp != NULL);
    char buf[16384];
    size_t n = fread(buf, 1u, sizeof(buf) - 1u, fp);
    fclose(fp);
    buf[n] = '\0';
    CHECK(lume_remote_check_build_text_no_forbidden_links(buf, n) == 0);

    /* Positive control: comments mentioning forbidden libs are permitted */
    const char *ok_comment = "# Never link freerdp, libvncserver, deskflow, or moonlight-common-c\n"
                             "add_library(safe STATIC foo.c)\n";
    CHECK(lume_remote_check_build_text_no_forbidden_links(ok_comment, strlen(ok_comment)) == 0);

    /* Negative controls: single-line and multi-line forbidden CMake / linker directives MUST fail */
    const char *bad_cases[] = {
        "target_link_libraries(app PRIVATE freerdp)\n",
        "target_link_libraries(app PRIVATE libvncserver)\n",
        "target_link_libraries(app PRIVATE deskflow)\n",
        "find_package(moonlight-common-c REQUIRED)\n",
        "target_link_libraries(app PRIVATE\n  deskflow\n)\n",
        "target_link_libraries(\n  app\n  PUBLIC\n  freerdp\n)\n",
        "find_library(\n  VNC_LIB\n  libvncserver\n)\n",
        "set(CMAKE_EXE_LINKER_FLAGS \"-lfreerdp\")\n"
    };
    for (size_t i = 0u; i < sizeof(bad_cases) / sizeof(bad_cases[0]); i++) {
        CHECK(lume_remote_check_build_text_no_forbidden_links(bad_cases[i], strlen(bad_cases[i])) == -EPERM);
    }
    return 0;
}

int main(void) {
    if (test_three_manifests_and_specs() != 0) return 1;
    if (test_zero_forbidden_links_guard() != 0) return 1;
    printf("test_remote_manifests_and_isolation: PASS\n");
    return 0;
}
