/*
 * goodix_session.c
 *
 * See goodix_session.h. Blocking libusb transport, command/ACK handling and
 * the GTLS handshake sequence.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "goodix_session.h"
#include "goodix_image.h"
#include "goodix_match.h"

/* How many times the TX-on FDT baseline may drift before bring-up gives up. */
#define GOODIX_OPEN_FDT_MAX_RETRIES 2

/* How long to wait for a finger-down event, and how many false events to
 * tolerate before giving up on a capture. */
#define GOODIX_FINGER_WAIT_MS       60000
#define GOODIX_FINGER_WAIT_ATTEMPTS 4

/* The finger-down event is edge-triggered, so it fires the instant contact
 * begins -- before the finger has flattened out. Waiting briefly before
 * sampling lets contact coverage stabilise across the 108x88 array. */
#define GOODIX_FINGER_SETTLE_MS      150

/* Contact-quality gate for a captured frame. On Goodix 5395, non-contact
 * pixels hard-clip at ADC full scale (4095) when TX is on, so the clipped
 * fraction directly measures the uncovered area of the sensor. This matches
 * the 10% gate used by the Linux driver. */
#define GOODIX_MAX_CLIPPED_FRACTION  0.10

static const uint16_t k_goodix_pids[] = { 0x5335, 0x5385, 0x5395 };
#define N_GOODIX_PIDS ((int)(sizeof(k_goodix_pids) / sizeof(k_goodix_pids[0])))

#define GOODIX_VID 0x27c6

static void dump_hex(const char *label, const unsigned char *buf, size_t len,
                     int debug) {
    size_t limit = len;
    if (debug < 2 && limit > 48) limit = 48;
    printf("    %s (%zu bytes):", label, len);
    for (size_t i = 0; i < limit; i++) {
        if (i % 16 == 0) printf("\n      ");
        printf("%02x ", buf[i]);
    }
    if (limit < len)
        printf("\n      ... (%zu more, use --debug-full)", len - limit);
    printf("\n");
}

/* ------------------------------------------------------------------ */
/* device open / close                                                 */
/* ------------------------------------------------------------------ */

int goodix_dev_open(goodix_dev_t *d, int debug) {
    memset(d, 0, sizeof(*d));
    d->debug = debug;
    d->iface = GOODIX_USB_INTERFACE;
    d->ep_out = GOODIX_EP_OUT;
    d->ep_in = GOODIX_EP_IN;

    if (libusb_init(&d->ctx) < 0) {
        printf("libusb_init failed\n");
        return 3;
    }
    libusb_set_option(d->ctx, LIBUSB_OPTION_LOG_LEVEL,
                      debug ? LIBUSB_LOG_LEVEL_DEBUG : LIBUSB_LOG_LEVEL_NONE);

    libusb_device **list = NULL;
    ssize_t n = libusb_get_device_list(d->ctx, &list);
    libusb_device *found = NULL;
    uint16_t found_pid = 0;

    for (ssize_t i = 0; i < n && !found; i++) {
        struct libusb_device_descriptor desc;
        if (libusb_get_device_descriptor(list[i], &desc) != 0) continue;
        if (desc.idVendor != GOODIX_VID) continue;
        for (int p = 0; p < N_GOODIX_PIDS; p++) {
            if (desc.idProduct == k_goodix_pids[p]) {
                found = list[i];
                found_pid = desc.idProduct;
                break;
            }
        }
    }

    if (!found) {
        printf("no Goodix HTK32 (27c6:5335/5385/5395) on the USB bus\n");
        libusb_free_device_list(list, 1);
        libusb_exit(d->ctx);
        d->ctx = NULL;
        return 2;
    }

    int r = libusb_open(found, &d->h);
    libusb_free_device_list(list, 1);
    if (r != 0 || !d->h) {
        printf("open failed: %s (run with sudo)\n", libusb_error_name(r));
        libusb_exit(d->ctx);
        d->ctx = NULL;
        return 1;
    }

    printf("opened 27c6:%04x\n", found_pid);

    /* libusb cannot detach kernel drivers on macOS, so this only works
     * because Apple's CDC ACM stack does not hold an exclusive claim on the
     * CDC Data interface. Claim directly without an unconditional USB reset
     * (saves ~550 ms); goodix_handshake() falls back to libusb_reset_device()
     * only if ping fails. */
    libusb_set_auto_detach_kernel_driver(d->h, 1);

    r = libusb_claim_interface(d->h, d->iface);
    for (int i = 0; r != 0 && i < 5; i++) {
        usleep(100000);
        r = libusb_claim_interface(d->h, d->iface);
    }
    if (r != 0) {
        printf("claim interface %d failed: %s\n", d->iface, libusb_error_name(r));
        libusb_close(d->h);
        d->h = NULL;
        libusb_exit(d->ctx);
        d->ctx = NULL;
        return 1;
    }
    printf("claimed interface %d\n", d->iface);

    goodix_rx_reset(&d->rx);
    return 0;
}

void goodix_dev_set_abort_cb(goodix_dev_t *d, goodix_abort_cb_t cb) {
    if (d) d->abort_cb = cb;
}

void goodix_dev_close(goodix_dev_t *d) {
    if (d->h) {
        libusb_release_interface(d->h, d->iface);
        libusb_close(d->h);
        d->h = NULL;
    }
    if (d->ctx) {
        libusb_exit(d->ctx);
        d->ctx = NULL;
    }
    goodix_rx_free(&d->rx);
    free(d->otp);
    d->otp = NULL;
    d->otp_len = 0;
    free(d->reference);
    d->reference = NULL;
}

/* ------------------------------------------------------------------ */
/* transport                                                           */
/* ------------------------------------------------------------------ */

static int goodix_tx(goodix_dev_t *d, const unsigned char *msg, size_t msg_len) {
    size_t chunk_len = 0;
    unsigned char *chunked = goodix_tx_chunk(msg, msg_len, &chunk_len);
    if (!chunked) {
        printf("  out of memory building TX chunks\n");
        return -1;
    }

    int sent = 0;
    int r = libusb_bulk_transfer(d->h, d->ep_out, chunked, (int)chunk_len,
                                 &sent, GOODIX_TIMEOUT_SEND);
    free(chunked);

    if (r != 0) {
        printf("  bulk OUT failed: %s\n", libusb_error_name(r));
        return -1;
    }
    return 0;
}

int goodix_recv_msg_ex(goodix_dev_t *d, int timeout_ms, int overall_ms) {
    goodix_rx_reset(&d->rx);
    d->cat = d->cmd = 0;
    d->payload = NULL;
    d->payload_len = 0;

    unsigned char chunk[GOODIX_USB_CHUNK];
    int timeout = timeout_ms;
    int elapsed = 0;

    for (;;) {
        if (d->abort_cb && d->abort_cb())
            return -2;

        int got = 0;
        int r = libusb_bulk_transfer(d->h, d->ep_in, chunk, sizeof(chunk),
                                     &got, timeout);
        if (r != 0 && r != LIBUSB_ERROR_TIMEOUT) {
            printf("  bulk IN failed: %s\n", libusb_error_name(r));
            return -1;
        }

        /* A zero-length read is normal on a Full Speed bulk endpoint; the
         * sensor just has not started sending yet. Keep waiting. */
        if (got == 0) {
            if (d->abort_cb && d->abort_cb())
                return -2;
            if (overall_ms > 0) {
                elapsed += timeout;
                if (elapsed >= overall_ms) {
                    return -3; /* timeout */
                }
            }
            continue;
        }

        if (!goodix_rx_feed(&d->rx, chunk, (size_t)got)) {
            printf("  reassembly error\n");
            return -1;
        }

        if (goodix_rx_complete(&d->rx)) break;

        /* Once bytes are flowing the rest of the message should follow
         * promptly, so switch to the data timeout. */
        timeout = GOODIX_TIMEOUT_DATA;
    }

    if (!goodix_rx_parse(&d->rx, &d->cat, &d->cmd, &d->payload, &d->payload_len)) {
        printf("  could not parse reply\n");
        return -1;
    }
    return 0;
}

int goodix_recv_msg(goodix_dev_t *d, int timeout_ms) {
    return goodix_recv_msg_ex(d, timeout_ms, 0);
}

int goodix_send_cmd(goodix_dev_t *d, unsigned cat, unsigned cmd,
                    const unsigned char *payload, size_t payload_len,
                    int expect_data) {
    size_t msg_len = 0;
    unsigned char *msg = goodix_msg_build(cat, cmd, payload, payload_len, 1, &msg_len);
    if (!msg) return -1;

    unsigned char cmd_byte = msg[0];

    if (d->debug) dump_hex("sent", msg, msg_len, d->debug);

    int rc = goodix_tx(d, msg, msg_len);
    free(msg);
    if (rc != 0) return -1;

    /* ACK */
    if (goodix_recv_msg(d, GOODIX_TIMEOUT_ACK) != 0) return -1;

    if (d->cat != GOODIX_CAT_ACK || d->cmd != GOODIX_CMD_ACK ||
        d->payload_len < 2) {
        printf("  unexpected ACK: cat=0x%02x cmd=0x%02x len=%zu\n",
               d->cat, d->cmd, d->payload_len);
        return -1;
    }
    if (d->payload[0] != cmd_byte || (d->payload[1] & GOODIX_ACK_FLAG_VALID) == 0) {
        printf("  ACK rejected: ack_cmd=0x%02x (want 0x%02x) flags=0x%02x\n",
               d->payload[0], cmd_byte, d->payload[1]);
        return -1;
    }

    if (!expect_data) return 0;

    if (goodix_recv_msg(d, GOODIX_TIMEOUT_DATA) != 0) return -1;
    if (d->debug) dump_hex("reply", d->payload, d->payload_len, d->debug);
    return 0;
}

/* True when the last reply is exactly cat/cmd. */
static int goodix_reply_is(const goodix_dev_t *d, unsigned cat, unsigned cmd) {
    if (d->cat == cat && d->cmd == cmd) return 1;
    printf("  unexpected reply: cat=0x%02x cmd=0x%02x (want 0x%02x/0x%02x)\n",
           d->cat, d->cmd, cat, cmd);
    return 0;
}

/* ------------------------------------------------------------------ */
/* named commands used by the handshake                                */
/* ------------------------------------------------------------------ */

static int cmd_ping(goodix_dev_t *d) {
    static const unsigned char pl[2] = { 0x00, 0x00 };
    return goodix_send_cmd(d, 0x0, 0x0, pl, sizeof(pl), 0);
}

static int cmd_read_fw_version(goodix_dev_t *d) {
    static const unsigned char pl[2] = { 0x00, 0x00 };
    if (goodix_send_cmd(d, 0xA, GOODIX_CMD_FW_VERSION, pl, sizeof(pl), 1) != 0)
        return -1;
    if (!goodix_reply_is(d, 0xA, GOODIX_CMD_FW_VERSION)) return -1;

    size_t n = strnlen((const char *)d->payload, d->payload_len);
    if (n >= sizeof(d->fw_version)) n = sizeof(d->fw_version) - 1;
    memcpy(d->fw_version, d->payload, n);
    d->fw_version[n] = '\0';
    return 0;
}

