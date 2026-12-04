/* SPDX-License-Identifier: GPL-3.0-only */
#define _POSIX_C_SOURCE 200809L

#include "lume_scrcpy_adb.h"
#include "lume_scrcpy_protocol.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                         \
    do {                                                                                    \
        if (!(cond)) {                                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            abort();                                                                        \
        }                                                                                   \
    } while (0)

typedef struct MockAdbServer {
    int listen_fd;
    uint16_t port;
    atomic_int stop;
    int list_apps_fallback_mode;
    int list_apps_fallback_fail;
    int double_okay_forward;
    int delayed_fail_forward;
    char last_forward_cmd[LUME_SCRCPY_CMD_MAX + 64u];
    char last_killforward_cmd[LUME_SCRCPY_CMD_MAX + 64u];
    char last_shell_cmd[LUME_SCRCPY_CMD_MAX + 64u];
    char last_connect_cmd[LUME_SCRCPY_CMD_MAX + 64u];
    pthread_mutex_t mu;
} MockAdbServer;

static int read_adb_cmd(int fd, char *out, size_t out_cap) {
    char hex[4];
    if (lume_scrcpy_read_exact(fd, (uint8_t *)hex, 4u) != 0) {
        return -1;
    }
    char hex_z[5] = {hex[0], hex[1], hex[2], hex[3], '\0'};
    char *end = NULL;
    unsigned long len = strtoul(hex_z, &end, 16);
    if (!end || *end != '\0' || len == 0ul || len >= out_cap) {
        return -1;
    }
    if (lume_scrcpy_read_exact(fd, (uint8_t *)out, (size_t)len) != 0) {
        return -1;
    }
    out[len] = '\0';
    return 0;
}

static void send_adb_str(int fd, const char *s) {
    (void)lume_scrcpy_write_exact(fd, (const uint8_t *)s, strlen(s));
}

static void send_adb_payload(int fd, const char *body) {
    char hdr[16];
    size_t len = strlen(body);
    CHECK(len <= 0xFFFFu);
    int n = snprintf(hdr, sizeof(hdr), "%04x", (unsigned int)len);
    CHECK(n == 4);
    send_adb_str(fd, hdr);
    if (len > 0u) {
        send_adb_str(fd, body);
    }
}

