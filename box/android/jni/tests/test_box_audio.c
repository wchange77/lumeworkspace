/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Host test for box_audio_jni.c: the AirPlay LAF1 socket reaches AAudio through
 * box/audio (fake AAudio harness), follows focus and audio.route, survives an
 * output-device loss, and cleans up. Files live only in this test's mkdtemp().
 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "../box_audio_jni.c"

#include "box_audio_env.h"
#include "fake_aaudio.h"

#include <math.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int failures;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, (msg));  \
            failures++;                                                        \
        }                                                                      \
    } while (0)

enum { TILE = 9001, PACKET_FRAMES = 480 };

/* ---- LAF1 producer playing the AirPlay receiver's part. ---- */
static void put_le(uint8_t* p, uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static int connect_to(const char* path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof addr);
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof addr.sun_path, "%s", path);
    if (fd >= 0 && connect(fd, (const struct sockaddr*)&addr, (socklen_t)sizeof addr) != 0) {
        close(fd);
        fd = -1;
    }
    return fd;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

/* Sends `count` S16 packets of a constant tone and waits until the ingress pushed them. */
static void send_tone(jlong handle, int fd, int count) {
    jlong before[STAT_FIELDS] = {0};
    CHECK(stats(handle, before) == LUME_AUDIO_OK, "stats before tone");
    static uint8_t pkt[LUME_AUDIO_LAF1_HEADER_SIZE + PACKET_FRAMES * 4];
    put_le(pkt + 0, LUME_AUDIO_LAF1_MAGIC, 4);
    put_le(pkt + 4, LUME_AUDIO_LAF1_VERSION, 2);
    pkt[6] = LUME_AUDIO_CODEC_PCM_S16;
    pkt[7] = 2;
    put_le(pkt + 8, 48000, 4);
    put_le(pkt + 12, TILE, 4);
    put_le(pkt + 16, PACKET_FRAMES, 4);
    put_le(pkt + 20, PACKET_FRAMES * 4, 4);
    put_le(pkt + 24, 0, 8);
    for (int i = 0; i < PACKET_FRAMES * 2; i++) put_le(pkt + LUME_AUDIO_LAF1_HEADER_SIZE + i * 2, 12000, 2);
    for (int i = 0; i < count; i++) {
        CHECK(send(fd, pkt, sizeof pkt, 0) == (ssize_t)sizeof pkt, "send LAF1 packet");
    }
    jlong now[STAT_FIELDS] = {0};
    for (int i = 0; i < 400; i++) {
        stats(handle, now);
        if (now[STAT_PACKETS] >= before[STAT_PACKETS] + count) break;
        sleep_ms(5);
    }
    CHECK(now[STAT_PACKETS] == before[STAT_PACKETS] + count, "tone reached the bus");
}

/* Pumps the fake AAudio data callback; returns the peak of the last 480 frames. */
static float pump_tail_peak(int32_t frames) {
    static float out[4800 * 2];
    CHECK(frames <= 4800, "pump size");
    CHECK(fake_aaudio_pump_f32(frames, out) == 0, "AAudio data callback ran");
    float peak = 0.0f;
    for (int32_t i = (frames - 480) * 2; i < frames * 2; i++) {
        CHECK(isfinite(out[i]) && fabsf(out[i]) <= 1.0f, "finite bounded output");
        if (fabsf(out[i]) > peak) peak = fabsf(out[i]);
    }
    return peak;
}

static jlong wait_restarts(jlong handle, jlong want) {
    jlong now[STAT_FIELDS] = {0};
    for (int i = 0; i < 600; i++) {
        stats(handle, now);
        if (now[STAT_RESTARTS] >= want) break;
        sleep_ms(5);
    }
    return now[STAT_RESTARTS];
}

