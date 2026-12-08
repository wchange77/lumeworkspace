/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Automatic ESP32-S3 TinyUSB (hw/esp-hid) discovery, strict path validation,
 * Contract 3 input.event -> hw/esp-hid binary frame translation, and
 * guaranteed anti-stuck-key LUME_EHID_CMD_RELEASE_ALL invariant.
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
#include "lume_capture_esp_hid.h"
#include "lume_ehid_frame.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

/* ---- Safe Serial Device Path Validation ---- */

static bool has_prefix(const char* s, const char* prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static bool is_strict_digits_1_to_4(const char* s) {
    if (!s || s[0] == '\0') {
        return false;
    }
    size_t n = 0u;
    for (const char* p = s; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') {
            return false;
        }
        n++;
        if (n > 4u) {
            return false;
        }
    }
    return n >= 1u;
}

static bool is_single_nonempty_segment(const char* s) {
    return s != NULL && s[0] != '\0' && strchr(s, '/') == NULL;
}

static bool is_linux_usb_tty_node(const char* path) {
    if (!path) {
        return false;
    }
    if (has_prefix(path, "/dev/ttyACM")) {
        return is_strict_digits_1_to_4(path + strlen("/dev/ttyACM"));
    }
    if (has_prefix(path, "/dev/ttyUSB")) {
        return is_strict_digits_1_to_4(path + strlen("/dev/ttyUSB"));
    }
    return false;
}

bool lume_capture_esp_hid_validate_path(const char* path, bool allow_pty_paths) {
    if (!path || path[0] != '/') {
        return false;
    }
    size_t len = strlen(path);
    if (len < 5u || len >= LUME_CAPTURE_ESP_HID_PATH_MAX) {
        return false;
    }

    /* Block traversal (".."), double slashes, control bytes, whitespace, and shell metachars. */
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)path[i];
        if (c <= 0x20u || c >= 0x7Fu) {
            return false;
        }
        bool allowed = (c >= 'a' && c <= 'z') ||
                       (c >= 'A' && c <= 'Z') ||
                       (c >= '0' && c <= '9') ||
                       c == '/' || c == '.' || c == '-' || c == '_' || c == ':' || c == '+';
        if (!allowed) {
            return false;
        }
        if (c == '/' && i + 1u < len && path[i + 1u] == '/') {
            return false;
        }
        if (c == '.' && i + 1u < len && path[i + 1u] == '.') {
            return false;
        }
    }

    if (has_prefix(path, "/dev/ttyACM")) {
        return is_strict_digits_1_to_4(path + strlen("/dev/ttyACM"));
    }
    if (has_prefix(path, "/dev/ttyUSB")) {
        return is_strict_digits_1_to_4(path + strlen("/dev/ttyUSB"));
    }
    if (has_prefix(path, "/dev/serial/by-id/")) {
        return is_single_nonempty_segment(path + strlen("/dev/serial/by-id/"));
    }
    if (has_prefix(path, "/dev/cu.usbmodem")) {
        return is_single_nonempty_segment(path + strlen("/dev/cu.usbmodem"));
    }
    if (has_prefix(path, "/dev/cu.usbserial")) {
        return is_single_nonempty_segment(path + strlen("/dev/cu.usbserial"));
    }
    if (allow_pty_paths) {
        if (has_prefix(path, "/dev/pts/")) {
            return is_strict_digits_1_to_4(path + strlen("/dev/pts/"));
        }
        if (has_prefix(path, "/dev/ttys")) {
            return is_single_nonempty_segment(path + strlen("/dev/ttys"));
        }
    }
    return false;
}

/* ---- Small Sysfs / Directory Helpers ---- */

