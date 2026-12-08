/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * LAF1 AF_UNIX ingress: header validation, socket path safety, partial reads,
 * fail-closed rejection, connection replacement and bus delivery.
 * Every file this test creates or removes lives in its own mkdtemp() directory.
 */

#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "lume_audio_laf1.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));      \
            g_failures++;                                                          \
        }                                                                          \
    } while (0)

#define TILE 9001u

static char g_dir[96];

static void put_le16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put_le32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void put_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static void encode(uint8_t *out, uint8_t codec, uint32_t tile, uint32_t frames, uint32_t data_bytes) {
    memset(out, 0, LUME_AUDIO_LAF1_HEADER_SIZE);
    put_le32(out + 0, LUME_AUDIO_LAF1_MAGIC);
    put_le16(out + 4, LUME_AUDIO_LAF1_VERSION);
    out[6] = codec;
    out[7] = 2u;
    put_le32(out + 8, 48000u);
    put_le32(out + 12, tile);
    put_le32(out + 16, frames);
    put_le32(out + 20, data_bytes);
    put_le64(out + 24, 0u);
}

/* Header + constant S16 payload; returns the packet length. */
static size_t s16_packet(uint8_t *out, uint32_t tile, uint32_t frames, int16_t value) {
    uint32_t bytes = frames * 4u;
    encode(out, LUME_AUDIO_CODEC_PCM_S16, tile, frames, bytes);
    for (uint32_t i = 0; i < frames * 2u; i++) {
        put_le16(out + LUME_AUDIO_LAF1_HEADER_SIZE + i * 2u, (uint16_t)value);
    }
    return LUME_AUDIO_LAF1_HEADER_SIZE + bytes;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

static LumeAudioLaf1IngressStats wait_stats(LumeAudioLaf1Ingress *in, uint64_t pushed,
                                            uint64_t rejected, uint64_t accepted) {
    LumeAudioLaf1IngressStats st;
    for (int i = 0; i < 400; i++) {
        lume_audio_laf1_ingress_get_stats(in, &st);
        if (st.packets_pushed >= pushed && st.packets_rejected >= rejected &&
            st.connections_accepted >= accepted) {
            break;
        }
        sleep_ms(5);
    }
    return st;
}

static void make_path(char *out, size_t cap, const char *name) {
    snprintf(out, cap, "%s/%s", g_dir, name);
}

static void set_addr(struct sockaddr_un *addr, const char *path) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;
    snprintf(addr->sun_path, sizeof(addr->sun_path), "%s", path);
}

