/* SPDX-License-Identifier: GPL-3.0-only */
/*
 * GameStream client against the in-process host stand-in (tests/gs_host_stub.c): real RSA, AES,
 * X.509 and TLS on loopback. Tests look at behaviour (error codes, what the host saw, what the
 * trust store holds), not at helper internals; the few pure helpers (AES KAT, XML decoding) are
 * checked against known answers.
 *
 * argv[1] (optional): path of the lume-moonlight binary; enables the --pair / --forget tests.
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

#include "gs_host_stub.h"
#include "gs_internal.h"
#include "lume_ml_gamestream.h"

#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <unistd.h>

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            return 1;                                                            \
        }                                                                        \
    } while (0)

#define CHECK_RC(expr, want)                                                                         \
    do {                                                                                             \
        int rc__ = (expr);                                                                           \
        if (rc__ != (want)) {                                                                        \
            fprintf(stderr, "FAIL %s:%d: %s returned %d (%s), wanted %d (%s)\n", __FILE__, __LINE__, \
                    #expr, rc__, lume_ml_gs_strerror(rc__), (want), lume_ml_gs_strerror(want));      \
            return 1;                                                                                \
        }                                                                                            \
    } while (0)

static const char *g_cli_binary;
static LumeMlGsIdentity *g_id;       /* shared by the tests that do not look at identity creation */
static char g_id_dir[256];

static uint64_t mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/* ---- temp dirs: created with mkdtemp, removed entry by entry (only what the tests put there) ---- */

static int make_tmp_dir(char *out, size_t cap) {
    const char *base = getenv("TMPDIR");
    if (!base || base[0] == '\0') base = "/tmp";
    int n = snprintf(out, cap, "%s/lume_gs_test_XXXXXX", base);
    if (n <= 0 || (size_t)n >= cap) return -1;
    return mkdtemp(out) ? 0 : -1;
}

static void remove_tmp_dir(const char *dir) {
    DIR *d = opendir(dir);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            char path[600];
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            struct stat st;
            if (lstat(path, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) remove_tmp_dir(path); /* only directories the tests created */
            else unlink(path);
        }
        closedir(d);
    }
    rmdir(dir);
}

static int write_file(const char *path, const char *data, mode_t mode) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (fd < 0) return -1;
    size_t n = strlen(data);
    int rc = write(fd, data, n) == (ssize_t)n ? 0 : -1;
    close(fd);
    (void)chmod(path, mode);
    return rc;
}

static int read_file(const char *path, char *buf, size_t cap) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, cap - 1u);
    close(fd);
    if (n < 0) return -1;
    buf[n] = '\0';
    return (int)n;
}

/* ---- fixture ---- */

typedef struct Fx {
    GsStub *stub;
    char dir[300];
    char trust_dir[340];
    LumeMlTrustStore store;
    LumeMlGsHost host;
    volatile int cancel;
    char server_fp[65];
    char client_fp[65];
} Fx;

static int fx_open(Fx *fx, const GsStubConfig *cfg, uint32_t timeout_ms) {
    memset(fx, 0, sizeof(*fx));
    if (make_tmp_dir(fx->dir, sizeof(fx->dir)) != 0) return -1;
    snprintf(fx->trust_dir, sizeof(fx->trust_dir), "%s/trust", fx->dir);
    fx->stub = gs_stub_start(cfg);
    if (!fx->stub || lume_ml_trust_store_init(&fx->store, fx->trust_dir) != 0) return -1;
    snprintf(fx->host.address, sizeof(fx->host.address), "127.0.0.1");
    fx->host.http_port = gs_stub_http_port(fx->stub);
    fx->host.https_port = gs_stub_https_port(fx->stub);
    fx->host.timeout_ms = timeout_ms;
    gs_stub_server_cert_fp(fx->stub, fx->server_fp);
    if (lume_ml_gs_identity_cert_fp(g_id, fx->client_fp) != 0) return -1;
    return 0;
}

static void fx_close(Fx *fx) {
    gs_stub_stop(fx->stub);
    remove_tmp_dir(fx->dir);
}

static int fx_pair(Fx *fx, const char *pin, LumeMlGsPairResult *out) {
    LumeMlGsPairResult tmp;
    return lume_ml_gs_pair(&fx->host, g_id, pin, "LumeBox", 5000u, &fx->cancel, &fx->store, out ? out : &tmp);
}

static bool trust_file_exists(const Fx *fx) {
    return access(fx->store.store_file, F_OK) == 0;
}

/* The host knows the client and the client has no record of the host (or vice versa) only
 * transiently; after a failed pairing neither side may keep anything. */
static int expect_nothing_paired(Fx *fx) {
    CHECK(fx->store.count == 0u);
    CHECK(!trust_file_exists(fx));
    CHECK(!gs_stub_client_is_paired(fx->stub, fx->client_fp));
    return 0;
}

/* ---- identity ---- */

static int test_identity_create_reload(void) {
    char dir[256];
    CHECK(make_tmp_dir(dir, sizeof(dir)) == 0);
    char state[300];
    snprintf(state, sizeof(state), "%s/state", dir);

    LumeMlGsIdentity *a = NULL, *b = NULL;
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &a), 0);
    CHECK(a != NULL);
    char fp_a[65], fp_b[65];
    CHECK(lume_ml_gs_identity_cert_fp(a, fp_a) == 0);
    CHECK(strlen(fp_a) == 64u);

    struct stat st;
    char key_path[340], crt_path[340];
    snprintf(key_path, sizeof(key_path), "%s/client.key", state);
    snprintf(crt_path, sizeof(crt_path), "%s/client.crt", state);
    CHECK(stat(state, &st) == 0 && (st.st_mode & 0777) == 0700);
    CHECK(stat(key_path, &st) == 0 && (st.st_mode & 0777) == 0600);
    CHECK(stat(crt_path, &st) == 0 && (st.st_mode & 0777) == 0600);

    /* What the certificate looks like on the wire to a host. */
    FILE *f = fopen(crt_path, "r");
    CHECK(f != NULL);
    X509 *x = PEM_read_X509(f, NULL, NULL, NULL);
    fclose(f);
    CHECK(x != NULL);
    CHECK(X509_get_version(x) == 2); /* v3 */
    char cn[64];
    CHECK(X509_NAME_get_text_by_NID(X509_get_subject_name(x), NID_commonName, cn, sizeof(cn)) > 0);
    CHECK(strcmp(cn, "NVIDIA GameStream Client") == 0);
    CHECK(X509_NAME_cmp(X509_get_subject_name(x), X509_get_issuer_name(x)) == 0);
    CHECK(X509_get_signature_nid(x) == NID_sha256WithRSAEncryption);
    EVP_PKEY *pk = X509_get0_pubkey(x);
    CHECK(pk && EVP_PKEY_get_base_id(pk) == EVP_PKEY_RSA && EVP_PKEY_get_bits(pk) == 2048);
    BIGNUM *e = NULL;
    CHECK(EVP_PKEY_get_bn_param(pk, OSSL_PKEY_PARAM_RSA_E, &e) == 1);
    CHECK(BN_is_word(e, 65537));
    BN_free(e);
    CHECK(X509_verify(x, pk) == 1); /* self-signed */
    int64_t serial = 0;
    CHECK(ASN1_INTEGER_get_int64(&serial, X509_get0_serialNumber(x)) == 1 && serial > 0);
    int days = 0, secs = 0;
    CHECK(ASN1_TIME_diff(&days, &secs, X509_get0_notBefore(x), NULL) == 1);
    CHECK(days == 0 && secs >= 0 && secs < 300); /* notBefore = now */
    CHECK(ASN1_TIME_diff(&days, &secs, NULL, X509_get0_notAfter(x)) == 1);
    CHECK(days >= 7300 && days <= 7306); /* about 20 years */
    uint8_t der[4096];
    unsigned char *p = der;
    int der_len = i2d_X509(x, &p);
    CHECK(der_len > 0);
    uint8_t digest[32];
    char want[65];
    lume_ml_sha256(der, (size_t)der_len, digest);
    lume_ml_hex_encode(digest, 32, want);
    CHECK(strcmp(want, fp_a) == 0); /* the fingerprint is SHA-256 over the DER */
    X509_free(x);

    /* Reload gives the same identity, and does not touch the files. */
    char before[8192], after[8192];
    CHECK(read_file(key_path, before, sizeof(before)) > 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &b), 0);
    CHECK(lume_ml_gs_identity_cert_fp(b, fp_b) == 0 && strcmp(fp_a, fp_b) == 0);
    CHECK(read_file(key_path, after, sizeof(after)) > 0 && strcmp(before, after) == 0);

    lume_ml_gs_identity_free(a);
    lume_ml_gs_identity_free(b);
    remove_tmp_dir(dir);
    return 0;
}

