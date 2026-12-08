/*
 * goodix_proto.c
 *
 * See goodix_proto.h. Message building, TX chunking, RX reassembly and the
 * two envelope parsers (MCU and production_read).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "goodix_proto.h"

unsigned char *goodix_msg_build(unsigned cat, unsigned cmd,
                                const unsigned char *payload, size_t payload_len,
                                int use_checksum, size_t *out_len) {
    size_t total = 1 + 2 + payload_len + 1;
    unsigned char *msg = (unsigned char *)malloc(total);
    if (!msg) return NULL;

    unsigned size_field = (unsigned)(payload_len + 1); /* +1 for the checksum */

    msg[0] = GOODIX_CMD_BYTE(cat, cmd);
    msg[1] = (unsigned char)(size_field & 0xFF);
    msg[2] = (unsigned char)((size_field >> 8) & 0xFF);

    if (payload_len > 0 && payload)
        memcpy(msg + 3, payload, payload_len);

    if (use_checksum) {
        unsigned sum = 0;
        for (size_t i = 0; i < total - 1; i++) sum += msg[i];
        msg[total - 1] = (unsigned char)((0xAA - sum) & 0xFF);
    } else {
        msg[total - 1] = 0x88;
    }

    *out_len = total;
    return msg;
}

int goodix_msg_checksum_ok(const unsigned char *data, size_t len) {
    if (len < 4) return 0;

    unsigned char got = data[len - 1];
    if (got == 0x88) return 1; /* handshake "no checksum" marker */

    unsigned sum = 0;
    for (size_t i = 0; i < len - 1; i++) sum += data[i];

    return (unsigned char)((0xAA - sum) & 0xFF) == got;
}

unsigned char *goodix_tx_chunk(const unsigned char *msg, size_t msg_len,
                               size_t *out_len) {
    size_t chunks, padded;

    if (msg_len <= GOODIX_USB_CHUNK) {
        chunks = 1;
        padded = GOODIX_USB_CHUNK;
    } else {
        /* First chunk carries a full 64 bytes of message; every following
         * chunk spends one byte on the continuation marker. */
        size_t remaining = msg_len - GOODIX_USB_CHUNK;
        size_t cont = (remaining + (GOODIX_USB_CHUNK - 2)) / (GOODIX_USB_CHUNK - 1);
        chunks = 1 + cont;
        padded = chunks * GOODIX_USB_CHUNK;
    }

    unsigned char *out = (unsigned char *)calloc(1, padded);
    if (!out) return NULL;

    if (chunks == 1) {
        memcpy(out, msg, msg_len);
        *out_len = padded;
        return out;
    }

    unsigned char cmd_byte = msg[0];
    memcpy(out, msg, GOODIX_USB_CHUNK);

    size_t src = GOODIX_USB_CHUNK;
    size_t dst = GOODIX_USB_CHUNK;
    for (size_t c = 1; c < chunks; c++) {
        out[dst] = (unsigned char)(cmd_byte | 1);
        size_t n = msg_len - src;
        if (n > GOODIX_USB_CHUNK - 1) n = GOODIX_USB_CHUNK - 1;
        if (n > 0) memcpy(out + dst + 1, msg + src, n);
        src += n;
        dst += GOODIX_USB_CHUNK;
    }

    *out_len = padded;
    return out;
}

void goodix_rx_reset(goodix_rx_t *rx) {
    if (!rx->buf) rx->buf = (unsigned char *)malloc(GOODIX_RX_BUF_SIZE);
    rx->len = 0;
    rx->expected = 0;
    rx->cmd_byte = 0;
}

void goodix_rx_free(goodix_rx_t *rx) {
    free(rx->buf);
    rx->buf = NULL;
    rx->len = rx->expected = 0;
    rx->cmd_byte = 0;
}

