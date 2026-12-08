/*
 * test_gea.c
 *
 * Regression tests for Goodix GEA stream decryption and frame helpers.
 *
 * GEA runs *after* both the GTLS HMAC-SHA256 and the inner MPEG-2 CRC32 have
 * been verified, so a bug in goodix_gea_decrypt() passes every integrity check
 * silently and only surfaces as corrupted sensor frames. These known-answer
 * vectors lock down the exact keystream, including bit 13 (0x2000) of the
 * feedback word, odd-length tail handling, and a full 14256-byte frame stream.
 *
 * Build & run (from repo root):
 *   clang -Wall -Wextra -Igoodix -I/usr/local/opt/openssl@3/include \
 *         goodix/tests/test_gea.c goodix/goodix_crypto.c \
 *         -L/usr/local/opt/openssl@3/lib -lcrypto -o /tmp/test_gea && /tmp/test_gea
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "goodix_crypto.h"

static int g_failures = 0;

static void check_bytes(const char *name,
                        const unsigned char *got,
                        const unsigned char *want,
                        size_t len) {
    if (memcmp(got, want, len) != 0) {
        fprintf(stderr, "FAIL %s:\n  got:  ", name);
        for (size_t i = 0; i < len; i++) fprintf(stderr, "%02x", got[i]);
        fprintf(stderr, "\n  want: ");
        for (size_t i = 0; i < len; i++) fprintf(stderr, "%02x", want[i]);
        fprintf(stderr, "\n");
        g_failures++;
    } else {
        printf("PASS %s\n", name);
    }
}

typedef struct {
    const char *name;
    unsigned char key[4];
    unsigned char expected[16];
} gea_kat_t;

static void test_known_answers(void) {
    static const unsigned char pt[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    };

    static const gea_kat_t cases[] = {
        {
            /* Isolates bit 13 (key & 0x2000), which was previously omitted. */
            "kat_bit13_0x00002000",
            { 0x00, 0x20, 0x00, 0x00 },
            { 0x04, 0x01, 0x02, 0x0b, 0x44, 0x05, 0x06, 0x07,
              0x08, 0x89, 0xca, 0x0b, 0x4e, 0x2d, 0x0c, 0x2d },
        },
        {
            "kat_zero_key",
            { 0x00, 0x00, 0x00, 0x00 },
            { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
              0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f },
        },
        {
            "kat_all_ones_key",
            { 0xff, 0xff, 0xff, 0xff },
            { 0x94, 0x5a, 0x96, 0x58, 0xd0, 0x5e, 0x90, 0x5c,
              0x9c, 0x50, 0xde, 0x50, 0xba, 0x56, 0x9a, 0x56 },
        },
        {
            "kat_0x12345678",
            { 0x78, 0x56, 0x34, 0x12 },
            { 0x02, 0xbb, 0xf7, 0xd3, 0xcd, 0xa9, 0x0c, 0xc6,
              0xd9, 0x7e, 0x45, 0x3c, 0x85, 0x22, 0x61, 0x3d },
        },
        {
            "kat_0xdeadbeef",
            { 0xef, 0xbe, 0xad, 0xde },
            { 0x0c, 0x1e, 0xba, 0xfa, 0xd8, 0x72, 0xd2, 0x08,
              0x90, 0x51, 0xe7, 0x98, 0x79, 0xd6, 0x9f, 0x36 },
        },
    };

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        unsigned char out[16];
        unsigned char rt[16];
        goodix_gea_decrypt(cases[i].key, pt, sizeof(pt), out);
        check_bytes(cases[i].name, out, cases[i].expected, sizeof(pt));

        /* GEA is an XOR stream cipher, so applying it twice must invert. */
        goodix_gea_decrypt(cases[i].key, out, sizeof(out), rt);
        char rt_name[64];
        snprintf(rt_name, sizeof(rt_name), "%s_roundtrip", cases[i].name);
        check_bytes(rt_name, rt, pt, sizeof(pt));
    }
}

static void test_odd_lengths_and_bounds(void) {
    static const unsigned char key[4] = { 0x78, 0x56, 0x34, 0x12 };
    static const unsigned char pt[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    };
    unsigned char full[16];
    goodix_gea_decrypt(key, pt, sizeof(pt), full);

    /* Ensure odd lengths match the prefix of the even-length stream and never
     * write past out[len - 1]. */
    const size_t lens[] = { 0, 1, 2, 3, 5, 7, 15 };
    for (size_t i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
        size_t len = lens[i];
        unsigned char buf[17];
        memset(buf, 0xA5, sizeof(buf));
        goodix_gea_decrypt(key, pt, len, buf);

        char name[64];
        snprintf(name, sizeof(name), "prefix_len_%zu", len);
        if (len > 0)
            check_bytes(name, buf, full, len);
        else
            printf("PASS %s\n", name);

        if (buf[len] != 0xA5) {
            fprintf(stderr, "FAIL %s: sentinel overwritten (0x%02x)\n", name, buf[len]);
            g_failures++;
        }
    }
}

static void test_full_frame_stream(void) {
    /* Full 108x88 raw12 frame size (14256 bytes) exercises 7128 LFSR steps. */
    static const unsigned char key[4] = { 0x78, 0x56, 0x34, 0x12 };
    const size_t n = 14256;
    unsigned char *zeros = (unsigned char *)calloc(n, 1);
    unsigned char *stream = (unsigned char *)malloc(n);
    if (!zeros || !stream) {
        fprintf(stderr, "FAIL alloc\n");
        g_failures++;
        free(zeros);
        free(stream);
        return;
    }

    goodix_gea_decrypt(key, zeros, n, stream);
    uint32_t crc = goodix_crc32_mpeg2(stream, n);
    if (crc != 0x65d2a225u) {
        fprintf(stderr, "FAIL full_frame_14256_crc: got 0x%08x, want 0x65d2a225\n", crc);
        g_failures++;
    } else {
        printf("PASS full_frame_14256_crc (0x%08x)\n", crc);
    }

    free(zeros);
    free(stream);
}

int main(void) {
    test_known_answers();
    test_odd_lengths_and_bounds();
    test_full_frame_stream();

    if (g_failures) {
        fprintf(stderr, "\n%d test(s) FAILED\n", g_failures);
        return 1;
    }
    printf("\nAll GEA regression tests passed.\n");
    return 0;
}