static bool read_small_text_file(const char* path, char* out, size_t cap) {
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

static bool parse_hex_u16(const char* s, uint16_t* out) {
    if (!s || s[0] == '\0' || !out) {
        return false;
    }
    char* end = NULL;
    errno = 0;
    unsigned long v = strtoul(s, &end, 16);
    if (errno != 0 || !end || *end != '\0' || v > 0xFFFFul) {
        return false;
    }
    *out = (uint16_t)v;
    return true;
}

static uint32_t score_usb_device(uint16_t vid,
                                 uint16_t pid,
                                 const char* manufacturer,
                                 const char* product,
                                 const char* extra_name) {
    uint32_t score = 0u;
    if (vid == LUME_CAPTURE_ESP_VID_ESPRESSIF && pid == LUME_CAPTURE_ESP_PID_LUME_HID) {
        score += 100u;
    } else if (vid == LUME_CAPTURE_ESP_VID_ESPRESSIF) {
        score += 60u;
    } else if (vid == 0xCAFEu) {
        /* TinyUSB open-source development VID */
        score += 40u;
    }

    const char* texts[3] = {manufacturer, product, extra_name};
    for (size_t i = 0u; i < 3u; ++i) {
        if (!texts[i] || texts[i][0] == '\0') {
            continue;
        }
        if (lume_capture_strcasestr_ascii(texts[i], "esp-hid") ||
            lume_capture_strcasestr_ascii(texts[i], "lumeworkspace") ||
            lume_capture_strcasestr_ascii(texts[i], "lume")) {
            score += 50u;
        }
        if (lume_capture_strcasestr_ascii(texts[i], "esp32") ||
            lume_capture_strcasestr_ascii(texts[i], "espressif") ||
            lume_capture_strcasestr_ascii(texts[i], "tinyusb")) {
            score += 30u;
        }
    }
    return score;
}

static void add_or_update_candidate(LumeEspHidDeviceInfo* devs,
                                    size_t max_devs,
                                    size_t* count,
                                    const LumeEspHidDeviceInfo* cand) {
    if (!devs || !count || !cand) {
        return;
    }
    for (size_t i = 0u; i < *count; ++i) {
        if (strcmp(devs[i].dev_path, cand->dev_path) == 0) {
            if (cand->match_score > devs[i].match_score) {
                devs[i].match_score = cand->match_score;
            }
            if (devs[i].vid == 0u && cand->vid != 0u) {
                devs[i].vid = cand->vid;
                devs[i].pid = cand->pid;
            }
            if (devs[i].manufacturer[0] == '\0' && cand->manufacturer[0] != '\0') {
                (void)snprintf(devs[i].manufacturer, sizeof(devs[i].manufacturer), "%s", cand->manufacturer);
            }
            if (devs[i].product[0] == '\0' && cand->product[0] != '\0') {
                (void)snprintf(devs[i].product, sizeof(devs[i].product), "%s", cand->product);
            }
            return;
        }
    }
    if (*count < max_devs) {
        devs[*count] = *cand;
        (*count)++;
    }
}

static void scan_linux_sysfs_tty(const char* sysfs_tty_dir,
                                 bool allow_pty,
                                 LumeEspHidDeviceInfo* out_devs,
                                 size_t max_devs,
                                 size_t* count) {
    DIR* dir = opendir(sysfs_tty_dir);
    if (!dir) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        const char* name = ent->d_name;
        if (!has_prefix(name, "ttyACM") && !has_prefix(name, "ttyUSB")) {
            continue;
        }
        char dev_path[LUME_CAPTURE_ESP_HID_PATH_MAX];
        int n = snprintf(dev_path, sizeof(dev_path), "/dev/%s", name);
        if (n <= 0 || (size_t)n >= sizeof(dev_path) ||
            !lume_capture_esp_hid_validate_path(dev_path, allow_pty)) {
            continue;
        }

        /* Walk up at most 3 directories from <sysfs>/<tty>/device to locate USB idVendor/idProduct. */
        static const char* const k_rel_parents[4] = {
            "device",
            "device/..",
            "device/../..",
            "device/../../.."
        };
        uint16_t vid = 0u;
        uint16_t pid = 0u;
        char mfg[LUME_CAPTURE_ESP_HID_STR_MAX] = {0};
        char prod[LUME_CAPTURE_ESP_HID_STR_MAX] = {0};
        char itf[LUME_CAPTURE_ESP_HID_STR_MAX] = {0};

        for (size_t lvl = 0u; lvl < 4u; ++lvl) {
            char attr_path[512];
            char buf[64];
            int an;
            if (vid == 0u) {
                an = snprintf(attr_path, sizeof(attr_path), "%s/%s/%s/idVendor",
                              sysfs_tty_dir, name, k_rel_parents[lvl]);
                if (an > 0 && (size_t)an < sizeof(attr_path) &&
                    read_small_text_file(attr_path, buf, sizeof(buf))) {
                    (void)parse_hex_u16(buf, &vid);
                }
            }
            if (pid == 0u) {
                an = snprintf(attr_path, sizeof(attr_path), "%s/%s/%s/idProduct",
                              sysfs_tty_dir, name, k_rel_parents[lvl]);
                if (an > 0 && (size_t)an < sizeof(attr_path) &&
                    read_small_text_file(attr_path, buf, sizeof(buf))) {
                    (void)parse_hex_u16(buf, &pid);
                }
            }
            if (mfg[0] == '\0') {
                an = snprintf(attr_path, sizeof(attr_path), "%s/%s/%s/manufacturer",
                              sysfs_tty_dir, name, k_rel_parents[lvl]);
                if (an > 0 && (size_t)an < sizeof(attr_path)) {
                    (void)read_small_text_file(attr_path, mfg, sizeof(mfg));
                }
            }
            if (prod[0] == '\0') {
                an = snprintf(attr_path, sizeof(attr_path), "%s/%s/%s/product",
                              sysfs_tty_dir, name, k_rel_parents[lvl]);
                if (an > 0 && (size_t)an < sizeof(attr_path)) {
                    (void)read_small_text_file(attr_path, prod, sizeof(prod));
                }
            }
            if (itf[0] == '\0') {
                an = snprintf(attr_path, sizeof(attr_path), "%s/%s/%s/interface",
                              sysfs_tty_dir, name, k_rel_parents[lvl]);
                if (an > 0 && (size_t)an < sizeof(attr_path)) {
                    (void)read_small_text_file(attr_path, itf, sizeof(itf));
                }
            }
        }

        uint32_t score = score_usb_device(vid, pid, mfg, prod, itf);
        if (score == 0u) {
            continue;
        }
        LumeEspHidDeviceInfo cand;
        memset(&cand, 0, sizeof(cand));
        (void)snprintf(cand.dev_path, sizeof(cand.dev_path), "%s", dev_path);
        (void)snprintf(cand.manufacturer, sizeof(cand.manufacturer), "%s", mfg);
        (void)snprintf(cand.product, sizeof(cand.product), "%s", prod[0] ? prod : itf);
        cand.vid = vid;
        cand.pid = pid;
        cand.match_score = score;
        add_or_update_candidate(out_devs, max_devs, count, &cand);
    }
    closedir(dir);
}