static int cmd_reset(goodix_dev_t *d) {
    /* reset type 0, irq_status false: 0x01 | (20 << 8) */
    static const unsigned char pl[2] = { 0x01, 0x14 };
    return goodix_send_cmd(d, 0xA, GOODIX_CMD_RESET, pl, sizeof(pl), 0);
}

static int cmd_read_chip_id(goodix_dev_t *d) {
    static const unsigned char pl[5] = { 0x00, 0x00, 0x00, 0x04, 0x00 };
    if (goodix_send_cmd(d, GOODIX_CAT_REG, GOODIX_CMD_REG_READ, pl, sizeof(pl), 1) != 0)
        return -1;
    if (!goodix_reply_is(d, GOODIX_CAT_REG, GOODIX_CMD_REG_READ)) return -1;
    if (d->payload_len != 4) {
        printf("  chip ID reply is %zu bytes, expected 4\n", d->payload_len);
        return -1;
    }
    d->chip_id = goodix_decode_u32(d->payload);
    return 0;
}

static int cmd_read_otp(goodix_dev_t *d) {
    static const unsigned char pl[2] = { 0x00, 0x00 };
    if (goodix_send_cmd(d, 0xA, GOODIX_CMD_READ_OTP, pl, sizeof(pl), 1) != 0)
        return -1;
    if (!goodix_reply_is(d, 0xA, GOODIX_CMD_READ_OTP)) return -1;

    free(d->otp);
    d->otp = (unsigned char *)malloc(d->payload_len ? d->payload_len : 1);
    if (!d->otp) return -1;
    memcpy(d->otp, d->payload, d->payload_len);
    d->otp_len = d->payload_len;
    return 0;
}

/* Reads the stored PSK hash and returns it in *out / *out_len. The pointer
 * is into the RX buffer, so it is only valid until the next command. */
static int cmd_read_psk_hash(goodix_dev_t *d, const unsigned char **out,
                             size_t *out_len) {
    unsigned char pl[4];
    goodix_put_u32le(pl, GOODIX_PROD_PSK_HASH);

    if (goodix_send_cmd(d, GOODIX_CAT_PROD, GOODIX_CMD_PROD_READ, pl, sizeof(pl), 1) != 0)
        return -1;
    if (!goodix_reply_is(d, GOODIX_CAT_PROD, GOODIX_CMD_PROD_READ)) return -1;

    return goodix_prodread_parse(d->payload, d->payload_len,
                                 GOODIX_PROD_PSK_HASH, out, out_len) ? 0 : -1;
}

static int cmd_write_psk_white_box(goodix_dev_t *d) {
    size_t n = sizeof(goodix_psk_white_box);
    unsigned char *pl = (unsigned char *)malloc(8 + n);
    if (!pl) return -1;

    goodix_put_u32le(pl, GOODIX_PROD_PSK_WHITEBOX);
    goodix_put_u32le(pl + 4, (uint32_t)n);
    memcpy(pl + 8, goodix_psk_white_box, n);

    int rc = goodix_send_cmd(d, GOODIX_CAT_PROD, GOODIX_CMD_PROD_WRITE, pl, 8 + n, 1);
    free(pl);
    if (rc != 0) return -1;
    if (!goodix_reply_is(d, GOODIX_CAT_PROD, GOODIX_CMD_PROD_WRITE)) return -1;

    if (d->payload_len < 1 || d->payload[0] != 0) {
        printf("  PSK write failed, status %u\n",
               d->payload_len ? d->payload[0] : 0xFF);
        return -1;
    }
    return 0;
}

/* Sends an MCU envelope (ACK only); the sensor's answer arrives as a separate
 * message that the caller reads with goodix_recv_msg(). */
static int cmd_mcu_send(goodix_dev_t *d, uint32_t type,
                        const unsigned char *data, size_t data_len) {
    size_t env_len = 0;
    unsigned char *env = goodix_mcu_build(type, data, data_len, &env_len);
    if (!env) return -1;

    int rc = goodix_send_cmd(d, GOODIX_CAT_MCU_SEND, GOODIX_CMD_MCU_SEND,
                             env, env_len, 0);
    free(env);
    return rc;
}

/* Reads one MCU reply and checks its envelope type. */
static int recv_mcu(goodix_dev_t *d, uint32_t expected_type,
                    const unsigned char **data, size_t *data_len) {
    if (goodix_recv_msg(d, GOODIX_TIMEOUT_DATA) != 0) return -1;
    return goodix_mcu_parse(d->payload, d->payload_len, expected_type,
                            data, data_len) ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* bring-up and capture commands                                       */
/* ------------------------------------------------------------------ */

static int cmd_upload_config(goodix_dev_t *d, const unsigned char *config,
                             size_t len) {
    if (goodix_send_cmd(d, GOODIX_CAT_CONFIG, GOODIX_CMD_CONFIG,
                        config, len, 1) != 0)
        return -1;
    if (!goodix_reply_is(d, GOODIX_CAT_CONFIG, GOODIX_CMD_CONFIG)) return -1;

    if (d->payload_len < 1 || d->payload[0] != 1) {
        printf("  config upload rejected (flag %u)\n",
               d->payload_len ? d->payload[0] : 0xFF);
        return -1;
    }
    return 0;
}

/* Every FDT command carries an opcode, a constant 1, and the 24-byte base. */
static void build_fdt_payload(unsigned char op_code,
                              const unsigned char *fdt_base,
                              unsigned char *out) {
    out[0] = op_code;
    out[1] = 1;
    memcpy(out + 2, fdt_base, GOODIX_FDT_BASE_LEN);
}

/* Manual FDT reading. The reply is [irq(2)][touch_flag(2)][fdt_data(24)]. */
static int cmd_fdt_manual(goodix_dev_t *d, int tx_enable,
                          const unsigned char *fdt_base,
                          const unsigned char **out_payload,
                          size_t *out_len) {
    unsigned char pl[2 + GOODIX_FDT_BASE_LEN];
    build_fdt_payload(tx_enable ? 0x0D : 0x8D, fdt_base, pl);

    if (goodix_send_cmd(d, GOODIX_CAT_FDT, GOODIX_CMD_FDT_MANUAL,
                        pl, sizeof(pl), 1) != 0)
        return -1;
    if (!goodix_reply_is(d, GOODIX_CAT_FDT, GOODIX_CMD_FDT_MANUAL)) return -1;

    if (d->payload_len < 4 + GOODIX_FDT_BASE_LEN) {
        printf("  FDT reply too short: %zu\n", d->payload_len);
        return -1;
    }
    if (out_payload) *out_payload = d->payload;
    if (out_len) *out_len = d->payload_len;
    return 0;
}

/* Arms finger-down (0x0C) or finger-up (0x0E) detection. ACK only; the event
 * arrives later as its own message. */
static int cmd_fdt_setup(goodix_dev_t *d, unsigned cmd, unsigned char op_code,
                         const unsigned char *fdt_base) {
    unsigned char pl[2 + GOODIX_FDT_BASE_LEN];
    build_fdt_payload(op_code, fdt_base, pl);
    return goodix_send_cmd(d, GOODIX_CAT_FDT, cmd, pl, sizeof(pl), 0);
}

static int cmd_ec_control(goodix_dev_t *d, int on) {
    static const unsigned char pl_on[3]  = { 0x01, 0x01, 0x00 };
    static const unsigned char pl_off[3] = { 0x00, 0x00, 0x00 };

    if (goodix_send_cmd(d, 0xA, GOODIX_CMD_EC_CONTROL,
                        on ? pl_on : pl_off, 3, 1) != 0)
        return -1;
    if (!goodix_reply_is(d, 0xA, GOODIX_CMD_EC_CONTROL)) return -1;

    if (d->payload_len < 1 || d->payload[0] != 1) {
        printf("  EC power %s rejected\n", on ? "on" : "off");
        return -1;
    }
    return 0;
}

/* HV (high voltage) is on for real captures and off for the TX-off reference. */
#define GOODIX_HV_ON 6

static int cmd_request_image(goodix_dev_t *d, int tx_enable, int hv_enable,
                             int is_finger, uint16_t dac) {
    unsigned char pl[4];
    unsigned char op = tx_enable ? 0x01 : 0x81;
    if (is_finger) op |= 0x40;

    pl[0] = op;
    pl[1] = hv_enable ? GOODIX_HV_ON : 0x10;
    pl[2] = (unsigned char)(dac & 0xFF);
    pl[3] = (unsigned char)((dac >> 8) & 0xFF);

    return goodix_send_cmd(d, GOODIX_CAT_IMAGE, GOODIX_CMD_IMAGE,
                           pl, sizeof(pl), 1);
}

static int cmd_set_sleep(goodix_dev_t *d) {
    static const unsigned char pl[2] = { 0x01, 0x00 };
    return goodix_send_cmd(d, GOODIX_CAT_SLEEP, GOODIX_CMD_SLEEP,
                           pl, sizeof(pl), 0);
}

static int fetch_frame(goodix_dev_t *d, int tx_enable, int is_finger,
                       uint16_t dac, uint16_t **out_img,
                       unsigned char **out_dec, size_t *out_dec_len);

/* Captures a TX-off (dac_l) no-finger reference frame into d->reference.
 *
 * With TX off and dac_l, an empty sensor sits in the middle of the 12-bit ADC
 * range (~2000-2150, 0% clipped) and captures the fixed pixel-pattern offset
 * that matches live TX-on finger frames (measured RMS 5.8 LSB against Linux
 * ground truth on the same unit, corr ~+0.99 with live finger frames).
 *
 * By contrast, a TX-on (dac_h) frame with no finger naturally hard-clips at
 * 4095 (~95.8% clipped) because finger capacitance is what pulls the signal
 * down into the ADC range. */
static int capture_reference_txoff(goodix_dev_t *d,
                                   unsigned char **out_dec,
                                   size_t *out_dec_len) {
    uint16_t *img = NULL;
    if (fetch_frame(d, 0, 0, d->calib.dac_l, &img, out_dec, out_dec_len) != 0)
        return -1;

    double sum = 0.0;
    unsigned lo = 0xFFFF, hi = 0;
    for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
        unsigned v = img[i];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
        sum += v;
    }
    double clipped = goodix_image_clipped_fraction(img);
    printf("    reference (TX-off): min=%u max=%u mean=%.1f clipped=%.1f%%\n",
           lo, hi, sum / GOODIX_SENSOR_PIXELS, clipped * 100.0);
    if (clipped > 0.05) {
        printf("    warning: TX-off reference has %.1f%% clipped pixels "
               "(expected ~0%%)\n", clipped * 100.0);
    }

    free(d->reference);
    d->reference = img;
    return 0;
}

/* Requests a frame, decrypts it and unpacks the raw12 samples. Optionally also
 * hands back the decrypted payload so the packing can be inspected offline. */
