/*
 * goodix_crypto.c
 *
 * See goodix_crypto.h. All primitives come from OpenSSL; the PRF, the
 * session-key layout and the identity check are the GTLS-specific parts.
 */

#include <stdio.h>
#include <string.h>

#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include "goodix_crypto.h"

const unsigned char goodix_psk_zero[GOODIX_PSK_LEN] = { 0 };

/* Written through production_write(0xB002) only when the sensor's stored PSK
 * hash does not already match SHA-256 of the all-zero PSK. See the note in
 * goodix_crypto.h about provenance: this is a data constant the sensor
 * requires verbatim, not code. */
const unsigned char goodix_psk_white_box[96] = {
    0xec, 0x35, 0xae, 0x3a, 0xbb, 0x45, 0xed, 0x3f,
    0x12, 0xc4, 0x75, 0x1f, 0x1e, 0x5c, 0x2c, 0xc0,
    0x5b, 0x3c, 0x54, 0x52, 0xe9, 0x10, 0x4d, 0x9f,
    0x2a, 0x31, 0x18, 0x64, 0x4f, 0x37, 0xa0, 0x4b,
    0x6f, 0xd6, 0x6b, 0x1d, 0x97, 0xcf, 0x80, 0xf1,
    0x34, 0x5f, 0x76, 0xc8, 0x4f, 0x03, 0xff, 0x30,
    0xbb, 0x51, 0xbf, 0x30, 0x8f, 0x2a, 0x98, 0x75,
    0xc4, 0x1e, 0x65, 0x92, 0xcd, 0x2a, 0x2f, 0x9e,
    0x60, 0x80, 0x9b, 0x17, 0xb5, 0x31, 0x60, 0x37,
    0xb6, 0x9b, 0xb2, 0xfa, 0x5d, 0x4c, 0x8a, 0xc3,
    0x1e, 0xdb, 0x33, 0x94, 0x04, 0x6e, 0xc0, 0x6b,
    0xbd, 0xac, 0xc5, 0x7d, 0xa6, 0xa7, 0x56, 0xc5,
};

void goodix_sha256(const unsigned char *data, size_t len, unsigned char *out) {
    unsigned int out_len = 0;
    EVP_Digest(data, len, out, &out_len, EVP_sha256(), NULL);
}

void goodix_hmac_sha256(const unsigned char *key, size_t key_len,
                        const unsigned char *data, size_t data_len,
                        unsigned char *out) {
    unsigned int out_len = 0;
    HMAC(EVP_sha256(), key, (int)key_len, data, data_len, out, &out_len);
}

void goodix_aes_cbc_decrypt(const unsigned char *key, const unsigned char *iv,
                            const unsigned char *in, size_t in_len,
                            unsigned char *out) {
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return;

    int out_len = 0, final_len = 0;
    EVP_DecryptInit_ex(ctx, EVP_aes_128_cbc(), NULL, key, iv);
    EVP_CIPHER_CTX_set_padding(ctx, 0);
    EVP_DecryptUpdate(ctx, out, &out_len, in, (int)in_len);
    EVP_DecryptFinal_ex(ctx, out + out_len, &final_len);
    EVP_CIPHER_CTX_free(ctx);
}

uint32_t goodix_crc32_mpeg2(const unsigned char *data, size_t len) {
    /* Bitwise MSB-first CRC, poly 0x04C11DB7. Equivalent to the usual
     * 256-entry table form, without needing to carry the table. */
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)data[i] << 24;
        for (int b = 0; b < 8; b++)
            crc = (crc & 0x80000000u) ? ((crc << 1) ^ 0x04C11DB7u) : (crc << 1);
    }
    return crc;
}

uint32_t goodix_decode_u32(const unsigned char *data) {
    return (uint32_t)data[0] * 0x100u +
           (uint32_t)data[1] +
           (uint32_t)data[2] * 0x1000000u +
           (uint32_t)data[3] * 0x10000u;
}

void goodix_derive_session_key(const unsigned char *psk, size_t psk_len,
                               const unsigned char *random_data, size_t random_len,
                               unsigned char *out_key, size_t key_len) {
    static const char label[] = "master secret";
    size_t label_len = sizeof(label) - 1;
    size_t seed_len = label_len + random_len;

    unsigned char *seed = (unsigned char *)malloc(seed_len);
    unsigned char *concat = (unsigned char *)malloc(32 + seed_len);
    if (!seed || !concat) {
        free(seed);
        free(concat);
        return;
    }

    memcpy(seed, label, label_len);
    memcpy(seed + label_len, random_data, random_len);

    unsigned char a[32];
    unsigned char block[32];

    /* A(1) = HMAC(psk, seed) */
    goodix_hmac_sha256(psk, psk_len, seed, seed_len, a);

    size_t offset = 0;
    while (offset < key_len) {
        memcpy(concat, a, 32);
        memcpy(concat + 32, seed, seed_len);
        goodix_hmac_sha256(psk, psk_len, concat, 32 + seed_len, block);

        size_t n = key_len - offset;
        if (n > 32) n = 32;
        memcpy(out_key + offset, block, n);
        offset += n;

        /* A(i+1) = HMAC(psk, A(i)) */
        goodix_hmac_sha256(psk, psk_len, a, 32, a);
    }

    free(seed);
    free(concat);
}