static void scan_linux_by_id(const char* by_id_dir,
                             bool allow_pty,
                             LumeEspHidDeviceInfo* out_devs,
                             size_t max_devs,
                             size_t* count) {
    DIR* dir = opendir(by_id_dir);
    if (!dir) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        const char* name = ent->d_name;
        if (name[0] == '.') {
            continue;
        }
        uint32_t score = score_usb_device(0u, 0u, NULL, NULL, name);
        if (score == 0u) {
            continue;
        }

        char full[512];
        int n = snprintf(full, sizeof(full), "%s/%s", by_id_dir, name);
        if (n <= 0 || (size_t)n >= sizeof(full)) {
            continue;
        }

        char chosen_path[LUME_CAPTURE_ESP_HID_PATH_MAX] = {0};
        char link_target[256];
        ssize_t rlen = readlink(full, link_target, sizeof(link_target) - 1u);
        if (rlen > 0) {
            link_target[rlen] = '\0';
            const char* base = strrchr(link_target, '/');
            base = base ? (base + 1) : link_target;
            if (has_prefix(base, "ttyACM") || has_prefix(base, "ttyUSB")) {
                int cn = snprintf(chosen_path, sizeof(chosen_path), "/dev/%s", base);
                if (cn <= 0 || (size_t)cn >= sizeof(chosen_path)) {
                    chosen_path[0] = '\0';
                }
            }
        }
        if (chosen_path[0] == '\0' && strcmp(by_id_dir, "/dev/serial/by-id") == 0) {
            int cn = snprintf(chosen_path, sizeof(chosen_path), "/dev/serial/by-id/%s", name);
            if (cn <= 0 || (size_t)cn >= sizeof(chosen_path)) {
                continue;
            }
        }
        if (!lume_capture_esp_hid_validate_path(chosen_path, allow_pty)) {
            continue;
        }

        LumeEspHidDeviceInfo cand;
        memset(&cand, 0, sizeof(cand));
        (void)snprintf(cand.dev_path, sizeof(cand.dev_path), "%s", chosen_path);
        (void)snprintf(cand.product, sizeof(cand.product), "%.*s",
                       (int)(sizeof(cand.product) - 1u), name);
        cand.match_score = score;
        add_or_update_candidate(out_devs, max_devs, count, &cand);
    }
    closedir(dir);
}

static void scan_macos_dev(const char* dev_dir,
                           bool allow_pty,
                           LumeEspHidDeviceInfo* out_devs,
                           size_t max_devs,
                           size_t* count) {
    DIR* dir = opendir(dev_dir);
    if (!dir) {
        return;
    }
    struct dirent* ent;
    while ((ent = readdir(dir)) != NULL) {
        const char* name = ent->d_name;
        if (!has_prefix(name, "cu.usbmodem")) {
            continue;
        }
        char dev_path[LUME_CAPTURE_ESP_HID_PATH_MAX];
        int n = snprintf(dev_path, sizeof(dev_path), "/dev/%s", name);
        if (n <= 0 || (size_t)n >= sizeof(dev_path) ||
            !lume_capture_esp_hid_validate_path(dev_path, allow_pty)) {
            continue;
        }
        LumeEspHidDeviceInfo cand;
        memset(&cand, 0, sizeof(cand));
        (void)snprintf(cand.dev_path, sizeof(cand.dev_path), "%s", dev_path);
        (void)snprintf(cand.product, sizeof(cand.product), "USB CDC Modem (%.*s)",
                       (int)(sizeof(cand.product) - 18u), name);
        cand.match_score = 30u + score_usb_device(0u, 0u, NULL, NULL, name);
        add_or_update_candidate(out_devs, max_devs, count, &cand);
    }
    closedir(dir);
}