static void *mock_adb_thread(void *arg) {
    MockAdbServer *srv = (MockAdbServer *)arg;
    while (!atomic_load(&srv->stop)) {
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (atomic_load(&srv->stop)) {
            close(cfd);
            break;
        }
        char cmd[LUME_SCRCPY_CMD_MAX + 32u];
        if (read_adb_cmd(cfd, cmd, sizeof(cmd)) != 0) {
            close(cfd);
            continue;
        }

        if (strcmp(cmd, "host:devices-l") == 0) {
            const char *devices =
                "R5CR123456A            device usb:1-1 product:dm1qxxx model:SM_S911B device:dm1q transport_id:1\n"
                "198.51.100.42:5555     device product:panther model:Pixel_7 device:panther transport_id:2\n"
                "emulator-5554          offline transport_id:3\n"
                "FA7B11A00123           unauthorized usb:2-1 transport_id:4\n";
            send_adb_str(cfd, "OKAY");
            send_adb_payload(cfd, devices);
        } else if (strcmp(cmd, "host:connect:198.51.100.42:5555") == 0) {
            send_adb_str(cfd, "OKAY");
            send_adb_payload(cfd, "connected to 198.51.100.42:5555");
        } else if (strcmp(cmd, "host:connect:[2001:db8::42]:5555") == 0) {
            pthread_mutex_lock(&srv->mu);
            int wn = snprintf(srv->last_connect_cmd, sizeof(srv->last_connect_cmd), "%s", cmd);
            CHECK(wn > 0 && (size_t)wn < sizeof(srv->last_connect_cmd));
            pthread_mutex_unlock(&srv->mu);
            send_adb_str(cfd, "OKAY");
            send_adb_payload(cfd, "connected to [2001:db8::42]:5555");
        } else if (strcmp(cmd, "host:connect:198.51.100.99:5555") == 0) {
            send_adb_str(cfd, "OKAY");
            send_adb_payload(cfd, "cannot connect to 198.51.100.99:5555: Connection refused");
        } else if (strcmp(cmd, "host:disconnect:198.51.100.42:5555") == 0) {
            send_adb_str(cfd, "OKAY");
            send_adb_payload(cfd, "disconnected 198.51.100.42:5555");
        } else if (strncmp(cmd, "host-serial:", 12u) == 0 && strstr(cmd, ":forward:") != NULL) {
            pthread_mutex_lock(&srv->mu);
            int wn = snprintf(srv->last_forward_cmd, sizeof(srv->last_forward_cmd), "%s", cmd);
            CHECK(wn > 0 && (size_t)wn < sizeof(srv->last_forward_cmd));
            int dbl = srv->double_okay_forward;
            int dfail = srv->delayed_fail_forward;
            pthread_mutex_unlock(&srv->mu);
            send_adb_str(cfd, "OKAY");
            if (dfail) {
                struct timespec ts = { .tv_sec = 0, .tv_nsec = 40000000L }; /* 40 ms delayed FAIL */
                nanosleep(&ts, NULL);
                send_adb_str(cfd, "FAIL");
                send_adb_payload(cfd, "portbusy");
            } else if (dbl) {
                send_adb_str(cfd, "OKAY");
            }
        } else if (strncmp(cmd, "host-serial:", 12u) == 0 && strstr(cmd, ":killforward:") != NULL) {
            pthread_mutex_lock(&srv->mu);
            int wn = snprintf(srv->last_killforward_cmd, sizeof(srv->last_killforward_cmd), "%s", cmd);
            CHECK(wn > 0 && (size_t)wn < sizeof(srv->last_killforward_cmd));
            pthread_mutex_unlock(&srv->mu);
            send_adb_str(cfd, "OKAY");
        } else if (strncmp(cmd, "host:transport:", 15u) == 0) {
            send_adb_str(cfd, "OKAY");
            char sub[LUME_SCRCPY_CMD_MAX + 32u];
            if (read_adb_cmd(cfd, sub, sizeof(sub)) == 0 && strncmp(sub, "shell:", 6u) == 0) {
                pthread_mutex_lock(&srv->mu);
                int wn = snprintf(srv->last_shell_cmd, sizeof(srv->last_shell_cmd), "%s", sub + 6);
                CHECK(wn > 0 && (size_t)wn < sizeof(srv->last_shell_cmd));
                int fallback = srv->list_apps_fallback_mode;
                int fbfail = srv->list_apps_fallback_fail;
                pthread_mutex_unlock(&srv->mu);

                if (strcmp(sub, "shell:pm list packages -3") == 0 && fbfail) {
                    send_adb_str(cfd, "FAIL");
                    send_adb_payload(cfd, "pm unavailable");
                } else {
                    send_adb_str(cfd, "OKAY");
                    if (strstr(sub, "list_apps=true") != NULL) {
                        if (fallback) {
                            send_adb_str(cfd, "[server] ERROR: scrcpy-server not pushed\n");
                        } else {
                            const char *apps =
                                "[server] INFO: List of apps:\n"
                                " * Settings                       com.android.settings\n"
                                " - Obsidian\x07 Notes                 md.obsidian\n"
                                " - Reader App (org.example.reader)\n";
                            send_adb_str(cfd, apps);
                        }
                    } else if (strcmp(sub, "shell:pm list packages -3") == 0) {
                        const char *pkgs =
                            "package:org.example.alpha\n"
                            "package:com.vendor.beta_app\n";
                        send_adb_str(cfd, pkgs);
                    }
                }
            }
        } else {
            const char *err = "unknown mock command";
            send_adb_str(cfd, "FAIL");
            send_adb_payload(cfd, err);
        }

        close(cfd);
    }
    return NULL;
}

