/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Linux PipeWire low-latency output backend dynamically loaded via dlopen()
 * (`libpipewire-0.3.so.0`), requiring zero compile-time PipeWire headers or
 * link-time dependencies.
 *
 * Returns LUME_AUDIO_ERR_UNAVAILABLE cleanly if `libpipewire-0.3.so.0` is
 * absent or no PipeWire daemon is reachable, allowing backend_select.c to
 * cascade automatically to ALSA.
 */

#if defined(__linux__) && !defined(__ANDROID__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "backend_internal.h"

#if (defined(__linux__) && !defined(__ANDROID__)) || defined(LUME_AUDIO_BUILD_LINUX_DLOPEN_BACKENDS)

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Frozen PipeWire 0.3 / SPA ABI constants (spa/utils/type.h, spa/param/format.h, audio/raw.h). */
#define LUME_SPA_DIRECTION_OUTPUT         1
#define LUME_SPA_TYPE_Id                  3u
#define LUME_SPA_TYPE_Int                 4u
#define LUME_SPA_TYPE_Array               13u
#define LUME_SPA_TYPE_Object              15u
#define LUME_SPA_TYPE_OBJECT_Format       0x40003u /* SPA_TYPE_OBJECT_Format (0x40002 is Props) */
#define LUME_SPA_PARAM_EnumFormat         3u
#define LUME_SPA_FORMAT_mediaType         1u
#define LUME_SPA_FORMAT_mediaSubtype      2u
#define LUME_SPA_FORMAT_AUDIO_format      0x10001u
#define LUME_SPA_FORMAT_AUDIO_rate        0x10003u
#define LUME_SPA_FORMAT_AUDIO_channels    0x10004u
#define LUME_SPA_FORMAT_AUDIO_position    0x10005u
#define LUME_SPA_MEDIA_TYPE_audio         1u
#define LUME_SPA_MEDIA_SUBTYPE_raw        1u
#define LUME_SPA_AUDIO_FORMAT_F32_LE      0x11bu
#define LUME_SPA_AUDIO_CHANNEL_FL         3u
#define LUME_SPA_AUDIO_CHANNEL_FR         4u

#define LUME_PW_ID_ANY                    0xffffffffu
#define LUME_PW_STREAM_FLAG_AUTOCONNECT   (1u << 0)
#define LUME_PW_STREAM_FLAG_INACTIVE      (1u << 1)
#define LUME_PW_STREAM_FLAG_MAP_BUFFERS   (1u << 2)
#define LUME_PW_STREAM_FLAG_RT_PROCESS    (1u << 4)
#define LUME_PW_STREAM_STATE_ERROR        (-1)
#define LUME_PW_STREAM_STATE_UNCONNECTED  0
#define LUME_PW_STREAM_STATE_CONNECTING   1
#define LUME_PW_STREAM_STATE_PAUSED       2
#define LUME_PW_STREAM_STATE_STREAMING    3

struct pw_loop;
struct pw_thread_loop;
struct pw_context;
struct pw_core;
struct pw_properties;
struct pw_stream;
struct spa_dict;

struct lume_spa_pod {
    uint32_t size;
    uint32_t type;
};

struct lume_spa_pod_object_body {
    uint32_t type;
    uint32_t id;
};

/* 8-byte aligned SPA POD property holding a 32-bit Id or Int value (24 bytes). */
struct lume_spa_pod_prop_u32 {
    uint32_t key;
    uint32_t flags;
    struct lume_spa_pod value;
    uint32_t payload;
    uint32_t pad;
};

/* 8-byte aligned SPA POD property holding a 2-element Id array [FL, FR] (32 bytes). */
struct lume_spa_pod_prop_pos2 {
    uint32_t key;
    uint32_t flags;
    struct lume_spa_pod value;
    struct lume_spa_pod child;
    uint32_t elems[2];
};

struct lume_spa_audio_format_pod {
    _Alignas(8) struct lume_spa_pod pod;
    struct lume_spa_pod_object_body body;
    struct lume_spa_pod_prop_u32 media_type;
    struct lume_spa_pod_prop_u32 media_subtype;
    struct lume_spa_pod_prop_u32 audio_format;
    struct lume_spa_pod_prop_u32 audio_rate;
    struct lume_spa_pod_prop_u32 audio_channels;
    struct lume_spa_pod_prop_pos2 audio_position;
};