static int compare_esp_devs(const void* a, const void* b) {
    const LumeEspHidDeviceInfo* da = (const LumeEspHidDeviceInfo*)a;
    const LumeEspHidDeviceInfo* db = (const LumeEspHidDeviceInfo*)b;
    if (db->match_score != da->match_score) {
        return (db->match_score > da->match_score) ? 1 : -1;
    }
    return strcmp(da->dev_path, db->dev_path);
}

int lume_capture_esp_hid_discover(const LumeEspHidHooks* hooks,
                                  LumeEspHidDeviceInfo* out_devs,
                                  size_t max_devs,
                                  size_t* out_count) {
    if (!out_count) {
        return -EINVAL;
    }
    *out_count = 0u;
    if (max_devs > 0u && !out_devs) {
        return -EINVAL;
    }

    bool allow_pty = hooks ? hooks->allow_pty_paths : false;

    if (hooks && hooks->scan_fn) {
        LumeEspHidDeviceInfo raw[LUME_CAPTURE_ESP_HID_MAX_DEVS];
        size_t raw_cap = (max_devs < LUME_CAPTURE_ESP_HID_MAX_DEVS) ? max_devs : LUME_CAPTURE_ESP_HID_MAX_DEVS;
        size_t raw_n = 0u;
        int rc = hooks->scan_fn(hooks->ctx, raw, raw_cap, &raw_n);
        if (rc != 0) {
            return rc;
        }
        size_t accepted = 0u;
        for (size_t i = 0u; i < raw_n && i < raw_cap && accepted < max_devs; ++i) {
            if (!lume_capture_esp_hid_validate_path(raw[i].dev_path, allow_pty)) {
                continue;
            }
            out_devs[accepted++] = raw[i];
        }
        if (accepted > 1u) {
            qsort(out_devs, accepted, sizeof(out_devs[0]), compare_esp_devs);
        }
        *out_count = accepted;
        return 0;
    }

    size_t found = 0u;
    bool custom_roots = hooks && (hooks->linux_sysfs_tty_dir || hooks->linux_by_id_dir || hooks->macos_dev_dir);

    if (custom_roots) {
        if (hooks->linux_sysfs_tty_dir) {
            scan_linux_sysfs_tty(hooks->linux_sysfs_tty_dir, allow_pty, out_devs, max_devs, &found);
        }
        if (hooks->linux_by_id_dir) {
            scan_linux_by_id(hooks->linux_by_id_dir, allow_pty, out_devs, max_devs, &found);
        }
        if (hooks->macos_dev_dir) {
            scan_macos_dev(hooks->macos_dev_dir, allow_pty, out_devs, max_devs, &found);
        }
    } else {
#if defined(__linux__)
        scan_linux_sysfs_tty("/sys/class/tty", allow_pty, out_devs, max_devs, &found);
        scan_linux_by_id("/dev/serial/by-id", allow_pty, out_devs, max_devs, &found);
#elif defined(__APPLE__)
        scan_macos_dev("/dev", allow_pty, out_devs, max_devs, &found);
#endif
    }

    if (found > 1u) {
        qsort(out_devs, found, sizeof(out_devs[0]), compare_esp_devs);
    }
    *out_count = found;
    return 0;
}

/* ---- Raw Serial Transport Helpers ---- */

static int open_serial_tty_raw(const char* path, int* out_fd) {
    char resolved[PATH_MAX];
    const char* open_path = path;
    if (has_prefix(path, "/dev/serial/by-id/")) {
        if (!realpath(path, resolved)) {
            return -errno;
        }
        if (!is_linux_usb_tty_node(resolved)) {
            return -EACCES;
        }
        open_path = resolved;
    }

    int fd = open(open_path, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) {
        return -errno;
    }

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISCHR(st.st_mode) || isatty(fd) != 1) {
        close(fd);
        return -ENOTTY;
    }

    struct termios tio;
    if (tcgetattr(fd, &tio) != 0) {
        close(fd);
        return -ENOTTY;
    }
    tio.c_iflag &= ~(unsigned long)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    tio.c_oflag &= ~(unsigned long)OPOST;
    tio.c_lflag &= ~(unsigned long)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    tio.c_cflag &= ~(unsigned long)(CSIZE | PARENB);
    tio.c_cflag |= (CS8 | CLOCAL | CREAD);
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;
    (void)cfsetispeed(&tio, B115200);
    (void)cfsetospeed(&tio, B115200);
    if (tcsetattr(fd, TCSANOW, &tio) != 0) {
        int err = -errno;
        close(fd);
        return err;
    }

    *out_fd = fd;
    return 0;
}

