/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * lume_adapter_sandbox.c — Unprivileged Linux process sandbox implementation
 * (FD hygiene, RLIMIT_CORE/NOFILE/AS, PR_SET_DUMPABLE, PR_CAP_AMBIENT,
 * PR_SET_NO_NEW_PRIVS, Landlock LSM ABI v1–v4, Seccomp-BPF denylist) with
 * portable ENOTSUP reporting on macOS/Windows.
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
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !defined(_WIN32)
#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__linux__)
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>

/* Direct syscall numbers with fallbacks for older libc/kernel headers.
 * Linux x86_64 and aarch64 share the asm-generic numbering >= 436. */
#ifdef SYS_close_range
#define LUME_SYS_CLOSE_RANGE SYS_close_range
#else
#define LUME_SYS_CLOSE_RANGE 436
#endif

#ifdef SYS_landlock_create_ruleset
#define LUME_SYS_LL_CREATE_RULESET SYS_landlock_create_ruleset
#else
#define LUME_SYS_LL_CREATE_RULESET 444
#endif

#ifdef SYS_landlock_add_rule
#define LUME_SYS_LL_ADD_RULE SYS_landlock_add_rule
#else
#define LUME_SYS_LL_ADD_RULE 445
#endif

#ifdef SYS_landlock_restrict_self
#define LUME_SYS_LL_RESTRICT_SELF SYS_landlock_restrict_self
#else
#define LUME_SYS_LL_RESTRICT_SELF 446
#endif

#ifndef PR_SET_NO_NEW_PRIVS
#define PR_SET_NO_NEW_PRIVS 38
#endif
#ifndef PR_GET_NO_NEW_PRIVS
#define PR_GET_NO_NEW_PRIVS 39
#endif
#ifndef PR_CAP_AMBIENT
#define PR_CAP_AMBIENT 47
#endif
#ifndef PR_CAP_AMBIENT_IS_SET
#define PR_CAP_AMBIENT_IS_SET 1
#endif
#ifndef PR_CAP_AMBIENT_CLEAR_ALL
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#endif

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif
#ifndef SECCOMP_SET_MODE_FILTER
#define SECCOMP_SET_MODE_FILTER 1
#endif
#ifndef SECCOMP_GET_ACTION_AVAIL
#define SECCOMP_GET_ACTION_AVAIL 2
#endif
#ifndef SECCOMP_FILTER_FLAG_TSYNC
#define SECCOMP_FILTER_FLAG_TSYNC (1UL << 0)
#endif

/* Self-contained Landlock UAPI ABI v1–v4 definitions (zero header dep). */
#define LUME_LL_CREATE_RULESET_VERSION (1U << 0)
#define LUME_LL_RULE_PATH_BENEATH      1U

#define LUME_LL_FS_EXECUTE     (1ULL << 0)
#define LUME_LL_FS_WRITE_FILE  (1ULL << 1)
#define LUME_LL_FS_READ_FILE   (1ULL << 2)
#define LUME_LL_FS_READ_DIR    (1ULL << 3)
#define LUME_LL_FS_REMOVE_DIR  (1ULL << 4)
#define LUME_LL_FS_REMOVE_FILE (1ULL << 5)
#define LUME_LL_FS_MAKE_CHAR   (1ULL << 6)
#define LUME_LL_FS_MAKE_DIR    (1ULL << 7)
#define LUME_LL_FS_MAKE_REG    (1ULL << 8)
#define LUME_LL_FS_MAKE_SOCK   (1ULL << 9)
#define LUME_LL_FS_MAKE_FIFO   (1ULL << 10)
#define LUME_LL_FS_MAKE_BLOCK  (1ULL << 11)
#define LUME_LL_FS_MAKE_SYM    (1ULL << 12)
#define LUME_LL_FS_REFER       (1ULL << 13)
#define LUME_LL_FS_TRUNCATE    (1ULL << 14)

struct lume_ll_ruleset_attr {
    uint64_t handled_access_fs;
};

_Static_assert(sizeof(struct lume_ll_ruleset_attr) == 8u,
               "landlock_ruleset_attr (FS-only) must be 8 bytes");

struct lume_ll_path_beneath_attr {
    uint64_t allowed_access;
    int32_t parent_fd;
} __attribute__((packed));

_Static_assert(sizeof(struct lume_ll_path_beneath_attr) == 12u,
               "landlock_path_beneath_attr wire size must be 12 bytes");

#if defined(__x86_64__)
#define LUME_SECCOMP_SUPPORTED_ARCH 1
#define LUME_SECCOMP_AUDIT_ARCH     AUDIT_ARCH_X86_64
#define LUME_SECCOMP_REJECT_X32     1
#define LUME_X32_SYSCALL_BIT        0x40000000U
#elif defined(__aarch64__)
#define LUME_SECCOMP_SUPPORTED_ARCH 1
#define LUME_SECCOMP_AUDIT_ARCH     AUDIT_ARCH_AARCH64
#define LUME_SECCOMP_REJECT_X32     0
#else
#define LUME_SECCOMP_SUPPORTED_ARCH 0
#endif

#endif /* __linux__ */

static void set_detail(LumeSandboxReport *rep, const char *msg) {
    if (!rep || !msg) {
        return;
    }
    (void)snprintf(rep->detail, sizeof(rep->detail), "%s", msg);
}

static bool path_is_syntactic_root(const char *p) {
    if (!p || p[0] != '/') {
        return false;
    }
    for (const char *c = p; *c != '\0'; ++c) {
        if (*c != '/') {
            return false;
        }
    }
    return true;
}

static int validate_path_list(const char *const *paths, size_t count) {
    if (count > LUME_SANDBOX_MAX_PATHS) {
        return -EINVAL;
    }
    if (count > 0u && paths == NULL) {
        return -EINVAL;
    }
    for (size_t i = 0u; i < count; ++i) {
        if (!paths[i] || paths[i][0] == '\0') {
            return -EINVAL;
        }
        if (strlen(paths[i]) >= 4096u) {
            return -ENAMETOOLONG;
        }
        if (path_is_syntactic_root(paths[i])) {
            return -EINVAL;
        }
    }
    return 0;
}