static void test_bad_arguments(const char* path) {
    char long_path[200];
    memset(long_path, 'x', sizeof long_path - 1);
    long_path[0] = '/';
    long_path[sizeof long_path - 1] = '\0';
    CHECK(JNI_AUDIO(nativeAudioStart)(env, NULL, NULL, TILE) == LUME_AUDIO_ERR_INVALID, "null path");
    CHECK(start_audio(path, 0) == LUME_AUDIO_ERR_INVALID, "tile 0");
    CHECK(start_audio("", TILE) == LUME_AUDIO_ERR_INVALID, "empty path");
    CHECK(start_audio(long_path, TILE) == LUME_AUDIO_ERR_INVALID, "path too long");
    char nul_path[] = "/tmp/a\0b";
    FakeArray bytes = {(jsize)(sizeof nul_path - 1), nul_path};
    CHECK(JNI_AUDIO(nativeAudioStart)(env, NULL, (jbyteArray)(void*)&bytes, TILE) == LUME_AUDIO_ERR_INVALID,
          "embedded NUL");
    CHECK(JNI_AUDIO(nativeAudioStop)(env, NULL, 0) == LUME_AUDIO_ERR_INVALID, "stop handle 0");
    CHECK(JNI_AUDIO(nativeAudioFocus)(env, NULL, 0, TILE) == LUME_AUDIO_ERR_INVALID, "focus handle 0");
    CHECK(JNI_AUDIO(nativeAudioRoute)(env, NULL, 0, 0, 0) == LUME_AUDIO_ERR_INVALID, "route handle 0");

    /* No output device: start fails cleanly and leaves no socket behind. */
    fake_aaudio_reset();
    fake_aaudio_fail_next_open(AAUDIO_ERROR_NO_SERVICE);
    CHECK(start_audio(path, TILE) < 0, "start fails without AAudio");
    struct stat st;
    CHECK(lstat(path, &st) != 0 && errno == ENOENT, "no socket after failed start");
    FakeAAudioStats fs;
    fake_aaudio_get_stats(&fs);
    /* AAudio waitForStateChange timeout / non-STARTED state must fail start and leave no socket. */
    fake_aaudio_reset();
    fake_aaudio_fail_next_start_wait(AAUDIO_ERROR_TIMEOUT, AAUDIO_STREAM_STATE_STARTING);
    CHECK(start_audio(path, TILE) == -ETIMEDOUT, "start fails when AAudio never reaches STARTED");
    CHECK(lstat(path, &st) != 0 && errno == ENOENT, "no socket created when AAudio start times out");
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == 0 && fs.builders_live == 0, "no AAudio leak after start timeout");
}

/* Handles stay positive (never a tagged heap pointer) and die with stop(). */
static void test_handles(const char* dir) {
    fake_aaudio_reset();
    char paths[AUDIO_SLOTS + 1][128];
    jlong handles[AUDIO_SLOTS + 1];
    for (int i = 0; i <= AUDIO_SLOTS; i++) snprintf(paths[i], sizeof paths[i], "%s/h%d.sock", dir, i);
    for (int i = 0; i < AUDIO_SLOTS; i++) {
        handles[i] = start_audio(paths[i], TILE);
        CHECK(handles[i] > 0, "handle is positive");
        for (int j = 0; j < i; j++) CHECK(handles[i] != handles[j], "handles differ");
    }
    CHECK(start_audio(paths[AUDIO_SLOTS], TILE) == LUME_AUDIO_ERR_FULL, "no free slot refused");
    struct stat st;
    CHECK(lstat(paths[AUDIO_SLOTS], &st) != 0 && errno == ENOENT, "no socket for the refused start");
    FakeAAudioStats fs;
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == AUDIO_SLOTS, "refused start closed its stream");

    jlong forged = handles[0] + 256; /* same slot, next generation */
    jlong out[STAT_FIELDS];
    CHECK(JNI_AUDIO(nativeAudioFocus)(env, NULL, forged, TILE) == LUME_AUDIO_ERR_INVALID, "wrong generation");
    CHECK(JNI_AUDIO(nativeAudioFocus)(env, NULL, (jlong)0xb400007206000001ull, TILE) == LUME_AUDIO_ERR_INVALID,
          "negative (tagged-pointer-like) handle");
    CHECK(JNI_AUDIO(nativeAudioStop)(env, NULL, handles[0]) == LUME_AUDIO_OK, "stop");
    CHECK(JNI_AUDIO(nativeAudioStop)(env, NULL, handles[0]) == LUME_AUDIO_ERR_INVALID, "second stop refused");
    CHECK(JNI_AUDIO(nativeAudioRoute)(env, NULL, handles[0], 1, 0) == LUME_AUDIO_ERR_INVALID, "stale route");
    CHECK(JNI_AUDIO(nativeAudioFocus)(env, NULL, handles[0], TILE) == LUME_AUDIO_ERR_INVALID, "stale focus");
    CHECK(stats(handles[0], out) == LUME_AUDIO_ERR_INVALID, "stale stats");
    jlong again = start_audio(paths[0], TILE);
    CHECK(again > 0 && again != handles[0] && (again & 255) == (handles[0] & 255), "slot reused, handle not");
    CHECK(JNI_AUDIO(nativeAudioFocus)(env, NULL, handles[0], TILE) == LUME_AUDIO_ERR_INVALID,
          "old handle stays dead after its slot is reused");
    handles[0] = again;
    for (int i = 0; i < AUDIO_SLOTS; i++) {
        CHECK(JNI_AUDIO(nativeAudioStop)(env, NULL, handles[i]) == LUME_AUDIO_OK, "stop all");
    }
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == 0 && fs.bad_calls == 0, "every stream closed");
}