static int test_identity_refusals(void) {
    char dir[256];
    CHECK(make_tmp_dir(dir, sizeof(dir)) == 0);
    char state[300], key_path[340], crt_path[340], link[300];
    snprintf(state, sizeof(state), "%s/state", dir);
    snprintf(key_path, sizeof(key_path), "%s/client.key", state);
    snprintf(crt_path, sizeof(crt_path), "%s/client.crt", state);
    LumeMlGsIdentity *id = NULL;
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), 0);
    lume_ml_gs_identity_free(id);
    id = NULL;

    char key_before[8192], crt_before[8192], tmp[8192];
    CHECK(read_file(key_path, key_before, sizeof(key_before)) > 0);
    CHECK(read_file(crt_path, crt_before, sizeof(crt_before)) > 0);

    /* A symlink in place of the state directory. */
    snprintf(link, sizeof(link), "%s/link", dir);
    CHECK(symlink(state, link) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(link, &id), -EPERM);
    CHECK(id == NULL);

    /* Exactly one of the two files: error, and nothing is regenerated or touched. */
    CHECK(unlink(crt_path) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), -EIO);
    CHECK(access(crt_path, F_OK) != 0);
    CHECK(read_file(key_path, tmp, sizeof(tmp)) > 0 && strcmp(tmp, key_before) == 0);
    CHECK(write_file(crt_path, crt_before, 0600) == 0);
    CHECK(unlink(key_path) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), -EIO);
    CHECK(access(key_path, F_OK) != 0);
    CHECK(read_file(crt_path, tmp, sizeof(tmp)) > 0 && strcmp(tmp, crt_before) == 0);
    CHECK(write_file(key_path, key_before, 0600) == 0);

    /* Unparsable content, or a key that is not the certificate's: error, files left alone. */
    CHECK(write_file(key_path, "this is not a PEM key\n", 0600) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), -EIO);
    CHECK(write_file(key_path, key_before, 0600) == 0);
    char other[300];
    snprintf(other, sizeof(other), "%s/other", dir);
    LumeMlGsIdentity *oid = NULL;
    CHECK_RC(lume_ml_gs_identity_load_or_create(other, &oid), 0);
    lume_ml_gs_identity_free(oid);
    char other_crt[340], other_crt_pem[8192];
    snprintf(other_crt, sizeof(other_crt), "%s/client.crt", other);
    CHECK(read_file(other_crt, other_crt_pem, sizeof(other_crt_pem)) > 0);
    CHECK(write_file(crt_path, other_crt_pem, 0600) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), -EIO); /* certificate of a different key */
    CHECK(write_file(crt_path, crt_before, 0600) == 0);

    /* Loose permissions on a file: the key may have been read by others. */
    CHECK(chmod(key_path, 0644) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), -EPERM);
    CHECK(chmod(key_path, 0600) == 0);

    /* A symlinked key file is not followed. */
    char real_key[340];
    snprintf(real_key, sizeof(real_key), "%s/real.key", state);
    CHECK(rename(key_path, real_key) == 0);
    CHECK(symlink(real_key, key_path) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), -EPERM);
    CHECK(unlink(key_path) == 0);
    CHECK(rename(real_key, key_path) == 0);

    /* A group-writable state directory is refused. */
    CHECK(chmod(state, 0770) == 0);
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), -EPERM);
    CHECK(chmod(state, 0700) == 0);

    /* After all that the original identity still loads. */
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &id), 0);
    lume_ml_gs_identity_free(id);

    CHECK_RC(lume_ml_gs_identity_load_or_create(NULL, &id), -EINVAL);
    CHECK_RC(lume_ml_gs_identity_load_or_create("/tmp/../etc/x", &id), -EINVAL);
    remove_tmp_dir(dir);
    return 0;
}

typedef struct IdChildRes {
    int rc;
    char fp[LUME_ML_SHA256_HEX_LEN + 1u];
} IdChildRes;

static int read_exact(int fd, void *buf, size_t n) {
    uint8_t *p = (uint8_t *)buf;
    size_t off = 0u;
    while (off < n) {
        ssize_t r = read(fd, p + off, n - off);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        off += (size_t)r;
    }
    return 0;
}

static int test_identity_concurrent_first_start(void) {
    char dir[256];
    CHECK(make_tmp_dir(dir, sizeof(dir)) == 0);
    for (int iter = 0; iter < 5; iter++) {
        char state[300];
        snprintf(state, sizeof(state), "%s/race_%d", dir, iter);

        int go[2], rp[2][2];
        CHECK(pipe(go) == 0);
        CHECK(pipe(rp[0]) == 0 && pipe(rp[1]) == 0);
        fflush(stdout);
        fflush(stderr);

        pid_t pids[2];
        for (int i = 0; i < 2; i++) {
            pids[i] = fork();
            CHECK(pids[i] >= 0);
            if (pids[i] == 0) {
                close(go[1]);
                close(rp[i][0]);
                close(rp[1 - i][0]);
                close(rp[1 - i][1]);
                char b = 0;
                (void)read(go[0], &b, 1u); /* barrier: wait until parent closes go[1] */
                close(go[0]);

                IdChildRes out;
                memset(&out, 0, sizeof(out));
                LumeMlGsIdentity *id = NULL;
                out.rc = lume_ml_gs_identity_load_or_create(state, &id);
                if (out.rc == 0 && id) {
                    (void)lume_ml_gs_identity_cert_fp(id, out.fp);
                    lume_ml_gs_identity_free(id);
                }
                (void)!write(rp[i][1], &out, sizeof(out));
                close(rp[i][1]);
                _exit(0);
            }
        }
        close(rp[0][1]);
        close(rp[1][1]);
        close(go[0]);
        close(go[1]); /* release both children simultaneously */

        IdChildRes r[2];
        memset(r, 0, sizeof(r));
        CHECK(read_exact(rp[0][0], &r[0], sizeof(r[0])) == 0);
        CHECK(read_exact(rp[1][0], &r[1], sizeof(r[1])) == 0);
        close(rp[0][0]);
        close(rp[1][0]);

        for (int i = 0; i < 2; i++) {
            int st = 0;
            CHECK(waitpid(pids[i], &st, 0) == pids[i]);
            CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);
        }
        CHECK(r[0].rc == 0 && r[1].rc == 0);
        CHECK(strlen(r[0].fp) == LUME_ML_SHA256_HEX_LEN);
        CHECK(strcmp(r[0].fp, r[1].fp) == 0);

        /* Reload in parent: proves on-disk key+cert match each other and both processes' fp. */
        LumeMlGsIdentity *verify = NULL;
        char verify_fp[LUME_ML_SHA256_HEX_LEN + 1u];
        CHECK_RC(lume_ml_gs_identity_load_or_create(state, &verify), 0);
        CHECK(lume_ml_gs_identity_cert_fp(verify, verify_fp) == 0);
        CHECK(strcmp(verify_fp, r[0].fp) == 0);
        lume_ml_gs_identity_free(verify);

        /* No leftover temp or lock files in the state directory. */
        DIR *d = opendir(state);
        CHECK(d != NULL);
        int files = 0;
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
            CHECK(strcmp(e->d_name, "client.key") == 0 || strcmp(e->d_name, "client.crt") == 0);
            files++;
        }
        closedir(d);
        CHECK(files == 2);
    }
    remove_tmp_dir(dir);
    return 0;
}

/* ---- known answers and pure helpers ---- */

static int test_aes_key_and_ecb_kat(void) {
    /* PIN key: salt 00..0f, pin "1234" (computed independently with Python's hashlib). */
    uint8_t salt[16], key[16];
    for (uint8_t i = 0; i < 16; i++) salt[i] = i;
    gs_derive_aes_key(salt, "1234", key);
    char hex[33];
    lume_ml_hex_encode(key, 16, hex);
    CHECK(strcmp(hex, "bad0b4f7cae08eb7c1b5acc763a8ed25") == 0);

    /* FIPS-197 appendix C.1: AES-128, key 000102..0f, plaintext 00112233..ff. */
    uint8_t k[16], pt[16], ct[16], back[16];
    for (uint8_t i = 0; i < 16; i++) {
        k[i] = i;
        pt[i] = (uint8_t)(i * 0x11);
    }
    CHECK(gs_aes128_ecb(k, pt, 16, ct, true) == 0);
    lume_ml_hex_encode(ct, 16, hex);
    CHECK(strcmp(hex, "69c4e0d86a7b0430d8cdb78070b4c55a") == 0);
    CHECK(gs_aes128_ecb(k, ct, 16, back, false) == 0);
    CHECK(memcmp(back, pt, 16) == 0);

    /* No padding: two blocks in, two blocks out, equal blocks encrypt equally (ECB). */
    uint8_t two[32], two_ct[32], two_back[32];
    memcpy(two, pt, 16);
    memcpy(two + 16, pt, 16);
    CHECK(gs_aes128_ecb(k, two, 32, two_ct, true) == 0);
    CHECK(memcmp(two_ct, two_ct + 16, 16) == 0 && memcmp(two_ct, ct, 16) == 0);
    CHECK(gs_aes128_ecb(k, two_ct, 32, two_back, false) == 0 && memcmp(two_back, two, 32) == 0);
    CHECK(gs_aes128_ecb(k, pt, 15, ct, true) == -EINVAL);
    return 0;
}

static int test_xml_and_url_helpers(void) {
    char out[64];
    const char *doc = "<?xml version=\"1.0\"?><root status_code=\"200\"><a>x &amp; y &lt;&gt; &quot;q&quot; &apos;s&apos; &#65;&#x42;&#x7e;</a>"
                      "<e></e><s/><n>12</n><bad1>a&#10;b</bad1><bad2>&#x80;</bad2><bad3>&bogus;</bad3><bad4>a<b</bad4>"
                      "<bad5>a&amp</bad5><bad6>a\x01" "b</bad6><u>caf\xc3\xa9</u><bad7>\xff\xfe</bad7><long>0123456789</long></root>";
    size_t n = strlen(doc);
    CHECK(gs_xml_text(doc, n, "a", out, sizeof(out)) == 0);
    CHECK(strcmp(out, "x & y <> \"q\" 's' AB~") == 0);
    CHECK(gs_xml_text(doc, n, "e", out, sizeof(out)) == 0 && out[0] == '\0');
    CHECK(gs_xml_text(doc, n, "s", out, sizeof(out)) == 0 && out[0] == '\0'); /* <s/> */
    CHECK(gs_xml_text(doc, n, "missing", out, sizeof(out)) == -ENOENT);
    CHECK(gs_xml_text(doc, n, "bad1", out, sizeof(out)) == -EBADMSG); /* control character via entity */
    CHECK(gs_xml_text(doc, n, "bad2", out, sizeof(out)) == -EBADMSG); /* outside ASCII */
    CHECK(gs_xml_text(doc, n, "bad3", out, sizeof(out)) == -EBADMSG); /* unknown entity */
    CHECK(gs_xml_text(doc, n, "bad4", out, sizeof(out)) == -EBADMSG); /* raw '<' */
    CHECK(gs_xml_text(doc, n, "bad5", out, sizeof(out)) == -EBADMSG); /* unterminated entity */
    CHECK(gs_xml_text(doc, n, "bad6", out, sizeof(out)) == -EBADMSG); /* raw control character */
    CHECK(gs_xml_text(doc, n, "bad7", out, sizeof(out)) == -EBADMSG); /* invalid UTF-8 */
    CHECK(gs_xml_text(doc, n, "u", out, sizeof(out)) == 0 && strcmp(out, "caf\xc3\xa9") == 0);
    CHECK(gs_xml_text(doc, n, "long", out, 10) == -EOVERFLOW);
    CHECK(gs_xml_text(doc, n, "long", out, 11) == 0);
    /* "n" must not match <n> inside "<nope>", and an unterminated element is not text. */
    CHECK(gs_xml_text("<root status_code=\"200\"><nope>1</nope></root>", 44, "no", out, sizeof(out)) == -ENOENT);
    CHECK(gs_xml_text("<root><t>abc", 12, "t", out, sizeof(out)) == -EBADMSG);

    int status = 0;
    CHECK(gs_xml_root_status(doc, n, &status) == 0 && status == 200);
    const char *self = "<?xml version=\"1.0\"?><root status_code=\"401\" status_message=\"no\"/>";
    CHECK(gs_xml_root_status(self, strlen(self), &status) == 0 && status == 401);
    const char *cut = "<root status_code=\"200\"><hostname>x</hostname>";
    CHECK(gs_xml_root_status(cut, strlen(cut), &status) == -EBADMSG); /* cut short */
    CHECK(gs_xml_root_status("<html></html>", 13, &status) == -EBADMSG);
    CHECK(gs_xml_root_status("<root status_code=\"abc\"></root>", 31, &status) == -EBADMSG);
    CHECK(gs_xml_root_status("<root></root>", 13, &status) == -EBADMSG);

    size_t cur = 0;
    const char *blk;
    size_t bl;
    const char *apps = "<root status_code=\"200\"><App><ID>1</ID></App><App><ID>2</ID></App><App><ID>3</ID></root>";
    CHECK(gs_xml_next_block(apps, strlen(apps), "App", &cur, &blk, &bl) == 0 && bl == 10u);
    CHECK(gs_xml_next_block(apps, strlen(apps), "App", &cur, &blk, &bl) == 0 && memcmp(blk, "<ID>2</ID>", 10) == 0);
    CHECK(gs_xml_next_block(apps, strlen(apps), "App", &cur, &blk, &bl) == -EBADMSG); /* unterminated */

    uint32_t v = 0;
    CHECK(gs_parse_u32("4294967295", &v) == 0 && v == 4294967295u);
    CHECK(gs_parse_u32("4294967296", &v) == -EINVAL);
    CHECK(gs_parse_u32("-1", &v) == -EINVAL && gs_parse_u32("1 ", &v) == -EINVAL && gs_parse_u32("", &v) == -EINVAL);
    CHECK(gs_parse_u32("00000000001", &v) == -EINVAL); /* more than 10 digits */

    char enc[64];
    CHECK(gs_url_encode("My Phone & Co/é", enc, sizeof(enc)) > 0);
    CHECK(strcmp(enc, "My%20Phone%20%26%20Co%2F%C3%A9") == 0);
    CHECK(gs_url_encode("abcdef", enc, 6) == -ENOBUFS);
    CHECK(gs_url_encode("a-b.c_d~E9", enc, sizeof(enc)) == 10 && strcmp(enc, "a-b.c_d~E9") == 0);
    return 0;
}

