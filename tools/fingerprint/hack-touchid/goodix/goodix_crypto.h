#ifndef __GOODIX_CRYPTO_H
#define __GOODIX_CRYPTO_H

/*
 * goodix_crypto.h
 *
 * Crypto for the Goodix HTK32 GTLS session.
 *
 * What GTLS is: a TLS-1.0-shaped handshake carried inside the sensor's own
 * MCU message envelope. The host and sensor both hold a 32-byte pre-shared
 * key; a session key block is derived from it with a TLS-1.0-style P_hash
 * PRF over "master secret" + client_random + server_random, and the sensor
 * proves it holds the same PSK by returning an HMAC over both randoms that
 * the host recomputes and compares.
 *
 * Attribution and licensing: the algorithm details here were reconstructed
 * from the Goodix 53x5 libfprint driver (AndyHazz/goodix53x5-libfprint,
 * LGPL-2.1-or-later) and the goodix-fp-linux-dev reverse-engineering work.
 * This project is BSD-3-Clause, so this is an independent implementation
 * written against that protocol description -- no code was copied. The one
 * exception is the 96-byte PSK white-box constant below, which is a data
 * blob the sensor requires verbatim to accept an all-zero PSK and has no
 * meaningful "original expression" to rewrite.
 *
 * Needs OpenSSL 3 (HMAC-SHA256, AES-128-CBC, SHA-256, RAND_bytes), the same
 * dependency the Metallica MIS backend already uses.
 */

#include <stddef.h>
#include <stdint.h>

#define GOODIX_PSK_LEN          32
#define GOODIX_SESSION_KEY_LEN  0x44

/* MCU data types used by the handshake. */
#define GOODIX_MCU_CLIENT_HELLO   0xFF01
#define GOODIX_MCU_SERVER_ID      0xFF02
#define GOODIX_MCU_CLIENT_VERIFY  0xFF03
#define GOODIX_MCU_SERVER_DONE    0xFF04

/* production_read / production_write types. */
#define GOODIX_PROD_PSK_WHITEBOX  0xB002
#define GOODIX_PROD_PSK_HASH      0xB003

typedef struct {
    int           state;
    unsigned char client_random[32];
    unsigned char server_random[32];
    unsigned char client_identity[32];
    unsigned char server_identity[32];
    unsigned char symmetric_key[16];
    unsigned char symmetric_iv[16];
    unsigned char hmac_key[32];
    uint16_t      hmac_client_counter_init;
    uint16_t      hmac_server_counter_init;
    uint32_t      hmac_client_counter;
    uint32_t      hmac_server_counter;
    unsigned char psk[GOODIX_PSK_LEN];
} goodix_gtls_t;

/* SHA-256, 32 bytes out. */
void goodix_sha256(const unsigned char *data, size_t len, unsigned char *out);

/* HMAC-SHA256, 32 bytes out. */
void goodix_hmac_sha256(const unsigned char *key, size_t key_len,
                        const unsigned char *data, size_t data_len,
                        unsigned char *out);

/* AES-128-CBC decrypt, no padding (input must be a multiple of 16). */
void goodix_aes_cbc_decrypt(const unsigned char *key, const unsigned char *iv,
                            const unsigned char *in, size_t in_len,
                            unsigned char *out);

/* CRC32-MPEG2: poly 0x04C11DB7, init 0xFFFFFFFF, no reflection, no final
 * XOR. Used to check the decrypted image payload. */
uint32_t goodix_crc32_mpeg2(const unsigned char *data, size_t len);

/* The sensor's own 4-byte integer order, which is neither LE nor BE:
 * data[0]*0x100 + data[1] + data[2]*0x1000000 + data[3]*0x10000 */
uint32_t goodix_decode_u32(const unsigned char *data);

/* TLS-1.0-style P_hash PRF over HMAC-SHA256.
 *   seed  = "master secret" || random_data
 *   A(1)  = HMAC(psk, seed)
 *   out  += HMAC(psk, A(i) || seed),  A(i+1) = HMAC(psk, A(i)) */
void goodix_derive_session_key(const unsigned char *psk, size_t psk_len,
                               const unsigned char *random_data, size_t random_len,
                               unsigned char *out_key, size_t key_len);

void goodix_gtls_init(goodix_gtls_t *ctx, const unsigned char *psk);

/* Splits the derived 0x44-byte session key block into the symmetric key/IV,
 * the HMAC key and the two counter seeds. Needs client_random and
 * server_random to be set. Returns 0 on success. */
int goodix_gtls_derive(goodix_gtls_t *ctx);

/* Recomputes client_identity = HMAC(hmac_key, client_random || server_random)
 * and compares it against the server_identity the sensor sent. Returns 0 when
 * they match, which is the proof the sensor holds the same PSK. */
int goodix_gtls_verify_identity(goodix_gtls_t *ctx);

/* Fills buf with len bytes of cryptographically random data. */
int goodix_random_bytes(unsigned char *buf, size_t len);

/* GEA: the sensor's LFSR-based stream cipher, applied to the 16-bit words of
 * a decrypted frame. key4 is the first 4 bytes of the symmetric session key.
 * Processes two bytes at a time; an odd trailing byte is handled as a low
 * byte only, so out must be exactly in_len bytes. */
void goodix_gea_decrypt(const unsigned char *key4,
                        const unsigned char *in, size_t in_len,
                        unsigned char *out);

/* Decrypts one sensor data frame.
 *
 *   [data_type(4 LE)][msg_length(4 LE)][encrypted payload][hmac(32)]
 *
 * data_type must be 0xAA01 and msg_length must equal encrypted_len. The
 * payload is walked as 15 blocks: even blocks pass through, odd blocks are
 * AES-128-CBC decrypted with the session key/IV. An HMAC over the server
 * counter plus the last 0x400 bytes of the result is checked against the
 * trailing hmac, then a CRC32-MPEG2 over the payload, then GEA decrypts it.
 *
 * Returns a malloc'd buffer of *out_len bytes, or NULL if any check fails.
 * Advances ctx->hmac_server_counter on success. */
unsigned char *goodix_gtls_decrypt_frame(goodix_gtls_t *ctx,
                                         const unsigned char *encrypted,
                                         size_t encrypted_len,
                                         size_t *out_len);

/* The all-zero PSK every HTK32 is expected to hold, and the 96-byte white
 * box that has to be written through production_write(0xB002) when the
 * sensor's stored PSK hash does not already match SHA-256 of it. */
extern const unsigned char goodix_psk_zero[GOODIX_PSK_LEN];
extern const unsigned char goodix_psk_white_box[96];

#endif /* __GOODIX_CRYPTO_H */
