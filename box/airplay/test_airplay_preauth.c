/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * Pre-auth regression tests for the AirPlay receiver (box/airplay).
 *
 * Starts the host build of lume_airplay (build_host.sh), talks to it over 127.0.0.1 only, and checks that
 * hostile requests sent before pairing are turned away without taking the process or an approved session
 * down, while a legitimate client (open mode and PIN mode) still pairs and reaches SETUP.
 *
 * Usage: test_airplay_preauth /path/to/lume_airplay [case ...]
 * Without case names every case runs, except the slow_ ones (one to four minutes each), which wait for
 * the receiver's PIN timers and run only when named.
 */
#define _GNU_SOURCE

#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <openssl/bn.h>
#include <openssl/evp.h>
#include <plist/plist.h>

#include "crypto.h" /* UxPlay wrappers: x25519_*, ed25519_*, aes_ctr_*, gcm_encrypt, sha_* (SHA-512) */

#define PLIST_HDR "Content-Type: application/x-apple-binary-plist\r\n"
#define CSEQ "CSeq: 1\r\n"
#define DEVICE_ID "AA:BB:CC:DD:EE:FF"

static const char *g_bin;
static int g_timing_port; /* our own UDP socket: where the receiver's NTP queries for test clients go */
static int g_failures;
static bool g_case_failed;

#define CHECK(cond, ...)                                              \
    do {                                                              \
        if (!(cond)) {                                                \
            fprintf(stderr, "    FAIL %s:%d: ", __FILE__, __LINE__);  \
            fprintf(stderr, __VA_ARGS__);                             \
            fprintf(stderr, "\n");                                    \
            g_case_failed = true;                                     \
            return;                                                   \
        }                                                             \
    } while (0)

/* Leak checking is off: every case abandons its keys and sockets on the first failed CHECK. */
const char *__asan_default_options(void);
const char *__asan_default_options(void) { return "detect_leaks=0"; }

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* ---------------------------------------------------------------- receiver process */

static struct {
    pid_t pid;
    int to_stdin;
    int from_stdout;
    int port;
    bool reaped;
    int status;
    char dir[128];
    char lines[65536];
    size_t len;
} g_rx;

/* Waits up to timeout_ms for a stdout line containing needle. Lines before it are dropped; without a
 * match nothing is dropped. */
static bool rx_wait(const char *needle, char *out, size_t cap, int timeout_ms) {
    int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        char *start = g_rx.lines;
        char *nl;
        while ((nl = memchr(start, '\n', (size_t)(g_rx.lines + g_rx.len - start))) != NULL) {
            *nl = '\0';
            bool hit = strstr(start, needle) != NULL;
            if (hit && out) snprintf(out, cap, "%s", start);
            *nl = '\n';
            if (hit) {
                size_t used = (size_t)(nl + 1 - g_rx.lines);
                memmove(g_rx.lines, nl + 1, g_rx.len - used);
                g_rx.len -= used;
                return true;
            }
            start = nl + 1;
        }
        int64_t left = deadline - now_ms();
        if (left <= 0) return false;
        struct pollfd pfd = {.fd = g_rx.from_stdout, .events = POLLIN};
        if (poll(&pfd, 1, (int)left) <= 0) continue;
        char chunk[4096];
        ssize_t n = read(g_rx.from_stdout, chunk, sizeof(chunk));
        if (n <= 0 || g_rx.len + (size_t)n > sizeof(g_rx.lines)) return false;
        memcpy(g_rx.lines + g_rx.len, chunk, (size_t)n);
        g_rx.len += (size_t)n;
    }
}

static bool rx_alive(void) {
    if (g_rx.reaped) return false;
    if (waitpid(g_rx.pid, &g_rx.status, WNOHANG) == g_rx.pid) g_rx.reaped = true;
    return !g_rx.reaped;
}

static void rx_command(const char *fmt, ...) {
    char line[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n > 0 && write(g_rx.to_stdin, line, (size_t)n) < 0) perror("write to receiver");
}

static bool rx_start(const char *pin_mode) {
    memset(&g_rx, 0, sizeof(g_rx));
    const char *tmp = getenv("TMPDIR");
    snprintf(g_rx.dir, sizeof(g_rx.dir), "%s/airplay-preauth-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(g_rx.dir)) {
        g_rx.dir[0] = '\0';
        return false;
    }
    const char *dir = g_rx.dir;
    int in[2], out[2];
    if (pipe(in) != 0 || pipe(out) != 0) return false;
    g_rx.pid = fork();
    if (g_rx.pid < 0) return false;
    if (g_rx.pid == 0) {
        dup2(in[0], STDIN_FILENO);
        dup2(out[1], STDOUT_FILENO);
        close(in[0]); close(in[1]); close(out[0]); close(out[1]);
        if (chdir(dir) != 0) _exit(126);
        setenv("ASAN_OPTIONS", "detect_leaks=0", 1);
        execl(g_bin, g_bin, "--name", "PreauthTest", "--no-mdns", "--no-video-url", "--consent",
              "--pin-mode", pin_mode, "--keyfile", "airplay.key", "--trusted-clients-file", "trusted.tsv",
              "--hub-keyfile", "hub.key", (char *)NULL);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    g_rx.to_stdin = in[1];
    g_rx.from_stdout = out[0];
    char line[8192];
    if (!rx_wait("\"event\":\"ready\"", line, sizeof(line), 10000)) return false;
    const char *p = strstr(line, "\"port\":");
    g_rx.port = p ? atoi(p + 7) : 0;
    return g_rx.port > 0;
}

/* How many threads the receiver has (entries of /proc/<pid>/task). */
static int rx_threads(void) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/task", (int)g_rx.pid);
    DIR *dir = opendir(path);
    int count = 0;
    for (struct dirent *e; dir && (e = readdir(dir));) count += e->d_name[0] != '.';
    if (dir) closedir(dir);
    return count;
}

/* QUIT on stdin must end the receiver with exit status 0. */
static bool rx_stop(void) {
    if (rx_alive()) {
        rx_command("QUIT\n");
        for (int i = 0; i < 100 && rx_alive(); i++) usleep(100000);
        if (rx_alive()) {
            kill(g_rx.pid, SIGKILL);
            waitpid(g_rx.pid, &g_rx.status, 0);
            g_rx.reaped = true;
            g_rx.status = -1;
        }
    }
    return WIFEXITED(g_rx.status) && WEXITSTATUS(g_rx.status) == 0;
}

/* After every case: makes sure the receiver is gone and removes its state directory (only the files it is
 * known to create). */
static void rx_cleanup(void) {
    static const char *const files[] = {"airplay.key", "hub.key", "trusted.tsv"};
    if (g_rx.pid > 0) {
        if (!g_rx.reaped) {
            kill(g_rx.pid, SIGKILL);
            waitpid(g_rx.pid, &g_rx.status, 0);
        }
        close(g_rx.to_stdin);
        close(g_rx.from_stdout);
        g_rx.pid = 0;
    }
    for (size_t i = 0; g_rx.dir[0] && i < sizeof(files) / sizeof(files[0]); i++) {
        char path[160];
        snprintf(path, sizeof(path), "%s/%s", g_rx.dir, files[i]);
        unlink(path);
    }
    if (g_rx.dir[0]) rmdir(g_rx.dir);
    g_rx.dir[0] = '\0';
}

static uint64_t epoch_of(const char *line) {
    const char *p = strstr(line, "\"epoch\":");
    return p ? strtoull(p + 8, NULL, 10) : 0;
}

/* ---------------------------------------------------------------- RTSP / HTTP client */

typedef struct {
    unsigned char body[4096];
    size_t len;
} reply_t;

