/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Contract 6 (AdapterLifecycle) controller, process resource telemetry,
 * adapter.heartbeat NDJSON emitter, and shared portable utilities.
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

#include "capture_internal.h"
#include "lume_capture_lifecycle.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <sys/syscall.h>
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001u
#endif
#elif defined(__APPLE__)
#include <mach/mach.h>
#endif

/* ---- Portable shared utilities (capture_internal.h) ---- */

uint64_t lume_capture_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

uint64_t lume_capture_now_ms(void) {
    return lume_capture_now_us() / 1000u;
}

size_t lume_capture_json_escape(char* dst, size_t dst_cap, const char* src, size_t src_len) {
    if (!dst || dst_cap == 0u) {
        return 0u;
    }
    if (!src || src_len == 0u) {
        dst[0] = '\0';
        return 0u;
    }
    size_t out = 0u;
    for (size_t i = 0u; i < src_len && out + 1u < dst_cap; ++i) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = (char)c;
        } else if (c == '\n') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = 'n';
        } else if (c == '\r') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = 'r';
        } else if (c == '\t') {
            if (out + 2u >= dst_cap) {
                break;
            }
            dst[out++] = '\\';
            dst[out++] = 't';
        } else if (c < 0x20u || c == 0x7Fu) {
            if (out + 6u >= dst_cap) {
                break;
            }
            char ubuf[16];
            int w = snprintf(ubuf, sizeof(ubuf), "\\u%04x", (unsigned int)c);
            if (w != 6) {
                break;
            }
            memcpy(dst + out, ubuf, 6u);
            out += 6u;
        } else {
            dst[out++] = (char)c;
        }
    }
    dst[out] = '\0';
    return out;
}