static int fetch_frame(goodix_dev_t *d, int tx_enable, int is_finger,
                       uint16_t dac, uint16_t **out_img,
                       unsigned char **out_dec, size_t *out_dec_len) {
    if (cmd_request_image(d, tx_enable, 1, is_finger, dac) != 0) return -1;

    size_t dec_len = 0;
    unsigned char *dec = goodix_gtls_decrypt_frame(&d->gtls, d->payload,
                                                   d->payload_len, &dec_len);
    if (!dec) {
        printf("  frame decryption failed\n");
        return -1;
    }

    uint16_t *img = goodix_image_decode(dec, dec_len);
    if (!img) {
        free(dec);
        return -1;
    }

    /* out_img may be NULL when the caller only wants the decrypted payload. */
    if (out_img)
        *out_img = img;
    else
        free(img);

    if (out_dec) {
        *out_dec = dec;
        if (out_dec_len) *out_dec_len = dec_len;
    } else {
        free(dec);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* handshake                                                           */
/* ------------------------------------------------------------------ */

int goodix_handshake(goodix_dev_t *d, int allow_psk_write) {
    printf("\n--- open sequence ---\n");

    printf("  ping\n");
    if (cmd_ping(d) != 0) {
        printf("  ping failed -- trying USB reset recovery\n");
        libusb_release_interface(d->h, d->iface);
        int rr = libusb_reset_device(d->h);
        printf("  usb reset: %s\n", libusb_error_name(rr));
        usleep(500000);
        int rc = libusb_claim_interface(d->h, d->iface);
        for (int i = 0; rc != 0 && i < 5; i++) {
            usleep(200000);
            rc = libusb_claim_interface(d->h, d->iface);
        }
        if (rc != 0 || cmd_ping(d) != 0) {
            printf("  ping failed after reset\n");
            return -1;
        }
    }

    printf("  read firmware version\n");
    if (cmd_read_fw_version(d) != 0) {
        printf("  firmware version read failed\n");
        return -1;
    }
    printf("    firmware: \"%s\"\n", d->fw_version);

    printf("  reset sensor\n");
    if (cmd_reset(d) != 0) {
        printf("  reset failed\n");
        return -1;
    }

    printf("  read chip ID\n");
    if (cmd_read_chip_id(d) != 0) {
        printf("  chip ID read failed\n");
        return -1;
    }
    printf("    chip ID: 0x%08x\n", d->chip_id);

    printf("  read OTP\n");
    if (cmd_read_otp(d) != 0) {
        printf("  OTP read failed\n");
        return -1;
    }
    printf("    OTP: %zu bytes\n", d->otp_len);
    if (d->otp_len) dump_hex("otp", d->otp, d->otp_len, d->debug);

    /* --- PSK --- */
    printf("  read PSK hash\n");
    const unsigned char *hash = NULL;
    size_t hash_len = 0;
    if (cmd_read_psk_hash(d, &hash, &hash_len) != 0) {
        printf("  PSK hash read failed\n");
        return -1;
    }

    unsigned char want[32];
    goodix_sha256(goodix_psk_zero, GOODIX_PSK_LEN, want);

    int matches = (hash_len >= 32 && memcmp(hash, want, 32) == 0);
    if (matches) {
        printf("    stored PSK hash already matches the all-zero PSK\n");
    } else {
        printf("    stored PSK hash does NOT match the all-zero PSK\n");
        if (!allow_psk_write) {
            printf("    --no-psk-write given, stopping before production_write.\n"
                   "    This sensor holds a PSK other than the all-zero one, which\n"
                   "    usually means it was paired with Windows Hello. Writing the\n"
                   "    white box would reset it to all-zero and break that pairing.\n");
            return -1;
        }
        printf("    writing the PSK white box (production_write 0xB002)\n");
        if (cmd_write_psk_white_box(d) != 0) {
            printf("  PSK white-box write failed\n");
            return -1;
        }
        d->psk_written = 1;

        printf("  re-reading PSK hash to confirm\n");
        if (cmd_read_psk_hash(d, &hash, &hash_len) != 0) {
            printf("  PSK hash re-read failed\n");
            return -1;
        }
        if (hash_len < 32 || memcmp(hash, want, 32) != 0) {
            printf("  PSK hash still does not match after the write --\n"
                   "  the sensor was probably paired with Windows Hello and\n"
                   "  holds a PSK this driver cannot derive.\n");
            return -1;
        }
        printf("    PSK hash now matches\n");
    }

    /* --- GTLS --- */
    printf("\n--- GTLS handshake ---\n");

    goodix_gtls_init(&d->gtls, goodix_psk_zero);
    if (!goodix_random_bytes(d->gtls.client_random, 32)) {
        printf("  no randomness available\n");
        return -1;
    }
    d->gtls.state = 2;

    printf("  client hello (0xFF01): 32 random bytes\n");
    if (cmd_mcu_send(d, GOODIX_MCU_CLIENT_HELLO, d->gtls.client_random, 32) != 0) {
        printf("  client hello failed\n");
        return -1;
    }

    printf("  waiting for server identity (0xFF02)\n");
    const unsigned char *id_data = NULL;
    size_t id_len = 0;
    if (recv_mcu(d, GOODIX_MCU_SERVER_ID, &id_data, &id_len) != 0) {
        printf("  server identity not received\n");
        return -1;
    }
    if (id_len != 0x40) {
        printf("  server identity payload is %zu bytes, expected 64\n", id_len);
        return -1;
    }
    memcpy(d->gtls.server_random, id_data, 32);
    memcpy(d->gtls.server_identity, id_data + 32, 32);
    printf("    server random + identity received\n");

    printf("  deriving session keys\n");
    goodix_gtls_derive(&d->gtls);

    printf("  verifying the sensor's identity HMAC\n");
    if (!goodix_gtls_verify_identity(&d->gtls)) {
        printf("  IDENTITY MISMATCH -- the sensor does not hold the same PSK.\n"
               "  The all-zero PSK assumption is wrong for this unit.\n");
        return -1;
    }
    printf("    identity verified: the sensor holds the same PSK\n");

    printf("  sending our identity (0xFF03)\n");
    {
        unsigned char verify_data[36];
        memcpy(verify_data, d->gtls.client_identity, 32);
        memset(verify_data + 32, 0xEE, 4);
        if (cmd_mcu_send(d, GOODIX_MCU_CLIENT_VERIFY, verify_data,
                         sizeof(verify_data)) != 0) {
            printf("  identity send failed\n");
            return -1;
        }
    }
    d->gtls.state = 4;

    printf("  waiting for the handshake result (0xFF04)\n");
    const unsigned char *done = NULL;
    size_t done_len = 0;
    if (recv_mcu(d, GOODIX_MCU_SERVER_DONE, &done, &done_len) != 0) {
        printf("  handshake result not received\n");
        return -1;
    }
    if (done_len >= 4) {
        uint32_t result = goodix_get_u32le(done);
        if (result != 0) {
            printf("  sensor reported handshake failure: %u\n", result);
            return -1;
        }
    }

    d->gtls.hmac_client_counter = d->gtls.hmac_client_counter_init;
    d->gtls.hmac_server_counter = d->gtls.hmac_server_counter_init;
    d->gtls.state = 5;
    d->gtls_done = 1;

    printf("\n  GTLS handshake completed\n");
    printf("    session keys derived, counters armed\n");
    return 0;
}

int goodix_init_sensor(goodix_dev_t *d) {
    printf("\n--- sensor bring-up ---\n");

    if (!d->otp || d->otp_len < 32) {
        printf("  no usable OTP block (run the handshake first)\n");
        return -1;
    }

    if (goodix_otp_verify(d->otp, d->otp_len) != 0) {
        printf("  OTP hash verification failed\n");
        return -1;
    }
    printf("  OTP hash verified\n");

    goodix_otp_parse(d->otp, d->otp_len, &d->calib);
    printf("    tcode=0x%x delta_fdt=0x%x delta_down=0x%x delta_up=0x%x "
           "delta_img=0x%x delta_nav=0x%x\n",
           d->calib.tcode, d->calib.delta_fdt, d->calib.delta_down,
           d->calib.delta_up, d->calib.delta_img, d->calib.delta_nav);
    printf("    dac_h=0x%x dac_l=0x%x dac_delta=0x%x\n",
           d->calib.dac_h, d->calib.dac_l, d->calib.dac_delta);

    size_t cfg_len = 0;
    const uint8_t *stock = goodix_default_config(&cfg_len);
    uint8_t *cfg = (uint8_t *)malloc(cfg_len);
    if (!cfg) return -1;
    memcpy(cfg, stock, cfg_len);
    goodix_config_patch(cfg, cfg_len, &d->calib);

    printf("  uploading patched config (%zu bytes)\n", cfg_len);
    int rc = cmd_upload_config(d, cfg, cfg_len);
    free(cfg);
    if (rc != 0) {
        printf("  config upload failed\n");
        return -1;
    }
    printf("    config accepted\n");

    /* Establish a stable FDT baseline: read twice with TX on and require the
     * second to agree with the first. A drifting baseline means the sensor is
     * not settled and finger detection would be unreliable. */
    const unsigned char *pl = NULL;
    size_t pl_len = 0;
    unsigned char base[GOODIX_FDT_BASE_LEN];

    printf("  FDT TX-on baseline reading\n");
    if (cmd_fdt_manual(d, 1, d->calib.fdt_base_manual, &pl, &pl_len) != 0) {
        printf("  FDT manual read failed\n");
        return -1;
    }
    memcpy(base, pl + 4, GOODIX_FDT_BASE_LEN);

    int retries = 0;
    for (;;) {
        printf("  FDT TX-on confirmation reading\n");
        if (cmd_fdt_manual(d, 1, d->calib.fdt_base_manual, &pl, &pl_len) != 0) {
            printf("  FDT manual read failed\n");
            return -1;
        }
        if (goodix_fdt_base_valid(base, pl + 4, GOODIX_FDT_BASE_LEN,
                                  d->calib.delta_fdt))
            break;
        if (retries++ >= GOODIX_OPEN_FDT_MAX_RETRIES) {
            printf("  FDT baseline never stabilised\n");
            return -1;
        }
        printf("    baseline drifted, retrying\n");
        memcpy(base, pl + 4, GOODIX_FDT_BASE_LEN);
    }
    printf("    FDT baseline stable\n");

    goodix_fdt_base_generate(base, GOODIX_FDT_BASE_LEN, d->calib.fdt_base_down);
    memcpy(d->calib.fdt_base_up, d->calib.fdt_base_down, GOODIX_FDT_BASE_LEN);
    memcpy(d->calib.fdt_base_manual, d->calib.fdt_base_down, GOODIX_FDT_BASE_LEN);

    printf("  sleep\n");
    if (cmd_set_sleep(d) != 0) return -1;
    return 0;
}

/* Refreshes fdt_base_down from a fresh TX-on manual FDT reading (used after
 * finger lift settles or if a false FDT-down indicates baseline drift). */
static int refresh_fdt_down_base(goodix_dev_t *d) {
    const unsigned char *pl = NULL;
    size_t pl_len = 0;
    if (cmd_fdt_manual(d, 1, d->calib.fdt_base_manual, &pl, &pl_len) != 0)
        return -1;
    goodix_fdt_base_generate(pl + 4, GOODIX_FDT_BASE_LEN, d->calib.fdt_base_down);
    return 0;
}

/* Waits for the finger to lift off the sensor using FDT-up (0x0E) and updates
 * fdt_base_down from the post-lift baseline so the next press triggers cleanly. */
static int wait_finger_up(goodix_dev_t *d, int overall_ms) {
    if (cmd_fdt_setup(d, GOODIX_CMD_FDT_UP, 0x0E, d->calib.fdt_base_up) != 0)
        return -1;

    if (goodix_recv_msg_ex(d, GOODIX_TIMEOUT_DATA, overall_ms) != 0)
        return -1;

    if (d->cat != GOODIX_CAT_FDT || d->cmd != GOODIX_CMD_FDT_UP ||
        d->payload_len < 4 + GOODIX_FDT_BASE_LEN) {
        printf("  unexpected finger-up event: cat=0x%02x cmd=0x%02x len=%zu\n",
               d->cat, d->cmd, d->payload_len);
        return -1;
    }

    /* Update from the event first, then wait for the finger to move fully
     * clear and re-sample TX-on FDT so a trailing edge-triggered reading
     * cannot leave fdt_base_down shifted and cause immediate false triggers. */
    goodix_fdt_base_generate(d->payload + 4, GOODIX_FDT_BASE_LEN,
                             d->calib.fdt_base_down);
    usleep(350000);
    refresh_fdt_down_base(d);
    return 0;
}

int goodix_agent_wait_capture(goodix_dev_t *d, int overall_ms, int wait_up,
                              uint8_t **out_img8, double *out_clipped) {
    if (!d || !out_img8) return GOODIX_WAIT_ERROR;
    *out_img8 = NULL;
    if (out_clipped) *out_clipped = 1.0;

    /* Keep abort_cb disabled during short command/ACK exchanges so a mid-frame
     * abort never leaves an unread reply in the USB pipe; enable it only
     * while blocking for the FDT-down touch event. */
    goodix_abort_cb_t saved_cb = d->abort_cb;
    d->abort_cb = NULL;

    if (saved_cb && saved_cb()) {
        d->abort_cb = saved_cb;
        return GOODIX_WAIT_ABORTED;
    }
    if (cmd_ec_control(d, 1) != 0) {
        d->abort_cb = saved_cb;
        return GOODIX_WAIT_ERROR;
    }

    int rc = GOODIX_WAIT_ERROR;
    uint16_t *live = NULL;

    free(d->reference);
    d->reference = NULL;
    if (capture_reference_txoff(d, NULL, NULL) != 0)
        goto power_off;

    int false_triggers = 0;
    for (;;) {
        if (saved_cb && saved_cb()) {
            rc = GOODIX_WAIT_ABORTED;
            goto power_off;
        }

        if (cmd_fdt_setup(d, GOODIX_CMD_FDT_DOWN, 0x0C,
                          d->calib.fdt_base_down) != 0)
            goto power_off;

        d->abort_cb = saved_cb;
        int poll_chunk = saved_cb ? 150 : GOODIX_TIMEOUT_DATA;
        int rr = goodix_recv_msg_ex(d, poll_chunk, overall_ms);
        d->abort_cb = NULL;

        if (rr == -2) {
            rc = GOODIX_WAIT_ABORTED;
            goto power_off;
        }
        if (rr == -3) {
            rc = GOODIX_WAIT_TIMEOUT;
            goto power_off;
        }
        if (rr != 0)
            goto power_off;

        if (d->cat != GOODIX_CAT_FDT || d->cmd != GOODIX_CMD_FDT_DOWN ||
            d->payload_len < 4 + GOODIX_FDT_BASE_LEN)
            goto power_off;

        d->fdt_touch_flag = (uint16_t)(d->payload[2] |
                                       ((uint16_t)d->payload[3] << 8));
        memcpy(d->fdt_event, d->payload + 4, GOODIX_FDT_BASE_LEN);

        goodix_fdt_up_base_generate(d->fdt_event, d->fdt_touch_flag, &d->calib,
                                    d->calib.fdt_base_up);

        const unsigned char *pl = NULL;
        size_t pl_len = 0;
        if (cmd_fdt_manual(d, 0, d->calib.fdt_base_manual, &pl, &pl_len) != 0)
            goto power_off;

        if (goodix_fdt_base_valid(d->fdt_event, pl + 4, GOODIX_FDT_BASE_LEN,
                                  d->calib.delta_fdt)) {
            if (++false_triggers >= 16) {
                rc = GOODIX_WAIT_TIMEOUT;
                goto power_off;
            }
            usleep(100000);
            refresh_fdt_down_base(d);
            continue;
        }

        usleep((useconds_t)GOODIX_FINGER_SETTLE_MS * 1000);
        if (saved_cb && saved_cb()) {
            rc = GOODIX_WAIT_ABORTED;
            goto power_off;
        }

        free(live);
        live = NULL;
        if (fetch_frame(d, 1, 1, d->calib.dac_h, &live, NULL, NULL) != 0)
            goto power_off;

        double clipped = goodix_image_clipped_fraction(live);
        if (clipped > GOODIX_MAX_CLIPPED_FRACTION) {
            if (wait_up) wait_finger_up(d, 10000);
            rc = GOODIX_WAIT_TIMEOUT;
            goto power_off;
        }

        uint8_t *img8 = goodix_image_to_8bit(live, d->reference);
        if (!img8) goto power_off;

        *out_img8 = img8;
        if (out_clipped) *out_clipped = clipped;
        rc = GOODIX_WAIT_CAPTURED;

        if (wait_up) {
            if (wait_finger_up(d, 15000) != 0) {
                usleep(350000);
                refresh_fdt_down_base(d);
            }
        }
        break;
    }

power_off:
    free(live);
    cmd_set_sleep(d);
    cmd_ec_control(d, 0);
    d->abort_cb = saved_cb;
    return rc;
}

int goodix_agent_wait_lift(goodix_dev_t *d, int timeout_ms) {
    if (!d || !d->h) return -1;
    goodix_abort_cb_t saved_cb = d->abort_cb;
    d->abort_cb = NULL;
    if (cmd_ec_control(d, 1) != 0) {
        d->abort_cb = saved_cb;
        return -1;
    }

    int rc = 0;
    if (cmd_fdt_setup(d, GOODIX_CMD_FDT_UP, 0x0E, d->calib.fdt_base_up) == 0) {
        d->abort_cb = saved_cb;
        int rr = goodix_recv_msg_ex(d, saved_cb ? 200 : GOODIX_TIMEOUT_DATA, timeout_ms);
        d->abort_cb = NULL;
        if (rr == 0 && d->cat == GOODIX_CAT_FDT && d->cmd == GOODIX_CMD_FDT_UP &&
            d->payload_len >= 4 + GOODIX_FDT_BASE_LEN) {
            goodix_fdt_base_generate(d->payload + 4, GOODIX_FDT_BASE_LEN,
                                     d->calib.fdt_base_down);
            usleep(200000);
            refresh_fdt_down_base(d);
        } else if (rr == -2) {
            rc = GOODIX_WAIT_ABORTED;
        }
    }

    cmd_set_sleep(d);
    cmd_ec_control(d, 0);
    d->abort_cb = saved_cb;
    return rc;
}

int goodix_capture_frame(goodix_dev_t *d, int wait_up,
                         uint8_t **out_img8, double *out_clipped) {
    if (!d || !out_img8) return -1;
    *out_img8 = NULL;
    if (out_clipped) *out_clipped = 1.0;

    if (cmd_ec_control(d, 1) != 0) return -1;

    int rc = -1;
    uint16_t *live = NULL;

    free(d->reference);
    d->reference = NULL;
    if (capture_reference_txoff(d, NULL, NULL) != 0) {
        printf("  TX-off reference capture failed\n");
        goto power_off;
    }

    int finger = 0;
    double clipped = 1.0;
    int false_triggers = 0;
    int partial_attempts = 0;

    while (partial_attempts < GOODIX_FINGER_WAIT_ATTEMPTS && false_triggers < 16) {
        if (cmd_fdt_setup(d, GOODIX_CMD_FDT_DOWN, 0x0C,
                          d->calib.fdt_base_down) != 0) {
            printf("  FDT down setup failed\n");
            goto power_off;
        }

        if (goodix_recv_msg_ex(d, GOODIX_TIMEOUT_DATA, GOODIX_FINGER_WAIT_MS) != 0) {
            printf("  timed out waiting for finger\n");
            break;
        }
        if (d->cat != GOODIX_CAT_FDT || d->cmd != GOODIX_CMD_FDT_DOWN ||
            d->payload_len < 4 + GOODIX_FDT_BASE_LEN) {
            printf("  unexpected event: cat=0x%02x cmd=0x%02x len=%zu\n",
                   d->cat, d->cmd, d->payload_len);
            goto power_off;
        }

        d->fdt_touch_flag = (uint16_t)(d->payload[2] |
                                       ((uint16_t)d->payload[3] << 8));
        memcpy(d->fdt_event, d->payload + 4, GOODIX_FDT_BASE_LEN);

        goodix_fdt_up_base_generate(d->fdt_event, d->fdt_touch_flag, &d->calib,
                                    d->calib.fdt_base_up);

        const unsigned char *pl = NULL;
        size_t pl_len = 0;
        if (cmd_fdt_manual(d, 0, d->calib.fdt_base_manual, &pl, &pl_len) != 0) {
            printf("  FDT validation read failed\n");
            goto power_off;
        }

        if (goodix_fdt_base_valid(d->fdt_event, pl + 4, GOODIX_FDT_BASE_LEN,
                                  d->calib.delta_fdt)) {
            false_triggers++;
            printf("    baseline drift (false FDT down #%d), refreshing baseline\n",
                   false_triggers);
            usleep(100000);
            refresh_fdt_down_base(d);
            continue;
        }

        usleep((useconds_t)GOODIX_FINGER_SETTLE_MS * 1000);

        free(live);
        live = NULL;
        if (fetch_frame(d, 1, 1, d->calib.dac_h, &live, NULL, NULL) != 0) {
            printf("  live frame capture failed\n");
            goto power_off;
        }

        clipped = goodix_image_clipped_fraction(live);
        if (clipped > GOODIX_MAX_CLIPPED_FRACTION) {
            partial_attempts++;
            printf("    partial contact (%.1f%% clipped > %.0f%%) -- lift and try again\n",
                   clipped * 100.0, GOODIX_MAX_CLIPPED_FRACTION * 100.0);
            wait_finger_up(d, 15000);
            continue;
        }

        finger = 1;
        break;
    }

    if (!finger) {
        printf("  no valid finger capture (false_triggers=%d, partial=%d)\n",
               false_triggers, partial_attempts);
        goto power_off;
    }

    uint8_t *img8 = goodix_image_to_8bit(live, d->reference);
    if (!img8) goto power_off;

    *out_img8 = img8;
    if (out_clipped) *out_clipped = clipped;
    rc = 0;

    if (wait_up) {
        printf("    lift finger...\n");
        if (wait_finger_up(d, 15000) != 0) {
            printf("    (finger-up wait timed out, refreshing baseline)\n");
            usleep(350000);
            refresh_fdt_down_base(d);
        }
    }

power_off:
    free(live);
    cmd_set_sleep(d);
    cmd_ec_control(d, 0);
    return rc;
}

int goodix_capture(goodix_dev_t *d, const char *pgm_path) {
    printf("\n--- capture ---\n");

    printf("  EC power on\n");
    if (cmd_ec_control(d, 1) != 0) return -1;

    int rc = -1;
    uint16_t *live = NULL;

    printf("  TX-off no-finger reference frame\n");
    free(d->reference);
    d->reference = NULL;
    if (capture_reference_txoff(d, NULL, NULL) != 0) {
        goto power_off;
    }

    int finger = 0;
    double clipped = 0.0;
    for (int attempt = 0; attempt < GOODIX_FINGER_WAIT_ATTEMPTS; attempt++) {
        printf("  arming finger-down detection -- place a finger on the sensor\n");
        if (cmd_fdt_setup(d, GOODIX_CMD_FDT_DOWN, 0x0C,
                          d->calib.fdt_base_down) != 0)
            goto power_off;

        if (goodix_recv_msg_ex(d, GOODIX_TIMEOUT_DATA, GOODIX_FINGER_WAIT_MS) != 0) {
            printf("  no finger-down event\n");
            /* Fall through rather than returning: the reference frame is
             * already in hand and is worth writing out for inspection. */
            break;
        }
        if (d->cat != GOODIX_CAT_FDT || d->cmd != GOODIX_CMD_FDT_DOWN ||
            d->payload_len < 4 + GOODIX_FDT_BASE_LEN) {
            printf("  unexpected event: cat=0x%02x cmd=0x%02x len=%zu\n",
                   d->cat, d->cmd, d->payload_len);
            goto power_off;
        }

        d->fdt_touch_flag = (uint16_t)(d->payload[2] |
                                       ((uint16_t)d->payload[3] << 8));
        memcpy(d->fdt_event, d->payload + 4, GOODIX_FDT_BASE_LEN);

        int regions = 0;
        for (int b = 0; b < 12; b++)
            if (d->fdt_touch_flag & (1u << b)) regions++;
        printf("    FDT down event, touch_flag=0x%04x (%d/12 regions)\n",
               d->fdt_touch_flag, regions);

        goodix_fdt_up_base_generate(d->fdt_event, d->fdt_touch_flag, &d->calib,
                                    d->calib.fdt_base_up);

        /* If an immediate manual reading still matches the event, the
         * interrupt was baseline drift rather than a real touch. */
        const unsigned char *pl = NULL;
        size_t pl_len = 0;
        if (cmd_fdt_manual(d, 0, d->calib.fdt_base_manual, &pl, &pl_len) != 0)
            goto power_off;

        if (goodix_fdt_base_valid(d->fdt_event, pl + 4, GOODIX_FDT_BASE_LEN,
                                  d->calib.delta_fdt)) {
            printf("    false finger-down (baseline noise), retrying\n");
            continue;
        }

        printf("    finger detected\n");

        /* Let the finger flatten out before capturing. */
        printf("    settling %d ms\n", GOODIX_FINGER_SETTLE_MS);
        usleep((useconds_t)GOODIX_FINGER_SETTLE_MS * 1000);

        printf("  live TX-on frame\n");
        free(live);
        live = NULL;
        if (fetch_frame(d, 1, 1, d->calib.dac_h, &live, NULL, NULL) != 0)
            goto power_off;

        double live_mean = 0.0, ref_mean = 0.0;
        for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
            live_mean += live[i];
            ref_mean += d->reference[i];
        }
        live_mean /= GOODIX_SENSOR_PIXELS;
        ref_mean /= GOODIX_SENSOR_PIXELS;

        unsigned lo = 0xFFFF, hi = 0;
        for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
            unsigned v = live[i];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
        }
        double delta = live_mean - ref_mean;
        clipped = goodix_image_clipped_fraction(live);

        printf("    raw12: min=%u max=%u mean=%.0f (reference %.0f, delta %+.0f)\n",
               lo, hi, live_mean, ref_mean, delta);
        printf("    clipped=%.1f%%  fdt_regions=%d/12\n",
               clipped * 100.0, regions);

        /* Reject partial-contact frames (non-contact pixels clip at 4095) and
         * re-arm rather than storing a weak frame. */
        if (clipped > GOODIX_MAX_CLIPPED_FRACTION) {
            printf("    below quality gate (clipped %.1f%% > %.0f%%) -- re-arming\n",
                   clipped * 100.0, GOODIX_MAX_CLIPPED_FRACTION * 100.0);
            continue;
        }

        printf("    quality gate passed\n");
        finger = 1;
        break;
    }

    if (!finger) {
        printf("  never got a good finger-down\n");
        /* Write the reference frame out for inspection even on timeout. */
        if (d->reference && pgm_path) {
            char ref_path[512];
            snprintf(ref_path, sizeof(ref_path), "%s.reference.pgm", pgm_path);
            uint8_t *ref8 = goodix_image_to_8bit(d->reference, NULL);
            if (ref8) {
                if (goodix_image_write_pgm(ref_path, ref8) == 0)
                    printf("    wrote reference frame to %s for inspection\n",
                           ref_path);
                free(ref8);
            }
        }
        goto power_off;
    }

    if (pgm_path) {
        char rpath[512];
        snprintf(rpath, sizeof(rpath), "%s.raw12", pgm_path);
        FILE *rf = fopen(rpath, "wb");
        if (rf) {
            for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
                unsigned char b[2];
                b[0] = (unsigned char)(live[i] & 0xFF);
                b[1] = (unsigned char)((live[i] >> 8) & 0xFF);
                fwrite(b, 1, 2, rf);
            }
            fclose(rf);
            printf("    wrote raw12 samples to %s\n", rpath);
        }

        snprintf(rpath, sizeof(rpath), "%s.ref.raw12", pgm_path);
        rf = fopen(rpath, "wb");
        if (rf) {
            for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
                unsigned char b[2];
                b[0] = (unsigned char)(d->reference[i] & 0xFF);
                b[1] = (unsigned char)((d->reference[i] >> 8) & 0xFF);
                fwrite(b, 1, 2, rf);
            }
            fclose(rf);
            printf("    wrote reference raw12 to %s\n", rpath);
        }
    }

    uint8_t *img8 = goodix_image_to_8bit(live, d->reference);
    if (!img8) {
        printf("  preprocessing failed\n");
        goto power_off;
    }

    rc = 0;
    if (pgm_path) {
        if (goodix_image_write_pgm(pgm_path, img8) == 0)
            printf("    wrote %s (%dx%d)\n", pgm_path,
                   GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT);
        else
            rc = -1;
    }
    free(img8);