/* Connects to the receiver on 127.0.0.1. `from` (another 127.0.0.0/8 address) plays a second host. */
static int dial_from(const char *from) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in src = {.sin_family = AF_INET};
    struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_rx.port)};
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    struct timeval tv = {.tv_sec = 2};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    if ((from && (inet_pton(AF_INET, from, &src.sin_addr) != 1 ||
                  bind(fd, (struct sockaddr *)&src, sizeof(src)) != 0)) ||
        connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int dial(void) { return dial_from(NULL); }

/* True if the receiver closes this connection within timeout_ms. */
static bool peer_closed(int fd, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    char byte;
    return poll(&pfd, 1, timeout_ms) == 1 && recv(fd, &byte, 1, 0) == 0;
}

static void sleep_until(int64_t when_ms) {
    for (int64_t left; (left = when_ms - now_ms()) > 0;) poll(NULL, 0, (int)left);
}

/* Sends one request. Returns the status code, or 0 when the peer closed or stayed silent instead. */
static int request(int fd, const char *method, const char *url, const char *protocol, const char *headers,
                   const void *body, size_t body_len, reply_t *rep) {
    char head[4096];
    int n = snprintf(head, sizeof(head), "%s %s %s\r\n%sContent-Length: %zu\r\n\r\n", method, url, protocol,
                     headers, body_len);
    if (n <= 0 || (size_t)n >= sizeof(head)) return 0;
    if (send(fd, head, (size_t)n, MSG_NOSIGNAL) != n) return 0;
    if (body_len && send(fd, body, body_len, MSG_NOSIGNAL) != (ssize_t)body_len) return 0;

    char buf[8192];
    size_t have = 0;
    char *end = NULL;
    while (!end) {
        if (have + 1 >= sizeof(buf)) return 0;
        ssize_t r = recv(fd, buf + have, sizeof(buf) - have - 1, 0);
        if (r <= 0) return 0;
        have += (size_t)r;
        buf[have] = '\0';
        end = strstr(buf, "\r\n\r\n");
    }
    const char *sp = strchr(buf, ' ');
    int status = sp ? atoi(sp + 1) : 0;
    size_t want = 0;
    const char *cl = strcasestr(buf, "Content-Length:");
    if (cl && cl < end) want = (size_t)strtoul(cl + 15, NULL, 10);
    size_t got = have - (size_t)(end + 4 - buf);
    if (want > sizeof(rep->body) || got > want) return 0;
    if (rep) memcpy(rep->body, end + 4, got);
    while (got < want) {
        unsigned char tmp[4096];
        ssize_t r = recv(fd, tmp, want - got, 0);
        if (r <= 0) return 0;
        if (rep) memcpy(rep->body + got, tmp, (size_t)r);
        got += (size_t)r;
    }
    if (rep) rep->len = want;
    return status;
}

static int rtsp(int fd, const char *method, const char *url, const char *headers, const void *body,
                size_t body_len, reply_t *rep) {
    char all[512];
    snprintf(all, sizeof(all), CSEQ "%s", headers);
    return request(fd, method, url, "RTSP/1.0", all, body, body_len, rep);
}

static int rtsp_plist(int fd, const char *method, const char *url, plist_t dict, reply_t *rep) {
    char *bin = NULL;
    uint32_t len = 0;
    plist_to_bin(dict, &bin, &len);
    plist_free(dict);
    int status = rtsp(fd, method, url, PLIST_HDR, bin, len, rep);
    plist_mem_free(bin);
    return status;
}

/* Copies a data item out of a binary-plist reply; returns its length (0 if absent or too large). */
static size_t reply_data(const reply_t *rep, const char *key, unsigned char *out, size_t cap) {
    plist_t root = NULL;
    plist_from_bin((const char *)rep->body, (uint32_t)rep->len, &root);
    char *val = NULL;
    uint64_t len = 0;
    plist_t item = root ? plist_dict_get_item(root, key) : NULL;
    if (item && plist_get_node_type(item) == PLIST_DATA) plist_get_data_val(item, &val, &len);
    if (val && len <= cap) memcpy(out, val, len);
    else len = 0;
    plist_mem_free(val);
    plist_free(root);
    return (size_t)len;
}

/* ---------------------------------------------------------------- client-side pairing */

static void sha512_2(const char *salt, const unsigned char *data, int len, unsigned char out16[16]) {
    unsigned char hash[64];
    sha_ctx_t *ctx = sha_init();
    sha_update(ctx, (const uint8_t *)salt, (int)strlen(salt));
    sha_update(ctx, data, len);
    sha_final(ctx, hash, NULL);
    sha_destroy(ctx);
    memcpy(out16, hash, 16);
}

static void sha1_parts(unsigned char out[20], int count, ...) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    EVP_DigestInit_ex(ctx, EVP_sha1(), NULL);
    va_list ap;
    va_start(ap, count);
    for (int i = 0; i < count; i++) {
        const void *p = va_arg(ap, const void *);
        size_t n = va_arg(ap, size_t);
        EVP_DigestUpdate(ctx, p, n);
    }
    va_end(ap);
    EVP_DigestFinal_ex(ctx, out, NULL);
    EVP_MD_CTX_free(ctx);
}

/* Split pair-verify step 1 / step 2 helpers for testing remembered-phone handoff and forged signatures. */
static int pair_verify_step1(int fd, const ed25519_key_t *ed, unsigned char client_ecdh_pk[32],
                             x25519_key_t **ours_out, reply_t *rep_out) {
    unsigned char msg[4 + 64] = {1, 0, 0, 0};
    x25519_key_t *ours = x25519_key_generate();
    x25519_key_get_raw(msg + 4, ours);
    memcpy(client_ecdh_pk, msg + 4, 32);
    ed25519_key_get_raw(msg + 36, ed);
    reply_t rep = {0};
    int status = rtsp(fd, "POST", "/pair-verify", "", msg, sizeof(msg), &rep);
    if (status != 200 || rep.len != 96) {
        x25519_key_destroy(ours);
        *ours_out = NULL;
        return status == 200 && rep.len != 96 ? 0 : status;
    }
    *ours_out = ours;
    *rep_out = rep;
    return 200;
}

static int pair_verify_step2(int fd, const ed25519_key_t *ed, const unsigned char client_ecdh_pk[32],
                             x25519_key_t *ours, const reply_t *rep, bool corrupt_sig) {
    unsigned char secret[32], key[16], iv[16], sig_msg[64], sig[64], pad[64] = {0};
    x25519_key_t *theirs = x25519_key_from_raw(rep->body);
    (void)x25519_derive_secret(secret, ours, theirs);
    sha512_2("Pair-Verify-AES-Key", secret, 32, key);
    sha512_2("Pair-Verify-AES-IV", secret, 32, iv);
    memcpy(sig_msg, client_ecdh_pk, 32);
    memcpy(sig_msg + 32, rep->body, 32);
    ed25519_sign(sig, sizeof(sig), sig_msg, sizeof(sig_msg), ed);
    if (corrupt_sig) sig[0] ^= 0xff;
    aes_ctx_t *aes = aes_ctr_init(key, iv);
    aes_ctr_encrypt(aes, pad, pad, sizeof(pad)); /* keystream the server used for its own signature */
    unsigned char fin[4 + 64] = {0};
    aes_ctr_encrypt(aes, sig, fin + 4, sizeof(sig));
    aes_ctr_destroy(aes);
    x25519_key_destroy(theirs);
    return rtsp(fd, "POST", "/pair-verify", "", fin, sizeof(fin), NULL);
}

/* Pair-verify as a client that owns `ed`. ecdh_override replaces the X25519 public key sent in step 1.
 * Returns the status of the last step that was sent. */
static int pair_verify(int fd, const ed25519_key_t *ed, const unsigned char *ecdh_override) {
    unsigned char msg[4 + 64] = {1, 0, 0, 0};
    x25519_key_t *ours = x25519_key_generate();
    x25519_key_get_raw(msg + 4, ours);
    if (ecdh_override) memcpy(msg + 4, ecdh_override, 32);
    ed25519_key_get_raw(msg + 36, ed);
    reply_t rep;
    int status = rtsp(fd, "POST", "/pair-verify", "", msg, sizeof(msg), &rep);
    if (status != 200 || rep.len != 96 || ecdh_override) {
        x25519_key_destroy(ours);
        return status == 200 && rep.len != 96 ? 0 : status;
    }
    unsigned char secret[32], key[16], iv[16], sig_msg[64], sig[64], pad[64] = {0};
    x25519_key_t *theirs = x25519_key_from_raw(rep.body);
    (void)x25519_derive_secret(secret, ours, theirs);
    sha512_2("Pair-Verify-AES-Key", secret, 32, key);
    sha512_2("Pair-Verify-AES-IV", secret, 32, iv);
    memcpy(sig_msg, msg + 4, 32);
    memcpy(sig_msg + 32, rep.body, 32);
    ed25519_sign(sig, sizeof(sig), sig_msg, sizeof(sig_msg), ed);
    aes_ctx_t *aes = aes_ctr_init(key, iv);
    aes_ctr_encrypt(aes, pad, pad, sizeof(pad)); /* keystream the server used for its own signature */
    unsigned char fin[4 + 64] = {0};
    aes_ctr_encrypt(aes, sig, fin + 4, sizeof(sig));
    aes_ctr_destroy(aes);
    x25519_key_destroy(theirs);
    x25519_key_destroy(ours);
    return rtsp(fd, "POST", "/pair-verify", "", fin, sizeof(fin), NULL);
}

static int setup_request(int fd) {
    unsigned char ekey[72], eiv[16];
    memset(ekey, 0x11, sizeof(ekey));
    memset(eiv, 0x22, sizeof(eiv));
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "ekey", plist_new_data((const char *)ekey, sizeof(ekey)));
    plist_dict_set_item(d, "eiv", plist_new_data((const char *)eiv, sizeof(eiv)));
    plist_dict_set_item(d, "deviceID", plist_new_string(DEVICE_ID));
    plist_dict_set_item(d, "model", plist_new_string("iPhone14,2"));
    plist_dict_set_item(d, "name", plist_new_string("Test Phone"));
    plist_dict_set_item(d, "timingProtocol", plist_new_string("NTP"));
    plist_dict_set_item(d, "timingPort", plist_new_uint((uint64_t)g_timing_port));
    return rtsp_plist(fd, "SETUP", "rtsp://127.0.0.1/1", d, NULL);
}

/* RFC 5054 2048-bit group, as used by the receiver (SRP-6a, SHA-1, Apple's 40-byte session key). */
static const char SRP_N_HEX[] =
    "AC6BDB41324A9A9BF166DE5E1389582FAF72B6651987EE07FC3192943DB56050A37329CBB4"
    "A099ED8193E0757767A13DD52312AB4B03310DCD7F48A9DA04FD50E8083969EDB767B0CF60"
    "95179A163AB3661A05FBD5FAAAE82918A9962F0B93B855F97993EC975EEAA80D740ADBF4FF"
    "747359D041D5C33EA71D281E446B14773BCA97B43A23FB801676BD207A436C6481F1D2B907"
    "8717461A5B9D32E688F87748544523B524B0D57D5EA77A2775D2ECFA032CFBDBF52FB37861"
    "60279004E57AE6AF874E7303CE53299CCC041C7BC308D82A5698F3A8D0C38271AE35F8E9DB"
    "FBB694B5C803D89F7AE435DE236D525F54759B65E372FCD68EF20FA7111F9E4AFF73";

static BIGNUM *bn_hash_padded(const BIGNUM *a, const BIGNUM *b) {
    unsigned char buf[512], h[20];
    BN_bn2binpad(a, buf, 256);
    BN_bn2binpad(b, buf + 256, 256);
    sha1_parts(h, 1, buf, sizeof(buf));
    return BN_bin2bn(h, sizeof(h), NULL);
}

