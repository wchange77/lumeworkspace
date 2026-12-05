/* SPDX-License-Identifier: GPL-3.0-only */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "lume_stream_mediamtx.h"
#include "stream_internal.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);       \
            g_failures++;                                                         \
        }                                                                         \
    } while (0)

static void test_yaml_generation_and_validation(void) {
    LumeMediaMtxConfig cfg;
    lume_mediamtx_config_init_default(&cfg);
    cfg.static_path_count = 1u;
    snprintf(cfg.static_paths[0].name, sizeof(cfg.static_paths[0].name), "studio/cam1");
    snprintf(cfg.static_paths[0].source_url, sizeof(cfg.static_paths[0].source_url),
             "rtsp://198.51.100.10:554/stream1");

    char yaml[4096];
    size_t ylen = 0u;
    CHECK(lume_mediamtx_generate_yaml(&cfg, yaml, sizeof(yaml), &ylen) == 0);
    CHECK(ylen > 0u);
    CHECK(strstr(yaml, "apiAddress: \"127.0.0.1:9997\"") != NULL);
    CHECK(strstr(yaml, "rtspAddress: \":8554\"") != NULL);
    CHECK(strstr(yaml, "rtmpAddress: \":1935\"") != NULL);
    CHECK(strstr(yaml, "srtAddress: \":8890\"") != NULL);
    CHECK(strstr(yaml, "webrtcAddress: \":8889\"") != NULL);
    CHECK(strstr(yaml, "moq: no") != NULL);
    CHECK(strstr(yaml, "hlsAddress: \":8888\"") != NULL);
    CHECK(strstr(yaml, "hlsAlwaysRemux: yes") != NULL);
    CHECK(strstr(yaml, "\"mpegts_in\":") != NULL);
    CHECK(strstr(yaml, "\"studio/cam1\":") != NULL);
    CHECK(strstr(yaml, "all_others:") != NULL);

    /* Scoped bind_host restricts RTSP to TCP so global UDP :8000/:8001 never collide. */
    LumeMediaMtxConfig scoped = cfg;
    snprintf(scoped.bind_host, sizeof(scoped.bind_host), "127.0.0.1");
    CHECK(lume_mediamtx_generate_yaml(&scoped, yaml, sizeof(yaml), &ylen) == 0);
    CHECK(strstr(yaml, "rtspTransports: [tcp]") != NULL);
    CHECK(strstr(yaml, "moq: no") != NULL);

    /* Reject port collisions. */
    LumeMediaMtxConfig bad = cfg;
    bad.rtsp_port = bad.api_port;
    CHECK(lume_mediamtx_config_validate(&bad) != 0);

    /* Reject YAML injection & non-IP bind hosts. */
    bad = cfg;
    snprintf(bad.bind_host, sizeof(bad.bind_host), "0.0.0.0\nrunOnInit: sh");
    CHECK(lume_mediamtx_config_validate(&bad) != 0);

    bad = cfg;
    snprintf(bad.bind_host, sizeof(bad.bind_host), "999.999.999.999");
    CHECK(lume_mediamtx_config_validate(&bad) != 0);

    /* Reject path traversal, mpegts://, metadata IP & file:// in static path. */
    bad = cfg;
    snprintf(bad.static_paths[0].name, sizeof(bad.static_paths[0].name), "../evil");
    CHECK(lume_mediamtx_config_validate(&bad) != 0);

    bad = cfg;
    snprintf(bad.static_paths[0].source_url, sizeof(bad.static_paths[0].source_url),
             "file:///etc/passwd");
    CHECK(lume_mediamtx_config_validate(&bad) != 0);

    bad = cfg;
    snprintf(bad.static_paths[0].source_url, sizeof(bad.static_paths[0].source_url),
             "mpegts://239.255.1.1:5004");
    CHECK(lume_mediamtx_config_validate(&bad) != 0);

    /* Reject leading '-' option smuggling in config_path. */
    LumeMediaMtxProc p;
    memset(&p, 0, sizeof(p));
    CHECK(lume_mediamtx_start(&p, "/bin/sleep", "-flag") == -EINVAL);
}

