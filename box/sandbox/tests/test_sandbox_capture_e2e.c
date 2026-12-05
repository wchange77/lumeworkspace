/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * test_sandbox_capture_e2e.c — Positive + negative E2E verification of real
 * lume-capture and ffmpeg running under lume-sandbox-exec (Linux Landlock +
 * Seccomp + FD hygiene) over AF_UNIX SOCK_SEQPACKET + sealed memfd transport.
 *
 * Safety: ffmpeg invocation is strictly CPU-only (-c:v libx264), never NVENC.
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_adapter_sandbox.h"
#include "lume_annexb.h"
#include "lume_capture_backend.h"
#include "lume_local_media_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#ifndef PR_GET_NO_NEW_PRIVS
#define PR_GET_NO_NEW_PRIVS 39
#endif
#endif

#ifndef LUME_SANDBOX_EXEC_BIN
#define LUME_SANDBOX_EXEC_BIN "./lume-sandbox-exec"
#endif
#ifndef LUME_CAPTURE_BIN
#define LUME_CAPTURE_BIN "./lume-capture"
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

static void sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    nanosleep(&ts, NULL);
}

static int make_temp_dir(char *buf, size_t cap) {
    const char *base = getenv("TMPDIR");
    if (!base || base[0] == '\0' || strlen(base) > 48u) {
        base = "/tmp";
    }
    int n = snprintf(buf, cap, "%s/lume-sbe2e-XXXXXX", base);
    if (n <= 0 || (size_t)n >= cap) {
        return -ENOSPC;
    }
    if (!mkdtemp(buf)) {
        return -errno;
    }
    return 0;
}

static int write_bytes_file(const char *path, const uint8_t *data, size_t len, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) {
        return -errno;
    }
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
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

static int wait_child_exit(pid_t pid, int *out_code) {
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
    *out_code = WEXITSTATUS(st);
    return 0;
}

#if defined(__linux__)
static bool has_ffmpeg_in_path(void) {
    const char *path_env = getenv("PATH");
    if (!path_env || path_env[0] == '\0') {
        path_env = "/usr/bin:/bin";
    }
    const char *p = path_env;
    char cand[4096];
    while (*p != '\0') {
        const char *colon = strchr(p, ':');
        size_t len = colon ? (size_t)(colon - p) : strlen(p);
        if (len > 0u) {
            int n = snprintf(cand, sizeof(cand), "%.*s/ffmpeg", (int)len, p);
            if (n > 0 && (size_t)n < sizeof(cand) && access(cand, X_OK) == 0) {
                return true;
            }
        }
        if (!colon) {
            break;
        }
        p = colon + 1;
    }
    return false;
}
#endif

static int write_synthetic_h264_fallback(const char *path) {
    /* Minimal valid Annex-B H.264 stream (SPS + PPS + IDR followed by 11 P slices). */
    static const uint8_t k_sps_pps_idr[] = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xC0, 0x1E, 0xD9, 0x00, 0xA0, 0x47, 0xFE, 0x88,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x3C, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x33, 0xFF, 0xFE, 0xF6, 0xF0, 0x80
    };
    static const uint8_t k_p_slice[] = {
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22, 0x10, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66
    };
    uint8_t buf[2048];
    size_t pos = 0u;
    memcpy(buf + pos, k_sps_pps_idr, sizeof(k_sps_pps_idr));
    pos += sizeof(k_sps_pps_idr);
    for (int i = 0; i < 11; ++i) {
        memcpy(buf + pos, k_p_slice, sizeof(k_p_slice));
        pos += sizeof(k_p_slice);
    }
    return write_bytes_file(path, buf, pos, 0600);
}

static size_t find_start_code(const uint8_t *buf, size_t len, size_t from, size_t *out_sc_len) {
    for (size_t i = from; i + 3u <= len; ++i) {
        if (buf[i] == 0x00u && buf[i + 1u] == 0x00u) {
            if (buf[i + 2u] == 0x01u) {
                *out_sc_len = 3u;
                return i;
            }
            if (i + 3u < len && buf[i + 2u] == 0x00u && buf[i + 3u] == 0x01u) {
                *out_sc_len = 4u;
                return i;
            }
        }
    }
    return len;
}