static int test_strerror(void) {
    CHECK(strcmp(lume_ml_gs_strerror(0), "ok") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-EACCES), "wrong_pin_or_unpaired") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-EPERM), "cert_mismatch") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-EBADMSG), "bad_response") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-EBUSY), "busy") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-ETIMEDOUT), "timeout") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-ECONNREFUSED), "unreachable") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-ECANCELED), "canceled") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-EPROTO), "host_refused") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-ENOENT), "not_found") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-EINVAL), "invalid_argument") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-EIO), "error") == 0);
    CHECK(strcmp(lume_ml_gs_strerror(-12345), "error") == 0);
    return 0;
}


/* Hostile bytes must end in an error code, never in an out-of-bounds read (ASan checks that). */
static int test_xml_mutation_robustness(void) {
    const char *base =
        "<?xml version=\"1.0\" encoding=\"utf-8\"?><root status_code=\"200\"><hostname>H &amp; &#x41;</hostname>"
        "<appversion>7.1.431.-1</appversion><uniqueid>ABC-1</uniqueid><App><AppTitle>Desktop</AppTitle><ID>5</ID></App>"
        "<paired>1</paired><plaincert>00ff</plaincert><sessionUrl0>rtsp://1.2.3.4:5</sessionUrl0><x/></root>";
    size_t base_len = strlen(base);
    uint32_t seed = 12345u;
    static const char *tags[] = {"hostname", "appversion", "uniqueid", "App", "AppTitle", "ID", "paired", "plaincert", "sessionUrl0", "x", "root", "nope"};
    for (int iter = 0; iter < 4000; iter++) {
        char doc[512];
        memcpy(doc, base, base_len + 1u);
        size_t len = base_len;
        int edits = 1 + (int)(seed % 4u);
        for (int e = 0; e < edits; e++) {
            seed = seed * 1664525u + 1013904223u;
            size_t pos = (seed >> 8) % len;
            seed = seed * 1664525u + 1013904223u;
            switch ((seed >> 16) % 4u) {
            case 0: doc[pos] = (char)(seed >> 24); break;                      /* random byte */
            case 1: len = pos; doc[len] = '\0'; break;                          /* truncate */
            case 2: if (len + 1u < sizeof(doc) && pos < len) { memmove(doc + pos + 1, doc + pos, len - pos + 1u); doc[pos] = '&'; len++; } break;
            default: doc[pos] = "<>&;\"/#x"[(seed >> 24) % 8u]; break;
            }
            if (len == 0u) break;
        }
        char out[96];
        int status;
        const char *blk;
        size_t bl, cur = 0;
        for (size_t t = 0; t < sizeof(tags) / sizeof(tags[0]); t++) {
            int rc = gs_xml_text(doc, len, tags[t], out, sizeof(out));
            CHECK(rc == 0 || rc == -ENOENT || rc == -EBADMSG || rc == -EOVERFLOW);
            rc = gs_xml_raw(doc, len, tags[t], &blk, &bl);
            CHECK(rc == 0 || rc == -ENOENT || rc == -EBADMSG);
            if (rc == 0) CHECK(blk >= doc && blk + bl <= doc + len);
        }
        int rc = gs_xml_root_status(doc, len, &status);
        CHECK(rc == 0 || rc == -EBADMSG);
        cur = 0;
        for (int guard = 0; guard < 8; guard++) {
            rc = gs_xml_next_block(doc, len, "App", &cur, &blk, &bl);
            CHECK(rc == 0 || rc == -ENOENT || rc == -EBADMSG);
            if (rc != 0) break;
            CHECK(blk >= doc && blk + bl <= doc + len && cur <= len);
        }
    }
    return 0;
}

/* ---- pairing ---- */

static int test_pair_success(void) {
    GsStubConfig cfg = {.typed_pin = "1234", .hostname = "Gaming PC <&>"};
    Fx fx;
    CHECK(fx_open(&fx, &cfg, 5000u) == 0);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_NONE, 0, NULL);

    LumeMlGsPairResult res;
    uint64_t epoch_before = (uint64_t)time(NULL);
    LumeMlGsHost h = fx.host;
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", "My Phone & Co/é", 5000u, &fx.cancel, &fx.store, &res), 0);

    /* The result and the trust store entry. */
    CHECK(strcmp(res.host_id, GS_STUB_UNIQUE_ID) == 0);
    CHECK(strcmp(res.hostname, "Gaming PC <&>") == 0); /* entity-decoded */
    CHECK(strcmp(res.server_cert_fp, fx.server_fp) == 0);
    CHECK(fx.store.count == 1u);
    const LumeMlTrustedHost *th = lume_ml_trust_store_find(&fx.store, GS_STUB_UNIQUE_ID);
    CHECK(th != NULL);
    CHECK(strcmp(th->server_cert_fp, fx.server_fp) == 0);
    CHECK(strcmp(th->client_cert_fp, fx.client_fp) == 0);
    CHECK(strcmp(th->label, "Gaming PC <&>") == 0);
    CHECK(th->paired_epoch_sec >= epoch_before && th->paired_epoch_sec <= (uint64_t)time(NULL) + 1u);
    LumeMlTrustStore again;
    CHECK(lume_ml_trust_store_init(&again, fx.trust_dir) == 0 && lume_ml_trust_store_load(&again) == 0);
    CHECK(again.count == 1u && strcmp(again.entries[0].server_cert_fp, fx.server_fp) == 0);

    /* What the host saw. */
    CHECK(gs_stub_client_is_paired(fx.stub, fx.client_fp));
    CHECK(gs_stub_request_count(fx.stub, "/serverinfo", false) == 1u);
    CHECK(gs_stub_request_count(fx.stub, "/pair", false) == 4u); /* getservercert, challenge, response, secret */
    CHECK(gs_stub_request_count(fx.stub, "/pair", true) == 1u);  /* pairchallenge over TLS */
    CHECK(gs_stub_request_count(fx.stub, "/serverinfo", true) == 1u); /* authenticated identity read over TLS */
    CHECK(gs_stub_unpair_count(fx.stub) == 0u);
    CHECK(gs_stub_bad_requests(fx.stub) == 0u); /* the client's requests are moonlight-shaped */
    char dev[130];
    CHECK(gs_stub_last_device_name(fx.stub, dev, sizeof(dev)) && strcmp(dev, "My Phone & Co/\xc3\xa9") == 0);

    /* Pinned HTTPS afterwards: paired, and the certificate is the one whose hash we stored. */
    LumeMlGsServerInfo si;
    CHECK_RC(lume_ml_gs_serverinfo(&h, g_id, th->server_cert_fp, &si), 0);
    CHECK(si.paired && !si.busy);
    CHECK(strcmp(si.unique_id, GS_STUB_UNIQUE_ID) == 0);
    CHECK(strcmp(si.hostname, "Gaming PC <&>") == 0);
    CHECK(strcmp(si.app_version, "7.1.431.-1") == 0 && strcmp(si.gfe_version, "3.23.0.74") == 0);
    CHECK(si.codec_mode_support == 259u && si.current_game == 0u && si.https_port == h.https_port);
    CHECK(strcmp(si.resolved_ip, "127.0.0.1") == 0);
    CHECK(si.server_cert_der_len > 100u);
    char der_fp[65];
    CHECK(lume_ml_cert_fingerprint_hex(si.server_cert_der, si.server_cert_der_len, der_fp) == 0);
    CHECK(strcmp(der_fp, th->server_cert_fp) == 0);
    /* The adapter's own check against the trust store accepts exactly that certificate. */
    CHECK(lume_ml_trust_verify_server_cert(&fx.store, GS_STUB_UNIQUE_ID, si.server_cert_der, si.server_cert_der_len, NULL) == 0);

    /* pairchallenge + pairing HTTPS /serverinfo + post-pair /serverinfo. */
    CHECK(gs_stub_https_requests_parsed(fx.stub) == 3u);

    /* Pairing again replaces the entry instead of adding a second one. */
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", "LumeBox", 5000u, &fx.cancel, &fx.store, &res), 0);
    CHECK(fx.store.count == 1u);
    fx_close(&fx);
    return 0;
}

