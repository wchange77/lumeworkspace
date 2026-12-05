/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_sandbox_security.c — Comprehensive security, negative-control, and
 * portability tests for box/sandbox (lume_adapter_sandbox + lume-sandbox-exec).
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_adapter_sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/memfd.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001u
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002u
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif
#ifndef PR_GET_NO_NEW_PRIVS
#define PR_GET_NO_NEW_PRIVS 39
#endif
#endif

#ifndef LUME_SANDBOX_EXEC_BIN
#define LUME_SANDBOX_EXEC_BIN "./lume-sandbox-exec"
#endif

#define CHECK(cond)                                                                      \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "FAIL %s:%d: %s (errno=%d: %s)\n", __FILE__, __LINE__, #cond, \
                    errno, strerror(errno));                                             \
            return 1;                                                                    \
        }                                                                                \
    } while (0)

#define CHILD_CHECK(cond, code)                                                          \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            fprintf(stderr, "CHILD FAIL %s:%d: %s (errno=%d: %s)\n", __FILE__, __LINE__, \
                    #cond, errno, strerror(errno));                                      \
            _exit((code));                                                               \
        }                                                                                \
    } while (0)

static int wait_child_status(pid_t pid, int *out_exit_code) {
    int st = 0;
    pid_t r;
    do {
        r = waitpid(pid, &st, 0);
    } while (r < 0 && errno == EINTR);
    if (r != pid) {
        return -errno;
    }
    if (!WIFEXITED(st)) {
        return -EFAULT;
    }
    *out_exit_code = WEXITSTATUS(st);
    return 0;
}

static int test_config_validation_and_json(void) {
    LumeSandboxConfig cfg;
    lume_sandbox_default_config(&cfg);
    CHECK(cfg.mode == LUME_SANDBOX_MODE_BEST_EFFORT);
    CHECK(cfg.include_default_system_ro);
    CHECK(cfg.enable_landlock);
    CHECK(cfg.enable_seccomp);

    LumeSandboxMode m = LUME_SANDBOX_MODE_OFF;
    CHECK(lume_sandbox_parse_mode("off", &m) == 0 && m == LUME_SANDBOX_MODE_OFF);
    CHECK(lume_sandbox_parse_mode("best-effort", &m) == 0 && m == LUME_SANDBOX_MODE_BEST_EFFORT);
    CHECK(lume_sandbox_parse_mode("best_effort", &m) == 0 && m == LUME_SANDBOX_MODE_BEST_EFFORT);
    CHECK(lume_sandbox_parse_mode("strict", &m) == 0 && m == LUME_SANDBOX_MODE_STRICT);
    CHECK(lume_sandbox_parse_mode("invalid", &m) == -EINVAL);
    CHECK(lume_sandbox_parse_mode(NULL, &m) == -EINVAL);
    CHECK(strcmp(lume_sandbox_mode_name(LUME_SANDBOX_MODE_STRICT), "strict") == 0);

    LumeSandboxReport rep;
    CHECK(lume_sandbox_apply(NULL, &rep) == -EINVAL);

    /* Reject root "/" and "///" syntactically. */
    const char *root_p1[1] = {"/"};
    const char *root_p2[1] = {"///"};
    const char *empty_p[1] = {""};
    cfg.ro_paths = root_p1;
    cfg.ro_path_count = 1u;
    CHECK(lume_sandbox_apply(&cfg, &rep) == -EINVAL);
    cfg.ro_paths = NULL;
    cfg.ro_path_count = 0u;

    cfg.rw_paths = root_p2;
    cfg.rw_path_count = 1u;
    CHECK(lume_sandbox_apply(&cfg, &rep) == -EINVAL);
    cfg.rw_paths = empty_p;
    cfg.rw_path_count = 1u;
    CHECK(lume_sandbox_apply(&cfg, &rep) == -EINVAL);
    cfg.rw_paths = NULL;
    cfg.rw_path_count = 0u;

    /* Reject negative keep_fd, excessive counts, max_open_fds < 8, and keep_fd >= max_open_fds. */
    int bad_fd[1] = {-1};
    cfg.keep_fds = bad_fd;
    cfg.keep_fd_count = 1u;
    CHECK(lume_sandbox_apply(&cfg, &rep) == -EINVAL);
    cfg.keep_fds = NULL;
    cfg.keep_fd_count = LUME_SANDBOX_MAX_KEEP_FDS + 1u;
    CHECK(lume_sandbox_apply(&cfg, &rep) == -EINVAL);

    lume_sandbox_default_config(&cfg);
    cfg.max_open_fds = 4u;
    CHECK(lume_sandbox_apply(&cfg, &rep) == -EINVAL);
    cfg.max_open_fds = 16u;
    int conflict_fd[1] = {16};
    cfg.keep_fds = conflict_fd;
    cfg.keep_fd_count = 1u;
    CHECK(lume_sandbox_apply(&cfg, &rep) == -EINVAL);

    /* OFF mode succeeds as a no-op. */
    lume_sandbox_default_config(&cfg);
    cfg.mode = LUME_SANDBOX_MODE_OFF;
    CHECK(lume_sandbox_apply(&cfg, &rep) == 0);
    CHECK(rep.applied_features == 0u);

    /* Probe and JSON serialization including worst-case 6x control-char escaping. */
    CHECK(lume_sandbox_probe_support(&rep) == 0);
    char json[2048];
    CHECK(lume_sandbox_format_report_json(&rep, json, sizeof(json)) == 0);
    CHECK(strstr(json, "\"landlock_abi\":") != NULL);
    CHECK(lume_sandbox_format_report_json(&rep, json, 8u) == -ENOSPC);

    snprintf(rep.detail, sizeof(rep.detail), "quote:\" slash:\\ nl:\n");
    CHECK(lume_sandbox_format_report_json(&rep, json, sizeof(json)) == 0);
    CHECK(strstr(json, "\\\"") != NULL);
    CHECK(strstr(json, "\\\\") != NULL);
    CHECK(strstr(json, "\\u000a") != NULL);

    /* Worst-case 255 control chars expand to 1530 bytes: must fit 2048B and fail 512B. */
    memset(rep.detail, 0x01, sizeof(rep.detail) - 1u);
    rep.detail[sizeof(rep.detail) - 1u] = '\0';
    CHECK(lume_sandbox_format_report_json(&rep, json, 512u) == -ENOSPC);
    CHECK(lume_sandbox_format_report_json(&rep, json, sizeof(json)) == 0);
    CHECK(strlen(json) > 1530u);
    CHECK(strstr(json, "\\u0001") != NULL);

    return 0;
}

