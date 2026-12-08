/*
 * goodix_image.c
 *
 * See goodix_image.h.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "goodix_image.h"

uint16_t *goodix_image_decode(const uint8_t *data, size_t data_len) {
    if (data_len < GOODIX_SENSOR_RAW12_BYTES) {
        printf("    raw12 payload too short: %zu < %d\n",
               data_len, GOODIX_SENSOR_RAW12_BYTES);
        return NULL;
    }

    uint16_t *img = (uint16_t *)calloc(GOODIX_SENSOR_PIXELS, sizeof(uint16_t));
    if (!img) return NULL;

    size_t px = 0;
    for (size_t i = 0; i + 5 < data_len && px + 3 < GOODIX_SENSOR_PIXELS; i += 6) {
        /* 6 bytes -> 4 pixels of 12 bits, in the sensor's own order. */
        img[px++] = (uint16_t)(((data[i + 0] & 0x0F) << 8) | data[i + 1]);
        img[px++] = (uint16_t)(((uint16_t)data[i + 3] << 4) | (data[i + 0] >> 4));
        img[px++] = (uint16_t)(((data[i + 5] & 0x0F) << 8) | data[i + 2]);
        img[px++] = (uint16_t)(((uint16_t)data[i + 4] << 4) | (data[i + 5] >> 4));
    }

    /* Plain 6-bytes-to-4-pixels decode matching the Goodix 53x5 wire format.
     *
     * Earlier experiments with a 3-bit sample rotation and 4-band de-interleave
     * were fitted to a broken GEA keystream; once GEA was fixed, this plain
     * decode matched Linux ground-truth captures on the same physical sensor
     * to within 5.8 LSB RMS. */
    return img;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a;
    double y = *(const double *)b;
    return (x > y) - (x < y);
}

uint8_t *goodix_image_to_8bit(const uint16_t *img12, const uint16_t *reference) {
    const int W = GOODIX_SENSOR_WIDTH;
    const int H = GOODIX_SENSOR_HEIGHT;
    const int N = GOODIX_SENSOR_PIXELS;

    uint8_t *img8 = (uint8_t *)malloc((size_t)N);
    double *corrected = (double *)malloc((size_t)N * sizeof(double));
    double *sample = (double *)malloc((size_t)(W - 2) * (H - 2) * sizeof(double));
    if (!img8 || !corrected || !sample) {
        free(img8);
        free(corrected);
        free(sample);
        return NULL;
    }

    for (int i = 0; i < N; i++)
        corrected[i] = reference ? (double)img12[i] - (double)reference[i]
                                : (double)img12[i];

    /* Normalisation sample: the interior only, skipping clipped pixels,
     * because a clipped pixel has no finger signal to contribute. */
    int count = 0;
    for (int r = 1; r < H - 1; r++)
        for (int c = 1; c < W - 1; c++)
            if (img12[r * W + c] < GOODIX_RAW12_CLIP)
                sample[count++] = corrected[r * W + c];

    if (count == 0) {
        /* Nothing but clipped pixels: no finger signal at all. Flat white
         * beats normalising the bare reference grid. */
        memset(img8, 255, (size_t)N);
        free(corrected);
        free(sample);
        return img8;
    }

    qsort(sample, (size_t)count, sizeof(double), cmp_double);

    double lo = sample[(int)(0.03 * (count - 1))];
    double hi = sample[(int)(0.97 * (count - 1))];
    double white = sample[(int)(0.99 * (count - 1))];

    /* Raw12 hard-clips at ADC full scale wherever the finger is not in
     * contact, so clipped pixels carry no finger signal and the reference
     * subtraction cannot cancel the fixed sensor pattern there. Fill them with
     * the unclipped interior's 99th-percentile residual, which maps above the
     * p97 ceiling and renders as flat white. */
    for (int i = 0; i < N; i++)
        if (img12[i] >= GOODIX_RAW12_CLIP)
            corrected[i] = white;

    double range = hi - lo;
    if (range < 1.0) range = 1.0;

    for (int i = 0; i < N; i++) {
        double v = (corrected[i] - lo) * 255.0 / range;
        if (v < 0.0) v = 0.0;
        if (v > 255.0) v = 255.0;
        img8[i] = (uint8_t)v;
    }

    free(corrected);
    free(sample);
    return img8;
}

double goodix_image_clipped_fraction(const uint16_t *img12) {
    int clipped = 0;
    for (int i = 0; i < GOODIX_SENSOR_PIXELS; i++)
        if (img12[i] >= GOODIX_RAW12_CLIP) clipped++;
    return (double)clipped / GOODIX_SENSOR_PIXELS;
}

int goodix_image_write_pgm(const char *path, const uint8_t *img8) {
    FILE *f = fopen(path, "wb");
    if (!f) {
        printf("    cannot write %s\n", path);
        return -1;
    }
    fprintf(f, "P5\n%d %d\n255\n", GOODIX_SENSOR_WIDTH, GOODIX_SENSOR_HEIGHT);
    fwrite(img8, 1, GOODIX_SENSOR_PIXELS, f);
    fclose(f);
    return 0;
}