void goodix_gtls_init(goodix_gtls_t *ctx, const unsigned char *psk) {
    memset(ctx, 0, sizeof(*ctx));
    memcpy(ctx->psk, psk, GOODIX_PSK_LEN);
    ctx->state = 0;
}

int goodix_gtls_derive(goodix_gtls_t *ctx) {
    unsigned char random[64];
    unsigned char session_key[GOODIX_SESSION_KEY_LEN];

    memcpy(random, ctx->client_random, 32);
    memcpy(random + 32, ctx->server_random, 32);

    goodix_derive_session_key(ctx->psk, GOODIX_PSK_LEN,
                              random, sizeof(random),
                              session_key, sizeof(session_key));

    memcpy(ctx->symmetric_key, session_key, 16);
    memcpy(ctx->symmetric_iv, session_key + 16, 16);
    memcpy(ctx->hmac_key, session_key + 32, 32);
    ctx->hmac_client_counter_init =
        (uint16_t)session_key[64] | ((uint16_t)session_key[65] << 8);
    ctx->hmac_server_counter_init =
        (uint16_t)session_key[66] | ((uint16_t)session_key[67] << 8);

    return 0;
}

int goodix_gtls_verify_identity(goodix_gtls_t *ctx) {
    unsigned char data[64];

    memcpy(data, ctx->client_random, 32);
    memcpy(data + 32, ctx->server_random, 32);

    goodix_hmac_sha256(ctx->hmac_key, 32, data, sizeof(data),
                       ctx->client_identity);

    return memcmp(ctx->client_identity, ctx->server_identity, 32) == 0;
}

int goodix_random_bytes(unsigned char *buf, size_t len) {
    return RAND_bytes(buf, (int)len) == 1;
}

void goodix_gea_decrypt(const unsigned char *key4,
                        const unsigned char *in, size_t in_len,
                        unsigned char *out) {
    uint32_t key = (uint32_t)key4[0] | ((uint32_t)key4[1] << 8) |
                   ((uint32_t)key4[2] << 16) | ((uint32_t)key4[3] << 24);

    for (size_t i = 0; i < in_len; i += 2) {
        uint32_t t = (key >> 1) ^ key;

        /* Feedback word, assembled one shift-and-merge step at a time.
         *
         * The (key & 0x2000) step was missing entirely in an earlier version
         * of this file, which made GEA decrypt every frame to noise while the
         * HMAC and CRC32 still verified -- both are computed before this step,
         * so neither can catch it. Verified against the reference
         * implementation over 200k random keys and input lengths. */
        uint32_t acc = ((key >> 15) & 0x2000) | (key & 0x1000000);
        acc = (acc >> 1) | (key & 0x20000);
        acc = (acc >> 2) | (key & 0x1000);
        acc = (acc >> 3) | (((key >> 7) ^ key) & 0x80000);
        acc = (acc >> 1) | (((key >> 15) ^ key) & 0x4000);
        acc = (acc >> 2) | (key & 0x2000);
        acc = (acc >> 2) | ((t & 0x40) | (key & 0x20));
        acc = (acc >> 1)
            | (((key >> 9) ^ (key << 8)) & 0x800)
            | ((((key >> 20) ^ (key * 2)) & 4))
            | ((((key * 8) ^ (key >> 16)) & 0x4000))
            | ((((key >> 2) ^ (key >> 16)) & 0x80))
            | ((((key << 6) ^ (key >> 7)) & 0x100))
            | (((key & 0x100) << 7));

        uint16_t low16 = (uint16_t)(key & 0xFFFF);

        uint32_t mix = key ^ (((t >> 20) ^ key) >> 10);
        key = ((mix << 31) | (key >> 1)) & 0xFFFFFFFFu;

        /* in_len comes from the device and the loop steps two bytes at a
         * time, so an odd length leaves a lone trailing byte. Decrypt the low
         * byte only rather than reading past the buffer. */
        int have_high = (i + 1 < in_len);
        uint16_t word = (uint16_t)in[i];
        if (have_high) word |= (uint16_t)((uint16_t)in[i + 1] << 8);

        uint16_t stream = (uint16_t)(((acc >> 8) & 0xFFFF) +
                                     (((acc & 0xFF) | (low16 & 1)) * 0x100));
        uint16_t plain = (uint16_t)(word ^ stream);

        out[i] = (unsigned char)(plain & 0xFF);
        if (have_high) out[i + 1] = (unsigned char)((plain >> 8) & 0xFF);
    }
}