static int validate_config(const LumeSandboxConfig *cfg) {
    if (!cfg) {
        return -EINVAL;
    }
    if (cfg->mode != LUME_SANDBOX_MODE_OFF &&
        cfg->mode != LUME_SANDBOX_MODE_BEST_EFFORT &&
        cfg->mode != LUME_SANDBOX_MODE_STRICT) {
        return -EINVAL;
    }
    int rc = validate_path_list(cfg->ro_paths, cfg->ro_path_count);
    if (rc != 0) {
        return rc;
    }
    rc = validate_path_list(cfg->rw_paths, cfg->rw_path_count);
    if (rc != 0) {
        return rc;
    }
    if (cfg->max_open_fds > 0u && cfg->max_open_fds < 8u) {
        return -EINVAL;
    }
    if (cfg->keep_fd_count > LUME_SANDBOX_MAX_KEEP_FDS) {
        return -EINVAL;
    }
    if (cfg->keep_fd_count > 0u && cfg->keep_fds == NULL) {
        return -EINVAL;
    }
    for (size_t i = 0u; i < cfg->keep_fd_count; ++i) {
        if (cfg->keep_fds[i] < 0) {
            return -EINVAL;
        }
        if (cfg->max_open_fds > 0u && (uint32_t)cfg->keep_fds[i] >= cfg->max_open_fds) {
            return -EINVAL;
        }
    }
    return 0;
}

void lume_sandbox_default_config(LumeSandboxConfig *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->mode = LUME_SANDBOX_MODE_BEST_EFFORT;
    cfg->include_default_system_ro = true;
    cfg->enable_landlock = true;
    cfg->enable_seccomp = true;
}

int lume_sandbox_parse_mode(const char *str, LumeSandboxMode *out_mode) {
    if (!str || !out_mode) {
        return -EINVAL;
    }
    if (strcmp(str, "off") == 0) {
        *out_mode = LUME_SANDBOX_MODE_OFF;
        return 0;
    }
    if (strcmp(str, "best-effort") == 0 || strcmp(str, "best_effort") == 0) {
        *out_mode = LUME_SANDBOX_MODE_BEST_EFFORT;
        return 0;
    }
    if (strcmp(str, "strict") == 0) {
        *out_mode = LUME_SANDBOX_MODE_STRICT;
        return 0;
    }
    return -EINVAL;
}

const char *lume_sandbox_mode_name(LumeSandboxMode mode) {
    switch (mode) {
        case LUME_SANDBOX_MODE_OFF:
            return "off";
        case LUME_SANDBOX_MODE_BEST_EFFORT:
            return "best-effort";
        case LUME_SANDBOX_MODE_STRICT:
            return "strict";
        default:
            return "unknown";
    }
}

#if !defined(_WIN32)
static int prepare_sorted_keep_fds(const int *keep_fds,
                                   size_t keep_fd_count,
                                   int out_sorted[LUME_SANDBOX_MAX_KEEP_FDS],
                                   size_t *out_len) {
    if (keep_fd_count > LUME_SANDBOX_MAX_KEEP_FDS) {
        return -EINVAL;
    }
    if (keep_fd_count > 0u && !keep_fds) {
        return -EINVAL;
    }
    size_t n = 0u;
    for (size_t i = 0u; i < keep_fd_count; ++i) {
        if (keep_fds[i] < 0) {
            return -EINVAL;
        }
        if (keep_fds[i] <= 2) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0u; j < n; ++j) {
            if (out_sorted[j] == keep_fds[i]) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            out_sorted[n++] = keep_fds[i];
        }
    }
    /* Insertion sort (n <= 64). */
    for (size_t i = 1u; i < n; ++i) {
        int key = out_sorted[i];
        size_t j = i;
        while (j > 0u && out_sorted[j - 1u] > key) {
            out_sorted[j] = out_sorted[j - 1u];
            --j;
        }
        out_sorted[j] = key;
    }
    *out_len = n;
    return 0;
}

static bool fd_in_sorted(const int *sorted, size_t n, int fd) {
    for (size_t i = 0u; i < n; ++i) {
        if (sorted[i] == fd) {
            return true;
        }
        if (sorted[i] > fd) {
            return false;
        }
    }
    return false;
}

static bool parse_nonneg_fd(const char *name, int *out_fd) {
    if (!name || name[0] == '\0' || !out_fd) {
        return false;
    }
    long val = 0;
    for (const char *p = name; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        if (val > (INT_MAX - (*p - '0')) / 10) {
            return false;
        }
        val = val * 10 + (*p - '0');
    }
    *out_fd = (int)val;
    return true;
}

#if defined(__linux__)
static bool count_unlisted_fds_in_dir(const char *fd_dir,
                                      const int *sorted,
                                      size_t sorted_n,
                                      uint32_t *out_count) {
    DIR *d = opendir(fd_dir);
    if (!d) {
        return false;
    }
    int dfd = dirfd(d);
    uint32_t count = 0u;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        int fd = -1;
        if (!parse_nonneg_fd(ent->d_name, &fd)) {
            continue;
        }
        if (fd <= 2 || fd == dfd || fd_in_sorted(sorted, sorted_n, fd)) {
            continue;
        }
        count++;
    }
    closedir(d);
    if (out_count) {
        *out_count = count;
    }
    return true;
}
#endif

static bool close_unlisted_via_fd_dir(const char *fd_dir,
                                      const int *sorted,
                                      size_t sorted_n,
                                      uint32_t *out_closed) {
    uint32_t closed_total = 0u;
    for (unsigned pass = 0u; pass < 128u; ++pass) {
        DIR *d = opendir(fd_dir);
        if (!d) {
            if (out_closed) {
                *out_closed = closed_total;
            }
            return false;
        }
        int dfd = dirfd(d);
        int batch[256];
        size_t batch_n = 0u;
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            int fd = -1;
            if (!parse_nonneg_fd(ent->d_name, &fd)) {
                continue;
            }
            if (fd <= 2 || fd == dfd || fd_in_sorted(sorted, sorted_n, fd)) {
                continue;
            }
            if (batch_n < (sizeof(batch) / sizeof(batch[0]))) {
                batch[batch_n++] = fd;
            }
        }
        closedir(d);
        if (batch_n == 0u) {
            if (out_closed) {
                *out_closed = closed_total;
            }
            return true;
        }
        for (size_t i = 0u; i < batch_n; ++i) {
            if (close(batch[i]) == 0) {
                closed_total++;
            }
        }
    }
    if (out_closed) {
        *out_closed = closed_total;
    }
    /* Exhausted pass cap with open FDs still present: trigger fallback sweep. */
    return false;
}