static int write_fd_exact(int fd, const uint8_t* data, size_t len) {
    size_t sent = 0u;
    uint64_t deadline = lume_capture_now_ms() + 500u;
    while (sent < len) {
        uint64_t now = lume_capture_now_ms();
        if (now >= deadline) {
            return -ETIMEDOUT;
        }
        uint64_t rem_u64 = deadline - now;
        int rem = (rem_u64 > (uint64_t)INT_MAX) ? INT_MAX : (int)rem_u64;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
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
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            return -EIO;
        }
        ssize_t n = write(fd, data + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            return -errno;
        }
        if (n == 0) {
            return -EIO;
        }
        sent += (size_t)n;
    }
    return 0;
}

static ssize_t binder_read_nonblock(LumeCaptureEspHidBinder* binder, uint8_t* buf, size_t cap) {
    if (!binder || !binder->open || !buf || cap == 0u) {
        return 0;
    }
    if (binder->hooks.read_fn) {
        return binder->hooks.read_fn(binder->hooks.ctx, buf, cap);
    }
    if (binder->serial_fd < 0) {
        return 0;
    }
    struct pollfd pfd;
    pfd.fd = binder->serial_fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int prc;
    do {
        prc = poll(&pfd, 1, 0);
    } while (prc < 0 && errno == EINTR);
    if (prc <= 0) {
        return (prc < 0) ? -errno : 0;
    }
    if ((pfd.revents & POLLIN) == 0) {
        if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
            return -EIO;
        }
        return 0;
    }
    ssize_t n;
    do {
        n = read(binder->serial_fd, buf, cap);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -errno;
    }
    if (n == 0) {
        return -EIO;
    }
    return n;
}

int lume_capture_esp_hid_poll_replies(LumeCaptureEspHidBinder* binder) {
    if (!binder || !binder->open) {
        return 0;
    }
    int read_err = 0;
    uint8_t buf[64];
    for (unsigned pass = 0u; pass < 16u; pass++) {
        ssize_t n = binder_read_nonblock(binder, buf, sizeof(buf));
        if (n < 0) {
            read_err = (int)n;
            break;
        }
        if (n == 0) {
            break;
        }
        for (ssize_t i = 0; i < n; i++) {
            uint8_t cmd = 0u;
            const uint8_t* data = NULL;
            size_t dlen = 0u;
            int frc = lume_ehid_stream_byte(&binder->rx_stream, buf[i], &cmd, &data, &dlen);
            if (frc > 0 && cmd == LUME_EHID_CMD_NAK && dlen >= 2u &&
                data[1] == LUME_EHID_NAK_NOT_READY) {
                binder->pending_nak_unlock = true;
            }
        }
    }
    if (binder->pending_nak_unlock && !binder->in_nak_recovery) {
        binder->in_nak_recovery = true;
        int rrc = lume_capture_esp_hid_release_all(binder, LUME_ESPHID_RELEASE_NAK_RECOVERY);
        binder->in_nak_recovery = false;
        if (rrc != 0) {
            /* Keep pending_nak_unlock true so the next tick/heartbeat/input retries RELEASE_ALL. */
            return rrc;
        }
        binder->pending_nak_unlock = false;
        binder->nak_not_ready_recoveries++;
        return (read_err < 0) ? read_err : 1;
    }
    return read_err;
}

static int binder_write_frame(LumeCaptureEspHidBinder* binder, const uint8_t* frame, size_t len) {
    if (!binder || !binder->open || !frame || len == 0u) {
        return -ENOTCONN;
    }
    int rc;
    if (binder->hooks.write_fn) {
        rc = binder->hooks.write_fn(binder->hooks.ctx, frame, len);
    } else if (binder->serial_fd >= 0) {
        rc = write_fd_exact(binder->serial_fd, frame, len);
    } else {
        return -ENOTCONN;
    }
    if (rc == 0) {
        binder->frames_sent++;
    }
    return rc;
}

/* ---- Public Binder API ---- */

void lume_capture_esp_hid_init(LumeCaptureEspHidBinder* binder, const LumeEspHidHooks* hooks) {
    if (!binder) {
        return;
    }
    memset(binder, 0, sizeof(*binder));
    binder->serial_fd = -1;
    lume_ehid_bridge_init(&binder->bridge);
    if (hooks) {
        binder->hooks = *hooks;
    }
}