static int test_monotonic_rlimit_forked(void) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        struct rlimit pre;
        CHILD_CHECK(getrlimit(RLIMIT_NOFILE, &pre) == 0, 10);
        if (pre.rlim_max == RLIM_INFINITY || pre.rlim_max >= 256) {
            struct rlimit tighter = {32, 256};
            CHILD_CHECK(setrlimit(RLIMIT_NOFILE, &tighter) == 0, 11);

            LumeSandboxConfig cfg;
            lume_sandbox_default_config(&cfg);
            cfg.mode = LUME_SANDBOX_MODE_BEST_EFFORT;
            cfg.enable_landlock = false;
            cfg.enable_seccomp = false;
            cfg.max_open_fds = 128u;
            LumeSandboxReport rep;
            CHILD_CHECK(lume_sandbox_apply(&cfg, &rep) == 0, 12);

            struct rlimit post;
            CHILD_CHECK(getrlimit(RLIMIT_NOFILE, &post) == 0, 13);
            /* Soft limit must stay at 32 (never raised); hard limit tightened to 128. */
            CHILD_CHECK(post.rlim_cur == 32, 14);
            CHILD_CHECK(post.rlim_max == 128, 15);
        }
        _exit(0);
    }
    int exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);
    return 0;
}

static int test_fd_hygiene_forked(void) {
    int keep_pipe[2];
    int keep_pipe2[2];
    int drop_pipe1[2];
    int drop_pipe2[2];
    CHECK(pipe(keep_pipe) == 0);
    CHECK(pipe(drop_pipe1) == 0);
    CHECK(pipe(keep_pipe2) == 0);
    CHECK(pipe(drop_pipe2) == 0);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        /* Unsorted + duplicate keep_fds including stdio entries 0/1. */
        int keep[5] = {keep_pipe2[1], 1, keep_pipe[1], keep_pipe2[1], 0};
        uint32_t closed = 0u;
        int rc = lume_sandbox_close_unlisted_fds(keep, 5u, &closed);
        CHILD_CHECK(rc == 0, 10);
        errno = 0;
        CHILD_CHECK(fcntl(drop_pipe1[0], F_GETFD) == -1 && errno == EBADF, 11);
        errno = 0;
        CHILD_CHECK(fcntl(drop_pipe1[1], F_GETFD) == -1 && errno == EBADF, 12);
        errno = 0;
        CHILD_CHECK(fcntl(drop_pipe2[0], F_GETFD) == -1 && errno == EBADF, 13);
        errno = 0;
        CHILD_CHECK(fcntl(keep_pipe[0], F_GETFD) == -1 && errno == EBADF, 14);
        errno = 0;
        CHILD_CHECK(fcntl(keep_pipe2[0], F_GETFD) == -1 && errno == EBADF, 15);
        CHILD_CHECK(fcntl(keep_pipe[1], F_GETFD) >= 0, 16);
        CHILD_CHECK(fcntl(keep_pipe2[1], F_GETFD) >= 0, 17);
        const char msg[4] = {'K', 'E', 'E', 'P'};
        CHILD_CHECK(write(keep_pipe[1], msg, sizeof(msg)) == 4, 18);
        CHILD_CHECK(write(keep_pipe2[1], msg, sizeof(msg)) == 4, 19);
        _exit(0);
    }

    close(keep_pipe[1]);
    close(keep_pipe2[1]);
    close(drop_pipe1[0]);
    close(drop_pipe1[1]);
    close(drop_pipe2[0]);
    close(drop_pipe2[1]);

    char buf[8], buf2[8];
    memset(buf, 0, sizeof(buf));
    memset(buf2, 0, sizeof(buf2));
    ssize_t n = read(keep_pipe[0], buf, 4u);
    ssize_t n2 = read(keep_pipe2[0], buf2, 4u);
    close(keep_pipe[0]);
    close(keep_pipe2[0]);
    CHECK(n == 4 && memcmp(buf, "KEEP", 4u) == 0);
    CHECK(n2 == 4 && memcmp(buf2, "KEEP", 4u) == 0);

    int exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);
    return 0;
}

