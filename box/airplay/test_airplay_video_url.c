/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include "airplay_video_url.h"

typedef struct {
    char lines[16][4608];
    size_t count;
} capture_stdout_t;

static void on_stdout_line(void *ctx, const char *line) {
    capture_stdout_t *cap = (capture_stdout_t *)ctx;
    if (cap->count < 16u) {
        snprintf(cap->lines[cap->count], sizeof(cap->lines[0]), "%s", line);
        cap->count++;
    }
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static int make_unix_listener(char *path_out, size_t path_cap) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0') tmp = "/tmp";
    snprintf(path_out, path_cap, "%s/lume_ap_vurl_%ld_%u.sock",
             tmp, (long)getpid(), (unsigned int)(now_ms() & 0xffffu));
    (void)unlink(path_out);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(fd >= 0);
    struct sockaddr_un un;
    memset(&un, 0, sizeof(un));
    un.sun_family = AF_UNIX;
    assert(strlen(path_out) < sizeof(un.sun_path));
    strncpy(un.sun_path, path_out, sizeof(un.sun_path) - 1u);
    assert(bind(fd, (struct sockaddr *)&un, (socklen_t)sizeof(un)) == 0);
    assert(listen(fd, 4) == 0);
    return fd;
}

static ssize_t recv_with_timeout(int fd, char *buf, size_t cap, int timeout_ms) {
    struct pollfd pfd = {fd, POLLIN, 0};
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return pr;
    return recv(fd, buf, cap - 1u, 0);
}

static void test_url_validation(void) {
    assert(lume_airplay_validate_video_url("http://example.com/video.m3u8"));
    assert(lume_airplay_validate_video_url("https://cdn.example.org:8443/stream/index.m3u8?token=abc_123&hd=1#t=10"));
    assert(lume_airplay_validate_video_url("http://[2001:db8::1]:8080/live.mp4"));
    assert(lume_airplay_validate_video_url("https://user@media.example.net/clip.mp4"));

    /* Max length boundary: 2048 accepted, 2049 rejected. */
    char max_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN + 8u];
    memcpy(max_url, "https://example.com/", 20u);
    memset(max_url + 20u, 'a', LUME_AIRPLAY_MAX_VIDEO_URL_LEN - 20u);
    max_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN] = '\0';
    assert(strlen(max_url) == LUME_AIRPLAY_MAX_VIDEO_URL_LEN);
    assert(lume_airplay_validate_video_url(max_url));

    max_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN] = 'b';
    max_url[LUME_AIRPLAY_MAX_VIDEO_URL_LEN + 1u] = '\0';
    assert(!lume_airplay_validate_video_url(max_url));

    /* Forbidden schemes and malformed inputs. */
    assert(!lume_airplay_validate_video_url(NULL));
    assert(!lume_airplay_validate_video_url(""));
    assert(!lume_airplay_validate_video_url("file:///etc/passwd"));
    assert(!lume_airplay_validate_video_url("rtsp://example.com/live"));
    assert(!lume_airplay_validate_video_url("ftp://example.com/a.mp4"));
    assert(!lume_airplay_validate_video_url("javascript:alert(1)"));
    assert(!lume_airplay_validate_video_url("HTTP://example.com/upper"));
    assert(!lume_airplay_validate_video_url("http://"));
    assert(!lume_airplay_validate_video_url("https:///only-path"));
    assert(!lume_airplay_validate_video_url("http://:8080/nohost"));
    assert(!lume_airplay_validate_video_url("http://example.com:abc/badport"));
    assert(!lume_airplay_validate_video_url("http://[::1/unclosed"));
    assert(!lume_airplay_validate_video_url("http://example.com/has space.m3u8"));
    assert(!lume_airplay_validate_video_url("http://example.com/has\ttab"));
    assert(!lume_airplay_validate_video_url("http://example.com/crlf\r\nInjected: 1"));
    assert(!lume_airplay_validate_video_url("http://example.com/ctrl\x07"));
    assert(!lume_airplay_validate_video_url("http://example.com/del\x7f"));
    assert(!lume_airplay_validate_video_url("http://example.com/c1\xC2\x85"));

    /* P1-6 SSRF & strict authority validation (loopback, unspecified, link-local, IMDS, obfuscated IPs, bad ports/chars). */
    assert(lume_airplay_validate_video_url("http://203.0.113.10:8080/video.mp4"));
    assert(lume_airplay_validate_video_url("https://[2001:db8::1]:8443/live.m3u8"));
    assert(!lume_airplay_validate_video_url("http://localhost/admin"));
    assert(!lume_airplay_validate_video_url("https://LOCALHOST:8080/a"));
    assert(!lume_airplay_validate_video_url("http://sub.localhost/a"));
    assert(!lume_airplay_validate_video_url("http://localhost./a"));
    assert(!lume_airplay_validate_video_url("http://127.0.0.1/a"));
    assert(!lume_airplay_validate_video_url("http://127.255.0.1:8080/a"));
    assert(!lume_airplay_validate_video_url("http://0.0.0.0/a"));
    assert(!lume_airplay_validate_video_url("http://169.254.169.254/latest/meta-data/"));
    assert(!lume_airplay_validate_video_url("http://[::1]/a"));
    assert(!lume_airplay_validate_video_url("http://[::]/a"));
    assert(!lume_airplay_validate_video_url("http://[fe80::1]/a"));
    assert(!lume_airplay_validate_video_url("http://[fd00:ec2::254]/latest"));
    assert(!lume_airplay_validate_video_url("http://[::ffff:127.0.0.1]/a"));
    assert(!lume_airplay_validate_video_url("http://[::ffff:169.254.169.254]/a"));
    assert(!lume_airplay_validate_video_url("http://[64:ff9b::127.0.0.1]/a"));
    assert(!lume_airplay_validate_video_url("http://[2001:db8::1%25eth0]/a"));
    assert(!lume_airplay_validate_video_url("http://127.1/a"));
    assert(!lume_airplay_validate_video_url("http://0x7f000001/a"));
    assert(!lume_airplay_validate_video_url("http://2130706433/a"));
    assert(!lume_airplay_validate_video_url("http://0177.0.0.1/a"));
    assert(!lume_airplay_validate_video_url("http://example.com:0/a"));
    assert(!lume_airplay_validate_video_url("http://example.com:65536/a"));
    assert(!lume_airplay_validate_video_url("http://example.com:999999/a"));
    assert(!lume_airplay_validate_video_url("http://example.com\\evil/a"));
    assert(!lume_airplay_validate_video_url("http://example.com\"evil/a"));
    assert(!lume_airplay_validate_video_url("http://example.com<evil>/a"));
    assert(!lume_airplay_validate_video_url("http://[2001:db8::1]garbage/a"));
}