static void test_airplay_audio_plays(const char* path) {
    fake_aaudio_reset();
    jlong handle = start_audio(path, TILE);
    CHECK(handle > 0, "start");
    if (handle <= 0) return;

    FakeAAudioStats fs;
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == 1 && fs.starts_total == 1, "one AAudio stream playing");
    CHECK(fs.last_sample_rate == 48000 && fs.last_channel_count == 2 &&
              fs.last_format == AAUDIO_FORMAT_PCM_FLOAT &&
              fs.last_performance_mode == AAUDIO_PERFORMANCE_MODE_LOW_LATENCY &&
              fs.last_usage == AAUDIO_USAGE_MEDIA,
          "48 kHz stereo float low-latency media stream");
    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode) && (st.st_mode & 0777) == 0600,
          "owner-only AirPlay audio socket");

    int fd = connect_to(path);
    CHECK(fd >= 0, "AirPlay receiver connects");

    /* Focus mode with nothing focused is silence. */
    send_tone(handle, fd, 5);
    CHECK(pump_tail_peak(2400) == 0.0f, "silent while no tile is focused");

    /* Focusing the AirPlay tile makes it audible. */
    CHECK(JNI_AUDIO(nativeAudioFocus)(env, NULL, handle, TILE) == LUME_AUDIO_OK, "focus AirPlay");
    send_tone(handle, fd, 10);
    CHECK(pump_tail_peak(4800) > 0.2f, "focused AirPlay tile is audible");

    /* Focus elsewhere fades it out; lock brings it back regardless of focus. */
    CHECK(JNI_AUDIO(nativeAudioFocus)(env, NULL, handle, TILE + 1) == LUME_AUDIO_OK, "focus another tile");
    send_tone(handle, fd, 10);
    CHECK(pump_tail_peak(4800) == 0.0f, "unfocused AirPlay tile fades to silence");
    CHECK(JNI_AUDIO(nativeAudioRoute)(env, NULL, handle, LUME_AUDIO_ROUTE_LOCK, TILE) == LUME_AUDIO_OK,
          "lock to AirPlay");
    send_tone(handle, fd, 10);
    CHECK(pump_tail_peak(4800) > 0.2f, "locked AirPlay tile is audible while unfocused");
    CHECK(JNI_AUDIO(nativeAudioRoute)(env, NULL, handle, LUME_AUDIO_ROUTE_LOCK, 0) == LUME_AUDIO_ERR_INVALID,
          "lock without a tile refused");
    CHECK(JNI_AUDIO(nativeAudioRoute)(env, NULL, handle, 3, 0) == LUME_AUDIO_ERR_INVALID, "unknown mode refused");
    CHECK(JNI_AUDIO(nativeAudioRoute)(env, NULL, handle, LUME_AUDIO_ROUTE_MIX_ALL, 0) == LUME_AUDIO_OK, "mix all");
    send_tone(handle, fd, 10);
    CHECK(pump_tail_peak(4800) > 0.2f, "mix_all plays AirPlay");

    /* Output device lost (AAudio error callback): the watchdog reopens and plays again. */
    on_disconnect(audio_of(handle), LUME_AUDIO_ERR_DISCONNECTED);
    CHECK(wait_restarts(handle, 1) == 1, "watchdog reopened the stream");
    fake_aaudio_get_stats(&fs);
    CHECK(fs.opens_total == 2 && fs.streams_live == 1 && fs.starts_total == 2, "new stream started");
    send_tone(handle, fd, 10);
    CHECK(pump_tail_peak(4800) > 0.2f, "audible after reconnect");

    /* Device still missing on the first reopen: retried a second later. */
    fake_aaudio_fail_next_open(AAUDIO_ERROR_NO_SERVICE);
    on_disconnect(audio_of(handle), LUME_AUDIO_ERR_DISCONNECTED);
    CHECK(wait_restarts(handle, 2) == 2, "watchdog retried after a failed reopen");
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == 1 && fs.starts_total == 3, "stream playing after the retry");
    send_tone(handle, fd, 10);
    CHECK(pump_tail_peak(4800) > 0.2f, "audible after the retry");

    /* First reopen's start wait times out: must NOT count as a restart until retry reaches STARTED. */
    fake_aaudio_fail_next_start_wait(AAUDIO_ERROR_TIMEOUT, AAUDIO_STREAM_STATE_STARTING);
    on_disconnect(audio_of(handle), LUME_AUDIO_ERR_DISCONNECTED);
    CHECK(wait_restarts(handle, 3) == 3, "watchdog retried after start timeout and recorded 1 restart");
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == 1 && fs.starts_total == 5, "timed-out start plus clean retry both attempted");
    send_tone(handle, fd, 10);
    CHECK(pump_tail_peak(4800) > 0.2f, "audible after start-timeout retry");

    jlong st_out[STAT_FIELDS] = {0};
    CHECK(stats(handle, st_out) == LUME_AUDIO_OK, "stats");
    CHECK(st_out[STAT_CONNECTIONS] == 1 && st_out[STAT_PACKETS] == 75 && st_out[STAT_PACKETS_REJECTED] == 0 &&
              st_out[STAT_FRAMES_PUSHED] == 75 * PACKET_FRAMES && st_out[STAT_FRAMES_DROPPED] == 0 &&
              st_out[STAT_BACKEND_STATE] == LUME_AUDIO_BACKEND_RUNNING && st_out[STAT_FRAMES_RENDERED] > 0,
          "stats report the AirPlay path");
    jlong short_out[2];
    FakeArray wrong = {2, short_out};
    CHECK(JNI_AUDIO(nativeAudioStats)(env, NULL, handle, (jlongArray)(void*)&wrong) == LUME_AUDIO_ERR_INVALID,
          "stats array of the wrong size refused");

    close(fd);
    CHECK(JNI_AUDIO(nativeAudioStop)(env, NULL, handle) == LUME_AUDIO_OK, "stop");
    CHECK(lstat(path, &st) != 0 && errno == ENOENT, "stop removes the socket");
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == 0 && fs.builders_live == 0 && fs.bad_calls == 0, "AAudio closed cleanly");
}

