/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_stream_handoff.h"
#include "lume_stream_lifecycle.h"
#include "stream_internal.h"

#include <errno.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

const char *lume_handoff_action_str(LumeHandoffAction action) {
    switch (action) {
        case LUME_HANDOFF_ACTION_PLAY:  return "play";
        case LUME_HANDOFF_ACTION_SCRUB: return "scrub";
        case LUME_HANDOFF_ACTION_RATE:  return "rate";
        case LUME_HANDOFF_ACTION_STOP:  return "stop";
        default:                        return "unknown";
    }
}

int lume_handoff_parse_json(const char *line,
                            size_t line_len,
                            uint32_t url_flags,
                            LumeHandoffCommand *out) {
    if (!line || line_len == 0u || line_len > LUME_HANDOFF_MAX_LINE_BYTES || !out) {
        return -EINVAL;
    }

    LumeHandoffCommand cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.rate = 1.0;

    LumeJsonCursor c = { line, line + line_len };
    if (!lume_json_consume_char(&c, '{')) return -EINVAL;

    uint32_t seen = 0u;
    uint64_t version = 0u;
    char type_str[32] = {0};
    char action_str[16] = {0};
    char raw_url[LUME_STREAM_URL_MAX + 1u] = {0};

    if (!lume_json_consume_char(&c, '}')) {
        for (;;) {
            char key[32];
            if (lume_json_parse_string(&c, key, sizeof(key), NULL) != 0) return -EINVAL;
            if (!lume_json_consume_char(&c, ':')) return -EINVAL;

            uint32_t bit = 0u;
            if (strcmp(key, "v") == 0) {
                bit = 1u << 0;
                if (lume_json_parse_uint64(&c, &version) != 0) return -EINVAL;
            } else if (strcmp(key, "type") == 0) {
                bit = 1u << 1;
                if (lume_json_parse_string(&c, type_str, sizeof(type_str), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "source") == 0) {
                bit = 1u << 2;
                if (lume_json_parse_string(&c, cmd.source, sizeof(cmd.source), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "action") == 0) {
                bit = 1u << 3;
                if (lume_json_parse_string(&c, action_str, sizeof(action_str), NULL) != 0) return -EINVAL;
            } else if (strcmp(key, "url") == 0) {
                bit = 1u << 4;
                if (lume_json_parse_string(&c, raw_url, sizeof(raw_url), NULL) != 0) return -EINVAL;
                cmd.has_url = (raw_url[0] != '\0');
            } else if (strcmp(key, "pos") == 0) {
                bit = 1u << 5;
                if (lume_json_parse_double(&c, &cmd.pos_sec) != 0) return -EINVAL;
                cmd.has_pos = true;
            } else if (strcmp(key, "rate") == 0) {
                bit = 1u << 6;
                if (lume_json_parse_double(&c, &cmd.rate) != 0) return -EINVAL;
                cmd.has_rate = true;
            } else if (strcmp(key, "tile_id") == 0) {
                bit = 1u << 7;
                uint64_t tid = 0u;
                if (lume_json_parse_uint64(&c, &tid) != 0 || tid == 0u || tid > UINT32_MAX) {
                    return -EINVAL;
                }
                cmd.tile_id = (uint32_t)tid;
            } else if (strcmp(key, "epoch") == 0) {
                bit = 1u << 8;
                if (lume_json_parse_uint64(&c, &cmd.epoch) != 0 || cmd.epoch == 0u) {
                    return -EINVAL;
                }
            } else {
                /* Strict schema: reject unknown fields. */
                return -EINVAL;
            }

            if ((seen & bit) != 0u) return -EINVAL;
            seen |= bit;

            if (lume_json_consume_char(&c, '}')) break;
            if (!lume_json_consume_char(&c, ',')) return -EINVAL;
        }
    }

    lume_json_skip_ws(&c);
    if (c.p != c.end) return -EINVAL;

    /* Required envelope fields: v, type, source, action, tile_id, epoch */
    const uint32_t req_mask = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 7) | (1u << 8);
    if ((seen & req_mask) != req_mask) return -EINVAL;
    if (version != 1u || strcmp(type_str, "stream.handoff") != 0) return -EINVAL;
    if (strcmp(cmd.source, "airplay") != 0) return -EINVAL;

    if (strcmp(action_str, "play") == 0) {
        cmd.action = LUME_HANDOFF_ACTION_PLAY;
    } else if (strcmp(action_str, "scrub") == 0) {
        cmd.action = LUME_HANDOFF_ACTION_SCRUB;
    } else if (strcmp(action_str, "rate") == 0) {
        cmd.action = LUME_HANDOFF_ACTION_RATE;
    } else if (strcmp(action_str, "stop") == 0) {
        cmd.action = LUME_HANDOFF_ACTION_STOP;
    } else {
        return -EINVAL;
    }

    if (cmd.has_pos && (!isfinite(cmd.pos_sec) || cmd.pos_sec < 0.0 ||
                        cmd.pos_sec > (86400.0 * 365.0))) {
        return -EINVAL;
    }
    if (cmd.has_rate) {
        if (!isfinite(cmd.rate) || cmd.rate < 0.0 || cmd.rate > 4.0) return -EINVAL;
        if (cmd.rate > 0.0 && cmd.rate < 0.25) return -EINVAL;
    }

    if (cmd.action == LUME_HANDOFF_ACTION_PLAY && !cmd.has_url) {
        return -EINVAL;
    }
    if (cmd.action == LUME_HANDOFF_ACTION_SCRUB && !cmd.has_pos) {
        return -EINVAL;
    }
    if (cmd.action == LUME_HANDOFF_ACTION_RATE && !cmd.has_rate) {
        return -EINVAL;
    }

    if (cmd.has_url) {
        LumeStreamParsedUrl parsed;
        int rc = lume_stream_validate_url(raw_url, LUME_URL_MASK_HTTP_ONLY, url_flags,
                                          LUME_STREAM_URL_MAX, &parsed);
        if (rc != 0) return rc;
        snprintf(cmd.url, sizeof(cmd.url), "%s", parsed.normalized);
    }

    *out = cmd;
    return 0;
}

void lume_handoff_receiver_init(LumeHandoffReceiver *rx,
                                uint32_t url_flags,
                                LumeHandoffDispatchFn cb,
                                void *cb_ctx) {
    if (!rx) return;
    memset(rx, 0, sizeof(*rx));
    rx->listen_fd = -1;
    for (size_t i = 0u; i < LUME_HANDOFF_MAX_CLIENTS; i++) {
        rx->client_fds[i] = -1;
    }
    rx->url_flags = url_flags;
    rx->dispatch_cb = cb;
    rx->dispatch_ctx = cb_ctx;
}

static LumeHandoffTileState *find_existing_tile(LumeHandoffReceiver *rx, uint32_t tile_id) {
    for (size_t i = 0u; i < LUME_HANDOFF_MAX_TILES; i++) {
        if (rx->tiles[i].in_use && rx->tiles[i].tile_id == tile_id) {
            return &rx->tiles[i];
        }
    }
    return NULL;
}

static LumeHandoffTileState *find_free_tile_slot(LumeHandoffReceiver *rx) {
    for (size_t i = 0u; i < LUME_HANDOFF_MAX_TILES; i++) {
        if (!rx->tiles[i].in_use) {
            return &rx->tiles[i];
        }
    }
    return NULL;
}

int lume_handoff_receiver_apply(LumeHandoffReceiver *rx,
                                const LumeHandoffCommand *cmd,
                                LumeHandoffPipelineOp *op_out) {
    if (!rx || !cmd || cmd->tile_id == 0u || cmd->epoch == 0u) return -EINVAL;
    if (op_out) *op_out = LUME_HANDOFF_OP_NONE;

    /* No pipeline to hand the URL to: refuse, never record a tile as playing. */
    if (!rx->dispatch_cb) {
        rx->rejected_cmds++;
        return -ENOTSUP;
    }

    /* Validate command semantics before allocating any tile slot. */
    if (cmd->action == LUME_HANDOFF_ACTION_PLAY && (!cmd->has_url || cmd->url[0] == '\0')) {
        rx->rejected_cmds++;
        return -EINVAL;
    }
    if (cmd->action != LUME_HANDOFF_ACTION_PLAY &&
        cmd->action != LUME_HANDOFF_ACTION_SCRUB &&
        cmd->action != LUME_HANDOFF_ACTION_RATE &&
        cmd->action != LUME_HANDOFF_ACTION_STOP) {
        rx->rejected_cmds++;
        return -EINVAL;
    }

    LumeHandoffTileState *existing = find_existing_tile(rx, cmd->tile_id);
    if (existing && cmd->epoch < existing->last_epoch) {
        rx->rejected_cmds++;
        return -ESTALE;
    }

    LumeHandoffTileState *target = existing;
    if (!target) {
        if (cmd->action == LUME_HANDOFF_ACTION_SCRUB && (!cmd->has_url || cmd->url[0] == '\0')) {
            rx->rejected_cmds++;
            return -ENOENT;
        }
        if (cmd->action == LUME_HANDOFF_ACTION_RATE) {
            rx->rejected_cmds++;
            return -ENOENT;
        }
        target = find_free_tile_slot(rx);
        if (!target) {
            rx->rejected_cmds++;
            return -ENOSPC;
        }
    }

    /* Stage candidate state and only commit if dispatch_cb succeeds. */
    LumeHandoffTileState next;
    if (existing) {
        next = *existing;
    } else {
        memset(&next, 0, sizeof(next));
        next.in_use = true;
        next.tile_id = cmd->tile_id;
        next.rate = 1.0;
    }

    LumeHandoffPipelineOp op = LUME_HANDOFF_OP_NONE;
    switch (cmd->action) {
        case LUME_HANDOFF_ACTION_PLAY:
            snprintf(next.active_url, sizeof(next.active_url), "%s", cmd->url);
            next.pos_sec = cmd->has_pos ? cmd->pos_sec : 0.0;
            next.rate = cmd->has_rate ? cmd->rate : 1.0;
            next.playing = (next.rate > 0.0);
            next.paused = !next.playing;
            op = LUME_HANDOFF_OP_START_PULL;
            break;

        case LUME_HANDOFF_ACTION_SCRUB:
            if (cmd->has_url && cmd->url[0] != '\0') {
                snprintf(next.active_url, sizeof(next.active_url), "%s", cmd->url);
            }
            if (next.active_url[0] == '\0') {
                rx->rejected_cmds++;
                return -ENOENT;
            }
            next.pos_sec = cmd->pos_sec;
            op = LUME_HANDOFF_OP_SEEK_PULL;
            break;

        case LUME_HANDOFF_ACTION_RATE:
            if (next.active_url[0] == '\0') {
                rx->rejected_cmds++;
                return -ENOENT;
            }
            next.rate = cmd->rate;
            if (cmd->rate == 0.0) {
                next.paused = true;
                next.playing = false;
                op = LUME_HANDOFF_OP_PAUSE;
            } else {
                next.paused = false;
                next.playing = true;
                op = LUME_HANDOFF_OP_RESUME;
            }
            break;

        case LUME_HANDOFF_ACTION_STOP:
            next.playing = false;
            next.paused = false;
            next.pos_sec = 0.0;
            next.rate = 0.0;
            next.active_url[0] = '\0';
            op = LUME_HANDOFF_OP_STOP;
            break;

        default:
            rx->rejected_cmds++;
            return -EINVAL;
    }

    next.last_epoch = cmd->epoch;
    int rc = rx->dispatch_cb(rx->dispatch_ctx, op, &next);
    if (rc != 0) {
        rx->rejected_cmds++;
        return rc;
    }
    *target = next;
    rx->accepted_cmds++;
    if (op_out) *op_out = op;
    return 0;
}

int lume_handoff_receiver_evict_tile(LumeHandoffReceiver *rx, uint32_t tile_id) {
    if (!rx || tile_id == 0u) return -EINVAL;
    LumeHandoffTileState *existing = find_existing_tile(rx, tile_id);
    if (!existing) {
        return 0; /* Never allocate a slot for unrelated tile evictions. */
    }
    bool was_active = existing->playing || existing->paused || existing->active_url[0] != '\0';
    LumeHandoffTileState next = *existing;
    next.playing = false;
    next.paused = false;
    next.pos_sec = 0.0;
    next.rate = 0.0;
    next.active_url[0] = '\0';
    /* Preserve next.last_epoch so subsequent normal handoffs on tile_id still work. */
    if (was_active && rx->dispatch_cb) {
        int rc = rx->dispatch_cb(rx->dispatch_ctx, LUME_HANDOFF_OP_STOP, &next);
        if (rc != 0) return rc;
    }
    *existing = next;
    return 0;
}

int lume_handoff_receiver_bind(LumeHandoffReceiver *rx, const char *socket_path) {
    if (!rx || !socket_path || socket_path[0] == '\0') return -EINVAL;

    struct sockaddr_un addr;
    size_t plen = strlen(socket_path);
    if (plen >= sizeof(addr.sun_path) || plen >= sizeof(rx->socket_path)) {
        return -ENAMETOOLONG;
    }

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -errno;
    lume_stream_set_cloexec(fd);

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", socket_path);
    (void)unlink(socket_path);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        int err = errno;
        close(fd);
        return -err;
    }
    if (chmod(socket_path, 0600) != 0) {
        int err = errno;
        close(fd);
        (void)unlink(socket_path);
        return -err;
    }
    if (listen(fd, 8) != 0) {
        int err = errno;
        close(fd);
        (void)unlink(socket_path);
        return -err;
    }

    rx->listen_fd = fd;
    snprintf(rx->socket_path, sizeof(rx->socket_path), "%s", socket_path);
    return 0;
}