/* SRP client: from salt and server key B computes the public key A, the proof M1 and the session key K. */
static void srp_client(const char *pin, const unsigned char *salt, size_t salt_len, const unsigned char *B_raw,
                       size_t B_len, unsigned char *A_out, size_t *A_len, unsigned char M1[20],
                       unsigned char K[40]) {
    BN_CTX *ctx = BN_CTX_new();
    BIGNUM *N = NULL, *g = NULL, *a = BN_new(), *A = BN_new(), *v = BN_new(), *base = BN_new();
    BIGNUM *e = BN_new(), *S = BN_new();
    BN_hex2bn(&N, SRP_N_HEX);
    BN_dec2bn(&g, "2");
    BIGNUM *s = BN_bin2bn(salt, (int)salt_len, NULL);
    BIGNUM *B = BN_bin2bn(B_raw, (int)B_len, NULL);
    BN_rand(a, 256, BN_RAND_TOP_ANY, BN_RAND_BOTTOM_ANY);
    BN_mod_exp(A, g, a, N, ctx);

    unsigned char s_bin[64], A_bin[256], B_bin[256], S_bin[256], N_bin[256], g_bin[1];
    int s_n = BN_bn2bin(s, s_bin), A_n = BN_bn2bin(A, A_bin), B_n = BN_bn2bin(B, B_bin);
    BN_bn2bin(N, N_bin);
    BN_bn2bin(g, g_bin);

    unsigned char h_up[20], h_x[20], h_N[20], h_g[20], h_I[20];
    sha1_parts(h_up, 3, DEVICE_ID, strlen(DEVICE_ID), ":", (size_t)1, pin, strlen(pin));
    sha1_parts(h_x, 2, s_bin, (size_t)s_n, h_up, sizeof(h_up));
    BIGNUM *x = BN_bin2bn(h_x, sizeof(h_x), NULL);
    BIGNUM *k = bn_hash_padded(N, g);
    BIGNUM *u = bn_hash_padded(A, B);

    BN_mod_exp(v, g, x, N, ctx);       /* v = g^x                 */
    BN_mod_mul(v, k, v, N, ctx);       /* k*v                     */
    BN_mod_sub(base, B, v, N, ctx);    /* B - k*v                 */
    BN_mul(e, u, x, ctx);
    BN_add(e, e, a);                   /* a + u*x                 */
    BN_mod_exp(S, base, e, N, ctx);    /* S = (B - k*v)^(a + u*x) */
    int S_n = BN_bn2bin(S, S_bin);

    static const unsigned char zero[4] = {0, 0, 0, 0}, one[4] = {0, 0, 0, 1};
    sha1_parts(K, 2, S_bin, (size_t)S_n, zero, sizeof(zero));
    sha1_parts(K + 20, 2, S_bin, (size_t)S_n, one, sizeof(one));
    sha1_parts(h_N, 1, N_bin, sizeof(N_bin));
    sha1_parts(h_g, 1, g_bin, sizeof(g_bin));
    sha1_parts(h_I, 1, DEVICE_ID, strlen(DEVICE_ID));
    for (int i = 0; i < 20; i++) h_N[i] ^= h_g[i];
    sha1_parts(M1, 6, h_N, sizeof(h_N), h_I, sizeof(h_I), s_bin, (size_t)s_n, A_bin, (size_t)A_n, B_bin,
               (size_t)B_n, K, (size_t)40);
    memcpy(A_out, A_bin, (size_t)A_n);
    *A_len = (size_t)A_n;

    BN_free(N); BN_free(g); BN_free(a); BN_free(A); BN_free(v); BN_free(base); BN_free(e); BN_free(S);
    BN_free(s); BN_free(B); BN_free(x); BN_free(k); BN_free(u);
    BN_CTX_free(ctx);
}

static int pin_step1(int fd, reply_t *rep) {
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "method", plist_new_string("pin"));
    plist_dict_set_item(d, "user", plist_new_string(DEVICE_ID));
    return rtsp_plist(fd, "POST", "/pair-setup-pin", d, rep);
}

static int pin_step2(int fd, const unsigned char *A, size_t A_len, const unsigned char proof[20]) {
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "pk", plist_new_data((const char *)A, A_len));
    plist_dict_set_item(d, "proof", plist_new_data((const char *)proof, 20));
    return rtsp_plist(fd, "POST", "/pair-setup-pin", d, NULL);
}

/* Third step: hand the receiver our Ed25519 key, sealed with the key derived from SRP session key K. */
static int pin_step3(int fd, const ed25519_key_t *ed, const unsigned char K[40]) {
    unsigned char key[16], iv[16], pk[32], epk[32], tag[16];
    sha512_2("Pair-Setup-AES-Key", K, 40, key);
    sha512_2("Pair-Setup-AES-IV", K, 40, iv);
    iv[15]++;
    ed25519_key_get_raw(pk, ed);
    gcm_encrypt(pk, sizeof(pk), epk, key, iv, tag);
    plist_t d = plist_new_dict();
    plist_dict_set_item(d, "epk", plist_new_data((const char *)epk, sizeof(epk)));
    plist_dict_set_item(d, "authTag", plist_new_data((const char *)tag, sizeof(tag)));
    return rtsp_plist(fd, "POST", "/pair-setup-pin", d, NULL);
}

/* Steps 1 and 2 with the given PIN. Returns the status of the last step sent; K is valid on 200. */
static int pin_prove(int fd, const char *pin, unsigned char K[40]) {
    reply_t rep;
    int status = pin_step1(fd, &rep);
    if (status != 200) return status;
    unsigned char salt[64], B[256], A[256], M1[20];
    size_t salt_len = reply_data(&rep, "salt", salt, sizeof(salt));
    size_t B_len = reply_data(&rep, "pk", B, sizeof(B));
    size_t A_len = 0;
    if (!salt_len || !B_len) return 0;
    srp_client(pin, salt, salt_len, B, B_len, A, &A_len, M1, K);
    return pin_step2(fd, A, A_len, M1);
}

/* Asks for a PIN and reads it from the receiver's `pin` event (what the glasses would display). */
static bool pin_issue(int fd, char pin[8]) {
    char line[256];
    if (rtsp(fd, "POST", "/pair-pin-start", "", NULL, 0, NULL) != 200) return false;
    if (!rx_wait("\"event\":\"pin\"", line, sizeof(line), 3000)) return false;
    const char *p = strstr(line, "\"code\":\"");
    if (!p) return false;
    memcpy(pin, p + 8, 4);
    pin[4] = '\0';
    return true;
}

static ed25519_key_t *client_key(const char *seed) {
    int result = 0;
    return ed25519_key_generate(seed, "", &result);
}

/* ---------------------------------------------------------------- cases */