/* Runs inside lume-sandbox-exec: verifies negative security controls and pumps
 * real H.264 Annex-B AUs through LumeCaptureSession -> AF_UNIX + memfd. */
static int run_sandboxed_sender(const char *h264_path,
                                const char *unix_sock,
                                const char *secret_path) {
#if defined(__linux__)
    /* Prove sandbox confinement persisted across execve() into the live capture sender. */
    struct rlimit core_rl;
    CHILD_CHECK(getrlimit(RLIMIT_CORE, &core_rl) == 0 && core_rl.rlim_cur == 0 && core_rl.rlim_max == 0, 9);
    CHILD_CHECK(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1, 10);
    errno = 0;
    CHILD_CHECK(open(secret_path, O_RDONLY) < 0 && errno == EACCES, 12);
#ifdef __NR_ptrace
    errno = 0;
    CHILD_CHECK(syscall(__NR_ptrace, 0x7fffffffL, 0L, 0L, 0L) == -1 && errno == EPERM, 13);
#endif
#else
    (void)secret_path;
#endif

    int fd = open(h264_path, O_RDONLY);
    CHILD_CHECK(fd >= 0, 20);
    struct stat st;
    CHILD_CHECK(fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size <= (off_t)(4u * 1024u * 1024u), 21);
    size_t fsize = (size_t)st.st_size;
    uint8_t *raw = (uint8_t *)malloc(fsize);
    CHILD_CHECK(raw != NULL, 22);
    size_t got = 0u;
    while (got < fsize) {
        ssize_t n = read(fd, raw + got, fsize - got);
        CHILD_CHECK(n > 0, 23);
        got += (size_t)n;
    }
    close(fd);

    LumeFramePool *pool = NULL;
    CHILD_CHECK(lume_frame_pool_create(7u, LUME_FRAME_POOL_MAX_IN_FLIGHT, &pool) == LUME_POOL_OK, 24);

    LumeCaptureSessionConfig scfg;
    memset(&scfg, 0, sizeof(scfg));
    scfg.tile_id = 7u;
    scfg.backend = LUME_CAPTURE_BACKEND_VIRTUAL;
    scfg.width = 320u;
    scfg.height = 180u;
    scfg.pixfmt = LUME_CAPTURE_PIXFMT_H264;
    scfg.local_media_unix_path = unix_sock;

    LumeCaptureSession *sess = NULL;
    CHILD_CHECK(lume_capture_session_create(&scfg, pool, &sess) == 0, 25);
    CHILD_CHECK(lume_capture_session_start(sess) == 0, 26);

    /* Group Annex-B NAL units into Access Units (flush on each VCL slice). */
    size_t au_start = 0u;
    bool au_has_vcl = false;
    bool au_is_idr = false;
    bool au_active = false;
    uint32_t sent_aus = 0u;

    size_t sc_len = 0u;
    size_t pos = find_start_code(raw, fsize, 0u, &sc_len);
    while (pos < fsize) {
        size_t next_sc_len = 0u;
        size_t next_pos = find_start_code(raw, fsize, pos + sc_len, &next_sc_len);
        uint8_t nal_hdr = (pos + sc_len < fsize) ? raw[pos + sc_len] : 0u;
        uint8_t nal_type = (uint8_t)(nal_hdr & 0x1Fu);
        bool is_vcl = (nal_type >= 1u && nal_type <= 5u);
        bool is_idr = (nal_type == 5u);

        if (au_active && au_has_vcl && (is_vcl || nal_type == 7u || nal_type == 8u || nal_type == 9u)) {
            uint64_t ts = (uint64_t)(sent_aus + 1u) * 33333ULL;
            CHILD_CHECK(lume_capture_virtual_produce_h264_au(
                            sess, raw + au_start, pos - au_start, ts, ts, au_is_idr) == 0,
                        27);
            sent_aus++;
            sleep_ms(3u);
            au_active = false;
            au_has_vcl = false;
            au_is_idr = false;
        }
        if (!au_active) {
            au_start = pos;
            au_active = true;
        }
        if (is_vcl) {
            au_has_vcl = true;
        }
        if (is_idr) {
            au_is_idr = true;
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }

    if (au_active && au_has_vcl && fsize > au_start) {
        uint64_t ts = (uint64_t)(sent_aus + 1u) * 33333ULL;
        CHILD_CHECK(lume_capture_virtual_produce_h264_au(
                        sess, raw + au_start, fsize - au_start, ts, ts, au_is_idr) == 0,
                    28);
        sent_aus++;
    }

    CHILD_CHECK(sent_aus >= 10u, 29);
    sleep_ms(50u);

    lume_capture_session_mark_bus_evicted(sess);
    CHILD_CHECK(lume_capture_session_destroy(sess) == 0, 30);
    lume_frame_pool_destroy(pool);
    free(raw);
    _exit(0);
}

typedef struct SinkState {
    _Atomic uint64_t aus;
    _Atomic uint64_t bytes;
    _Atomic uint64_t idrs;
} SinkState;

static int e2e_au_sink(void *ctx,
                       uint64_t seq,
                       uint64_t capture_ts_us,
                       uint64_t media_pts_us,
                       const uint8_t *au,
                       size_t len) {
    (void)seq;
    (void)capture_ts_us;
    (void)media_pts_us;
    SinkState *st = (SinkState *)ctx;
    if (!au || len < 5u) {
        return -EINVAL;
    }
    atomic_fetch_add(&st->aus, 1u);
    atomic_fetch_add(&st->bytes, len);
    if (lume_annexb_is_key(au, len, LUME_CODEC_H264)) {
        atomic_fetch_add(&st->idrs, 1u);
    }
    return 0;
}

#if defined(__SANITIZE_ADDRESS__)
#define LUME_TEST_HAS_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define LUME_TEST_HAS_ASAN 1
#else
#define LUME_TEST_HAS_ASAN 0
#endif
#else
#define LUME_TEST_HAS_ASAN 0
#endif

static int run_child_with_lsan_off_if_asan(char *const argv[], int *out_exit_code) {
    pid_t pid = fork();
    if (pid < 0) {
        return -errno;
    }
    if (pid == 0) {
#if defined(__linux__) && LUME_TEST_HAS_ASAN
        /* Under strict seccomp (ptrace=EPERM) + PR_SET_DUMPABLE=0, LSan's exit-time
         * ptrace scan cannot attach; keep ASan memory safety + UBSan active. */
        (void)setenv("ASAN_OPTIONS", "detect_leaks=0", 1);
#endif
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            close(devnull);
        }
        execv(argv[0], argv);
        _exit(127);
    }
    return wait_child_exit(pid, out_exit_code);
}