static int handle_handoff_line(LumeHandoffReceiver *rx, int cfd, const char *line, size_t len) {
    LumeHandoffCommand cmd;
    int rc = lume_handoff_parse_json(line, len, rx->url_flags, &cmd);
    /* Only a receiver with nothing behind it is "not enabled"; a dispatcher that itself
     * answers -ENOTSUP refused this one command. */
    const bool nothing_behind = rx->dispatch_cb == NULL;
    if (rc == 0) {
        rc = lume_handoff_receiver_apply(rx, &cmd, NULL);
    } else {
        rx->rejected_cmds++;
    }

    char ack[160];
    if (rc == 0) {
        snprintf(ack, sizeof(ack), "{\"v\":1,\"type\":\"ack\",\"ok\":true}\n");
    } else if (rc == -ESTALE) {
        snprintf(ack, sizeof(ack), "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"stale_epoch\"}\n");
    } else if (rc == -EACCES) {
        snprintf(ack, sizeof(ack), "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"forbidden_url\"}\n");
    } else if (rc == -ENOTSUP && nothing_behind) {
        /* Nothing behind this socket can play the URL: say so instead of blaming the payload. */
        snprintf(ack, sizeof(ack), "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"not_enabled\"}\n");
    } else {
        snprintf(ack, sizeof(ack), "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"invalid_payload\"}\n");
    }
    return lume_stream_write_all(cfd, ack, strlen(ack));
}