int lume_capture_esp_hid_auto_bind(LumeCaptureEspHidBinder* binder,
                                   uint32_t tile_id,
                                   const char* explicit_path) {
    if (!binder || tile_id == 0u) {
        return -EINVAL;
    }
    if (binder->open) {
        lume_capture_esp_hid_close(binder);
    }

    char chosen_path[LUME_CAPTURE_ESP_HID_PATH_MAX] = {0};
    if (explicit_path && explicit_path[0] != '\0') {
        if (!lume_capture_esp_hid_validate_path(explicit_path, binder->hooks.allow_pty_paths)) {
            return -EINVAL;
        }
        (void)snprintf(chosen_path, sizeof(chosen_path), "%s", explicit_path);
    } else {
        LumeEspHidDeviceInfo devs[LUME_CAPTURE_ESP_HID_MAX_DEVS];
        size_t count = 0u;
        int drc = lume_capture_esp_hid_discover(&binder->hooks, devs, LUME_CAPTURE_ESP_HID_MAX_DEVS, &count);
        if (drc != 0) {
            return drc;
        }
        if (count == 0u) {
            return -ENOENT;
        }
        (void)snprintf(chosen_path, sizeof(chosen_path), "%s", devs[0].dev_path);
    }

    if (binder->hooks.open_fn) {
        int orc = binder->hooks.open_fn(binder->hooks.ctx, chosen_path);
        if (orc != 0) {
            return orc;
        }
    } else {
        int orc = open_serial_tty_raw(chosen_path, &binder->serial_fd);
        if (orc != 0) {
            return orc;
        }
    }

    binder->open = true;
    binder->bound = true;
    binder->bound_tile_id = tile_id;
    binder->pending_nak_unlock = false;
    (void)snprintf(binder->bound_path, sizeof(binder->bound_path), "%s", chosen_path);
    lume_ehid_bridge_init(&binder->bridge);
    memset(&binder->rx_stream, 0, sizeof(binder->rx_stream));

    /* Ensure target starts in a clean neutral state on bind. */
    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t flen = 0u;
    if (lume_ehid_bridge_focus_lost(&binder->bridge, frame, sizeof(frame), &flen) == LUME_EHID_BRIDGE_OK) {
        if (binder_write_frame(binder, frame, flen) != 0) {
            binder->pending_nak_unlock = true;
        }
    }
    return 0;
}

int lume_capture_esp_hid_send_input(LumeCaptureEspHidBinder* binder,
                                    const LumeBusInputEvent* ev) {
    if (!binder || !ev) {
        return -EINVAL;
    }
    if (!binder->open || !binder->bound) {
        return -ENOTCONN;
    }
    if (ev->tile_id != binder->bound_tile_id) {
        return -ENOENT;
    }

    /* Drain any pending NAK_NOT_READY before translating so RELEASE_ALL unlocks the dongle
     * and clears pre-reboot held state prior to encoding this fresh event. */
    int prc = lume_capture_esp_hid_poll_replies(binder);
    if (prc < 0) {
        return prc;
    }

    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t flen = 0u;
    LumeEhidBridgeStatus st = lume_ehid_bridge_translate(&binder->bridge, ev, frame, sizeof(frame), &flen);
    if (st != LUME_EHID_BRIDGE_OK) {
        if (st == LUME_EHID_BRIDGE_ERR_KEY_ROLLOVER) {
            return -ENOSPC;
        }
        if (st == LUME_EHID_BRIDGE_ERR_OUT_OF_RANGE) {
            return -ERANGE;
        }
        return -EINVAL;
    }

    int rc = binder_write_frame(binder, frame, flen);
    if (rc == 0) {
        binder->input_events_forwarded++;
        (void)lume_capture_esp_hid_poll_replies(binder);
    }
    return rc;
}

int lume_capture_esp_hid_release_all(LumeCaptureEspHidBinder* binder,
                                     LumeEspHidReleaseReason reason) {
    if (!binder) {
        return -EINVAL;
    }
    uint8_t frame[LUME_EHID_MAX_FRAME];
    size_t flen = 0u;
    LumeEhidBridgeStatus st = lume_ehid_bridge_focus_lost(&binder->bridge, frame, sizeof(frame), &flen);
    if (st != LUME_EHID_BRIDGE_OK) {
        return -EINVAL;
    }
    if (!binder->open) {
        return -ENOTCONN;
    }
    int rc = binder_write_frame(binder, frame, flen);
    if (rc == 0) {
        binder->release_all_sent++;
        binder->last_release_reason = reason;
        binder->pending_nak_unlock = false;
    }
    return rc;
}