static void test_formatting_and_cmd_parse(void) {
    char ev[512], ho[512];
    assert(lume_airplay_format_video_url_event(
        ev, sizeof(ev), LUME_AIRPLAY_VIDEO_ACTION_PLAY,
        "https://example.com/v.m3u8", 12.5, 1.0, 4ull));
    assert(strcmp(ev, "{\"event\":\"video_url\",\"action\":\"play\",\"url\":\"https://example.com/v.m3u8\",\"pos\":12.500,\"rate\":1.0,\"epoch\":4}") == 0);

    assert(lume_airplay_format_stream_handoff(
        ho, sizeof(ho), LUME_AIRPLAY_VIDEO_ACTION_PLAY,
        "https://example.com/v.m3u8", 0.0, 1.0, 9001u, 4ull));
    assert(strcmp(ho, "{\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\",\"url\":\"https://example.com/v.m3u8\",\"pos\":0.0,\"rate\":1.0,\"tile_id\":9001,\"epoch\":4}\n") == 0);

    /* Non-finite numbers sanitize cleanly to valid JSON. */
    assert(lume_airplay_format_video_url_event(
        ev, sizeof(ev), LUME_AIRPLAY_VIDEO_ACTION_SCRUB,
        "https://example.com/v.m3u8", NAN, INFINITY, 5ull));
    assert(strstr(ev, "\"pos\":0.0,\"rate\":0.0") != NULL);

    /* Reject forbidden URL in play formatting. */
    assert(!lume_airplay_format_video_url_event(
        ev, sizeof(ev), LUME_AIRPLAY_VIDEO_ACTION_PLAY, "file:///etc/hosts", 0.0, 1.0, 1ull));
    assert(!lume_airplay_format_stream_handoff(
        ho, sizeof(ho), LUME_AIRPLAY_VIDEO_ACTION_PLAY, "rtsp://example.com/s", 0.0, 1.0, 9001u, 1ull));

    char path[128];
    assert(lume_airplay_video_url_parse_sock_cmd("STREAM_HANDOFF_SOCK /var/run/stream.sock\n", path, sizeof(path)));
    assert(strcmp(path, "/var/run/stream.sock") == 0);
    assert(lume_airplay_video_url_parse_sock_cmd("STREAM_HANDOFF_SOCK -\n", path, sizeof(path)));
    assert(path[0] == '\0');
    assert(lume_airplay_video_url_parse_sock_cmd("STREAM_HANDOFF_SOCK\n", path, sizeof(path)));
    assert(path[0] == '\0');
    assert(!lume_airplay_video_url_parse_sock_cmd("OTHER_CMD /x\n", path, sizeof(path)));
}