_Static_assert(sizeof(struct lume_spa_pod) == 8u, "spa_pod size");
_Static_assert(sizeof(struct lume_spa_pod_prop_u32) == 24u, "spa_pod_prop_u32 8-byte aligned");
_Static_assert(sizeof(struct lume_spa_pod_prop_pos2) == 32u, "spa_pod_prop_pos2 8-byte aligned");
_Static_assert(sizeof(struct lume_spa_audio_format_pod) == 168u, "spa_audio_format_pod size");
_Static_assert(_Alignof(struct lume_spa_audio_format_pod) >= 8u, "SPA POD must be 8-byte aligned");

struct lume_spa_chunk {
    uint32_t offset;
    uint32_t size;
    int32_t stride;
    int32_t flags;
};

struct lume_spa_data {
    uint32_t type;
    uint32_t flags;
    int64_t fd;
    uint32_t mapoffset;
    uint32_t maxsize;
    void *data;
    struct lume_spa_chunk *chunk;
};

struct lume_spa_buffer {
    uint32_t n_metas;
    uint32_t n_datas;
    void *metas;
    struct lume_spa_data *datas;
};

struct lume_pw_buffer {
    struct lume_spa_buffer *buffer;
    void *user_data;
    uint64_t size;
    uint64_t requested; /* Valid when libpipewire >= 0.3.49 */
};

struct lume_spa_fraction {
    uint32_t num;
    uint32_t den;
};

struct lume_pw_time {
    int64_t now;
    struct lume_spa_fraction rate;
    uint64_t ticks;
    int64_t delay;
    uint64_t queued;
    uint64_t buffered;
    uint32_t queued_buffers;
    uint32_t avail_buffers;
};

/* PipeWire 0.3 version-0 stream events layout (compatible with all PipeWire 0.3.x & 1.x). */
struct lume_pw_stream_events {
    uint32_t version;
    void (*destroy)(void *data);
    void (*state_changed)(void *data, int old_state, int state, const char *error);
    void (*control_info)(void *data, uint32_t id, const void *control);
    void (*io_changed)(void *data, uint32_t id, void *area, uint32_t size);
    void (*param_changed)(void *data, uint32_t id, const struct lume_spa_pod *param);
    void (*add_buffer)(void *data, struct lume_pw_buffer *buffer);
    void (*remove_buffer)(void *data, struct lume_pw_buffer *buffer);
    void (*process)(void *data);
    void (*drained)(void *data);
};

typedef struct PipeWireApi {
    void *dl_handle;
    bool loaded;
    bool has_buf_requested; /* libpipewire >= 0.3.49 */
    void (*pw_init)(int *argc, char ***argv);
    const char *(*pw_get_library_version)(void);
    struct pw_thread_loop *(*pw_thread_loop_new)(const char *name, const struct spa_dict *props);
    void (*pw_thread_loop_destroy)(struct pw_thread_loop *loop);
    struct pw_loop *(*pw_thread_loop_get_loop)(struct pw_thread_loop *loop);
    int (*pw_thread_loop_start)(struct pw_thread_loop *loop);
    void (*pw_thread_loop_stop)(struct pw_thread_loop *loop);
    void (*pw_thread_loop_lock)(struct pw_thread_loop *loop);
    void (*pw_thread_loop_unlock)(struct pw_thread_loop *loop);
    struct pw_context *(*pw_context_new)(struct pw_loop *main_loop,
                                         struct pw_properties *props,
                                         size_t user_data_size);
    void (*pw_context_destroy)(struct pw_context *context);
    struct pw_core *(*pw_context_connect)(struct pw_context *context,
                                          struct pw_properties *properties,
                                          size_t user_data_size);
    int (*pw_core_disconnect)(struct pw_core *core);
    struct pw_properties *(*pw_properties_new)(const char *key, ...);
    struct pw_stream *(*pw_stream_new_simple)(struct pw_loop *loop,
                                              const char *name,
                                              struct pw_properties *props,
                                              const struct lume_pw_stream_events *events,
                                              void *data);
    void (*pw_stream_destroy)(struct pw_stream *stream);
    int (*pw_stream_connect)(struct pw_stream *stream,
                             int direction,
                             uint32_t target_id,
                             uint32_t flags,
                             const struct lume_spa_pod **params,
                             uint32_t n_params);
    int (*pw_stream_disconnect)(struct pw_stream *stream);
    int (*pw_stream_set_active)(struct pw_stream *stream, bool active);
    struct lume_pw_buffer *(*pw_stream_dequeue_buffer)(struct pw_stream *stream);
    int (*pw_stream_queue_buffer)(struct pw_stream *stream, struct lume_pw_buffer *buffer);
    int (*pw_stream_get_time_n)(struct pw_stream *stream, struct lume_pw_time *time, size_t size);
} PipeWireApi;

static pthread_mutex_t g_pw_load_lock = PTHREAD_MUTEX_INITIALIZER;
static PipeWireApi g_pw_api;

