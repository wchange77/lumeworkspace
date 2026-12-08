/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "serve.h"
#include "lume_miracast_egress.h"
#include "lume_miracast_lifecycle.h"
#include "lume_miracast_mice.h"
#include "lume_miracast_rtsp.h"
#include "mice_dtls.h"
#include "miracast_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/rand.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CONTROL_MAX_LINE 2048u
#define MICE_DEADLINE_MS 5000u
#define DTLS_REPLY_MS 1000u
#define PIN_DEADLINE_MS 120000u
#define PIN_BACKOFF_IP_THRESHOLD 2u
#define PIN_BACKOFF_ABANDON_IP_THRESHOLD 2u
#define PIN_BACKOFF_GLOBAL_THRESHOLD 3u
#define PIN_BACKOFF_BASE_MS 2000u
#define PIN_BACKOFF_MAX_MS 3600000u
#define PIN_BACKOFF_IP_SLOTS 16u
#define DTLS_RECORD_OVERHEAD_MAX 256u
#define CONSENT_DEADLINE_MS 10000u
#define RTSP_DEADLINE_MS 10000u
#define RTP_STARTUP_MS 50u
#define NETWORK_WRITE_MS 200

typedef enum {
    WAIT_MICE,
    WAIT_DTLS,
    WAIT_PIN,
    WAIT_SECURE_READY,
    WAIT_CONSENT,
    CONNECT_RTSP,
    NEGOTIATE_RTSP,
    PLAYING
} ReceiverPhase;

typedef struct {
    int mice_fd;
    int rtsp_fd;
    int rtp_fd;
    struct sockaddr_in peer;
    struct sockaddr_in local;
    SSL *dtls;
    char pin[9];
    bool pin_displayed;
    bool pin_mismatch;
    uint64_t security_limit_ms;
    ReceiverPhase phase;
    uint64_t deadline_ms;
    uint64_t media_start_ms;
    uint8_t mice_rx[LUME_MICE_MAX_MSG_SIZE];
    size_t mice_len;
    char rtsp_rx[LUME_WFD_RTSP_MAX_MESSAGE];
    size_t rtsp_len;
    LumeMiceSessionResult source;
    LumeMiracastConsentGate consent;
    LumeWfdRtspSession rtsp;
    LumeMiracastEgress *egress;
    LumeWfdMpegTsDemux *demux;
    int egress_error;
} ReceiverSession;

typedef struct {
    uint32_t addr;
    uint32_t failures;
    uint32_t timeouts;
    uint32_t abandons;
    uint64_t blocked_until_ms;
    uint64_t last_seen_ms;
} PinIpBackoff;

typedef struct {
    const LumeMiracastServeConfig *cfg;
    struct sockaddr_in local;
    ReceiverSession session;
    LumeMiracastLifecycle lifecycle;
    SSL_CTX *dtls_ctx;
    int pin_fd;
    bool fixture_pin_used;
    uint32_t pin_failures_global;
    uint64_t pin_blocked_until_ms;
    PinIpBackoff pin_ip_backoff[PIN_BACKOFF_IP_SLOTS];
    uint64_t req_seq;
    char control[CONTROL_MAX_LINE];
    size_t control_len;
} Receiver;

static volatile sig_atomic_t stop_requested;

static void stop_on_signal(int sig) {
    (void)sig;
    stop_requested = 1;
}

static int configure_signals(void) {
    struct sigaction action = {.sa_handler = stop_on_signal};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0) {
        return -errno;
    }
    action.sa_handler = SIG_IGN;
    return sigaction(SIGPIPE, &action, NULL) == 0 ? 0 : -errno;
}

static void init_session(ReceiverSession *s) {
    *s = (ReceiverSession){.mice_fd = -1, .rtsp_fd = -1, .rtp_fd = -1};
    lume_miracast_consent_init(&s->consent);
}

static int set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 ? 0 : -errno;
}

static int prepare_socket(int fd) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || set_nonblocking(fd) < 0) {
        int error = -errno;
        close(fd);
        return error;
    }
    return fd;
}

static int open_socket(int type) {
    int fd = socket(AF_INET, type, 0);
    return fd < 0 ? -errno : prepare_socket(fd);
}

