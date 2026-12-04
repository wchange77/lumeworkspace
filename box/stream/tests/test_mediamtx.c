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
    CHECK(strstr(yaml, "hlsAddress: \":8888\"") != NULL);
    CHECK(strstr(yaml, "\"mpegts_in\":") != NULL);
    CHECK(strstr(yaml, "\"studio/cam1\":") != NULL);
    CHECK(strstr(yaml, "all_others:") != NULL);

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