static bool load_pw_sym(void *handle, const char *name, void *fn_out, size_t fn_size) {
    void *sym = dlsym(handle, name);
    if (sym == NULL) {
        return false;
    }
    memcpy(fn_out, &sym, fn_size);
    return true;
}

static bool pw_version_at_least(const char *ver, int req_major, int req_minor, int req_micro) {
    if (ver == NULL) {
        return false;
    }
    int maj = 0;
    int min = 0;
    int mic = 0;
    if (sscanf(ver, "%d.%d.%d", &maj, &min, &mic) < 3) {
        return false;
    }
    if (maj != req_major) {
        return maj > req_major;
    }
    if (min != req_minor) {
        return min > req_minor;
    }
    return mic >= req_micro;
}

static uint64_t monotonic_now_us(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return 0u;
    }
    return ((uint64_t)ts.tv_sec * 1000000ULL) + ((uint64_t)ts.tv_nsec / 1000ULL);
}

static int ensure_pipewire_loaded(void) {
    pthread_mutex_lock(&g_pw_load_lock);
    if (g_pw_api.loaded) {
        pthread_mutex_unlock(&g_pw_load_lock);
        return LUME_AUDIO_OK;
    }

    void *h = dlopen("libpipewire-0.3.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (h == NULL) {
        pthread_mutex_unlock(&g_pw_load_lock);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    PipeWireApi api;
    memset(&api, 0, sizeof(api));
    api.dl_handle = h;

    bool ok =
        load_pw_sym(h, "pw_init", &api.pw_init, sizeof(api.pw_init)) &&
        load_pw_sym(h, "pw_thread_loop_new", &api.pw_thread_loop_new, sizeof(api.pw_thread_loop_new)) &&
        load_pw_sym(h, "pw_thread_loop_destroy", &api.pw_thread_loop_destroy, sizeof(api.pw_thread_loop_destroy)) &&
        load_pw_sym(h, "pw_thread_loop_get_loop", &api.pw_thread_loop_get_loop, sizeof(api.pw_thread_loop_get_loop)) &&
        load_pw_sym(h, "pw_thread_loop_start", &api.pw_thread_loop_start, sizeof(api.pw_thread_loop_start)) &&
        load_pw_sym(h, "pw_thread_loop_stop", &api.pw_thread_loop_stop, sizeof(api.pw_thread_loop_stop)) &&
        load_pw_sym(h, "pw_thread_loop_lock", &api.pw_thread_loop_lock, sizeof(api.pw_thread_loop_lock)) &&
        load_pw_sym(h, "pw_thread_loop_unlock", &api.pw_thread_loop_unlock, sizeof(api.pw_thread_loop_unlock)) &&
        load_pw_sym(h, "pw_context_new", &api.pw_context_new, sizeof(api.pw_context_new)) &&
        load_pw_sym(h, "pw_context_destroy", &api.pw_context_destroy, sizeof(api.pw_context_destroy)) &&
        load_pw_sym(h, "pw_context_connect", &api.pw_context_connect, sizeof(api.pw_context_connect)) &&
        load_pw_sym(h, "pw_core_disconnect", &api.pw_core_disconnect, sizeof(api.pw_core_disconnect)) &&
        load_pw_sym(h, "pw_properties_new", &api.pw_properties_new, sizeof(api.pw_properties_new)) &&
        load_pw_sym(h, "pw_stream_new_simple", &api.pw_stream_new_simple, sizeof(api.pw_stream_new_simple)) &&
        load_pw_sym(h, "pw_stream_destroy", &api.pw_stream_destroy, sizeof(api.pw_stream_destroy)) &&
        load_pw_sym(h, "pw_stream_connect", &api.pw_stream_connect, sizeof(api.pw_stream_connect)) &&
        load_pw_sym(h, "pw_stream_disconnect", &api.pw_stream_disconnect, sizeof(api.pw_stream_disconnect)) &&
        load_pw_sym(h, "pw_stream_set_active", &api.pw_stream_set_active, sizeof(api.pw_stream_set_active)) &&
        load_pw_sym(h, "pw_stream_dequeue_buffer", &api.pw_stream_dequeue_buffer, sizeof(api.pw_stream_dequeue_buffer)) &&
        load_pw_sym(h, "pw_stream_queue_buffer", &api.pw_stream_queue_buffer, sizeof(api.pw_stream_queue_buffer));

    if (!ok) {
        dlclose(h);
        pthread_mutex_unlock(&g_pw_load_lock);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    /* Optional symbols (PipeWire >= 0.3.49 / 0.3.50). */
    (void)load_pw_sym(h, "pw_get_library_version", &api.pw_get_library_version,
                      sizeof(api.pw_get_library_version));
    (void)load_pw_sym(h, "pw_stream_get_time_n", &api.pw_stream_get_time_n,
                      sizeof(api.pw_stream_get_time_n));

    api.pw_init(NULL, NULL);
    if (api.pw_get_library_version != NULL) {
        api.has_buf_requested = pw_version_at_least(api.pw_get_library_version(), 0, 3, 49);
    }
    api.loaded = true;
    g_pw_api = api;
    pthread_mutex_unlock(&g_pw_load_lock);
    return LUME_AUDIO_OK;
}

static struct lume_spa_pod_prop_u32 make_spa_prop(uint32_t key, uint32_t type, uint32_t value) {
    struct lume_spa_pod_prop_u32 p;
    p.key = key;
    p.flags = 0u;
    p.value.size = 4u;
    p.value.type = type;
    p.payload = value;
    p.pad = 0u;
    return p;
}

static void init_audio_format_pod(struct lume_spa_audio_format_pod *pod) {
    memset(pod, 0, sizeof(*pod));
    pod->pod.size = (uint32_t)(sizeof(*pod) - sizeof(struct lume_spa_pod));
    pod->pod.type = LUME_SPA_TYPE_Object;
    pod->body.type = LUME_SPA_TYPE_OBJECT_Format;
    pod->body.id = LUME_SPA_PARAM_EnumFormat;
    pod->media_type = make_spa_prop(LUME_SPA_FORMAT_mediaType,
                                    LUME_SPA_TYPE_Id, LUME_SPA_MEDIA_TYPE_audio);
    pod->media_subtype = make_spa_prop(LUME_SPA_FORMAT_mediaSubtype,
                                       LUME_SPA_TYPE_Id, LUME_SPA_MEDIA_SUBTYPE_raw);
    pod->audio_format = make_spa_prop(LUME_SPA_FORMAT_AUDIO_format,
                                      LUME_SPA_TYPE_Id, LUME_SPA_AUDIO_FORMAT_F32_LE);
    pod->audio_rate = make_spa_prop(LUME_SPA_FORMAT_AUDIO_rate,
                                    LUME_SPA_TYPE_Int, LUME_AUDIO_SAMPLE_RATE);
    pod->audio_channels = make_spa_prop(LUME_SPA_FORMAT_AUDIO_channels,
                                        LUME_SPA_TYPE_Int, LUME_AUDIO_CHANNELS);
    pod->audio_position.key = LUME_SPA_FORMAT_AUDIO_position;
    pod->audio_position.flags = 0u;
    pod->audio_position.value.size = (uint32_t)(sizeof(struct lume_spa_pod) + 2u * sizeof(uint32_t));
    pod->audio_position.value.type = LUME_SPA_TYPE_Array;
    pod->audio_position.child.size = (uint32_t)sizeof(uint32_t);
    pod->audio_position.child.type = LUME_SPA_TYPE_Id;
    pod->audio_position.elems[0] = LUME_SPA_AUDIO_CHANNEL_FL;
    pod->audio_position.elems[1] = LUME_SPA_AUDIO_CHANNEL_FR;
}

typedef struct PipeWireBackendImpl {
    LumeAudioBus *bus;
    pthread_mutex_t lifecycle_lock;
    char *stream_name;
    char *target_node;
    uint32_t period_frames;
    uint32_t buffer_frames;
    lume_audio_disconnect_cb on_disconnect;
    void *on_disconnect_user_data;

    struct pw_thread_loop *loop;
    struct pw_stream *stream;
    struct lume_pw_stream_events events;

    LumeAudioBackendInfo info;

    atomic_int state;
    atomic_bool active;
    atomic_bool needs_restart;
    atomic_int last_error;
    atomic_uint_fast64_t callbacks_total;
    atomic_uint_fast64_t frames_rendered;
    atomic_uint_fast64_t disconnect_count;
} PipeWireBackendImpl;

static void pw_on_state_changed(void *userdata, int old_state, int state, const char *error) {
    (void)old_state;
    (void)error;
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)userdata;
    if (impl == NULL) {
        return;
    }

    if (state == LUME_PW_STREAM_STATE_STREAMING) {
        atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_RUNNING, memory_order_release);
    } else if (state == LUME_PW_STREAM_STATE_PAUSED) {
        int cur = atomic_load_explicit(&impl->state, memory_order_acquire);
        if (cur != (int)LUME_AUDIO_BACKEND_DISCONNECTED &&
            cur != (int)LUME_AUDIO_BACKEND_ERROR) {
            atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED,
                                  memory_order_release);
        }
    } else if (state == LUME_PW_STREAM_STATE_ERROR) {
        atomic_store_explicit(&impl->last_error, LUME_AUDIO_ERR_DISCONNECTED, memory_order_relaxed);
        atomic_store_explicit(&impl->needs_restart, true, memory_order_release);
        atomic_fetch_add_explicit(&impl->disconnect_count, 1u, memory_order_relaxed);
        atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_DISCONNECTED,
                              memory_order_release);
        if (impl->on_disconnect != NULL) {
            impl->on_disconnect(impl->on_disconnect_user_data, LUME_AUDIO_ERR_DISCONNECTED);
        }
    }
}