static void test_validators_and_command_builder(void) {
    /* Valid inputs */
    CHECK(lume_scrcpy_validate_serial("R5CR123456A"));
    CHECK(lume_scrcpy_validate_serial("198.51.100.42:5555"));
    CHECK(lume_scrcpy_validate_serial("[::1]:5555"));
    CHECK(lume_scrcpy_validate_serial("[2001:db8::42]:5555"));
    CHECK(lume_scrcpy_validate_serial("emulator-5554"));
    CHECK(lume_scrcpy_validate_serial("adb-R5CR123456A-abc._adb-tls-connect._tcp"));
    CHECK(lume_scrcpy_classify_serial_transport("R5CR123456A") == LUME_SCRCPY_TRANSPORT_USB);
    CHECK(lume_scrcpy_classify_serial_transport("198.51.100.42:5555") == LUME_SCRCPY_TRANSPORT_WIRELESS);
    CHECK(lume_scrcpy_classify_serial_transport("[2001:db8::42]:5555") == LUME_SCRCPY_TRANSPORT_WIRELESS);

    CHECK(lume_scrcpy_validate_package_name("com.example.app"));
    CHECK(lume_scrcpy_validate_package_name("org.lume_2.reader_app"));
    CHECK(lume_scrcpy_validate_new_display("1920x1080/320"));
    CHECK(lume_scrcpy_validate_new_display("1280x720"));
    CHECK(lume_scrcpy_validate_new_display("/240"));
    CHECK(lume_scrcpy_validate_new_display(""));
    CHECK(lume_scrcpy_validate_scid(0x00000001u));
    CHECK(lume_scrcpy_validate_scid(0x7FFFFFFFu));

    /* Strict ADB protocol & shell injection rejection (P0-1) */
    CHECK(!lume_scrcpy_validate_serial("R5CR123456A:killforward-all"));
    CHECK(!lume_scrcpy_validate_serial("198.51.100.42:5555:killforward-all"));
    CHECK(!lume_scrcpy_validate_serial("198.51.100.42:05555"));
    CHECK(!lume_scrcpy_validate_serial("198.51.100.42:0"));
    CHECK(!lume_scrcpy_validate_serial("198.51.100.42:65536"));
    CHECK(!lume_scrcpy_validate_serial("[::1]:0"));
    CHECK(!lume_scrcpy_validate_serial("[notipv6]:5555"));
    CHECK(!lume_scrcpy_validate_serial("[::1]:5555:extra"));
    CHECK(!lume_scrcpy_validate_serial(":5555"));
    CHECK(!lume_scrcpy_validate_serial("abc;id"));
    CHECK(!lume_scrcpy_validate_serial("abc$(whoami)"));
    CHECK(!lume_scrcpy_validate_serial("-leadingdash"));
    CHECK(!lume_scrcpy_validate_serial("a..b"));
    CHECK(!lume_scrcpy_validate_serial("a b"));
    CHECK(!lume_scrcpy_validate_serial("a\nb"));

    CHECK(!lume_scrcpy_validate_package_name("singleword"));
    CHECK(!lume_scrcpy_validate_package_name(".com.example"));
    CHECK(!lume_scrcpy_validate_package_name("com..example"));
    CHECK(!lume_scrcpy_validate_package_name("com.example."));
    CHECK(!lume_scrcpy_validate_package_name("com.example;rm -rf /"));
    CHECK(!lume_scrcpy_validate_package_name("com.example$(id)"));
    CHECK(!lume_scrcpy_validate_package_name("com.example|cat"));

    CHECK(!lume_scrcpy_validate_new_display("1920x1080;id"));
    CHECK(!lume_scrcpy_validate_new_display("1x2"));
    CHECK(!lume_scrcpy_validate_new_display("00x1080"));
    CHECK(!lume_scrcpy_validate_new_display("1920x1080/00"));
    CHECK(!lume_scrcpy_validate_new_display("1920x1080/1000"));
    CHECK(!lume_scrcpy_validate_new_display("1920X1080"));
    CHECK(!lume_scrcpy_validate_new_display("/"));

    CHECK(!lume_scrcpy_validate_scid(0x80000000u));
    CHECK(!lume_scrcpy_validate_host("198.51.100.42;id"));
    CHECK(!lume_scrcpy_validate_host("198.51.100.42:5555"));
    CHECK(!lume_scrcpy_validate_host(":::"));
    CHECK(!lume_scrcpy_validate_host("foo::bar::baz"));
    CHECK(lume_scrcpy_validate_host("::1"));
    CHECK(lume_scrcpy_validate_host("2001:db8::42"));
    CHECK(!lume_scrcpy_validate_port(0u));

    /* Exact upstream v3.x single-app virtual display command builder (P1-3: cleanup=false) */
    LumeScrcpyLaunchConfig cfg = {
        .serial = "198.51.100.42:5555",
        .server_version = "3.3.4",
        .scid = 0x1a2b3c4du,
        .audio = true,
        .video_codec = LUME_SCRCPY_VCODEC_H265,
        .new_display = "1920x1080/320",
        .start_app = "org.example.notes"
    };
    char cmd[LUME_SCRCPY_CMD_MAX];
    size_t cmd_len = 0u;
    CHECK(lume_scrcpy_build_server_cmd(&cfg, cmd, sizeof(cmd), &cmd_len) == 0);
    const char *expected =
        "CLASSPATH=/data/local/tmp/scrcpy-server app_process / com.genymobile.scrcpy.Server 3.3.4 "
        "scid=1a2b3c4d log_level=info video=true audio=true control=true video_codec=h265 "
        "audio_codec=opus new_display=1920x1080/320 start_app=org.example.notes "
        "display_ime_policy=local vd_destroy_content=true tunnel_forward=true "
        "send_device_meta=true send_codec_meta=true send_frame_meta=true raw_stream=false "
        "clipboard_autosync=false cleanup=false";
    CHECK(strcmp(cmd, expected) == 0);

    CHECK(lume_scrcpy_build_list_apps_cmd("3.3.4", cmd, sizeof(cmd), &cmd_len) == 0);
    CHECK(strcmp(cmd,
                 "CLASSPATH=/data/local/tmp/scrcpy-server app_process / com.genymobile.scrcpy.Server 3.3.4 "
                 "list_apps=true cleanup=false") == 0);

    /* Injection attempt in launch config must be rejected before any shell invocation */
    cfg.start_app = "org.example.notes;reboot";
    CHECK(lume_scrcpy_build_server_cmd(&cfg, cmd, sizeof(cmd), &cmd_len) == -EINVAL);
    cfg.start_app = "org.example.notes";
    cfg.new_display = "1920x1080/`id`";
    CHECK(lume_scrcpy_build_server_cmd(&cfg, cmd, sizeof(cmd), &cmd_len) == -EINVAL);
}

