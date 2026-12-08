/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_scrcpy_gop_queue.h"
#include "scrcpy_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static size_t slot_index(const LumeLau1GopQueue *q, size_t offset) {
    return (q->head + offset) % q->max_frames;
}

static void free_slot(LumeLau1GopQueue *q, size_t idx) {
    if (q->slots[idx].data) {
        free(q->slots[idx].data);
        q->slots[idx].data = NULL;
    }
    if (q->total_bytes >= q->slots[idx].len) {
        q->total_bytes -= q->slots[idx].len;
    } else {
        q->total_bytes = 0u;
    }
    q->slots[idx].len = 0u;
    q->slots[idx].sent_offset = 0u;
    q->slots[idx].seq = 0u;
    q->slots[idx].is_irap = false;
}

static size_t drop_unsent_frames(LumeLau1GopQueue *q) {
    if (!q || q->count == 0u) {
        return 0u;
    }
    size_t keep = (q->slots[q->head].sent_offset > 0u) ? 1u : 0u;
    size_t dropped = 0u;
    while (q->count > keep) {
        size_t tail_idx = slot_index(q, q->count - 1u);
        free_slot(q, tail_idx);
        q->count--;
        dropped++;
    }
    if (q->count == 0u) {
        q->head = 0u;
    }
    return dropped;
}

static size_t drop_tail_after_head(LumeLau1GopQueue *q) {
    if (!q || q->count <= 1u) {
        return 0u;
    }
    size_t dropped = 0u;
    while (q->count > 1u) {
        size_t tail_idx = slot_index(q, q->count - 1u);
        free_slot(q, tail_idx);
        q->count--;
        dropped++;
    }
    return dropped;
}

static void pop_head(LumeLau1GopQueue *q) {
    if (!q || q->count == 0u) {
        return;
    }
    free_slot(q, q->head);
    q->head = (q->head + 1u) % q->max_frames;
    q->count--;
    if (q->count == 0u) {
        q->head = 0u;
    }
}

static void append_owned(LumeLau1GopQueue *q,
                         uint8_t *owned_buf,
                         size_t frame_len,
                         bool is_irap,
                         uint64_t seq) {
    size_t idx = slot_index(q, q->count);
    q->slots[idx].data = owned_buf;
    q->slots[idx].len = frame_len;
    q->slots[idx].sent_offset = 0u;
    q->slots[idx].seq = seq;
    q->slots[idx].is_irap = is_irap;
    q->count++;
    q->total_bytes += frame_len;
    q->enqueued_frames++;
}

int lume_lau1_gop_queue_init(LumeLau1GopQueue *q, size_t max_frames, size_t max_bytes) {
    if (!q) {
        return -EINVAL;
    }
    memset(q, 0, sizeof(*q));
    if (max_frames == 0u) {
        max_frames = LUME_SCRCPY_GOP_QUEUE_DEFAULT_MAX_FRAMES;
    }
    if (max_bytes == 0u) {
        max_bytes = LUME_SCRCPY_GOP_QUEUE_DEFAULT_MAX_BYTES;
    }
    if (max_frames > 4096u || max_bytes < LUME_SCRCPY_LAU1_HEADER_SIZE + 1u) {
        return -EINVAL;
    }
    q->slots = (LumeLau1GopSlot *)calloc(max_frames, sizeof(*q->slots));
    if (!q->slots) {
        return -ENOMEM;
    }
    q->max_frames = max_frames;
    q->max_bytes = max_bytes;
    return 0;
}

void lume_lau1_gop_queue_clear(LumeLau1GopQueue *q) {
    if (!q || !q->slots) {
        return;
    }
    while (q->count > 0u) {
        pop_head(q);
    }
    q->head = 0u;
    q->total_bytes = 0u;
    q->awaiting_irap = false;
}

void lume_lau1_gop_queue_pause(LumeLau1GopQueue *q) {
    if (!q || !q->slots) {
        return;
    }
    q->dropped_frames += drop_unsent_frames(q);
    q->awaiting_irap = true;
}

void lume_lau1_gop_queue_destroy(LumeLau1GopQueue *q) {
    if (!q) {
        return;
    }
    lume_lau1_gop_queue_clear(q);
    free(q->slots);
    q->slots = NULL;
    q->max_frames = 0u;
    q->max_bytes = 0u;
}

bool lume_lau1_gop_queue_is_empty(const LumeLau1GopQueue *q) {
    return !q || q->count == 0u;
}

