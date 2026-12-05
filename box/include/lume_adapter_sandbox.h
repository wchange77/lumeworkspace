/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume_adapter_sandbox.h — Unprivileged Linux process sandbox for LumeWorkspace
 * separate-process adapters (capture, stream, airplay, miracast, remote, and
 * third-party helpers like ffmpeg / mediamtx / uxplay).
 *
 * Security layers (100% rootless on Linux >= 5.13; portable ENOTSUP reporting
 * on macOS/Windows):
 *   1. FD hygiene: close all inherited FDs > 2 except explicit keep_fds[].
 *   2. Core & dumpability: RLIMIT_CORE = 0 and PR_SET_DUMPABLE = 0.
 *   3. Privilege lock: PR_CAP_AMBIENT_CLEAR_ALL and PR_SET_NO_NEW_PRIVS = 1.
 *   4. Resource caps: optional RLIMIT_NOFILE and RLIMIT_AS.
 *   5. Linux Landlock LSM (ABI v1–v4 auto-negotiated via direct syscalls):
 *      deny-by-default filesystem confinement; allow RO/exec only on standard
 *      runtime paths + caller ro_paths[], and RW (without execute) only on
 *      caller rw_paths[]. Persists across execve().
 *   6. Linux Seccomp-BPF denylist (strict AUDIT_ARCH validation + x32 reject):
 *      returns EPERM on kernel/exfil/debug syscalls (ptrace, kexec_load,
 *      kexec_file_load, bpf, perf_event_open, mount, umount2, pivot_root,
 *      swapon, swapoff, init_module, finit_module, delete_module, acct,
 *      keyctl, add_key, request_key, userfaultfd). Persists across execve().
 *
 * Threading requirement:
 *   lume_sandbox_apply() MUST be called while the process is single-threaded
 *   (before spawning worker threads) because Linux Landlock and seccomp
 *   filters apply to the calling thread and future descendants.
 */

#ifndef LUME_ADAPTER_SANDBOX_H
#define LUME_ADAPTER_SANDBOX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LUME_SANDBOX_MAX_PATHS    64u
#define LUME_SANDBOX_MAX_KEEP_FDS 64u
#define LUME_SANDBOX_DETAIL_CAP   256u

typedef enum LumeSandboxMode {
    LUME_SANDBOX_MODE_OFF         = 0,
    LUME_SANDBOX_MODE_BEST_EFFORT = 1,
    LUME_SANDBOX_MODE_STRICT      = 2
} LumeSandboxMode;

typedef enum LumeSandboxFeatureBits {
    LUME_SANDBOX_FEAT_NONE         = 0u,
    LUME_SANDBOX_FEAT_FD_HYGIENE   = (1u << 0),
    LUME_SANDBOX_FEAT_CORE_LIMIT   = (1u << 1),
    LUME_SANDBOX_FEAT_DUMPABLE     = (1u << 2),
    LUME_SANDBOX_FEAT_NO_NEW_PRIVS = (1u << 3),
    LUME_SANDBOX_FEAT_AMBIENT_CAPS = (1u << 4),
    LUME_SANDBOX_FEAT_RLIMITS      = (1u << 5),
    LUME_SANDBOX_FEAT_LANDLOCK     = (1u << 6),
    LUME_SANDBOX_FEAT_SECCOMP      = (1u << 7)
} LumeSandboxFeatureBits;

typedef struct LumeSandboxConfig {
    LumeSandboxMode mode;

    /* Additional read-only (and execute-capable) filesystem paths.
     * Paths must already exist and must not resolve to "/". */
    const char *const *ro_paths;
    size_t ro_path_count;

    /* Read-write (non-executable) filesystem paths (work dirs, socket dirs,
     * explicit device nodes). Paths must already exist and must not resolve
     * to "/". */
    const char *const *rw_paths;
    size_t rw_path_count;

    /* Inherited file descriptors (> 2) to preserve across FD hygiene sweep.
     * FDs 0, 1, 2 are always preserved. */
    const int *keep_fds;
    size_t keep_fd_count;

    /* Optional RLIMIT_NOFILE cap (0 = unchanged). Clamped to current rlim_max. */
    uint32_t max_open_fds;

    /* Optional RLIMIT_AS cap in bytes (0 = unchanged). Do not set a tight cap
     * when running under AddressSanitizer (ASan maps multi-TB shadow memory). */
    uint64_t max_address_space_bytes;

    /* Include standard Linux runtime RO paths (/usr, /lib, /lib64, /bin,
     * /sbin, /etc/ld.so.cache, /etc/ssl/certs, /dev/null, /dev/urandom,
     * /proc/self). Default: true. */
    bool include_default_system_ro;

    /* Enable Landlock LSM filesystem confinement. Default: true. */
    bool enable_landlock;

    /* Enable Seccomp-BPF dangerous-syscall denylist. Default: true. */
    bool enable_seccomp;
} LumeSandboxConfig;

typedef struct LumeSandboxReport {
    LumeSandboxMode mode;
    uint32_t supported_features;
    uint32_t applied_features;
    uint32_t skipped_features;
    int landlock_abi; /* >= 1 when Landlock is available, 0 otherwise */
    uint32_t closed_fds;
    int last_errno;
    char detail[LUME_SANDBOX_DETAIL_CAP];
} LumeSandboxReport;

/* Populates cfg with secure defaults (mode = LUME_SANDBOX_MODE_BEST_EFFORT,
 * default system RO paths, Landlock + Seccomp enabled, no extra caps). */
void lume_sandbox_default_config(LumeSandboxConfig *cfg);

/* Parses "off" | "best-effort" | "strict" into out_mode. Returns 0 or -EINVAL. */
int lume_sandbox_parse_mode(const char *str, LumeSandboxMode *out_mode);

/* Returns static canonical name ("off", "best-effort", "strict", or "unknown"). */
const char *lume_sandbox_mode_name(LumeSandboxMode mode);

/* Non-mutating probe of host sandbox capabilities (populates supported_features,
 * landlock_abi, and human-readable detail). Returns 0 or -EINVAL. */
int lume_sandbox_probe_support(LumeSandboxReport *out_report);

/* Closes all open FDs > 2 except those listed in keep_fds[0..keep_fd_count-1].
 * Optionally writes the number of closed FDs (best-effort count on close_range
 * kernels without /proc) to out_closed. Returns 0 or negative errno. */
int lume_sandbox_close_unlisted_fds(const int *keep_fds,
                                    size_t keep_fd_count,
                                    uint32_t *out_closed);

/* Applies the configured sandbox irreversibly to the current process.
 *   - LUME_SANDBOX_MODE_OFF: no-op, returns 0.
 *   - LUME_SANDBOX_MODE_BEST_EFFORT: applies all supported layers; degrades
 *     gracefully if kernel/OS lacks Landlock/Seccomp/prctl (reports skipped
 *     features and last_errno = ENOTSUP), still failing on invalid config or
 *     missing caller paths.
 *   - LUME_SANDBOX_MODE_STRICT: fails closed (negative errno, e.g. -ENOTSUP)
 *     if any enabled security layer is unsupported or fails to apply.
 */
int lume_sandbox_apply(const LumeSandboxConfig *cfg,
                       LumeSandboxReport *out_report);

/* Formats a LumeSandboxReport as a single-line JSON object.
 * Returns 0 on success, -EINVAL on bad arguments, -ENOSPC if buf is too small. */
int lume_sandbox_format_report_json(const LumeSandboxReport *report,
                                    char *buf,
                                    size_t buf_cap);

#ifdef __cplusplus
}
#endif

#endif /* LUME_ADAPTER_SANDBOX_H */