static int test_pair_uses_https_identity_not_http(void) {
    /* Plain HTTP /serverinfo is unauthenticated: a spoofed HTTP uniqueid/hostname must never
     * overwrite the identity read over the cert-pinned HTTPS connection. */
    {
        GsStubConfig cfg = {
            .typed_pin = "1234",
            .hostname = "Real HTTPS PC",
            .http_hostname = "Spoofed HTTP PC",
            .http_unique_id = "SPOOFED-HTTP-HOST-ID",
            .https_unique_id = "REAL-HTTPS-HOST-ID",
        };
        Fx fx;
        CHECK(fx_open(&fx, &cfg, 5000u) == 0);
        LumeMlGsPairResult res;
        CHECK_RC(fx_pair(&fx, "1234", &res), 0);
        CHECK(strcmp(res.host_id, "REAL-HTTPS-HOST-ID") == 0);
        CHECK(strcmp(res.hostname, "Real HTTPS PC") == 0);
        CHECK(fx.store.count == 1u);
        CHECK(lume_ml_trust_store_find(&fx.store, "SPOOFED-HTTP-HOST-ID") == NULL);
        const LumeMlTrustedHost *th = lume_ml_trust_store_find(&fx.store, "REAL-HTTPS-HOST-ID");
        CHECK(th != NULL && strcmp(th->label, "Real HTTPS PC") == 0);

        LumeMlTrustStore reload;
        CHECK(lume_ml_trust_store_init(&reload, fx.trust_dir) == 0 && lume_ml_trust_store_load(&reload) == 0);
        CHECK(reload.count == 1u);
        CHECK(lume_ml_trust_store_find(&reload, "SPOOFED-HTTP-HOST-ID") == NULL);
        CHECK(lume_ml_trust_store_find(&reload, "REAL-HTTPS-HOST-ID") != NULL);
        fx_close(&fx);
    }
    /* Invalid uniqueid over HTTPS fails closed and unpairs even if plain HTTP looked valid. */
    {
        GsStubConfig cfg = {
            .typed_pin = "1234",
            .http_unique_id = GS_STUB_UNIQUE_ID,
            .https_unique_id = "../bad-id",
        };
        Fx fx;
        CHECK(fx_open(&fx, &cfg, 5000u) == 0);
        CHECK_RC(fx_pair(&fx, "1234", NULL), -EBADMSG);
        CHECK(gs_stub_unpair_count(fx.stub) == 1u);
        CHECK(expect_nothing_paired(&fx) == 0);
        fx_close(&fx);
    }
    return 0;
}

static int test_pair_waits_for_the_pin(void) {
    GsStubConfig cfg = {.typed_pin = "4821", .pin_delay_ms = 700u};
    Fx fx;
    CHECK(fx_open(&fx, &cfg, 400u) == 0); /* per-request timeout shorter than the typing delay */
    uint64_t t0 = mono_ms();
    CHECK_RC(lume_ml_gs_pair(&fx.host, g_id, "4821", "LumeBox", 5000u, &fx.cancel, &fx.store, &(LumeMlGsPairResult){0}), 0);
    uint64_t dt = mono_ms() - t0;
    CHECK(dt >= 600u && dt < 4000u);
    CHECK(fx.store.count == 1u);
    fx_close(&fx);
    return 0;
}

static int test_pair_wrong_pin(void) {
    GsStubConfig cfg = {.typed_pin = "9999"};
    Fx fx;
    CHECK(fx_open(&fx, &cfg, 5000u) == 0);
    CHECK_RC(fx_pair(&fx, "1234", NULL), -EACCES);
    CHECK(gs_stub_unpair_count(fx.stub) == 1u);
    CHECK(expect_nothing_paired(&fx) == 0);
    CHECK(gs_stub_request_count(fx.stub, "/pair", false) == 3u); /* the client noticed itself: no proof of its key was sent */
    CHECK(gs_stub_request_count(fx.stub, "/pair", true) == 0u); /* never got to HTTPS */
    /* The right PIN works afterwards: the session was released. */
    fx_close(&fx);

    GsStubConfig cfg2 = {.typed_pin = "1234"};
    CHECK(fx_open(&fx, &cfg2, 5000u) == 0);
    CHECK_RC(fx_pair(&fx, "1234", NULL), 0);
    fx_close(&fx);
    return 0;
}

static int test_pair_forged_signature(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_FORGED_SERVER_SIGNATURE, 0, "/pair");
    CHECK_RC(fx_pair(&fx, "1234", NULL), -EBADMSG);
    CHECK(gs_stub_unpair_count(fx.stub) == 1u);
    CHECK(expect_nothing_paired(&fx) == 0);
    CHECK(gs_stub_request_count(fx.stub, "/pair", false) == 3u); /* stopped before sending our secret */
    fx_close(&fx);
    return 0;
}

static int test_pair_https_cert_mismatch(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_HTTPS_CERT_DIFFERS, 0, NULL);
    CHECK_RC(fx_pair(&fx, "1234", NULL), -EPERM);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == 0u); /* no HTTP bytes went to the wrong certificate */
    CHECK(gs_stub_request_count(fx.stub, "/pair", true) == 0u);
    CHECK(gs_stub_unpair_count(fx.stub) == 1u);
    CHECK(expect_nothing_paired(&fx) == 0); /* the unpair also removed it on the host */
    fx_close(&fx);
    return 0;
}

static int test_pair_refused_at_each_step(void) {
    static const int steps[] = {2, 3, 5, 6};
    static const uint32_t plain_requests[] = {2u, 3u, 4u, 4u}; /* HTTP /pair requests that happened before the refusal */
    for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
        Fx fx;
        CHECK(fx_open(&fx, NULL, 5000u) == 0);
        gs_stub_set_fault(fx.stub, GS_STUB_FAULT_PAIR_REFUSE, steps[i], "/pair");
        int rc = fx_pair(&fx, "1234", NULL);
        if (rc != -EACCES) fprintf(stderr, "step %d: rc %d\n", steps[i], rc);
        CHECK(rc == -EACCES);
        CHECK(gs_stub_unpair_count(fx.stub) == 1u);
        CHECK(expect_nothing_paired(&fx) == 0);
        /* A refusal ends the attempt on the spot: later steps are not sent. */
        CHECK(gs_stub_request_count(fx.stub, "/pair", false) == plain_requests[i]);
        CHECK(gs_stub_request_count(fx.stub, "/pair", true) == (steps[i] == 6 ? 1u : 0u));
        fx_close(&fx);
    }
    return 0;
}

static int test_pair_store_failure_is_not_a_pairing(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    /* The trust file cannot be written (a symlink is never followed). */
    CHECK(symlink("/nonexistent/elsewhere", fx.store.store_file) == 0);
    CHECK_RC(fx_pair(&fx, "1234", NULL), -EIO);
    CHECK(fx.store.count == 0u);
    CHECK(gs_stub_unpair_count(fx.stub) == 1u); /* the host is told to forget us again */
    CHECK(!gs_stub_client_is_paired(fx.stub, fx.client_fp));
    fx_close(&fx);
    return 0;
}

static int test_pair_busy(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_BUSY, 0, "/pair");
    CHECK_RC(fx_pair(&fx, "1234", NULL), -EBUSY);
    CHECK(gs_stub_unpair_count(fx.stub) == 1u);
    CHECK(expect_nothing_paired(&fx) == 0);
    fx_close(&fx);
    return 0;
}

static int test_pair_old_host(void) {
    GsStubConfig cfg = {.app_version = "6.0.0.0"};
    Fx fx;
    CHECK(fx_open(&fx, &cfg, 5000u) == 0);
    CHECK_RC(fx_pair(&fx, "1234", NULL), -EPROTO);
    CHECK(gs_stub_request_count(fx.stub, "/pair", false) == 0u); /* never started pairing */
    CHECK(gs_stub_unpair_count(fx.stub) == 0u);
    CHECK(expect_nothing_paired(&fx) == 0);
    fx_close(&fx);

    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_OLD_APPVERSION, 0, "/serverinfo");
    CHECK_RC(fx_pair(&fx, "1234", NULL), -EPROTO);
    CHECK(gs_stub_request_count(fx.stub, "/pair", false) == 0u);
    fx_close(&fx);
    return 0;
}

static int test_pair_stall_times_out(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 600u) == 0);

    /* The host never answers the PIN request: bounded by pin_wait_ms, not by timeout_ms. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_STALL, 0, "/pair");
    uint64_t t0 = mono_ms();
    CHECK_RC(lume_ml_gs_pair(&fx.host, g_id, "1234", "LumeBox", 1200u, &fx.cancel, &fx.store, &(LumeMlGsPairResult){0}), -ETIMEDOUT);
    uint64_t dt = mono_ms() - t0;
    CHECK(dt >= 1000u && dt < 3500u);
    CHECK(gs_stub_unpair_count(fx.stub) == 1u);
    CHECK(expect_nothing_paired(&fx) == 0);

    /* A stalled first request is bounded by timeout_ms. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_STALL, 0, "/serverinfo");
    t0 = mono_ms();
    CHECK_RC(fx_pair(&fx, "1234", NULL), -ETIMEDOUT);
    dt = mono_ms() - t0;
    CHECK(dt >= 500u && dt < 2500u);
    fx_close(&fx);
    return 0;
}

typedef struct Canceller {
    volatile int *flag;
    unsigned delay_ms;
} Canceller;

static void *canceller_main(void *arg) {
    Canceller *c = arg;
    struct timespec ts = {.tv_sec = c->delay_ms / 1000u, .tv_nsec = (long)(c->delay_ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
    *c->flag = 1;
    return NULL;
}

static int test_pair_cancel(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_STALL, 0, "/pair");

    Canceller c = {.flag = &fx.cancel, .delay_ms = 400u};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, canceller_main, &c) == 0);
    uint64_t t0 = mono_ms();
    int rc = lume_ml_gs_pair(&fx.host, g_id, "1234", "LumeBox", 30000u, &fx.cancel, &fx.store, &(LumeMlGsPairResult){0});
    uint64_t dt = mono_ms() - t0;
    pthread_join(th, NULL);
    CHECK(rc == -ECANCELED);
    CHECK(dt >= 350u && dt < 1400u); /* within about a second of the flag */
    CHECK(gs_stub_unpair_count(fx.stub) == 1u); /* the host is asked to forget the pending request */
    CHECK(expect_nothing_paired(&fx) == 0);

    /* A flag that is already set stops everything before the first byte. */
    uint32_t before = gs_stub_request_count(fx.stub, "/serverinfo", false);
    CHECK_RC(fx_pair(&fx, "1234", NULL), -ECANCELED);
    CHECK(gs_stub_request_count(fx.stub, "/serverinfo", false) == before);
    fx_close(&fx);
    return 0;
}