static void close_unlisted_bounded_fallback(const int *sorted,
                                            size_t sorted_n,
                                            uint32_t *out_closed) {
    /* shortcut: bounded fallback ceiling 65536 only reached when both
     * close_range(2) and /proc/self/fd (or /dev/fd) are unavailable. */
    long max_fd = sysconf(_SC_OPEN_MAX);
    if (max_fd < 0 || max_fd > 65536L) {
        max_fd = 65536L;
    }
    uint32_t closed = 0u;
    for (int fd = 3; fd < (int)max_fd; ++fd) {
        if (fd_in_sorted(sorted, sorted_n, fd)) {
            continue;
        }
        if (close(fd) == 0) {
            closed++;
        }
    }
    if (out_closed) {
        *out_closed = closed;
    }
}
#endif /* !_WIN32 */

int lume_sandbox_close_unlisted_fds(const int *keep_fds,
                                    size_t keep_fd_count,
                                    uint32_t *out_closed) {
    if (out_closed) {
        *out_closed = 0u;
    }
#if defined(_WIN32)
    (void)keep_fds;
    if (keep_fd_count > LUME_SANDBOX_MAX_KEEP_FDS ||
        (keep_fd_count > 0u && keep_fds == NULL)) {
        return -EINVAL;
    }
    return -ENOTSUP;
#else
    int sorted[LUME_SANDBOX_MAX_KEEP_FDS];
    size_t sorted_n = 0u;
    int rc = prepare_sorted_keep_fds(keep_fds, keep_fd_count, sorted, &sorted_n);
    if (rc != 0) {
        return rc;
    }

#if defined(__linux__)
    uint32_t pre_count = 0u;
    (void)count_unlisted_fds_in_dir("/proc/self/fd", sorted, sorted_n, &pre_count);

    bool close_range_ok = true;
    unsigned int low = 3u;
    for (size_t i = 0u; i < sorted_n; ++i) {
        unsigned int keep = (unsigned int)sorted[i];
        if (keep > low) {
            if (syscall(LUME_SYS_CLOSE_RANGE, low, keep - 1u, 0U) != 0) {
                close_range_ok = false;
                break;
            }
        }
        if (keep == UINT_MAX) {
            low = UINT_MAX;
            break;
        }
        low = keep + 1u;
    }
    if (close_range_ok && (sorted_n == 0u || (unsigned int)sorted[sorted_n - 1u] < UINT_MAX)) {
        if (syscall(LUME_SYS_CLOSE_RANGE, low, UINT_MAX, 0U) != 0) {
            close_range_ok = false;
        }
    }
    if (close_range_ok) {
        if (out_closed) {
            *out_closed = pre_count;
        }
        return 0;
    }
    if (close_unlisted_via_fd_dir("/proc/self/fd", sorted, sorted_n, out_closed)) {
        return 0;
    }
    close_unlisted_bounded_fallback(sorted, sorted_n, out_closed);
    return 0;
#else
    if (close_unlisted_via_fd_dir("/dev/fd", sorted, sorted_n, out_closed)) {
        return 0;
    }
    close_unlisted_bounded_fallback(sorted, sorted_n, out_closed);
    return 0;
#endif
#endif
}

#if defined(__linux__)
static int count_linux_threads(uint32_t *out_threads) {
    if (!out_threads) {
        return -EINVAL;
    }
    DIR *d = opendir("/proc/self/task");
    if (!d) {
        return -errno;
    }
    uint32_t count = 0u;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        int tid = -1;
        if (parse_nonneg_fd(ent->d_name, &tid) && tid > 0) {
            count++;
        }
    }
    closedir(d);
    if (count == 0u) {
        return -EIO;
    }
    *out_threads = count;
    return 0;
}

static int probe_landlock_abi(void) {
    long abi = syscall(LUME_SYS_LL_CREATE_RULESET, NULL, 0u, LUME_LL_CREATE_RULESET_VERSION);
    if (abi < 0) {
        return -errno;
    }
    if (abi > INT_MAX) {
        return INT_MAX;
    }
    return (int)abi;
}

static bool probe_seccomp_filter_support(void) {
#if !LUME_SECCOMP_SUPPORTED_ARCH
    return false;
#else
#ifdef SYS_seccomp
    uint32_t action = SECCOMP_RET_ERRNO;
    long r = syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0u, &action);
    if (r == 0) {
        return true;
    }
    if (errno == EOPNOTSUPP || errno == EINVAL) {
        return false;
    }
#endif
    /* Older kernel fallback: check CONFIG_SECCOMP via PR_GET_SECCOMP. */
    return prctl(PR_GET_SECCOMP, 0, 0, 0, 0) >= 0;
#endif
}

static uint64_t landlock_handled_fs_for_abi(int abi) {
    uint64_t fs = LUME_LL_FS_EXECUTE |
                  LUME_LL_FS_WRITE_FILE |
                  LUME_LL_FS_READ_FILE |
                  LUME_LL_FS_READ_DIR |
                  LUME_LL_FS_REMOVE_DIR |
                  LUME_LL_FS_REMOVE_FILE |
                  LUME_LL_FS_MAKE_CHAR |
                  LUME_LL_FS_MAKE_DIR |
                  LUME_LL_FS_MAKE_REG |
                  LUME_LL_FS_MAKE_SOCK |
                  LUME_LL_FS_MAKE_FIFO |
                  LUME_LL_FS_MAKE_BLOCK |
                  LUME_LL_FS_MAKE_SYM;
    if (abi >= 2) {
        fs |= LUME_LL_FS_REFER;
    }
    if (abi >= 3) {
        fs |= LUME_LL_FS_TRUNCATE;
    }
    return fs;
}

typedef enum LumeLandlockRuleKind {
    LUME_LL_RULE_KIND_RO_EXEC   = 0, /* Exec-capable system dirs (/usr, /lib, /bin, ...) */
    LUME_LL_RULE_KIND_RO_DATA   = 1, /* Read-only data paths (no FS_EXECUTE) */
    LUME_LL_RULE_KIND_CALLER_RO = 2, /* Caller --ro: exec only on executable regular files */
    LUME_LL_RULE_KIND_DEV_NULL  = 3, /* /dev/null RW sink (no FS_EXECUTE) */
    LUME_LL_RULE_KIND_RW        = 4  /* Writable dirs/files/sockets (W^X: no FS_EXECUTE) */
} LumeLandlockRuleKind;