power_off:
    free(live);
    printf("  sleep\n");
    cmd_set_sleep(d);
    printf("  EC power off\n");
    cmd_ec_control(d, 0);
    return rc;
}

/* Polls manual FDT readings and prints them, so a finger can be placed while
 * watching whether the sensor sees it at all. This separates "the sensor does
 * not see the finger" from "the sensor sees it but the finger-down event never
 * arrives" -- the two look identical from a timeout. Returns 0 on success. */
int goodix_fdt_poll(goodix_dev_t *d, int seconds) {
    printf("\n--- FDT poll for %d s ---\n", seconds);
    printf("Place a finger on the sensor partway through and watch the values.\n");

    if (cmd_ec_control(d, 1) != 0) return -1;

    unsigned char first[GOODIX_FDT_BASE_LEN];
    int have_first = 0;
    int changed = 0;

    for (int t = 0; t < seconds * 2; t++) {
        const unsigned char *pl = NULL;
        size_t pl_len = 0;
        if (cmd_fdt_manual(d, 0, d->calib.fdt_base_manual, &pl, &pl_len) != 0) {
            printf("  FDT read failed\n");
            return -1;
        }
        const unsigned char *fdt = pl + 4;

        if (!have_first) {
            memcpy(first, fdt, GOODIX_FDT_BASE_LEN);
            have_first = 1;
        }

        /* Print the 12 readings as (value >> 1), which is how the thresholds
         * compare them, plus the max deviation from the first reading. */
        int max_dev = 0;
        printf("  t=%4.1fs ", t * 0.5);
        for (int i = 0; i < 12; i++) {
            int v = (int)((uint16_t)(fdt[i * 2] | ((uint16_t)fdt[i * 2 + 1] << 8)) >> 1);
            int f = (int)((uint16_t)(first[i * 2] | ((uint16_t)first[i * 2 + 1] << 8)) >> 1);
            printf("%5d", v);
            int dev = v > f ? v - f : f - v;
            if (dev > max_dev) max_dev = dev;
        }
        printf("   max_dev=%d%s\n", max_dev,
               max_dev > (int)d->calib.delta_fdt ? "  <-- over delta_fdt" : "");
        if (max_dev > (int)d->calib.delta_fdt) changed = 1;

        usleep(500000);
    }

    printf("\n  delta_fdt threshold = %d; readings %s\n", d->calib.delta_fdt,
           changed ? "EXCEEDED it at least once (sensor saw something)"
                   : "never exceeded it (sensor saw nothing)");

    cmd_set_sleep(d);
    cmd_ec_control(d, 0);
    return 0;
}

