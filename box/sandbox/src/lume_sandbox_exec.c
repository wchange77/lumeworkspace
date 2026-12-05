/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume-sandbox-exec — Unprivileged CLI launcher that applies the LumeWorkspace
 * Linux adapter sandbox (FD hygiene, RLIMIT_CORE=0, PR_SET_DUMPABLE=0,
 * PR_CAP_AMBIENT_CLEAR_ALL, PR_SET_NO_NEW_PRIVS=1, Landlock LSM ABI v1–v4,
 * Seccomp-BPF denylist) and execs the target adapter binary (e.g. lume-capture,
 * ffmpeg, mediamtx, uxplay).
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_adapter_sandbox.h"

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <sys/stat.h>
#include <unistd.h>
#endif

static void print_usage(FILE *out) {
    fprintf(out,
            "Usage:\n"
            "  lume-sandbox-exec --probe [--json]\n"
            "  lume-sandbox-exec [OPTIONS] -- <cmd> [args...]\n"
            "\n"
            "Options:\n"
            "  --mode off|best-effort|strict   Enforcement mode (default: strict)\n"
            "  --ro PATH                       Allow read/exec on PATH (repeatable)\n"
            "  --rw PATH                       Allow read/write (no exec) on PATH (repeatable)\n"
            "  --keep-fd N                     Preserve open FD N > 2 across sweep (repeatable)\n"
            "  --max-fds N                     Cap RLIMIT_NOFILE to N\n"
            "  --max-as-mb N                   Cap RLIMIT_AS to N MiB\n"
            "  --no-default-ro                 Omit standard Linux runtime RO paths\n"
            "  --no-landlock                   Disable Landlock LSM filesystem confinement\n"
            "  --no-seccomp                    Disable Seccomp-BPF syscall denylist\n"
            "  --verbose                       Print JSON sandbox report to stderr before exec\n"
            "  --probe [--json]                Probe host sandbox support and exit\n"
            "  -h, --help                      Show this help text\n");
}

static int parse_u32(const char *s, uint32_t *out) {
    if (!s || s[0] == '\0' || !out) {
        return -EINVAL;
    }
    if (s[0] == '-' || s[0] == '+') {
        return -EINVAL;
    }
    char *end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno != 0 || !end || *end != '\0' || v > UINT32_MAX) {
        return -EINVAL;
    }
    *out = (uint32_t)v;
    return 0;
}

#if !defined(_WIN32)
static bool is_exec_regular_file(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        return false;
    }
    return access(path, X_OK) == 0;
}

static int resolve_executable(const char *cmd, char *out, size_t out_cap) {
    if (!cmd || cmd[0] == '\0' || !out || out_cap == 0u) {
        return -EINVAL;
    }
    if (strchr(cmd, '/') != NULL) {
        if (strlen(cmd) >= out_cap) {
            return -ENAMETOOLONG;
        }
        if (!is_exec_regular_file(cmd)) {
            return (errno != 0) ? -errno : -EACCES;
        }
        memcpy(out, cmd, strlen(cmd) + 1u);
        return 0;
    }

    const char *path_env = getenv("PATH");
    if (!path_env || path_env[0] == '\0') {
        path_env = "/usr/bin:/bin";
    }
    const char *p = path_env;
    while (*p != '\0') {
        const char *colon = strchr(p, ':');
        size_t dir_len = colon ? (size_t)(colon - p) : strlen(p);
        if (dir_len > 0u) {
            int n = snprintf(out, out_cap, "%.*s/%s", (int)dir_len, p, cmd);
            if (n > 0 && (size_t)n < out_cap && is_exec_regular_file(out)) {
                return 0;
            }
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    return -ENOENT;
}
#endif

int main(int argc, char **argv) {
    LumeSandboxConfig cfg;
    lume_sandbox_default_config(&cfg);
    /* Fail closed by default when explicitly launched through lume-sandbox-exec. */
    cfg.mode = LUME_SANDBOX_MODE_STRICT;

    const char *ro_paths[LUME_SANDBOX_MAX_PATHS];
    const char *rw_paths[LUME_SANDBOX_MAX_PATHS];
    int keep_fds[LUME_SANDBOX_MAX_KEEP_FDS];
    size_t ro_count = 0u;
    size_t rw_count = 0u;
    size_t keep_count = 0u;

    bool do_probe = false;
    bool as_json = false;
    bool verbose = false;
    int cmd_idx = -1;

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--") == 0) {
            cmd_idx = i + 1;
            break;
        }
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(stdout);
            return 0;
        }
        if (strcmp(arg, "--probe") == 0) {
            do_probe = true;
            continue;
        }
        if (strcmp(arg, "--json") == 0) {
            as_json = true;
            continue;
        }
        if (strcmp(arg, "--verbose") == 0) {
            verbose = true;
            continue;
        }
        if (strcmp(arg, "--no-default-ro") == 0) {
            cfg.include_default_system_ro = false;
            continue;
        }
        if (strcmp(arg, "--no-landlock") == 0) {
            cfg.enable_landlock = false;
            continue;
        }
        if (strcmp(arg, "--no-seccomp") == 0) {
            cfg.enable_seccomp = false;
            continue;
        }
        if (strcmp(arg, "--mode") == 0 && i + 1 < argc) {
            if (lume_sandbox_parse_mode(argv[++i], &cfg.mode) != 0) {
                fprintf(stderr, "lume-sandbox-exec: invalid --mode value: %s\n", argv[i]);
                return 2;
            }
            continue;
        }
        if (strcmp(arg, "--ro") == 0 && i + 1 < argc) {
            if (ro_count >= LUME_SANDBOX_MAX_PATHS) {
                fprintf(stderr, "lume-sandbox-exec: too many --ro paths (max %u)\n",
                        LUME_SANDBOX_MAX_PATHS);
                return 2;
            }
            ro_paths[ro_count++] = argv[++i];
            continue;
        }
        if (strcmp(arg, "--rw") == 0 && i + 1 < argc) {
            if (rw_count >= LUME_SANDBOX_MAX_PATHS) {
                fprintf(stderr, "lume-sandbox-exec: too many --rw paths (max %u)\n",
                        LUME_SANDBOX_MAX_PATHS);
                return 2;
            }
            rw_paths[rw_count++] = argv[++i];
            continue;
        }
        if (strcmp(arg, "--keep-fd") == 0 && i + 1 < argc) {
            uint32_t fd_u32 = 0u;
            if (parse_u32(argv[++i], &fd_u32) != 0 || fd_u32 > (uint32_t)INT_MAX) {
                fprintf(stderr, "lume-sandbox-exec: invalid --keep-fd: %s\n", argv[i]);
                return 2;
            }
            if (keep_count >= LUME_SANDBOX_MAX_KEEP_FDS) {
                fprintf(stderr, "lume-sandbox-exec: too many --keep-fd entries (max %u)\n",
                        LUME_SANDBOX_MAX_KEEP_FDS);
                return 2;
            }
            keep_fds[keep_count++] = (int)fd_u32;
            continue;
        }
        if (strcmp(arg, "--max-fds") == 0 && i + 1 < argc) {
            uint32_t v = 0u;
            if (parse_u32(argv[++i], &v) != 0 || v == 0u) {
                fprintf(stderr, "lume-sandbox-exec: invalid --max-fds: %s\n", argv[i]);
                return 2;
            }
            cfg.max_open_fds = v;
            continue;
        }
        if (strcmp(arg, "--max-as-mb") == 0 && i + 1 < argc) {
            uint32_t mb = 0u;
            if (parse_u32(argv[++i], &mb) != 0 || mb == 0u) {
                fprintf(stderr, "lume-sandbox-exec: invalid --max-as-mb: %s\n", argv[i]);
                return 2;
            }
            cfg.max_address_space_bytes = (uint64_t)mb * 1024ULL * 1024ULL;
            continue;
        }
        fprintf(stderr, "lume-sandbox-exec: unknown or incomplete option: %s\n", arg);
        print_usage(stderr);
        return 2;
    }

    if (do_probe) {
        LumeSandboxReport rep;
        if (lume_sandbox_probe_support(&rep) != 0) {
            fprintf(stderr, "lume-sandbox-exec: probe failed\n");
            return 1;
        }
        if (as_json) {
            char json[1024];
            if (lume_sandbox_format_report_json(&rep, json, sizeof(json)) != 0) {
                return 1;
            }
            printf("%s\n", json);
        } else {
            printf("supported_mask=0x%x landlock_abi=%d detail=%s\n",
                   rep.supported_features, rep.landlock_abi, rep.detail);
        }
        return 0;
    }

    if (cmd_idx < 0 || cmd_idx >= argc || argv[cmd_idx][0] == '\0') {
        fprintf(stderr, "lume-sandbox-exec: missing command after '--'\n");
        print_usage(stderr);
        return 2;
    }