static uint64_t pw_compute_present_ts_us(PipeWireBackendImpl *impl, uint32_t frames) {
    if (g_pw_api.pw_stream_get_time_n != NULL && impl->stream != NULL) {
        struct lume_pw_time t;
        memset(&t, 0, sizeof(t));
        if (g_pw_api.pw_stream_get_time_n(impl->stream, &t, sizeof(t)) == 0 && t.now > 0) {
            uint64_t present_us = (uint64_t)(t.now / 1000LL);
            if (t.delay > 0 && t.rate.num > 0u && t.rate.den > 0u) {
                double delay_us = ((double)t.delay * (double)t.rate.num * 1000000.0) /
                                  (double)t.rate.den;
                if (isfinite(delay_us) && delay_us >= 0.0 && delay_us < 1e12) {
                    present_us += (uint64_t)delay_us;
                }
            }
            if (t.buffered > 0u) {
                uint64_t clamped_buf = (t.buffered > 480000u) ? 480000u : t.buffered;
                present_us += (clamped_buf * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE;
            }
            return present_us;
        }
    }

    uint64_t now_us = monotonic_now_us();
    if (now_us == 0u) {
        return 0u;
    }
    return now_us + (((uint64_t)frames * 1000000ULL) / (uint64_t)LUME_AUDIO_SAMPLE_RATE);
}

static void pw_on_process(void *userdata) {
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)userdata;
    if (impl == NULL || impl->stream == NULL) {
        return;
    }

    struct lume_pw_buffer *b = g_pw_api.pw_stream_dequeue_buffer(impl->stream);
    if (b == NULL) {
        return;
    }

    if (b->buffer != NULL && b->buffer->n_datas > 0u &&
        b->buffer->datas != NULL && b->buffer->datas[0].data != NULL &&
        b->buffer->datas[0].chunk != NULL) {
        struct lume_spa_data *d = &b->buffer->datas[0];
        const uint32_t stride = LUME_AUDIO_CHANNELS * (uint32_t)sizeof(float);
        uint32_t max_frames = d->maxsize / stride;
        uint32_t frames = max_frames;

        if (g_pw_api.has_buf_requested && b->requested > 0u) {
            if (b->requested < (uint64_t)max_frames) {
                frames = (uint32_t)b->requested;
            }
        } else if (impl->period_frames > 0u && frames > impl->period_frames) {
            frames = impl->period_frames;
        }

        if (frames > 0u) {
            if (atomic_load_explicit(&impl->active, memory_order_acquire)) {
                uint64_t present_ts_us = pw_compute_present_ts_us(impl, frames);
                size_t got = lume_audio_bus_render_at_f32(impl->bus, (float *)d->data,
                                                          frames, present_ts_us);
                atomic_fetch_add_explicit(&impl->callbacks_total, 1u, memory_order_relaxed);
                atomic_fetch_add_explicit(&impl->frames_rendered, (uint64_t)got,
                                          memory_order_relaxed);
            } else {
                memset(d->data, 0, (size_t)frames * stride);
            }
            d->chunk->offset = 0u;
            d->chunk->stride = (int32_t)stride;
            d->chunk->size = frames * stride;
        } else {
            d->chunk->offset = 0u;
            d->chunk->stride = (int32_t)stride;
            d->chunk->size = 0u;
        }
    }

    (void)g_pw_api.pw_stream_queue_buffer(impl->stream, b);
}

