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
 *      deny-by-default filesystem confinement; allow read/exec only on
 *      exec-capable system library/bin dirs (/usr, /lib, /lib64, /bin, /sbin)
 *      and executable caller ro_paths[] files, read-only data (no execute) on
 *      /etc/ld.so.cache, /etc/ssl/certs, /etc/hosts, /etc/nsswitch.conf,
 *      /etc/resolv.conf, /dev/urandom, /proc/self (single-PID scope across
 *      execve(), not forked child PIDs), and caller ro_paths[] dirs/data
 *      files, plus RW (no execute) on /dev/null sink and caller rw_paths[].
 *      Persists across execve().
 *   6. Linux Seccomp-BPF denylist (strict AUDIT_ARCH validation + x32 reject,
 *      installed with SECCOMP_FILTER_FLAG_TSYNC when supported): returns EPERM
 *      on 22 dangerous kernel/exfil/debug syscalls (ptrace, process_vm_readv,
 *      process_vm_writev, open_by_handle_at, io_uring_setup, kexec_load,
 *      kexec_file_load, bpf, perf_event_open, mount, umount2, pivot_root,
 *      swapon, swapoff, init_module, finit_module, delete_module, acct,
 *      keyctl, add_key, request_key, userfaultfd). Persists across execve().
 *
 * Threading requirement:
 *   lume_sandbox_apply() MUST be called while the process is single-threaded
 *   (before spawning worker threads) because Linux Landlock confines only the
 *   calling thread and future descendants. On Linux, /proc/self/task is
 *   checked at runtime and multi-threaded callers fail closed with -EBUSY.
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

    /* Additional read-only filesystem paths. Directories and non-executable
     * files receive read-only access (no FS_EXECUTE); executable regular files
     * ((st_mode & 0111) != 0) receive read + execute. Paths must already exist
     * and must not resolve to "/". */
    const char *const *ro_paths;
    size_t ro_path_count;

    /* Read-write (non-executable) filesystem paths (work dirs, socket dirs,
     * explicit device nodes). Paths must already exist and must not resolve
     * to "/". */
    const char *const *rw_paths;
    size_t rw_path_count;

    /* Inherited file descriptors (> 2) to preserve across FD hygiene sweep.
     * FDs 0, 1, 2 are always preserved. When max_open_fds > 0, every entry
     * must satisfy keep_fds[i] < max_open_fds. */
    const int *keep_fds;
    size_t keep_fd_count;

    /* Optional RLIMIT_NOFILE cap (0 = unchanged; when non-zero, must be >= 8
     * and > max(keep_fds)). Monotonically clamped so inherited limits are
     * never raised. */
    uint32_t max_open_fds;

    /* Optional RLIMIT_AS cap in bytes (0 = unchanged). Monotonically clamped
     * so inherited limits are never raised. Do not set a tight cap when
     * running under AddressSanitizer (ASan maps multi-TB shadow memory). */
    uint64_t max_address_space_bytes;

    /* Include standard Linux runtime paths: exec-capable system dirs (/usr,
     * /lib, /lib64, /bin, /sbin), read-only data (/etc/ld.so.cache,
     * /etc/ssl/certs, /etc/hosts, /etc/nsswitch.conf, /etc/resolv.conf,
     * /dev/urandom, /proc/self), and /dev/null RW sink. Default: true. */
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