static int push_owned(LumeLau1GopQueue *q,
                      uint8_t *owned_buf,
                      size_t frame_len,
                      bool is_irap,
                      uint64_t seq) {
    if (!q || !q->slots || !owned_buf || frame_len == 0u) {
        free(owned_buf);
        return -EINVAL;
    }
    if (frame_len > q->max_bytes) {
        free(owned_buf);
        q->dropped_frames++;
        if (is_irap) {
            q->awaiting_irap = true;
        }
        return -EMSGSIZE;
    }

    if (q->awaiting_irap) {
        if (!is_irap) {
            free(owned_buf);
            q->dropped_frames++;
            return 0;
        }
        /* Fresh IRAP arrived while recovering from congestion: drop stale unsent frames and resume. */
        size_t dropped = drop_unsent_frames(q);
        if (dropped > 0u) {
            q->dropped_frames += dropped;
            q->gop_resets++;
        }
        if (q->count >= q->max_frames || frame_len > q->max_bytes - q->total_bytes) {
            /* Only possible if an in-flight partial TCP head still occupies all budget. */
            free(owned_buf);
            q->dropped_frames++;
            return 0;
        }
        q->awaiting_irap = false;
        append_owned(q, owned_buf, frame_len, true, seq);
        return 1;
    }

    bool would_overflow = (q->count >= q->max_frames) ||
                          (frame_len > q->max_bytes - q->total_bytes);
    if (would_overflow) {
        size_t dropped = drop_unsent_frames(q);
        q->gop_resets++;
        q->dropped_frames += dropped;
        if (!is_irap) {
            /* Enter anti-HOL IRAP gate: drop this P-frame and wait for next IDR/IRAP. */
            free(owned_buf);
            q->dropped_frames++;
            q->awaiting_irap = true;
            return 0;
        }
        if (q->count >= q->max_frames || frame_len > q->max_bytes - q->total_bytes) {
            free(owned_buf);
            q->dropped_frames++;
            q->awaiting_irap = true;
            return 0;
        }
        q->awaiting_irap = false;
        append_owned(q, owned_buf, frame_len, true, seq);
        return 1;
    }

    append_owned(q, owned_buf, frame_len, is_irap, seq);
    return 1;
}

int lume_lau1_gop_queue_push(LumeLau1GopQueue *q,
                             const uint8_t *frame,
                             size_t frame_len,
                             bool is_irap,
                             uint64_t seq) {
    if (!q || !q->slots || !frame || frame_len == 0u) {
        return -EINVAL;
    }
    if (frame_len > q->max_bytes) {
        q->dropped_frames++;
        if (is_irap) {
            q->awaiting_irap = true;
        }
        return -EMSGSIZE;
    }
    if (q->awaiting_irap && !is_irap) {
        q->dropped_frames++;
        return 0;
    }
    uint8_t *copy = (uint8_t *)malloc(frame_len);
    if (!copy) {
        return -ENOMEM;
    }
    memcpy(copy, frame, frame_len);
    return push_owned(q, copy, frame_len, is_irap, seq);
}

int lume_scrcpy_lau1_bridge_enqueue(LumeScrcpyLau1Bridge *bridge,
                                    LumeLau1GopQueue *q,
                                    const LumeScrcpyPacketHeader *pkt,
                                    const uint8_t *payload) {
    if (!bridge || !q || !q->slots || !pkt || !payload) {
        return -EINVAL;
    }
    if (pkt->is_config) {
        size_t dummy_len = 0u;
        return lume_scrcpy_lau1_bridge_frame(bridge, pkt, payload, NULL, 0u, &dummy_len);
    }
    if (pkt->packet_size == 0u) {
        return -EINVAL;
    }
    if (pkt->packet_size > LUME_SCRCPY_MAX_PACKET_SIZE) {
        bridge->dropped_oversize++;
        q->dropped_frames++;
        return -EMSGSIZE;
    }

    bool is_irap = pkt->is_key_frame ||
                   lume_scrcpy_detect_annexb_irap(bridge->lau1_codec, payload, (size_t)pkt->packet_size);
    if (q->awaiting_irap && !is_irap) {
        q->dropped_frames++;
        return 0;
    }

    size_t max_frame = LUME_SCRCPY_LAU1_HEADER_SIZE + (size_t)pkt->packet_size;
    if (is_irap && bridge->config_len > 0u) {
        if (bridge->config_len > LUME_SCRCPY_MAX_PACKET_SIZE - (size_t)pkt->packet_size) {
            /* Let bridge_frame check exact dedup + emit -EMSGSIZE accurately. */
            max_frame = LUME_SCRCPY_LAU1_HEADER_SIZE + LUME_SCRCPY_MAX_PACKET_SIZE;
        } else {
            max_frame += bridge->config_len;
        }
    }

    uint8_t *buf = (uint8_t *)malloc(max_frame);
    if (!buf) {
        return -ENOMEM;
    }

    uint64_t seq = bridge->next_seq;
    size_t framed_len = 0u;
    int rc = lume_scrcpy_lau1_bridge_frame(bridge, pkt, payload, buf, max_frame, &framed_len);
    if (rc <= 0) {
        free(buf);
        if (rc == -EMSGSIZE) {
            q->dropped_frames++;
            if (is_irap) {
                q->awaiting_irap = true;
            }
        }
        return rc;
    }

    return push_owned(q, buf, framed_len, is_irap, seq);
}

