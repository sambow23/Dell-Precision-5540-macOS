#ifndef __GOODIX_IMAGE_H
#define __GOODIX_IMAGE_H

/*
 * goodix_image.h
 *
 * Raw12 decoding and preprocessing for the Goodix HTK32's 108x88 captures.
 *
 * A decrypted frame is GOODIX_SENSOR_RAW12_BYTES of packed 12-bit samples: 6
 * bytes hold 4 pixels. The packing is the sensor's own, not standard
 * little-endian packing.
 *
 * Preprocessing matters more than it looks on a sensor this small. The
 * sensor has a strong fixed pattern which a TX-off no-finger reference frame
 * cancels out, and raw pixels at ADC full scale (GOODIX_RAW12_CLIP) are
 * non-contact areas where the clip has destroyed that pattern -- so those are
 * excluded from the normalisation sample and filled flat, otherwise the
 * inverted reference grid shows through as fake ridge detail.
 *
 * Attribution: reconstructed from the Goodix 53x5 libfprint driver
 * (AndyHazz/goodix53x5-libfprint, LGPL-2.1-or-later) and the
 * goodix-fp-linux-dev reverse-engineering work. Independent implementation,
 * not copied code.
 */

#include <stddef.h>
#include <stdint.h>

#include "goodix_calib.h"

/* Unpacks a decrypted frame into GOODIX_SENSOR_PIXELS 16-bit samples.
 * Returns a malloc'd array, or NULL when the payload is too short. */
uint16_t *goodix_image_decode(const uint8_t *data, size_t data_len);

/* Subtracts the TX-off reference (when given), normalises the unclipped
 * interior over its 3%..97% percentile range and returns GOODIX_SENSOR_PIXELS
 * 8-bit samples. A frame with no unclipped interior pixels carries no finger
 * signal at all and comes back flat white. */
uint8_t *goodix_image_to_8bit(const uint16_t *img12, const uint16_t *reference);

/* Fraction of pixels at ADC full scale, i.e. how much of the frame is not in
 * contact. Doubles as a coverage metric for gating enrollment samples. */
double goodix_image_clipped_fraction(const uint16_t *img12);

/* Writes a PGM (P5) so a capture can be looked at. Returns 0 on success. */
int goodix_image_write_pgm(const char *path, const uint8_t *img8);

#endif /* __GOODIX_IMAGE_H */