static int pw_open_stream_locked(PipeWireBackendImpl *impl) {
    struct pw_thread_loop *loop = g_pw_api.pw_thread_loop_new("lume-audio-pw", NULL);
    if (loop == NULL) {
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    /* Probe daemon reachability synchronously so headless/ALSA-only boxes fall back cleanly. */
    struct pw_context *probe_ctx = g_pw_api.pw_context_new(
        g_pw_api.pw_thread_loop_get_loop(loop), NULL, 0u);
    if (probe_ctx == NULL) {
        g_pw_api.pw_thread_loop_destroy(loop);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }
    struct pw_core *probe_core = g_pw_api.pw_context_connect(probe_ctx, NULL, 0u);
    if (probe_core == NULL) {
        g_pw_api.pw_context_destroy(probe_ctx);
        g_pw_api.pw_thread_loop_destroy(loop);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }
    (void)g_pw_api.pw_core_disconnect(probe_core);
    g_pw_api.pw_context_destroy(probe_ctx);

    char latency_buf[32];
    (void)snprintf(latency_buf, sizeof(latency_buf), "%u/%u",
                   (unsigned int)impl->period_frames, (unsigned int)LUME_AUDIO_SAMPLE_RATE);

    struct pw_properties *props = NULL;
    if (impl->target_node != NULL && impl->target_node[0] != '\0') {
        props = g_pw_api.pw_properties_new(
            "media.type", "Audio",
            "media.category", "Playback",
            "media.role", "Movie",
            "node.latency", latency_buf,
            "target.object", impl->target_node,
            (const char *)NULL);
    } else {
        props = g_pw_api.pw_properties_new(
            "media.type", "Audio",
            "media.category", "Playback",
            "media.role", "Movie",
            "node.latency", latency_buf,
            (const char *)NULL);
    }
    if (props == NULL) {
        g_pw_api.pw_thread_loop_destroy(loop);
        return LUME_AUDIO_ERR_NOMEM;
    }

    memset(&impl->events, 0, sizeof(impl->events));
    impl->events.version = 0u;
    impl->events.state_changed = pw_on_state_changed;
    impl->events.process = pw_on_process;

    struct pw_stream *stream = g_pw_api.pw_stream_new_simple(
        g_pw_api.pw_thread_loop_get_loop(loop),
        impl->stream_name,
        props,
        &impl->events,
        impl);
    if (stream == NULL) {
        g_pw_api.pw_thread_loop_destroy(loop);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    struct lume_spa_audio_format_pod fmt_pod;
    init_audio_format_pod(&fmt_pod);
    const struct lume_spa_pod *params[1];
    params[0] = &fmt_pod.pod;

    uint32_t flags = LUME_PW_STREAM_FLAG_AUTOCONNECT |
                     LUME_PW_STREAM_FLAG_INACTIVE |
                     LUME_PW_STREAM_FLAG_MAP_BUFFERS |
                     LUME_PW_STREAM_FLAG_RT_PROCESS;

    /*
     * Publish impl->loop / impl->stream and initial atomics BEFORE starting the
     * PipeWire loop thread so callbacks firing immediately on start never race
     * against initialization.
     */
    impl->loop = loop;
    impl->stream = stream;
    atomic_store_explicit(&impl->active, false, memory_order_release);
    atomic_store_explicit(&impl->needs_restart, false, memory_order_release);
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);

    int rc = g_pw_api.pw_stream_connect(stream, LUME_SPA_DIRECTION_OUTPUT, LUME_PW_ID_ANY,
                                        flags, params, 1u);
    if (rc < 0) {
        impl->stream = NULL;
        impl->loop = NULL;
        g_pw_api.pw_stream_destroy(stream);
        g_pw_api.pw_thread_loop_destroy(loop);
        return LUME_AUDIO_ERR_UNAVAILABLE;
    }

    if (g_pw_api.pw_thread_loop_start(loop) < 0) {
        impl->stream = NULL;
        impl->loop = NULL;
        (void)g_pw_api.pw_stream_disconnect(stream);
        g_pw_api.pw_stream_destroy(stream);
        g_pw_api.pw_thread_loop_destroy(loop);
        return LUME_AUDIO_ERR_IO;
    }

    return LUME_AUDIO_OK;
}

static void pw_close_stream_locked(PipeWireBackendImpl *impl) {
    if (impl->loop != NULL) {
        g_pw_api.pw_thread_loop_stop(impl->loop);
    }
    if (impl->stream != NULL) {
        (void)g_pw_api.pw_stream_disconnect(impl->stream);
        g_pw_api.pw_stream_destroy(impl->stream);
        impl->stream = NULL;
    }
    if (impl->loop != NULL) {
        g_pw_api.pw_thread_loop_destroy(impl->loop);
        impl->loop = NULL;
    }
    atomic_store_explicit(&impl->active, false, memory_order_release);
    atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
}

static int pw_start_locked(PipeWireBackendImpl *impl) {
    if (impl->loop == NULL || impl->stream == NULL) {
        return LUME_AUDIO_ERR_STATE;
    }

    g_pw_api.pw_thread_loop_lock(impl->loop);
    int cur_state = atomic_load_explicit(&impl->state, memory_order_acquire);
    if (cur_state == (int)LUME_AUDIO_BACKEND_DISCONNECTED ||
        cur_state == (int)LUME_AUDIO_BACKEND_ERROR) {
        g_pw_api.pw_thread_loop_unlock(impl->loop);
        return LUME_AUDIO_ERR_DISCONNECTED;
    }
    if (cur_state == (int)LUME_AUDIO_BACKEND_RUNNING &&
        atomic_load_explicit(&impl->active, memory_order_acquire)) {
        g_pw_api.pw_thread_loop_unlock(impl->loop);
        return LUME_AUDIO_OK;
    }

    atomic_store_explicit(&impl->active, true, memory_order_release);
    int rc = g_pw_api.pw_stream_set_active(impl->stream, true);
    if (rc < 0) {
        atomic_store_explicit(&impl->active, false, memory_order_release);
        g_pw_api.pw_thread_loop_unlock(impl->loop);
        return LUME_AUDIO_ERR_IO;
    }

    int after_state = atomic_load_explicit(&impl->state, memory_order_acquire);
    if (after_state == (int)LUME_AUDIO_BACKEND_STOPPED) {
        atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_RUNNING, memory_order_release);
    }
    g_pw_api.pw_thread_loop_unlock(impl->loop);
    return LUME_AUDIO_OK;
}