int lume_lau1_gop_queue_flush_nb(LumeLau1GopQueue *q, int fd, LumeLau1SocketKind kind) {
    if (!q || !q->slots || fd < 0) {
        return -EINVAL;
    }
    while (q->count > 0u) {
        LumeLau1GopSlot *slot = &q->slots[q->head];
        size_t remain = slot->len - slot->sent_offset;
        ssize_t n;
        do {
            n = send(fd,
                     slot->data + slot->sent_offset,
                     remain,
                     MSG_DONTWAIT | LUME_SCRCPY_SEND_FLAGS);
        } while (n < 0 && errno == EINTR);

        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                q->eagain_events++;
                if (q->count > 1u) {
                    size_t dropped = drop_tail_after_head(q);
                    q->dropped_frames += dropped;
                    q->gop_resets++;
                    q->awaiting_irap = true;
                } else if (slot->sent_offset == 0u && !slot->is_irap) {
                    pop_head(q);
                    q->dropped_frames++;
                    q->gop_resets++;
                    q->awaiting_irap = true;
                }
                return 0;
            }
            return -errno;
        }
        if (n == 0) {
            return -EPIPE;
        }

        if (kind == LUME_LAU1_SOCK_UNIX_SEQPACKET) {
            if ((size_t)n != remain) {
                return -EMSGSIZE;
            }
            pop_head(q);
            q->flushed_frames++;
        } else {
            slot->sent_offset += (size_t)n;
            if (slot->sent_offset >= slot->len) {
                pop_head(q);
                q->flushed_frames++;
            } else {
                /* Partial non-blocking TCP write: wait for next POLLOUT; shed trailing stale GOP. */
                q->eagain_events++;
                if (q->count > 1u) {
                    size_t dropped = drop_tail_after_head(q);
                    q->dropped_frames += dropped;
                    q->gop_resets++;
                    q->awaiting_irap = true;
                }
                return 0;
            }
        }
    }
    return 0;
}

int lume_scrcpy_unix_seqpacket_connect(const char *path, int *out_fd) {
    if (!path || path[0] == '\0' || !out_fd) {
        return -EINVAL;
    }
    *out_fd = -1;

#ifdef SOCK_SEQPACKET
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    size_t plen = strlen(path);
    if (plen >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }

    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    if (fd < 0) {
        int err = errno;
        if (err == ESOCKTNOSUPPORT || err == EPROTONOSUPPORT || err == EOPNOTSUPP) {
            return -EPROTONOSUPPORT;
        }
        return -err;
    }

    int one = 1;
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    (void)one;

    /* Best-effort enlarge SO_SNDBUF so large IDR frames fit single SEQPACKET records. */
    int sndbuf = (int)(LUME_SCRCPY_MAX_PACKET_SIZE + LUME_SCRCPY_LAU1_HEADER_SIZE);
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, (socklen_t)sizeof(sndbuf));

    addr.sun_family = AF_UNIX;
    memcpy(addr.sun_path, path, plen + 1u);

    int crc;
    do {
        crc = connect(fd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr));
    } while (crc < 0 && errno == EINTR);
    if (crc < 0) {
        int err = errno;
        close(fd);
        return -err;
    }

    int rc = lume_scrcpy_socket_set_nonblock(fd, true);
    if (rc != 0) {
        close(fd);
        return rc;
    }
    *out_fd = fd;
    return 0;
#else
    (void)path;
    return -EPROTONOSUPPORT;
#endif
}