int lume_capture_esp_hid_send_heartbeat(LumeCaptureEspHidBinder* binder) {
    if (!binder || !binder->open) {
        return -ENOTCONN;
    }
    int prc = lume_capture_esp_hid_poll_replies(binder);
    if (prc < 0) {
        return prc;
    }
    uint8_t frame[LUME_EHID_FRAME_OVERHEAD];
    size_t flen = lume_ehid_frame_build(LUME_EHID_CMD_HEARTBEAT, NULL, 0u, frame, sizeof(frame));
    if (flen == 0u) {
        return -EINVAL;
    }
    int rc = binder_write_frame(binder, frame, flen);
    if (rc == 0) {
        binder->heartbeats_sent++;
        (void)lume_capture_esp_hid_poll_replies(binder);
    }
    return rc;
}

int lume_capture_esp_hid_on_capture_signal_lost(LumeCaptureEspHidBinder* binder) {
    if (!binder) {
        return -EINVAL;
    }
    if (!binder->open) {
        lume_ehid_bridge_init(&binder->bridge);
        return 0;
    }
    return lume_capture_esp_hid_release_all(binder, LUME_ESPHID_RELEASE_HOTPLUG_LOSS);
}

void lume_capture_esp_hid_close(LumeCaptureEspHidBinder* binder) {
    if (!binder) {
        return;
    }
    if (binder->open) {
        /* Anti-Stuck-Key Hard Invariant: ALWAYS emit RELEASE_ALL before tearing down. */
        (void)lume_capture_esp_hid_release_all(binder, LUME_ESPHID_RELEASE_TEARDOWN);
        if (binder->hooks.close_fn) {
            binder->hooks.close_fn(binder->hooks.ctx);
        }
        if (binder->serial_fd >= 0) {
            close(binder->serial_fd);
            binder->serial_fd = -1;
        }
        binder->open = false;
    }
    memset(&binder->rx_stream, 0, sizeof(binder->rx_stream));
    binder->bound = false;
    binder->bound_tile_id = 0u;
    binder->bound_path[0] = '\0';
}

/* ---- Minimal Strict Contract 3 NDJSON Line Parser for Capture Input Routing ---- */