static int connect_to(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    set_addr(&addr, path);
    if (connect(fd, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static void send_all(int fd, const uint8_t *data, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = send(fd, data + off, len - off, 0);
        if (n < 0 && errno == EINTR) continue;
        CHECK(n > 0, "send to ingress");
        if (n <= 0) return;
        off += (size_t)n;
    }
}

/* True once the peer closed the connection (recv returns 0 or an error). */
static bool peer_closed(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    if (poll(&p, 1, 2000) <= 0) return false;
    uint8_t b;
    return recv(fd, &b, 1, 0) <= 0;
}

static double render_energy(LumeAudioBus *bus, size_t frames) {
    float out[960 * 2];
    double sum = 0.0;
    while (frames > 0u) {
        size_t chunk = frames > 960u ? 960u : frames;
        CHECK(lume_audio_bus_render_f32(bus, out, chunk) == chunk, "render chunk");
        for (size_t i = 0; i < chunk * 2u; i++) {
            CHECK(isfinite(out[i]) && out[i] >= -1.0f && out[i] <= 1.0f, "finite bounded output");
            sum += (double)out[i] * (double)out[i];
        }
        frames -= chunk;
    }
    return sum;
}

static void test_decode_header(void) {
    uint8_t h[LUME_AUDIO_LAF1_HEADER_SIZE];
    LumeAudioLaf1Header out;

    encode(h, LUME_AUDIO_CODEC_PCM_S16, TILE, 352u, 352u * 4u);
    put_le64(h + 24, 0x0102030405060708ull);
    CHECK(lume_audio_laf1_decode_header(h, &out) == LUME_AUDIO_OK, "valid S16 header");
    CHECK(out.tile_id == TILE && out.frames == 352u && out.data_bytes == 1408u &&
              out.pts_us == 0x0102030405060708ull,
          "decoded S16 header fields");

    encode(h, LUME_AUDIO_CODEC_PCM_F32, TILE, LUME_AUDIO_LAF1_MAX_FRAMES,
           LUME_AUDIO_LAF1_MAX_FRAMES * 8u);
    CHECK(lume_audio_laf1_decode_header(h, &out) == LUME_AUDIO_OK, "valid F32 header at the frame limit");

    struct {
        size_t off;
        uint32_t value;
        size_t width;
        const char *what;
    } bad[] = {
        {0, 0x3146414Du, 4, "bad magic"},
        {4, 2u, 2, "version 2"},
        {6, LUME_AUDIO_CODEC_OPUS, 1, "OPUS codec"},
        {6, 0u, 1, "codec 0"},
        {7, 1u, 1, "mono"},
        {8, 44100u, 4, "44.1 kHz"},
        {12, 0u, 4, "tile 0"},
        {16, 0u, 4, "zero frames"},
        {16, LUME_AUDIO_LAF1_MAX_FRAMES + 1u, 4, "too many frames"},
        {20, 352u * 4u + 1u, 4, "data_bytes mismatch"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        encode(h, LUME_AUDIO_CODEC_PCM_S16, TILE, 352u, 352u * 4u);
        if (bad[i].width == 1) h[bad[i].off] = (uint8_t)bad[i].value;
        else if (bad[i].width == 2) put_le16(h + bad[i].off, (uint16_t)bad[i].value);
        else put_le32(h + bad[i].off, bad[i].value);
        CHECK(lume_audio_laf1_decode_header(h, &out) == LUME_AUDIO_ERR_INVALID, bad[i].what);
    }
    CHECK(lume_audio_laf1_decode_header(NULL, &out) == LUME_AUDIO_ERR_INVALID, "NULL input");
    CHECK(lume_audio_laf1_decode_header(h, NULL) == LUME_AUDIO_ERR_INVALID, "NULL output");
}

static void test_create_arguments_and_path_safety(LumeAudioBus *bus) {
    LumeAudioLaf1Ingress *in = (LumeAudioLaf1Ingress *)0x1;
    char path[160];
    make_path(path, sizeof(path), "a.sock");

    CHECK(lume_audio_laf1_ingress_create(NULL, path, TILE, &in) == LUME_AUDIO_ERR_INVALID && in == NULL,
          "NULL bus refused");
    CHECK(lume_audio_laf1_ingress_create(bus, path, 0u, &in) == LUME_AUDIO_ERR_INVALID, "tile 0 refused");
    CHECK(lume_audio_laf1_ingress_create(bus, "", TILE, &in) == LUME_AUDIO_ERR_INVALID, "empty path refused");
    char longp[300];
    memset(longp, 'x', sizeof(longp) - 1u);
    longp[0] = '/';
    longp[sizeof(longp) - 1u] = '\0';
    CHECK(lume_audio_laf1_ingress_create(bus, longp, TILE, &in) == LUME_AUDIO_ERR_INVALID,
          "path longer than sun_path refused");

    /* A regular file at the path is never removed. */
    char file[160];
    make_path(file, sizeof(file), "regular");
    int fd = open(file, O_CREAT | O_WRONLY | O_TRUNC, 0600);
    CHECK(fd >= 0, "create regular file");
    if (fd >= 0) close(fd);
    CHECK(lume_audio_laf1_ingress_create(bus, file, TILE, &in) == LUME_AUDIO_ERR_EXISTS && in == NULL,
          "regular file at path refused");
    struct stat st;
    CHECK(lstat(file, &st) == 0 && S_ISREG(st.st_mode), "regular file left in place");
    (void)unlink(file);

    /* A stale socket (left by a killed process) is replaced; the new one is 0600. */
    int stale = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr;
    set_addr(&addr, path);
    CHECK(stale >= 0 && bind(stale, (const struct sockaddr *)&addr, (socklen_t)sizeof(addr)) == 0,
          "bind stale socket");
    if (stale >= 0) close(stale);
    CHECK(lume_audio_laf1_ingress_create(bus, path, TILE, &in) == LUME_AUDIO_OK && in != NULL,
          "stale socket replaced");
    CHECK(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600,
          "socket is owner-only (0600)");
    lume_audio_laf1_ingress_destroy(in);
    CHECK(lstat(path, &st) != 0 && errno == ENOENT, "destroy removes the socket path");
    lume_audio_laf1_ingress_destroy(NULL);
}

static void test_delivery_partial_reads_and_rejection(LumeAudioBus *bus) {
    char path[160];
    make_path(path, sizeof(path), "b.sock");
    LumeAudioLaf1Ingress *in = NULL;
    CHECK(lume_audio_laf1_ingress_create(bus, path, TILE, &in) == LUME_AUDIO_OK, "create ingress");
    if (in == NULL) return;

    LumeAudioTileStats before;
    CHECK(lume_audio_bus_get_tile_stats(bus, TILE, &before) == LUME_AUDIO_OK, "tile stats before");

    static uint8_t pkt[LUME_AUDIO_LAF1_HEADER_SIZE + 480u * 4u];
    size_t len = s16_packet(pkt, TILE, 480u, 16384);
    int fd = connect_to(path);
    CHECK(fd >= 0, "connect");
    /* Three packets, each split across the header and the payload. */
    for (int i = 0; i < 3; i++) {
        send_all(fd, pkt, 7u);
        sleep_ms(2);
        send_all(fd, pkt + 7u, LUME_AUDIO_LAF1_HEADER_SIZE - 7u + 100u);
        sleep_ms(2);
        send_all(fd, pkt + LUME_AUDIO_LAF1_HEADER_SIZE + 100u, len - LUME_AUDIO_LAF1_HEADER_SIZE - 100u);
    }
    LumeAudioLaf1IngressStats st = wait_stats(in, 3u, 0u, 1u);
    CHECK(st.connections_accepted == 1u && st.packets_pushed == 3u && st.frames_pushed == 1440u &&
              st.frames_dropped == 0u && st.packets_rejected == 0u,
          "three split packets delivered");
    LumeAudioTileStats after;
    CHECK(lume_audio_bus_get_tile_stats(bus, TILE, &after) == LUME_AUDIO_OK &&
              after.pushed_frames - before.pushed_frames == 1440u,
          "bus received every frame");
    CHECK(render_energy(bus, 1440u) > 1.0, "focused AirPlay tile is audible");

    /* A packet for another tile closes the connection; nothing reaches the bus. */
    len = s16_packet(pkt, TILE + 1u, 480u, 16384);
    send_all(fd, pkt, len);
    st = wait_stats(in, 3u, 1u, 1u);
    CHECK(st.packets_rejected == 1u && st.packets_pushed == 3u, "foreign tile rejected");
    CHECK(peer_closed(fd), "foreign tile closes the connection");
    close(fd);

    /* Garbage closes it too; a fresh connection works again afterwards. */
    fd = connect_to(path);
    uint8_t junk[LUME_AUDIO_LAF1_HEADER_SIZE];
    memset(junk, 0xA5, sizeof(junk));
    send_all(fd, junk, sizeof(junk));
    st = wait_stats(in, 3u, 2u, 2u);
    CHECK(st.packets_rejected == 2u, "bad header rejected");
    CHECK(peer_closed(fd), "bad header closes the connection");
    close(fd);

    fd = connect_to(path);
    static uint8_t fpkt[LUME_AUDIO_LAF1_HEADER_SIZE + 240u * 8u];
    encode(fpkt, LUME_AUDIO_CODEC_PCM_F32, TILE, 240u, 240u * 8u);
    for (uint32_t i = 0; i < 480u; i++) {
        float v = 0.25f;
        memcpy(fpkt + LUME_AUDIO_LAF1_HEADER_SIZE + i * 4u, &v, sizeof(v));
    }
    send_all(fd, fpkt, sizeof(fpkt));
    st = wait_stats(in, 4u, 2u, 3u);
    CHECK(st.packets_pushed == 4u && st.frames_pushed == 1680u, "F32 packet delivered after reconnect");
    close(fd);

    lume_audio_laf1_ingress_destroy(in);
}

static void test_newest_connection_wins(LumeAudioBus *bus) {
    char path[160];
    make_path(path, sizeof(path), "c.sock");
    LumeAudioLaf1Ingress *in = NULL;
    CHECK(lume_audio_laf1_ingress_create(bus, path, TILE, &in) == LUME_AUDIO_OK, "create ingress");
    if (in == NULL) return;

    int old_fd = connect_to(path);
    (void)wait_stats(in, 0u, 0u, 1u);
    int new_fd = connect_to(path);
    LumeAudioLaf1IngressStats st = wait_stats(in, 0u, 0u, 2u);
    CHECK(st.connections_accepted == 2u, "second connection accepted");
    CHECK(peer_closed(old_fd), "older connection replaced");

    static uint8_t pkt[LUME_AUDIO_LAF1_HEADER_SIZE + 352u * 4u];
    size_t len = s16_packet(pkt, TILE, 352u, 1000);
    send_all(new_fd, pkt, len);
    st = wait_stats(in, 1u, 0u, 2u);
    CHECK(st.packets_pushed == 1u, "newest connection delivers");
    close(old_fd);
    close(new_fd);
    lume_audio_laf1_ingress_destroy(in);
}

static void test_unattached_tile_drops_without_closing(LumeAudioBus *bus) {
    char path[160];
    make_path(path, sizeof(path), "d.sock");
    LumeAudioLaf1Ingress *in = NULL;
    CHECK(lume_audio_laf1_ingress_create(bus, path, 77u, &in) == LUME_AUDIO_OK, "create ingress for tile 77");
    if (in == NULL) return;

    static uint8_t pkt[LUME_AUDIO_LAF1_HEADER_SIZE + 100u * 4u];
    size_t len = s16_packet(pkt, 77u, 100u, 1);
    int fd = connect_to(path);
    send_all(fd, pkt, len);
    send_all(fd, pkt, len);
    LumeAudioLaf1IngressStats st;
    for (int i = 0; i < 400; i++) {
        lume_audio_laf1_ingress_get_stats(in, &st);
        if (st.frames_dropped >= 200u) break;
        sleep_ms(5);
    }
    CHECK(st.frames_dropped == 200u && st.packets_pushed == 0u && st.packets_rejected == 0u,
          "frames for an unattached tile are dropped, connection kept");
    close(fd);
    lume_audio_laf1_ingress_destroy(in);
}

static void test_dual_start_refused_and_inode_scoped_cleanup(LumeAudioBus *bus) {
    char path[160];
    make_path(path, sizeof(path), "dual.sock");
    LumeAudioLaf1Ingress *first = NULL;
    LumeAudioLaf1Ingress *second = NULL;
    CHECK(lume_audio_laf1_ingress_create(bus, path, TILE, &first) == LUME_AUDIO_OK && first != NULL,
          "create first ingress");
    if (first == NULL) return;

    /* Connect an ACTIVE streaming sender BEFORE the overlapping second start. */
    int fd = connect_to(path);
    CHECK(fd >= 0, "active sender connects to first ingress");
    static uint8_t pkt[LUME_AUDIO_LAF1_HEADER_SIZE + 240u * 4u];
    size_t len = s16_packet(pkt, TILE, 240u, 8000);
    if (fd >= 0) {
        send_all(fd, pkt, len);
        LumeAudioLaf1IngressStats st = wait_stats(first, 1u, 0u, 1u);
        CHECK(st.packets_pushed == 1u && st.connections_accepted == 1u,
              "active sender delivers packet 1 before dual-start attempt");
    }

    /* Overlapping second start on same path must refuse via ownership lock WITHOUT probing/kicking
     * the live sender. */
    CHECK(lume_audio_laf1_ingress_create(bus, path, TILE, &second) == LUME_AUDIO_ERR_EXISTS &&
              second == NULL,
          "second ingress on active listener refused with EEXIST");

    /* Original active sender MUST remain connected (connections_accepted still 1, not kicked!). */
    if (fd >= 0) {
        send_all(fd, pkt, len);
        LumeAudioLaf1IngressStats st = wait_stats(first, 2u, 0u, 1u);
        CHECK(st.packets_pushed == 2u && st.connections_accepted == 1u,
              "active sender keeps streaming uninterrupted after refused second start");
        close(fd);
    }

    /* If both socket and lockfile are moved aside externally, destroying `first` must NOT unlink
     * the replacement's new socket or lockfile inodes. */
    char backup[160], lock_path[176], lock_backup[176];
    make_path(backup, sizeof(backup), "dual-old.sock");
    snprintf(lock_path, sizeof(lock_path), "%s.lock", path);
    snprintf(lock_backup, sizeof(lock_backup), "%s.lock", backup);
    CHECK(rename(path, backup) == 0, "move first socket path aside to simulate external replacement");
    CHECK(rename(lock_path, lock_backup) == 0, "move first lock path aside to simulate external replacement");
    LumeAudioLaf1Ingress *replacement = NULL;
    CHECK(lume_audio_laf1_ingress_create(bus, path, TILE, &replacement) == LUME_AUDIO_OK &&
              replacement != NULL,
          "create replacement ingress at original path");
    struct stat rep_before;
    CHECK(lstat(path, &rep_before) == 0 && S_ISSOCK(rep_before.st_mode), "replacement socket exists");

    lume_audio_laf1_ingress_destroy(first);
    (void)unlink(backup);
    (void)unlink(lock_backup);

    struct stat rep_after;
    CHECK(lstat(path, &rep_after) == 0 && rep_after.st_dev == rep_before.st_dev &&
              rep_after.st_ino == rep_before.st_ino,
          "destroying old ingress did not unlink replacement socket inode");
    int fd2 = connect_to(path);
    CHECK(fd2 >= 0, "sender still connects to replacement ingress after old destroy");
    if (fd2 >= 0) close(fd2);

    lume_audio_laf1_ingress_destroy(replacement);
    struct stat gone;
    CHECK(lstat(path, &gone) != 0 && errno == ENOENT, "destroying replacement removes its own socket");
    CHECK(lstat(lock_path, &gone) != 0 && errno == ENOENT, "destroying replacement removes its own lockfile");
}

static void test_disconnect_and_switch_flush_queued_pcm(LumeAudioBus *bus) {
    char path[160];
    make_path(path, sizeof(path), "flush.sock");
    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_MIX_ALL, 0u) == LUME_AUDIO_OK, "set mix_all");
    LumeAudioLaf1Ingress *in = NULL;
    CHECK(lume_audio_laf1_ingress_create(bus, path, TILE, &in) == LUME_AUDIO_OK && in != NULL,
          "create flush ingress");
    if (in == NULL) return;

    /* 1. Producer pushes loud audio then disconnects (revoked session): queued PCM must be discarded. */
    int fd1 = connect_to(path);
    CHECK(fd1 >= 0, "connect session 1");
    static uint8_t loud[LUME_AUDIO_LAF1_HEADER_SIZE + 480u * 4u];
    size_t len = s16_packet(loud, TILE, 480u, 20000);
    for (int i = 0; i < 4; i++) send_all(fd1, loud, len);
    LumeAudioLaf1IngressStats st = wait_stats(in, 4u, 0u, 1u);
    CHECK(st.packets_pushed == 4u, "session 1 queued 4 packets");
    LumeAudioTileStats ts;
    CHECK(lume_audio_bus_get_tile_stats(bus, TILE, &ts) == LUME_AUDIO_OK && ts.buffered_frames >= 1920u,
          "session 1 frames buffered before disconnect");
    close(fd1);
    for (int i = 0; i < 400; i++) {
        if (lume_audio_bus_get_tile_stats(bus, TILE, &ts) == LUME_AUDIO_OK && ts.buffered_frames == 0u) {
            break;
        }
        sleep_ms(5);
    }
    CHECK(ts.buffered_frames == 0u, "disconnect flushed queued PCM from tile ring");
    /* Drain brief de-click tail (64 frames) then confirm zero revoked PCM remains in mix_all. */
    (void)render_energy(bus, 128u);
    CHECK(render_energy(bus, 1920u) == 0.0, "mix_all outputs silence after session disconnect");

    /* 2. Session switch (new connection replaces old): old queued PCM discarded before new session plays. */
    int fd2 = connect_to(path);
    CHECK(fd2 >= 0, "connect session 2");
    for (int i = 0; i < 4; i++) send_all(fd2, loud, len);
    st = wait_stats(in, 8u, 0u, 2u);
    CHECK(st.packets_pushed == 8u, "session 2 queued 4 packets");
    int fd3 = connect_to(path);
    CHECK(fd3 >= 0, "connect session 3 replacing session 2");
    st = wait_stats(in, 8u, 0u, 3u);
    CHECK(st.connections_accepted == 3u, "session 3 accepted");
    CHECK(peer_closed(fd2), "session 2 closed on switch");
    CHECK(lume_audio_bus_get_tile_stats(bus, TILE, &ts) == LUME_AUDIO_OK && ts.buffered_frames == 0u,
          "session switch flushed old queued PCM");
    (void)render_energy(bus, 128u);
    CHECK(render_energy(bus, 1920u) == 0.0, "no old-session PCM leaks after session switch");
    close(fd2);
    close(fd3);

    CHECK(lume_audio_bus_set_route(bus, LUME_AUDIO_ROUTE_FOCUS, 0u) == LUME_AUDIO_OK, "restore focus");
    lume_audio_laf1_ingress_destroy(in);
}

int main(void) {
    const char *tmp = getenv("TMPDIR");
    /* sun_path is 104 bytes on macOS: fall back to /tmp when TMPDIR is long. */
    if (tmp == NULL || tmp[0] == '\0' || strlen(tmp) > 48u) tmp = "/tmp";
    snprintf(g_dir, sizeof(g_dir), "%s/lume-laf1-XXXXXX", tmp);
    if (mkdtemp(g_dir) == NULL) {
        perror("mkdtemp");
        return 1;
    }

    LumeAudioBus *bus = NULL;
    if (lume_audio_bus_create(NULL, &bus) != LUME_AUDIO_OK) {
        fprintf(stderr, "bus create failed\n");
        return 1;
    }
    CHECK(lume_audio_bus_attach_tile(bus, TILE) == LUME_AUDIO_OK, "attach AirPlay tile");
    CHECK(lume_audio_bus_set_focused_tile(bus, TILE) == LUME_AUDIO_OK, "focus AirPlay tile");

    test_decode_header();
    test_create_arguments_and_path_safety(bus);
    test_delivery_partial_reads_and_rejection(bus);
    test_newest_connection_wins(bus);
    test_unattached_tile_drops_without_closing(bus);
    test_dual_start_refused_and_inode_scoped_cleanup(bus);
    test_disconnect_and_switch_flush_queued_pcm(bus);

    lume_audio_bus_destroy(bus);
    if (rmdir(g_dir) != 0) {
        perror("rmdir test dir (left behind)");
        g_failures++;
    }
    if (g_failures != 0) {
        fprintf(stderr, "test_audio_laf1_ingress: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_audio_laf1_ingress: all checks passed\n");
    return 0;
}