static void test_paths_json_parser(void) {
    const char *json =
        "{"
        "\"itemCount\":3,\"pageCount\":1,\"items\":["
        "{\"name\":\"cam1\",\"confName\":\"all_others\",\"source\":{\"type\":\"rtspSession\",\"id\":\"1\"},"
        "\"ready\":true,\"tracks\":[\"H264\",\"MPEG-4 Audio\"],\"bytesReceived\":4096,\"readers\":[{\"id\":\"r1\"}]},"
        "{\"name\":\"obs/desk\",\"confName\":\"all_others\",\"source\":{\"type\":\"rtmpConn\",\"id\":\"2\"},"
        "\"ready\":true,\"tracks\":[\"H265\"],\"bytesReceived\":8192,\"readers\":[]},"
        "{\"name\":\"../bad_path\",\"ready\":true,\"source\":null,\"tracks\":[],\"bytesReceived\":0,\"readers\":[]}"
        "]}";

    LumeMediaMtxPath items[8];
    size_t count = 0u;
    CHECK(lume_mediamtx_parse_paths_json(json, strlen(json), "127.0.0.1", 8554u, items, 8u, &count) == 0);
    /* Malicious "../bad_path" must be filtered out cleanly. */
    CHECK(count == 2u);
    CHECK(strcmp(items[0].name, "cam1") == 0);
    CHECK(items[0].ready == true);
    CHECK(strcmp(items[0].source_type, "rtspSession") == 0);
    CHECK(strcmp(items[0].tracks_summary, "H264, MPEG-4 Audio") == 0);
    CHECK(items[0].bytes_received == 4096u);
    CHECK(items[0].reader_count == 1u);
    CHECK(strcmp(items[0].pull_url, "rtsp://127.0.0.1:8554/cam1") == 0);

    CHECK(strcmp(items[1].name, "obs/desk") == 0);
    CHECK(strcmp(items[1].source_type, "rtmpConn") == 0);
    CHECK(strcmp(items[1].pull_url, "rtsp://127.0.0.1:8554/obs/desk") == 0);

    /* Real MediaMTX v1.22.1 /v3/paths/list payload with tracks2 nested codecProps & null timestamps. */
    const char *v122_json =
        "{\"itemCount\":2,\"pageCount\":1,\"items\":["
        "{\"name\":\"live/opus_cam\",\"confName\":\"all_others\",\"available\":true,"
        "\"availableTime\":\"2026-12-06T04:50:37.677208978+08:00\",\"online\":true,"
        "\"onlineTime\":\"2026-12-06T04:50:37.677211477+08:00\",\"recording\":false,"
        "\"source\":{\"type\":\"rtspSession\",\"id\":\"1724cb24-25f1-4939-8032-1b138505a67e\"},"
        "\"tracks2\":[{\"codec\":\"H264\",\"codecProps\":{\"width\":320,\"height\":240,\"profile\":\"Baseline\"}},"
        "{\"codec\":\"Opus\",\"codecProps\":{\"channelCount\":2}}],"
        "\"readerCount\":0,\"inboundBytes\":111189,\"outboundBytes\":0,\"inboundFramesInError\":0,"
        "\"forwardDestCount\":0,\"ready\":true,\"readyTime\":\"2026-12-06T04:50:37.677208978+08:00\","
        "\"bytesReceived\":111189,\"bytesSent\":0,\"tracks\":[\"H264\",\"Opus\"],\"readers\":[]},"
        "{\"name\":\"mpegts_in\",\"confName\":\"mpegts_in\",\"available\":false,\"availableTime\":null,"
        "\"online\":true,\"onlineTime\":\"0001-01-01T00:00:00Z\",\"recording\":false,"
        "\"source\":{\"type\":\"mpegtsSource\",\"id\":\"\"},\"tracks2\":[],\"readerCount\":0,"
        "\"inboundBytes\":0,\"outboundBytes\":0,\"inboundFramesInError\":0,\"forwardDestCount\":0,"
        "\"ready\":false,\"readyTime\":null,\"bytesReceived\":0,\"bytesSent\":0,\"tracks\":[],\"readers\":[]}"
        "]}";
    CHECK(lume_mediamtx_parse_paths_json(v122_json, strlen(v122_json), "198.51.100.1", 18554u,
                                         items, 8u, &count) == 0);
    CHECK(count == 2u);
    CHECK(strcmp(items[0].name, "live/opus_cam") == 0);
    CHECK(items[0].ready == true);
    CHECK(strcmp(items[0].tracks_summary, "H264, Opus") == 0);
    CHECK(strcmp(items[0].pull_url, "rtsp://198.51.100.1:18554/live/opus_cam") == 0);
    CHECK(strcmp(items[1].name, "mpegts_in") == 0);
    CHECK(items[1].ready == false);
}

