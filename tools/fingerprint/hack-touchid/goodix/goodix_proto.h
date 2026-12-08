#ifndef __GOODIX_PROTO_H
#define __GOODIX_PROTO_H

/*
 * goodix_proto.h
 *
 * Wire protocol for the Goodix HTK32 (27c6:5335 / 5385 / 5395).
 *
 * Message layout:
 *
 *     [cmd_byte(1)][size(2, LE)][payload(N)][checksum(1)]
 *
 *   cmd_byte = (category << 4) | (command << 1)
 *   size     = payload_len + 1        (the +1 is the checksum byte)
 *   checksum = (0xAA - sum(every byte before it)) & 0xFF
 *              0x88 is accepted on receive as a "no checksum" marker
 *
 * On the wire the message is split into 64-byte USB chunks. The first chunk
 * carries the message header and up to 64 bytes of message; every following
 * chunk starts with a continuation marker (cmd_byte | 1) and then carries up
 * to 63 more bytes. Short messages are zero-padded to a single 64-byte chunk.
 *
 * Protocol details here were reconstructed from the Goodix 53x5 libfprint
 * driver (AndyHazz/goodix53x5-libfprint, LGPL-2.1-or-later) and the
 * goodix-fp-linux-dev reverse-engineering work. This is an independent
 * implementation written against that protocol description, not a copy of
 * that code -- see the note in goodix_crypto.h.
 */

#include <stddef.h>
#include <stdint.h>

/* Reassembly buffer. An encrypted image frame is ~15 KB. */
#define GOODIX_RX_BUF_SIZE  (16 * 1024)

/* USB chunk size: the HTK32's bulk endpoints are Full Speed, maxPacket 64. */
#define GOODIX_USB_CHUNK    64

/* Category / command pairs used by the handshake and capture paths. */
#define GOODIX_CAT_ACK          0x0B
#define GOODIX_CMD_ACK          0x00
#define GOODIX_CAT_IMAGE        0x02
#define GOODIX_CMD_IMAGE        0x00
#define GOODIX_CAT_FDT          0x03
#define GOODIX_CMD_FDT_DOWN     0x01
#define GOODIX_CMD_FDT_UP       0x02
#define GOODIX_CMD_FDT_MANUAL   0x03
#define GOODIX_CAT_SLEEP        0x06
#define GOODIX_CMD_SLEEP        0x00
#define GOODIX_CAT_REG          0x08
#define GOODIX_CMD_REG_READ     0x01
#define GOODIX_CAT_CONFIG       0x09
#define GOODIX_CMD_CONFIG       0x00
#define GOODIX_CAT_MCU          0x0A
#define GOODIX_CMD_RESET        0x01
#define GOODIX_CMD_READ_OTP     0x03
#define GOODIX_CMD_FW_VERSION   0x04
#define GOODIX_CMD_EC_CONTROL   0x07
#define GOODIX_CAT_MCU_SEND     0x0D
#define GOODIX_CMD_MCU_SEND     0x01
#define GOODIX_CAT_PROD         0x0E
#define GOODIX_CMD_PROD_WRITE   0x01
#define GOODIX_CMD_PROD_READ    0x02

#define GOODIX_CMD_BYTE(category, command) \
    ((unsigned char)(((category) << 4) | ((command) << 1)))

/* ACK payload[1] bit 0: the command was accepted. */
#define GOODIX_ACK_FLAG_VALID   0x01

/* Reassembly state for one incoming message. */
typedef struct {
    unsigned char *buf;        /* GOODIX_RX_BUF_SIZE bytes, owned */
    size_t         len;        /* bytes accumulated so far */
    size_t         expected;   /* full message length from the header */
    unsigned char  cmd_byte;   /* command byte of the first chunk */
} goodix_rx_t;

/* Builds a complete message (header + payload + checksum). Returns a
 * malloc'd buffer of *out_len bytes, or NULL on allocation failure. */
unsigned char *goodix_msg_build(unsigned cat, unsigned cmd,
                                const unsigned char *payload, size_t payload_len,
                                int use_checksum, size_t *out_len);

/* TRUE if a complete received message carries a valid checksum. */
int goodix_msg_checksum_ok(const unsigned char *data, size_t len);

/* Splits a built message into 64-byte USB chunks, zero-padded to a multiple
 * of 64. Returns a malloc'd buffer of *out_len bytes. */
unsigned char *goodix_tx_chunk(const unsigned char *msg, size_t msg_len,
                               size_t *out_len);

void goodix_rx_reset(goodix_rx_t *rx);
void goodix_rx_free(goodix_rx_t *rx);

/* Feeds one USB chunk. Returns 0 on a protocol error (bad continuation
 * marker, or the buffer would overflow). */
int goodix_rx_feed(goodix_rx_t *rx, const unsigned char *chunk, size_t chunk_len);

int goodix_rx_complete(const goodix_rx_t *rx);

/* Parses the reassembled message. out_payload points into rx->buf and stays
 * valid until the next goodix_rx_reset(). Returns 0 on failure. */
int goodix_rx_parse(goodix_rx_t *rx, unsigned *cat, unsigned *cmd,
                    const unsigned char **payload, size_t *payload_len);

/* MCU envelope: [data_type(4 LE)][total_size(4 LE)][data], where total_size
 * counts the 8-byte header. Used for the GTLS handshake traffic. */
unsigned char *goodix_mcu_build(uint32_t data_type,
                                const unsigned char *data, size_t data_len,
                                size_t *out_len);

int goodix_mcu_parse(const unsigned char *payload, size_t payload_len,
                     uint32_t expected_type,
                     const unsigned char **data, size_t *data_len);

/* production_read reply: [status(1)][read_type(4 LE)][data_size(4 LE)][data] */
int goodix_prodread_parse(const unsigned char *payload, size_t payload_len,
                          uint32_t expected_type,
                          const unsigned char **data, size_t *data_len);

/* Little-endian u32 helpers. */
static inline void goodix_put_u32le(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v & 0xFF);
    p[1] = (unsigned char)((v >> 8) & 0xFF);
    p[2] = (unsigned char)((v >> 16) & 0xFF);
    p[3] = (unsigned char)((v >> 24) & 0xFF);
}

static inline uint32_t goodix_get_u32le(const unsigned char *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

#endif /* __GOODIX_PROTO_H */