/* Arms finger-down detection and watches both candidate event paths at once:
 * bulk IN on interface 1 (what the reference driver reads) and the interrupt
 * IN endpoint on interface 0 (which this backend never reads, and which macOS
 * may be leaving to Apple's CDC stack). Prints whatever arrives on either.
 * Returns 0 on success. */
int goodix_event_watch(goodix_dev_t *d, int seconds) {
    printf("\n--- event watch for %d s ---\n", seconds);
    printf("Place a finger on the sensor partway through.\n");

    int claimed0 = 0;
    int r = libusb_claim_interface(d->h, 0);
    if (r == 0) {
        claimed0 = 1;
        printf("  claimed interface 0 for the interrupt endpoint\n");
    } else {
        printf("  could not claim interface 0: %s (interrupt path untested)\n",
               libusb_error_name(r));
    }

    if (cmd_ec_control(d, 1) != 0) { if (claimed0) libusb_release_interface(d->h, 0); return -1; }

    printf("  arming finger-down detection\n");
    if (cmd_fdt_setup(d, GOODIX_CMD_FDT_DOWN, 0x0C, d->calib.fdt_base_down) != 0) {
        if (claimed0) libusb_release_interface(d->h, 0);
        return -1;
    }

    int bulk_hits = 0, intr_hits = 0;

    for (int t = 0; t < seconds * 2; t++) {
        unsigned char buf[512];
        int got = 0;

        int rb = libusb_bulk_transfer(d->h, d->ep_in, buf, sizeof(buf),
                                      &got, 250);
        if (rb == 0 && got > 0) {
            bulk_hits++;
            printf("  t=%4.1fs BULK IN 0x%02x: %d bytes:", t * 0.5, d->ep_in, got);
            for (int i = 0; i < got && i < 48; i++) printf(" %02x", buf[i]);
            printf("%s\n", got > 48 ? " ..." : "");
        }

        if (claimed0) {
            got = 0;
            int ri = libusb_interrupt_transfer(d->h, 0x82, buf, sizeof(buf),
                                               &got, 250);
            if (ri == 0 && got > 0) {
                intr_hits++;
                printf("  t=%4.1fs INTERRUPT IN 0x82: %d bytes:", t * 0.5, got);
                for (int i = 0; i < got && i < 48; i++) printf(" %02x", buf[i]);
                printf("%s\n", got > 48 ? " ..." : "");
            } else if (ri != 0 && ri != LIBUSB_ERROR_TIMEOUT) {
                printf("  t=%4.1fs interrupt read: %s\n", t * 0.5,
                       libusb_error_name(ri));
            }
        }
    }

    printf("\n  bulk events=%d  interrupt events=%d\n", bulk_hits, intr_hits);

    cmd_set_sleep(d);
    cmd_ec_control(d, 0);
    if (claimed0) libusb_release_interface(d->h, 0);
    return 0;
}