#if defined(__linux__)
static int write_text_file(const char *path, const char *content, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) {
        return -errno;
    }
    size_t len = strlen(content);
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, content + off, len - off);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            int err = errno;
            close(fd);
            return -err;
        }
        off += (size_t)n;
    }
    close(fd);
    return 0;
}

static int make_temp_dir(char *buf, size_t cap) {
    const char *base = getenv("TMPDIR");
    if (!base || base[0] == '\0' || strlen(base) > 48u) {
        base = "/tmp";
    }
    int n = snprintf(buf, cap, "%s/lume-sb-XXXXXX", base);
    if (n <= 0 || (size_t)n >= cap) {
        return -ENOSPC;
    }
    if (!mkdtemp(buf)) {
        return -errno;
    }
    return 0;
}

static void child_verify_seccomp_denylist(void) {
    /* Deliberately pass invalid args (0x7fffffff / NULL) where unsandboxed
     * kernels would return EINVAL/EFAULT/EOPNOTSUPP/EIO; receiving EPERM proves
     * seccomp intercepted each syscall before kernel argument validation. */
#ifdef __NR_ptrace
    errno = 0;
    CHILD_CHECK(syscall(__NR_ptrace, 0x7fffffffL, 0L, 0L, 0L) == -1 && errno == EPERM, 40);
#endif
#ifdef __NR_process_vm_readv
    errno = 0;
    CHILD_CHECK(syscall(__NR_process_vm_readv, 0L, 0L, 0L, 0L, 0L, 0x7fffffffL) == -1 &&
                    errno == EPERM,
                58);
#endif
#ifdef __NR_process_vm_writev
    errno = 0;
    CHILD_CHECK(syscall(__NR_process_vm_writev, 0L, 0L, 0L, 0L, 0L, 0x7fffffffL) == -1 &&
                    errno == EPERM,
                59);
#endif
#ifdef __NR_open_by_handle_at
    errno = 0;
    CHILD_CHECK(syscall(__NR_open_by_handle_at, -1L, 0L, 0L) == -1 && errno == EPERM, 73);
#endif
#ifdef __NR_io_uring_setup
    errno = 0;
    CHILD_CHECK(syscall(__NR_io_uring_setup, 0L, 0L) == -1 && errno == EPERM, 74);
#endif
#ifdef __NR_kexec_load
    errno = 0;
    CHILD_CHECK(syscall(__NR_kexec_load, 0L, 0L, 0L, 0L) == -1 && errno == EPERM, 41);
#endif
#ifdef __NR_kexec_file_load
    errno = 0;
    CHILD_CHECK(syscall(__NR_kexec_file_load, -1L, -1L, 0L, 0L, 0L) == -1 && errno == EPERM, 42);
#endif
#ifdef __NR_bpf
    errno = 0;
    CHILD_CHECK(syscall(__NR_bpf, 0x7fffffffL, 0L, 0L) == -1 && errno == EPERM, 43);
#endif
#ifdef __NR_perf_event_open
    errno = 0;
    CHILD_CHECK(syscall(__NR_perf_event_open, 0L, 0L, 0L, -1L, 0L) == -1 && errno == EPERM, 44);
#endif
#ifdef __NR_mount
    errno = 0;
    CHILD_CHECK(syscall(__NR_mount, 0L, 0L, 0L, 0L, 0L) == -1 && errno == EPERM, 45);
#endif
#ifdef __NR_umount2
    errno = 0;
    CHILD_CHECK(syscall(__NR_umount2, 0L, 0L) == -1 && errno == EPERM, 46);
#endif
#ifdef __NR_pivot_root
    errno = 0;
    CHILD_CHECK(syscall(__NR_pivot_root, 0L, 0L) == -1 && errno == EPERM, 47);
#endif
#ifdef __NR_swapon
    errno = 0;
    CHILD_CHECK(syscall(__NR_swapon, 0L, 0L) == -1 && errno == EPERM, 48);
#endif
#ifdef __NR_swapoff
    errno = 0;
    CHILD_CHECK(syscall(__NR_swapoff, 0L) == -1 && errno == EPERM, 49);
#endif
#ifdef __NR_init_module
    errno = 0;
    CHILD_CHECK(syscall(__NR_init_module, 0L, 0L, 0L) == -1 && errno == EPERM, 50);
#endif
#ifdef __NR_finit_module
    errno = 0;
    CHILD_CHECK(syscall(__NR_finit_module, -1L, 0L, 0L) == -1 && errno == EPERM, 51);
#endif
#ifdef __NR_delete_module
    errno = 0;
    CHILD_CHECK(syscall(__NR_delete_module, 0L, 0L) == -1 && errno == EPERM, 52);
#endif
#ifdef __NR_acct
    errno = 0;
    CHILD_CHECK(syscall(__NR_acct, 0L) == -1 && errno == EPERM, 53);
#endif
#ifdef __NR_keyctl
    errno = 0;
    CHILD_CHECK(syscall(__NR_keyctl, 0x7fffffffL, 0L, 0L, 0L, 0L) == -1 && errno == EPERM, 54);
#endif
#ifdef __NR_add_key
    errno = 0;
    CHILD_CHECK(syscall(__NR_add_key, 0L, 0L, 0L, 0L, 0L) == -1 && errno == EPERM, 55);
#endif
#ifdef __NR_request_key
    errno = 0;
    CHILD_CHECK(syscall(__NR_request_key, 0L, 0L, 0L, 0L) == -1 && errno == EPERM, 56);
#endif
#ifdef __NR_userfaultfd
    errno = 0;
    CHILD_CHECK(syscall(__NR_userfaultfd, 0x7fffffffL) == -1 && errno == EPERM, 57);
#endif
}