static int landlock_add_path_rule(int ruleset_fd,
                                  const char *path,
                                  uint64_t handled_fs,
                                  LumeLandlockRuleKind kind,
                                  bool optional_missing,
                                  const struct stat *root_st) {
    int fd = open(path, O_PATH | O_CLOEXEC);
    if (fd < 0) {
        int err = errno;
        if (optional_missing && (err == ENOENT || err == ENOTDIR || err == ELOOP)) {
            return 0;
        }
        return -err;
    }

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }

    /* Defense in depth: never permit granting "/" (even via symlinks or "..")
     * as a Landlock ruleset root. */
    if (root_st && st.st_dev == root_st->st_dev && st.st_ino == root_st->st_ino) {
        close(fd);
        return -EINVAL;
    }

    uint64_t allowed = 0u;
    switch (kind) {
        case LUME_LL_RULE_KIND_DEV_NULL:
            /* /dev/null accepts writes/truncates safely (kernel discards data),
             * never execute. */
            allowed = (LUME_LL_FS_READ_FILE | LUME_LL_FS_WRITE_FILE | LUME_LL_FS_TRUNCATE) &
                      handled_fs;
            break;
        case LUME_LL_RULE_KIND_RW:
            if (S_ISDIR(st.st_mode)) {
                /* Writable directories enforce W^X (no FS_EXECUTE) and deny mknod. */
                allowed = (LUME_LL_FS_READ_FILE |
                           LUME_LL_FS_WRITE_FILE |
                           LUME_LL_FS_READ_DIR |
                           LUME_LL_FS_REMOVE_DIR |
                           LUME_LL_FS_REMOVE_FILE |
                           LUME_LL_FS_MAKE_DIR |
                           LUME_LL_FS_MAKE_REG |
                           LUME_LL_FS_MAKE_SOCK |
                           LUME_LL_FS_MAKE_FIFO |
                           LUME_LL_FS_MAKE_SYM |
                           LUME_LL_FS_REFER |
                           LUME_LL_FS_TRUNCATE) &
                          handled_fs;
            } else {
                allowed = (LUME_LL_FS_READ_FILE | LUME_LL_FS_WRITE_FILE | LUME_LL_FS_TRUNCATE) &
                          handled_fs;
            }
            break;
        case LUME_LL_RULE_KIND_RO_EXEC:
            if (S_ISDIR(st.st_mode)) {
                allowed = (LUME_LL_FS_EXECUTE | LUME_LL_FS_READ_FILE | LUME_LL_FS_READ_DIR) &
                          handled_fs;
            } else {
                allowed = (LUME_LL_FS_EXECUTE | LUME_LL_FS_READ_FILE) & handled_fs;
            }
            break;
        case LUME_LL_RULE_KIND_RO_DATA:
            if (S_ISDIR(st.st_mode)) {
                allowed = (LUME_LL_FS_READ_FILE | LUME_LL_FS_READ_DIR) & handled_fs;
            } else {
                allowed = LUME_LL_FS_READ_FILE & handled_fs;
            }
            break;
        case LUME_LL_RULE_KIND_CALLER_RO:
            if (S_ISDIR(st.st_mode)) {
                /* Caller RO directories are data-only (no blanket FS_EXECUTE). */
                allowed = (LUME_LL_FS_READ_FILE | LUME_LL_FS_READ_DIR) & handled_fs;
            } else if (S_ISREG(st.st_mode) && (st.st_mode & 0111) != 0) {
                allowed = (LUME_LL_FS_EXECUTE | LUME_LL_FS_READ_FILE) & handled_fs;
            } else {
                allowed = LUME_LL_FS_READ_FILE & handled_fs;
            }
            break;
    }

    struct lume_ll_path_beneath_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.allowed_access = allowed;
    attr.parent_fd = fd;

    long rc = syscall(LUME_SYS_LL_ADD_RULE, ruleset_fd, LUME_LL_RULE_PATH_BENEATH, &attr, 0U);
    int saved = (rc == 0) ? 0 : errno;
    close(fd);
    return (saved == 0) ? 0 : -saved;
}

static int apply_landlock(const LumeSandboxConfig *cfg, int *out_abi) {
    int abi = probe_landlock_abi();
    if (abi < 0) {
        if (abi == -ENOSYS || abi == -EOPNOTSUPP) {
            return -ENOTSUP;
        }
        return abi;
    }
    if (out_abi) {
        *out_abi = abi;
    }

    struct stat root_st;
    if (stat("/", &root_st) != 0) {
        return -errno;
    }

    uint64_t handled_fs = landlock_handled_fs_for_abi(abi);
    struct lume_ll_ruleset_attr attr;
    memset(&attr, 0, sizeof(attr));
    attr.handled_access_fs = handled_fs;

    long ruleset_fd = syscall(LUME_SYS_LL_CREATE_RULESET, &attr, sizeof(attr), 0U);
    if (ruleset_fd < 0) {
        int err = errno;
        if (err == ENOSYS || err == EOPNOTSUPP) {
            return -ENOTSUP;
        }
        return -err;
    }

    int rc = 0;
    if (cfg->include_default_system_ro) {
        static const char *const k_default_ro_exec[] = {
            "/usr",
            "/lib",
            "/lib64",
            "/bin",
            "/sbin"
        };
        for (size_t i = 0u; i < (sizeof(k_default_ro_exec) / sizeof(k_default_ro_exec[0])); ++i) {
            rc = landlock_add_path_rule((int)ruleset_fd, k_default_ro_exec[i], handled_fs,
                                        LUME_LL_RULE_KIND_RO_EXEC, true, &root_st);
            if (rc != 0) {
                goto out_close;
            }
        }
        static const char *const k_default_ro_data[] = {
            "/etc/ld.so.cache",
            "/etc/ssl/certs",
            "/etc/hosts",
            "/etc/nsswitch.conf",
            "/etc/resolv.conf",
            "/dev/urandom",
            "/proc/self"
        };
        for (size_t i = 0u; i < (sizeof(k_default_ro_data) / sizeof(k_default_ro_data[0])); ++i) {
            rc = landlock_add_path_rule((int)ruleset_fd, k_default_ro_data[i], handled_fs,
                                        LUME_LL_RULE_KIND_RO_DATA, true, &root_st);
            if (rc != 0) {
                goto out_close;
            }
        }
        rc = landlock_add_path_rule((int)ruleset_fd, "/dev/null", handled_fs,
                                    LUME_LL_RULE_KIND_DEV_NULL, true, &root_st);
        if (rc != 0) {
            goto out_close;
        }
    }

    for (size_t i = 0u; i < cfg->ro_path_count; ++i) {
        rc = landlock_add_path_rule((int)ruleset_fd, cfg->ro_paths[i], handled_fs,
                                    LUME_LL_RULE_KIND_CALLER_RO, false, &root_st);
        if (rc != 0) {
            goto out_close;
        }
    }

    for (size_t i = 0u; i < cfg->rw_path_count; ++i) {
        rc = landlock_add_path_rule((int)ruleset_fd, cfg->rw_paths[i], handled_fs,
                                    LUME_LL_RULE_KIND_RW, false, &root_st);
        if (rc != 0) {
            goto out_close;
        }
    }

    if (syscall(LUME_SYS_LL_RESTRICT_SELF, (int)ruleset_fd, 0U) != 0) {
        rc = -errno;
    }

out_close:
    close((int)ruleset_fd);
    return rc;
}