#if defined(_WIN32)
    fprintf(stderr, "lume-sandbox-exec: execve sandboxing is not supported on Windows (ENOTSUP)\n");
    return 126;
#else
    char resolved_exe[4096];
    int rrc = resolve_executable(argv[cmd_idx], resolved_exe, sizeof(resolved_exe));
    if (rrc != 0) {
        fprintf(stderr, "lume-sandbox-exec: cannot execute '%s': %s\n",
                argv[cmd_idx], strerror(-rrc));
        return 127;
    }

    /* Allow executing the resolved single binary file itself under Landlock even
     * when it resides outside /usr (e.g. a local build directory), without opening
     * its parent directory or granting execute on --rw directories. */
    if (cfg.mode != LUME_SANDBOX_MODE_OFF && cfg.enable_landlock) {
        bool already_listed = false;
        for (size_t i = 0u; i < ro_count; ++i) {
            if (strcmp(ro_paths[i], resolved_exe) == 0) {
                already_listed = true;
                break;
            }
        }
        if (!already_listed) {
            if (ro_count >= LUME_SANDBOX_MAX_PATHS) {
                fprintf(stderr, "lume-sandbox-exec: no room for target binary in --ro list\n");
                return 2;
            }
            ro_paths[ro_count++] = resolved_exe;
        }
    }

    cfg.ro_paths = ro_paths;
    cfg.ro_path_count = ro_count;
    cfg.rw_paths = rw_paths;
    cfg.rw_path_count = rw_count;
    cfg.keep_fds = keep_fds;
    cfg.keep_fd_count = keep_count;

    LumeSandboxReport rep;
    int arc = lume_sandbox_apply(&cfg, &rep);
    if (arc != 0) {
        char json[1024];
        if (lume_sandbox_format_report_json(&rep, json, sizeof(json)) == 0) {
            fprintf(stderr, "lume-sandbox-exec: sandbox failed (%d: %s): %s\n",
                    arc, strerror(-arc), json);
        } else {
            fprintf(stderr, "lume-sandbox-exec: sandbox failed (%d: %s)\n",
                    arc, strerror(-arc));
        }
        return 126;
    }

    if (verbose) {
        char json[1024];
        if (lume_sandbox_format_report_json(&rep, json, sizeof(json)) == 0) {
            fprintf(stderr, "%s\n", json);
        }
    }

    execv(resolved_exe, &argv[cmd_idx]);
    int err = errno;
    fprintf(stderr, "lume-sandbox-exec: execv('%s') failed: %s\n",
            resolved_exe, strerror(err));
    return (err == ENOENT) ? 127 : 126;
#endif
}