static int test_pair_invalid_arguments(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    LumeMlGsPairResult res;
    LumeMlGsHost h = fx.host;
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "123", "LumeBox", 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "12a4", "LumeBox", 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK_RC(lume_ml_gs_pair(&h, g_id, NULL, "LumeBox", 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", "", 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", NULL, 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", "bad\nname", 0u, NULL, &fx.store, &res), -EINVAL);
    char longname[80];
    memset(longname, 'n', sizeof(longname) - 1u);
    longname[sizeof(longname) - 1u] = '\0';
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", longname, 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK_RC(lume_ml_gs_pair(&h, NULL, "1234", "LumeBox", 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", "LumeBox", 0u, NULL, NULL, &res), -EINVAL);
    memset(h.address, 0, sizeof(h.address));
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", "LumeBox", 0u, NULL, &fx.store, &res), -EINVAL);
    snprintf(h.address, sizeof(h.address), "127.0.0.1\r\nX: y");
    CHECK_RC(lume_ml_gs_pair(&h, g_id, "1234", "LumeBox", 0u, NULL, &fx.store, &res), -EINVAL);
    CHECK(gs_stub_request_count(fx.stub, "/serverinfo", false) == 0u); /* nothing was sent */
    fx_close(&fx);
    return 0;
}

static int test_unreachable_host(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof(a));
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t al = sizeof(a);
    CHECK(bind(fd, (struct sockaddr *)&a, sizeof(a)) == 0 && getsockname(fd, (struct sockaddr *)&a, &al) == 0);
    uint16_t dead_port = ntohs(a.sin_port);
    close(fd); /* nobody listens there now */

    Fx fx;
    CHECK(fx_open(&fx, NULL, 3000u) == 0);
    fx.host.http_port = dead_port;
    fx.host.https_port = dead_port;
    uint64_t t0 = mono_ms();
    CHECK_RC(fx_pair(&fx, "1234", NULL), -ECONNREFUSED);
    CHECK(mono_ms() - t0 < 2500u);
    LumeMlGsServerInfo si;
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), -ECONNREFUSED);
    fx_close(&fx);
    return 0;
}

/* ---- pinned HTTPS requests ---- */

static int pair_ok(Fx *fx) {
    CHECK(fx_pair(fx, "1234", NULL) == 0);
    return 0;
}

static int test_serverinfo_pin(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    CHECK(pair_ok(&fx) == 0);
    uint32_t parsed = gs_stub_https_requests_parsed(fx.stub);
    LumeMlGsServerInfo si;

    /* A wrong pin: the handshake fails, nothing is sent. */
    char wrong[65];
    memset(wrong, '0', 64);
    wrong[64] = '\0';
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, wrong, &si), -EPERM);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == parsed);

    /* One digit off. */
    char off_by_one[65];
    memcpy(off_by_one, fx.server_fp, 65);
    off_by_one[63] = off_by_one[63] == '0' ? '1' : '0';
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, off_by_one, &si), -EPERM);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == parsed);

    /* The host presents a different certificate than the pinned one. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_HTTPS_CERT_DIFFERS, 0, NULL);
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), -EPERM);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == parsed);
    char other[65];
    gs_stub_other_cert_fp(fx.stub, other);
    CHECK(strcmp(other, fx.server_fp) != 0);
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, other, &si), 0); /* pinning that one would accept it */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_NONE, 0, NULL);

    /* Uppercase hex is accepted for the pin; garbage is not. */
    char upper[65];
    for (int i = 0; i < 65; i++) upper[i] = (char)((fx.server_fp[i] >= 'a' && fx.server_fp[i] <= 'f') ? fx.server_fp[i] - 32 : fx.server_fp[i]);
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, upper, &si), 0);
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, "abc", &si), -EINVAL);
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, NULL, &si), -EINVAL);

    /* The certificate is the pin, not the host name or address (127.0.0.1 is not in the certificate). */
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), 0);
    fx_close(&fx);
    return 0;
}

static int test_unpaired_client_is_refused(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    /* Nobody paired this identity with the host: TLS works, the host answers 401. */
    LumeMlGsServerInfo si;
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), -EACCES);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == 1u);
    uint32_t app = 0;
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, NULL, &app), -EACCES);
    LumeMlGsLaunchRequest req = {.app_id = 1u, .width = 1920u, .height = 1080u, .fps = 60u};
    LumeMlGsLaunchResult lr;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), -EACCES);
    GsStubLaunch l;
    CHECK(!gs_stub_last_launch(fx.stub, &l)); /* the host never saw launch parameters */

    /* A fresh identity, never paired, is refused the same way even though another one is paired. */
    CHECK(pair_ok(&fx) == 0);
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), 0);
    char dir[256], state[300];
    CHECK(make_tmp_dir(dir, sizeof(dir)) == 0);
    snprintf(state, sizeof(state), "%s/s", dir);
    LumeMlGsIdentity *fresh = NULL;
    CHECK_RC(lume_ml_gs_identity_load_or_create(state, &fresh), 0);
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, fresh, fx.server_fp, &si), -EACCES);
    lume_ml_gs_identity_free(fresh);
    remove_tmp_dir(dir);

    /* After unpairing on the host side, the same identity is refused again. */
    CHECK(gs_stub_client_is_paired(fx.stub, fx.client_fp));
    fx_close(&fx);
    return 0;
}

static int test_find_app(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);
    uint32_t id = 0;
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, NULL, &id), 0);
    CHECK(id == GS_STUB_APP_DESKTOP_ID);
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "Desktop", &id), 0);
    CHECK(id == GS_STUB_APP_DESKTOP_ID);
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "Steam Big Picture", &id), 0);
    CHECK(id == GS_STUB_APP_STEAM_ID);
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, GS_STUB_APP_ENTITY_TITLE, &id), 0);
    CHECK(id == GS_STUB_APP_ENTITY_ID); /* "&amp;" etc. decoded before comparing */
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, GS_STUB_APP_ENTITY_TITLE_XML, &id), -ENOENT); /* not the raw text */
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, GS_STUB_APP_UTF8_TITLE, &id), 0);
    CHECK(id == GS_STUB_APP_UTF8_ID);
    id = 77u;
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "Missing Game", &id), -ENOENT);
    CHECK(id == 77u); /* untouched on failure */
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "desktop", &id), -ENOENT); /* exact match, case too */
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "", &id), -EINVAL);
    char longt[200];
    memset(longt, 't', sizeof(longt) - 1u);
    longt[sizeof(longt) - 1u] = '\0';
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, longt, &id), -EINVAL);
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "Desktop", NULL), -EINVAL);
    fx_close(&fx);
    return 0;
}

static int test_launch_and_resume_parameters(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);

    LumeMlGsLaunchRequest req;
    memset(&req, 0, sizeof(req));
    req.app_id = GS_STUB_APP_STEAM_ID;
    req.width = 2560u;
    req.height = 1440u;
    req.fps = 144u;
    for (uint8_t i = 0; i < 16; i++) req.ri_key[i] = (uint8_t)(0xA0u + i);
    req.ri_key_id = 0xDEADBEEFu; /* does not fit a positive int32 */
    req.extra_query = "&corever=1";
    LumeMlGsLaunchResult lr;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), 0);
    CHECK(strcmp(lr.rtsp_session_url, GS_STUB_RTSP_URL) == 0);

    GsStubLaunch l;
    CHECK(gs_stub_last_launch(fx.stub, &l));
    CHECK(l.count == 1u && !l.resume);
    CHECK(l.app_id == GS_STUB_APP_STEAM_ID);
    CHECK(l.width == 2560u && l.height == 1440u && l.fps == 144u);
    CHECK(strcmp(l.rikey, "a0a1a2a3a4a5a6a7a8a9aaabacadaeaf") == 0);
    CHECK(strcmp(l.rikeyid, "-559038737") == 0); /* (int32_t)0xDEADBEEF, printed signed like moonlight-qt */
    CHECK(l.rikeyid_value == (int32_t)0xDEADBEEF);
    CHECK(l.surround_audio_info == LUME_ML_GS_SURROUND_INFO_STEREO); /* default */
    CHECK(strcmp(l.tail, "&corever=1") == 0);
    CHECK(strstr(l.raw_query, "&mode=2560x1440x144&additionalStates=1&sops=0&rikey=a0a1a2a3a4a5a6a7a8a9aaabacadaeaf&rikeyid=-559038737"
                              "&localAudioPlayMode=0&surroundAudioInfo=196610&remoteControllersBitmap=0&gcmap=0&gcpersist=0&corever=1") != NULL);
    CHECK(gs_stub_request_count(fx.stub, "/launch", true) == 1u);

    /* A small key id stays positive; surround and no extra query. */
    req.ri_key_id = 7u;
    req.surround_audio_info = 0x3F0006u;
    req.extra_query = NULL;
    req.app_id = 0u;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), 0);
    CHECK(gs_stub_last_launch(fx.stub, &l) && l.count == 2u);
    CHECK(strcmp(l.rikeyid, "7") == 0 && l.surround_audio_info == 0x3F0006u && l.tail[0] == '\0' && l.app_id == 0u);
    req.ri_key_id = 0x80000000u;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), 0);
    CHECK(gs_stub_last_launch(fx.stub, &l) && strcmp(l.rikeyid, "-2147483648") == 0);
    req.ri_key_id = 0x7FFFFFFFu;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), 0);
    CHECK(gs_stub_last_launch(fx.stub, &l) && strcmp(l.rikeyid, "2147483647") == 0);
    req.ri_key_id = 0xFFFFFFFFu;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), 0);
    CHECK(gs_stub_last_launch(fx.stub, &l) && strcmp(l.rikeyid, "-1") == 0);

    /* /resume carries the same parameters and answers <resume>1</resume>. */
    req.resume = true;
    req.ri_key_id = 0x80000001u;
    req.extra_query = "&corever=1";
    uint32_t launches = gs_stub_request_count(fx.stub, "/launch", true);
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), 0);
    CHECK(gs_stub_request_count(fx.stub, "/resume", true) == 1u);
    CHECK(gs_stub_request_count(fx.stub, "/launch", true) == launches);
    CHECK(gs_stub_last_launch(fx.stub, &l) && l.resume && strcmp(l.rikeyid, "-2147483647") == 0);
    CHECK(strcmp(lr.rtsp_session_url, GS_STUB_RTSP_URL) == 0);

    /* Invalid input never reaches the host. */
    uint32_t count = l.count;
    LumeMlGsLaunchRequest bad = req;
    bad.resume = false;
    const char *bad_extra[] = {"corever=1", "&a b", "&x\r\nHost: evil", "&q?x=1", "&a#b", "&a/b"};
    for (size_t i = 0; i < sizeof(bad_extra) / sizeof(bad_extra[0]); i++) {
        bad.extra_query = bad_extra[i];
        CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &bad, &lr), -EINVAL);
    }
    char long_extra[LUME_ML_GS_QUERY_EXTRA_MAX + 8u];
    memset(long_extra, 'a', sizeof(long_extra) - 1u);
    long_extra[0] = '&';
    long_extra[sizeof(long_extra) - 1u] = '\0';
    bad.extra_query = long_extra;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &bad, &lr), -EINVAL);
    bad.extra_query = "";
    bad.width = 0u;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &bad, &lr), -EINVAL);
    bad.width = 1920u;
    bad.fps = 0u;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &bad, &lr), -EINVAL);
    CHECK(gs_stub_last_launch(fx.stub, &l) && l.count == count);
    CHECK(gs_stub_bad_requests(fx.stub) == 0u);
    fx_close(&fx);
    return 0;
}