static int apply_seccomp_denylist(void) {
#if !LUME_SECCOMP_SUPPORTED_ARCH
    return -ENOTSUP;
#else
    /* Denied dangerous kernel/debug/exfil syscalls (return EPERM). */
    static const uint32_t k_denied_syscalls[] = {
#ifdef __NR_ptrace
        (uint32_t)__NR_ptrace,
#endif
#ifdef __NR_process_vm_readv
        (uint32_t)__NR_process_vm_readv,
#endif
#ifdef __NR_process_vm_writev
        (uint32_t)__NR_process_vm_writev,
#endif
#ifdef __NR_open_by_handle_at
        (uint32_t)__NR_open_by_handle_at,
#endif
#ifdef __NR_io_uring_setup
        (uint32_t)__NR_io_uring_setup,
#endif
#ifdef __NR_kexec_load
        (uint32_t)__NR_kexec_load,
#endif
#ifdef __NR_kexec_file_load
        (uint32_t)__NR_kexec_file_load,
#endif
#ifdef __NR_bpf
        (uint32_t)__NR_bpf,
#endif
#ifdef __NR_perf_event_open
        (uint32_t)__NR_perf_event_open,
#endif
#ifdef __NR_mount
        (uint32_t)__NR_mount,
#endif
#ifdef __NR_umount2
        (uint32_t)__NR_umount2,
#endif
#ifdef __NR_pivot_root
        (uint32_t)__NR_pivot_root,
#endif
#ifdef __NR_swapon
        (uint32_t)__NR_swapon,
#endif
#ifdef __NR_swapoff
        (uint32_t)__NR_swapoff,
#endif
#ifdef __NR_init_module
        (uint32_t)__NR_init_module,
#endif
#ifdef __NR_finit_module
        (uint32_t)__NR_finit_module,
#endif
#ifdef __NR_delete_module
        (uint32_t)__NR_delete_module,
#endif
#ifdef __NR_acct
        (uint32_t)__NR_acct,
#endif
#ifdef __NR_keyctl
        (uint32_t)__NR_keyctl,
#endif
#ifdef __NR_add_key
        (uint32_t)__NR_add_key,
#endif
#ifdef __NR_request_key
        (uint32_t)__NR_request_key,
#endif
#ifdef __NR_userfaultfd
        (uint32_t)__NR_userfaultfd,
#endif
    };

    const size_t n_denied = sizeof(k_denied_syscalls) / sizeof(k_denied_syscalls[0]);
    _Static_assert((sizeof(k_denied_syscalls) / sizeof(k_denied_syscalls[0])) > 0u,
                   "seccomp denylist must not be empty");
    _Static_assert((sizeof(k_denied_syscalls) / sizeof(k_denied_syscalls[0])) <= 200u,
                   "seccomp denylist jump offset must fit uint8_t");
    _Static_assert((sizeof(k_denied_syscalls) / sizeof(k_denied_syscalls[0])) + 10u <= 64u,
                   "seccomp BPF filter buffer too small");

    struct sock_filter filter[64];
    size_t idx = 0u;

    /* 1. Validate seccomp_data.arch strictly (blocks 32-bit compat syscall-table bypass). */
    filter[idx++] = (struct sock_filter)BPF_STMT(
        BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, arch));
    filter[idx++] = (struct sock_filter)BPF_JUMP(
        BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)LUME_SECCOMP_AUDIT_ARCH, 1u, 0u);
    filter[idx++] = (struct sock_filter)BPF_STMT(
        BPF_RET | BPF_K, (uint32_t)SECCOMP_RET_KILL_PROCESS);

    /* 2. Load seccomp_data.nr. */
    filter[idx++] = (struct sock_filter)BPF_STMT(
        BPF_LD | BPF_W | BPF_ABS, (uint32_t)offsetof(struct seccomp_data, nr));

#if LUME_SECCOMP_REJECT_X32
    /* 3. Reject x32 ABI syscalls on x86_64 (nr >= __X32_SYSCALL_BIT). */
    filter[idx++] = (struct sock_filter)BPF_JUMP(
        BPF_JMP | BPF_JGE | BPF_K, (uint32_t)LUME_X32_SYSCALL_BIT, 0u, 1u);
    filter[idx++] = (struct sock_filter)BPF_STMT(
        BPF_RET | BPF_K, (uint32_t)SECCOMP_RET_KILL_PROCESS);
#endif

    /* 4. Match each denied syscall -> jump to final RET_ERRNO(EPERM) instruction. */
    for (size_t i = 0u; i < n_denied; ++i) {
        uint8_t jt = (uint8_t)(n_denied - i);
        filter[idx++] = (struct sock_filter)BPF_JUMP(
            BPF_JMP | BPF_JEQ | BPF_K, k_denied_syscalls[i], jt, 0u);
    }

    /* 5. Default allow; matched denied syscalls land on EPERM return. */
    filter[idx++] = (struct sock_filter)BPF_STMT(
        BPF_RET | BPF_K, (uint32_t)SECCOMP_RET_ALLOW);
    filter[idx++] = (struct sock_filter)BPF_STMT(
        BPF_RET | BPF_K,
        (uint32_t)(SECCOMP_RET_ERRNO | ((uint32_t)EPERM & (uint32_t)SECCOMP_RET_DATA)));

    struct sock_fprog prog;
    memset(&prog, 0, sizeof(prog));
    prog.len = (unsigned short)idx;
    prog.filter = filter;

#ifdef SYS_seccomp
    errno = 0;
    long sr = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &prog);
    if (sr == 0) {
        return 0;
    }
    if (sr > 0) {
        /* A sibling thread prevented atomic TSYNC across the thread group. */
        return -EBUSY;
    }
    int serr = errno;
    if (serr != ENOSYS) {
        if (serr == EINVAL) {
            return -ENOTSUP;
        }
        return -serr;
    }
