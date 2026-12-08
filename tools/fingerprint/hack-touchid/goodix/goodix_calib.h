#ifndef __GOODIX_CALIB_H
#define __GOODIX_CALIB_H

/*
 * goodix_calib.h
 *
 * OTP calibration parsing, the sensor config blob, and the FDT (Finger
 * Detection Threshold) baseline maths for the Goodix HTK32.
 *
 * The sensor stores a 32-byte OTP block holding per-unit calibration. Two
 * things come out of it:
 *
 *   - DAC / delta values that get patched into the config blob before it is
 *     uploaded, so the analogue front end is driven per unit rather than with
 *     factory defaults;
 *   - the thresholds used to turn raw FDT readings into a finger-down /
 *     finger-up decision.
 *
 * Attribution: reconstructed from the Goodix 53x5 libfprint driver
 * (AndyHazz/goodix53x5-libfprint, LGPL-2.1-or-later) and the
 * goodix-fp-linux-dev reverse-engineering work. This is an independent
 * implementation, not copied code. The two data constants -- the 256-byte OTP
 * hash table and the 256-byte default config blob -- are required verbatim by
 * the sensor and have no meaningful original expression to rewrite.
 */

#include <stddef.h>
#include <stdint.h>

#define GOODIX_SENSOR_WIDTH   108
#define GOODIX_SENSOR_HEIGHT  88
#define GOODIX_SENSOR_PIXELS  (GOODIX_SENSOR_WIDTH * GOODIX_SENSOR_HEIGHT)

/* A raw12 frame packs 4 pixels into 6 bytes. */
#define GOODIX_SENSOR_RAW12_BYTES (((GOODIX_SENSOR_PIXELS + 3) / 4) * 6)

/* FDT readings are 12 16-bit values. */
#define GOODIX_FDT_BASE_LEN   24

/* Raw12 hard-clips at ADC full scale wherever the finger is not in contact,
 * so a pixel at this value carries no finger signal. */
#define GOODIX_RAW12_CLIP     4095

typedef struct {
    uint16_t tcode;
    uint16_t delta_fdt;
    uint16_t delta_down;
    uint16_t delta_up;
    uint16_t delta_img;
    uint16_t delta_nav;
    uint16_t dac_h;
    uint16_t dac_l;
    uint16_t dac_delta;
    uint8_t  fdt_base_down[GOODIX_FDT_BASE_LEN];
    uint8_t  fdt_base_up[GOODIX_FDT_BASE_LEN];
    uint8_t  fdt_base_manual[GOODIX_FDT_BASE_LEN];
} goodix_calib_t;

/* Table-driven hash over an OTP block. */
uint8_t goodix_otp_hash(const uint8_t *data, size_t len);

/* Verifies the hash byte the sensor stores at offset 25, hashing
 * otp[0..25) + otp[26..). Returns 0 when it matches. */
int goodix_otp_verify(const uint8_t *otp, size_t otp_len);

/* Fills the numeric calibration fields from the OTP block. The three FDT
 * baselines are left zeroed; they come from live FDT readings later. */
void goodix_otp_parse(const uint8_t *otp, size_t otp_len, goodix_calib_t *out);

/* The stock config blob, and its length. The caller must copy it before
 * patching, since goodix_config_patch() writes in place. */
const uint8_t *goodix_default_config(size_t *out_len);

/* Patches tcode / DAC / delta into the config's tagged sections and fixes the
 * trailing checksum. */
void goodix_config_patch(uint8_t *config, size_t config_len,
                         const goodix_calib_t *cal);

void goodix_config_fix_checksum(uint8_t *config, size_t config_len);

/* TRUE when two FDT readings are within max_delta of each other, comparing
 * each 16-bit pair as (value >> 1). Used both to confirm a stable baseline
 * and to reject false finger-down events. */
int goodix_fdt_base_valid(const uint8_t *a, const uint8_t *b, size_t len,
                          uint16_t max_delta);

/* Turns a live FDT reading into a detection baseline:
 * base = ((val & 0xFFFE) * 0x80) | (val >> 1) per 16-bit pair. */
void goodix_fdt_base_generate(const uint8_t *fdt_data, size_t len,
                              uint8_t *fdt_base);

/* Builds the finger-up baseline from a finger-down event, using the touch
 * flag to know which of the 12 regions never saw contact. */
void goodix_fdt_up_base_generate(const uint8_t *fdt_data, uint16_t touch_flag,
                                 const goodix_calib_t *cal,
                                 uint8_t *fdt_base_up);

#endif /* __GOODIX_CALIB_H */