static void test_dual_start_same_path_and_disconnect_flush(const char* path) {
    fake_aaudio_reset();
    jlong handle = start_audio(path, TILE);
    CHECK(handle > 0, "start first instance on path");
    if (handle <= 0) return;

    /* Overlapping start on the same socket path must fail closed and leave the live listener intact. */
    CHECK(start_audio(path, TILE) == LUME_AUDIO_ERR_EXISTS, "dual start on same socket path refused");

    struct stat st;
    CHECK(lstat(path, &st) == 0 && S_ISSOCK(st.st_mode), "original socket preserved after refused dual start");
    int fd = connect_to(path);
    CHECK(fd >= 0, "producer connects to original listener after refused dual start");
    if (fd >= 0) {
        CHECK(JNI_AUDIO(nativeAudioRoute)(env, NULL, handle, LUME_AUDIO_ROUTE_MIX_ALL, 0) == LUME_AUDIO_OK,
              "set mix_all");
        send_tone(handle, fd, 4);
        /* Closing producer (simulating revoked session) must flush queued PCM from the bus. */
        close(fd);
        LumeAudioTileStats ts = {0};
        for (int i = 0; i < 400; i++) {
            if (lume_audio_bus_get_tile_stats(audio_of(handle)->bus, TILE, &ts) == LUME_AUDIO_OK &&
                ts.buffered_frames == 0u) {
                break;
            }
            sleep_ms(5);
        }
        CHECK(ts.buffered_frames == 0u, "disconnect flushed queued PCM from JNI audio bus");
    }

    CHECK(JNI_AUDIO(nativeAudioStop)(env, NULL, handle) == LUME_AUDIO_OK, "stop first instance");
    CHECK(lstat(path, &st) != 0 && errno == ENOENT, "stop unlinks socket");
    FakeAAudioStats fs;
    fake_aaudio_get_stats(&fs);
    CHECK(fs.streams_live == 0 && fs.builders_live == 0 && fs.bad_calls == 0, "clean dual-start teardown");
}

int main(void) {
    const char* tmp = getenv("TMPDIR");
    if (tmp == NULL || tmp[0] == '\0' || strlen(tmp) > 48) tmp = "/tmp"; /* sun_path is 104 bytes on macOS */
    char dir[96];
    snprintf(dir, sizeof dir, "%s/lume-boxaudio-XXXXXX", tmp);
    if (mkdtemp(dir) == NULL) {
        perror("mkdtemp");
        return 1;
    }
    char path[128];
    snprintf(path, sizeof path, "%s/airplay.sock", dir);

    test_bad_arguments(path);
    test_handles(dir);
    test_airplay_audio_plays(path);
    test_dual_start_same_path_and_disconnect_flush(path);

    if (rmdir(dir) != 0) {
        perror("rmdir test dir (left behind)");
        failures++;
    }
    if (failures != 0) {
        fprintf(stderr, "test_box_audio: %d failure(s)\n", failures);
        return 1;
    }
    puts("test_box_audio: all checks passed");
    return 0;
}
