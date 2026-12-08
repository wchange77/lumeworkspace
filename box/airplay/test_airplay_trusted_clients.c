/* SPDX-License-Identifier: GPL-3.0-only */
#if !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "airplay_trusted_clients.h"

/* Minimal clean-room FIPS 180-4 SHA-256 for host tests without requiring libssl-dev. */
static inline uint32_t rotr32(uint32_t x, unsigned int n) {
    return (x >> n) | (x << (32u - n));
}

static bool test_sha256(const uint8_t *data, size_t len, uint8_t out[32]) {
    static const uint32_t k[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t h[8] = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    uint64_t bit_len = (uint64_t)len * 8ull;
    size_t padded = ((len + 9u + 63u) / 64u) * 64u;
    uint8_t *buf = (uint8_t *)calloc(1u, padded);
    assert(buf != NULL);
    if (len > 0u) memcpy(buf, data, len);
    buf[len] = 0x80u;
    for (int i = 0; i < 8; i++) {
        buf[padded - 8u + (size_t)i] = (uint8_t)(bit_len >> (56 - i * 8));
    }
    for (size_t off = 0u; off < padded; off += 64u) {
        uint32_t w[64];
        for (int i = 0; i < 16; i++) {
            const uint8_t *p = buf + off + (size_t)i * 4u;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        }
        for (int i = 16; i < 64; i++) {
            uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; i++) {
            uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + k[i] + w[i];
            uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1;
            d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d;
        h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    free(buf);
    for (int i = 0; i < 8; i++) {
        out[i * 4 + 0] = (uint8_t)(h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)(h[i]);
    }
    return true;
}

static void test_sha256_kat_and_pk_fp(void) {
    /* FIPS 180-4 KAT for "abc". */
    uint8_t d[32];
    assert(test_sha256((const uint8_t *)"abc", 3u, d));
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", d[i]);
    assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    char fp[65], clean[96];
    const char *pk1 = "QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUE=";
    assert(lume_airplay_compute_pk_fp(test_sha256, pk1, fp, clean));
    assert(strlen(fp) == 64u);
    assert(strcmp(clean, pk1) == 0);

    /* Reject invalid/short/space-containing keys. */
    assert(!lume_airplay_compute_pk_fp(test_sha256, "short", fp, NULL));
    assert(!lume_airplay_compute_pk_fp(test_sha256, "QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUF!QUE=", fp, NULL));
    assert(!lume_airplay_compute_pk_fp(test_sha256, NULL, fp, NULL));

    /* Normalization accepts raw 64-hex (any case) and ed25519: prefix. */
    char norm[65];
    char prefixed[80];
    snprintf(prefixed, sizeof(prefixed), "ed25519:%s", fp);
    assert(lume_airplay_normalize_pk_fp(prefixed, norm));
    assert(strcmp(norm, fp) == 0);
    assert(!lume_airplay_normalize_pk_fp("ed25519:not-hex", norm));
}

static void test_persistence_tamper_and_revocation(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0') tmp = "/tmp";
    char path[256];
    snprintf(path, sizeof(path), "%s/lume_ap_trusted_%ld.tsv", tmp, (long)getpid());
    (void)unlink(path);

    lume_airplay_trusted_store_t st;
    lume_airplay_trusted_init(&st, path, test_sha256);
    assert(lume_airplay_trusted_load(&st));
    assert(st.count == 0u);

    const char *pk1 = "QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUE=";
    const char *pk2 = "QkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkI=";
    char fp1[65], fp2[65], chk[65];
    assert(lume_airplay_trusted_upsert(&st, pk1, "02:11:22:33:44:55", "Alice\tPhone\n", fp1));
    assert(lume_airplay_trusted_upsert(&st, pk2, "02:66:77:88:99:AA", "Bob Phone", fp2));
    assert(st.count == 2u);
    assert(lume_airplay_trusted_check_pk(&st, pk1, chk) && strcmp(chk, fp1) == 0);

    /* Verify atomic 0600 permissions. */
    struct stat sb;
    assert(stat(path, &sb) == 0);
    assert((sb.st_mode & 0777) == 0600);

    /* Reload from disk cleanly. */
    lume_airplay_trusted_store_t st2;
    lume_airplay_trusted_init(&st2, path, test_sha256);
    assert(lume_airplay_trusted_load(&st2));
    assert(st2.count == 2u);
    assert(lume_airplay_trusted_contains_fp(&st2, fp1));
    assert(lume_airplay_trusted_contains_fp(&st2, fp2));
    assert(strcmp(st2.entries[0].name, "AlicePhone") == 0); /* tab/newline stripped */

    /* Append a tampered row whose fp does NOT match pk2 -> MUST be ignored on load. */
    FILE *f = fopen(path, "a");
    assert(f != NULL);
    fprintf(f, "%s\t%s\t02:00:00:00:00:00\tTampered\n",
            "0000000000000000000000000000000000000000000000000000000000000000", pk2);
    fclose(f);
    lume_airplay_trusted_store_t st3;
    lume_airplay_trusted_init(&st3, path, test_sha256);
    assert(lume_airplay_trusted_load(&st3));
    assert(st3.count == 2u);
    assert(!lume_airplay_trusted_contains_fp(&st3, "0000000000000000000000000000000000000000000000000000000000000000"));

    /* Stdin command parsing + revocation. */
    char cmd[128], parsed_fp[65];
    snprintf(cmd, sizeof(cmd), "REVOKE_CLIENT_PK ed25519:%s", fp1);
    assert(lume_airplay_parse_revoke_pk_cmd(cmd, parsed_fp));
    assert(strcmp(parsed_fp, fp1) == 0);
    assert(!lume_airplay_parse_revoke_pk_cmd("REVOKE_CLIENT_PK bogus", parsed_fp));
    assert(lume_airplay_parse_clear_trusted_cmd("CLEAR_TRUSTED_CLIENTS"));
    assert(!lume_airplay_parse_clear_trusted_cmd("CLEAR_TRUSTED_CLIENTS extra"));

    assert(lume_airplay_trusted_revoke_fp(&st3, parsed_fp, NULL));
    assert(st3.count == 1u);
    assert(!lume_airplay_trusted_check_pk(&st3, pk1, NULL));
    assert(lume_airplay_trusted_check_pk(&st3, pk2, NULL));

    lume_airplay_trusted_clear(&st3);
    assert(st3.count == 0u);

    /* Bounded FIFO eviction cap (64). */
    for (int i = 0; i < 70; i++) {
        char kbuf[48];
        snprintf(kbuf, sizeof(kbuf), "KEY%02dAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=", i);
        assert(lume_airplay_trusted_upsert(&st3, kbuf, "02:AA:BB:CC:DD:EE", "Dev", NULL));
    }
    assert(st3.count == LUME_AIRPLAY_MAX_TRUSTED_CLIENTS);

    (void)unlink(path);
}

static void test_deferred_admit_remember_and_rollback(void) {
    const char *tmp = getenv("TMPDIR");
    if (!tmp || tmp[0] == '\0') tmp = "/tmp";
    char path[256];
    snprintf(path, sizeof(path), "%s/lume_ap_deferred_%ld.tsv", tmp, (long)getpid());
    (void)unlink(path);

    /* 1. ADMIT / ADMIT_REMEMBER parser coverage. */
    uint64_t ep = 0ull;
    bool rem = false;
    assert(lume_airplay_parse_admit_cmd("ADMIT 7", &ep, &rem) && ep == 7ull && !rem);
    assert(lume_airplay_parse_admit_cmd("ADMIT_REMEMBER 12", &ep, &rem) && ep == 12ull && rem);
    assert(!lume_airplay_parse_admit_cmd("ADMIT 0", &ep, &rem));
    assert(!lume_airplay_parse_admit_cmd("ADMIT_REMEMBER 0", &ep, &rem));
    assert(!lume_airplay_parse_admit_cmd("ADMIT_REMEMBER 5 extra", &ep, &rem));
    assert(!lume_airplay_parse_admit_cmd("ADMIT -1", &ep, &rem));

    /* 2. P1-1: Staging a verified Ed25519 key does NOT persist to disk; ALLOW & DENY never persist! */
    lume_airplay_trusted_store_t st;
    lume_airplay_trusted_init(&st, path, test_sha256);
    lume_airplay_staged_trust_t staged;
    memset(&staged, 0, sizeof(staged));

    const char *pk_allow = "QUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUFBQUE=";
    char fp_allow[65];
    assert(lume_airplay_staged_trust_set(&staged, test_sha256, 3ull, pk_allow, "02:11:22:33:44:55", "OneShot", fp_allow));
    assert(staged.active && staged.epoch == 3ull);
    assert(!lume_airplay_trusted_contains_fp(&st, fp_allow));
    struct stat sb;
    assert(stat(path, &sb) != 0); /* Disk file not even created yet! */

    /* Plain ADMIT (ALLOW without remember) MUST discard staged key and NOT write disk! */
    assert(!lume_airplay_staged_trust_commit_on_admit(&st, &staged, 3ull, false));
    assert(!staged.active);
    assert(st.count == 0u);
    assert(stat(path, &sb) != 0);

    /* DENY / disconnect clears staged key and NEVER persists! */
    assert(lume_airplay_staged_trust_set(&staged, test_sha256, 4ull, pk_allow, "02:11:22:33:44:55", "Denied", NULL));
    lume_airplay_staged_trust_clear(&staged);
    assert(!lume_airplay_staged_trust_commit_on_admit(&st, &staged, 4ull, true));
    assert(st.count == 0u);

    /* ADMIT_REMEMBER with wrong epoch MUST NOT persist! */
    assert(lume_airplay_staged_trust_set(&staged, test_sha256, 5ull, pk_allow, "02:11:22:33:44:55", "Mismatch", NULL));
    assert(!lume_airplay_staged_trust_commit_on_admit(&st, &staged, 4ull, true));
    assert(!staged.active);
    assert(st.count == 0u);

    /* ONLY ADMIT_REMEMBER with matching epoch persists to 0600 disk file! */
    assert(lume_airplay_staged_trust_set(&staged, test_sha256, 6ull, pk_allow, "02:11:22:33:44:55", "Remembered", fp_allow));
    assert(lume_airplay_staged_trust_commit_on_admit(&st, &staged, 6ull, true));
    assert(!staged.active);
    assert(st.count == 1u);
    assert(lume_airplay_trusted_contains_fp(&st, fp_allow));
    assert(stat(path, &sb) == 0 && (sb.st_mode & 0777) == 0600);

    /* 3. P3: Rollback in-memory store if save fails (non-existent parent directory). */
    snprintf(st.file_path, sizeof(st.file_path), "%s/nonexistent_lume_dir_%ld/trusted.tsv", tmp, (long)getpid());
    const char *pk_fail = "QkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkJCQkI=";
    char fp_fail[65];
    assert(!lume_airplay_trusted_upsert(&st, pk_fail, "02:99:88:77:66:55", "ShouldRollback", fp_fail));
    assert(st.count == 1u);
    assert(lume_airplay_trusted_contains_fp(&st, fp_allow));
    assert(!lume_airplay_trusted_contains_fp(&st, fp_fail));

    (void)unlink(path);
}

int main(void) {
    test_sha256_kat_and_pk_fp();
    test_persistence_tamper_and_revocation();
    test_deferred_admit_remember_and_rollback();
    printf("[PASS] box/airplay airplay_trusted_clients unit tests\n");
    return 0;
}
