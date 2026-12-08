/* SPDX-License-Identifier: GPL-3.0-only */
#include "session.h"

#include <errno.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <time.h>

#include "lume_annexb.h"
#include "lume_decode_ingress.h"

struct LinuxMedia {
    LumeAuReceiver *receiver;
    LumeFramePool *pool;
    LumeDecodeIngress *headless;
    uint32_t tile, codec;
#ifdef LUME_LINUX_KMS
    LinuxDecoder *decoder;
    pthread_mutex_t mutex;
    LumeTileQos qos;
#endif
};

uint64_t linux_box_clock_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static volatile sig_atomic_t stopped;

static void stop_handler(int signal) {
    (void)signal;
    stopped = 1;
}

int linux_box_setup_signals(void) {
    struct sigaction action = { .sa_handler = stop_handler };
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) || sigaction(SIGTERM, &action, NULL))
        return -errno;
    return 0;
}

int linux_box_stopped(void) { return stopped; }

EVP_PKEY *linux_box_scene_key(const uint8_t seed[32]) {
    return EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, seed, 32);
}

int linux_box_sign(EVP_PKEY *key, const uint8_t *msg, size_t len, uint8_t sig[64]) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    size_t written = 64;
    int ok = ctx && EVP_DigestSignInit(ctx, NULL, NULL, NULL, key) == 1
                 && EVP_DigestSign(ctx, sig, &written, msg, len) == 1 && written == 64;
    EVP_MD_CTX_free(ctx);
    return ok;
}

static int drain_decoded(LinuxDecoder *decoder, LinuxDecoderNextFn next, uint32_t tile,
                         LumeFramePool *pool, LumeTileQos *qos, uint64_t now_us) {
    LumeFrameDescriptor desc;
    int rc;
    while ((rc = next(decoder, &desc)) > 0) {
        desc.tile_id = tile;
        bool shown = lume_frame_pool_submit_direct(pool, &desc) == LUME_POOL_OK;
        if (!shown && desc.release_cb)
            desc.release_cb(desc.release_ctx, desc.frame_seq);
        if (qos)
            lume_tile_qos_frame_done(qos, shown, now_us);
    }
    return rc;
}

int linux_decoder_feed(LinuxDecoder *decoder, LinuxDecoderPushFn push, LinuxDecoderNextFn next,
                       uint32_t tile, LumeFramePool *pool, LumeTileQos *qos,
                       const uint8_t *au, size_t len, uint64_t capture_us, uint64_t now_us) {
    int rc = push(decoder, au, len, capture_us);
    if (rc == -EAGAIN) {
        rc = drain_decoded(decoder, next, tile, pool, qos, now_us);
        if (rc < 0)
            return rc;
        rc = push(decoder, au, len, capture_us);
    }
    if (rc < 0)
        return rc;
    return drain_decoded(decoder, next, tile, pool, qos, now_us);
}

#ifdef LUME_LINUX_KMS
static void key_request(LinuxMedia *m, LumeQosActions actions) {
    if (actions.idr_reason)
        lume_au_receiver_request_idr(m->receiver, m->tile, actions.idr_reason, actions.idr_attempt);
}

static int decode(LinuxMedia *m, uint64_t seq, uint64_t capture, const uint8_t *au, size_t len) {
    uint64_t now = linux_box_clock_ns() / 1000;
    LumeQosActions actions;
    bool reset = m->qos.gate || (m->qos.have_expect && seq > m->qos.expect_seq);
    int verdict = lume_tile_qos_on_au(&m->qos, seq, lume_annexb_is_key(au, len, m->codec),
                                      now, &actions);
    key_request(m, actions);
    if (verdict != LUME_QOS_AU_DECODE)
        return verdict;
    if (reset)
        linux_decoder_reset(m->decoder);
    int rc = linux_decoder_feed(m->decoder, linux_decoder_push, linux_decoder_next,
                                m->tile, m->pool, &m->qos, au, len, capture, now);
    if (rc < 0) {
        lume_frame_pool_drain(m->pool, NULL);
        key_request(m, lume_tile_qos_on_decode_error(&m->qos, now));
    }
    return rc;
}
#endif

static int on_au(void *ctx, uint64_t seq, uint64_t capture, const uint8_t *au, size_t len) {
    LinuxMedia *m = ctx;
    if (m->headless)
        return lume_decode_ingress_push_au(m->headless, seq, capture, au, len);
#ifdef LUME_LINUX_KMS
    pthread_mutex_lock(&m->mutex);
    int rc = decode(m, seq, capture, au, len);
    pthread_mutex_unlock(&m->mutex);
    return rc;
#else
    return -ENOTSUP;
#endif
}