static void test_mock_adb_loopback(void) {
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(lfd >= 0);
    int one = 1;
    CHECK(setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) == 0);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) == 1);
    addr.sin_port = 0;
    CHECK(bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    CHECK(listen(lfd, 16) == 0);

    socklen_t alen = (socklen_t)sizeof(addr);
    CHECK(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0);

    MockAdbServer srv;
    memset(&srv, 0, sizeof(srv));
    srv.listen_fd = lfd;
    srv.port = ntohs(addr.sin_port);
    CHECK(pthread_mutex_init(&srv.mu, NULL) == 0);

    pthread_t th;
    CHECK(pthread_create(&th, NULL, mock_adb_thread, &srv) == 0);

    LumeScrcpyAdbEndpoint ep = { .host = "127.0.0.1", .port = srv.port, .timeout_ms = 3000u };
    char err[256] = {0};

    /* 1. Device discovery: USB + Wireless + Offline + Unauthorized */
    LumeScrcpyDevice devs[8];
    size_t dev_count = 0u;
    CHECK(lume_scrcpy_adb_list_devices(&ep, devs, 8u, &dev_count, err, sizeof(err)) == 0);
    CHECK(dev_count == 4u);
    CHECK(strcmp(devs[0].serial, "R5CR123456A") == 0);
    CHECK(devs[0].state == LUME_SCRCPY_STATE_DEVICE);
    CHECK(devs[0].transport == LUME_SCRCPY_TRANSPORT_USB);
    CHECK(strcmp(devs[0].model, "SM_S911B") == 0);
    CHECK(strcmp(devs[0].transport_id, "1") == 0);

    CHECK(strcmp(devs[1].serial, "198.51.100.42:5555") == 0);
    CHECK(devs[1].state == LUME_SCRCPY_STATE_DEVICE);
    CHECK(devs[1].transport == LUME_SCRCPY_TRANSPORT_WIRELESS);
    CHECK(strcmp(devs[1].model, "Pixel_7") == 0);

    CHECK(devs[2].state == LUME_SCRCPY_STATE_OFFLINE);
    CHECK(devs[3].state == LUME_SCRCPY_STATE_UNAUTHORIZED);

    /* 2. Wireless ADB connect / disconnect (IPv4 + bracketed IPv6) + error handling */
    char msg[256] = {0};
    CHECK(lume_scrcpy_adb_connect(&ep, "198.51.100.42", 5555u, msg, sizeof(msg)) == 0);
    CHECK(strstr(msg, "connected to 198.51.100.42:5555") != NULL);
    CHECK(lume_scrcpy_adb_connect(&ep, "2001:db8::42", 5555u, msg, sizeof(msg)) == 0);
    pthread_mutex_lock(&srv.mu);
    CHECK(strcmp(srv.last_connect_cmd, "host:connect:[2001:db8::42]:5555") == 0);
    pthread_mutex_unlock(&srv.mu);
    CHECK(lume_scrcpy_adb_connect(&ep, "198.51.100.99", 5555u, msg, sizeof(msg)) == -ECONNREFUSED);
    CHECK(lume_scrcpy_adb_connect(&ep, "198.51.100.42;id", 5555u, msg, sizeof(msg)) == -EINVAL);
    CHECK(lume_scrcpy_adb_disconnect(&ep, "198.51.100.42", 5555u, msg, sizeof(msg)) == 0);

    /* 3. Port forward (single OKAY, double OKAY, delayed FAIL) + killforward */
    CHECK(lume_scrcpy_adb_forward_scrcpy(&ep, "R5CR123456A", 27183u, 0x1a2b3c4du, err, sizeof(err)) == 0);
    pthread_mutex_lock(&srv.mu);
    CHECK(strcmp(srv.last_forward_cmd,
                 "host-serial:R5CR123456A:forward:tcp:27183;localabstract:scrcpy_1a2b3c4d") == 0);
    srv.double_okay_forward = 1;
    pthread_mutex_unlock(&srv.mu);

    CHECK(lume_scrcpy_adb_forward_scrcpy(&ep, "198.51.100.42:5555", 27184u, 0x000000ffu, err, sizeof(err)) == 0);

    /* Delayed FAIL (40 ms after first OKAY) must be reliably caught (P1-6) */
    pthread_mutex_lock(&srv.mu);
    srv.delayed_fail_forward = 1;
    pthread_mutex_unlock(&srv.mu);
    CHECK(lume_scrcpy_adb_forward_scrcpy(&ep, "R5CR123456A", 27185u, 0x00000002u, err, sizeof(err)) == -EPROTO);
    CHECK(strstr(err, "portbusy") != NULL);
    pthread_mutex_lock(&srv.mu);
    srv.delayed_fail_forward = 0;
    pthread_mutex_unlock(&srv.mu);

    CHECK(lume_scrcpy_adb_killforward(&ep, "R5CR123456A", 27183u, err, sizeof(err)) == 0);
    pthread_mutex_lock(&srv.mu);
    CHECK(strcmp(srv.last_killforward_cmd, "host-serial:R5CR123456A:killforward:tcp:27183") == 0);
    pthread_mutex_unlock(&srv.mu);

    /* Injection rejected in forward/killforward */
    CHECK(lume_scrcpy_adb_forward_scrcpy(&ep, "R5CR123456A:killforward-all", 27183u, 1u, err, sizeof(err)) == -EINVAL);
    CHECK(lume_scrcpy_adb_forward_scrcpy(&ep, "R5CR;rm", 27183u, 1u, err, sizeof(err)) == -EINVAL);
    CHECK(lume_scrcpy_adb_forward_scrcpy(&ep, "R5CR123456A", 27183u, 0x80000001u, err, sizeof(err)) == -EINVAL);

    /* 4. Installed apps via scrcpy-server list_apps=true */
    LumeScrcpyAppEntry apps[16];
    size_t app_count = 0u;
    CHECK(lume_scrcpy_adb_list_apps(&ep, "R5CR123456A", "3.3.4", apps, 16u, &app_count, err, sizeof(err)) == 0);
    CHECK(app_count == 3u);
    CHECK(strcmp(apps[0].package_name, "com.android.settings") == 0 && apps[0].is_system);
    CHECK(strcmp(apps[0].display_label, "Settings") == 0);
    CHECK(strcmp(apps[1].package_name, "md.obsidian") == 0 && !apps[1].is_system);
    CHECK(strcmp(apps[1].display_label, "Obsidian Notes") == 0);
    CHECK(strcmp(apps[2].package_name, "org.example.reader") == 0 && !apps[2].is_system);
    CHECK(strcmp(apps[2].display_label, "Reader App") == 0);

    /* 5. Automatic fallback to pm list packages -3 (and non-masked fallback error) */
    pthread_mutex_lock(&srv.mu);
    srv.list_apps_fallback_mode = 1;
    pthread_mutex_unlock(&srv.mu);
    CHECK(lume_scrcpy_adb_list_apps(&ep, "R5CR123456A", "3.3.4", apps, 16u, &app_count, err, sizeof(err)) == 0);
    CHECK(app_count == 2u);
    CHECK(strcmp(apps[0].package_name, "org.example.alpha") == 0 && !apps[0].is_system);
    CHECK(strcmp(apps[1].package_name, "com.vendor.beta_app") == 0 && !apps[1].is_system);

    pthread_mutex_lock(&srv.mu);
    srv.list_apps_fallback_fail = 1;
    pthread_mutex_unlock(&srv.mu);
    CHECK(lume_scrcpy_adb_list_apps(&ep, "R5CR123456A", "3.3.4", apps, 16u, &app_count, err, sizeof(err)) == -EPROTO);

    /* Stop mock server cleanly: atomic flag + loopback wake connect + join BEFORE close(lfd) (P2-5) */
    atomic_store(&srv.stop, 1);
    int wake_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (wake_fd >= 0) {
        (void)connect(wake_fd, (struct sockaddr *)&addr, sizeof(addr));
        close(wake_fd);
    }
    pthread_join(th, NULL);
    close(lfd);
    pthread_mutex_destroy(&srv.mu);
}

int main(void) {
    test_validators_and_command_builder();
    test_mock_adb_loopback();
    printf("[PASS] test_adb_loopback (2 test suites)\n");
    return 0;
}