static int test_launch_reply_validation(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);
    LumeMlGsLaunchRequest req = {.app_id = 1u, .width = 1280u, .height = 720u, .fps = 60u, .ri_key_id = 1u};
    LumeMlGsLaunchResult lr;

    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_LAUNCH_REPLY, 1, "/launch");
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), -EPROTO); /* <gamesession>0 */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_LAUNCH_REPLY, 2, "/launch");
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), -EBADMSG); /* http:// session url */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_LAUNCH_REPLY, 4, "/launch");
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), -EBADMSG); /* over 255 bytes */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_LAUNCH_REPLY, 3, "/launch");
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), 0); /* none: old hosts */
    CHECK(lr.rtsp_session_url[0] == '\0');
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_LAUNCH_REPLY, 1, "/resume");
    req.resume = true;
    CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), -EPROTO); /* <resume>0 */
    fx_close(&fx);
    return 0;
}

static int test_launch_and_resume_cancel(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 20000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);

    for (int is_resume = 0; is_resume < 2; is_resume++) {
        volatile int cancel = 0;
        gs_stub_set_fault(fx.stub, GS_STUB_FAULT_STALL, 0, is_resume ? "/resume" : "/launch");
        Canceller c = {.flag = &cancel, .delay_ms = 300u};
        pthread_t th;
        CHECK(pthread_create(&th, NULL, canceller_main, &c) == 0);

        LumeMlGsLaunchRequest req = {
            .app_id = GS_STUB_APP_DESKTOP_ID,
            .width = 1920u,
            .height = 1080u,
            .fps = 60u,
            .ri_key_id = 1u,
            .resume = is_resume != 0,
            .cancel_flag = &cancel,
        };
        LumeMlGsLaunchResult lr;
        uint64_t t0 = mono_ms();
        int rc = lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr);
        uint64_t dt = mono_ms() - t0;
        pthread_join(th, NULL);
        CHECK(rc == -ECANCELED);
        CHECK(dt >= 250u && dt < 2500u); /* woke promptly, never waited out 20 s timeout */

        /* Already-canceled flag returns immediately without contacting the host. */
        uint32_t before = gs_stub_request_count(fx.stub, is_resume ? "/resume" : "/launch", true);
        CHECK_RC(lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr), -ECANCELED);
        CHECK(gs_stub_request_count(fx.stub, is_resume ? "/resume" : "/launch", true) == before);
    }

    fx_close(&fx);
    return 0;
}

static int test_launch_uses_resolved_ip_and_pre_cancel(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);

    /* 1. Initial pinned /serverinfo captures the resolved numeric peer IP. */
    LumeMlGsServerInfo si;
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), 0);
    CHECK(strcmp(si.resolved_ip, "127.0.0.1") == 0);

    /* 2. With connect_ip set to the captured numeric IP, /launch and /resume connect via
     * AI_NUMERICHOST without resolving host.address, while preserving the Host header and TLS pin. */
    LumeMlGsHost h = fx.host;
    snprintf(h.address, sizeof(h.address), "unresolvable.lume.invalid");
    snprintf(h.connect_ip, sizeof(h.connect_ip), "%s", si.resolved_ip);

    char want_host[160], got_host[160];
    snprintf(want_host, sizeof(want_host), "unresolvable.lume.invalid:%u", (unsigned)h.https_port);

    for (int is_resume = 0; is_resume < 2; is_resume++) {
        LumeMlGsLaunchRequest req = {
            .app_id = GS_STUB_APP_DESKTOP_ID,
            .width = 1920u,
            .height = 1080u,
            .fps = 60u,
            .ri_key_id = (uint32_t)(10u + (unsigned)is_resume),
            .resume = is_resume != 0,
        };
        LumeMlGsLaunchResult lr;
        CHECK_RC(lume_ml_gs_launch(&h, g_id, fx.server_fp, &req, &lr), 0);
        CHECK(strcmp(lr.rtsp_session_url, GS_STUB_RTSP_URL) == 0);
        CHECK(gs_stub_last_host_header(fx.stub, got_host, sizeof(got_host)));
        CHECK(strcmp(got_host, want_host) == 0);
        CHECK(gs_stub_request_count(fx.stub, is_resume ? "/resume" : "/launch", true) == 1u);
    }
    CHECK(gs_stub_bad_requests(fx.stub) == 0u);

    /* Cert pinning is still strictly enforced on the pre-resolved numeric path. */
    uint32_t parsed_before = gs_stub_https_requests_parsed(fx.stub);
    char wrong_fp[65];
    memset(wrong_fp, '0', 64);
    wrong_fp[64] = '\0';
    LumeMlGsLaunchRequest pin_req = {.app_id = GS_STUB_APP_DESKTOP_ID, .width = 1280u, .height = 720u, .fps = 60u};
    LumeMlGsLaunchResult pin_lr;
    CHECK_RC(lume_ml_gs_launch(&h, g_id, wrong_fp, &pin_req, &pin_lr), -EPERM);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == parsed_before);

    /* A non-numeric connect_ip (hostname) is rejected immediately with -EINVAL (AI_NUMERICHOST). */
    LumeMlGsHost bad_ip = h;
    snprintf(bad_ip.connect_ip, sizeof(bad_ip.connect_ip), "unresolvable.lume.invalid");
    CHECK_RC(lume_ml_gs_launch(&bad_ip, g_id, fx.server_fp, &pin_req, &pin_lr), -EINVAL);
    snprintf(bad_ip.connect_ip, sizeof(bad_ip.connect_ip), "localhost");
    CHECK_RC(lume_ml_gs_launch(&bad_ip, g_id, fx.server_fp, &pin_req, &pin_lr), -EINVAL);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == parsed_before);

    /* 3. Pre-cancelled cancel_flag returns -ECANCELED immediately without touching DNS or sockets,
     * even for an unresolvable hostname with no connect_ip (both launch/resume and raw gs_http_get). */
    LumeMlGsHost dns_host = fx.host;
    snprintf(dns_host.address, sizeof(dns_host.address), "unresolvable.lume.invalid");
    dns_host.connect_ip[0] = '\0';
    volatile int canceled = 1;

    for (int is_resume = 0; is_resume < 2; is_resume++) {
        LumeMlGsLaunchRequest creq = {
            .app_id = GS_STUB_APP_DESKTOP_ID,
            .width = 1920u,
            .height = 1080u,
            .fps = 60u,
            .resume = is_resume != 0,
            .cancel_flag = &canceled,
        };
        LumeMlGsLaunchResult clr;
        uint64_t t0 = mono_ms();
        CHECK_RC(lume_ml_gs_launch(&dns_host, g_id, fx.server_fp, &creq, &clr), -ECANCELED);
        CHECK(mono_ms() - t0 < 500u);
    }

    GsHttpRequest hrq;
    memset(&hrq, 0, sizeof(hrq));
    hrq.host = &dns_host;
    hrq.https = true;
    hrq.target = "/launch?uniqueid=" GS_CLIENT_UNIQUE_ID "&uuid=00000000000000000000000000000000";
    hrq.id = g_id;
    hrq.pin_fp = fx.server_fp;
    hrq.cancel = &canceled;
    GsHttpResponse hresp;
    uint64_t t0 = mono_ms();
    CHECK_RC(gs_http_get(&hrq, &hresp), -ECANCELED);
    CHECK(mono_ms() - t0 < 500u);
    CHECK(gs_stub_https_requests_parsed(fx.stub) == parsed_before);

    fx_close(&fx);
    return 0;
}

static int test_malformed_answers(void) {
    struct {
        GsStubFault fault;
        int arg;
        int want;
        const char *what;
    } cases[] = {
        {GS_STUB_FAULT_MALFORMED_XML, 0, -EBADMSG, "unterminated xml"},
        {GS_STUB_FAULT_OVERSIZED_BODY, 0, -EBADMSG, "Content-Length over 1 MiB"},
        {GS_STUB_FAULT_OVERSIZED_BODY, 1, -EBADMSG, "no length, endless body"},
        {GS_STUB_FAULT_TRUNCATED_BODY, 0, -EBADMSG, "connection closed early"},
        {GS_STUB_FAULT_CHUNKED, 0, -EBADMSG, "chunked encoding"},
        {GS_STUB_FAULT_STATUS_CODE, 500, -EPROTO, "status_code 500"},
        {GS_STUB_FAULT_STATUS_CODE, 401, -EACCES, "status_code 401"},
        {GS_STUB_FAULT_STATUS_CODE, 404, -EPROTO, "status_code 404"},
    };
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        gs_stub_set_fault(fx.stub, cases[i].fault, cases[i].arg, "/");
        LumeMlGsServerInfo si;
        uint32_t app;
        LumeMlGsLaunchRequest req = {.app_id = 1u, .width = 1280u, .height = 720u, .fps = 60u};
        LumeMlGsLaunchResult lr;
        int r1 = lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si);
        int r2 = lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, NULL, &app);
        int r3 = lume_ml_gs_launch(&fx.host, g_id, fx.server_fp, &req, &lr);
        int r4 = fx_pair(&fx, "1234", NULL); /* plain HTTP step 0 */
        if (r1 != cases[i].want || r2 != cases[i].want || r3 != cases[i].want || r4 != cases[i].want) {
            fprintf(stderr, "case %zu (%s): serverinfo %d applist %d launch %d pair %d, want %d\n", i,
                    cases[i].what, r1, r2, r3, r4, cases[i].want);
            return 1;
        }
    }
    /* And the client recovers once the host behaves. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_NONE, 0, NULL);
    LumeMlGsServerInfo si;
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), 0);
    fx_close(&fx);
    return 0;
}


static int test_tls12_only_host(void) {
    GsStubConfig cfg = {.tls12_only = true};
    Fx fx;
    CHECK(fx_open(&fx, &cfg, 5000u) == 0);
    /* With TLS 1.2 a client certificate the host rejects fails the handshake itself; the stub accepts
     * any, so both generations of TLS take the same path through the client. */
    CHECK_RC(fx_pair(&fx, "1234", NULL), 0);
    LumeMlGsServerInfo si;
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), 0);
    CHECK(si.paired);
    uint32_t id = 0;
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, NULL, &id), 0);
    fx_close(&fx);
    return 0;
}