static void child_verify_confined_invariants(const char *ssh_secret,
                                             const char *hub_key,
                                             const char *ro_file,
                                             const char *rw_dir,
                                             int keep_fd,
                                             int drop_fd,
                                             bool check_dumpable) {
    /* 1. FD hygiene. */
    errno = 0;
    CHILD_CHECK(fcntl(drop_fd, F_GETFD) == -1 && errno == EBADF, 20);
    CHILD_CHECK(fcntl(keep_fd, F_GETFD) >= 0, 21);

    /* 2. RLIMIT_CORE=0, RLIMIT_NOFILE<=128, PR_GET_NO_NEW_PRIVS=1, and
     *    PR_GET_DUMPABLE=0 (in-process; Linux execve() allocates a fresh mm_struct
     *    that resets dumpable, while RLIMIT_CORE=0 + seccomp ptrace=EPERM persist). */
    struct rlimit rl;
    CHILD_CHECK(getrlimit(RLIMIT_CORE, &rl) == 0 && rl.rlim_cur == 0 && rl.rlim_max == 0, 22);
    CHILD_CHECK(getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur <= 128 && rl.rlim_max <= 128, 23);
    CHILD_CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1, 24);
    if (check_dumpable) {
        CHILD_CHECK(prctl(PR_GET_DUMPABLE, 0, 0, 0, 0) == 0, 25);
    }

    /* 3. Negative Landlock controls: secrets outside --ro/--rw MUST fail with EACCES. */
    errno = 0;
    int fd = open(ssh_secret, O_RDONLY);
    CHILD_CHECK(fd < 0 && errno == EACCES, 26);

    errno = 0;
    fd = open(hub_key, O_RDONLY);
    CHILD_CHECK(fd < 0 && errno == EACCES, 27);

    /* Writing inside --ro MUST fail with EACCES. */
    char ro_write_path[512];
    const char *slash = strrchr(ro_file, '/');
    CHILD_CHECK(slash != NULL, 28);
    snprintf(ro_write_path, sizeof(ro_write_path), "%.*s/unauthorized_write.txt",
             (int)(slash - ro_file), ro_file);
    errno = 0;
    fd = open(ro_write_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHILD_CHECK(fd < 0 && errno == EACCES, 29);

    errno = 0;
    CHILD_CHECK(unlink(ro_file) == -1 && errno == EACCES, 30);

    /* 4. Positive Landlock controls: reading --ro, writing/truncating/socket in --rw,
     *    /dev/null RW, /dev/urandom RO, /proc/self/statm RO, memfd_create. */
    fd = open(ro_file, O_RDONLY);
    CHILD_CHECK(fd >= 0, 31);
    char ro_buf[32];
    ssize_t rn = read(fd, ro_buf, sizeof(ro_buf) - 1u);
    close(fd);
    CHILD_CHECK(rn > 0, 32);
    ro_buf[rn] = '\0';
    CHILD_CHECK(strcmp(ro_buf, "RO-CONTENT-OK\n") == 0, 33);

    char work_file[512];
    snprintf(work_file, sizeof(work_file), "%s/work.dat", rw_dir);
    fd = open(work_file, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHILD_CHECK(fd >= 0, 34);
    CHILD_CHECK(write(fd, "OK", 2u) == 2, 35);
    close(fd);
    /* Re-open with O_TRUNC (tests Landlock ABI v3 FS_TRUNCATE). */
    fd = open(work_file, O_WRONLY | O_TRUNC);
    CHILD_CHECK(fd >= 0, 36);
    close(fd);
    CHILD_CHECK(unlink(work_file) == 0, 37);

    /* W^X check: dropping an executable script in --rw MUST fail execv with EACCES. */
    char drop_sh[512];
    snprintf(drop_sh, sizeof(drop_sh), "%s/drop_wx.sh", rw_dir);
    CHILD_CHECK(write_text_file(drop_sh, "#!/bin/sh\nexit 0\n", 0700) == 0, 38);
    pid_t gpid = fork();
    CHILD_CHECK(gpid >= 0, 39);
    if (gpid == 0) {
        char *argv_sh[2];
        argv_sh[0] = drop_sh;
        argv_sh[1] = NULL;
        execv(drop_sh, argv_sh);
        _exit(errno);
    }
    int wx_rc = -1;
    CHILD_CHECK(wait_child_status(gpid, &wx_rc) == 0 && wx_rc == EACCES, 60);
    CHILD_CHECK(unlink(drop_sh) == 0, 61);

    /* AF_UNIX SOCK_SEQPACKET bind inside --rw. */
    char sock_path[512];
    snprintf(sock_path, sizeof(sock_path), "%s/sb.sock", rw_dir);
    int sfd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    CHILD_CHECK(sfd >= 0, 62);
    struct sockaddr_un sun;
    memset(&sun, 0, sizeof(sun));
    sun.sun_family = AF_UNIX;
    CHILD_CHECK(strlen(sock_path) < sizeof(sun.sun_path), 63);
    memcpy(sun.sun_path, sock_path, strlen(sock_path) + 1u);
    CHILD_CHECK(bind(sfd, (struct sockaddr *)&sun, sizeof(sun)) == 0, 64);
    close(sfd);
    CHILD_CHECK(unlink(sock_path) == 0, 65);

    /* Anonymous sealed memfd_create works cleanly under Landlock. */
#ifdef SYS_memfd_create
    int mfd = (int)syscall(SYS_memfd_create, "lume-sb-test",
                           (unsigned int)(MFD_CLOEXEC | MFD_ALLOW_SEALING));
    CHILD_CHECK(mfd >= 0, 66);
    CHILD_CHECK(ftruncate(mfd, 4096) == 0, 67);
    CHILD_CHECK(fcntl(mfd, F_ADD_SEALS, F_SEAL_SHRINK) == 0, 68);
    close(mfd);
#endif

    /* Standard runtime devices, /proc/self, and DNS data RO (/etc/hosts). */
    fd = open("/dev/null", O_WRONLY | O_TRUNC);
    CHILD_CHECK(fd >= 0, 69);
    close(fd);
    fd = open("/dev/urandom", O_RDONLY);
    CHILD_CHECK(fd >= 0, 70);
    close(fd);
    fd = open("/proc/self/statm", O_RDONLY);
    CHILD_CHECK(fd >= 0, 71);
    close(fd);
    fd = open("/etc/hosts", O_RDONLY);
    if (fd >= 0) {
        close(fd);
    } else {
        CHILD_CHECK(errno == ENOENT, 75);
    }

    /* 5. Seccomp-BPF denylist across all 22 dangerous syscalls. */
    child_verify_seccomp_denylist();

    /* 6. Write verification marker through keep_fd back to parent. */
    const char ok[4] = {'P', 'A', 'S', 'S'};
    CHILD_CHECK(write(keep_fd, ok, sizeof(ok)) == 4, 72);
}

static int run_exec_probe_mode(int argc, char **argv) {
    if (argc != 8) {
        fprintf(stderr, "exec-probe: expected 6 arguments\n");
        _exit(2);
    }
    const char *ssh_secret = argv[2];
    const char *hub_key = argv[3];
    const char *ro_file = argv[4];
    const char *rw_dir = argv[5];
    int keep_fd = atoi(argv[6]);
    int drop_fd = atoi(argv[7]);
    child_verify_confined_invariants(ssh_secret, hub_key, ro_file, rw_dir,
                                     keep_fd, drop_fd, false);
    _exit(0);
}

typedef struct SiblingThreadSync {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool started;
    bool stop;
} SiblingThreadSync;

static void *sibling_thread_fn(void *arg) {
    SiblingThreadSync *sync = (SiblingThreadSync *)arg;
    pthread_mutex_lock(&sync->mu);
    sync->started = true;
    pthread_cond_broadcast(&sync->cv);
    while (!sync->stop) {
        pthread_cond_wait(&sync->cv, &sync->mu);
    }
    pthread_mutex_unlock(&sync->mu);
    return NULL;
}

static int test_linux_multithreaded_rejected(void) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        SiblingThreadSync sync;
        memset(&sync, 0, sizeof(sync));
        CHILD_CHECK(pthread_mutex_init(&sync.mu, NULL) == 0, 10);
        CHILD_CHECK(pthread_cond_init(&sync.cv, NULL) == 0, 11);

        pthread_t th;
        CHILD_CHECK(pthread_create(&th, NULL, sibling_thread_fn, &sync) == 0, 12);
        pthread_mutex_lock(&sync.mu);
        while (!sync.started) {
            pthread_cond_wait(&sync.cv, &sync.mu);
        }
        pthread_mutex_unlock(&sync.mu);

        LumeSandboxConfig cfg;
        lume_sandbox_default_config(&cfg);
        cfg.mode = LUME_SANDBOX_MODE_STRICT;
        LumeSandboxReport rep;
        int rc = lume_sandbox_apply(&cfg, &rep);

        pthread_mutex_lock(&sync.mu);
        sync.stop = true;
        pthread_cond_broadcast(&sync.cv);
        pthread_mutex_unlock(&sync.mu);
        (void)pthread_join(th, NULL);
        pthread_cond_destroy(&sync.cv);
        pthread_mutex_destroy(&sync.mu);

        CHILD_CHECK(rc == -EBUSY, 13);
        CHILD_CHECK(rep.last_errno == EBUSY, 14);
        _exit(0);
    }
    int exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);
    return 0;
}