bool lume_capture_valid_ifname(const char* name) {
    if (!name) {
        return false;
    }
    size_t len = strlen(name);
    if (len < 1u || len > 15u) {
        return false;
    }
    if (name[0] == '.' || name[0] == '-') {
        return false;
    }
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)name[i];
        bool ok = (c >= 'a' && c <= 'z') ||
                  (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') ||
                  c == '_' || c == '.' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool lume_capture_strcasestr_ascii(const char* haystack, const char* needle) {
    if (!haystack || !needle) {
        return false;
    }
    size_t nlen = strlen(needle);
    if (nlen == 0u) {
        return true;
    }
    size_t hlen = strlen(haystack);
    if (nlen > hlen) {
        return false;
    }
    for (size_t i = 0u; i + nlen <= hlen; ++i) {
        bool match = true;
        for (size_t j = 0u; j < nlen; ++j) {
            if (tolower((unsigned char)haystack[i + j]) != tolower((unsigned char)needle[j])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

#if !defined(__linux__)
static _Atomic uint32_t g_cap_shm_seq = 1u;
#endif

int lume_capture_create_anon_shm(size_t size_bytes, int* out_fd, void** out_map) {
    if (size_bytes == 0u || !out_fd) {
        return -EINVAL;
    }
    *out_fd = -1;
    if (out_map) {
        *out_map = NULL;
    }

    int fd = -1;
#if defined(__linux__)
#if defined(SYS_memfd_create)
    fd = (int)syscall(SYS_memfd_create, "lume_capture_buf", (unsigned int)MFD_CLOEXEC);
#endif
    if (fd < 0) {
        return -errno;
    }
#else
    /* macOS / BSD: short unique shm_open name (<31 chars) immediately unlinked. */
    char name[32];
    for (unsigned attempt = 0u; attempt < 32u; ++attempt) {
        uint32_t seq = atomic_fetch_add(&g_cap_shm_seq, 1u);
        (void)snprintf(name, sizeof(name), "/lcap_%u_%u",
                       (unsigned)(getpid() & 0xFFFFu), (unsigned)(seq & 0xFFFFFu));
        fd = shm_open(name, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            (void)shm_unlink(name);
            int fl = fcntl(fd, F_GETFD);
            if (fl >= 0) {
                (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC);
            }
            break;
        }
        if (errno != EEXIST) {
            return -errno;
        }
    }
    if (fd < 0) {
        return -EEXIST;
    }
#endif

    if (ftruncate(fd, (off_t)size_bytes) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    if (out_map) {
        void* map = mmap(NULL, size_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) {
            int err = -errno;
            close(fd);
            return err;
        }
        *out_map = map;
    }

    *out_fd = fd;
    return 0;
}

/* ---- Contract 6 Lifecycle Implementation ---- */

void lume_capture_lifecycle_default_config(LumeCaptureLifecycleConfig* cfg) {
    if (!cfg) {
        return;
    }
    cfg->idle_timeout_ms = LUME_CAPTURE_DEFAULT_IDLE_TIMEOUT_MS;
    cfg->heartbeat_interval_ms = LUME_CAPTURE_DEFAULT_HEARTBEAT_MS;
    cfg->max_rss_mb = LUME_CAPTURE_DEFAULT_MAX_RSS_MB;
    cfg->max_fds = LUME_CAPTURE_DEFAULT_MAX_FDS;
}

int lume_capture_lifecycle_validate_config(const LumeCaptureLifecycleConfig* cfg) {
    if (!cfg) {
        return -EINVAL;
    }
    if (cfg->idle_timeout_ms < LUME_CAPTURE_MIN_IDLE_TIMEOUT_MS ||
        cfg->idle_timeout_ms > LUME_CAPTURE_MAX_IDLE_TIMEOUT_MS) {
        return -EINVAL;
    }
    if (cfg->heartbeat_interval_ms < LUME_CAPTURE_MIN_HEARTBEAT_MS ||
        cfg->heartbeat_interval_ms > LUME_CAPTURE_MAX_HEARTBEAT_MS) {
        return -EINVAL;
    }
    if (cfg->max_rss_mb < LUME_CAPTURE_MIN_MAX_RSS_MB ||
        cfg->max_rss_mb > LUME_CAPTURE_MAX_MAX_RSS_MB) {
        return -EINVAL;
    }
    if (cfg->max_fds < LUME_CAPTURE_MIN_MAX_FDS ||
        cfg->max_fds > LUME_CAPTURE_MAX_MAX_FDS) {
        return -EINVAL;
    }
    return 0;
}

int lume_capture_lifecycle_init(LumeCaptureLifecycle* lc,
                                const LumeCaptureLifecycleConfig* cfg,
                                uint64_t now_ms) {
    if (!lc) {
        return -EINVAL;
    }
    LumeCaptureLifecycleConfig effective;
    if (cfg) {
        effective = *cfg;
    } else {
        lume_capture_lifecycle_default_config(&effective);
    }
    int rc = lume_capture_lifecycle_validate_config(&effective);
    if (rc != 0) {
        return rc;
    }

    memset(lc, 0, sizeof(*lc));
    lc->cfg = effective;
    lc->state = LUME_ADAPTER_STATE_STARTING;
    lc->active_tiles = 0u;
    lc->started_ms = now_ms;
    lc->idle_since_ms = now_ms;
    lc->last_heartbeat_ms = now_ms;
    lc->heartbeat_sent = false;
    lc->state_dirty = true;
    return 0;
}

int lume_capture_lifecycle_mark_ready(LumeCaptureLifecycle* lc, uint64_t now_ms) {
    if (!lc) {
        return -EINVAL;
    }
    if (lc->state != LUME_ADAPTER_STATE_STARTING) {
        return -EINVAL;
    }
    if (lc->active_tiles > 0u) {
        lc->state = LUME_ADAPTER_STATE_ACTIVE;
    } else {
        lc->state = LUME_ADAPTER_STATE_IDLE;
        lc->idle_since_ms = now_ms;
    }
    lc->state_dirty = true;
    return 0;
}

int lume_capture_lifecycle_tile_attached(LumeCaptureLifecycle* lc, uint64_t now_ms) {
    if (!lc) {
        return -EINVAL;
    }
    if (lc->state == LUME_ADAPTER_STATE_DRAINING || lc->state == LUME_ADAPTER_STATE_STOPPED) {
        return -ESHUTDOWN;
    }
    if (lc->active_tiles >= LUME_CAPTURE_MAX_ACTIVE_TILES) {
        return -ENOSPC;
    }
    lc->active_tiles++;
    lc->idle_since_ms = now_ms;
    if (lc->state != LUME_ADAPTER_STATE_ACTIVE) {
        lc->state = LUME_ADAPTER_STATE_ACTIVE;
        lc->state_dirty = true;
    }
    return 0;
}

int lume_capture_lifecycle_tile_detached(LumeCaptureLifecycle* lc, uint64_t now_ms) {
    if (!lc) {
        return -EINVAL;
    }
    if (lc->active_tiles == 0u) {
        return -ENOENT;
    }
    lc->active_tiles--;
    if (lc->active_tiles == 0u && lc->state == LUME_ADAPTER_STATE_ACTIVE) {
        lc->state = LUME_ADAPTER_STATE_IDLE;
        lc->idle_since_ms = now_ms;
        lc->state_dirty = true;
    }
    return 0;
}

uint64_t lume_capture_lifecycle_idle_ms(const LumeCaptureLifecycle* lc, uint64_t now_ms) {
    if (!lc) {
        return 0u;
    }
    if (lc->state != LUME_ADAPTER_STATE_IDLE && lc->state != LUME_ADAPTER_STATE_DRAINING) {
        return 0u;
    }
    if (lc->active_tiles > 0u || now_ms < lc->idle_since_ms) {
        return 0u;
    }
    return now_ms - lc->idle_since_ms;
}

int lume_capture_lifecycle_tick(LumeCaptureLifecycle* lc,
                                uint64_t now_ms,
                                bool* out_should_drain) {
    if (!lc) {
        return -EINVAL;
    }
    if (out_should_drain) {
        *out_should_drain = false;
    }
    if (lc->state == LUME_ADAPTER_STATE_IDLE) {
        uint64_t idle = lume_capture_lifecycle_idle_ms(lc, now_ms);
        if (idle >= (uint64_t)lc->cfg.idle_timeout_ms) {
            lc->state = LUME_ADAPTER_STATE_DRAINING;
            lc->state_dirty = true;
            if (out_should_drain) {
                *out_should_drain = true;
            }
        }
    } else if (lc->state == LUME_ADAPTER_STATE_DRAINING) {
        if (out_should_drain) {
            *out_should_drain = true;
        }
    }
    return 0;
}

int lume_capture_lifecycle_begin_drain(LumeCaptureLifecycle* lc, uint64_t now_ms) {
    if (!lc) {
        return -EINVAL;
    }
    if (lc->state == LUME_ADAPTER_STATE_STOPPED) {
        return -EALREADY;
    }
    if (lc->state != LUME_ADAPTER_STATE_DRAINING) {
        if (lc->active_tiles == 0u && lc->state != LUME_ADAPTER_STATE_IDLE) {
            lc->idle_since_ms = now_ms;
        }
        lc->state = LUME_ADAPTER_STATE_DRAINING;
        lc->state_dirty = true;
    }
    return 0;
}

int lume_capture_lifecycle_finish_stop(LumeCaptureLifecycle* lc, uint64_t now_ms) {
    (void)now_ms;
    if (!lc) {
        return -EINVAL;
    }
    if (lc->state == LUME_ADAPTER_STATE_STOPPED) {
        return 0;
    }
    if (lc->state != LUME_ADAPTER_STATE_DRAINING) {
        return -EINVAL;
    }
    if (lc->active_tiles != 0u) {
        return -EBUSY;
    }
    lc->state = LUME_ADAPTER_STATE_STOPPED;
    lc->state_dirty = true;
    return 0;
}

bool lume_capture_lifecycle_heartbeat_due(const LumeCaptureLifecycle* lc, uint64_t now_ms) {
    if (!lc) {
        return false;
    }
    if (!lc->heartbeat_sent || lc->state_dirty) {
        return true;
    }
    if (now_ms >= lc->last_heartbeat_ms &&
        (now_ms - lc->last_heartbeat_ms) >= (uint64_t)lc->cfg.heartbeat_interval_ms) {
        return true;
    }
    return false;
}

const char* lume_adapter_state_str(LumeAdapterState state) {
    switch (state) {
    case LUME_ADAPTER_STATE_STARTING: return "starting";
    case LUME_ADAPTER_STATE_ACTIVE:   return "active";
    case LUME_ADAPTER_STATE_IDLE:     return "idle";
    case LUME_ADAPTER_STATE_DRAINING: return "draining";
    case LUME_ADAPTER_STATE_STOPPED:  return "stopped";
    default:                          return "stopped";
    }
}

static uint32_t count_open_fds_in_dir(const char* path) {
    DIR* dir = opendir(path);
    if (!dir) {
        return 0u;
    }
    uint32_t count = 0u;
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        if (ent->d_name[0] == '.') {
            continue;
        }
        count++;
    }
    closedir(dir);
    /* Subtract 1 for the DIR fd opened during scan if non-zero. */
    return count > 0u ? (count - 1u) : 0u;
}

int lume_capture_probe_resources(const LumeCaptureLifecycleConfig* cfg,
                                 LumeCaptureResourceUsage* out) {
    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

#if defined(__linux__)
    FILE* f = fopen("/proc/self/statm", "r");
    if (f) {
        unsigned long size_pages = 0ul;
        unsigned long rss_pages = 0ul;
        if (fscanf(f, "%lu %lu", &size_pages, &rss_pages) == 2) {
            long page_sz = sysconf(_SC_PAGESIZE);
            if (page_sz > 0) {
                uint64_t bytes = (uint64_t)rss_pages * (uint64_t)page_sz;
                out->rss_mb = (uint32_t)(bytes / (1024u * 1024u));
            }
        }
        fclose(f);
    }
    out->open_fds = count_open_fds_in_dir("/proc/self/fd");
#elif defined(__APPLE__)
    struct mach_task_basic_info info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        out->rss_mb = (uint32_t)(info.resident_size / (1024u * 1024u));
    } else {
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            out->rss_mb = (uint32_t)((uint64_t)ru.ru_maxrss / (1024u * 1024u));
        }
    }
    out->open_fds = count_open_fds_in_dir("/dev/fd");
#else
    struct rusage ru;
    if (getrusage(RUSAGE_SELF, &ru) == 0) {
        out->rss_mb = (uint32_t)((uint64_t)ru.ru_maxrss / 1024u);
    }
#endif

    if (cfg) {
        out->over_rss_limit = (out->rss_mb > cfg->max_rss_mb);
        out->over_fd_limit = (out->open_fds > cfg->max_fds);
    }
    return 0;
}

int lume_capture_lifecycle_format_heartbeat(LumeCaptureLifecycle* lc,
                                            uint64_t now_ms,
                                            uint32_t rss_mb,
                                            uint32_t open_fds,
                                            char* out,
                                            size_t out_cap,
                                            size_t* out_len) {
    if (!lc || !out || out_cap < 32u) {
        return -EINVAL;
    }
    uint64_t idle_ms = lume_capture_lifecycle_idle_ms(lc, now_ms);
    int n = snprintf(
        out, out_cap,
        "{\"v\":1,\"type\":\"adapter.heartbeat\",\"adapter\":\"%s\",\"state\":\"%s\","
        "\"auth_strength\":\"%s\",\"idle_ms\":%llu,\"rss_mb\":%u,\"open_fds\":%u,\"active_tiles\":%u}",
        LUME_CAPTURE_ADAPTER_NAME,
        lume_adapter_state_str(lc->state),
        LUME_CAPTURE_AUTH_STRENGTH,
        (unsigned long long)idle_ms,
        (unsigned)rss_mb,
        (unsigned)open_fds,
        (unsigned)lc->active_tiles);
    if (n < 0 || (size_t)n >= out_cap) {
        return -ENOBUFS;
    }
    lc->last_heartbeat_ms = now_ms;
    lc->heartbeat_sent = true;
    lc->state_dirty = false;
    if (out_len) {
        *out_len = (size_t)n;
    }
    return 0;
}
