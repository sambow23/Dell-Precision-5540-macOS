#ifndef __GOODIX_SESSION_H
#define __GOODIX_SESSION_H

/*
 * goodix_session.h
 *
 * Device session for the Goodix HTK32 (27c6:5335 / 5385 / 5395): open the
 * sensor over libusb, run commands, and perform the GTLS handshake.
 *
 * This is a synchronous, blocking implementation on plain libusb, matching
 * the style of vfs7552_probe.c rather than libfprint's GLib state machines.
 *
 * The open sequence the sensor expects, in order:
 *
 *   1. ping                          cat 0x0 / cmd 0x0   ACK only
 *   2. read firmware version         cat 0xA / cmd 0x4   data (ASCII string)
 *   3. reset sensor                  cat 0xA / cmd 0x1   ACK only
 *   4. read chip ID                  cat 0x8 / cmd 0x1   data (4 bytes)
 *   5. read OTP calibration block    cat 0xA / cmd 0x3   data
 *   6. read the stored PSK hash      production_read(0xB003)
 *   7. if that is not SHA-256 of the all-zero PSK, write the PSK white box
 *      through production_write(0xB002) and re-read the hash to confirm
 *   8. GTLS: client hello (0xFF01) with 32 random bytes
 *   9. GTLS: receive server random + server identity (0xFF02, 0x40 bytes)
 *  10. derive the session key block, verify the sensor's identity HMAC
 *  11. GTLS: send our identity + 0xEEEEEEEE (0xFF03, 36 bytes)
 *  12. GTLS: receive the result (0xFF04), first 4 bytes LE must be 0
 *
 * Steps 1-7 are plain command traffic; 8-12 are the handshake proper. What
 * comes after -- config upload, FDT calibration, image capture -- is not
 * implemented here yet.
 *
 * Note that the reference driver issues a USB reset before step 1. This
 * implementation does not: on macOS a reset re-enumerates the device and
 * hands it back to Apple's CDC ACM stack, which would drop the claim we
 * need. Ping is a harmless way to find out whether the sensor is already in
 * a usable state.
 */

#include <stddef.h>
#include <stdint.h>

#include <libusb.h>

#include "goodix_proto.h"
#include "goodix_crypto.h"
#include "goodix_calib.h"

/* The protocol lives on interface 1, the CDC Data interface. Interface 0
 * (CDC Comm) only carries the interrupt endpoint used for FDT events. */
#define GOODIX_USB_INTERFACE   1
#define GOODIX_EP_OUT          0x03
#define GOODIX_EP_IN           0x81

/* Timeouts, milliseconds. */
#define GOODIX_TIMEOUT_SEND    1000
#define GOODIX_TIMEOUT_ACK     2000
#define GOODIX_TIMEOUT_DATA    5000

/* Return codes for goodix_agent_wait_capture(). */
#define GOODIX_WAIT_CAPTURED   0
#define GOODIX_WAIT_ABORTED    1
#define GOODIX_WAIT_TIMEOUT    2
#define GOODIX_WAIT_ERROR     -1

typedef int (*goodix_abort_cb_t)(void);

typedef struct {
    libusb_context       *ctx;
    libusb_device_handle *h;
    int                   iface;
    unsigned char         ep_out, ep_in;
    int                   debug;
    goodix_abort_cb_t     abort_cb;

    goodix_rx_t   rx;
    goodix_gtls_t gtls;

    /* Last parsed reply. payload points into rx.buf and is only valid until
     * the next goodix_recv_msg(). */
    unsigned            cat, cmd;
    const unsigned char *payload;
    size_t              payload_len;

    /* Session state filled in by the open sequence. */
    char          fw_version[128];
    uint32_t      chip_id;
    unsigned char *otp;
    size_t        otp_len;
    int           psk_written;
    int           gtls_done;

    /* Per-unit calibration parsed from the OTP block. */
    goodix_calib_t calib;

    /* TX-off no-finger reference frame, GOODIX_SENSOR_PIXELS samples. */
    uint16_t     *reference;

    /* Last FDT finger-down event. */
    unsigned char fdt_event[GOODIX_FDT_BASE_LEN];
    uint16_t      fdt_touch_flag;
} goodix_dev_t;

/* Finds the sensor, opens it and claims interface 1. Returns 0 on success,
 * 2 if no HTK32 is on the bus, 3 if libusb failed to initialise, 1 for any
 * other failure. */
int  goodix_dev_open(goodix_dev_t *d, int debug);
void goodix_dev_close(goodix_dev_t *d);

/* Reads one complete message into d->rx and parses it into d->cat / d->cmd /
 * d->payload / d->payload_len. Returns 0 on success.
 *
 * overall_ms bounds the total wait across repeated reads and timeouts; pass 0
 * to wait indefinitely, which is what the finger-down wait needs. */
int goodix_recv_msg_ex(goodix_dev_t *d, int timeout_ms, int overall_ms);

/* Unbounded convenience wrapper. */
int goodix_recv_msg(goodix_dev_t *d, int timeout_ms);

/* Sends a command, reads and validates its ACK, and when expect_data is set
 * also reads the data reply. Returns 0 on success. */
int goodix_send_cmd(goodix_dev_t *d, unsigned cat, unsigned cmd,
                    const unsigned char *payload, size_t payload_len,
                    int expect_data);