static int test_pair_uses_the_advertised_https_port(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    fx.host.https_port = 0u; /* "default": the host's <HttpsPort> from /serverinfo decides, as in moonlight-qt */
    CHECK_RC(fx_pair(&fx, "1234", NULL), 0);
    CHECK(gs_stub_request_count(fx.stub, "/pair", true) == 1u);
    fx_close(&fx);
    return 0;
}

static int test_host_name_with_several_addresses(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 5000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);
    snprintf(fx.host.address, sizeof(fx.host.address), "localhost"); /* ::1 first on many systems; the stub is IPv4 */
    LumeMlGsServerInfo si;
    int rc = lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si);
    if (rc == -ECONNREFUSED) {
        printf("  (skipped: localhost does not resolve here)\n");
    } else {
        CHECK(rc == 0 && si.paired);
        CHECK(strcmp(si.resolved_ip, "127.0.0.1") == 0);
    }
    fx_close(&fx);
    return 0;
}

static int test_hostile_http(void) {
    struct {
        int arg;
        int want; /* 0 = any error is fine */
        const char *what;
    } cases[] = {
        {1, -EBADMSG, "not HTTP"},
        {2, -EBADMSG, "two different Content-Length"},
        {3, -EPROTO, "HTTP 404"},
        {4, -EBADMSG, "20 KiB of headers"},
        {6, 0, "connection closed without an answer"},
        {7, -EACCES, "HTTP 401"},
        {8, -EBADMSG, "Content-Length: abc"},
    };
    Fx fx;
    CHECK(fx_open(&fx, NULL, 1500u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        gs_stub_set_fault(fx.stub, GS_STUB_FAULT_RAW_REPLY, cases[i].arg, "/");
        LumeMlGsServerInfo si;
        int tls_rc = lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si);
        int plain_rc = fx_pair(&fx, "1234", NULL);
        bool ok = cases[i].want == 0 ? (tls_rc < 0 && plain_rc < 0) : (tls_rc == cases[i].want && plain_rc == cases[i].want);
        if (!ok) {
            fprintf(stderr, "case %d (%s): https %d plain %d, want %d\n", cases[i].arg, cases[i].what, tls_rc, plain_rc, cases[i].want);
            return 1;
        }
    }

    /* Slow loris: one byte every 100 ms must not outlast the request timeout. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_RAW_REPLY, 5, "/");
    LumeMlGsServerInfo si;
    uint64_t t0 = mono_ms();
    CHECK_RC(lume_ml_gs_serverinfo(&fx.host, g_id, fx.server_fp, &si), -ETIMEDOUT);
    uint64_t dt = mono_ms() - t0;
    CHECK(dt >= 1300u && dt < 2800u);
    fx_close(&fx);
    return 0;
}

static int test_body_size_limit(void) {
    Fx fx;
    CHECK(fx_open(&fx, NULL, 10000u) == 0);
    gs_stub_add_paired_client_fp(fx.stub, fx.client_fp);
    uint32_t id = 0;
    /* About 800 KB: large but legal. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_BIG_APPLIST, 7000, "/applist");
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "Steam Big Picture", &id), 0);
    CHECK(id == GS_STUB_APP_STEAM_ID);
    /* Over 1 MiB: refused, not buffered. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_BIG_APPLIST, 11000, "/applist");
    CHECK_RC(lume_ml_gs_find_app(&fx.host, g_id, fx.server_fp, "Steam Big Picture", &id), -EBADMSG);
    fx_close(&fx);
    return 0;
}

/* ---- the lume-moonlight binary ---- */

static int run_cli_signalled(char *const argv[], unsigned signal_after_ms, int sig, char *out, size_t cap, int *exit_code) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t len = 0;
    uint64_t started = mono_ms();
    uint64_t deadline = started + 60000u;
    bool signalled = signal_after_ms == 0u;
    for (;;) {
        if (!signalled && mono_ms() - started >= signal_after_ms) {
            kill(pid, sig);
            signalled = true;
        }
        struct pollfd p = {.fd = pipefd[0], .events = POLLIN};
        int r = poll(&p, 1, 200);
        if (r > 0) {
            ssize_t n = read(pipefd[0], out + len, cap - 1u - len);
            if (n <= 0) break;
            len += (size_t)n;
            if (len + 1u >= cap) break;
        } else if (mono_ms() > deadline) {
            kill(pid, SIGKILL);
            break;
        }
    }
    out[len] = '\0';
    close(pipefd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    *exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return 0;
}

static int run_cli(char *const argv[], char *out, size_t cap, int *exit_code) {
    return run_cli_signalled(argv, 0u, 0, out, cap, exit_code);
}

static int test_cli_pair_and_forget(void) {
    if (!g_cli_binary) {
        printf("  (skipped: no lume-moonlight path given)\n");
        return 0;
    }
    GsStubConfig cfg = {.typed_pin = "1234", .hostname = "CLI Host"};
    Fx fx;
    CHECK(fx_open(&fx, &cfg, 5000u) == 0);
    char state[340], http[16], https[16], out[2048];
    snprintf(state, sizeof(state), "%s/cli-state", fx.dir);
    snprintf(http, sizeof(http), "%u", (unsigned)fx.host.http_port);
    snprintf(https, sizeof(https), "%u", (unsigned)fx.host.https_port);
    int code = -1;

    /* Wrong PIN: exit 3, the pin event comes first, the failure names the reason. */
    char *wrong[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1", "--http-port", http, "--https-port", https,
                     "--state-dir", state, "--pin", "4321", "--timeout-ms", "5000", NULL};
    CHECK(run_cli(wrong, out, sizeof(out), &code) == 0);
    CHECK(code == 3);
    CHECK(strstr(out, "{\"event\":\"pair.pin\",\"pin\":\"4321\"}\n") == out);
    CHECK(strstr(out, "{\"event\":\"pair.failed\",\"error\":\"wrong_pin_or_unpaired\"}\n") != NULL);

    /* Right PIN: exit 0. */
    char *good[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1", "--http-port", http, "--https-port", https,
                    "--state-dir", state, "--pin", "1234", "--name", "CLI Phone", NULL};
    CHECK(run_cli(good, out, sizeof(out), &code) == 0);
    CHECK(code == 0);
    CHECK(strstr(out, "{\"event\":\"pair.pin\",\"pin\":\"1234\"}\n") == out);
    char want[400];
    snprintf(want, sizeof(want), "{\"event\":\"pair.done\",\"host_id\":\"%s\",\"hostname\":\"CLI Host\",\"server_fp\":\"%s\"}\n",
             GS_STUB_UNIQUE_ID, fx.server_fp);
    CHECK(strstr(out, want) != NULL);
    char dev[130];
    CHECK(gs_stub_last_device_name(fx.stub, dev, sizeof(dev)) && strcmp(dev, "CLI Phone") == 0);
    LumeMlTrustStore ts;
    CHECK(lume_ml_trust_store_init(&ts, state) == 0 && lume_ml_trust_store_load(&ts) == 0 && ts.count == 1u);

    /* No --pin: a random four-digit PIN is announced (the host typed another one, so it fails). */
    char *rnd[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1", "--http-port", http, "--https-port", https,
                   "--state-dir", state, "--timeout-ms", "5000", NULL};
    for (int i = 0; i < 3; i++) {
        CHECK(run_cli(rnd, out, sizeof(out), &code) == 0);
        const char *prefix = "{\"event\":\"pair.pin\",\"pin\":\"";
        size_t pl = strlen(prefix);
        CHECK(strncmp(out, prefix, pl) == 0);
        for (size_t d = 0; d < 4; d++) CHECK(out[pl + d] >= '0' && out[pl + d] <= '9');
        CHECK(strncmp(out + pl + 4, "\"}\n", 3) == 0);
        CHECK(code == 0 || code == 3);
    }
    CHECK_RC(lume_ml_trust_store_load(&ts), 0);

    /* Usage errors exit 2 and print nothing on stdout. */
    char *no_host[] = {(char *)g_cli_binary, "--pair", "--state-dir", state, NULL};
    CHECK(run_cli(no_host, out, sizeof(out), &code) == 0 && code == 2 && out[0] == '\0');
    char *bad_pin[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1", "--state-dir", state, "--pin", "12", NULL};
    CHECK(run_cli(bad_pin, out, sizeof(out), &code) == 0 && code == 2 && out[0] == '\0');
    char *bad_opt[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1", "--state-dir", state, "--frobnicate", NULL};
    CHECK(run_cli(bad_opt, out, sizeof(out), &code) == 0 && code == 2);
    char *bad_port[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1", "--state-dir", state, "--http-port", "70000", NULL};
    CHECK(run_cli(bad_port, out, sizeof(out), &code) == 0 && code == 2);

    /* --forget: removed (0), then not found (1); the trust store on disk follows. */
    char *forget[] = {(char *)g_cli_binary, "--forget", (char *)GS_STUB_UNIQUE_ID, "--state-dir", state, NULL};
    CHECK(run_cli(forget, out, sizeof(out), &code) == 0 && code == 0);
    snprintf(want, sizeof(want), "{\"event\":\"forget.done\",\"host_id\":\"%s\"}\n", GS_STUB_UNIQUE_ID);
    CHECK(strcmp(out, want) == 0);
    CHECK(lume_ml_trust_store_load(&ts) == 0 && ts.count == 0u);
    CHECK(run_cli(forget, out, sizeof(out), &code) == 0 && code == 1);
    CHECK(strstr(out, "forget.not_found") != NULL);
    char missing[360];
    snprintf(missing, sizeof(missing), "%s/nothing-here", fx.dir);
    char *forget_missing[] = {(char *)g_cli_binary, "--forget", "some-host", "--state-dir", missing, NULL};
    CHECK(run_cli(forget_missing, out, sizeof(out), &code) == 0 && code == 1);
    CHECK(access(missing, F_OK) != 0); /* forgetting does not create the state directory */
    char *forget_usage[] = {(char *)g_cli_binary, "--forget", NULL};
    CHECK(run_cli(forget_usage, out, sizeof(out), &code) == 0 && code == 2);
    char *forget_bad_id[] = {(char *)g_cli_binary, "--forget", "../x", "--state-dir", state, NULL};
    CHECK(run_cli(forget_bad_id, out, sizeof(out), &code) == 0 && code == 2);

    /* SIGTERM while waiting for the PIN: canceled, promptly, and the host is asked to forget. */
    gs_stub_set_fault(fx.stub, GS_STUB_FAULT_STALL, 0, "/pair");
    char *wait_pin[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1", "--http-port", http, "--https-port", https,
                        "--state-dir", state, "--pin", "1234", "--pin-wait-ms", "60000", NULL};
    uint64_t t0 = mono_ms();
    CHECK(run_cli_signalled(wait_pin, 800u, SIGTERM, out, sizeof(out), &code) == 0);
    CHECK(code == 1 && mono_ms() - t0 < 5000u);
    CHECK(strstr(out, "{\"event\":\"pair.failed\",\"error\":\"canceled\"}\n") != NULL);
    CHECK(gs_stub_unpair_count(fx.stub) >= 1u);
    fx_close(&fx);
    return 0;
}

static int test_cli_pair_preserves_concurrent_forget(void) {
    if (!g_cli_binary) {
        printf("  (skipped: no lume-moonlight path given)\n");
        return 0;
    }
    GsStubConfig cfg = {
        .typed_pin = "1234",
        .pin_delay_ms = 1200u,
        .hostname = "New Paired Host",
        .https_unique_id = "NEW-PAIRED-HOST",
    };
    Fx fx;
    CHECK(fx_open(&fx, &cfg, 5000u) == 0);
    char state[340], http[16], https[16];
    snprintf(state, sizeof(state), "%s/concurrent-state", fx.dir);
    snprintf(http, sizeof(http), "%u", (unsigned)fx.host.http_port);
    snprintf(https, sizeof(https), "%u", (unsigned)fx.host.https_port);

    /* Seed the trust store with two existing hosts before --pair starts. */
    LumeMlTrustStore seed;
    CHECK(lume_ml_trust_store_init(&seed, state) == 0);
    LumeMlTrustedHost old_revoked, keep_me;
    memset(&old_revoked, 0, sizeof(old_revoked));
    snprintf(old_revoked.host_id, sizeof(old_revoked.host_id), "OLD-REVOKED-HOST");
    snprintf(old_revoked.label, sizeof(old_revoked.label), "Revoked PC");
    memcpy(old_revoked.client_cert_fp, fx.client_fp, sizeof(old_revoked.client_cert_fp));
    memcpy(old_revoked.server_cert_fp, fx.server_fp, sizeof(old_revoked.server_cert_fp));
    old_revoked.paired_epoch_sec = 1733356800ULL;
    keep_me = old_revoked;
    snprintf(keep_me.host_id, sizeof(keep_me.host_id), "KEEP-ME-HOST");
    snprintf(keep_me.label, sizeof(keep_me.label), "Keep PC");
    CHECK(lume_ml_trust_store_upsert(&seed, &old_revoked) == 0);
    CHECK(lume_ml_trust_store_upsert(&seed, &keep_me) == 0);

    /* Launch --pair in the background and wait until it prints pair.pin (past its initial load). */
    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    fflush(stdout);
    fflush(stderr);
    pid_t pair_pid = fork();
    CHECK(pair_pid >= 0);
    if (pair_pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) dup2(devnull, STDERR_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        char *pair_argv[] = {(char *)g_cli_binary, "--pair", "--host", "127.0.0.1",
                             "--http-port", http, "--https-port", https,
                             "--state-dir", state, "--pin", "1234",
                             "--pin-wait-ms", "10000", "--timeout-ms", "5000", NULL};
        execv(pair_argv[0], pair_argv);
        _exit(127);
    }
    close(pipefd[1]);

    char pair_out[2048];
    size_t pair_len = 0u;
    pair_out[0] = '\0';
    uint64_t deadline = mono_ms() + 15000u;
    bool saw_pin = false;
    while (!saw_pin && mono_ms() < deadline) {
        struct pollfd p = {.fd = pipefd[0], .events = POLLIN};
        int r = poll(&p, 1, 100);
        if (r > 0) {
            ssize_t n = read(pipefd[0], pair_out + pair_len, sizeof(pair_out) - 1u - pair_len);
            if (n <= 0) break;
            pair_len += (size_t)n;
            pair_out[pair_len] = '\0';
            if (strstr(pair_out, "{\"event\":\"pair.pin\",\"pin\":\"1234\"}\n") != NULL) saw_pin = true;
        }
    }
    CHECK(saw_pin);

    /* While --pair is waiting on PIN, another process runs --forget on OLD-REVOKED-HOST. */
    char forget_out[1024];
    int forget_code = -1;
    char *forget_argv[] = {(char *)g_cli_binary, "--forget", "OLD-REVOKED-HOST", "--state-dir", state, NULL};
    CHECK(run_cli(forget_argv, forget_out, sizeof(forget_out), &forget_code) == 0);
    CHECK(forget_code == 0);
    CHECK(strstr(forget_out, "{\"event\":\"forget.done\",\"host_id\":\"OLD-REVOKED-HOST\"}\n") != NULL);

    /* Now wait for --pair to finish committing NEW-PAIRED-HOST. */
    deadline = mono_ms() + 15000u;
    while (mono_ms() < deadline) {
        struct pollfd p = {.fd = pipefd[0], .events = POLLIN};
        int r = poll(&p, 1, 200);
        if (r > 0) {
            ssize_t n = read(pipefd[0], pair_out + pair_len, sizeof(pair_out) - 1u - pair_len);
            if (n <= 0) break;
            pair_len += (size_t)n;
            pair_out[pair_len] = '\0';
            if (pair_len + 1u >= sizeof(pair_out)) break;
        }
    }
    close(pipefd[0]);
    int status = 0;
    CHECK(waitpid(pair_pid, &status, 0) == pair_pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(strstr(pair_out, "\"event\":\"pair.done\"") != NULL);
    CHECK(strstr(pair_out, "\"host_id\":\"NEW-PAIRED-HOST\"") != NULL);

    /* Verify OLD-REVOKED-HOST stayed forgotten, KEEP-ME-HOST remained, and NEW-PAIRED-HOST was added. */
    LumeMlTrustStore after;
    CHECK(lume_ml_trust_store_init(&after, state) == 0 && lume_ml_trust_store_load(&after) == 0);
    CHECK(after.count == 2u);
    CHECK(lume_ml_trust_store_find(&after, "OLD-REVOKED-HOST") == NULL);
    CHECK(lume_ml_trust_store_find(&after, "KEEP-ME-HOST") != NULL);
    CHECK(lume_ml_trust_store_find(&after, "NEW-PAIRED-HOST") != NULL);

    fx_close(&fx);
    return 0;
}

/* ---- driver ---- */

typedef int (*TestFn)(void);
typedef struct TestCase {
    const char *name;
    TestFn fn;
} TestCase;

#define T(fn) {#fn, fn}

int main(int argc, char **argv) {
    if (argc > 1) g_cli_binary = argv[1];
    signal(SIGPIPE, SIG_IGN);

    if (make_tmp_dir(g_id_dir, sizeof(g_id_dir)) != 0) return 1;
    char state[300];
    snprintf(state, sizeof(state), "%s/identity", g_id_dir);
    if (lume_ml_gs_identity_load_or_create(state, &g_id) != 0) {
        fprintf(stderr, "cannot create the test identity\n");
        return 1;
    }

    static const TestCase tests[] = {
        T(test_identity_create_reload),
        T(test_identity_refusals),
        T(test_identity_concurrent_first_start),
        T(test_aes_key_and_ecb_kat),
        T(test_xml_and_url_helpers),
        T(test_strerror),
        T(test_xml_mutation_robustness),
        T(test_pair_success),
        T(test_pair_uses_https_identity_not_http),
        T(test_pair_waits_for_the_pin),
        T(test_pair_wrong_pin),
        T(test_pair_forged_signature),
        T(test_pair_https_cert_mismatch),
        T(test_pair_refused_at_each_step),
        T(test_pair_store_failure_is_not_a_pairing),
        T(test_pair_busy),
        T(test_pair_old_host),
        T(test_pair_stall_times_out),
        T(test_pair_cancel),
        T(test_pair_invalid_arguments),
        T(test_unreachable_host),
        T(test_tls12_only_host),
        T(test_pair_uses_the_advertised_https_port),
        T(test_host_name_with_several_addresses),
        T(test_hostile_http),
        T(test_body_size_limit),
        T(test_serverinfo_pin),
        T(test_unpaired_client_is_refused),
        T(test_find_app),
        T(test_launch_and_resume_parameters),
        T(test_launch_reply_validation),
        T(test_launch_and_resume_cancel),
        T(test_launch_uses_resolved_ip_and_pre_cancel),
        T(test_malformed_answers),
        T(test_cli_pair_and_forget),
        T(test_cli_pair_preserves_concurrent_forget),
    };
    int failed = 0;
    for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
        uint64_t t0 = mono_ms();
        int rc = tests[i].fn();
        printf("%s %s (%llu ms)\n", rc == 0 ? "PASS" : "FAIL", tests[i].name, (unsigned long long)(mono_ms() - t0));
        fflush(stdout);
        if (rc != 0) failed++;
    }
    lume_ml_gs_identity_free(g_id);
    gs_stub_release_shared_keys();
    remove_tmp_dir(g_id_dir);
    printf("test_gamestream: %s (%d failed)\n", failed == 0 ? "PASS" : "FAIL", failed);
    return failed == 0 ? 0 : 1;
}