#endif

    errno = 0;
    if (prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog, 0, 0) != 0) {
        int err = errno;
        if (err == EINVAL || err == ENOSYS) {
            return -ENOTSUP;
        }
        return -err;
    }
    return 0;
#endif
}
#endif /* __linux__ */

#if !defined(_WIN32)
static int set_clamped_rlimit(int resource, uint64_t requested) {
    struct rlimit cur;
    if (getrlimit(resource, &cur) != 0) {
        return -errno;
    }
    rlim_t new_max = cur.rlim_max;
    if (requested < (uint64_t)RLIM_INFINITY &&
        (cur.rlim_max == RLIM_INFINITY || (rlim_t)requested < cur.rlim_max)) {
        new_max = (rlim_t)requested;
    }
    rlim_t new_cur = new_max;
    if (cur.rlim_cur != RLIM_INFINITY && cur.rlim_cur < new_cur) {
        new_cur = cur.rlim_cur;
    }
    struct rlimit next;
    next.rlim_cur = new_cur;
    next.rlim_max = new_max;
    if (setrlimit(resource, &next) != 0) {
        return -errno;
    }
    return 0;
}
#endif

int lume_sandbox_probe_support(LumeSandboxReport *out_report) {
    if (!out_report) {
        return -EINVAL;
    }
    memset(out_report, 0, sizeof(*out_report));

#if defined(__linux__)
    uint32_t sup = LUME_SANDBOX_FEAT_FD_HYGIENE |
                   LUME_SANDBOX_FEAT_CORE_LIMIT |
                   LUME_SANDBOX_FEAT_RLIMITS;

    if (prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) >= 0) {
        sup |= LUME_SANDBOX_FEAT_DUMPABLE;
    }
    if (prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) >= 0) {
        sup |= LUME_SANDBOX_FEAT_NO_NEW_PRIVS;
    }
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_IS_SET, 0, 0, 0) >= 0) {
        sup |= LUME_SANDBOX_FEAT_AMBIENT_CAPS;
    }

    int abi = probe_landlock_abi();
    if (abi >= 1) {
        sup |= LUME_SANDBOX_FEAT_LANDLOCK;
        out_report->landlock_abi = abi;
    }
    if (probe_seccomp_filter_support()) {
        sup |= LUME_SANDBOX_FEAT_SECCOMP;
    }

    out_report->supported_features = sup;
    (void)snprintf(out_report->detail, sizeof(out_report->detail),
                   "linux sandbox probe: landlock_abi=%d seccomp=%s",
                   out_report->landlock_abi,
                   (sup & LUME_SANDBOX_FEAT_SECCOMP) ? "yes" : "no");
    return 0;
#elif !defined(_WIN32)
    out_report->supported_features = LUME_SANDBOX_FEAT_FD_HYGIENE |
                                     LUME_SANDBOX_FEAT_CORE_LIMIT |
                                     LUME_SANDBOX_FEAT_RLIMITS;
    out_report->last_errno = ENOTSUP;
    set_detail(out_report, "non-Linux POSIX host: FD hygiene/rlimits available; Landlock/Seccomp unsupported (ENOTSUP)");
    return 0;
#else
    out_report->supported_features = LUME_SANDBOX_FEAT_NONE;
    out_report->last_errno = ENOTSUP;
    set_detail(out_report, "Windows host: Linux sandbox unsupported (ENOTSUP)");
    return 0;
#endif
}