void linux_media_close(LinuxMedia *m) {
    if (!m)
        return;
    lume_au_receiver_stop(m->receiver);
    if (m->headless)
        lume_decode_ingress_stop(m->headless);
    lume_frame_pool_destroy(m->pool);
    if (m->headless)
        lume_decode_ingress_destroy(m->headless);
    lume_au_receiver_destroy(m->receiver);
#ifdef LUME_LINUX_KMS
    linux_decoder_close(m->decoder);
    pthread_mutex_destroy(&m->mutex);
#endif
    free(m);
}

int linux_media_open(uint32_t tile, uint32_t codec, uint16_t port, int target, const char *node,
                     LinuxMedia **out) {
    LinuxMedia *m = calloc(1, sizeof(*m));
    if (!m)
        return -ENOMEM;
    m->tile = tile;
    m->codec = codec;
#ifdef LUME_LINUX_KMS
    int mutex_error = pthread_mutex_init(&m->mutex, NULL);
    if (mutex_error) {
        free(m);
        return -mutex_error;
    }
#else
    (void)node;
#endif
    LumeAuReceiverConfig receiver = {
        .transport = LUME_AU_TRANSPORT_UDP, .port = port, .tile_id = tile, .codec = codec,
    };
    int rc = lume_au_receiver_create(&receiver, &m->receiver);
    if (rc)
        goto fail;
    lume_au_receiver_set_visibility(m->receiver, LUME_TILE_HIDDEN);
    if (lume_frame_pool_create(tile, LUME_FRAME_POOL_MAX_IN_FLIGHT, &m->pool) != LUME_POOL_OK) {
        rc = -ENOMEM;
        goto fail;
    }
    if (!target) {
        LumeDecodeIngressConfig ingress = {
            .backend = "cpu_shm", .width = 64, .height = 64, .tile_id = tile, .codec = codec,
            .initial = LUME_TILE_HIDDEN, .request_idr = lume_au_receiver_request_idr, .ctx = m->receiver,
        };
        rc = lume_decode_ingress_create(&ingress, m->pool, &m->headless);
        if (rc)
            goto fail;
    } else {
#ifdef LUME_LINUX_KMS
        m->decoder = linux_decoder_open(target, node, codec);
        if (!m->decoder) {
            rc = -ENODEV;
            goto fail;
        }
        lume_tile_qos_init(&m->qos, LUME_TILE_HIDDEN, linux_box_clock_ns() / 1000);
        lume_frame_pool_pause(m->pool, NULL);
#else
        rc = -ENOTSUP;
        goto fail;
#endif
    }
    rc = lume_au_receiver_start(m->receiver, on_au, m);
    if (rc)
        goto fail;
    *out = m;
    return 0;
fail:
    linux_media_close(m);
    return rc;
}

LumeFramePool *linux_media_pool(LinuxMedia *m) { return m->pool; }
uint16_t linux_media_port(LinuxMedia *m) { return lume_au_receiver_port(m->receiver); }

void linux_media_visible(LinuxMedia *m, LumeTileVisibility vis) {
    if (!vis)
        lume_au_receiver_set_visibility(m->receiver, vis);
    if (m->headless) {
        if (vis)
            lume_au_receiver_set_visibility(m->receiver, vis);
        lume_decode_ingress_set_visibility(m->headless, vis);
        return;
    }
#ifdef LUME_LINUX_KMS
    else {
        pthread_mutex_lock(&m->mutex);
        LumeQosActions actions = lume_tile_qos_set_visibility(&m->qos, vis, linux_box_clock_ns() / 1000);
        if (actions.pause_pool) {
            lume_frame_pool_pause(m->pool, NULL);
            linux_decoder_reset(m->decoder);
        }
        if (actions.resume_pool)
            lume_frame_pool_resume(m->pool);
        if (vis)
            lume_au_receiver_set_visibility(m->receiver, vis);
        key_request(m, actions);
        pthread_mutex_unlock(&m->mutex);
    }
#endif
}

void linux_media_tick(LinuxMedia *m) {
#ifdef LUME_LINUX_KMS
    if (m->decoder && !pthread_mutex_trylock(&m->mutex)) {
        key_request(m, lume_tile_qos_poll(&m->qos, linux_box_clock_ns() / 1000));
        pthread_mutex_unlock(&m->mutex);
    }
#else
    (void)m;
#endif
}

uint32_t linux_media_holds(LinuxMedia *m) {
    LumeFramePoolStats stats = {0};
    lume_frame_pool_get_stats(m->pool, &stats);
    return stats.in_flight;
}