static int pw_stop_locked(PipeWireBackendImpl *impl) {
    if (impl->loop == NULL || impl->stream == NULL) {
        return LUME_AUDIO_OK;
    }
    g_pw_api.pw_thread_loop_lock(impl->loop);
    atomic_store_explicit(&impl->active, false, memory_order_release);
    (void)g_pw_api.pw_stream_set_active(impl->stream, false);
    int cur_state = atomic_load_explicit(&impl->state, memory_order_acquire);
    if (cur_state != (int)LUME_AUDIO_BACKEND_DISCONNECTED &&
        cur_state != (int)LUME_AUDIO_BACKEND_ERROR) {
        atomic_store_explicit(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED, memory_order_release);
    }
    g_pw_api.pw_thread_loop_unlock(impl->loop);
    return LUME_AUDIO_OK;
}

static int pw_start(LumeAudioBackend *backend) {
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    int rc = pw_start_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    return rc;
}

static int pw_stop(LumeAudioBackend *backend) {
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    int rc = pw_stop_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    return rc;
}

static int pw_restart(LumeAudioBackend *backend) {
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);

    LumeAudioBackendState prev =
        (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);
    bool should_start = (prev == LUME_AUDIO_BACKEND_RUNNING ||
                         prev == LUME_AUDIO_BACKEND_DISCONNECTED ||
                         prev == LUME_AUDIO_BACKEND_ERROR);

    pw_close_stream_locked(impl);
    int rc = pw_open_stream_locked(impl);
    if (rc == LUME_AUDIO_OK && should_start) {
        rc = pw_start_locked(impl);
    }

    pthread_mutex_unlock(&impl->lifecycle_lock);
    return rc;
}