typedef struct MockHttpServer {
    int listen_fd;
    uint16_t port;
    const char *response;
} MockHttpServer;

static void *mock_http_thread(void *arg) {
    MockHttpServer *srv = (MockHttpServer *)arg;
    int cfd = accept(srv->listen_fd, NULL, NULL);
    if (cfd >= 0) {
        char req[1024];
        (void)read(cfd, req, sizeof(req));
        (void)lume_stream_write_all(cfd, srv->response, strlen(srv->response));
        close(cfd);
    }
    return NULL;
}

static void test_http_query_loopback(void) {
    const char *body =
        "{\"itemCount\":1,\"pageCount\":1,\"items\":["
        "{\"name\":\"whip_live\",\"source\":{\"type\":\"webRTCSession\"},\"ready\":true,"
        "\"tracks\":[\"H264\",\"Opus\"],\"bytesReceived\":1234,\"readers\":[]}]}";
    char resp[1024];
    snprintf(resp, sizeof(resp),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: application/json\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n\r\n%s",
             strlen(body), body);

    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr) == 1);
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    CHECK(listen(lfd, 2) == 0);
    socklen_t slen = sizeof(sa);
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &slen) == 0);

    MockHttpServer srv = { lfd, ntohs(sa.sin_port), resp };
    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_http_thread, &srv) == 0);

    LumeMediaMtxPath items[4];
    size_t count = 0u;
    CHECK(lume_mediamtx_query_paths("127.0.0.1", srv.port, "127.0.0.1", 8554u, 2000u,
                                    items, 4u, &count) == 0);
    CHECK(count == 1u);
    CHECK(strcmp(items[0].name, "whip_live") == 0);
    CHECK(strcmp(items[0].source_type, "webRTCSession") == 0);
    CHECK(strcmp(items[0].pull_url, "rtsp://127.0.0.1:8554/whip_live") == 0);

    pthread_join(th, NULL);
    close(lfd);

    /* Regression: 500 error with " 200" inside a response header MUST be rejected! */
    const char *fake500 =
        "HTTP/1.1 500 Internal Error\r\n"
        "X-Note: status 200 ok\r\n"
        "Content-Length: 12\r\n\r\n{\"items\":[]}";
    lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sa.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    CHECK(listen(lfd, 2) == 0);
    slen = sizeof(sa);
    CHECK(getsockname(lfd, (struct sockaddr *)&sa, &slen) == 0);
    MockHttpServer srv500 = { lfd, ntohs(sa.sin_port), fake500 };
    CHECK(pthread_create(&th, NULL, mock_http_thread, &srv500) == 0);
    CHECK(lume_mediamtx_query_paths("127.0.0.1", srv500.port, "127.0.0.1", 8554u, 2000u,
                                    items, 4u, &count) == -EIO);
    pthread_join(th, NULL);
    close(lfd);
}

