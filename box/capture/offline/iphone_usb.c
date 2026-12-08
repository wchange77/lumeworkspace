/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * iPhone USB ipheth + usbmuxd non-destructive auto-detector.
 * Probes Linux sysfs network interfaces for the kernel ipheth driver, checks
 * carrier and IPv4/IPv6 link readiness, and performs a non-destructive probe
 * against /var/run/usbmuxd (with injectable sysfs/socket/address hooks for CI).
 */

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if !defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE 1
#endif

#include "capture_internal.h"
#include "lume_offline_net.h"

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <limits.h>
#include <netinet/in.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static bool read_sysfs_line(const char* path, char* out, size_t cap) {
    if (!path || !out || cap < 2u) {
        return false;
    }
    out[0] = '\0';
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    ssize_t n = read(fd, out, cap - 1u);
    close(fd);
    if (n <= 0) {
        out[0] = '\0';
        return false;
    }
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ' || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return n > 0;
}

static bool is_ipheth_driver(const char* sysfs_net_dir, const char* ifname) {
    char link_path[512];
    int n = snprintf(link_path, sizeof(link_path), "%s/%s/device/driver", sysfs_net_dir, ifname);
    if (n <= 0 || (size_t)n >= sizeof(link_path)) {
        return false;
    }
    char target[256];
    ssize_t rlen = readlink(link_path, target, sizeof(target) - 1u);
    if (rlen > 0) {
        target[rlen] = '\0';
        const char* base = strrchr(target, '/');
        base = base ? (base + 1) : target;
        return strcmp(base, "ipheth") == 0;
    }
    /* Fallback for read-only test fixtures where driver is stored as a plain file. */
    char drv[64];
    if (read_sysfs_line(link_path, drv, sizeof(drv))) {
        return strcmp(drv, "ipheth") == 0;
    }
    return false;
}

static int probe_os_iface_addrs(const char* ifname,
                                char* out_ipv4,
                                size_t ipv4_cap,
                                char* out_ipv6,
                                size_t ipv6_cap) {
    if (out_ipv4 && ipv4_cap > 0u) {
        out_ipv4[0] = '\0';
    }
    if (out_ipv6 && ipv6_cap > 0u) {
        out_ipv6[0] = '\0';
    }
    struct ifaddrs* ifa = NULL;
    if (getifaddrs(&ifa) != 0 || !ifa) {
        return -errno;
    }
    for (struct ifaddrs* cur = ifa; cur != NULL; cur = cur->ifa_next) {
        if (!cur->ifa_name || !cur->ifa_addr || strcmp(cur->ifa_name, ifname) != 0) {
            continue;
        }
        if (cur->ifa_addr->sa_family == AF_INET && out_ipv4 && out_ipv4[0] == '\0') {
            const struct sockaddr_in* sin = (const struct sockaddr_in*)cur->ifa_addr;
            (void)inet_ntop(AF_INET, &sin->sin_addr, out_ipv4, (socklen_t)ipv4_cap);
        } else if (cur->ifa_addr->sa_family == AF_INET6 && out_ipv6 && out_ipv6[0] == '\0') {
            const struct sockaddr_in6* sin6 = (const struct sockaddr_in6*)cur->ifa_addr;
            (void)inet_ntop(AF_INET6, &sin6->sin6_addr, out_ipv6, (socklen_t)ipv6_cap);
        }
    }
    freeifaddrs(ifa);
    return 0;
}

static uint32_t clamp_timeout_ms(uint32_t timeout_ms) {
    if (timeout_ms == 0u) {
        return 200u;
    }
    if (timeout_ms > (uint32_t)INT_MAX) {
        return (uint32_t)INT_MAX;
    }
    return timeout_ms;
}