/* Captures a series of live TX-on frames on a timer, each preprocessed against
 * one TX-off reference taken up front, and writes each as <prefix>_N.pgm.
 *
 * This deliberately does not wait for the finger-down FDT event: it just asks
 * for frames on a schedule, so a finger placed at any point during the run is
 * caught by at least one of them. That sidesteps both the unverified event
 * path and any need to coordinate timing precisely. Returns 0 on success. */
int goodix_capture_series(goodix_dev_t *d, const char *prefix, int count,
                          int interval_ms) {
    printf("\n--- live frame series: %d frames, %d ms apart ---\n",
           count, interval_ms);

    if (cmd_ec_control(d, 1) != 0) return -1;

    /* Reference first, while the sensor is empty, using TX-off (dac_l). */
    printf("  TX-off no-finger reference frame\n");
    free(d->reference);
    d->reference = NULL;
    unsigned char *refdec = NULL;
    size_t refdec_len = 0;
    if (capture_reference_txoff(d, &refdec, &refdec_len) != 0) {
        printf("  powering the sensor off after the failure\n");
        cmd_set_sleep(d);
        cmd_ec_control(d, 0);
        return -1;
    }

    if (prefix) {
        char rpath[512];
        snprintf(rpath, sizeof(rpath), "%s_ref.raw12", prefix);
        FILE *rf = fopen(rpath, "wb");
        if (rf) {
            for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
                unsigned char b[2];
                b[0] = (unsigned char)(d->reference[p] & 0xFF);
                b[1] = (unsigned char)((d->reference[p] >> 8) & 0xFF);
                fwrite(b, 1, 2, rf);
            }
            fclose(rf);
        }
    }

    if (prefix && refdec) {
        char rpath[512];
        snprintf(rpath, sizeof(rpath), "%s_ref.dec", prefix);
        FILE *rf = fopen(rpath, "wb");
        if (rf) {
            fwrite(refdec, 1, refdec_len, rf);
            fclose(rf);
        }
    }
    free(refdec);

    printf("\n  >>> Place a finger on the sensor NOW and keep it there. <<<\n\n");

    for (int i = 0; i < count; i++) {
        usleep((useconds_t)interval_ms * 1000);

        uint16_t *live = NULL;
        unsigned char *dec = NULL;
        size_t dec_len = 0;
        if (fetch_frame(d, 1, 1, d->calib.dac_h, &live, &dec, &dec_len) != 0) {
            printf("  frame %d: capture failed\n", i);
            continue;
        }

        /* Dump the decrypted payload so alternative decodes can be tried
         * offline without re-capturing. */
        if (prefix && dec) {
            char dpath[512];
            snprintf(dpath, sizeof(dpath), "%s_%d.dec", prefix, i);
            FILE *df = fopen(dpath, "wb");
            if (df) {
                fwrite(dec, 1, dec_len, df);
                fclose(df);
            }
        }
        free(dec);

        unsigned lo = 0xFFFF, hi = 0;
        double sum = 0.0;
        for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
            unsigned v = live[p];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            sum += v;
        }
        double clipped = goodix_image_clipped_fraction(live);

        printf("  frame %d: raw12 min=%u max=%u mean=%.0f clipped=%.1f%%",
               i, lo, hi, sum / GOODIX_SENSOR_PIXELS, clipped * 100.0);

        /* Dump the raw12 samples so the packing, raster order and the
         * full-scale spike can be analysed offline. */
        if (prefix) {
            char rpath[512];
            snprintf(rpath, sizeof(rpath), "%s_%d.raw12", prefix, i);
            FILE *rf = fopen(rpath, "wb");
            if (rf) {
                for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
                    unsigned char b[2];
                    b[0] = (unsigned char)(live[p] & 0xFF);
                    b[1] = (unsigned char)((live[p] >> 8) & 0xFF);
                    fwrite(b, 1, 2, rf);
                }
                fclose(rf);
            }
        }

        uint8_t *img8 = goodix_image_to_8bit(live, d->reference);
        free(live);

        if (img8) {
            char path[512];
            snprintf(path, sizeof(path), "%s_%d.pgm", prefix, i);
            if (goodix_image_write_pgm(path, img8) == 0)
                printf("  -> %s", path);
            free(img8);
        }
        printf("\n");
    }

    printf("  sleep\n");
    cmd_set_sleep(d);
    printf("  EC power off\n");
    cmd_ec_control(d, 0);
    return 0;
}

/* Arms finger-down detection and watches both candidate event paths, then
 * captures a live frame at the end to PROVE a finger was on the sensor during
 * the watch.
 *
 * This is the decisive test for the event path. An earlier version of this
 * watch reported no events, but no finger had been on the sensor either, so it
 * proved nothing. Here the sensor is armed before the finger goes down (the
 * event is edge-triggered, so a finger already present would never fire it),
 * and the closing live frame settles whether a finger was really there:
 * a finger frame reads clearly higher than the TX-off reference and clips at
 * ADC full scale.
 *
 * Returns 0 on success. */
int goodix_fdt_event_test(goodix_dev_t *d, int seconds) {
    printf("\n--- FDT event test for %d s ---\n", seconds);

    int claimed0 = 0;
    int r = libusb_claim_interface(d->h, 0);
    if (r == 0) {
        claimed0 = 1;
        printf("  claimed interface 0 (interrupt endpoint 0x82)\n");
    } else {
        printf("  could not claim interface 0: %s (interrupt path untested)\n",
               libusb_error_name(r));
    }

    if (cmd_ec_control(d, 1) != 0) {
        if (claimed0) libusb_release_interface(d->h, 0);
        return -1;
    }

    /* Baseline with the sensor empty, so the closing frame can be compared. */
    printf("  TX-off no-finger reference frame\n");
    free(d->reference);
    d->reference = NULL;
    if (fetch_frame(d, 0, 0, d->calib.dac_l, &d->reference, NULL, NULL) != 0) {
        if (claimed0) libusb_release_interface(d->h, 0);
        return -1;
    }
    printf("    reference captured\n");

    /* Arm BEFORE the finger goes down: the event is edge-triggered. */
    printf("  arming finger-down detection (fdt_base_down)\n");
    if (cmd_fdt_setup(d, GOODIX_CMD_FDT_DOWN, 0x0C, d->calib.fdt_base_down) != 0) {
        if (claimed0) libusb_release_interface(d->h, 0);
        return -1;
    }

    printf("\n  >>> Place a finger on the sensor NOW and hold it. <<<\n\n");

    int bulk_events = 0, intr_events = 0;

    for (int t = 0; t < seconds * 2; t++) {
        unsigned char buf[512];
        int got = 0;

        int rb = libusb_bulk_transfer(d->h, d->ep_in, buf, sizeof(buf),
                                      &got, 250);
        if (rb == 0 && got > 0) {
            bulk_events++;
            printf("  t=%4.1fs BULK IN 0x%02x: %d bytes:", t * 0.5, d->ep_in, got);
            for (int i = 0; i < got && i < 32; i++) printf(" %02x", buf[i]);
            printf("%s\n", got > 32 ? " ..." : "");
            if (got >= 4) {
                printf("           cmd_byte=0x%02x (cat=0x%02x cmd=0x%02x)\n",
                       buf[0], buf[0] >> 4, (buf[0] & 0x0F) >> 1);
            }
        }

        if (claimed0) {
            got = 0;
            int ri = libusb_interrupt_transfer(d->h, 0x82, buf, sizeof(buf),
                                               &got, 250);
            if (ri == 0 && got > 0) {
                intr_events++;
                printf("  t=%4.1fs INTERRUPT IN 0x82: %d bytes:", t * 0.5, got);
                for (int i = 0; i < got && i < 32; i++) printf(" %02x", buf[i]);
                printf("%s\n", got > 32 ? " ..." : "");
            }
        }
    }

    /* Prove a finger was actually present while we were watching. */
    printf("\n  confirming finger presence with a live frame\n");
    uint16_t *live = NULL;
    int finger_present = 0;
    if (fetch_frame(d, 1, 1, d->calib.dac_h, &live, NULL, NULL) == 0) {
        double ref_mean = 0.0, live_mean = 0.0;
        for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
            ref_mean += d->reference[i];
            live_mean += live[i];
        }
        ref_mean /= GOODIX_SENSOR_PIXELS;
        live_mean /= GOODIX_SENSOR_PIXELS;

        double clipped = goodix_image_clipped_fraction(live);
        printf("    reference mean=%.0f  live mean=%.0f  clipped=%.1f%%\n",
               ref_mean, live_mean, clipped * 100.0);

        /* A finger frame reads clearly above the reference and clips; an
         * empty sensor looks like the reference. */
        finger_present = (live_mean - ref_mean > 200.0) || (clipped > 0.005);
        printf("    finger present during the watch: %s\n",
               finger_present ? "YES" : "NO -- the event path was not exercised");
        free(live);
    } else {
        printf("    could not capture the confirmation frame\n");
    }

    printf("\n  bulk events=%d  interrupt events=%d\n",
           bulk_events, intr_events);

    if (bulk_events || intr_events)
        printf("  the finger-down event path WORKS\n");
    else if (finger_present)
        printf("  a finger was present but NO event arrived on either endpoint\n"
               "  -- the event path is broken, or it needs different arming\n");
    else
        printf("  inconclusive: no finger was on the sensor\n");

    cmd_set_sleep(d);
    cmd_ec_control(d, 0);
    if (claimed0) libusb_release_interface(d->h, 0);
    return 0;
}

/* Captures a series of TX-off no-finger frames on a timer and dumps each, so
 * baseline drift can be measured offline.
 *
 * This needs no finger, which is the point: it isolates whether a single
 * reference taken before the finger lands is still a valid baseline by the
 * time a live frame is captured. Earlier runs showed the sensor's baseline
 * changing between captures -- a TX-on no-finger frame taken right after
 * power-on read 2887, while no-finger frames 30 s later read ~2300 -- so this
 * quantifies that.
 *
 * Returns 0 on success. */