int main(int argc, char **argv) {
    if (argc == 5 && strcmp(argv[1], "--sandboxed-sender") == 0) {
        return run_sandboxed_sender(argv[2], argv[3], argv[4]);
    }

    char tmp[128];
    CHECK(make_temp_dir(tmp, sizeof(tmp)) == 0);

    char h264_dir[256], sock_dir[256], sec_dir[256];
    char h264_file[256], media_sock[256], cli_sock[256], secret_file[256];
    snprintf(h264_dir, sizeof(h264_dir), "%s/h264", tmp);
    snprintf(sock_dir, sizeof(sock_dir), "%s/sock", tmp);
    snprintf(sec_dir, sizeof(sec_dir), "%s/sec", tmp);
    snprintf(h264_file, sizeof(h264_file), "%s/h264/synth.h264", tmp);
    snprintf(media_sock, sizeof(media_sock), "%s/sock/media.sock", tmp);
    snprintf(cli_sock, sizeof(cli_sock), "%s/sock/cli.sock", tmp);
    snprintf(secret_file, sizeof(secret_file), "%s/sec/hub_identity.key", tmp);

    CHECK(mkdir(h264_dir, 0700) == 0);
    CHECK(mkdir(sock_dir, 0700) == 0);
    CHECK(mkdir(sec_dir, 0700) == 0);
    const char *mock_secret = "MOCK-HUB-IDENTITY-SECRET\n";
    CHECK(write_bytes_file(secret_file, (const uint8_t *)mock_secret,
                           strlen(mock_secret), 0600) == 0);

#if defined(__linux__)
    const char *sb_mode = "strict";
#else
    const char *sb_mode = "best-effort";
#endif

    /* Stage 1: Run real CPU-only ffmpeg under lume-sandbox-exec (when available on Linux). */
    bool ran_ffmpeg = false;
#if defined(__linux__)
    if (has_ffmpeg_in_path()) {
        char *const ff_argv[] = {
            (char *)LUME_SANDBOX_EXEC_BIN,
            (char *)"--mode", (char *)"strict",
            (char *)"--rw", h264_dir,
            (char *)"--",
            (char *)"ffmpeg",
            (char *)"-hide_banner", (char *)"-loglevel", (char *)"error", (char *)"-y",
            (char *)"-f", (char *)"lavfi", (char *)"-i", (char *)"testsrc2=size=320x180:rate=30:duration=0.6",
            (char *)"-c:v", (char *)"libx264", (char *)"-preset", (char *)"ultrafast",
            (char *)"-tune", (char *)"zerolatency", (char *)"-g", (char *)"10",
            (char *)"-bf", (char *)"0", (char *)"-pix_fmt", (char *)"yuv420p",
            (char *)"-f", (char *)"h264", h264_file,
            NULL
        };
        int ff_rc = -1;
        CHECK(run_child_with_lsan_off_if_asan(ff_argv, &ff_rc) == 0 && ff_rc == 0);
        struct stat st;
        CHECK(stat(h264_file, &st) == 0 && st.st_size >= 1024);
        ran_ffmpeg = true;

        /* Negative control: sandboxed ffmpeg MUST fail reading secret outside --rw. */
        pid_t neg_pid = fork();
        CHECK(neg_pid >= 0);
        if (neg_pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            char *const ff_neg_argv[] = {
                (char *)LUME_SANDBOX_EXEC_BIN,
                (char *)"--mode", (char *)"strict",
                (char *)"--rw", h264_dir,
                (char *)"--",
                (char *)"ffmpeg",
                (char *)"-hide_banner", (char *)"-loglevel", (char *)"error",
                (char *)"-i", secret_file,
                (char *)"-f", (char *)"null", (char *)"-",
                NULL
            };
            execv(ff_neg_argv[0], ff_neg_argv);
            _exit(127);
        }
        int neg_rc = -1;
        CHECK(wait_child_exit(neg_pid, &neg_rc) == 0 && neg_rc != 0);
    } else {
        const char *req = getenv("LUME_SANDBOX_REQUIRE_FFMPEG");
        CHECK(!(req && strcmp(req, "1") == 0));
        printf("[SKIP] real sandboxed ffmpeg test — ffmpeg not in PATH (using synthetic H.264 fallback)\n");
        CHECK(write_synthetic_h264_fallback(h264_file) == 0);
    }
#else
    printf("[SKIP] real sandboxed ffmpeg test — non-Linux host (using synthetic H.264 fallback)\n");
    CHECK(write_synthetic_h264_fallback(h264_file) == 0);
#endif

    /* Stage 2: Sandboxed capture sender -> AF_UNIX SOCK_SEQPACKET + sealed memfd -> receiver. */
    LumeLocalMediaReceiverConfig rcfg;
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = media_sock;
    rcfg.tile_id = 7u;
    rcfg.codec = LUME_CODEC_H264;
    rcfg.ring_slots = 8u;
    rcfg.max_au_bytes = 256u * 1024u;

    LumeLocalMediaReceiver *rx = NULL;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);
    SinkState sink_st;
    atomic_init(&sink_st.aus, 0u);
    atomic_init(&sink_st.bytes, 0u);
    atomic_init(&sink_st.idrs, 0u);
    CHECK(lume_local_media_receiver_start_pts(rx, e2e_au_sink, &sink_st) == 0);

    char *const sender_argv[] = {
        (char *)LUME_SANDBOX_EXEC_BIN,
        (char *)"--mode", (char *)sb_mode,
        (char *)"--ro", h264_dir,
        (char *)"--rw", sock_dir,
        (char *)"--",
        argv[0],
        (char *)"--sandboxed-sender",
        h264_file,
        media_sock,
        secret_file,
        NULL
    };
    int sender_rc = -1;
    CHECK(run_child_with_lsan_off_if_asan(sender_argv, &sender_rc) == 0 && sender_rc == 0);

    for (unsigned i = 0u; i < 60u && atomic_load(&sink_st.aus) < 10u; ++i) {
        sleep_ms(25u);
    }

    LumeLocalMediaReceiverStats rstats;
    lume_local_media_receiver_get_stats(rx, &rstats);
    lume_local_media_receiver_stop(rx);
    lume_local_media_receiver_destroy(rx);

    CHECK(atomic_load(&sink_st.aus) >= 10u);
    CHECK(atomic_load(&sink_st.idrs) >= 1u);
    CHECK(atomic_load(&sink_st.bytes) > 0u);
    CHECK(rstats.connections_accepted >= 1u);
    CHECK(rstats.auth_rejected == 0u);
    CHECK(rstats.rejected_malformed == 0u);
    CHECK(rstats.rejected_oversize == 0u);
    CHECK(rstats.rejected_bounds == 0u);

    /* Stage 3: Standalone lume-capture --sandbox CLI (self-test + --run over AF_UNIX + fail-closed). */
    char *const cap_st_argv[] = {
        (char *)LUME_CAPTURE_BIN,
        (char *)"--self-test",
        (char *)"--sandbox", (char *)sb_mode,
        NULL
    };
    int cap_st_rc = -1;
    CHECK(run_child_with_lsan_off_if_asan(cap_st_argv, &cap_st_rc) == 0 && cap_st_rc == 0);

    /* Standalone lume-capture --run --sandbox with real AF_UNIX receiver + source.evict drain. */
    memset(&rcfg, 0, sizeof(rcfg));
    rcfg.socket_path = cli_sock;
    rcfg.tile_id = 5u;
    rcfg.codec = LUME_CODEC_H264;
    CHECK(lume_local_media_receiver_create(&rcfg, &rx) == 0);
    SinkState cli_sink;
    atomic_init(&cli_sink.aus, 0u);
    atomic_init(&cli_sink.bytes, 0u);
    atomic_init(&cli_sink.idrs, 0u);
    CHECK(lume_local_media_receiver_start_pts(rx, e2e_au_sink, &cli_sink) == 0);

    int in_pipe[2], out_pipe[2];
    CHECK(pipe(in_pipe) == 0 && pipe(out_pipe) == 0);
    pid_t cap_pid = fork();
    CHECK(cap_pid >= 0);
    if (cap_pid == 0) {
#if defined(__linux__) && LUME_TEST_HAS_ASAN
        (void)setenv("ASAN_OPTIONS", "detect_leaks=0", 1);
#endif
        dup2(in_pipe[0], STDIN_FILENO);
        dup2(out_pipe[1], STDOUT_FILENO);
        close(in_pipe[0]);
        close(in_pipe[1]);
        close(out_pipe[0]);
        close(out_pipe[1]);
        char *const cap_run_argv[] = {
            (char *)LUME_CAPTURE_BIN,
            (char *)"--run",
            (char *)"--backend", (char *)"virtual",
            (char *)"--pixfmt", (char *)"h264",
            (char *)"--device", (char *)"/nonexistent_ignored_under_virtual",
            (char *)"--tile-id", (char *)"5",
            (char *)"--esp-hid", (char *)"none",
            (char *)"--local-unix", cli_sock,
            (char *)"--idle-timeout-ms", (char *)"5000",
            (char *)"--sandbox", (char *)sb_mode,
            NULL
        };
        execv(cap_run_argv[0], cap_run_argv);
        _exit(127);
    }
    close(in_pipe[0]);
    close(out_pipe[1]);

    /* Wait until sandboxed lume-capture actually streams >= 1 real H.264 AU
     * over AF_UNIX + memfd before sending source.evict. */
    for (unsigned i = 0u; i < 120u && atomic_load(&cli_sink.aus) < 1u; ++i) {
        sleep_ms(25u);
    }
    CHECK(atomic_load(&cli_sink.aus) >= 1u);

    const char *evict = "{\"v\":1,\"type\":\"source.evict\",\"tile_id\":5,\"reason\":\"fifo\"}\n";
    CHECK(write(in_pipe[1], evict, strlen(evict)) == (ssize_t)strlen(evict));
    close(in_pipe[1]);

    char cap_out[4096];
    size_t cap_used = 0u;
    for (;;) {
        ssize_t n = read(out_pipe[0], cap_out + cap_used, sizeof(cap_out) - 1u - cap_used);
        if (n <= 0) {
            break;
        }
        cap_used += (size_t)n;
        if (cap_used >= sizeof(cap_out) - 1u) {
            break;
        }
    }
    cap_out[cap_used] = '\0';
    close(out_pipe[0]);

    int cap_rc = -1;
    CHECK(wait_child_exit(cap_pid, &cap_rc) == 0 && cap_rc == 0);
    CHECK(strstr(cap_out, "\"starting\"") != NULL);
    CHECK(strstr(cap_out, "\"active\"") != NULL);
    CHECK(strstr(cap_out, "\"draining\"") != NULL);
    CHECK(strstr(cap_out, "\"stopped\"") != NULL);

    lume_local_media_receiver_get_stats(rx, &rstats);
    lume_local_media_receiver_stop(rx);
    lume_local_media_receiver_destroy(rx);
    CHECK(rstats.connections_accepted >= 1u);
    CHECK(rstats.auth_rejected == 0u);
    CHECK(atomic_load(&cli_sink.aus) >= 1u);
    CHECK(atomic_load(&cli_sink.idrs) >= 1u);

    /* Fail-closed controls: refuse root, relative, and ambient /tmp --local-unix,
     * and refuse --backend v4l2 without valid --device before sandboxing. */
    const char *bad_unix_cases[3] = {
        "/bad.sock",
        "relative.sock",
        "/tmp/lume-nonexistent-ambient-test.sock"
    };
    for (size_t c = 0u; c < 3u; ++c) {
        pid_t bad_pid = fork();
        CHECK(bad_pid >= 0);
        if (bad_pid == 0) {
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            char *const bad_argv[] = {
                (char *)LUME_CAPTURE_BIN,
                (char *)"--run",
                (char *)"--backend", (char *)"virtual",
                (char *)"--esp-hid", (char *)"none",
                (char *)"--local-unix", (char *)bad_unix_cases[c],
                (char *)"--sandbox", (char *)sb_mode,
                NULL
            };
            execv(bad_argv[0], bad_argv);
            _exit(127);
        }
        int bad_rc = -1;
        CHECK(wait_child_exit(bad_pid, &bad_rc) == 0 && bad_rc != 0);
    }

    pid_t bad_v4l2_pid = fork();
    CHECK(bad_v4l2_pid >= 0);
    if (bad_v4l2_pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        char *const bad_v4l2_argv[] = {
            (char *)LUME_CAPTURE_BIN,
            (char *)"--run",
            (char *)"--backend", (char *)"v4l2",
            (char *)"--esp-hid", (char *)"none",
            (char *)"--sandbox", (char *)sb_mode,
            NULL
        };
        execv(bad_v4l2_argv[0], bad_v4l2_argv);
        _exit(127);
    }
    int bad_v4l2_rc = -1;
    CHECK(wait_child_exit(bad_v4l2_pid, &bad_v4l2_rc) == 0 && bad_v4l2_rc != 0);

    /* Clean up ephemeral temp files. */
    (void)unlink(cli_sock);
    (void)unlink(media_sock);
    (void)unlink(h264_file);
    (void)unlink(secret_file);
    (void)rmdir(sock_dir);
    (void)rmdir(h264_dir);
    (void)rmdir(sec_dir);
    (void)rmdir(tmp);

    printf("PASS test_sandbox_capture_e2e (mode=%s ffmpeg=%s aus=%llu idrs=%llu)\n",
           sb_mode,
           ran_ffmpeg ? "real-sandboxed" : "fallback",
           (unsigned long long)atomic_load(&sink_st.aus),
           (unsigned long long)atomic_load(&sink_st.idrs));
    return 0;
}
