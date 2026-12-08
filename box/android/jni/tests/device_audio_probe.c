/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * On-device check of the APK's audio path, run from adb by run_device_audio.sh:
 * the same box_audio_jni.c engine the app loads (box/audio mixer, real AAudio
 * output, LAF1 socket), fed in real time by the AirPlay receiver's own audio
 * module (airplay_audio.c: RAOP PCM -> 48 kHz -> LAF1) with the play times an
 * iPhone would give. It plays a quiet 440 Hz tone on the box's media output.
 *
 * Usage: device_audio_probe DIR   (DIR must exist; the socket is DIR/airplay.sock)
 * Exit status 0 when the chain works: AAudio 48 kHz stereo opens, every packet
 * reaches the mixer, AAudio pulls in real time, stop removes the socket and a
 * second start plays again. Timing is measured, not judged: each case stamps
 * packets to play `offset_ms` after sending and prints the mixer's skew
 * (output present time minus the packet's play time: > 0 late, < 0 early),
 * its resyncs (hold or drop beyond +-250 ms) and how much it queued.
 */
#include "../box_audio_jni.c"
#include "box_audio_env.h"

#include "airplay_audio.h"

#include <math.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum { TILE = 9001, RAOP_FRAMES = 352, RAOP_RATE = 44100 };

static int failures;

static void fail(const char* what) {
    printf("FAIL %s\n", what);
    failures++;
}

static uint64_t clock_ns(clockid_t id) {
    struct timespec ts;
    clock_gettime(id, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static void sleep_until(uint64_t mono_ns) {
    uint64_t now = clock_ns(CLOCK_MONOTONIC);
    if (mono_ns <= now) return;
    uint64_t wait = mono_ns - now;
    struct timespec ts = {(time_t)(wait / 1000000000ull), (long)(wait % 1000000000ull)};
    nanosleep(&ts, NULL);
}

static LumeAudioTileStats tile_stats(jlong handle) {
    LumeAudioTileStats ts;
    memset(&ts, 0, sizeof ts);
    (void)lume_audio_bus_get_tile_stats(audio_of(handle)->bus, TILE, &ts);
    return ts;
}

static double frames_ms(uint64_t frames) { return (double)frames * 1000.0 / 48000.0; }

/* Big-endian L16 stereo, as RAOP PCM (ct=1) arrives; phase carries across packets. */
static void tone_packet(uint8_t* out, double* phase) {
    for (int i = 0; i < RAOP_FRAMES; i++) {
        int16_t s = (int16_t)lrint(0.15 * 32767.0 * sin(*phase));
        *phase += 6.283185307179586 * 440.0 / RAOP_RATE; /* 2 pi f / rate */
        uint16_t u = (uint16_t)s;
        out[i * 4 + 0] = out[i * 4 + 2] = (uint8_t)(u >> 8);
        out[i * 4 + 1] = out[i * 4 + 3] = (uint8_t)(u & 0xff);
    }
}

/*
 * Sends `seconds` of RAOP packets in real time through the receiver's audio module,
 * each stamped to play `offset_ms` after it is sent, then waits for the queue to play out.
 */
static void run_case(jlong handle, const char* path, const char* name, int64_t offset_ms, double seconds) {
    lume_airplay_audio_t* ap = calloc(1, sizeof *ap);
    if (ap == NULL) {
        fail("alloc");
        return;
    }
    lume_airplay_audio_init(ap, TILE);
    if (!lume_airplay_audio_set_socket(ap, path)) fail("receiver socket path");
    lume_airplay_audio_on_format(ap, LUME_RAOP_CT_PCM, RAOP_FRAMES, 0x40000ull /* 44.1 kHz */);

    jlong s0[STAT_FIELDS] = {0}, s1[STAT_FIELDS] = {0}, s2[STAT_FIELDS] = {0};
    stats(handle, s0);
    LumeAudioTileStats t0 = tile_stats(handle);

    uint8_t pkt[RAOP_FRAMES * 4];
    double phase = 0.0;
    int packets = (int)(seconds * RAOP_RATE / RAOP_FRAMES);
    uint64_t start = clock_ns(CLOCK_MONOTONIC) + 20000000ull;
    for (int i = 0; i < packets; i++) {
        sleep_until(start + (uint64_t)i * RAOP_FRAMES * 1000000000ull / RAOP_RATE);
        tone_packet(pkt, &phase);
        uint64_t play_at = clock_ns(CLOCK_REALTIME) + (uint64_t)(offset_ms * 1000000ll);
        (void)lume_airplay_audio_process(ap, LUME_RAOP_CT_PCM, pkt, sizeof pkt, play_at, true);
    }
    uint64_t sent_ns = clock_ns(CLOCK_MONOTONIC) - start;
    struct timespec settle = {0, 30000000L};
    nanosleep(&settle, NULL);
    stats(handle, s1);
    LumeAudioTileStats t1 = tile_stats(handle);

    int64_t wait_ms = 900 + (offset_ms > 0 ? offset_ms : 0);
    struct timespec drain = {(time_t)(wait_ms / 1000), (long)(wait_ms % 1000) * 1000000L};
    nanosleep(&drain, NULL);
    stats(handle, s2);
    LumeAudioTileStats t2 = tile_stats(handle);

    jlong rendered = s2[STAT_FRAMES_RENDERED] - s0[STAT_FRAMES_RENDERED];
    jlong in = s1[STAT_FRAMES_PUSHED] - s0[STAT_FRAMES_PUSHED];
    printf("case=%s offset_ms=%lld packets=%d/%llu sent_ms=%.0f in_ms=%.0f rendered_ms=%.0f "
           "underrun_while_sending_ms=%.0f overrun_ms=%.0f resyncs=%llu skew_mid_ms=%.1f "
           "queued_mid_ms=%.0f queued_end_ms=%.0f receiver_dropped=%llu\n",
           name, (long long)offset_ms, packets,
           (unsigned long long)(s1[STAT_PACKETS] - s0[STAT_PACKETS]), (double)sent_ns / 1e6,
           frames_ms((uint64_t)in), frames_ms((uint64_t)rendered),
           frames_ms(t1.underrun_frames - t0.underrun_frames),
           frames_ms(t2.overrun_frames - t0.overrun_frames),
           (unsigned long long)(t2.resync_count - t0.resync_count), (double)t1.last_skew_us / 1000.0,
           frames_ms(t1.buffered_frames), frames_ms(t2.buffered_frames),
           (unsigned long long)ap->packets_send_dropped);

    if (s1[STAT_PACKETS] - s0[STAT_PACKETS] != packets || ap->packets_send_dropped != 0) {
        fail("every receiver packet reached the box");
    }
    if (s2[STAT_PACKETS_REJECTED] != s0[STAT_PACKETS_REJECTED]) fail("no packet rejected");
    /* AAudio keeps pulling for the whole case (sending plus the wait). */
    if ((double)rendered < 0.9 * ((double)sent_ns / 1e9 + (double)wait_ms / 1000.0) * 48000.0) {
        fail("AAudio pulled audio in real time");
    }
    lume_airplay_audio_destroy(ap);
    free(ap);
}

static void print_output(jlong handle) {
    LumeAudioBackendInfo info;
    LumeAudioBackendStats st;
    lume_audio_backend_get_info(audio_of(handle)->backend, &info);
    lume_audio_backend_get_stats(audio_of(handle)->backend, &st);
    printf("output=%s rate=%u channels=%u burst=%u buffer=%u (%.1f ms) float=%d low_latency=%d "
           "state=%d xruns=%llu\n",
           info.name ? info.name : "?", info.sample_rate, info.channels, info.period_frames,
           info.buffer_frames, frames_ms(info.buffer_frames), info.using_float_output,
           info.low_latency_active, st.state, (unsigned long long)st.xrun_count);
    if (info.kind != LUME_AUDIO_BACKEND_AAUDIO || info.sample_rate != 48000 || info.channels != 2) {
        fail("AAudio 48 kHz stereo output");
    }
}

static void stop_and_check(jlong handle, const char* path) {
    if (JNI_AUDIO(nativeAudioStop)(env, NULL, handle) != LUME_AUDIO_OK) fail("stop");
    struct stat st;
    if (lstat(path, &st) == 0) fail("stop removes the socket");
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s DIR\n", argv[0]);
        return 2;
    }
    char path[108];
    if (snprintf(path, sizeof path, "%s/airplay.sock", argv[1]) >= (int)sizeof path) return 2;

    jlong h = start_audio(path, TILE);
    if (h <= 0) {
        printf("FAIL start status %lld\n", (long long)h);
        return 1;
    }
    print_output(h);
    if (JNI_AUDIO(nativeAudioFocus)(env, NULL, h, TILE) != LUME_AUDIO_OK) fail("focus AirPlay");

    run_case(h, path, "airplay_now", 0, 2.0);
    run_case(h, path, "airplay_plus100ms", 100, 2.0);
    run_case(h, path, "airplay_plus250ms", 250, 2.0);
    run_case(h, path, "airplay_plus500ms", 500, 2.0);
    run_case(h, path, "airplay_late400ms", -400, 2.0);
    print_output(h);
    jlong st[STAT_FIELDS] = {0};
    stats(h, st);
    printf("run: disconnects=%lld reopened=%lld connections=%lld\n", (long long)st[STAT_DISCONNECTS],
           (long long)st[STAT_RESTARTS], (long long)st[STAT_CONNECTIONS]);
    stop_and_check(h, path);

    /* The app stops and starts the output on every onStop/onStart. */
    h = start_audio(path, TILE);
    if (h <= 0) {
        printf("FAIL restart status %lld\n", (long long)h);
        return 1;
    }
    (void)JNI_AUDIO(nativeAudioFocus)(env, NULL, h, TILE);
    run_case(h, path, "after_restart_now", 0, 1.0);
    stop_and_check(h, path);

    printf(failures == 0 ? "device_audio_probe: all hard checks passed\n"
                         : "device_audio_probe: %d failure(s)\n", failures);
    return failures == 0 ? 0 : 1;
}