int goodix_drift_series(goodix_dev_t *d, const char *prefix, int count,
                        int interval_ms, int tx_enable) {
    printf("\n--- baseline drift series (%s): %d frames, %d ms apart ---\n",
           tx_enable ? "TX on" : "TX off", count, interval_ms);
    printf("Keep the sensor EMPTY for the whole run.\n");

    if (cmd_ec_control(d, 1) != 0) return -1;

    for (int i = 0; i < count; i++) {
        usleep((useconds_t)interval_ms * 1000);

        uint16_t *img = NULL;
        if (fetch_frame(d, tx_enable, 0,
                        tx_enable ? d->calib.dac_h : d->calib.dac_l,
                        &img, NULL, NULL) != 0) {
            printf("  frame %d: capture failed\n", i);
            continue;
        }

        double sum = 0.0;
        unsigned lo = 0xFFFF, hi = 0;
        for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
            unsigned v = img[p];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            sum += v;
        }
        double clipped = goodix_image_clipped_fraction(img);

        printf("  frame %d: raw12 min=%u max=%u mean=%.0f clipped=%.1f%%",
               i, lo, hi, sum / GOODIX_SENSOR_PIXELS, clipped * 100.0);

        if (prefix) {
            char path[512];
            snprintf(path, sizeof(path), "%s_%d.raw12", prefix, i);
            FILE *f = fopen(path, "wb");
            if (f) {
                for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
                    unsigned char b[2];
                    b[0] = (unsigned char)(img[p] & 0xFF);
                    b[1] = (unsigned char)((img[p] >> 8) & 0xFF);
                    fwrite(b, 1, 2, f);
                }
                fclose(f);
                printf("  -> %s", path);
            }
        }
        printf("\n");
        free(img);
    }

    printf("  sleep\n");
    cmd_set_sleep(d);
    printf("  EC power off\n");
    cmd_ec_control(d, 0);
    return 0;
}

/* Counts down in place, so a person watching the terminal can time their
 * action. Rings the terminal bell on each second so it is noticeable. */
static void countdown(const char *msg, int seconds) {
    for (int s = seconds; s > 0; s--) {
        printf("\r%s %2d ", msg, s);
        fflush(stdout);
        printf("\a");
        fflush(stdout);
        sleep(1);
    }
    printf("\r%s    \n", msg);
}

/* Guided capture: the sensor's settle time is unpredictable and the reference
 * must be taken with no finger on it, so this prints explicit cues with
 * countdowns. Run it in a terminal you can watch.
 *
 * Phases: hands off while the reference settles, then a countdown to place a
 * finger, then hold still while frames are captured. */
int goodix_guided_capture(goodix_dev_t *d, const char *prefix, int count,
                          int interval_ms) {
    printf("\n================ GUIDED CAPTURE ================\n");
    printf("Watch this screen. You will be told when to touch the sensor.\n");

    printf("\n[1/4] powering the sensor on\n");
    if (cmd_ec_control(d, 1) != 0) return -1;

    printf("\n[2/4] >>> HANDS OFF THE SENSOR <<<\n");
    printf("      Capturing the TX-off reference. Do not touch it yet.\n");
    free(d->reference);
    d->reference = NULL;
    if (capture_reference_txoff(d, NULL, NULL) != 0) {
        printf("      powering the sensor off after the failure\n");
        cmd_set_sleep(d);
        cmd_ec_control(d, 0);
        return -1;
    }
    printf("      reference ready\n");

    if (prefix) {
        char rpath[512];
        snprintf(rpath, sizeof(rpath), "%s_ref.raw12", prefix);
        FILE *rf = fopen(rpath, "wb");
        if (rf) {
            for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
                unsigned char b[2];
                b[0] = (unsigned char)(d->reference[p] & 0xFF);
                b[1] = (unsigned char)((d->reference[p] >> 8) & 0xFF);
                fwrite(b, 1, 2, rf);
            }
            fclose(rf);
        }
    }

    printf("\n[3/4] >>> PLACE YOUR FINGER ON THE SENSOR <<<\n");
    countdown("      place finger in", 5);

    printf("\n[4/4] >>> HOLD STILL <<<\n");
    for (int i = 0; i < count; i++) {
        if (interval_ms >= 1000)
            countdown("      capturing in", interval_ms / 1000);
        else if (interval_ms > 0)
            usleep((useconds_t)interval_ms * 1000);

        uint16_t *live = NULL;
        if (fetch_frame(d, 1, 1, d->calib.dac_h, &live, NULL, NULL) != 0) {
            printf("      frame %d: capture failed\n", i);
            continue;
        }

        double sum = 0.0;
        unsigned lo = 0xFFFF, hi = 0;
        for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
            unsigned v = live[p];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            sum += v;
        }
        double clipped = goodix_image_clipped_fraction(live);
        printf("      frame %d: min=%u max=%u mean=%.0f clipped=%.1f%%\n",
               i, lo, hi, sum / GOODIX_SENSOR_PIXELS, clipped * 100.0);

        if (prefix) {
            char path[512];
            snprintf(path, sizeof(path), "%s_%d.raw12", prefix, i);
            FILE *f = fopen(path, "wb");
            if (f) {
                for (int p = 0; p < GOODIX_SENSOR_PIXELS; p++) {
                    unsigned char b[2];
                    b[0] = (unsigned char)(live[p] & 0xFF);
                    b[1] = (unsigned char)((live[p] >> 8) & 0xFF);
                    fwrite(b, 1, 2, f);
                }
                fclose(f);
            }
            uint8_t *img8 = goodix_image_to_8bit(live, d->reference);
            if (img8) {
                snprintf(path, sizeof(path), "%s_%d.pgm", prefix, i);
                goodix_image_write_pgm(path, img8);
                free(img8);
            }
        }
        free(live);
    }

    printf("\n>>> DONE - you may remove your finger <<<\n");

    printf("  sleep\n");
    cmd_set_sleep(d);
    printf("  EC power off\n");
    cmd_ec_control(d, 0);
    return 0;
}

int goodix_capture_reference(goodix_dev_t *d, const char *pgm_path) {
    printf("\n--- reference-only capture ---\n");

    printf("  EC power on\n");
    if (cmd_ec_control(d, 1) != 0) return -1;

    printf("  TX-off no-finger frame\n");
    free(d->reference);
    d->reference = NULL;
    unsigned char *dec = NULL;
    size_t dec_len = 0;
    if (fetch_frame(d, 0, 0, d->calib.dac_l, &d->reference, &dec, &dec_len) != 0)
        return -1;
    printf("    decrypted payload: %zu bytes\n", dec_len);

    if (pgm_path) {
        char dec_path[512];
        snprintf(dec_path, sizeof(dec_path), "%s.dec", pgm_path);
        FILE *f = fopen(dec_path, "wb");
        if (f) {
            fwrite(dec, 1, dec_len, f);
            fclose(f);
            printf("    wrote decrypted payload to %s\n", dec_path);
        }
    }
    free(dec);

    double clipped = goodix_image_clipped_fraction(d->reference);
    printf("    clipped fraction: %.1f%%\n", clipped * 100.0);

    /* Raw12 statistics: a correct no-finger frame should sit in a narrow band
     * well below ADC full scale and be spatially smooth. */
    {
        unsigned lo = 0xFFFF, hi = 0;
        double sum = 0.0;
        for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
            unsigned v = d->reference[i];
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            sum += v;
        }
        printf("    raw12: min=%u max=%u mean=%.1f\n", lo, hi,
               sum / GOODIX_SENSOR_PIXELS);
    }

    if (pgm_path) {
        char raw_path[512];
        snprintf(raw_path, sizeof(raw_path), "%s.raw12", pgm_path);
        FILE *f = fopen(raw_path, "wb");
        if (f) {
            for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++) {
                unsigned char b[2];
                b[0] = (unsigned char)(d->reference[i] & 0xFF);
                b[1] = (unsigned char)((d->reference[i] >> 8) & 0xFF);
                fwrite(b, 1, 2, f);
            }
            fclose(f);
            printf("    wrote raw12 samples to %s\n", raw_path);
        }
    }

    int rc = 0;
    uint8_t *ref8 = goodix_image_to_8bit(d->reference, NULL);
    if (!ref8) return -1;
    if (pgm_path) {
        if (goodix_image_write_pgm(pgm_path, ref8) == 0)
            printf("    wrote %s (%dx%d)\n", pgm_path,
                   GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT);
        else
            rc = -1;
    }
    free(ref8);

    printf("  sleep\n");
    cmd_set_sleep(d);
    printf("  EC power off\n");
    cmd_ec_control(d, 0);
    return rc;
}

int goodix_capture_run(int debug, int allow_psk_write, const char *pgm_path) {
    printf("Goodix HTK32 capture (27c6:5335 / 5385 / 5395)\n");
    if (allow_psk_write)
        printf("This writes to the sensor only if its stored PSK hash does not\n"
               "already match the all-zero PSK, in which case the PSK white box\n"
               "is written through production_write(0xB002).\n");
    else
        printf("Running with --no-psk-write: nothing will be written to the sensor.\n");

    goodix_dev_t d;
    int rc = goodix_dev_open(&d, debug);
    if (rc != 0) return rc;

    int ok = 0;
    if (goodix_handshake(&d, allow_psk_write) == 0 &&
        goodix_init_sensor(&d) == 0 &&
        goodix_capture(&d, pgm_path) == 0)
        ok = 1;

    printf("\ncapture result: %s\n", ok ? "frame captured" : "no frame captured");

    goodix_dev_close(&d);
    return ok ? 0 : 1;
}

int goodix_handshake_run(int debug, int allow_psk_write) {
    printf("Goodix HTK32 GTLS handshake (27c6:5335 / 5385 / 5395)\n");
    if (allow_psk_write)
        printf("This writes to the sensor only if its stored PSK hash does not\n"
               "already match the all-zero PSK, in which case the PSK white box\n"
               "is written through production_write(0xB002).\n");
    else
        printf("Running with --no-psk-write: nothing will be written to the sensor.\n"
               "The run stops early if the stored PSK is not the all-zero one.\n");

    goodix_dev_t d;
    int rc = goodix_dev_open(&d, debug);
    if (rc != 0) return rc;

    int ok = goodix_handshake(&d, allow_psk_write) == 0;

    printf("\nhandshake result: %s\n",
           ok ? "GTLS session established"
              : "handshake did NOT complete");

    goodix_dev_close(&d);
    return ok ? 0 : 1;
}

#ifdef GOODIX_SESSION_STANDALONE_TEST
static int run_enroll_cli(goodix_dev_t *d, const char *tmpl_path, int target) {
    if (target < 1) target = 1;
    if (target > 20) target = 20;

    goodix_template_t *tmpls = (goodix_template_t *)calloc((size_t)target, sizeof(*tmpls));
    if (!tmpls) return -1;

    printf("\n=== ENROLL (%d presses) ===\n", target);
    printf("Press the same finger %d times, shifting slightly between presses.\n\n", target);

    int got = 0;
    while (got < target) {
        printf("[%d/%d] Place finger on sensor...\n", got + 1, target);
        uint8_t *img8 = NULL;
        double clipped = 0.0;
        if (goodix_capture_frame(d, 1, &img8, &clipped) != 0) {
            printf("  capture failed, stopping\n");
            free(tmpls);
            return -1;
        }
        int kp = goodix_match_extract(img8, GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT,
                                      &tmpls[got]);
        free(img8);
        if (kp < GOODIX_MATCH_MIN_ENROLL_KP) {
            printf("  too few keypoints (%d < %d), press again\n",
                   kp, GOODIX_MATCH_MIN_ENROLL_KP);
            continue;
        }
        printf("  enrolled press %d/%d: clipped=%.1f%% keypoints=%d\n\n",
               got + 1, target, clipped * 100.0, kp);
        got++;
    }

    int rc = goodix_match_save_templates(tmpl_path, tmpls, got);
    free(tmpls);
    if (rc != 0) {
        printf("failed to save templates to %s\n", tmpl_path);
        return -1;
    }
    printf("Saved %d templates to %s\n", got, tmpl_path);
    return 0;
}