static int bind_socket(const struct sockaddr_in *local, int type) {
    int fd = open_socket(type);
    if (fd < 0) return fd;
    if (type == SOCK_STREAM) {
        int one = 1;
        (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    }
    if (bind(fd, (const struct sockaddr *)local, sizeof(*local)) != 0 ||
        (type == SOCK_STREAM && listen(fd, 8) != 0)) {
        int error = -errno;
        close(fd);
        return error;
    }
    return fd;
}

static int publish_line(char *line, size_t len, size_t cap) {
    if (len >= cap) return -ENOBUFS;
    line[len++] = '\n';
    ssize_t n = write(STDOUT_FILENO, line, len);
    return n == (ssize_t)len ? 0 : (n < 0 ? -errno : -EIO);
}

static int publish_heartbeat(Receiver *r, uint64_t now) {
    char line[512];
    size_t len;
    uint32_t rss_mb = 0u, open_fds = 0u;
    lume_miracast_query_proc_metrics(&rss_mb, &open_fds);
    int rc = lume_miracast_build_heartbeat(&r->lifecycle, now, rss_mb, open_fds,
                                             line, sizeof(line), &len);
    return rc == 0 ? publish_line(line, len, sizeof(line)) : rc;
}

static int publish_tile(Receiver *r, bool online) {
    ReceiverSession *s = &r->session;
    char line[1024];
    size_t len;
    int rc = lume_miracast_build_tile_upsert(r->cfg->tile_id, s->consent.label,
        s->rtsp.negotiated_video.width, s->rtsp.negotiated_video.height, online,
        online && s->rtsp.audio_lpcm_selected && r->cfg->audio_unix != NULL,
        line, sizeof(line), &len);
    return rc == 0 ? publish_line(line, len, sizeof(line)) : rc;
}

static int write_peer(int fd, const void *data, size_t len) {
    return len == 0u ? 0 : lume_mc_send_all(fd, data, len, NETWORK_WRITE_MS);
}

static uint64_t backoff_duration_ms(uint32_t failures, uint32_t threshold, uint64_t cap_ms) {
    if (failures < threshold) return 0u;
    uint32_t shift = failures - threshold;
    if (shift >= 12u) return cap_ms;
    uint64_t delay = (uint64_t)PIN_BACKOFF_BASE_MS << shift;
    return delay > cap_ms ? cap_ms : delay;
}

static bool pin_slot_occupied(const PinIpBackoff *e) {
    return e->failures > 0u || e->timeouts > 0u || e->abandons > 0u;
}

static bool pin_backoff_active(const Receiver *r, uint32_t peer_addr, uint64_t now) {
    if (now < r->pin_blocked_until_ms) return true;
    for (size_t i = 0u; i < PIN_BACKOFF_IP_SLOTS; ++i) {
        const PinIpBackoff *e = &r->pin_ip_backoff[i];
        if (pin_slot_occupied(e) && e->addr == peer_addr && now < e->blocked_until_ms) {
            return true;
        }
    }
    return false;
}

static PinIpBackoff *pin_backoff_slot(Receiver *r, uint32_t peer_addr, uint64_t now) {
    PinIpBackoff *free_slot = NULL;
    PinIpBackoff *evict_expired = NULL;
    PinIpBackoff *evict_oldest = &r->pin_ip_backoff[0];
    for (size_t i = 0u; i < PIN_BACKOFF_IP_SLOTS; ++i) {
        PinIpBackoff *e = &r->pin_ip_backoff[i];
        bool occupied = pin_slot_occupied(e);
        if (occupied && e->addr == peer_addr) return e;
        if (!occupied) {
            if (!free_slot) free_slot = e;
        } else {
            if (now >= e->blocked_until_ms &&
                (!evict_expired || e->last_seen_ms < evict_expired->last_seen_ms)) {
                evict_expired = e;
            }
            if (e->last_seen_ms < evict_oldest->last_seen_ms) {
                evict_oldest = e;
            }
        }
    }
    PinIpBackoff *slot = free_slot ? free_slot : (evict_expired ? evict_expired : evict_oldest);
    *slot = (PinIpBackoff){.addr = peer_addr};
    return slot;
}

/* Only verified PIN mismatches feed global exponential backoff so transient network drops
 * or user cancellations never lock out other legitimate devices. */
static void pin_backoff_record_mismatch(Receiver *r, uint32_t peer_addr, uint64_t now) {
    if (r->pin_failures_global < UINT32_MAX) r->pin_failures_global++;
    uint64_t global_delay = backoff_duration_ms(r->pin_failures_global,
                                                PIN_BACKOFF_GLOBAL_THRESHOLD,
                                                PIN_BACKOFF_MAX_MS);
    if (global_delay > 0u && now + global_delay > r->pin_blocked_until_ms) {
        r->pin_blocked_until_ms = now + global_delay;
    }

    PinIpBackoff *slot = pin_backoff_slot(r, peer_addr, now);
    if (slot->failures < UINT32_MAX) slot->failures++;
    slot->last_seen_ms = now;
    uint64_t ip_delay = backoff_duration_ms(slot->failures, PIN_BACKOFF_IP_THRESHOLD,
                                            PIN_BACKOFF_MAX_MS);
    if (ip_delay > 0u && now + ip_delay > slot->blocked_until_ms) {
        slot->blocked_until_ms = now + ip_delay;
    }
}

/* Pre-PIN timeouts incur per-source exponential backoff up to 1 hour (never global) so a
 * single host cannot monopolize the receiver slot by holding the 120 s PIN window repeatedly. */
static void pin_backoff_record_timeout(Receiver *r, uint32_t peer_addr, uint64_t now) {
    PinIpBackoff *slot = pin_backoff_slot(r, peer_addr, now);
    if (slot->timeouts < UINT32_MAX) slot->timeouts++;
    slot->last_seen_ms = now;
    uint64_t ip_delay = backoff_duration_ms(slot->timeouts, 1u, PIN_BACKOFF_MAX_MS);
    if (ip_delay > 0u && now + ip_delay > slot->blocked_until_ms) {
        slot->blocked_until_ms = now + ip_delay;
    }
}

/* Repeated disconnects after a PIN was displayed incur per-source exponential backoff from
 * the 2nd abandon up to 1 hour (never global), allowing a legitimate single cancellation
 * while blocking same-IP slot-hogging and PIN spam. */
static void pin_backoff_record_abandon(Receiver *r, uint32_t peer_addr, uint64_t now) {
    PinIpBackoff *slot = pin_backoff_slot(r, peer_addr, now);
    if (slot->abandons < UINT32_MAX) slot->abandons++;
    slot->last_seen_ms = now;
    uint64_t ip_delay = backoff_duration_ms(slot->abandons, PIN_BACKOFF_ABANDON_IP_THRESHOLD,
                                            PIN_BACKOFF_MAX_MS);
    if (ip_delay > 0u && now + ip_delay > slot->blocked_until_ms) {
        slot->blocked_until_ms = now + ip_delay;
    }
}

static void pin_backoff_clear(Receiver *r, uint32_t peer_addr) {
    r->pin_failures_global = 0u;
    r->pin_blocked_until_ms = 0u;
    for (size_t i = 0u; i < PIN_BACKOFF_IP_SLOTS; ++i) {
        PinIpBackoff *e = &r->pin_ip_backoff[i];
        if (pin_slot_occupied(e) && e->addr == peer_addr) {
            *e = (PinIpBackoff){0};
        }
    }
}

static void finish_session(Receiver *r, bool timed_out) {
    ReceiverSession *s = &r->session;
    if (s->mice_fd >= 0 && r->cfg->pin_required && !s->source.pin_verified) {
        uint64_t now = lume_mc_mono_ms();
        if (s->pin_mismatch) {
            pin_backoff_record_mismatch(r, s->peer.sin_addr.s_addr, now);
        } else if (timed_out) {
            pin_backoff_record_timeout(r, s->peer.sin_addr.s_addr, now);
        } else if (s->pin_displayed) {
            pin_backoff_record_abandon(r, s->peer.sin_addr.s_addr, now);
        }
    }
    lume_miracast_egress_set_consent(s->egress, false);
    lume_wfd_mpegts_destroy(s->demux);
    lume_miracast_egress_close(s->egress);
    if (s->rtp_fd >= 0) close(s->rtp_fd);

    if (s->phase == PLAYING) {
        (void)publish_tile(r, false);
        (void)lume_miracast_lifecycle_on_session_end(&r->lifecycle, lume_mc_mono_ms());
    }
    if (s->mice_fd >= 0 && s->source.has_source_id &&
        (!r->cfg->pin_required || s->source.pin_verified)) {
        LumeMiceMessage stop = {
            .version = LUME_MICE_VERSION_1,
            .command = LUME_MICE_CMD_STOP_PROJECTION,
            .has_source_id = true,
            .source_id_len = s->source.source_id_len
        };
        memcpy(stop.source_id, s->source.source_id, stop.source_id_len);
        (void)lume_mice_dtls_send(s->dtls, s->mice_fd, &stop);
    }
    if (s->rtsp_fd >= 0) {
        char wire[512];
        size_t len;
        if (s->rtsp.session_id[0] &&
            lume_wfd_rtsp_build_teardown(&s->rtsp, wire, sizeof(wire), &len) > 0) {
            (void)write_peer(s->rtsp_fd, wire, len);
        }
        close(s->rtsp_fd);
    }
    if (s->mice_fd >= 0) close(s->mice_fd);
    SSL_free(s->dtls);
    lume_mc_secure_zero(s->pin, sizeof(s->pin));
    init_session(s);
    lume_miracast_lifecycle_set_auth_strength(&r->lifecycle, LUME_MIRACAST_AUTH_NONE);
}

static int request_consent(Receiver *r) {
    ReceiverSession *s = &r->session;
    char request_id[64], line[1024];
    size_t len;
    uint64_t now = lume_mc_mono_ms();
    snprintf(request_id, sizeof(request_id), "mice-%ld-%llu-%llu", (long)getpid(),
             (unsigned long long)r->lifecycle.started_at_ms,
             (unsigned long long)++r->req_seq);
    int rc = lume_miracast_consent_begin(&s->consent, request_id, s->source.peer_id,
        s->source.friendly_name_utf8, s->source.pin_verified, r->cfg->tile_id,
        line, sizeof(line), &len);
    if (rc != 0) return rc;
    rc = publish_line(line, len, sizeof(line));
    if (rc != 0) return rc;
    s->phase = WAIT_CONSENT;
    s->deadline_ms = now + CONSENT_DEADLINE_MS;
    if (s->dtls && s->deadline_ms > s->security_limit_ms) s->deadline_ms = s->security_limit_ms;
    return 0;
}


static bool same_source(const ReceiverSession *s, const LumeMiceMessage *msg) {
    return s->source.has_source_id && msg->has_source_id &&
           msg->source_id_len == s->source.source_id_len &&
           memcmp(msg->source_id, s->source.source_id, msg->source_id_len) == 0;
}

static int record_source(ReceiverSession *s, const LumeMiceMessage *msg) {
    if (!msg->has_friendly_name || !msg->has_source_id || msg->source_id_len != 16u) {
        return -EPROTO;
    }
    s->source.has_source_id = true;
    s->source.source_id_len = msg->source_id_len;
    memcpy(s->source.source_id, msg->source_id, msg->source_id_len);
    memcpy(s->source.friendly_name_utf8, msg->friendly_name_utf8, sizeof(s->source.friendly_name_utf8));
    return lume_mice_format_peer_id(msg->source_id, msg->source_id_len,
                                    s->source.peer_id, sizeof(s->source.peer_id));
}

static int display_pin(Receiver *r) {
    ReceiverSession *s = &r->session;
    if (r->cfg->configured_pin) {
        if (r->fixture_pin_used) return -EACCES;
        memcpy(s->pin, r->cfg->configured_pin, sizeof(s->pin));
        return 0;
    }

    uint32_t value;
    do {
        if (RAND_priv_bytes((unsigned char *)&value, sizeof(value)) != 1) return -EIO;
    } while (value >= 4200000000u);
    snprintf(s->pin, sizeof(s->pin), "%08u", value % 100000000u);

    char line[40];
    int len = snprintf(line, sizeof(line), "Miracast PIN %s\n", s->pin);
    ssize_t n = write(r->pin_fd, line, (size_t)len);
    lume_mc_secure_zero(line, sizeof(line));
    return n == len ? 0 : -EIO;
}

static int begin_secure(Receiver *r, const LumeMiceMessage *msg) {
    ReceiverSession *s = &r->session;
    const uint8_t required = LUME_MICE_SEC_OPT_SINK_SUPPORTS_DTLS | LUME_MICE_SEC_OPT_PIN_REQUIRED;
    if (msg->command != LUME_MICE_CMD_SESSION_REQUEST || msg->raw_tlv_count != 3u ||
        !msg->has_security_options || (msg->security_options & required) != required) {
        return -EACCES;
    }
    int rc = record_source(s, msg);
    if (rc != 0) return rc;
    s->dtls = lume_mice_dtls_accept(r->dtls_ctx);
    if (!s->dtls) return -EIO;
    rc = display_pin(r);
    if (rc != 0) return rc;
    s->pin_displayed = true;
    s->phase = WAIT_DTLS;
    s->security_limit_ms = lume_mc_mono_ms() + PIN_DEADLINE_MS;
    return 0;
}

static int check_pin(Receiver *r, const LumeMiceMessage *msg) {
    ReceiverSession *s = &r->session;
    if (msg->command != LUME_MICE_CMD_PIN_CHALLENGE || !msg->has_pin_challenge ||
        msg->pin_challenge_len != LUME_MICE_PIN_HASH_BYTES || msg->raw_tlv_count != 2u) {
        return -EPROTO;
    }
    if (r->cfg->configured_pin) r->fixture_pin_used = true;

    uint8_t expected[LUME_MICE_PIN_HASH_BYTES];
    int rc = lume_mice_dtls_pin_hash(s->pin, s->peer.sin_addr, expected);
    bool valid = rc == 0 && CRYPTO_memcmp(expected, msg->pin_challenge, sizeof(expected)) == 0;
    lume_mc_secure_zero(expected, sizeof(expected));
    if (rc == 0 && !valid) {
        s->pin_mismatch = true;
    }

    LumeMiceMessage reply = {
        .version = LUME_MICE_VERSION_1,
        .command = LUME_MICE_CMD_PIN_RESPONSE,
        .has_source_id = true,
        .source_id_len = s->source.source_id_len,
        .has_pin_response_reason = true,
        .pin_response_reason = valid ? LUME_MICE_PIN_REASON_OK : LUME_MICE_PIN_REASON_REJECTED,
        .has_pin_challenge = valid,
        .pin_challenge_len = valid ? LUME_MICE_PIN_HASH_BYTES : 0u
    };
    memcpy(reply.source_id, s->source.source_id, reply.source_id_len);
    if (valid) rc = lume_mice_dtls_pin_hash(s->pin, s->local.sin_addr, reply.pin_challenge);
    lume_mc_secure_zero(s->pin, sizeof(s->pin));
    if (rc == 0) rc = lume_mice_dtls_send(s->dtls, s->mice_fd, &reply);
    lume_mc_secure_zero(reply.pin_challenge, sizeof(reply.pin_challenge));
    if (rc != 0) return rc;
    if (!valid) return -EACCES;

    s->source.pin_verified = true;
    pin_backoff_clear(r, s->peer.sin_addr.s_addr);
    s->phase = WAIT_SECURE_READY;
    s->deadline_ms = lume_mc_mono_ms() + MICE_DEADLINE_MS;
    if (s->deadline_ms > s->security_limit_ms) s->deadline_ms = s->security_limit_ms;
    return 0;
}

static int source_ready(Receiver *r, const LumeMiceMessage *msg) {
    ReceiverSession *s = &r->session;
    if (msg->command != LUME_MICE_CMD_SOURCE_READY || !msg->has_rtsp_port ||
        (r->cfg->rtsp_port != 0u && r->cfg->rtsp_port != msg->rtsp_port)) {
        return -EPROTO;
    }
    s->source.rtsp_port = msg->rtsp_port;
    return request_consent(r);
}

static int handle_mice_message(Receiver *r, const LumeMiceMessage *msg) {
    ReceiverSession *s = &r->session;
    if (s->phase == WAIT_MICE) {
        if (r->cfg->pin_required) return begin_secure(r, msg);
        if (msg->command != LUME_MICE_CMD_SOURCE_READY || msg->raw_tlv_count != 3u ||
            !msg->has_rtsp_port) {
            return -EPROTO;
        }
        int rc = record_source(s, msg);
        return rc == 0 ? source_ready(r, msg) : rc;
    }
    if (s->phase == WAIT_DTLS) {
        if (msg->command != LUME_MICE_CMD_SECURITY_HANDSHAKE || !msg->has_security_token ||
            (msg->has_source_id && !same_source(s, msg)) ||
            msg->raw_tlv_count != (msg->has_source_id ? 2u : 1u)) {
            return -EPROTO;
        }
        int rc = lume_mice_dtls_handshake(s->dtls, s->mice_fd, msg);
        if (rc == 1) {
            s->phase = WAIT_PIN;
            s->deadline_ms = s->security_limit_ms;
        } else if (rc == 0) {
            uint64_t reply_by = lume_mc_mono_ms() + DTLS_REPLY_MS;
            uint64_t handshake_end = s->security_limit_ms - PIN_DEADLINE_MS + MICE_DEADLINE_MS;
            s->deadline_ms = reply_by < handshake_end ? reply_by : handshake_end;
        }
        return rc < 0 ? rc : 0;
    }
    if (!same_source(s, msg)) return -EPROTO;
    if (msg->command == LUME_MICE_CMD_STOP_PROJECTION && msg->raw_tlv_count == 1u) {
        return -ECANCELED;
    }
    if (s->phase == WAIT_PIN) return check_pin(r, msg);
    if (s->phase == WAIT_SECURE_READY && s->source.pin_verified && msg->raw_tlv_count == 2u) {
        return source_ready(r, msg);
    }
    return -EPROTO;
}

static int handle_mice(Receiver *r, const uint8_t *wire, size_t len) {
    ReceiverSession *s = &r->session;
    uint8_t clear[LUME_MICE_MAX_MSG_SIZE];
    const size_t h = LUME_MICE_HEADER_SIZE;
    bool encrypted = s->dtls && s->phase != WAIT_DTLS;
    if (encrypted) {
        size_t plain_len;
        int rc = lume_mice_dtls_decrypt(s->dtls, wire + h, len - h,
                                        clear + h, sizeof(clear) - h, &plain_len);
        if (rc != 0) return rc;
        len = plain_len + h;
        lume_mc_put_be16(clear, (uint16_t)len);
        clear[2] = wire[2];
        clear[3] = wire[3];
        wire = clear;
    }

    LumeMiceMessage msg;
    int rc = lume_mice_parse_message(wire, len, &msg);
    if (rc == 0) rc = handle_mice_message(r, &msg);
    if (encrypted) {
        lume_mc_secure_zero(msg.pin_challenge, sizeof(msg.pin_challenge));
        lume_mc_secure_zero(clear, len);
    }
    return rc;
}

static int receive_bytes(int fd, void *buf, size_t cap, size_t *used) {
    if (*used == cap) return -EMSGSIZE;
    ssize_t n = read(fd, (uint8_t *)buf + *used, cap - *used);
    if (n == 0) return -EPIPE;
    if (n < 0) return errno == EAGAIN || errno == EINTR ? 0 : -errno;
    *used += (size_t)n;
    return 0;
}

static int receive_mice(Receiver *r) {
    ReceiverSession *s = &r->session;
    int rc = receive_bytes(s->mice_fd, s->mice_rx, sizeof(s->mice_rx), &s->mice_len);
    if (rc != 0) return rc;
    while (s->mice_len >= LUME_MICE_HEADER_SIZE) {
        uint16_t len;
        rc = lume_mice_peek_header(s->mice_rx, s->mice_len, &len);
        if (rc != 0) return rc;
        if (s->mice_len < len) break;
        rc = handle_mice(r, s->mice_rx, len);
        if (rc != 0) return rc;
        s->mice_len -= len;
        memmove(s->mice_rx, s->mice_rx + len, s->mice_len);
    }
    return 0;
}

static int start_rtsp(Receiver *r) {
    ReceiverSession *s = &r->session;
    struct sockaddr_in media = s->local;
    media.sin_port = htons(r->cfg->rtp_port);
    s->rtp_fd = bind_socket(&media, SOCK_DGRAM);
    if (s->rtp_fd < 0) return s->rtp_fd;

    int buffer_bytes = 256 * 1024;
    (void)setsockopt(s->rtp_fd, SOL_SOCKET, SO_RCVBUF, &buffer_bytes, sizeof(buffer_bytes));
    int rc = lume_wfd_rtsp_init(&s->rtsp, r->cfg->profile, r->cfg->rtp_port);
    if (rc != 0) return rc;
    s->rtsp.audio_enabled = r->cfg->audio_unix != NULL;

    s->rtsp_fd = open_socket(SOCK_STREAM);
    if (s->rtsp_fd < 0) return s->rtsp_fd;
    struct sockaddr_in local = s->local;
    local.sin_port = 0;
    if (bind(s->rtsp_fd, (const struct sockaddr *)&local, sizeof(local)) != 0) return -errno;
    struct sockaddr_in source = s->peer;
    source.sin_port = htons(s->source.rtsp_port);
    rc = connect(s->rtsp_fd, (const struct sockaddr *)&source, sizeof(source));
    if (rc < 0 && errno != EINPROGRESS) return -errno;
    s->phase = rc == 0 ? NEGOTIATE_RTSP : CONNECT_RTSP;
    s->deadline_ms = lume_mc_mono_ms() + RTSP_DEADLINE_MS;
    return 0;
}

static void forward_video(void *ctx, const LumeWfdVideoAu *au) {
    ReceiverSession *s = ctx;
    if (s->phase == PLAYING && s->egress_error == 0 && au->codec == LUME_WFD_VIDEO_CODEC_H264) {
        s->egress_error = lume_miracast_egress_push_video(s->egress, au);
    }
}

static void forward_audio(void *ctx, const LumeAudioFrame *frame) {
    ReceiverSession *s = ctx;
    if (s->phase == PLAYING && s->egress_error == 0 && s->rtsp.audio_lpcm_selected) {
        s->egress_error = lume_miracast_egress_push_audio(s->egress, frame);
    }
}

static int prepare_media(Receiver *r) {
    ReceiverSession *s = &r->session;
    if (!lume_miracast_consent_media_allowed(&s->consent) ||
        !s->rtsp.has_negotiated_video || s->rtsp.server_rtp_port == 0u) {
        return -EPROTO;
    }
    struct sockaddr_in source = s->peer;
    source.sin_port = htons(s->rtsp.server_rtp_port);
    if (connect(s->rtp_fd, (const struct sockaddr *)&source, sizeof(source)) != 0) return -errno;

    // Clear anything queued before the source, port and RTSP session were selected.
    uint8_t packet[LUME_WFD_RTP_MAX_DATAGRAM];
    for (unsigned i = 0; i < 512u; ++i) {
        ssize_t n = recv(s->rtp_fd, packet, sizeof(packet), 0);
        if (n < 0 && errno == EAGAIN) break;
        if (n < 0 || i == 511u) return -EIO;
    }

    const LumeMiracastEgressConfig config = {
        .tile_id = r->cfg->tile_id,
        .stream_id = 1u,
        .codec = LUME_WFD_VIDEO_CODEC_H264,
        .d2_unix_path = r->cfg->media_unix,
        .d2_ring_slots = 4u,
        .d2_slot_bytes = LUME_WFD_MAX_VIDEO_AU_BYTES,
        .lau1_host = r->cfg->lau1_host,
        .lau1_port = r->cfg->lau1_port,
        .audio_unix_path = s->rtsp.audio_lpcm_selected ? r->cfg->audio_unix : NULL
    };
    int rc = lume_miracast_egress_open(&config, &s->egress);
    if (rc != 0) return rc;
    return lume_wfd_mpegts_create(r->cfg->tile_id, forward_video, forward_audio, s, &s->demux);
}

static int advance_rtsp(Receiver *r, const char *frame, size_t len) {
    ReceiverSession *s = &r->session;
    char reply[4096];
    size_t reply_len;
    int rc = lume_wfd_rtsp_handle_incoming(&s->rtsp, frame, len, lume_mc_mono_us(),
                                           reply, sizeof(reply), &reply_len);
    int sent = write_peer(s->rtsp_fd, reply, reply_len);
    if (rc != 0 || sent != 0) return rc != 0 ? rc : sent;
    if (s->rtsp.state == LUME_WFD_RTSP_CLOSED) return -ECANCELED;
    if (s->rtsp.state == LUME_WFD_RTSP_M6_DONE) {
        rc = prepare_media(r);
        if (rc != 0) return rc;
    }

    rc = lume_wfd_rtsp_build_next_request(&s->rtsp, reply, sizeof(reply), &reply_len);
    if (rc < 0) return rc;
    sent = write_peer(s->rtsp_fd, reply, reply_len);
    if (sent != 0) return sent;

    if (s->rtsp.state == LUME_WFD_RTSP_PLAYING) {
        uint64_t now = lume_mc_mono_ms();
        if (s->phase != PLAYING) {
            rc = publish_tile(r, true);
            if (rc != 0) return rc;
            s->phase = PLAYING;
            s->media_start_ms = now + RTP_STARTUP_MS;
            lume_miracast_lifecycle_set_auth_strength(&r->lifecycle, s->consent.auth_strength);
            (void)lume_miracast_lifecycle_on_session_start(&r->lifecycle, now);
            lume_miracast_egress_set_consent(s->egress, true);
        }
        s->deadline_ms = now + r->cfg->idle_timeout_ms;
    }
    return 0;
}

static int receive_rtsp(Receiver *r, short events) {
    ReceiverSession *s = &r->session;
    if (s->phase == CONNECT_RTSP) {
        int error = 0;
        socklen_t size = sizeof(error);
        if (getsockopt(s->rtsp_fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0) return -errno;
        if (error != 0) return -error;
        s->phase = NEGOTIATE_RTSP;
        if ((events & POLLIN) == 0) return 0;
    }
    int rc = receive_bytes(s->rtsp_fd, s->rtsp_rx, sizeof(s->rtsp_rx), &s->rtsp_len);
    if (rc != 0) return rc;
    while (s->rtsp_len != 0u) {
        size_t frame_len;
        rc = lume_wfd_rtsp_peek_message_size(s->rtsp_rx, s->rtsp_len, &frame_len);
        if (rc == -EAGAIN) return 0;
        if (rc != 0) return rc;
        rc = advance_rtsp(r, s->rtsp_rx, frame_len);
        if (rc != 0) return rc;
        s->rtsp_len -= frame_len;
        memmove(s->rtsp_rx, s->rtsp_rx + frame_len, s->rtsp_len);
    }
    return 0;
}

static int receive_rtp(Receiver *r) {
    ReceiverSession *s = &r->session;
    uint8_t wire[LUME_WFD_RTP_MAX_DATAGRAM + DTLS_RECORD_OVERHEAD_MAX + 1u];
    uint8_t clear[LUME_WFD_RTP_MAX_DATAGRAM + 1u];
    const uint8_t *packet = wire;
    // Revisit control between datagrams, including when the UDP queue is continuously full.
    ssize_t n = recv(s->rtp_fd, wire, sizeof(wire), 0);
    if (n < 0) return errno == EAGAIN || errno == EINTR ? 0 : -errno;
    size_t len = (size_t)n;
    if (s->dtls) {
        int rc = len == sizeof(wire) ? -EBADMSG :
            lume_mice_dtls_decrypt(s->dtls, wire, len, clear, sizeof(clear), &len);
        if (rc == -EBADMSG) {
            lume_wfd_mpegts_mark_discontinuity(s->demux);
            return 0;
        }
        if (rc != 0) return rc;
        packet = clear;
    }
    if (len > LUME_WFD_RTP_MAX_DATAGRAM) {
        lume_wfd_mpegts_mark_discontinuity(s->demux);
        return 0;
    }
    uint64_t now = lume_mc_mono_us();
    if (lume_wfd_mpegts_push_rtp(s->demux, packet, len, now) == 0) {
        s->deadline_ms = now / 1000u + r->cfg->idle_timeout_ms;
    }
    return s->egress_error;
}

static void handle_control(Receiver *r, const char *line, size_t len) {
    ReceiverSession *s = &r->session;
    if (s->mice_fd < 0) return;

    LumeMiracastSourceDecision decision;
    if (s->phase == WAIT_CONSENT &&
        lume_miracast_parse_source_decision(line, len, &decision) == 0 &&
        lume_miracast_consent_apply_decision(&s->consent, &decision) == 0) {
        if (decision.action == LUME_CONSENT_ACTION_DENY || start_rtsp(r) != 0) {
            finish_session(r, false);
        }
        return;
    }

    LumeMiracastSourceEvict eviction;
    if (lume_miracast_parse_source_evict(line, len, &eviction) == 0 &&
        lume_miracast_consent_apply_evict(&s->consent, &eviction) == 0) {
        finish_session(r, false);
    }
}

static int receive_control(Receiver *r) {
    char bytes[1024];
    ssize_t got = read(STDIN_FILENO, bytes, sizeof(bytes));
    if (got == 0) return -EPIPE;
    if (got < 0) return errno == EAGAIN || errno == EINTR ? 0 : -errno;
    for (size_t i = 0u; i < (size_t)got; ++i) {
        if (bytes[i] == '\n') {
            handle_control(r, r->control, r->control_len);
            r->control_len = 0u;
        } else {
            if (r->control_len == sizeof(r->control)) return -EMSGSIZE;
            r->control[r->control_len++] = bytes[i];
        }
    }
    return 0;
}

static void accept_source(Receiver *r, int listener) {
    struct sockaddr_in peer;
    socklen_t size = sizeof(peer);
    int fd = accept(listener, (struct sockaddr *)&peer, &size);
    if (fd < 0) return;
    ReceiverSession *s = &r->session;
    uint64_t now = lume_mc_mono_ms();
    if (s->mice_fd >= 0 ||
        (r->cfg->pin_required && pin_backoff_active(r, peer.sin_addr.s_addr, now))) {
        close(fd);
        return;
    }
    fd = prepare_socket(fd);
    if (fd < 0) return;
    size = sizeof(s->local);
    if (getsockname(fd, (struct sockaddr *)&s->local, &size) != 0) {
        close(fd);
        return;
    }
    s->mice_fd = fd;
    s->peer = peer;
    s->phase = WAIT_MICE;
    s->deadline_ms = now + MICE_DEADLINE_MS;
}

int lume_miracast_serve(const LumeMiracastServeConfig *cfg) {
    Receiver r = {.cfg = cfg, .pin_fd = -1};
    init_session(&r.session);
    r.local.sin_family = AF_INET;
    r.local.sin_port = htons(cfg->mice_port);
    uint64_t now = lume_mc_mono_ms();
    if ((!cfg->media_unix && !cfg->lau1_host) ||
        inet_pton(AF_INET, cfg->listen_address, &r.local.sin_addr) != 1 ||
        lume_miracast_lifecycle_init(&r.lifecycle, cfg->idle_timeout_ms,
                                       cfg->heartbeat_ms, now) != 0) {
        fprintf(stderr, "lume-miracast: --serve requires a video egress, IPv4 address and valid timers\n");
        return 2;
    }
    if (configure_signals() != 0 || set_nonblocking(STDIN_FILENO) != 0 ||
        set_nonblocking(STDOUT_FILENO) != 0) {
        fprintf(stderr, "lume-miracast: failed to set up local NDJSON control\n");
        return 1;
    }

    if (cfg->pin_required) {
        r.dtls_ctx = lume_mice_dtls_server();
        if (!r.dtls_ctx) {
            fprintf(stderr, "lume-miracast: DTLS context initialization failed\n");
            return 1;
        }
        if (!cfg->configured_pin) {
            r.pin_fd = open("/dev/tty", O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
            if (r.pin_fd < 0) {
                fprintf(stderr, "lume-miracast: --pin-required needs a local terminal to show the PIN\n");
                SSL_CTX_free(r.dtls_ctx);
                return 2;
            }
        }
    }
    int listener = bind_socket(&r.local, SOCK_STREAM);
    if (listener < 0) {
        fprintf(stderr, "lume-miracast: MICE bind/listen failed: %s\n", strerror(-listener));
        if (r.pin_fd >= 0) close(r.pin_fd);
        SSL_CTX_free(r.dtls_ctx);
        return 1;
    }
    (void)lume_miracast_lifecycle_mark_ready(&r.lifecycle, now);
    int result = publish_heartbeat(&r, now) == 0 ? 0 : 1;

    ReceiverSession *s = &r.session;
    while (!stop_requested && !r.lifecycle.exit_requested && result == 0) {
        now = lume_mc_mono_ms();
        if (s->mice_fd >= 0) r.lifecycle.idle_since_ms = now;
        bool heartbeat_due = false;
        (void)lume_miracast_lifecycle_tick(&r.lifecycle, now, &heartbeat_due);
        if (heartbeat_due && publish_heartbeat(&r, now) != 0) {
            result = 1;
            break;
        }
        if (r.lifecycle.exit_requested) break;
        if (s->mice_fd >= 0 && now >= s->deadline_ms) finish_session(&r, true);

        // Process trusted local decisions and both control connections before media.
        struct pollfd fds[] = {
            {STDIN_FILENO, POLLIN, 0},
            {s->mice_fd, POLLIN, 0},
            {s->rtsp_fd, s->phase == CONNECT_RTSP ? POLLOUT : POLLIN, 0},
            {s->phase == PLAYING && now >= s->media_start_ms ? s->rtp_fd : -1, POLLIN, 0},
            {listener, POLLIN, 0}
        };
        int ready = poll(fds, sizeof(fds) / sizeof(fds[0]), 50);
        if (ready < 0) {
            if (errno == EINTR) continue;
            result = 1;
            break;
        }
        if (stop_requested) break;
        if (fds[0].revents != 0) {
            int rc = receive_control(&r);
            if (rc != 0) {
                result = rc == -EPIPE ? 0 : 1;
                break;
            }
            if ((fds[0].revents & POLLHUP) != 0) break;
        }
        if (s->mice_fd >= 0) {
            if (lume_mc_mono_ms() >= s->deadline_ms) {
                finish_session(&r, true);
            } else if (fds[1].revents != 0 && receive_mice(&r) != 0) {
                finish_session(&r, false);
            }
        }
        if (s->rtsp_fd >= 0 && fds[2].revents != 0 && receive_rtsp(&r, fds[2].revents) != 0) {
            finish_session(&r, false);
        }
        if (s->phase == PLAYING && fds[3].revents != 0 && receive_rtp(&r) != 0) {
            finish_session(&r, false);
        }
        if ((fds[4].revents & POLLIN) != 0) accept_source(&r, listener);
        if ((fds[4].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            result = 1;
            break;
        }
    }

    close(listener);
    finish_session(&r, false);
    if (r.pin_fd >= 0) close(r.pin_fd);
    SSL_CTX_free(r.dtls_ctx);
    lume_miracast_lifecycle_begin_drain(&r.lifecycle);
    lume_miracast_lifecycle_mark_stopped(&r.lifecycle);
    (void)publish_heartbeat(&r, lume_mc_mono_ms());
    return result;
}