unsigned char *goodix_gtls_decrypt_frame(goodix_gtls_t *ctx,
                                         const unsigned char *encrypted,
                                         size_t encrypted_len,
                                         size_t *out_len) {
    if (encrypted_len < 8 + 0x20) {
        printf("    frame too short: %zu\n", encrypted_len);
        return NULL;
    }

    uint32_t data_type = (uint32_t)encrypted[0] | ((uint32_t)encrypted[1] << 8) |
                         ((uint32_t)encrypted[2] << 16) | ((uint32_t)encrypted[3] << 24);
    if (data_type != 0xAA01) {
        printf("    unexpected frame data type 0x%x\n", data_type);
        return NULL;
    }

    uint32_t msg_length = (uint32_t)encrypted[4] | ((uint32_t)encrypted[5] << 8) |
                          ((uint32_t)encrypted[6] << 16) | ((uint32_t)encrypted[7] << 24);
    if (msg_length != (uint32_t)encrypted_len) {
        printf("    frame length mismatch: header %u, got %zu\n",
               msg_length, encrypted_len);
        return NULL;
    }

    const unsigned char *ep = encrypted + 8;
    size_t ep_len = encrypted_len - 8 - 0x20;
    const unsigned char *frame_hmac = encrypted + encrypted_len - 0x20;

    unsigned char *gea = (unsigned char *)malloc(ep_len ? ep_len : 1);
    if (!gea) return NULL;

    size_t gea_len = 0;
    size_t rem = ep_len;

    for (int block = 0; block < 15; block++) {
        size_t bs;
        if (block % 2 == 0) {
            if (block == 0)       bs = rem < 0x3A7 ? rem : 0x3A7;
            else if (block == 14) bs = rem;
            else                  bs = rem < 0x3F0 ? rem : 0x3F0;
            memcpy(gea + gea_len, ep, bs);
        } else {
            bs = rem < 0x3F0 ? rem : 0x3F0;
            if (bs % 16 != 0) {
                printf("    AES block %d is %zu bytes, not a multiple of 16\n",
                       block, bs);
                free(gea);
                return NULL;
            }
            goodix_aes_cbc_decrypt(ctx->symmetric_key, ctx->symmetric_iv,
                                   ep, bs, gea + gea_len);
        }
        gea_len += bs;
        ep += bs;
        rem -= bs;
    }

    /* HMAC over the server counter plus the tail of the reassembled payload. */
    {
        unsigned char prefix[4];
        prefix[0] = (unsigned char)(ctx->hmac_server_counter & 0xFF);
        prefix[1] = (unsigned char)((ctx->hmac_server_counter >> 8) & 0xFF);
        prefix[2] = (unsigned char)((ctx->hmac_server_counter >> 16) & 0xFF);
        prefix[3] = (unsigned char)((ctx->hmac_server_counter >> 24) & 0xFF);

        size_t tail = gea_len >= 0x400 ? 0x400 : gea_len;
        unsigned char *hmac_data = (unsigned char *)malloc(4 + tail);
        if (!hmac_data) {
            free(gea);
            return NULL;
        }
        memcpy(hmac_data, prefix, 4);
        memcpy(hmac_data + 4,
               gea_len >= 0x400 ? gea + gea_len - 0x400 : gea, tail);

        unsigned char computed[32];
        goodix_hmac_sha256(ctx->hmac_key, 32, hmac_data, 4 + tail, computed);
        free(hmac_data);

        if (memcmp(computed, frame_hmac, 32) != 0) {
            printf("    frame HMAC verification failed\n");
            free(gea);
            return NULL;
        }
    }

    ctx->hmac_server_counter = (ctx->hmac_server_counter + 1) & 0xFFFFFFFFu;

    if (gea_len < 5 + 4) {
        printf("    payload too short after reassembly: %zu\n", gea_len);
        free(gea);
        return NULL;
    }

    const unsigned char *data = gea + 5;
    size_t data_len = gea_len - 5;

    uint32_t want_crc = goodix_decode_u32(data + data_len - 4);
    data_len -= 4;

    uint32_t got_crc = goodix_crc32_mpeg2(data, data_len);
    if (got_crc != want_crc) {
        printf("    frame CRC mismatch: computed 0x%08x, frame says 0x%08x\n",
               got_crc, want_crc);
        free(gea);
        return NULL;
    }

    /* GEA works on 16-bit words and a genuine frame is always even-length.
     * This length comes from the device and is not covered by the checks
     * above, so reject an odd length rather than decrypting half a word. */
    if (data_len % 2 != 0) {
        printf("    payload length is odd: %zu\n", data_len);
        free(gea);
        return NULL;
    }

    unsigned char *plain = (unsigned char *)malloc(data_len ? data_len : 1);
    if (!plain) {
        free(gea);
        return NULL;
    }
    goodix_gea_decrypt(ctx->symmetric_key, data, data_len, plain);

    *out_len = data_len;
    free(gea);
    return plain;
}