static void pw_destroy(LumeAudioBackend *backend) {
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    pw_close_stream_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    pthread_mutex_destroy(&impl->lifecycle_lock);
    free(impl->stream_name);
    free(impl->target_node);
    free(impl);
    free(backend);
}

static void pw_get_info(const LumeAudioBackend *backend, LumeAudioBackendInfo *out) {
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)backend->impl;
    pthread_mutex_lock(&impl->lifecycle_lock);
    *out = impl->info;
    pthread_mutex_unlock(&impl->lifecycle_lock);
}

static void pw_get_stats(const LumeAudioBackend *backend, LumeAudioBackendStats *out) {
    const PipeWireBackendImpl *impl = (const PipeWireBackendImpl *)backend->impl;
    memset(out, 0, sizeof(*out));
    out->callbacks_total = atomic_load_explicit(&impl->callbacks_total, memory_order_relaxed);
    out->frames_rendered = atomic_load_explicit(&impl->frames_rendered, memory_order_relaxed);
    out->disconnect_count = atomic_load_explicit(&impl->disconnect_count, memory_order_relaxed);
    out->last_error = atomic_load_explicit(&impl->last_error, memory_order_relaxed);
    out->state = (LumeAudioBackendState)atomic_load_explicit(&impl->state, memory_order_acquire);
}

static bool pw_needs_restart(const LumeAudioBackend *backend) {
    const PipeWireBackendImpl *impl = (const PipeWireBackendImpl *)backend->impl;
    return atomic_load_explicit(&impl->needs_restart, memory_order_acquire);
}