/* Runs the full open sequence above, including the GTLS handshake. Returns 0
 * when the handshake completed.
 *
 * allow_psk_write gates the one state-changing step: when the sensor's stored
 * PSK hash is not already SHA-256 of the all-zero PSK, the handshake needs
 * the PSK white box written through production_write(0xB002) to proceed.
 * Pass 0 to stop and report instead, which is the safe way to find out
 * whether a unit was ever paired with Windows Hello. */
int goodix_handshake(goodix_dev_t *d, int allow_psk_write);

/* Post-handshake bring-up: patches the config blob with the OTP calibration,
 * uploads it, takes two TX-on FDT readings to establish a stable detection
 * baseline, derives the down/up/manual FDT bases from it, and puts the MCU to
 * sleep. Requires goodix_handshake() to have completed. */
int goodix_init_sensor(goodix_dev_t *d);

/* Registers an optional callback polled every ~300 ms while waiting for a
 * finger event; returning non-zero aborts the wait cleanly. */
void goodix_dev_set_abort_cb(goodix_dev_t *d, goodix_abort_cb_t cb);

/* Agent-oriented single-touch capture: powers EC on, captures TX-off reference,
 * arms FDT-down and waits up to overall_ms (polling abort_cb every ~300 ms).
 * On GOODIX_WAIT_CAPTURED, returns a newly allocated 108x88 8-bit image in
 * *out_img8 (caller frees). Always puts the sensor to sleep and turns EC off
 * before returning. */
int goodix_agent_wait_capture(goodix_dev_t *d, int overall_ms, int wait_up,
                              uint8_t **out_img8, double *out_clipped);

/* Waits for the finger currently on the sensor to lift (used after a failed
 * match when wait_up=0 was passed to goodix_agent_wait_capture, so retries
 * do not immediately re-read the same wrong finger). */
int goodix_agent_wait_lift(goodix_dev_t *d, int timeout_ms);

/* Captures one 8-bit preprocessed frame (108x88 = GOODIX_SENSOR_PIXELS bytes)
 * into a newly allocated buffer returned via *out_img8 (caller frees).
 * When wait_up is non-zero, waits for the FDT finger-up event and refreshes
 * fdt_base_down before putting the sensor to sleep and powering EC off.
 * Returns 0 on success. */
int goodix_capture_frame(goodix_dev_t *d, int wait_up,
                         uint8_t **out_img8, double *out_clipped);

/* Captures one fingerprint frame: powers the sensor, takes a TX-off no-finger
 * reference, waits for a finger-down FDT event, validates it is not baseline
 * noise, captures the live TX-on frame, decrypts both, subtracts the
 * reference and writes an 8-bit PGM. Returns 0 on success. */
int goodix_capture(goodix_dev_t *d, const char *pgm_path);

/* Arms finger-down detection and watches both candidate event paths: bulk IN
 * on interface 1 and the interrupt IN endpoint on interface 0. Prints
 * whatever arrives on either, which is how we find out where the sensor
 * actually delivers the event on macOS. */
int goodix_event_watch(goodix_dev_t *d, int seconds);

/* Polls manual FDT readings for `seconds`, printing them so a finger can be
 * placed while watching whether the sensor reacts. Separates "sensor does not
 * see the finger" from "sensor sees it but no finger-down event arrives". */
int goodix_fdt_poll(goodix_dev_t *d, int seconds);

/* Captures `count` live TX-on frames `interval_ms` apart, each preprocessed
 * against one TX-off reference taken up front, writing <prefix>_N.pgm. Does
 * not wait for the finger-down event, so a finger placed at any point during
 * the run is caught by at least one frame. */
int goodix_capture_series(goodix_dev_t *d, const char *prefix, int count,
                          int interval_ms);

/* Arms finger-down detection, watches both candidate event paths, then captures
 * a live frame to prove a finger was actually on the sensor during the watch.
 * This is the decisive test for the event path. */
int goodix_fdt_event_test(goodix_dev_t *d, int seconds);

/* Captures `count` no-finger frames `interval_ms` apart, dumping each, so
 * baseline drift and settling can be measured offline. Needs no finger.
 * tx_enable selects TX-off (the reference the driver uses) or TX-on (what a
 * live frame actually is). */
int goodix_drift_series(goodix_dev_t *d, const char *prefix, int count,
                        int interval_ms, int tx_enable);

/* Guided capture with on-screen cues and countdowns: hands off while the
 * reference settles, a countdown to place a finger, then hold still while
 * frames are captured. Meant to be run in a terminal the operator can watch,
 * because the settle time is unpredictable and the reference must be taken
 * with no finger on the sensor. */
int goodix_guided_capture(goodix_dev_t *d, const char *prefix, int count,
                          int interval_ms);

/* Captures only the TX-off no-finger reference frame and writes it as a PGM.
 * Fast, needs no finger, and exercises the whole capture and decryption path
 * -- useful for telling an image-pipeline problem apart from a finger-
 * detection problem. Returns 0 on success. */
int goodix_capture_reference(goodix_dev_t *d, const char *pgm_path);

/* Open, handshake, bring up, capture, report, close. Returns a process exit
 * code: 0 when a frame was captured, 1 when the sensor was found but no frame
 * was produced, 2 when no sensor was found, 3 on a libusb failure. */
int goodix_capture_run(int debug, int allow_psk_write, const char *pgm_path);

/* Open, handshake, report, close. Returns a process exit code: 0 when the
 * GTLS handshake completed, 1 when the sensor was found but the handshake
 * did not complete, 2 when no sensor was found, 3 on a libusb failure. */
int goodix_handshake_run(int debug, int allow_psk_write);

#endif /* __GOODIX_SESSION_H */