static int test_linux_sandbox_and_exec(const char *self_exe) {
    CHECK(test_linux_multithreaded_rejected() == 0);

    LumeSandboxReport probe;
    CHECK(lume_sandbox_probe_support(&probe) == 0);
    CHECK((probe.supported_features & LUME_SANDBOX_FEAT_LANDLOCK) != 0u);
    CHECK((probe.supported_features & LUME_SANDBOX_FEAT_SECCOMP) != 0u);
    CHECK(probe.landlock_abi >= 1);

    /* Confirm unsandboxed kernel returns EINVAL/EOPNOTSUPP (not EPERM) on invalid
     * userfaultfd/keyctl/process_vm_readv args, proving our seccomp test cannot false-positive. */
#ifdef __NR_userfaultfd
    errno = 0;
    CHECK(syscall(__NR_userfaultfd, 0x7fffffffL) == -1 && errno == EINVAL);
#endif
#ifdef __NR_keyctl
    errno = 0;
    CHECK(syscall(__NR_keyctl, 0x7fffffffL, 0L, 0L, 0L, 0L) == -1 && errno == EOPNOTSUPP);
#endif
#ifdef __NR_process_vm_readv
    errno = 0;
    CHECK(syscall(__NR_process_vm_readv, 0L, 0L, 0L, 0L, 0L, 0x7fffffffL) == -1 && errno == EINVAL);
#endif

    char tmp[128];
    CHECK(make_temp_dir(tmp, sizeof(tmp)) == 0);

    char secrets_dir[256], ssh_dir[256], ssh_secret[256], hub_key[256];
    char ro_dir[256], ro_file[256], rw_dir[256], root_link[256], missing_path[256];
    snprintf(secrets_dir, sizeof(secrets_dir), "%s/sec", tmp);
    snprintf(ssh_dir, sizeof(ssh_dir), "%s/sec/.ssh", tmp);
    snprintf(ssh_secret, sizeof(ssh_secret), "%s/sec/.ssh/id_ed25519", tmp);
    snprintf(hub_key, sizeof(hub_key), "%s/sec/hub_identity.key", tmp);
    snprintf(ro_dir, sizeof(ro_dir), "%s/ro", tmp);
    snprintf(ro_file, sizeof(ro_file), "%s/ro/allowed.txt", tmp);
    snprintf(rw_dir, sizeof(rw_dir), "%s/rw", tmp);
    snprintf(root_link, sizeof(root_link), "%s/root_link", tmp);
    snprintf(missing_path, sizeof(missing_path), "%s/does_not_exist", tmp);

    CHECK(mkdir(secrets_dir, 0700) == 0);
    CHECK(mkdir(ssh_dir, 0700) == 0);
    CHECK(mkdir(ro_dir, 0700) == 0);
    CHECK(mkdir(rw_dir, 0700) == 0);
    CHECK(write_text_file(ssh_secret, "MOCK-SSH-SECRET-DO-NOT-EXFIL\n", 0600) == 0);
    CHECK(write_text_file(hub_key, "MOCK-HUB-IDENTITY-SECRET\n", 0600) == 0);
    CHECK(write_text_file(ro_file, "RO-CONTENT-OK\n", 0600) == 0);
    CHECK(symlink("/", root_link) == 0);

    /* Pre-flight validation rejects nonexistent paths and symlinks to "/". */
    LumeSandboxConfig bad_cfg;
    LumeSandboxReport rep;
    lume_sandbox_default_config(&bad_cfg);
    bad_cfg.mode = LUME_SANDBOX_MODE_STRICT;
    const char *bad_ro[1] = {missing_path};
    bad_cfg.ro_paths = bad_ro;
    bad_cfg.ro_path_count = 1u;
    CHECK(lume_sandbox_apply(&bad_cfg, &rep) == -ENOENT);

    const char *link_rw[1] = {root_link};
    bad_cfg.ro_paths = NULL;
    bad_cfg.ro_path_count = 0u;
    bad_cfg.rw_paths = link_rw;
    bad_cfg.rw_path_count = 1u;
    CHECK(lume_sandbox_apply(&bad_cfg, &rep) == -EINVAL);

    /* Part A: In-process lume_sandbox_apply() in forked child. */
    int keep_pipe[2];
    int drop_fd = open("/dev/null", O_RDONLY);
    CHECK(pipe(keep_pipe) == 0 && drop_fd > 2);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        LumeSandboxConfig cfg;
        lume_sandbox_default_config(&cfg);
        cfg.mode = LUME_SANDBOX_MODE_STRICT;
        const char *ro_list[1] = {ro_dir};
        const char *rw_list[1] = {rw_dir};
        int keep_list[1] = {keep_pipe[1]};
        cfg.ro_paths = ro_list;
        cfg.ro_path_count = 1u;
        cfg.rw_paths = rw_list;
        cfg.rw_path_count = 1u;
        cfg.keep_fds = keep_list;
        cfg.keep_fd_count = 1u;
        cfg.max_open_fds = 128u;

        LumeSandboxReport crep;
        int rc = lume_sandbox_apply(&cfg, &crep);
        CHILD_CHECK(rc == 0, 10);
        uint32_t expected_mask = LUME_SANDBOX_FEAT_FD_HYGIENE |
                                 LUME_SANDBOX_FEAT_CORE_LIMIT |
                                 LUME_SANDBOX_FEAT_DUMPABLE |
                                 LUME_SANDBOX_FEAT_NO_NEW_PRIVS |
                                 LUME_SANDBOX_FEAT_RLIMITS |
                                 LUME_SANDBOX_FEAT_LANDLOCK |
                                 LUME_SANDBOX_FEAT_SECCOMP;
        CHILD_CHECK((crep.applied_features & expected_mask) == expected_mask, 11);
        CHILD_CHECK(crep.landlock_abi >= 1, 12);
        child_verify_confined_invariants(ssh_secret, hub_key, ro_file, rw_dir,
                                         keep_pipe[1], drop_fd, true);
        _exit(0);
    }

    close(keep_pipe[1]);
    close(drop_fd);
    char marker[8];
    memset(marker, 0, sizeof(marker));
    ssize_t mn = read(keep_pipe[0], marker, 4u);
    close(keep_pipe[0]);
    int exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);
    CHECK(mn == 4 && memcmp(marker, "PASS", 4u) == 0);

    /* Part B: lume-sandbox-exec persistence across execve(). */
    CHECK(pipe(keep_pipe) == 0);
    drop_fd = open("/dev/null", O_RDONLY);
    CHECK(drop_fd > 2);
    /* Clear FD_CLOEXEC so both FDs are inherited into lume-sandbox-exec. */
    CHECK(fcntl(keep_pipe[1], F_SETFD, 0) == 0);
    CHECK(fcntl(drop_fd, F_SETFD, 0) == 0);

    char keep_fd_str[16], drop_fd_str[16];
    snprintf(keep_fd_str, sizeof(keep_fd_str), "%d", keep_pipe[1]);
    snprintf(drop_fd_str, sizeof(drop_fd_str), "%d", drop_fd);

    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        close(keep_pipe[0]);
        char *const exec_argv[] = {
            (char *)LUME_SANDBOX_EXEC_BIN,
            (char *)"--mode", (char *)"strict",
            (char *)"--ro", ro_dir,
            (char *)"--rw", rw_dir,
            (char *)"--keep-fd", keep_fd_str,
            (char *)"--max-fds", (char *)"128",
            (char *)"--",
            (char *)self_exe,
            (char *)"--exec-probe",
            ssh_secret,
            hub_key,
            ro_file,
            rw_dir,
            keep_fd_str,
            drop_fd_str,
            NULL
        };
        execv(LUME_SANDBOX_EXEC_BIN, exec_argv);
        fprintf(stderr, "execv(%s) failed: %s\n", LUME_SANDBOX_EXEC_BIN, strerror(errno));
        _exit(127);
    }

    close(keep_pipe[1]);
    close(drop_fd);
    memset(marker, 0, sizeof(marker));
    mn = read(keep_pipe[0], marker, 4u);
    close(keep_pipe[0]);
    exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);
    CHECK(mn == 4 && memcmp(marker, "PASS", 4u) == 0);

    /* Part C: lume-sandbox-exec refuses executing a binary located inside --rw (W^X). */
    char rw_bin[512];
    snprintf(rw_bin, sizeof(rw_bin), "%s/inside_rw.sh", rw_dir);
    CHECK(write_text_file(rw_bin, "#!/bin/sh\nexit 0\n", 0700) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *const wx_argv[] = {
            (char *)LUME_SANDBOX_EXEC_BIN,
            (char *)"--mode", (char *)"strict",
            (char *)"--rw", rw_dir,
            (char *)"--",
            rw_bin,
            NULL
        };
        execv(LUME_SANDBOX_EXEC_BIN, wx_argv);
        _exit(127);
    }
    exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 126);
    CHECK(unlink(rw_bin) == 0);

    /* Part D: Caller --ro directory is data-only (no blanket FS_EXECUTE). */
    char ro_script[512];
    snprintf(ro_script, sizeof(ro_script), "%s/ro_data_script.sh", ro_dir);
    CHECK(write_text_file(ro_script, "#!/bin/sh\nexit 0\n", 0700) == 0);
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        LumeSandboxConfig cfg;
        lume_sandbox_default_config(&cfg);
        cfg.mode = LUME_SANDBOX_MODE_STRICT;
        const char *ro_list[1] = {ro_dir};
        cfg.ro_paths = ro_list;
        cfg.ro_path_count = 1u;
        CHILD_CHECK(lume_sandbox_apply(&cfg, NULL) == 0, 10);
        char *argv_s[2] = {ro_script, NULL};
        execv(ro_script, argv_s);
        _exit(errno);
    }
    exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == EACCES);
    CHECK(unlink(ro_script) == 0);

    /* Part E: lume-sandbox-exec --probe --json exits 0. */
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            close(devnull);
        }
        char *const probe_argv[] = {
            (char *)LUME_SANDBOX_EXEC_BIN,
            (char *)"--probe",
            (char *)"--json",
            NULL
        };
        execv(LUME_SANDBOX_EXEC_BIN, probe_argv);
        _exit(127);
    }
    exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);

    /* Clean up ephemeral temp files created by this test. */
    (void)unlink(root_link);
    (void)unlink(ro_file);
    (void)unlink(hub_key);
    (void)unlink(ssh_secret);
    (void)rmdir(rw_dir);
    (void)rmdir(ro_dir);
    (void)rmdir(ssh_dir);
    (void)rmdir(secrets_dir);
    (void)rmdir(tmp);

    return 0;
}
#else
static int test_portable_non_linux_modes(void) {
    /* Verify strict fails closed with -ENOTSUP and best-effort applies portable layers. */
    int extra_fd = open("/dev/null", O_RDONLY);
    CHECK(extra_fd > 2);

    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        LumeSandboxConfig cfg;
        lume_sandbox_default_config(&cfg);
        cfg.mode = LUME_SANDBOX_MODE_STRICT;
        LumeSandboxReport rep;
        int rc = lume_sandbox_apply(&cfg, &rep);
        CHILD_CHECK(rc == -ENOTSUP, 10);
        CHILD_CHECK(rep.last_errno == ENOTSUP, 11);
        /* Strict mode failed before mutating FDs. */
        CHILD_CHECK(fcntl(extra_fd, F_GETFD) >= 0, 12);

        cfg.mode = LUME_SANDBOX_MODE_BEST_EFFORT;
        cfg.max_open_fds = 128u;
        rc = lume_sandbox_apply(&cfg, &rep);
        CHILD_CHECK(rc == 0, 13);
        CHILD_CHECK(rep.last_errno == ENOTSUP, 14);
        CHILD_CHECK((rep.applied_features & LUME_SANDBOX_FEAT_FD_HYGIENE) != 0u, 15);
        CHILD_CHECK((rep.applied_features & LUME_SANDBOX_FEAT_CORE_LIMIT) != 0u, 16);
        CHILD_CHECK((rep.applied_features & LUME_SANDBOX_FEAT_RLIMITS) != 0u, 17);
        CHILD_CHECK((rep.skipped_features & LUME_SANDBOX_FEAT_LANDLOCK) != 0u, 18);
        CHILD_CHECK((rep.skipped_features & LUME_SANDBOX_FEAT_SECCOMP) != 0u, 19);
        errno = 0;
        CHILD_CHECK(fcntl(extra_fd, F_GETFD) == -1 && errno == EBADF, 20);
        struct rlimit rl;
        CHILD_CHECK(getrlimit(RLIMIT_CORE, &rl) == 0 && rl.rlim_cur == 0 && rl.rlim_max == 0, 21);
        _exit(0);
    }
    close(extra_fd);
    int exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);

    /* lume-sandbox-exec --mode strict must fail closed (exit 126) on non-Linux. */
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *const strict_argv[] = {
            (char *)LUME_SANDBOX_EXEC_BIN,
            (char *)"--mode", (char *)"strict",
            (char *)"--",
            (char *)"/usr/bin/true",
            NULL
        };
        execv(LUME_SANDBOX_EXEC_BIN, strict_argv);
        _exit(127);
    }
    exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 126);

    /* lume-sandbox-exec --mode best-effort must succeed (exit 0) on non-Linux. */
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        char *const be_argv[] = {
            (char *)LUME_SANDBOX_EXEC_BIN,
            (char *)"--mode", (char *)"best-effort",
            (char *)"--",
            (char *)"/usr/bin/true",
            NULL
        };
        execv(LUME_SANDBOX_EXEC_BIN, be_argv);
        _exit(127);
    }
    exit_code = -1;
    CHECK(wait_child_status(pid, &exit_code) == 0 && exit_code == 0);

    return 0;
}
#endif

int main(int argc, char **argv) {
#if defined(__linux__)
    if (argc >= 2 && strcmp(argv[1], "--exec-probe") == 0) {
        return run_exec_probe_mode(argc, argv);
    }
#else
    (void)argc;
    (void)argv;
#endif

    if (test_config_validation_and_json() != 0) {
        return 1;
    }
    if (test_fd_hygiene_forked() != 0) {
        return 1;
    }
    if (test_monotonic_rlimit_forked() != 0) {
        return 1;
    }
#if defined(__linux__)
    if (test_linux_sandbox_and_exec(argv[0]) != 0) {
        return 1;
    }
    printf("PASS test_sandbox_security (Linux Landlock + Seccomp + FD + execve)\n");
#else
    if (test_portable_non_linux_modes() != 0) {
        return 1;
    }
    printf("PASS test_sandbox_security (portable non-Linux ENOTSUP + FD + rlimits)\n");
#endif
    return 0;
}