int lume_handoff_receiver_poll_once(LumeHandoffReceiver *rx, int timeout_ms) {
    if (!rx || rx->listen_fd < 0) return -EINVAL;

    bool have_deadline = (timeout_ms > 0);
    uint64_t deadline = have_deadline ? (lume_stream_mono_ms() + (uint64_t)timeout_ms) : 0u;

    for (;;) {
        struct pollfd pfds[1u + LUME_HANDOFF_MAX_CLIENTS];
        size_t slot_map[1u + LUME_HANDOFF_MAX_CLIENTS];
        nfds_t nfds = 0u;

        /* Poll already-connected persistent clients first (e.g. box/airplay video URL socket). */
        for (size_t i = 0u; i < LUME_HANDOFF_MAX_CLIENTS; i++) {
            if (rx->client_fds[i] >= 0) {
                pfds[nfds].fd = rx->client_fds[i];
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                slot_map[nfds] = i;
                nfds++;
            }
        }
        nfds_t listen_idx = nfds;
        pfds[nfds].fd = rx->listen_fd;
        pfds[nfds].events = POLLIN;
        pfds[nfds].revents = 0;
        slot_map[nfds] = LUME_HANDOFF_MAX_CLIENTS;
        nfds++;

        int rem = timeout_ms;
        if (have_deadline) {
            uint64_t now = lume_stream_mono_ms();
            rem = (now < deadline) ? (int)(deadline - now) : 0;
        }

        int pr;
        do {
            pr = poll(pfds, nfds, rem);
        } while (pr < 0 && errno == EINTR);
        if (pr < 0) return -errno;
        if (pr == 0) return 0;

        bool reaped_eof = false;
        for (nfds_t k = 0u; k < listen_idx; k++) {
            if ((pfds[k].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) == 0) {
                continue;
            }
            size_t slot = slot_map[k];
            int cfd = rx->client_fds[slot];
            char line[LUME_HANDOFF_MAX_LINE_BYTES + 2u];
            ssize_t n = lume_stream_bus_recv_line(cfd, line, sizeof(line), 200);
            if (n > 0) {
                /* Best-effort ACK: a fire-and-forget peer (like box/airplay) may
                 * send a burst of commands and close(fd) before we write the ACK,
                 * leaving subsequent NDJSON lines queued in cfd's recv buffer.
                 * Keep cfd until recv_line observes EOF so no queued commands drop. */
                (void)handle_handoff_line(rx, cfd, line, (size_t)n);
                return 1;
            }
            /* Peer closed cleanly (EOF) or errored: reap fd without consuming a poll_once turn. */
            close(cfd);
            rx->client_fds[slot] = -1;
            reaped_eof = true;
        }

        if ((pfds[listen_idx].revents & POLLIN) != 0) {
            int cfd = accept(rx->listen_fd, NULL, NULL);
            if (cfd < 0) return -errno;
            lume_stream_set_cloexec(cfd);
#if defined(__APPLE__) && defined(SO_NOSIGPIPE)
            int one = 1;
            (void)setsockopt(cfd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
            if (lume_stream_check_peer_uid(cfd) != 0) {
                const char *deny = "{\"v\":1,\"type\":\"ack\",\"ok\":false,\"error_code\":\"unauthorized\"}\n";
                (void)lume_stream_write_all(cfd, deny, strlen(deny));
                close(cfd);
                rx->rejected_cmds++;
                return 1;
            }

            char line[LUME_HANDOFF_MAX_LINE_BYTES + 2u];
            ssize_t n = lume_stream_bus_recv_line(cfd, line, sizeof(line), 1000);
            if (n <= 0) {
                close(cfd);
                return 1;
            }

            (void)handle_handoff_line(rx, cfd, line, (size_t)n);
            bool kept = false;
            for (size_t i = 0u; i < LUME_HANDOFF_MAX_CLIENTS; i++) {
                if (rx->client_fds[i] < 0) {
                    rx->client_fds[i] = cfd;
                    kept = true;
                    break;
                }
            }
            if (!kept) {
                close(cfd);
            }
            return 1;
        }

        if (!reaped_eof || timeout_ms == 0) {
            return 0;
        }
    }
}

void lume_handoff_receiver_close(LumeHandoffReceiver *rx) {
    if (!rx) return;
    for (size_t i = 0u; i < LUME_HANDOFF_MAX_CLIENTS; i++) {
        if (rx->client_fds[i] >= 0) {
            close(rx->client_fds[i]);
            rx->client_fds[i] = -1;
        }
    }
    if (rx->listen_fd >= 0) {
        close(rx->listen_fd);
        rx->listen_fd = -1;
    }
    if (rx->socket_path[0] != '\0') {
        (void)unlink(rx->socket_path);
        rx->socket_path[0] = '\0';
    }
}

int lume_handoff_send_line(const char *socket_path,
                           const char *ndjson_line,
                           char *ack_out,
                           size_t ack_cap) {
    if (!socket_path || !ndjson_line) return -EINVAL;
    int fd = lume_stream_bus_connect_unix(socket_path);
    if (fd < 0) return fd;
    int rc = lume_stream_bus_send_line(fd, ndjson_line, strlen(ndjson_line));
    if (rc != 0) {
        close(fd);
        return rc;
    }
    if (ack_out && ack_cap >= 2u) {
        ssize_t n = lume_stream_bus_recv_line(fd, ack_out, ack_cap, 2000);
        if (n < 0) {
            close(fd);
            return (int)n;
        }
    }
    close(fd);
    return 0;
}