int lume_sandbox_apply(const LumeSandboxConfig *cfg,
                       LumeSandboxReport *out_report) {
    LumeSandboxReport local_rep;
    LumeSandboxReport *rep = out_report ? out_report : &local_rep;
    memset(rep, 0, sizeof(*rep));

    int vrc = validate_config(cfg);
    if (vrc != 0) {
        rep->last_errno = -vrc;
        set_detail(rep, "invalid sandbox configuration");
        return vrc;
    }

    rep->mode = cfg->mode;
    if (cfg->mode == LUME_SANDBOX_MODE_OFF) {
        LumeSandboxReport probe;
        (void)lume_sandbox_probe_support(&probe);
        rep->supported_features = probe.supported_features;
        rep->landlock_abi = probe.landlock_abi;
        set_detail(rep, "sandbox disabled (mode=off)");
        return 0;
    }

    LumeSandboxReport probe;
    (void)lume_sandbox_probe_support(&probe);
    rep->supported_features = probe.supported_features;
    rep->landlock_abi = probe.landlock_abi;

#if !defined(__linux__)
    uint32_t linux_only = LUME_SANDBOX_FEAT_DUMPABLE |
                          LUME_SANDBOX_FEAT_NO_NEW_PRIVS |
                          LUME_SANDBOX_FEAT_AMBIENT_CAPS;
    if (cfg->enable_landlock) {
        linux_only |= LUME_SANDBOX_FEAT_LANDLOCK;
    }
    if (cfg->enable_seccomp) {
        linux_only |= LUME_SANDBOX_FEAT_SECCOMP;
    }

    if (cfg->mode == LUME_SANDBOX_MODE_STRICT) {
        rep->skipped_features = linux_only;
#if defined(_WIN32)
        rep->skipped_features |= LUME_SANDBOX_FEAT_FD_HYGIENE | LUME_SANDBOX_FEAT_CORE_LIMIT;
        if (cfg->max_open_fds > 0u || cfg->max_address_space_bytes > 0u) {
            rep->skipped_features |= LUME_SANDBOX_FEAT_RLIMITS;
        }
#endif
        rep->last_errno = ENOTSUP;
        set_detail(rep, "strict sandbox requires Linux Landlock/Seccomp (ENOTSUP)");
        return -ENOTSUP;
    }

    /* Best-effort portable hardening on non-Linux POSIX hosts. */
#if !defined(_WIN32)
    uint32_t closed = 0u;
    int fd_rc = lume_sandbox_close_unlisted_fds(cfg->keep_fds, cfg->keep_fd_count, &closed);
    if (fd_rc != 0) {
        rep->last_errno = -fd_rc;
        set_detail(rep, "failed closing unlisted file descriptors");
        return fd_rc;
    }
    rep->closed_fds = closed;
    rep->applied_features |= LUME_SANDBOX_FEAT_FD_HYGIENE;

    struct rlimit zero_core = {0, 0};
    if (setrlimit(RLIMIT_CORE, &zero_core) == 0) {
        rep->applied_features |= LUME_SANDBOX_FEAT_CORE_LIMIT;
    } else {
        rep->skipped_features |= LUME_SANDBOX_FEAT_CORE_LIMIT;
    }

    if (cfg->max_open_fds > 0u || cfg->max_address_space_bytes > 0u) {
        bool rlim_ok = true;
        if (cfg->max_open_fds > 0u &&
            set_clamped_rlimit(RLIMIT_NOFILE, (uint64_t)cfg->max_open_fds) != 0) {
            rlim_ok = false;
        }
        if (cfg->max_address_space_bytes > 0u &&
            set_clamped_rlimit(RLIMIT_AS, cfg->max_address_space_bytes) != 0) {
            rlim_ok = false;
        }
        if (rlim_ok) {
            rep->applied_features |= LUME_SANDBOX_FEAT_RLIMITS;
        } else {
            rep->skipped_features |= LUME_SANDBOX_FEAT_RLIMITS;
        }
    }
#else
    rep->skipped_features |= LUME_SANDBOX_FEAT_FD_HYGIENE | LUME_SANDBOX_FEAT_CORE_LIMIT;
    if (cfg->max_open_fds > 0u || cfg->max_address_space_bytes > 0u) {
        rep->skipped_features |= LUME_SANDBOX_FEAT_RLIMITS;
    }
#endif
    rep->skipped_features |= linux_only;
    rep->last_errno = ENOTSUP;
    set_detail(rep, "best-effort portable sandbox applied; Linux Landlock/Seccomp skipped (ENOTSUP)");
    return 0;

#else /* __linux__ */
    const bool strict = (cfg->mode == LUME_SANDBOX_MODE_STRICT);

    /* Enforce single-threaded invariant before mutating state: Linux Landlock
     * (and PR_SET_NO_NEW_PRIVS) confine only the calling thread and future
     * descendants, so pre-existing sibling threads would remain unconfined. */
    if (cfg->enable_landlock || cfg->enable_seccomp) {
        uint32_t thread_count = 0u;
        int trc = count_linux_threads(&thread_count);
        if (trc == 0 && thread_count > 1u) {
            rep->last_errno = EBUSY;
            set_detail(rep, "lume_sandbox_apply requires a single-threaded process (EBUSY)");
            return -EBUSY;
        }
        if (trc != 0 && strict) {
            rep->last_errno = -trc;
            set_detail(rep, "strict sandbox failed verifying single-threadedness via /proc/self/task");
            return trc;
        }
    }

    /* Fail closed before mutating state if strict mode requires unsupported kernel features. */
    if (strict) {
        uint32_t required = LUME_SANDBOX_FEAT_DUMPABLE | LUME_SANDBOX_FEAT_NO_NEW_PRIVS;
        if (cfg->enable_landlock) {
            required |= LUME_SANDBOX_FEAT_LANDLOCK;
        }
        if (cfg->enable_seccomp) {
            required |= LUME_SANDBOX_FEAT_SECCOMP;
        }
        uint32_t missing = required & ~probe.supported_features;
        if (missing != 0u) {
            rep->skipped_features = missing;
            rep->last_errno = ENOTSUP;
            set_detail(rep, "strict sandbox missing required kernel feature (ENOTSUP)");
            return -ENOTSUP;
        }
    }

    /* Pre-flight validate caller-specified Landlock paths before mutating process state
     * so typos/nonexistent paths or "/" symlinks fail atomically. */
    if (cfg->enable_landlock && (probe.supported_features & LUME_SANDBOX_FEAT_LANDLOCK) != 0u) {
        struct stat root_st;
        if (stat("/", &root_st) != 0) {
            int err = errno;
            rep->last_errno = err;
            set_detail(rep, "failed stat on root filesystem");
            return -err;
        }
        for (size_t i = 0u; i < cfg->ro_path_count; ++i) {
            struct stat st;
            if (stat(cfg->ro_paths[i], &st) != 0) {
                int err = errno;
                rep->last_errno = err;
                set_detail(rep, "caller ro_path inaccessible");
                return -err;
            }
            if (st.st_dev == root_st.st_dev && st.st_ino == root_st.st_ino) {
                rep->last_errno = EINVAL;
                set_detail(rep, "caller ro_path must not resolve to /");
                return -EINVAL;
            }
        }
        for (size_t i = 0u; i < cfg->rw_path_count; ++i) {
            struct stat st;
            if (stat(cfg->rw_paths[i], &st) != 0) {
                int err = errno;
                rep->last_errno = err;
                set_detail(rep, "caller rw_path inaccessible");
                return -err;
            }
            if (st.st_dev == root_st.st_dev && st.st_ino == root_st.st_ino) {
                rep->last_errno = EINVAL;
                set_detail(rep, "caller rw_path must not resolve to /");
                return -EINVAL;
            }
        }
    }

    /* 1. FD hygiene (before opening Landlock FDs). */
    uint32_t closed = 0u;
    int rc = lume_sandbox_close_unlisted_fds(cfg->keep_fds, cfg->keep_fd_count, &closed);
    if (rc != 0) {
        rep->last_errno = -rc;
        set_detail(rep, "FD hygiene sweep failed");
        return rc;
    }
    rep->closed_fds = closed;
    rep->applied_features |= LUME_SANDBOX_FEAT_FD_HYGIENE;

    /* 2. Disable core dumps and non-root ptrace/proc-mem dumpability. */
    struct rlimit zero_core = {0, 0};
    if (setrlimit(RLIMIT_CORE, &zero_core) != 0) {
        int err = errno;
        rep->last_errno = err;
        rep->skipped_features |= LUME_SANDBOX_FEAT_CORE_LIMIT;
        if (strict) {
            set_detail(rep, "failed setting RLIMIT_CORE=0");
            return -err;
        }
    } else {
        rep->applied_features |= LUME_SANDBOX_FEAT_CORE_LIMIT;
    }

    if (prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0) {
        int err = errno;
        rep->last_errno = err;
        rep->skipped_features |= LUME_SANDBOX_FEAT_DUMPABLE;
        if (strict) {
            set_detail(rep, "failed setting PR_SET_DUMPABLE=0");
            return -err;
        }
    } else {
        rep->applied_features |= LUME_SANDBOX_FEAT_DUMPABLE;
    }

    /* 3. Clear ambient capabilities (if kernel supports them) and lock NO_NEW_PRIVS. */
    if (prctl(PR_CAP_AMBIENT, PR_CAP_AMBIENT_CLEAR_ALL, 0, 0, 0) != 0) {
        int err = errno;
        if (err == EINVAL || err == ENOSYS) {
            rep->skipped_features |= LUME_SANDBOX_FEAT_AMBIENT_CAPS;
        } else {
            rep->last_errno = err;
            rep->skipped_features |= LUME_SANDBOX_FEAT_AMBIENT_CAPS;
            if (strict) {
                set_detail(rep, "failed clearing ambient capabilities");
                return -err;
            }
        }
    } else {
        rep->applied_features |= LUME_SANDBOX_FEAT_AMBIENT_CAPS;
    }

    errno = 0;
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0 ||
        prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) != 1) {
        int err = (errno != 0) ? errno : EPERM;
        rep->last_errno = err;
        rep->skipped_features |= LUME_SANDBOX_FEAT_NO_NEW_PRIVS;
        if (strict) {
            set_detail(rep, "failed setting PR_SET_NO_NEW_PRIVS=1");
            return -err;
        }
    } else {
        rep->applied_features |= LUME_SANDBOX_FEAT_NO_NEW_PRIVS;
    }

    /* 4. Linux Landlock LSM filesystem confinement. */
    if (cfg->enable_landlock) {
        int ll_abi = 0;
        rc = apply_landlock(cfg, &ll_abi);
        if (rc == 0) {
            rep->landlock_abi = ll_abi;
            rep->applied_features |= LUME_SANDBOX_FEAT_LANDLOCK;
        } else if (rc == -ENOTSUP && !strict) {
            rep->skipped_features |= LUME_SANDBOX_FEAT_LANDLOCK;
            rep->last_errno = ENOTSUP;
        } else {
            rep->last_errno = -rc;
            rep->skipped_features |= LUME_SANDBOX_FEAT_LANDLOCK;
            set_detail(rep, "Landlock ruleset application failed");
            return rc;
        }
    } else {
        rep->skipped_features |= LUME_SANDBOX_FEAT_LANDLOCK;
    }

    /* 5. Optional resource caps (applied after Landlock closes temporary FDs). */
    if (cfg->max_open_fds > 0u || cfg->max_address_space_bytes > 0u) {
        if (cfg->max_open_fds > 0u) {
            rc = set_clamped_rlimit(RLIMIT_NOFILE, (uint64_t)cfg->max_open_fds);
            if (rc != 0) {
                rep->last_errno = -rc;
                rep->skipped_features |= LUME_SANDBOX_FEAT_RLIMITS;
                if (strict) {
                    set_detail(rep, "failed setting RLIMIT_NOFILE");
                    return rc;
                }
            }
        }
        if (cfg->max_address_space_bytes > 0u) {
            rc = set_clamped_rlimit(RLIMIT_AS, cfg->max_address_space_bytes);
            if (rc != 0) {
                rep->last_errno = -rc;
                rep->skipped_features |= LUME_SANDBOX_FEAT_RLIMITS;
                if (strict) {
                    set_detail(rep, "failed setting RLIMIT_AS");
                    return rc;
                }
            }
        }
        if ((rep->skipped_features & LUME_SANDBOX_FEAT_RLIMITS) == 0u) {
            rep->applied_features |= LUME_SANDBOX_FEAT_RLIMITS;
        }
    }

    /* 6. Seccomp-BPF dangerous-syscall denylist (installed last). */
    if (cfg->enable_seccomp) {
        rc = apply_seccomp_denylist();
        if (rc == 0) {
            rep->applied_features |= LUME_SANDBOX_FEAT_SECCOMP;
        } else if (rc == -ENOTSUP && !strict) {
            rep->skipped_features |= LUME_SANDBOX_FEAT_SECCOMP;
            rep->last_errno = ENOTSUP;
        } else {
            rep->last_errno = -rc;
            rep->skipped_features |= LUME_SANDBOX_FEAT_SECCOMP;
            set_detail(rep, "Seccomp-BPF filter installation failed");
            return rc;
        }
    } else {
        rep->skipped_features |= LUME_SANDBOX_FEAT_SECCOMP;
    }

    (void)snprintf(rep->detail, sizeof(rep->detail),
                   "sandbox applied (mode=%s landlock_abi=%d applied=0x%x skipped=0x%x closed_fds=%u)",
                   lume_sandbox_mode_name(cfg->mode),
                   rep->landlock_abi,
                   rep->applied_features,
                   rep->skipped_features,
                   rep->closed_fds);
    return 0;