static void test_consent_gate_and_unix_handoff(void) {
    char sock_path[108];
    int lfd = make_unix_listener(sock_path, sizeof(sock_path));

    capture_stdout_t cap;
    memset(&cap, 0, sizeof(cap));

    lume_airplay_video_url_t vu;
    lume_airplay_video_url_init(&vu, 9001u, on_stdout_line, &cap);
    assert(lume_airplay_video_url_set_socket(&vu, sock_path));

    /* 1. Before consent: URL play/scrub/rate MUST NOT emit stdout or connect to handoff socket! */
    assert(!lume_airplay_video_url_on_play(&vu, "https://example.com/movie.m3u8", 15.0f, 3ull, false));
    assert(!lume_airplay_video_url_on_scrub(&vu, 22.5f, 3ull, false));
    assert(!lume_airplay_video_url_on_rate(&vu, 1.5f, 3ull, false));
    assert(cap.count == 0u);
    assert(vu.sock_fd == -1);

    struct pollfd lpfd = {lfd, POLLIN, 0};
    assert(poll(&lpfd, 1, 20) == 0);

    /* Wrong epoch admission MUST NOT flush cached URL (fail-closed!). */
    assert(!lume_airplay_video_url_on_admitted(&vu, 2ull));
    assert(cap.count == 0u);

    /* 2. Matching epoch admission promotes cached URL and forwards both stdout + Unix NDJSON! */
    assert(lume_airplay_video_url_on_admitted(&vu, 3ull));
    assert(cap.count == 1u);
    assert(strstr(cap.lines[0], "\"event\":\"video_url\"") != NULL);
    assert(strstr(cap.lines[0], "\"action\":\"play\"") != NULL);
    assert(strstr(cap.lines[0], "\"pos\":22.500") != NULL);
    assert(strstr(cap.lines[0], "\"rate\":1.500") != NULL);
    assert(strstr(cap.lines[0], "\"epoch\":3") != NULL);

    int cfd = accept(lfd, NULL, NULL);
    assert(cfd >= 0);

    char rx[2048];
    ssize_t n = recv_with_timeout(cfd, rx, sizeof(rx), 500);
    assert(n > 0);
    rx[n] = '\0';
    assert(strstr(rx, "\"v\":1,\"type\":\"stream.handoff\",\"source\":\"airplay\",\"action\":\"play\"") != NULL);
    assert(strstr(rx, "\"url\":\"https://example.com/movie.m3u8\"") != NULL);
    assert(strstr(rx, "\"tile_id\":9001,\"epoch\":3") != NULL);

    /* Check playback info while active. */
    double dur = 0.0, pos = 0.0;
    float rate = 0.0f;
    bool ready = false;
    lume_airplay_video_url_get_playback_info(&vu, &dur, &pos, &rate, &ready);
    assert(ready && dur > 0.0 && fabs(pos - 22.5) < 1e-3 && fabsf(rate - 1.5f) < 1e-3f);

    /* 3. Subsequent scrub, rate, stop forward cleanly. */
    assert(lume_airplay_video_url_on_scrub(&vu, 45.0f, 3ull, true));
    assert(lume_airplay_video_url_on_rate(&vu, 0.0f, 3ull, true));
    assert(lume_airplay_video_url_on_stop(&vu, 3ull, true));
    assert(cap.count == 4u);
    assert(strstr(cap.lines[1], "\"action\":\"scrub\"") != NULL);
    assert(strstr(cap.lines[2], "\"action\":\"rate\"") != NULL);
    assert(strstr(cap.lines[3], "\"action\":\"stop\"") != NULL);

    /* Read remaining handoff lines. */
    size_t got_total = 0;
    char all_rx[4096];
    memset(all_rx, 0, sizeof(all_rx));
    for (int tries = 0; tries < 10 && got_total < sizeof(all_rx) - 1u; tries++) {
        ssize_t r = recv_with_timeout(cfd, all_rx + got_total, sizeof(all_rx) - got_total, 50);
        if (r <= 0) break;
        got_total += (size_t)r;
        all_rx[got_total] = '\0';
        if (strstr(all_rx, "\"action\":\"stop\"")) break;
    }
    assert(strstr(all_rx, "\"action\":\"scrub\"") != NULL);
    assert(strstr(all_rx, "\"action\":\"rate\"") != NULL);
    assert(strstr(all_rx, "\"action\":\"stop\"") != NULL);

    /* After stop, playback info reports not ready (position == -1.0, duration == 0.0). */
    lume_airplay_video_url_get_playback_info(&vu, &dur, &pos, &rate, &ready);
    assert(!ready && pos < 0.0 && dur == 0.0);

    /* 4. Rejected / reset pending URL MUST NEVER fire on later admission. */
    assert(!lume_airplay_video_url_on_play(&vu, "https://example.com/rejected.m3u8", 0.0f, 4ull, false));
    lume_airplay_video_url_reset(&vu);
    assert(!lume_airplay_video_url_on_admitted(&vu, 4ull));
    assert(cap.count == 4u);

    close(cfd);
    close(lfd);
    (void)unlink(sock_path);

    /* 5. Missing socket degrades cleanly without blocking callback thread. */
    uint64_t t0 = now_ms();
    assert(lume_airplay_video_url_on_play(&vu, "https://example.com/fallback.m3u8", 0.0f, 5ull, true));
    uint64_t elapsed = now_ms() - t0;
    assert(elapsed < 100ull);
    assert(vu.handoff_dropped_count >= 1u);

    lume_airplay_video_url_destroy(&vu);
}

int main(void) {
    test_url_validation();
    test_formatting_and_cmd_parse();
    test_consent_gate_and_unix_handoff();
    printf("[PASS] box/airplay airplay_video_url unit tests\n");
    return 0;
}