static int run_verify_cli(goodix_dev_t *d, const char *tmpl_path, int count) {
    goodix_template_t gallery[20];
    int n_gal = 0;
    if (goodix_match_load_templates(tmpl_path, gallery, 20, &n_gal) != 0) {
        printf("failed to load templates from %s\n", tmpl_path);
        return -1;
    }
    printf("\n=== VERIFY (%d probes against %d enrolled templates, threshold=%d) ===\n\n",
           count, n_gal, GOODIX_MATCH_DEFAULT_THRESHOLD);

    for (int i = 0; i < count; i++) {
        printf("[probe %d/%d] Place finger on sensor...\n", i + 1, count);
        uint8_t *img8 = NULL;
        double clipped = 0.0;
        if (goodix_capture_frame(d, 1, &img8, &clipped) != 0) {
            printf("  capture failed\n");
            return -1;
        }
        goodix_template_t probe;
        int kp = goodix_match_extract(img8, GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT, &probe);
        free(img8);

        int best_idx = -1;
        int best = goodix_match_best(&probe, gallery, n_gal, &best_idx);
        printf("  kp=%d clipped=%.1f%% scores=[", kp, clipped * 100.0);
        for (int g = 0; g < n_gal; g++) {
            int s = goodix_match_score(&probe, &gallery[g]);
            printf("%s%d", g ? "," : "", s);
        }
        printf("] best=%d (#%d) -> %s\n\n",
               best, best_idx,
               best >= GOODIX_MATCH_DEFAULT_THRESHOLD ? "MATCH" : "NO MATCH");
    }
    return 0;
}

static int run_two_finger_test(goodix_dev_t *d, const char *tmpl_path,
                               int enroll_n, int verify_n) {
    if (run_enroll_cli(d, tmpl_path, enroll_n) != 0) return -1;

    goodix_template_t gallery[20];
    int n_gal = 0;
    if (goodix_match_load_templates(tmpl_path, gallery, 20, &n_gal) != 0) return -1;

    int gen_scores[20], imp_scores[20];
    int gen_min = 999999, imp_max = 0;
    int gen_pass = 0, imp_accept = 0;

    printf("\n=== PHASE 2: SAME FINGER (%d presses of enrolled finger A) ===\n\n", verify_n);
    for (int i = 0; i < verify_n; i++) {
        printf("[Finger A %d/%d] Place ENROLLED finger on sensor...\n", i + 1, verify_n);
        uint8_t *img8 = NULL;
        double clipped = 0.0;
        if (goodix_capture_frame(d, 1, &img8, &clipped) != 0) return -1;
        goodix_template_t probe;
        int kp = goodix_match_extract(img8, GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT, &probe);
        free(img8);

        int best_idx = -1;
        int best = goodix_match_best(&probe, gallery, n_gal, &best_idx);
        gen_scores[i] = best;
        if (best < gen_min) gen_min = best;
        if (best >= GOODIX_MATCH_DEFAULT_THRESHOLD) gen_pass++;
        printf("  Finger A #%d: kp=%d clipped=%.1f%% best=%d (tmpl #%d) -> %s\n\n",
               i + 1, kp, clipped * 100.0, best, best_idx,
               best >= GOODIX_MATCH_DEFAULT_THRESHOLD ? "MATCH" : "NO MATCH");
    }

    printf("\n=== PHASE 3: DIFFERENT FINGER (%d presses of unenrolled finger B) ===\n\n", verify_n);
    for (int i = 0; i < verify_n; i++) {
        printf("[Finger B %d/%d] Place DIFFERENT finger on sensor...\n", i + 1, verify_n);
        uint8_t *img8 = NULL;
        double clipped = 0.0;
        if (goodix_capture_frame(d, 1, &img8, &clipped) != 0) return -1;
        goodix_template_t probe;
        int kp = goodix_match_extract(img8, GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT, &probe);
        free(img8);

        int best_idx = -1;
        int best = goodix_match_best(&probe, gallery, n_gal, &best_idx);
        imp_scores[i] = best;
        if (best > imp_max) imp_max = best;
        if (best >= GOODIX_MATCH_DEFAULT_THRESHOLD) imp_accept++;
        printf("  Finger B #%d: kp=%d clipped=%.1f%% best=%d (tmpl #%d) -> %s\n\n",
               i + 1, kp, clipped * 100.0, best, best_idx,
               best >= GOODIX_MATCH_DEFAULT_THRESHOLD ? "FALSE ACCEPT!" : "REJECTED");
    }

    printf("================ TWO-FINGER SUMMARY ================\n");
    printf("  Enrolled templates: %d (%s)\n", n_gal, tmpl_path);
    printf("  Finger A (genuine):  [");
    for (int i = 0; i < verify_n; i++) printf("%s%d", i ? ", " : "", gen_scores[i]);
    printf("]  min=%d  pass=%d/%d\n", gen_min, gen_pass, verify_n);
    printf("  Finger B (impostor): [");
    for (int i = 0; i < verify_n; i++) printf("%s%d", i ? ", " : "", imp_scores[i]);
    printf("]  max=%d  false_accept=%d/%d\n", imp_max, imp_accept, verify_n);
    printf("  Threshold: %d  |  Margin (gen_min - imp_max): %+d\n",
           GOODIX_MATCH_DEFAULT_THRESHOLD, gen_min - imp_max);
    printf("====================================================\n");
    return 0;
}

/* Standalone build, for iterating without the client:
 *   clang -O2 -Wall -Wextra -DGOODIX_SESSION_STANDALONE_TEST -I. -Igoodix \
 *         -I/usr/local/include/libusb-1.0 -I/usr/local/opt/openssl@3/include \
 *         goodix/goodix_proto.c goodix/goodix_crypto.c goodix/goodix_calib.c \
 *         goodix/goodix_image.c goodix/goodix_match.c goodix/goodix_session.c \
 *         -o /tmp/goodix_cap -L/usr/local/lib -lusb-1.0 \
 *         -L/usr/local/opt/openssl@3/lib -lssl -lcrypto -lm
 */
int main(int argc, char **argv) {
    /* Line-buffer stdout so a run that is interrupted still leaves a usable
     * log rather than losing everything to the block buffer. */
    setvbuf(stdout, NULL, _IOLBF, 0);

    int debug = 0;
    int allow_psk_write = 1;
    int reference_only = 0;
    int poll_seconds = 0;
    int watch_seconds = 0;
    int event_test_seconds = 0;
    const char *series_prefix = NULL;
    const char *drift_prefix = NULL;
    const char *guided_prefix = NULL;
    const char *enroll_path = NULL;
    const char *verify_path = NULL;
    const char *two_finger_path = NULL;
    int drift_tx = 0;
    int series_count = 8;
    int series_interval = 3000;
    const char *pgm = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--debug-full") == 0) debug = 2;
        else if (strcmp(argv[i], "--debug") == 0) debug = 1;
        else if (strcmp(argv[i], "--no-psk-write") == 0) allow_psk_write = 0;
        else if (strcmp(argv[i], "--reference-only") == 0) reference_only = 1;
        else if (strcmp(argv[i], "--fdt-poll") == 0 && i + 1 < argc)
            poll_seconds = atoi(argv[++i]);
        else if (strcmp(argv[i], "--event-watch") == 0 && i + 1 < argc)
            watch_seconds = atoi(argv[++i]);
        else if (strcmp(argv[i], "--fdt-event-test") == 0 && i + 1 < argc)
            event_test_seconds = atoi(argv[++i]);
        else if (strcmp(argv[i], "--series") == 0 && i + 1 < argc)
            series_prefix = argv[++i];
        else if (strcmp(argv[i], "--guided") == 0 && i + 1 < argc)
            guided_prefix = argv[++i];
        else if (strcmp(argv[i], "--enroll") == 0 && i + 1 < argc)
            enroll_path = argv[++i];
        else if (strcmp(argv[i], "--verify") == 0 && i + 1 < argc)
            verify_path = argv[++i];
        else if (strcmp(argv[i], "--two-finger") == 0 && i + 1 < argc)
            two_finger_path = argv[++i];
        else if (strcmp(argv[i], "--drift") == 0 && i + 1 < argc)
            drift_prefix = argv[++i];
        else if (strcmp(argv[i], "--drift-tx") == 0 && i + 1 < argc) {
            drift_prefix = argv[++i];
            drift_tx = 1;
        }
        else if (strcmp(argv[i], "--count") == 0 && i + 1 < argc)
            series_count = atoi(argv[++i]);
        else if (strcmp(argv[i], "--interval") == 0 && i + 1 < argc)
            series_interval = atoi(argv[++i]);
        else if (strcmp(argv[i], "--capture") == 0 && i + 1 < argc) pgm = argv[++i];
    }

    if (!pgm && !poll_seconds && !watch_seconds && !series_prefix &&
        !event_test_seconds && !drift_prefix && !guided_prefix &&
        !enroll_path && !verify_path && !two_finger_path)
        return goodix_handshake_run(debug, allow_psk_write);

    goodix_dev_t d;
    int rc = goodix_dev_open(&d, debug);
    if (rc != 0) return rc;

    int ok = 0;
    if (goodix_handshake(&d, allow_psk_write) == 0 &&
        goodix_init_sensor(&d) == 0) {
        if (two_finger_path)
            ok = run_two_finger_test(&d, two_finger_path, series_count, 4) == 0;
        else if (enroll_path)
            ok = run_enroll_cli(&d, enroll_path, series_count) == 0;
        else if (verify_path)
            ok = run_verify_cli(&d, verify_path, series_count) == 0;
        else if (guided_prefix)
            ok = goodix_guided_capture(&d, guided_prefix, series_count,
                                       series_interval) == 0;
        else if (drift_prefix)
            ok = goodix_drift_series(&d, drift_prefix, series_count,
                                     series_interval, drift_tx) == 0;
        else if (event_test_seconds)
            ok = goodix_fdt_event_test(&d, event_test_seconds) == 0;
        else if (series_prefix)
            ok = goodix_capture_series(&d, series_prefix, series_count,
                                       series_interval) == 0;
        else if (watch_seconds)
            ok = goodix_event_watch(&d, watch_seconds) == 0;
        else if (poll_seconds)
            ok = goodix_fdt_poll(&d, poll_seconds) == 0;
        else if (reference_only)
            ok = goodix_capture_reference(&d, pgm) == 0;
        else
            ok = goodix_capture(&d, pgm) == 0;
    }

    printf("\nresult: %s\n", ok ? "ok" : "failed");
    goodix_dev_close(&d);
    return ok ? 0 : 1;
}
#endif