static const char* skip_ws(const char* p) {
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

static bool is_json_value_end(char c) {
    return c == '\0' || c == ',' || c == '}' || c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/* Locates a top-level (depth-1) JSON key value pointer in a JSON object.
 * Tracks {} / [] nesting depth and skips string contents so nested objects or
 * quoted payloads can never spoof top-level fields. */
static const char* find_json_value(const char* json, const char* key) {
    if (!json || !key) {
        return NULL;
    }
    size_t klen = strlen(key);
    const char* p = skip_ws(json);
    if (*p != '{') {
        return NULL;
    }
    int depth = 0;
    while (*p != '\0') {
        if (*p == '{' || *p == '[') {
            depth++;
            p++;
            continue;
        }
        if (*p == '}' || *p == ']') {
            depth--;
            if (depth <= 0) {
                break;
            }
            p++;
            continue;
        }
        if (*p == '"') {
            p++;
            const char* start = p;
            while (*p != '\0' && *p != '"') {
                if (*p == '\\' && p[1] != '\0') {
                    p += 2;
                    continue;
                }
                p++;
            }
            if (*p != '"') {
                return NULL;
            }
            size_t len = (size_t)(p - start);
            p++;
            const char* after = skip_ws(p);
            if (depth == 1 && *after == ':') {
                const char* val = skip_ws(after + 1);
                if (len == klen && memcmp(start, key, klen) == 0) {
                    return val;
                }
                p = val;
                continue;
            }
            continue;
        }
        p++;
    }
    return NULL;
}

static bool extract_json_string(const char* json, const char* key, char* out, size_t cap) {
    const char* v = find_json_value(json, key);
    if (!v || *v != '"' || !out || cap < 2u) {
        return false;
    }
    v++;
    size_t n = 0u;
    while (*v != '\0' && *v != '"' && n + 1u < cap) {
        if (*v == '\\') {
            v++;
            if (*v == '\0') {
                return false;
            }
        }
        out[n++] = *v++;
    }
    if (*v != '"' || !is_json_value_end(v[1])) {
        return false;
    }
    out[n] = '\0';
    return true;
}

static bool extract_json_u32(const char* json, const char* key, uint32_t* out) {
    const char* v = find_json_value(json, key);
    if (!v || !out || *v == '-' || !isdigit((unsigned char)*v)) {
        return false;
    }
    char* end = NULL;
    errno = 0;
    unsigned long val = strtoul(v, &end, 10);
    if (errno != 0 || end == v || val > UINT32_MAX || !is_json_value_end(*end)) {
        return false;
    }
    *out = (uint32_t)val;
    return true;
}

static bool extract_json_double(const char* json, const char* key, double* out) {
    const char* v = find_json_value(json, key);
    if (!v || !out) {
        return false;
    }
    /* Strict JSON number start: optional '-' followed by ASCII digit (rejects NaN/Inf/hex). */
    const char* chk = v;
    if (*chk == '-') {
        chk++;
    }
    if (!isdigit((unsigned char)*chk)) {
        return false;
    }
    if (chk[0] == '0' && (chk[1] == 'x' || chk[1] == 'X')) {
        return false;
    }
    char* end = NULL;
    errno = 0;
    double val = strtod(v, &end);
    if (errno != 0 || end == v || !isfinite(val) || !is_json_value_end(*end)) {
        return false;
    }
    *out = val;
    return true;
}

static bool extract_json_bool(const char* json, const char* key, bool* out) {
    const char* v = find_json_value(json, key);
    if (!v || !out) {
        return false;
    }
    if (strncmp(v, "true", 4u) == 0 && is_json_value_end(v[4])) {
        *out = true;
        return true;
    }
    if (strncmp(v, "false", 5u) == 0 && is_json_value_end(v[5])) {
        *out = false;
        return true;
    }
    return false;
}

bool lume_capture_bus_is_evict_for_tile(const char* ndjson_line, uint32_t target_tile_id) {
    if (!ndjson_line || target_tile_id == 0u) {
        return false;
    }
    uint32_t ver = 0u;
    if (!extract_json_u32(ndjson_line, "v", &ver) || ver != 1u) {
        return false;
    }
    char msg_type[48];
    if (!extract_json_string(ndjson_line, "type", msg_type, sizeof(msg_type))) {
        return false;
    }
    if (strcmp(msg_type, "source.evict") != 0) {
        return false;
    }
    uint32_t evict_tile = 0u;
    if (!extract_json_u32(ndjson_line, "tile_id", &evict_tile)) {
        return false;
    }
    return evict_tile == target_tile_id;
}

int lume_capture_esp_hid_handle_bus_line(LumeCaptureEspHidBinder* binder, const char* ndjson_line) {
    if (!binder || !ndjson_line) {
        return -EINVAL;
    }
    uint32_t ver = 0u;
    if (!extract_json_u32(ndjson_line, "v", &ver) || ver != 1u) {
        return -EBADMSG;
    }
    char msg_type[48];
    if (!extract_json_string(ndjson_line, "type", msg_type, sizeof(msg_type))) {
        return -EBADMSG;
    }

    if (strcmp(msg_type, "input.release_all") == 0) {
        uint32_t tile_id = 0u;
        if (!extract_json_u32(ndjson_line, "tile_id", &tile_id)) {
            return -EBADMSG;
        }
        if (binder->bound && (tile_id == 0u || tile_id == binder->bound_tile_id)) {
            return lume_capture_esp_hid_release_all(binder, LUME_ESPHID_RELEASE_INPUT_CMD);
        }
        return 0;
    }

    if (strcmp(msg_type, "source.evict") == 0) {
        uint32_t tile_id = 0u;
        if (!extract_json_u32(ndjson_line, "tile_id", &tile_id) || tile_id == 0u) {
            return -EBADMSG;
        }
        if (binder->bound && tile_id == binder->bound_tile_id) {
            int rc = lume_capture_esp_hid_release_all(binder, LUME_ESPHID_RELEASE_SOURCE_EVICT);
            binder->bound = false;
            binder->bound_tile_id = 0u;
            return rc;
        }
        return 0;
    }

    if (strcmp(msg_type, "input.event") == 0) {
        uint32_t tile_id = 0u;
        char kind_str[32];
        if (!extract_json_u32(ndjson_line, "tile_id", &tile_id) || tile_id == 0u ||
            !extract_json_string(ndjson_line, "kind", kind_str, sizeof(kind_str))) {
            return -EBADMSG;
        }
        LumeBusInputEvent ev;
        memset(&ev, 0, sizeof(ev));
        ev.tile_id = tile_id;
        if (!extract_json_double(ndjson_line, "nx", &ev.nx) ||
            !extract_json_double(ndjson_line, "ny", &ev.ny) ||
            !extract_json_u32(ndjson_line, "code", &ev.code) ||
            !extract_json_bool(ndjson_line, "down", &ev.down)) {
            return -EBADMSG;
        }

        if (strcmp(kind_str, "pointer_abs") == 0) {
            ev.kind = LUME_INPUT_POINTER_ABS;
        } else if (strcmp(kind_str, "pointer_rel") == 0) {
            ev.kind = LUME_INPUT_POINTER_REL;
        } else if (strcmp(kind_str, "mouse_btn") == 0) {
            ev.kind = LUME_INPUT_MOUSE_BTN;
        } else if (strcmp(kind_str, "wheel") == 0) {
            ev.kind = LUME_INPUT_WHEEL;
        } else if (strcmp(kind_str, "key") == 0) {
            ev.kind = LUME_INPUT_KEY;
        } else {
            return -ENOTSUP;
        }
        return lume_capture_esp_hid_send_input(binder, &ev);
    }

    return 0;
}
