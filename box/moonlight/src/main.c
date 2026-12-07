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

#include <stdio.h>
#include <string.h>

static void print_usage(FILE *out) {
    fprintf(out,
            "LumeWorkspace separate-process Moonlight adapter for Sunshine and Apollo hosts.\n"
            "%s"
            "\n"
            "Usage:\n"
            "  lume-moonlight --pair --host ADDR --state-dir DIR [--pin NNNN] [--name LABEL]\n"
            "  lume-moonlight --forget HOST_ID --state-dir DIR\n"
            "  lume-moonlight --run --host ADDR --host-id ID --state-dir DIR --tile-id N ...\n"
            "  lume-moonlight --self-test\n"
            "  lume-moonlight --manifest [FILE]\n"
            "  lume-moonlight --help\n",
            lume_ml_has_limelight_backend()
                ? ""
                : "This build has no moonlight-common-c: it can pair, but --run cannot stream.\n");
}

static int print_manifest(int argc, char **argv) {
    LumeMlAdapterManifest mf;
    int rc;
    if (argc > 0 && argv[0][0] != '-') {
        rc = lume_ml_manifest_load_file(argv[0], &mf);
    } else {
        lume_ml_manifest_init_default(&mf);
        rc = lume_ml_manifest_validate(&mf);
    }
    if (rc != 0) {
        fprintf(stderr, "lume-moonlight: invalid Contract 6 manifest (%d)\n", rc);
        return 1;
    }
    /* A build without moonlight-common-c cannot stream from any host, so it must not print
     * the manifest's "cryptographic". */
    if (!lume_ml_has_limelight_backend() && strcmp(mf.auth_strength, "none") != 0) {
        fprintf(stderr,
                "lume-moonlight: this build has no moonlight-common-c and cannot stream; "
                "reporting auth_strength none, not %s\n",
                mf.auth_strength);
        snprintf(mf.auth_strength, sizeof(mf.auth_strength), "%s", "none");
    }
    char out[512];
    if (lume_ml_manifest_format_json(&mf, out, sizeof(out), NULL) != 0) {
        return 1;
    }
    printf("%s\n", out);
    return 0;
}

int main(int argc, char **argv) {
    if (argc <= 1) {
        print_usage(stderr);
        return 2;
    }
    const char *mode = argv[1];
    int rest_argc = argc - 2;
    char **rest_argv = argv + 2;

    if (strcmp(mode, "--help") == 0 || strcmp(mode, "-h") == 0) {
        print_usage(stdout);
        return 0;
    }
    if (strcmp(mode, "--self-test") == 0) return lume_ml_run_self_test();
    if (strcmp(mode, "--manifest") == 0) return print_manifest(rest_argc, rest_argv);
    if (strcmp(mode, "--pair") == 0) return lume_ml_cli_pair(rest_argc, rest_argv);
    if (strcmp(mode, "--forget") == 0) return lume_ml_cli_forget(rest_argc, rest_argv);
    if (strcmp(mode, "--run") == 0) return lume_ml_cli_run(rest_argc, rest_argv);

    fprintf(stderr, "lume-moonlight: unknown option: %s\n", mode);
    print_usage(stderr);
    return 2;
}