#endif
}

static int json_escape_str(const char *src, size_t max_src_len, char *dst, size_t dst_cap) {
    if (!src || !dst || dst_cap == 0u) {
        return -EINVAL;
    }
    size_t w = 0u;
    for (size_t i = 0u; i < max_src_len && src[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (w + 2u >= dst_cap) {
                return -ENOSPC;
            }
            dst[w++] = '\\';
            dst[w++] = (char)c;
        } else if (c < 0x20u) {
            if (w + 6u >= dst_cap) {
                return -ENOSPC;
            }
            int n = snprintf(dst + w, dst_cap - w, "\\u%04x", (unsigned)c);
            if (n < 0 || (size_t)n >= dst_cap - w) {
                return -ENOSPC;
            }
            w += (size_t)n;
        } else {
            if (w + 1u >= dst_cap) {
                return -ENOSPC;
            }
            dst[w++] = (char)c;
        }
    }
    dst[w] = '\0';
    return 0;
}

int lume_sandbox_format_report_json(const LumeSandboxReport *report,
                                    char *buf,
                                    size_t buf_cap) {
    if (!report || !buf || buf_cap == 0u) {
        return -EINVAL;
    }
    char esc_detail[LUME_SANDBOX_DETAIL_CAP * 6u + 1u];
    int erc = json_escape_str(report->detail, sizeof(report->detail) - 1u,
                              esc_detail, sizeof(esc_detail));
    if (erc != 0) {
        return erc;
    }
    int n = snprintf(
        buf, buf_cap,
        "{\"mode\":\"%s\",\"supported_mask\":%u,\"applied_mask\":%u,"
        "\"skipped_mask\":%u,\"landlock_abi\":%d,\"closed_fds\":%u,"
        "\"last_errno\":%d,\"detail\":\"%s\"}",
        lume_sandbox_mode_name(report->mode),
        report->supported_features,
        report->applied_features,
        report->skipped_features,
        report->landlock_abi,
        report->closed_fds,
        report->last_errno,
        esc_detail);
    if (n < 0 || (size_t)n >= buf_cap) {
        return -ENOSPC;
    }
    return 0;
}