static void test_subprocess_lifecycle(void) {
    /* Verify posix_spawn + SIGTERM + waitpid teardown with /bin/sleep (zero shell). */
    const char *sleep_bin = (access("/bin/sleep", X_OK) == 0) ? "/bin/sleep" : "/usr/bin/sleep";
    if (access(sleep_bin, X_OK) != 0) {
        return;
    }
    LumeMediaMtxProc proc;
    memset(&proc, 0, sizeof(proc));
    proc.pid = -1;
    CHECK(lume_mediamtx_start(&proc, sleep_bin, "30") == 0);
    CHECK(lume_mediamtx_is_running(&proc) == true);
    CHECK(lume_mediamtx_stop(&proc, 500u) == 0);
    CHECK(lume_mediamtx_is_running(&proc) == false);

    /* Regression: child stdout (MediaMTX logs) must route to stderr, never polluting parent stdout. */
    const char *echo_bin = (access("/bin/echo", X_OK) == 0) ? "/bin/echo" : "/usr/bin/echo";
    if (access(echo_bin, X_OK) != 0) {
        fprintf(stderr, "[SKIP] test_mediamtx stdout-redirect check — echo binary not found\n");
        return;
    }
    int out_pipe[2] = { -1, -1 };
    int err_pipe[2] = { -1, -1 };
    int p1 = pipe(out_pipe);
    int p2 = pipe(err_pipe);
    int saved_out = (p1 == 0 && p2 == 0) ? dup(STDOUT_FILENO) : -1;
    int saved_err = (p1 == 0 && p2 == 0) ? dup(STDERR_FILENO) : -1;
    CHECK(p1 == 0 && p2 == 0 && saved_out >= 0 && saved_err >= 0);
    if (p1 == 0 && p2 == 0 && saved_out >= 0 && saved_err >= 0) {
        fflush(stdout);
        fflush(stderr);
        CHECK(dup2(out_pipe[1], STDOUT_FILENO) >= 0);
        CHECK(dup2(err_pipe[1], STDERR_FILENO) >= 0);
        close(out_pipe[1]);
        close(err_pipe[1]);
        out_pipe[1] = -1;
        err_pipe[1] = -1;

        LumeMediaMtxProc eproc;
        memset(&eproc, 0, sizeof(eproc));
        eproc.pid = -1;
        int start_rc = lume_mediamtx_start(&eproc, echo_bin, "mediamtx_log_probe");
        if (start_rc == 0) {
            for (int iter = 0; iter < 100 && lume_mediamtx_is_running(&eproc); iter++) {
                lume_stream_sleep_ms(10u);
            }
        }
        int stop_rc = (start_rc == 0) ? lume_mediamtx_stop(&eproc, 500u) : start_rc;

        (void)dup2(saved_out, STDOUT_FILENO);
        (void)dup2(saved_err, STDERR_FILENO);

        char out_buf[128] = {0};
        char err_buf[128] = {0};
        ssize_t n_out = read(out_pipe[0], out_buf, sizeof(out_buf) - 1u);
        ssize_t n_err = read(err_pipe[0], err_buf, sizeof(err_buf) - 1u);

        CHECK(start_rc == 0);
        CHECK(stop_rc == 0);
        CHECK(n_out == 0);
        CHECK(n_err > 0 && strstr(err_buf, "mediamtx_log_probe") != NULL);
    }
    if (saved_out >= 0) close(saved_out);
    if (saved_err >= 0) close(saved_err);
    if (out_pipe[0] >= 0) close(out_pipe[0]);
    if (out_pipe[1] >= 0) close(out_pipe[1]);
    if (err_pipe[0] >= 0) close(err_pipe[0]);
    if (err_pipe[1] >= 0) close(err_pipe[1]);
}

int main(void) {
    test_yaml_generation_and_validation();
    test_paths_json_parser();
    test_http_query_loopback();
    test_subprocess_lifecycle();
    if (g_failures != 0) {
        fprintf(stderr, "test_mediamtx: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_mediamtx: OK\n");
    return 0;
}