static void case_legit_open(void) {
    CHECK(rx_start("0"), "receiver did not start");
    ed25519_key_t *ed = client_key("open-client");
    unsigned char pk[32];
    ed25519_key_get_raw(pk, ed);
    int fd = dial();
    reply_t rep;
    CHECK(rtsp(fd, "POST", "/pair-setup", "", pk, sizeof(pk), &rep) == 200 && rep.len == 32, "pair-setup");
    CHECK(pair_verify(fd, ed, NULL) == 200, "pair-verify");
    CHECK(setup_request(fd) == 200, "SETUP");
    char line[1024];
    CHECK(rx_wait("\"event\":\"client\"", line, sizeof(line), 3000), "no client event after SETUP");
    CHECK(strstr(line, "\"auth_strength\":\"none\"") && epoch_of(line) > 0, "client event: %s", line);
    rx_command("ADMIT %llu\n", (unsigned long long)epoch_of(line));
    CHECK(rtsp(fd, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "session unusable after ADMIT");
    close(fd);
    CHECK(rx_wait("\"event\":\"disconnected\"", NULL, 0, 4000), "owner close must end the session");
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

static void case_legit_pin(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("pin-client");
    int fd = dial();
    char pin[8];
    unsigned char K[40];
    CHECK(pin_issue(fd, pin), "pair-pin-start");
    CHECK(pin_prove(fd, pin, K) == 200, "pair-setup-pin proof with the displayed PIN");
    CHECK(pin_step3(fd, ed, K) == 200, "pair-setup-pin step 3");
    CHECK(pair_verify(fd, ed, NULL) == 200, "pair-verify");
    CHECK(setup_request(fd) == 200, "SETUP");
    char line[1024];
    CHECK(rx_wait("\"event\":\"client_verified\"", line, sizeof(line), 3000), "no client_verified event");
    CHECK(strstr(line, "\"auth_strength\":\"cryptographic\""), "client_verified event: %s", line);

    /* once remembered, the same key comes back with pair-verify alone: no PIN is issued or needed */
    rx_command("ADMIT_REMEMBER %llu\n", (unsigned long long)epoch_of(line));
    usleep(300000);
    close(fd);
    CHECK(rx_wait("\"event\":\"disconnected\"", NULL, 0, 4000), "no disconnected event");
    fd = dial();
    CHECK(pair_verify(fd, ed, NULL) == 200, "pair-verify of a remembered client");
    CHECK(setup_request(fd) == 200, "SETUP of a remembered client");
    CHECK(rx_wait("\"event\":\"client_verified\"", line, sizeof(line), 3000), "remembered client not verified");
    CHECK(!rx_wait("\"event\":\"pin\"", NULL, 0, 0), "a PIN was shown to a remembered client");
    close(fd);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (a) X-Apple-Session-ID on an RTSP connection: upstream asserted on a NULL session id. */
static void case_session_id_on_rtsp(void) {
    CHECK(rx_start("0"), "receiver did not start");
    int fd = dial();
    int status = rtsp(fd, "GET", "/info", "X-Apple-Session-ID: 11111111-2222-3333-4444-555555555555\r\n", NULL,
                      0, NULL);
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(status == 400, "expected 400, got %d", status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* More than 20 header fields: upstream returned an unfinished 431 response and asserted on it. */
static void case_overlong_headers(void) {
    CHECK(rx_start("0"), "receiver did not start");
    char headers[1024] = "";
    for (int i = 0; i < 24; i++) snprintf(headers + strlen(headers), 32, "X-Pad-%d: 1\r\n", i);
    int fd = dial();
    int status = rtsp(fd, "GET", "/info", headers, NULL, 0, NULL);
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(status == 431, "expected 431, got %d", status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Small-order X25519 key in pair-verify: upstream called exit() when OpenSSL refused the derivation. */
static void case_low_order_ecdh(void) {
    CHECK(rx_start("0"), "receiver did not start");
    ed25519_key_t *ed = client_key("low-order-client");
    unsigned char pk[32], zero[32] = {0};
    ed25519_key_get_raw(pk, ed);
    int fd = dial();
    CHECK(rtsp(fd, "POST", "/pair-setup", "", pk, sizeof(pk), NULL) == 200, "pair-setup");
    int status = pair_verify(fd, ed, zero);
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(status == 470, "expected 470, got %d", status);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (b) Another host must not be able to end, or reset consent for, somebody else's approved session. */
static void case_bystander_cannot_drop_session(void) {
    CHECK(rx_start("0"), "receiver did not start");
    int owner = dial();
    CHECK(setup_request(owner) == 200, "owner SETUP");
    char line[1024];
    CHECK(rx_wait("\"event\":\"client\"", line, sizeof(line), 3000), "no client event");
    rx_command("ADMIT %llu\n", (unsigned long long)epoch_of(line));

    int bare = dial_from("127.0.0.2"); /* connect + close, no data */
    CHECK(bare >= 0, "bystander connect");
    usleep(200000);
    close(bare);
    int other = dial_from("127.0.0.2"); /* a second host's first request */
    int options = rtsp(other, "OPTIONS", "*", "", NULL, 0, NULL);
    close(other);
    other = dial_from("127.0.0.2");
    int teardown = rtsp(other, "TEARDOWN", "rtsp://127.0.0.1/1", "", NULL, 0, NULL);
    close(other);

    /* every consent reset is announced by a connected or disconnected event */
    CHECK(!rx_wait("nnected\"", line, sizeof(line), 2500), "bystander reset the session: %s", line);
    CHECK(options == 409 && teardown == 409, "second host: OPTIONS %d, TEARDOWN %d, want 409", options,
          teardown);
    CHECK(rtsp(owner, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "owner connection was closed");
    close(owner);
    CHECK(rx_wait("\"event\":\"disconnected\"", NULL, 0, 4000), "owner close must end the session");
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (b) A connection that never reached SETUP holds no session, so it must not keep other clients out. */
static void case_idle_connection_keeps_nobody_out(void) {
    CHECK(rx_start("0"), "receiver did not start");
    int idle = dial_from("127.0.0.2");
    CHECK(rtsp(idle, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "first connection");
    int phone = dial();
    CHECK(rtsp(phone, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "a client was refused because of an idle connection");
    CHECK(setup_request(phone) == 200, "SETUP");
    CHECK(rx_wait("\"event\":\"client\"", NULL, 0, 3000), "no client event");
    close(idle);
    close(phone);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (b) The session holder's own address may still replace its session (a phone that lost Wi-Fi and comes
 * back must not wait for the 60 s idle timeout), and has to be approved again. */
static void case_owner_can_reconnect(void) {
    CHECK(rx_start("0"), "receiver did not start");
    int stale = dial();
    CHECK(setup_request(stale) == 200, "first SETUP");
    char line[1024];
    CHECK(rx_wait("\"event\":\"client\"", line, sizeof(line), 3000), "no client event");
    uint64_t epoch = epoch_of(line);
    rx_command("ADMIT %llu\n", (unsigned long long)epoch);

    int fresh = dial(); /* the old connection is still open on the receiver's side */
    CHECK(rtsp(fresh, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "same address was refused");
    CHECK(rx_wait("\"event\":\"connected\"", NULL, 0, 3000), "no connected event for the new connection");
    CHECK(setup_request(fresh) == 200, "SETUP on the new connection");
    CHECK(rx_wait("\"event\":\"client\"", line, sizeof(line), 3000), "no client event for the new connection");
    CHECK(epoch_of(line) > epoch, "new connection kept the old approval (epoch %llu)",
          (unsigned long long)epoch_of(line));
    close(stale);
    close(fresh);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (c) Without /pair-pin-start the expected PIN was the constant "0000". */
static void case_pin_not_issued(void) {
    CHECK(rx_start("1"), "receiver did not start");
    int fd = dial();
    unsigned char K[40];
    int status = pin_prove(fd, "0000", K);
    close(fd);
    CHECK(status != 200, "PIN 0000 was accepted without /pair-pin-start");
    CHECK(status == 470, "expected 470, got %d", status);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (c) An issued PIN is good for one pair-setup-pin; the next one needs a new /pair-pin-start. */
static void case_pin_one_shot(void) {
    CHECK(rx_start("1"), "receiver did not start");
    int fd = dial();
    char pin[8];
    CHECK(pin_issue(fd, pin), "pair-pin-start");
    CHECK(pin_step1(fd, &(reply_t){0}) == 200, "first pair-setup-pin after pair-pin-start");
    close(fd);
    fd = dial();
    unsigned char K[40];
    int status = pin_prove(fd, "0000", K);
    close(fd);
    CHECK(status != 200, "PIN 0000 was accepted after the issued PIN was used up");
    CHECK(status == 470, "expected 470, got %d", status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (c) A wrong PIN delays the next attempt; afterwards the right PIN still works. */
static void case_pin_backoff(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("backoff-client");
    int fd = dial();
    char pin[8];
    unsigned char K[40];
    CHECK(pin_issue(fd, pin), "pair-pin-start");
    char wrong[8];
    snprintf(wrong, sizeof(wrong), "%04d", (atoi(pin) + 1) % 10000);
    CHECK(pin_prove(fd, wrong, K) == 470, "wrong PIN must fail");
    close(fd);
    fd = dial();
    int status = rtsp(fd, "POST", "/pair-pin-start", "", NULL, 0, NULL);
    close(fd);
    CHECK(status == 470, "new PIN right after a failure: got %d, want 470", status);
    CHECK(!rx_wait("\"event\":\"pin\"", NULL, 0, 200), "a PIN was displayed during back-off");
    sleep(3);
    fd = dial();
    CHECK(pin_issue(fd, pin), "pair-pin-start after back-off");
    CHECK(pin_prove(fd, pin, K) == 200, "right PIN after back-off");
    CHECK(pin_step3(fd, ed, K) == 200, "pair-setup-pin step 3");
    close(fd);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* pair-setup-pin steps out of order: step 3 after step 1 used an all-zero session key, which let a client
 * register its key (and pass as PIN-verified) without knowing the PIN; steps 2/3 alone hit a NULL pointer. */
static void case_pin_steps_out_of_order(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("forger");
    unsigned char zero_key[40] = {0}, junk[256] = {1}, proof[20] = {0};
    char pin[8];

    int fd = dial();
    CHECK(pin_issue(fd, pin), "pair-pin-start");
    CHECK(pin_step1(fd, &(reply_t){0}) == 200, "pair-setup-pin step 1");
    int forged = pin_step3(fd, ed, zero_key);
    int verify = forged == 200 ? pair_verify(fd, ed, NULL) : 0;
    int setup = verify == 200 ? setup_request(fd) : 0;
    close(fd);
    CHECK(forged != 200, "step 3 accepted without a PIN proof (pair-verify %d, SETUP %d)", verify, setup);
    CHECK(forged == 470, "expected 470, got %d", forged);
    CHECK(!rx_wait("\"event\":\"client_verified\"", NULL, 0, 300), "forger was reported as PIN-verified");

    fd = dial();
    int step2 = pin_step2(fd, junk, sizeof(junk), proof);
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "step 2 without step 1 killed the receiver (wait status 0x%x)", g_rx.status);
    CHECK(step2 == 470, "step 2 without step 1: expected 470, got %d", step2);

    fd = dial();
    int step3 = pin_step3(fd, ed, zero_key);
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "step 3 without step 1 killed the receiver (wait status 0x%x)", g_rx.status);
    CHECK(step3 == 470, "step 3 without step 1: expected 470, got %d", step3);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* SRP public key A = 0: the verifier is refused and upstream used the NULL result. */
static void case_srp_zero_public_key(void) {
    CHECK(rx_start("1"), "receiver did not start");
    int fd = dial();
    char pin[8];
    unsigned char zero[1] = {0}, proof[20] = {0};
    CHECK(pin_issue(fd, pin), "pair-pin-start");
    CHECK(pin_step1(fd, &(reply_t){0}) == 200, "pair-setup-pin step 1");
    int status = pin_step2(fd, zero, sizeof(zero), proof);
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(status == 470, "expected 470, got %d", status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (d) With the video-URL channel off, a CSeq header must not open the HTTP/1.1 URL handlers. */
static void case_url_channel_off(void) {
    CHECK(rx_start("0"), "receiver did not start");
    static const struct { const char *method, *url; } reqs[] = {
        {"GET", "/server-info"}, {"POST", "/play"},          {"POST", "/reverse"}, {"POST", "/scrub?position=1.0"},
        {"POST", "/rate?value=1.0"}, {"POST", "/stop"},      {"POST", "/action"},  {"GET", "/playback-info"},
        {"PUT", "/setProperty?forwardEndTime"}, {"POST", "/getProperty?playbackAccessLog"}, {"POST", "/fp-setup2"},
    };
    /* with CSeq: the bypass; without it: what a real video client sends (upstream ignored it silently) */
    const char *const headers[] = {
        "X-Apple-Session-ID: 11111111-2222-3333-4444-555555555555\r\n", CSEQ,
    };
    for (size_t i = 0; i < sizeof(reqs) / sizeof(reqs[0]); i++) {
        for (int with_cseq = 1; with_cseq >= 0; with_cseq--) {
            int fd = dial();
            CHECK(fd >= 0, "connect for %s %s", reqs[i].method, reqs[i].url);
            int status = request(fd, reqs[i].method, reqs[i].url, "HTTP/1.1", headers[with_cseq], NULL, 0, NULL);
            close(fd);
            CHECK(status == 403, "%s %s HTTP/1.1 (%s CSeq): got %d, want 403", reqs[i].method, reqs[i].url,
                  with_cseq ? "with" : "without", status);
        }
    }
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* A request line without a protocol (HTTP/0.9 style) gives the receiver an empty protocol string. With
 * over-long headers on top it reached the 431 reply, which was built from that string and hit an assert:
 * one request from anybody, before any pairing, in every mode. */
static void case_request_line_without_protocol(void) {
    CHECK(rx_start("0"), "receiver did not start");
    char many[1024] = "GET /info\r\n", wide[256];
    for (int i = 0; i < 25; i++) snprintf(many + strlen(many), 32, "X-Pad-%d: 1\r\n", i);
    strcat(many, "\r\n");
    snprintf(wide, sizeof(wide), "GET /info\r\n%070d: 1\r\n\r\n", 0);
    const char *const raw[] = {many, wide, "GET /info\r\nCSeq: 1\r\n\r\n"};
    for (size_t i = 0; i < sizeof(raw) / sizeof(raw[0]); i++) {
        int fd = dial();
        CHECK(fd >= 0 && send(fd, raw[i], strlen(raw[i]), MSG_NOSIGNAL) > 0, "send request %zu", i);
        usleep(300000);
        close(fd);
        /* an aborting process can stay around for a while (core dump): ask it something instead */
        fd = dial();
        int status = fd >= 0 ? rtsp(fd, "GET", "/info", "", NULL, 0, NULL) : 0;
        close(fd);
        CHECK(status == 200 && rx_alive(), "request %zu: the receiver no longer answers (%d)", i, status);
    }
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (c) Only a proof that was checked against an issued PIN is a wrong guess. Proofs sent with nothing to
 * check them against (no /pair-pin-start, no first step) counted as failures and kept PIN pairing locked
 * for everybody. */
static void case_pin_lockout_needs_a_guess(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("patient-client");
    unsigned char junk[256] = {1}, proof[20] = {0}, K[40];
    for (int i = 0; i < 8; i++) {
        int fd = dial();
        int status = pin_step2(fd, junk, sizeof(junk), proof);
        close(fd);
        CHECK(status == 470, "proof %d without a first step: expected 470, got %d", i, status);
    }
    int fd = dial();
    char pin[8];
    CHECK(pin_issue(fd, pin), "PIN pairing was locked by requests that never guessed a PIN");
    CHECK(pin_prove(fd, pin, K) == 200, "pair-setup-pin proof with the displayed PIN");
    CHECK(pin_step3(fd, ed, K) == 200, "pair-setup-pin step 3");
    close(fd);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (c) A PIN is for the address that asked for it: the user of another device must not be able to use a
 * PIN that the glasses are showing for somebody else. */
static void case_pin_bound_to_address(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("address-client");
    char pin[8];
    unsigned char K[40];
    int phone = dial();
    CHECK(pin_issue(phone, pin), "pair-pin-start");
    close(phone); /* the PIN stays on the glasses */
    usleep(300000);
    int other = dial_from("127.0.0.2");
    int stolen = pin_step1(other, &(reply_t){0});
    close(other);
    CHECK(stolen != 200, "another address started pair-setup-pin with a PIN it did not ask for");
    CHECK(stolen == 470, "expected 470, got %d", stolen);
    phone = dial(); /* a new connection: the PIN goes with the address, not with the connection */
    CHECK(pin_prove(phone, pin, K) == 200, "the address that asked for the PIN could not use it");
    CHECK(pin_step3(phone, ed, K) == 200, "pair-setup-pin step 3");
    close(phone);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

static int options_from_second_host(void) {
    int fd = dial_from("127.0.0.2");
    int status = rtsp(fd, "OPTIONS", "*", "", NULL, 0, NULL);
    close(fd);
    return status;
}

/* (b) A client in the middle of PIN pairing (its user is typing the PIN) has not reached SETUP yet, but
 * one request from another host must not throw it out. */
static void case_pairing_client_keeps_slot(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("typing-client");
    char pin[8];
    unsigned char K[40];
    int phone = dial();
    CHECK(pin_issue(phone, pin), "pair-pin-start");
    int status = options_from_second_host();
    CHECK(status == 409, "PIN shown: second host got %d, want 409", status);
    CHECK(pin_prove(phone, pin, K) == 200, "the client that is being paired lost its connection");
    status = options_from_second_host();
    CHECK(status == 409, "PIN proof accepted: second host got %d, want 409", status);
    CHECK(pin_step3(phone, ed, K) == 200, "pair-setup-pin step 3");
    CHECK(pair_verify(phone, ed, NULL) == 200, "pair-verify");
    status = options_from_second_host();
    CHECK(status == 409, "pair-verify done: second host got %d, want 409", status);
    CHECK(setup_request(phone) == 200, "SETUP");
    CHECK(rx_wait("\"event\":\"client_verified\"", NULL, 0, 3000), "no client_verified event");
    close(phone);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (b) REJECT ends the refused client's connection. Left open, a host that nobody approved kept the one
 * client slot, and every other device was answered 409. Until the answer the client keeps its place. */
static void case_reject_frees_slot(void) {
    CHECK(rx_start("0"), "receiver did not start");
    int unwanted = dial_from("127.0.0.2");
    CHECK(setup_request(unwanted) == 200, "SETUP");
    CHECK(rx_wait("\"event\":\"client\"", NULL, 0, 3000), "no client event");
    int phone = dial();
    int waiting = rtsp(phone, "OPTIONS", "*", "", NULL, 0, NULL);
    close(phone);
    CHECK(waiting == 409, "a client waiting for consent was replaced (second host got %d)", waiting);
    CHECK(rtsp(unwanted, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "client waiting for consent was dropped");

    rx_command("REJECT\n");
    CHECK(peer_closed(unwanted, 3000), "REJECT left the refused client's connection open");
    close(unwanted);
    phone = dial();
    int after = rtsp(phone, "OPTIONS", "*", "", NULL, 0, NULL);
    CHECK(after == 200, "after REJECT the next client got %d, want 200", after);
    CHECK(setup_request(phone) == 200, "SETUP after REJECT");
    CHECK(rx_wait("\"event\":\"client\"", NULL, 0, 3000), "no client event after REJECT");
    close(phone);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (c) With PIN pairing off, /pair-pin-start must not make the glasses show a PIN. */
static void case_pin_start_in_open_mode(void) {
    CHECK(rx_start("0"), "receiver did not start");
    int fd = dial();
    int status = rtsp(fd, "POST", "/pair-pin-start", "", NULL, 0, NULL);
    close(fd);
    CHECK(!rx_wait("\"event\":\"pin\"", NULL, 0, 500), "a PIN was displayed although PIN pairing is off");
    CHECK(status == 403, "expected 403, got %d", status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* (d) The Bluetooth LE discovery request (RTSP/1.0, no CSeq) is the one request without CSeq that is
 * served with the video-URL channel off. With a Host header it was routed to the HLS playlist handler. */
static void case_discovery_request_url_channel_off(void) {
    CHECK(rx_start("0"), "receiver did not start");
    reply_t rep;
    unsigned char txt[2048];
    int fd = dial();
    int status = request(fd, "GET", "/info?txtAirPlay", "RTSP/1.0", "Host: x\r\n", NULL, 0, &rep);
    close(fd);
    CHECK(status == 200 && reply_data(&rep, "txtAirPlay", txt, sizeof(txt)) > 0,
          "discovery request was not answered by /info (status %d)", status);
    fd = dial();
    status = request(fd, "GET", "/master.m3u8?txtRAOP", "RTSP/1.0", "Host: x\r\n", NULL, 0, &rep);
    close(fd);
    CHECK(status != 404, "a playlist request reached the HLS handler");
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* A second "first SETUP" on one connection replaced the running timing/audio/mirror objects. */
static void case_repeated_first_setup(void) {
    CHECK(rx_start("0"), "receiver did not start");
    int fd = dial();
    CHECK(setup_request(fd) == 200, "SETUP");
    CHECK(rx_wait("\"event\":\"client\"", NULL, 0, 3000), "no client event");
    int again = setup_request(fd);
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(again == 400, "second first SETUP: expected 400, got %d", again);
    CHECK(!rx_wait("\"event\":\"client\"", NULL, 0, 300), "the repeated SETUP was announced as a new client");
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* A first SETUP after a TEARDOWN of the whole session, on the same connection, starts a new session: the
 * check against a repeated first SETUP must not refuse it. Such a TEARDOWN leaves the timing thread of the
 * old session running, and the new session must not simply forget it: the receiver would have one more
 * thread and socket every time (LeakSanitizer does not see that, the thread still points at its own data). */
static void case_setup_after_teardown(void) {
    CHECK(rx_start("0"), "receiver did not start");
    char line[1024];
    int fd = dial();
    CHECK(setup_request(fd) == 200, "SETUP");
    CHECK(rx_wait("\"event\":\"client\"", line, sizeof(line), 3000), "no client event");
    rx_command("ADMIT %llu\n", (unsigned long long)epoch_of(line));
    int threads = rx_threads();
    for (int i = 0; i < 3; i++) {
        CHECK(rtsp(fd, "TEARDOWN", "rtsp://127.0.0.1/1", "", NULL, 0, NULL) == 200, "TEARDOWN");
        int again = setup_request(fd);
        CHECK(again == 200, "first SETUP after TEARDOWN: expected 200, got %d", again);
    }
    CHECK(threads > 0 && rx_threads() == threads, "the receiver had %d threads after the first SETUP and has "
          "%d after three more: timing threads of sessions that were torn down", threads, rx_threads());
    CHECK(rtsp(fd, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "connection unusable after the last SETUP");
    close(fd);
    usleep(300000);
    CHECK(rx_alive(), "receiver died (wait status 0x%x)", g_rx.status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* A client that sends requests and never reads the replies. The receiver's one server thread sends every
 * reply with a blocking send(): once the buffers between the two were full it waited there for as long as
 * that client stayed connected, and nobody else was answered. */
static void case_client_that_never_reads(void) {
    CHECK(rx_start("0"), "receiver did not start");
    /* The receiver reads 1024 bytes at a time and cannot parse two requests from one read. Empty lines
     * after a request are skipped, so 1024 bytes of them keep any two requests in different reads however
     * fast they are sent. */
    char req[32 + 1024];
    int len = snprintf(req, sizeof(req), "GET /info RTSP/1.0\r\n" CSEQ "\r\n");
    for (int i = 0; i < 1024; i += 2) memcpy(req + len + i, "\r\n", 2);
    len += 1024;

    /* that client is a child process: it sends until the receiver hangs up on it */
    pid_t deaf = fork();
    CHECK(deaf >= 0, "fork");
    if (deaf == 0) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        int smallest = 1; /* the kernel raises it to its minimum */
        struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons((uint16_t)g_rx.port)};
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &smallest, sizeof(smallest));
        if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) _exit(2);
        while (send(fd, req, (size_t)len, MSG_NOSIGNAL) == len) {
        }
        _exit(0);
    }
    /* Meanwhile a second host asks, again and again, and must be answered within 5 s every time. HTTP/1.1
     * is refused (403) whoever asks: these requests do not compete for the client slot, so they are not
     * what ends the other connection. */
    int64_t start = now_ms(), longest = 0;
    int status = 403, child = 0;
    bool hung_up = false;
    while (status == 403 && !hung_up && now_ms() - start < 30000) {
        int other = dial_from("127.0.0.2");
        struct timeval bound = {.tv_sec = 5};
        setsockopt(other, SOL_SOCKET, SO_RCVTIMEO, &bound, sizeof(bound));
        int64_t asked = now_ms();
        status = request(other, "GET", "/info", "HTTP/1.1", "", NULL, 0, NULL);
        close(other);
        if (now_ms() - asked > longest) longest = now_ms() - asked;
        usleep(50000);
        hung_up = waitpid(deaf, &child, WNOHANG) == deaf;
    }
    if (!hung_up) {
        kill(deaf, SIGKILL);
        waitpid(deaf, &child, 0);
    }
    CHECK(status == 403, "while a client did not read its replies, a second host got no answer in %lld ms "
          "(status %d)", (long long)longest, status);
    CHECK(hung_up && WIFEXITED(child) && WEXITSTATUS(child) == 0, "the client that does not read was still "
          "connected after %lld s (wait status 0x%x)", (long long)((now_ms() - start) / 1000), child);
    status = options_from_second_host();
    CHECK(status == 200, "second host afterwards: got %d, want 200", status);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* There is one pairing hold for the whole receiver, and it stays with the address it started for: while
 * it runs, a PIN shown to another address starts none. (A hold per address, or one that moves to whoever
 * asks last, lets two addresses that cannot pair keep everybody else out by taking turns.) */
static void case_one_pairing_hold_at_a_time(void) {
    CHECK(rx_start("1"), "receiver did not start");
    char pin[8];
    int first = dial_from("127.0.0.2");
    CHECK(pin_issue(first, pin), "pair-pin-start");
    close(first);
    usleep(300000);
    int second = dial();
    CHECK(pin_issue(second, pin), "pair-pin-start from another address");
    int status = options_from_second_host();
    CHECK(status == 200, "a second pairing hold started while the first was running (its owner got %d)", status);
    close(second);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Wrong PINs from one host build a long per-address back-off (16 s after 4 failures), while the global
 * ceiling caps delay for other hosts at 8 s; a successful pairing from 127.0.0.1 must not clear 127.0.0.2's
 * per-address lockout. */
static void case_pin_backoff_isolated_by_address(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("isolated-legit");
    char pin[8], wrong[8];
    unsigned char K[40];
    for (int n = 1; n <= 4; n++) {
        if (n > 1) sleep((1u << (n - 1)) + 1);
        int bad = dial_from("127.0.0.2");
        CHECK(pin_issue(bad, pin), "pair-pin-start before attacker failure %d", n);
        snprintf(wrong, sizeof(wrong), "%04d", (atoi(pin) + 1) % 10000);
        CHECK(pin_prove(bad, wrong, K) == 470, "attacker wrong PIN %d must fail", n);
        close(bad);
    }
    /* Wait 9 s: global 8 s ceiling is over, while 127.0.0.2 still has ~7 s left of its 16 s back-off. */
    sleep(9);
    int probe = dial_from("127.0.0.2");
    CHECK(rtsp(probe, "POST", "/pair-pin-start", "", NULL, 0, NULL) == 470,
          "127.0.0.2 must still be locked out at 9 s");
    close(probe);

    int legit = dial();
    CHECK(pin_issue(legit, pin), "127.0.0.1 must be able to request a PIN after 8 s global ceiling");
    CHECK(pin_prove(legit, pin, K) == 200, "127.0.0.1 valid PIN proof");
    CHECK(pin_step3(legit, ed, K) == 200, "127.0.0.1 pair-setup-pin step 3");
    close(legit);

    /* Immediately after 127.0.0.1 succeeds, 127.0.0.2 must still remain locked out for its own window. */
    probe = dial_from("127.0.0.2");
    int status = rtsp(probe, "POST", "/pair-pin-start", "", NULL, 0, NULL);
    close(probe);
    CHECK(status == 470, "127.0.0.1 pairing cleared 127.0.0.2 per-address back-off (got %d, want 470)", status);

    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Rotating source addresses must still hit receiver-wide exponential back-off that keeps doubling
 * past the old 8 s ceiling (1, 2, 4, 8, 16, ... 3600 s) instead of getting capped guesses. */
static void case_pin_backoff_global_doubles_past_8s(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("global-exp-legit");
    char pin[8], wrong[8];
    unsigned char K[40];
    static const char *const attackers[5] = {
        "127.0.0.2", "127.0.0.3", "127.0.0.4", "127.0.0.5", "127.0.0.6",
    };

    for (int i = 0; i < 5; i++) {
        if (i > 0) {
            /* global wait after failure i is 2^(i-1) s (1, 2, 4, 8 s); wait +1 s for integer second edge */
            sleep((1u << (i - 1)) + 1);
        }
        int bad = dial_from(attackers[i]);
        CHECK(pin_issue(bad, pin), "pair-pin-start from %s (attempt %d)", attackers[i], i + 1);
        snprintf(wrong, sizeof(wrong), "%04d", (atoi(pin) + 1) % 10000);
        CHECK(pin_prove(bad, wrong, K) == 470, "wrong PIN from %s", attackers[i]);
        close(bad);

        if (i == 0) {
            int probe = dial_from("127.0.0.7");
            int status = rtsp(probe, "POST", "/pair-pin-start", "", NULL, 0, NULL);
            close(probe);
            CHECK(status == 470, "different host must hit 1 s global back-off (got %d, want 470)", status);
        }
    }

    /* After 5 failures across 5 distinct addresses, global back-off is 16 s (> old 8 s ceiling). */
    sleep(10);
    int probe6 = dial_from("127.0.0.7");
    int status = rtsp(probe6, "POST", "/pair-pin-start", "", NULL, 0, NULL);
    close(probe6);
    CHECK(status == 470, "6th distinct host must still be locked out at 10 s (16 s global back-off; got %d)", status);

    sleep(7);
    int legit = dial();
    CHECK(pin_issue(legit, pin), "pair-pin-start from 127.0.0.1 after 16 s global back-off");
    CHECK(pin_prove(legit, pin, K) == 200, "127.0.0.1 valid PIN proof");
    CHECK(pin_step3(legit, ed, K) == 200, "127.0.0.1 step 3");
    close(legit);

    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Newly PIN-paired connection whose initial pairing hold is not held (e.g. expired or owned by another
 * host) must still receive the 5 s /pair-verify step-1 hold so bystander OPTIONS cannot evict it
 * between step 1 and step 2 (where register_check is false). */
static void case_newly_paired_verify_hold_survives_bystander(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("newly-paired-no-hold");
    char pin[8];
    unsigned char K[40];

    /* 127.0.0.2 consumes the single receiver-wide 60 s pairing hold. */
    int other_holder = dial_from("127.0.0.2");
    CHECK(pin_issue(other_holder, pin), "127.0.0.2 takes the single pairing hold");
    close(other_holder);
    usleep(200000);

    /* 127.0.0.1 pairs via PIN without owning the pairing hold, then enters /pair-verify step 1. */
    int phone = dial();
    CHECK(pin_issue(phone, pin), "127.0.0.1 pair-pin-start");
    CHECK(pin_prove(phone, pin, K) == 200, "127.0.0.1 pair-setup-pin proof");
    CHECK(pin_step3(phone, ed, K) == 200, "127.0.0.1 pair-setup-pin step 3");

    unsigned char cpk[32];
    x25519_key_t *ours = NULL;
    reply_t rep = {0};
    CHECK(pair_verify_step1(phone, ed, cpk, &ours, &rep) == 200 && ours != NULL,
          "newly paired client /pair-verify step 1");

    /* Bystander OPTIONS between step 1 and step 2 must get 409, not evict the connection. */
    int bystander = dial_from("127.0.0.3");
    int opt1 = rtsp(bystander, "OPTIONS", "*", "", NULL, 0, NULL);
    close(bystander);
    CHECK(opt1 == 409, "bystander between newly-paired step 1 and step 2 got %d, want 409", opt1);

    int s2 = pair_verify_step2(phone, ed, cpk, ours, &rep, false);
    x25519_key_destroy(ours);
    CHECK(s2 == 200, "newly paired client /pair-verify step 2 failed after bystander (got %d)", s2);

    bystander = dial_from("127.0.0.3");
    int opt2 = rtsp(bystander, "OPTIONS", "*", "", NULL, 0, NULL);
    close(bystander);
    CHECK(opt2 == 409, "bystander between newly-paired step 2 and SETUP got %d, want 409", opt2);

    CHECK(setup_request(phone) == 200, "newly paired client SETUP");
    CHECK(rx_wait("\"event\":\"client_verified\"", NULL, 0, 3000), "no client_verified event");
    close(phone);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* While 127.0.0.2 holds the pairing hold, a valid PIN from 127.0.0.1 must not hijack or cancel 127.0.0.2's hold. */
static void case_hold_paired_scoped_to_holder_address(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("other-peer");
    char pin[8];
    unsigned char K[40];

    int holder = dial_from("127.0.0.2");
    CHECK(pin_issue(holder, pin), "127.0.0.2 starts pairing hold");
    close(holder);
    usleep(200000);

    int other = dial();
    CHECK(pin_issue(other, pin), "127.0.0.1 requests its own PIN while hold belongs to 127.0.0.2");
    CHECK(pin_prove(other, pin, K) == 200, "127.0.0.1 proves PIN");
    CHECK(pin_step3(other, ed, K) == 200, "127.0.0.1 registers key");
    close(other);

    /* 127.0.0.2 still owns the active pairing hold and keeps the slot against 127.0.0.1. */
    holder = dial_from("127.0.0.2");
    CHECK(rtsp(holder, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "127.0.0.2 re-takes slot");
    other = dial();
    int status = rtsp(other, "OPTIONS", "*", "", NULL, 0, NULL);
    CHECK(status == 409, "127.0.0.2 pairing hold must remain active against 127.0.0.1 (got %d, want 409)", status);
    close(other);
    close(holder);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Enrolls `ed` via PIN from `src_ip` and persists it with ADMIT_REMEMBER so subsequent connections from
 * another address (e.g. 127.0.0.1) exercise remembered-phone pair-verify without an active pairing hold. */
static bool enroll_remembered_client_from(const char *src_ip, const ed25519_key_t *ed) {
    char pin[8];
    unsigned char K[40];
    char line[1024];
    int fd = dial_from(src_ip);
    if (fd < 0) return false;
    bool ok = pin_issue(fd, pin) &&
              pin_prove(fd, pin, K) == 200 &&
              pin_step3(fd, ed, K) == 200 &&
              pair_verify(fd, ed, NULL) == 200 &&
              setup_request(fd) == 200 &&
              rx_wait("\"event\":\"client_verified\"", line, sizeof(line), 3000);
    if (ok) {
        rx_command("ADMIT_REMEMBER %llu\n", (unsigned long long)epoch_of(line));
        usleep(300000);
    }
    close(fd);
    if (ok) {
        ok = rx_wait("\"event\":\"disconnected\"", NULL, 0, 4000);
    }
    return ok;
}

/* A remembered phone in PIN mode must reach SETUP reliably across step 1 -> step 2 -> SETUP even while
 * another host repeatedly sends OPTIONS (previously 0/20). Enrolls from 127.0.0.3 so 127.0.0.1 has no
 * pairing hold and is protected strictly by verify_hold + verified_handoff. */
static void case_remembered_phone_survives_bystander_options(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("remembered-phone");
    CHECK(enroll_remembered_client_from("127.0.0.3", ed), "initial remembered-client enrollment");

    pid_t spammer = fork();
    if (spammer == 0) {
        for (;;) {
            int s = dial_from("127.0.0.2");
            if (s >= 0) {
                (void)rtsp(s, "OPTIONS", "*", "", NULL, 0, NULL);
                close(s);
            }
            usleep(5000);
        }
    }

    int successes = 0;
    for (int i = 0; i < 10; i++) {
        int phone = dial();
        unsigned char cpk[32];
        x25519_key_t *ours = NULL;
        reply_t rep = {0};
        int s1 = pair_verify_step1(phone, ed, cpk, &ours, &rep);
        if (s1 == 200 && ours) {
            usleep(30000); /* allow bystander OPTIONS to arrive between step 1 and step 2 */
            int s2 = pair_verify_step2(phone, ed, cpk, ours, &rep, false);
            x25519_key_destroy(ours);
            if (s2 == 200) {
                usleep(30000); /* allow bystander OPTIONS to arrive between step 2 and SETUP */
                if (setup_request(phone) == 200) {
                    successes++;
                }
            }
        } else if (ours) {
            x25519_key_destroy(ours);
        }
        close(phone);
        usleep(30000);
    }

    kill(spammer, SIGKILL);
    waitpid(spammer, NULL, 0);
    CHECK(successes == 10, "remembered phone reached SETUP only %d/10 times under bystander OPTIONS", successes);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Replaying a remembered phone's public key in /pair-verify step 1 with a forged step-2 signature must
 * immediately drop the step-1 hold and trigger cool-down so the attacker cannot keep blocking the real phone. */
static void case_spoofed_registered_pk_cannot_hold_slot(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("victim-phone");
    CHECK(enroll_remembered_client_from("127.0.0.3", ed), "initial remembered-client enrollment");

    /* Attacker replays registered pk in step 1, then fails step 2 with a forged signature -> 470 + cool-down. */
    int bad = dial_from("127.0.0.2");
    unsigned char cpk[32];
    x25519_key_t *ours = NULL;
    reply_t rep = {0};
    CHECK(pair_verify_step1(bad, ed, cpk, &ours, &rep) == 200, "attacker step 1 with replayed pk");
    if (ours) {
        int s2 = pair_verify_step2(bad, ed, cpk, ours, &rep, true);
        x25519_key_destroy(ours);
        CHECK(s2 == 470, "forged step-2 signature must fail with 470 (got %d)", s2);
    }
    close(bad);

    /* During cool-down, attacker re-sends step 1 and parks the connection: it must get no hold. */
    int parked = dial_from("127.0.0.2");
    ours = NULL;
    CHECK(pair_verify_step1(parked, ed, cpk, &ours, &rep) == 200, "attacker second step 1 during cool-down");
    if (ours) x25519_key_destroy(ours);

    int legit = dial();
    CHECK(pair_verify(legit, ed, NULL) == 200, "real phone must evict attacker parked during verify cool-down");
    CHECK(setup_request(legit) == 200, "real phone SETUP");
    close(legit);
    close(parked);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Slow (~35 s). A connection that finished /pair-verify step 2 in PIN mode but never sends SETUP keeps the
 * slot only for VERIFIED_SETUP_GRACE (30 s), not forever. */
static void case_verified_handoff_expires_without_setup(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("slow-handoff");
    CHECK(enroll_remembered_client_from("127.0.0.3", ed), "initial remembered-client enrollment");

    int phone = dial();
    CHECK(pair_verify(phone, ed, NULL) == 200, "pair-verify");
    CHECK(options_from_second_host() == 409, "verified phone must hold slot before SETUP");
    sleep(32);
    CHECK(options_from_second_host() == 200, "verified handoff must expire after 30 s without SETUP");
    close(phone);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Slow (about 3.5 minutes). The back-off after wrong PINs keeps doubling: after the 7th wrong PIN the next
 * attempt has to wait 128 s. It used to stop growing at 64 s. (The one-hour ceiling is not waited for.) */
static void case_pin_backoff_keeps_doubling(void) {
    CHECK(rx_start("1"), "receiver did not start");
    char pin[8], wrong[8];
    unsigned char K[40];
    for (int n = 1; n <= 7; n++) {
        if (n > 1) sleep((1u << (n - 1)) + 1); /* the back-off that wrong PIN n-1 started */
        int fd = dial();
        CHECK(pin_issue(fd, pin), "pair-pin-start before wrong PIN %d", n);
        snprintf(wrong, sizeof(wrong), "%04d", (atoi(pin) + 1) % 10000);
        CHECK(pin_prove(fd, wrong, K) == 470, "wrong PIN %d must fail", n);
        close(fd);
    }
    sleep(66);
    int fd = dial();
    int status = rtsp(fd, "POST", "/pair-pin-start", "", NULL, 0, NULL);
    close(fd);
    CHECK(status == 470, "66 s after the 7th wrong PIN a new PIN was to be had (got %d, want 470)", status);
    CHECK(!rx_wait("\"event\":\"pin\"", NULL, 0, 200), "a PIN was displayed during back-off");
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Slow (about 2 minutes). A PIN that nobody used is gone after 120 s. */
static void case_pin_expires(void) {
    CHECK(rx_start("1"), "receiver did not start");
    char pin[8];
    unsigned char K[40];
    int fd = dial();
    CHECK(pin_issue(fd, pin), "pair-pin-start");
    close(fd);
    sleep(121);
    fd = dial();
    int status = pin_step1(fd, &(reply_t){0});
    close(fd);
    CHECK(status == 470, "a PIN shown 121 s ago started pair-setup-pin (got %d, want 470)", status);
    fd = dial();
    CHECK(pin_issue(fd, pin), "pair-pin-start after the old PIN expired");
    CHECK(pin_prove(fd, pin, K) == 200, "pair-setup-pin proof with the new PIN");
    close(fd);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Slow (about 1 minute). A client that asked for a PIN and never finishes pairing keeps the slot for 60 s,
 * not for as long as it stays connected. */
static void case_pairing_hold_ends(void) {
    CHECK(rx_start("1"), "receiver did not start");
    char pin[8];
    int holder = dial_from("127.0.0.2");
    CHECK(pin_issue(holder, pin), "pair-pin-start");
    for (int i = 0; i < 3; i++) {
        sleep(21);
        CHECK(rtsp(holder, "OPTIONS", "*", "", NULL, 0, NULL) == 200, "holder connection after %d s", 21 * (i + 1));
    }
    int phone = dial();
    int status = rtsp(phone, "OPTIONS", "*", "", NULL, 0, NULL);
    CHECK(status == 200, "63 s after its first request an unpaired client still held the slot (got %d)", status);
    close(phone);
    close(holder);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Slow (about 1 minute). The hold runs for 60 s from the moment the PIN was shown. A host that cannot pair
 * renewed it for as long as it liked: a new connection from the same address and another /pair-pin-start
 * before the 60 s were over. And when it is over, asking again must not start the next one. */
static void case_pairing_hold_not_renewable(void) {
    CHECK(rx_start("1"), "receiver did not start");
    char pin[8];
    int unpaired = dial();
    CHECK(pin_issue(unpaired, pin), "pair-pin-start");
    int64_t shown = now_ms();
    int status = options_from_second_host();
    CHECK(status == 409, "PIN shown: second host got %d, want 409", status);

    sleep_until(shown + 50000);
    int again = dial();
    CHECK(pin_issue(again, pin), "second pair-pin-start, from a new connection");
    close(unpaired);
    status = options_from_second_host();
    CHECK(status == 409, "50 s after the PIN was shown the hold was gone (second host got %d)", status);

    sleep_until(shown + 63000);
    status = options_from_second_host();
    CHECK(status == 200, "63 s after the first PIN was shown, 13 s after the host asked again, the second "
          "host was still kept out (got %d)", status);
    close(again);

    int third = dial();
    CHECK(pin_issue(third, pin), "third pair-pin-start");
    status = options_from_second_host();
    CHECK(status == 200, "a new hold started right after one that ended without a pairing (second host "
          "got %d)", status);
    close(third);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Starts a PIN request from 127.0.0.1 on a new connection and returns what the second host is told right
 * after it: 409 if the request started a pairing hold, 200 if it did not; 0 if no PIN was shown. */
static int second_host_after_pin_request(int *fd, char pin[8]) {
    *fd = dial();
    return pin_issue(*fd, pin) ? options_from_second_host() : 0;
}

/* Slow (about 4 minutes). After a hold that ended without a pairing nobody gets a hold for 60 s, after
 * the next such hold for 120 s (and so on, up to one hour, which is not waited for). */
static void case_pairing_hold_cooldown_doubles(void) {
    CHECK(rx_start("1"), "receiver did not start");
    char pin[8];
    int fd;
    int status = second_host_after_pin_request(&fd, pin);
    int64_t first = now_ms();
    CHECK(status == 409, "first PIN request: second host got %d, want 409", status);
    close(fd);

    sleep_until(first + 63000);
    status = second_host_after_pin_request(&fd, pin);
    CHECK(status == 200, "3 s into the first cool-down a hold started (second host got %d)", status);
    close(fd);

    sleep_until(first + 123000);
    status = second_host_after_pin_request(&fd, pin);
    int64_t second = now_ms();
    CHECK(status == 409, "the first cool-down (60 s) was not over after 63 s (second host got %d)", status);
    close(fd);

    sleep_until(second + 60000 + 64000);
    status = second_host_after_pin_request(&fd, pin);
    CHECK(status == 200, "the second cool-down was over after 64 s: it did not double (second host got %d)",
          status);
    close(fd);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

/* Slow (about 3 minutes). A correct PIN ends the counting: the hold in which a client was paired is not
 * followed by a cool-down, although the hold before it had ended without a pairing. */
static void case_pairing_resets_hold_cooldown(void) {
    CHECK(rx_start("1"), "receiver did not start");
    ed25519_key_t *ed = client_key("cooldown-client");
    char pin[8];
    unsigned char K[40];
    int fd;
    int status = second_host_after_pin_request(&fd, pin);
    int64_t first = now_ms();
    CHECK(status == 409, "first PIN request: second host got %d, want 409", status);
    close(fd);

    sleep_until(first + 63000);
    status = second_host_after_pin_request(&fd, pin);
    CHECK(status == 200, "3 s into the cool-down a hold started (second host got %d)", status);
    close(fd);

    sleep_until(first + 123000);
    status = second_host_after_pin_request(&fd, pin);
    int64_t second = now_ms();
    CHECK(status == 409, "the cool-down (60 s) was not over after 63 s (second host got %d)", status);
    CHECK(pin_prove(fd, pin, K) == 200, "pair-setup-pin proof with the displayed PIN");
    CHECK(pin_step3(fd, ed, K) == 200, "pair-setup-pin step 3");
    close(fd);

    sleep_until(second + 63000);
    status = second_host_after_pin_request(&fd, pin);
    CHECK(status == 409, "a cool-down followed the hold in which a client was paired (second host got %d)",
          status);
    close(fd);
    ed25519_key_destroy(ed);
    CHECK(rx_stop(), "receiver did not exit cleanly (status %d)", g_rx.status);
}

static const struct {
    const char *name; /* slow_...: runs only when named on the command line */
    void (*run)(void);
} CASES[] = {
    {"legit_open", case_legit_open},
    {"legit_pin", case_legit_pin},
    {"session_id_on_rtsp", case_session_id_on_rtsp},
    {"overlong_headers", case_overlong_headers},
    {"low_order_ecdh", case_low_order_ecdh},
    {"bystander_cannot_drop_session", case_bystander_cannot_drop_session},
    {"idle_connection_keeps_nobody_out", case_idle_connection_keeps_nobody_out},
    {"owner_can_reconnect", case_owner_can_reconnect},
    {"pin_not_issued", case_pin_not_issued},
    {"pin_one_shot", case_pin_one_shot},
    {"pin_backoff", case_pin_backoff},
    {"pin_steps_out_of_order", case_pin_steps_out_of_order},
    {"srp_zero_public_key", case_srp_zero_public_key},
    {"url_channel_off", case_url_channel_off},
    {"request_line_without_protocol", case_request_line_without_protocol},
    {"pin_lockout_needs_a_guess", case_pin_lockout_needs_a_guess},
    {"discovery_request_url_channel_off", case_discovery_request_url_channel_off},
    {"pin_bound_to_address", case_pin_bound_to_address},
    {"pairing_client_keeps_slot", case_pairing_client_keeps_slot},
    {"reject_frees_slot", case_reject_frees_slot},
    {"pin_start_in_open_mode", case_pin_start_in_open_mode},
    {"repeated_first_setup", case_repeated_first_setup},
    {"setup_after_teardown", case_setup_after_teardown},
    {"client_that_never_reads", case_client_that_never_reads},
    {"one_pairing_hold_at_a_time", case_one_pairing_hold_at_a_time},
    {"pin_backoff_isolated_by_address", case_pin_backoff_isolated_by_address},
    {"pin_backoff_global_doubles_past_8s", case_pin_backoff_global_doubles_past_8s},
    {"newly_paired_verify_hold_survives_bystander", case_newly_paired_verify_hold_survives_bystander},
    {"hold_paired_scoped_to_holder_address", case_hold_paired_scoped_to_holder_address},
    {"remembered_phone_survives_bystander_options", case_remembered_phone_survives_bystander_options},
    {"spoofed_registered_pk_cannot_hold_slot", case_spoofed_registered_pk_cannot_hold_slot},
    {"slow_verified_handoff_expires_without_setup", case_verified_handoff_expires_without_setup},
    {"slow_pin_backoff_keeps_doubling", case_pin_backoff_keeps_doubling},
    {"slow_pin_expires", case_pin_expires},
    {"slow_pairing_hold_ends", case_pairing_hold_ends},
    {"slow_pairing_hold_not_renewable", case_pairing_hold_not_renewable},
    {"slow_pairing_hold_cooldown_doubles", case_pairing_hold_cooldown_doubles},
    {"slow_pairing_resets_hold_cooldown", case_pairing_resets_hold_cooldown},
};

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s /path/to/lume_airplay [case ...]\n", argv[0]);
        return 2;
    }
    g_bin = realpath(argv[1], NULL); /* each receiver runs in its own temporary directory */
    if (!g_bin) {
        perror(argv[1]);
        return 2;
    }
    signal(SIGPIPE, SIG_IGN);
    int timing_fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in timing = {.sin_family = AF_INET};
    socklen_t timing_len = sizeof(timing);
    timing.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(timing_fd, (struct sockaddr *)&timing, sizeof(timing)) != 0 ||
        getsockname(timing_fd, (struct sockaddr *)&timing, &timing_len) != 0) {
        perror("timing socket");
        return 2;
    }
    g_timing_port = ntohs(timing.sin_port);
    for (size_t i = 0; i < sizeof(CASES) / sizeof(CASES[0]); i++) {
        bool wanted = argc == 2 && strncmp(CASES[i].name, "slow_", 5) != 0;
        for (int a = 2; a < argc; a++) wanted = wanted || strcmp(argv[a], CASES[i].name) == 0;
        if (!wanted) continue;
        g_case_failed = false;
        fprintf(stderr, "[ RUN  ] %s\n", CASES[i].name);
        CASES[i].run();
        if (g_case_failed) g_failures++;
        rx_cleanup();
        fprintf(stderr, "[ %s ] %s\n", g_case_failed ? "FAIL" : " OK ", CASES[i].name);
    }
    fprintf(stderr, "%d case(s) failed\n", g_failures);
    return g_failures ? 1 : 0;
}