static int poll_fd_until(int fd, short events, uint64_t deadline_ms, short* out_revents) {
    for (;;) {
        uint64_t now = lume_capture_now_ms();
        if (now >= deadline_ms) {
            return -ETIMEDOUT;
        }
        uint64_t rem_u64 = deadline_ms - now;
        int rem = (rem_u64 > (uint64_t)INT_MAX) ? INT_MAX : (int)rem_u64;
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = events;
        pfd.revents = 0;
        int prc = poll(&pfd, 1, rem);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -errno;
        }
        if (prc == 0) {
            return -ETIMEDOUT;
        }
        if (out_revents) {
            *out_revents = pfd.revents;
        }
        return 0;
    }
}

static int connect_unix_timeout(const char* sock_path, uint32_t timeout_ms, int* out_fd) {
    if (!sock_path || !out_fd) {
        return -EINVAL;
    }
    *out_fd = -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    if (strlen(sock_path) >= sizeof(addr.sun_path)) {
        return -ENAMETOOLONG;
    }
    addr.sun_family = AF_UNIX;
    (void)snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        return -errno;
    }
#if defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    int fl = fcntl(fd, F_GETFL);
    if (fl >= 0) {
        (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
    int fl_fd = fcntl(fd, F_GETFD);
    if (fl_fd >= 0) {
        (void)fcntl(fd, F_SETFD, fl_fd | FD_CLOEXEC);
    }

    int rc = connect(fd, (const struct sockaddr*)&addr, (socklen_t)sizeof(addr));
    if (rc != 0 && errno != EINPROGRESS) {
        int err = -errno;
        close(fd);
        return err;
    }
    if (rc != 0) {
        uint64_t deadline = lume_capture_now_ms() + (uint64_t)clamp_timeout_ms(timeout_ms);
        int prc = poll_fd_until(fd, POLLOUT, deadline, NULL);
        if (prc != 0) {
            close(fd);
            return prc;
        }
        int so_err = 0;
        socklen_t slen = sizeof(so_err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0 || so_err != 0) {
            close(fd);
            return so_err ? -so_err : -ECONNREFUSED;
        }
    }

    *out_fd = fd;
    return 0;
}

static void put_le32(uint8_t p[4], uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_le32(const uint8_t p[4]) {
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static int read_exact_deadline(int fd, uint8_t* dst, size_t len, uint64_t deadline_ms) {
    size_t got = 0u;
    while (got < len) {
        int prc = poll_fd_until(fd, POLLIN, deadline_ms, NULL);
        if (prc != 0) {
            return prc;
        }
        ssize_t n = recv(fd, dst + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -ECONNRESET;
        }
        got += (size_t)n;
    }
    return 0;
}

/* Sends a read-only usbmuxd v1 ListDevices plist request and counts DeviceID entries. */
static int probe_usbmuxd_list_devices(int fd, uint32_t timeout_ms, uint32_t* out_count) {
    static const char k_req_plist[] =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
        "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\"><dict>"
        "<key>ClientVersionString</key><string>lume-offline-net</string>"
        "<key>MessageType</key><string>ListDevices</string>"
        "<key>ProgName</key><string>lume-offline-net</string>"
        "</dict></plist>";

    size_t body_len = sizeof(k_req_plist) - 1u;
    uint32_t total_len = (uint32_t)(16u + body_len);
    uint8_t hdr[16];
    put_le32(hdr + 0, total_len);
    put_le32(hdr + 4, 1u); /* usbmuxd protocol v1 (plist) */
    put_le32(hdr + 8, 8u); /* MESSAGE_PLIST */
    put_le32(hdr + 12, 1u); /* tag */

    uint8_t pkt[512];
    if (total_len > sizeof(pkt)) {
        return -EMSGSIZE;
    }
    memcpy(pkt, hdr, 16u);
    memcpy(pkt + 16u, k_req_plist, body_len);

    uint64_t deadline = lume_capture_now_ms() + (uint64_t)clamp_timeout_ms(timeout_ms);
    size_t sent = 0u;
    while (sent < total_len) {
        int prc = poll_fd_until(fd, POLLOUT, deadline, NULL);
        if (prc != 0) {
            return prc;
        }
        ssize_t n = send(fd, pkt + sent, total_len - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) {
                continue;
            }
            return (n < 0) ? -errno : -EIO;
        }
        sent += (size_t)n;
    }

    uint8_t rhdr[16];
    int rrc = read_exact_deadline(fd, rhdr, sizeof(rhdr), deadline);
    if (rrc != 0) {
        return rrc;
    }
    uint32_t rlen = get_le32(rhdr + 0);
    uint32_t rver = get_le32(rhdr + 4);
    uint32_t rtype = get_le32(rhdr + 8);
    uint32_t rtag = get_le32(rhdr + 12);
    if (rlen < 16u || rlen > 16384u || rver != 1u || rtype != 8u || rtag != 1u) {
        return -EBADMSG;
    }
    size_t payload_len = (size_t)(rlen - 16u);
    char* body = (char*)malloc(payload_len + 1u);
    if (!body) {
        return -ENOMEM;
    }
    rrc = read_exact_deadline(fd, (uint8_t*)body, payload_len, deadline);
    if (rrc != 0) {
        free(body);
        return rrc;
    }
    body[payload_len] = '\0';

    if (strstr(body, "<plist") == NULL) {
        free(body);
        return -EBADMSG;
    }

    uint32_t count = 0u;
    const char* p = body;
    while ((p = strstr(p, "<key>DeviceID</key>")) != NULL) {
        count++;
        p += 19;
    }
    free(body);
    *out_count = count;
    return 0;
}

int lume_offline_probe_iphone_usb(const LumeIphoneProbeConfig* cfg, LumeIphoneUsbStatus* out) {
    if (!out) {
        return -EINVAL;
    }
    memset(out, 0, sizeof(*out));

    const char* sysfs_dir = (cfg && cfg->sysfs_net_dir) ? cfg->sysfs_net_dir : "/sys/class/net";
    const char* usbmuxd_path = (cfg && cfg->usbmuxd_socket_path) ? cfg->usbmuxd_socket_path : "/var/run/usbmuxd";
    uint32_t timeout_ms = (cfg && cfg->socket_timeout_ms) ? cfg->socket_timeout_ms : 200u;
    bool probe_plist = cfg ? cfg->probe_usbmuxd_plist : true;

    DIR* dir = opendir(sysfs_dir);
    if (dir) {
        struct dirent* ent;
        while ((ent = readdir(dir)) != NULL && out->iface_count < LUME_OFFLINE_MAX_IFACES) {
            if (!lume_capture_valid_ifname(ent->d_name)) {
                continue;
            }
            if (!is_ipheth_driver(sysfs_dir, ent->d_name)) {
                continue;
            }

            LumeIphoneIphethIface* item = &out->ifaces[out->iface_count];
            memset(item, 0, sizeof(*item));
            int in = snprintf(item->ifname, sizeof(item->ifname), "%s", ent->d_name);
            if (in <= 0 || (size_t)in >= sizeof(item->ifname)) {
                continue;
            }

            char pbuf[512];
            char val[64];
            int pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/carrier", sysfs_dir, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(pbuf) && read_sysfs_line(pbuf, val, sizeof(val))) {
                item->carrier_up = (strcmp(val, "1") == 0);
            }
            pn = snprintf(pbuf, sizeof(pbuf), "%s/%s/address", sysfs_dir, ent->d_name);
            if (pn > 0 && (size_t)pn < sizeof(pbuf)) {
                (void)read_sysfs_line(pbuf, item->mac, sizeof(item->mac));
            }

            if (cfg && cfg->addr_fn) {
                (void)cfg->addr_fn(cfg->addr_ctx, item->ifname,
                                   item->ipv4, sizeof(item->ipv4),
                                   item->ipv6, sizeof(item->ipv6));
            } else {
                (void)probe_os_iface_addrs(item->ifname,
                                           item->ipv4, sizeof(item->ipv4),
                                           item->ipv6, sizeof(item->ipv6));
            }
            item->ipv4_ready = (item->ipv4[0] != '\0');
            item->ipv6_ready = (item->ipv6[0] != '\0');
            item->link_ready = item->carrier_up && (item->ipv4_ready || item->ipv6_ready);
            if (item->link_ready) {
                out->ready = true;
            }
            out->iface_count++;
        }
        closedir(dir);
    }

    struct stat st;
    if (usbmuxd_path && stat(usbmuxd_path, &st) == 0 && S_ISSOCK(st.st_mode)) {
        out->usbmuxd_socket_present = true;
        int sfd = -1;
        if (connect_unix_timeout(usbmuxd_path, timeout_ms, &sfd) == 0) {
            out->usbmuxd_reachable = true;
            if (probe_plist) {
                uint32_t dev_cnt = 0u;
                if (probe_usbmuxd_list_devices(sfd, timeout_ms, &dev_cnt) == 0) {
                    out->usbmuxd_device_count = dev_cnt;
                    if (dev_cnt > 0u) {
                        out->ready = true;
                    }
                }
            }
            close(sfd);
        }
    }

    return 0;
}

int lume_offline_format_iphone_usb_json(const LumeIphoneUsbStatus* st,
                                        char* out,
                                        size_t out_cap,
                                        size_t* out_len) {
    if (!st || !out || out_cap < 64u) {
        return -EINVAL;
    }
    size_t pos = 0u;
    int n = snprintf(out + pos, out_cap - pos,
                     "{\"ready\":%s,\"usbmuxd_present\":%s,\"usbmuxd_reachable\":%s,"
                     "\"usbmuxd_device_count\":%u,\"ipheth_interfaces\":[",
                     st->ready ? "true" : "false",
                     st->usbmuxd_socket_present ? "true" : "false",
                     st->usbmuxd_reachable ? "true" : "false",
                     (unsigned)st->usbmuxd_device_count);
    if (n < 0 || (size_t)n >= out_cap - pos) {
        return -ENOBUFS;
    }
    pos += (size_t)n;

    for (size_t i = 0u; i < st->iface_count; ++i) {
        const LumeIphoneIphethIface* f = &st->ifaces[i];
        char e_if[LUME_OFFLINE_IFNAME_MAX * 2u];
        char e_mac[LUME_OFFLINE_MAC_STR_MAX * 2u];
        char e_v4[LUME_OFFLINE_ADDR_STR_MAX * 2u];
        char e_v6[LUME_OFFLINE_ADDR_STR_MAX * 2u];
        (void)lume_capture_json_escape(e_if, sizeof(e_if), f->ifname, strlen(f->ifname));
        (void)lume_capture_json_escape(e_mac, sizeof(e_mac), f->mac, strlen(f->mac));
        (void)lume_capture_json_escape(e_v4, sizeof(e_v4), f->ipv4, strlen(f->ipv4));
        (void)lume_capture_json_escape(e_v6, sizeof(e_v6), f->ipv6, strlen(f->ipv6));
        n = snprintf(out + pos, out_cap - pos,
                     "%s{\"ifname\":\"%s\",\"mac\":\"%s\",\"carrier_up\":%s,"
                     "\"ipv4\":\"%s\",\"ipv6\":\"%s\",\"link_ready\":%s}",
                     i ? "," : "",
                     e_if, e_mac,
                     f->carrier_up ? "true" : "false",
                     e_v4, e_v6,
                     f->link_ready ? "true" : "false");
        if (n < 0 || (size_t)n >= out_cap - pos) {
            return -ENOBUFS;
        }
        pos += (size_t)n;
    }

    n = snprintf(out + pos, out_cap - pos, "]}");
    if (n < 0 || (size_t)n >= out_cap - pos) {
        return -ENOBUFS;
    }
    pos += (size_t)n;
    if (out_len) {
        *out_len = pos;
    }
    return 0;
}