static const LumeAudioBackendVtable g_pw_vtable = {
    .start = pw_start,
    .stop = pw_stop,
    .restart = pw_restart,
    .destroy = pw_destroy,
    .get_info = pw_get_info,
    .get_stats = pw_get_stats,
    .needs_restart = pw_needs_restart,
    .null_render_f32 = NULL,
    .null_render_s16 = NULL
};

int lume_audio_backend_create_pipewire(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                       LumeAudioBackend **out) {
    if (bus == NULL || out == NULL) {
        return LUME_AUDIO_ERR_INVALID;
    }
    *out = NULL;

    int rc = ensure_pipewire_loaded();
    if (rc != LUME_AUDIO_OK) {
        return rc;
    }

    LumeAudioBackend *backend = (LumeAudioBackend *)calloc(1u, sizeof(LumeAudioBackend));
    PipeWireBackendImpl *impl = (PipeWireBackendImpl *)calloc(1u, sizeof(PipeWireBackendImpl));
    if (backend == NULL || impl == NULL) {
        free(impl);
        free(backend);
        return LUME_AUDIO_ERR_NOMEM;
    }

    if (pthread_mutex_init(&impl->lifecycle_lock, NULL) != 0) {
        free(impl);
        free(backend);
        return LUME_AUDIO_ERR_NOMEM;
    }

    impl->bus = bus;
    impl->stream_name = lume_audio_strdup(
        (cfg != NULL && cfg->stream_name != NULL && cfg->stream_name[0] != '\0')
            ? cfg->stream_name
            : "LumeWorkspace Audio");
    if (impl->stream_name == NULL) {
        pthread_mutex_destroy(&impl->lifecycle_lock);
        free(impl);
        free(backend);
        return LUME_AUDIO_ERR_NOMEM;
    }

    if (cfg != NULL && cfg->device_name != NULL && cfg->device_name[0] != '\0') {
        impl->target_node = lume_audio_strdup(cfg->device_name);
        if (impl->target_node == NULL) {
            free(impl->stream_name);
            pthread_mutex_destroy(&impl->lifecycle_lock);
            free(impl);
            free(backend);
            return LUME_AUDIO_ERR_NOMEM;
        }
    }

    impl->period_frames = (cfg != NULL && cfg->period_frames > 0u)
                              ? cfg->period_frames
                              : LUME_AUDIO_DEFAULT_PERIOD_FRAMES;
    impl->buffer_frames = (cfg != NULL && cfg->buffer_frames > 0u)
                              ? cfg->buffer_frames
                              : (impl->period_frames * 4u);
    if (cfg != NULL) {
        impl->on_disconnect = cfg->on_disconnect;
        impl->on_disconnect_user_data = cfg->on_disconnect_user_data;
    }

    impl->info.kind = LUME_AUDIO_BACKEND_PIPEWIRE;
    impl->info.name = "pipewire";
    impl->info.sample_rate = LUME_AUDIO_SAMPLE_RATE;
    impl->info.channels = LUME_AUDIO_CHANNELS;
    impl->info.period_frames = impl->period_frames;
    impl->info.buffer_frames = impl->buffer_frames;
    impl->info.using_float_output = true;
    impl->info.low_latency_active = true;

    atomic_init(&impl->state, (int)LUME_AUDIO_BACKEND_STOPPED);
    atomic_init(&impl->active, false);
    atomic_init(&impl->needs_restart, false);
    atomic_init(&impl->last_error, LUME_AUDIO_OK);
    atomic_init(&impl->callbacks_total, 0u);
    atomic_init(&impl->frames_rendered, 0u);
    atomic_init(&impl->disconnect_count, 0u);

    pthread_mutex_lock(&impl->lifecycle_lock);
    rc = pw_open_stream_locked(impl);
    pthread_mutex_unlock(&impl->lifecycle_lock);
    if (rc != LUME_AUDIO_OK) {
        pthread_mutex_destroy(&impl->lifecycle_lock);
        free(impl->stream_name);
        free(impl->target_node);
        free(impl);
        free(backend);
        return rc;
    }

    backend->kind = LUME_AUDIO_BACKEND_PIPEWIRE;
    backend->vtable = &g_pw_vtable;
    backend->bus = bus;
    backend->impl = impl;

    *out = backend;
    return LUME_AUDIO_OK;
}

#else /* !__linux__ || __ANDROID__ */

int lume_audio_backend_create_pipewire(LumeAudioBus *bus, const LumeAudioBackendConfig *cfg,
                                       LumeAudioBackend **out) {
    (void)bus;
    (void)cfg;
    if (out != NULL) {
        *out = NULL;
    }
    return LUME_AUDIO_ERR_UNAVAILABLE;
}

#endif