int goodix_rx_feed(goodix_rx_t *rx, const unsigned char *chunk, size_t chunk_len) {
    if (chunk_len == 0) return 1; /* zero-length reads are normal; keep going */

    if (!rx->buf) return 0;

    if (rx->len == 0) {
        if (chunk_len < 3) return 0;

        rx->cmd_byte = chunk[0];
        unsigned msg_size = (unsigned)chunk[1] | ((unsigned)chunk[2] << 8);
        /* size_field counts payload + checksum, so the whole message is the
         * 3-byte header plus size_field. */
        rx->expected = (size_t)msg_size + 3;

        if (chunk_len > GOODIX_RX_BUF_SIZE) return 0;
        memcpy(rx->buf, chunk, chunk_len);
        rx->len = chunk_len;
        return 1;
    }

    /* Continuation chunk: bit 0 set, upper bits must match the first chunk. */
    if (chunk_len < 1) return 0;
    unsigned char marker = chunk[0];
    if ((marker & 1) == 0 || (marker & 0xFE) != rx->cmd_byte) {
        fprintf(stderr, "  goodix: bad continuation marker 0x%02x (want 0x%02x|1)\n",
                marker, rx->cmd_byte);
        return 0;
    }

    if (rx->len + (chunk_len - 1) > GOODIX_RX_BUF_SIZE) return 0;
    memcpy(rx->buf + rx->len, chunk + 1, chunk_len - 1);
    rx->len += chunk_len - 1;
    return 1;
}

int goodix_rx_complete(const goodix_rx_t *rx) {
    return rx->expected != 0 && rx->len >= rx->expected;
}

int goodix_rx_parse(goodix_rx_t *rx, unsigned *cat, unsigned *cmd,
                    const unsigned char **payload, size_t *payload_len) {
    if (!goodix_rx_complete(rx)) return 0;

    size_t msg_len = rx->expected;
    if (msg_len < 4) return 0;

    if (!goodix_msg_checksum_ok(rx->buf, msg_len)) {
        fprintf(stderr, "  goodix: reply checksum failed\n");
        return 0;
    }

    if (cat) *cat = (unsigned)(rx->buf[0] >> 4);
    if (cmd) *cmd = (unsigned)((rx->buf[0] & 0x0F) >> 1);

    if (payload) *payload = rx->buf + 3;
    /* minus cmd(1) + size(2) + checksum(1) */
    if (payload_len) *payload_len = msg_len - 4;

    return 1;
}

unsigned char *goodix_mcu_build(uint32_t data_type,
                                const unsigned char *data, size_t data_len,
                                size_t *out_len) {
    size_t total = 8 + data_len;
    unsigned char *buf = (unsigned char *)malloc(total);
    if (!buf) return NULL;

    goodix_put_u32le(buf, data_type);
    goodix_put_u32le(buf + 4, (uint32_t)(data_len + 8));
    if (data_len > 0 && data) memcpy(buf + 8, data, data_len);

    *out_len = total;
    return buf;
}

int goodix_mcu_parse(const unsigned char *payload, size_t payload_len,
                     uint32_t expected_type,
                     const unsigned char **data, size_t *data_len) {
    if (payload_len < 8) return 0;

    uint32_t type = goodix_get_u32le(payload);
    if (type != expected_type) {
        fprintf(stderr, "  goodix: MCU type 0x%x, expected 0x%x\n",
                type, expected_type);
        return 0;
    }

    uint32_t size = goodix_get_u32le(payload + 4);
    if (size != (uint32_t)payload_len) {
        fprintf(stderr, "  goodix: MCU size %u, payload is %zu\n",
                size, payload_len);
        return 0;
    }

    if (data) *data = payload + 8;
    if (data_len) *data_len = payload_len - 8;
    return 1;
}

int goodix_prodread_parse(const unsigned char *payload, size_t payload_len,
                          uint32_t expected_type,
                          const unsigned char **data, size_t *data_len) {
    if (payload_len < 9) return 0;

    if (payload[0] != 0) {
        fprintf(stderr, "  goodix: production_read status %u\n", payload[0]);
        return 0;
    }

    uint32_t type = goodix_get_u32le(payload + 1);
    if (type != expected_type) {
        fprintf(stderr, "  goodix: production_read type 0x%x, expected 0x%x\n",
                type, expected_type);
        return 0;
    }

    uint32_t size = goodix_get_u32le(payload + 5);
    if (size != (uint32_t)(payload_len - 9)) {
        fprintf(stderr, "  goodix: production_read size %u, have %zu\n",
                size, payload_len - 9);
        return 0;
    }

    if (data) *data = payload + 9;
    if (data_len) *data_len = size;
    return 1;
}
