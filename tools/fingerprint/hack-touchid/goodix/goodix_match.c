/*
 * goodix_match.c
 *
 * Self-contained BSD-3-Clause SIFT + CLAHE + 2D rigid-transform matcher for
 * small-area capacitive fingerprint sensors (Goodix HTK32 / 53x5, 108x88).
 *
 * Independent pure-C implementation of standard published algorithms:
 *   - CLAHE (Zuiderveld, Graphics Gems IV, 1994)
 *   - SIFT DoG extrema, sub-pixel quadratic refinement, orientation assignment,
 *     and 128-D gradient descriptors (Lowe, IJCV 2004)
 *   - Lowe ratio test + 2D rigid-transform inlier consensus with spatial
 *     deduplication
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "goodix_match.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* Scale-space parameters (Lowe 2004, tuned for 108x88 -> 216x176 base). */
#define SIFT_OCTAVES          3
#define SIFT_INTVLS           3
#define SIFT_SCALES           (SIFT_INTVLS + 3)
#define SIFT_DOG_SCALES       (SIFT_INTVLS + 2)
#define SIFT_SIGMA0           1.6f
#define SIFT_INIT_SIGMA       0.5f
#define SIFT_CONTRAST_THRESH  0.03f
#define SIFT_EDGE_RATIO       10.0f
#define SIFT_BORDER           5
#define SIFT_ORI_BINS         36
#define SIFT_ORI_PEAK_RATIO   0.80f
#define SIFT_DESC_WIDTH       4
#define SIFT_DESC_BINS        8
#define SIFT_MAX_RAW_KP       1024

/* Matching & geometric consensus parameters. */
#define MATCH_RATIO_THRESH    0.88f
#define MATCH_MAX_CANDIDATES  256
#define MATCH_POS_TOL_PX      4.0f
#define MATCH_ANGLE_TOL_RAD   (30.0f * (float)M_PI / 180.0f)
#define MATCH_SCALE_MIN       0.65f
#define MATCH_SCALE_MAX       1.54f
#define MATCH_DEDUP_DIST_SQ   9.0f   /* 3.0 px minimum separation between inliers */

/* ------------------------------------------------------------------ */
/* CLAHE local contrast enhancement                                    */
/* ------------------------------------------------------------------ */

static void apply_clahe(const uint8_t *src, uint8_t *dst, int w, int h,
                        int tiles_x, int tiles_y, float clip_factor) {
    if (tiles_x < 1) tiles_x = 1;
    if (tiles_y < 1) tiles_y = 1;
    int n_tiles = tiles_x * tiles_y;
    uint8_t *luts = (uint8_t *)malloc((size_t)n_tiles * 256);
    if (!luts) {
        memcpy(dst, src, (size_t)w * (size_t)h);
        return;
    }

    for (int ty = 0; ty < tiles_y; ty++) {
        int y0 = (ty * h) / tiles_y;
        int y1 = ((ty + 1) * h) / tiles_y;
        for (int tx = 0; tx < tiles_x; tx++) {
            int x0 = (tx * w) / tiles_x;
            int x1 = ((tx + 1) * w) / tiles_x;

            int hist[256];
            memset(hist, 0, sizeof(hist));
            int area = 0;
            for (int y = y0; y < y1; y++) {
                const uint8_t *row = src + y * w;
                for (int x = x0; x < x1; x++) {
                    hist[row[x]]++;
                    area++;
                }
            }
            if (area <= 0) area = 1;

            int clip_limit = (int)(clip_factor * ((float)area / 256.0f) + 0.5f);
            if (clip_limit < 2) clip_limit = 2;

            int excess = 0;
            for (int b = 0; b < 256; b++) {
                if (hist[b] > clip_limit) {
                    excess += hist[b] - clip_limit;
                    hist[b] = clip_limit;
                }
            }

            int avg_inc = excess / 256;
            int rem = excess % 256;
            for (int b = 0; b < 256; b++)
                hist[b] += avg_inc;
            if (rem > 0) {
                int step = 256 / rem;
                if (step < 1) step = 1;
                for (int b = 0; b < 256 && rem > 0; b += step, rem--)
                    hist[b]++;
            }

            uint8_t *lut = luts + (ty * tiles_x + tx) * 256;
            int cdf = 0;
            float scale = 255.0f / (float)area;
            for (int b = 0; b < 256; b++) {
                cdf += hist[b];
                int v = (int)((float)cdf * scale + 0.5f);
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                lut[b] = (uint8_t)v;
            }
        }
    }

    /* Bilinear interpolation across the 4 nearest tile centers. */
    float tile_w = (float)w / (float)tiles_x;
    float tile_h = (float)h / (float)tiles_y;

    for (int y = 0; y < h; y++) {
        float fy = ((float)y + 0.5f) / tile_h - 0.5f;
        int ty0 = (int)floorf(fy);
        int ty1 = ty0 + 1;
        float wy = fy - (float)ty0;
        if (ty0 < 0) { ty0 = 0; ty1 = 0; wy = 0.0f; }
        else if (ty1 >= tiles_y) { ty0 = tiles_y - 1; ty1 = tiles_y - 1; wy = 0.0f; }

        for (int x = 0; x < w; x++) {
            float fx = ((float)x + 0.5f) / tile_w - 0.5f;
            int tx0 = (int)floorf(fx);
            int tx1 = tx0 + 1;
            float wx = fx - (float)tx0;
            if (tx0 < 0) { tx0 = 0; tx1 = 0; wx = 0.0f; }
            else if (tx1 >= tiles_x) { tx0 = tiles_x - 1; tx1 = tiles_x - 1; wx = 0.0f; }

            uint8_t p = src[y * w + x];
            float v00 = (float)luts[(ty0 * tiles_x + tx0) * 256 + p];
            float v10 = (float)luts[(ty0 * tiles_x + tx1) * 256 + p];
            float v01 = (float)luts[(ty1 * tiles_x + tx0) * 256 + p];
            float v11 = (float)luts[(ty1 * tiles_x + tx1) * 256 + p];

            float v = (v00 * (1.0f - wx) + v10 * wx) * (1.0f - wy) +
                      (v01 * (1.0f - wx) + v11 * wx) * wy;
            int iv = (int)(v + 0.5f);
            if (iv < 0) iv = 0;
            if (iv > 255) iv = 255;
            dst[y * w + x] = (uint8_t)iv;
        }
    }

    free(luts);
}

/* ------------------------------------------------------------------ */
/* Float image helpers & Gaussian pyramid                              */
/* ------------------------------------------------------------------ */

typedef struct {
    int w;
    int h;
    float *data;
} fimg_t;

static int fimg_alloc(fimg_t *img, int w, int h) {
    img->w = w;
    img->h = h;
    img->data = (float *)malloc((size_t)w * (size_t)h * sizeof(float));
    return img->data ? 0 : -1;
}

static void fimg_free(fimg_t *img) {
    free(img->data);
    img->data = NULL;
    img->w = img->h = 0;
}

static inline int clamp_i(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int gaussian_blur(const fimg_t *src, fimg_t *dst, float sigma) {
    int rad = (int)ceilf(3.0f * sigma);
    if (rad < 1) rad = 1;
    int klen = 2 * rad + 1;

    float *kern = (float *)malloc((size_t)klen * sizeof(float));
    float *tmp = (float *)malloc((size_t)src->w * (size_t)src->h * sizeof(float));
    if (!kern || !tmp) {
        free(kern);
        free(tmp);
        return -1;
    }

    float sum = 0.0f;
    float inv2s2 = 1.0f / (2.0f * sigma * sigma);
    for (int i = -rad; i <= rad; i++) {
        float v = expf(-(float)(i * i) * inv2s2);
        kern[i + rad] = v;
        sum += v;
    }
    for (int i = 0; i < klen; i++) kern[i] /= sum;

    int w = src->w, h = src->h;
    /* Horizontal pass */
    for (int y = 0; y < h; y++) {
        const float *srow = src->data + y * w;
        float *trow = tmp + y * w;
        for (int x = 0; x < w; x++) {
            float acc = 0.0f;
            for (int k = -rad; k <= rad; k++)
                acc += srow[clamp_i(x + k, 0, w - 1)] * kern[k + rad];
            trow[x] = acc;
        }
    }
    /* Vertical pass */
    for (int y = 0; y < h; y++) {
        float *drow = dst->data + y * w;
        for (int x = 0; x < w; x++) {
            float acc = 0.0f;
            for (int k = -rad; k <= rad; k++)
                acc += tmp[clamp_i(y + k, 0, h - 1) * w + x] * kern[k + rad];
            drow[x] = acc;
        }
    }

    free(kern);
    free(tmp);
    return 0;
}

static int upsample_2x(const uint8_t *src, int w, int h, fimg_t *dst) {
    int dw = w * 2, dh = h * 2;
    if (fimg_alloc(dst, dw, dh) != 0) return -1;
    const float inv255 = 1.0f / 255.0f;

    for (int y = 0; y < dh; y++) {
        float sy = ((float)y + 0.5f) * 0.5f - 0.5f;
        int y0 = (int)floorf(sy);
        float fy = sy - (float)y0;
        int cy0 = clamp_i(y0, 0, h - 1);
        int cy1 = clamp_i(y0 + 1, 0, h - 1);
        for (int x = 0; x < dw; x++) {
            float sx = ((float)x + 0.5f) * 0.5f - 0.5f;
            int x0 = (int)floorf(sx);
            float fx = sx - (float)x0;
            int cx0 = clamp_i(x0, 0, w - 1);
            int cx1 = clamp_i(x0 + 1, 0, w - 1);

            float v00 = (float)src[cy0 * w + cx0];
            float v10 = (float)src[cy0 * w + cx1];
            float v01 = (float)src[cy1 * w + cx0];
            float v11 = (float)src[cy1 * w + cx1];
            float v = (v00 * (1.0f - fx) + v10 * fx) * (1.0f - fy) +
                      (v01 * (1.0f - fx) + v11 * fx) * fy;
            dst->data[y * dw + x] = v * inv255;
        }
    }
    return 0;
}

static int downsample_2x(const fimg_t *src, fimg_t *dst) {
    int dw = src->w / 2, dh = src->h / 2;
    if (dw < 16 || dh < 16) return -1;
    if (fimg_alloc(dst, dw, dh) != 0) return -1;
    for (int y = 0; y < dh; y++) {
        for (int x = 0; x < dw; x++) {
            dst->data[y * dw + x] = src->data[(y * 2) * src->w + (x * 2)];
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* 3x3 linear solve for sub-pixel DoG extremum refinement              */
/* ------------------------------------------------------------------ */

static int solve_3x3(const float A[3][3], const float b[3], float x[3]) {
    float det =
        A[0][0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
        A[0][1] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
        A[0][2] * (A[1][0] * A[2][1] - A[1][1] * A[2][0]);
    if (fabsf(det) < 1e-10f) return -1;

    float inv = 1.0f / det;
    x[0] = (b[0] * (A[1][1] * A[2][2] - A[1][2] * A[2][1]) -
            A[0][1] * (b[1] * A[2][2] - A[1][2] * b[2]) +
            A[0][2] * (b[1] * A[2][1] - A[1][1] * b[2])) * inv;
    x[1] = (A[0][0] * (b[1] * A[2][2] - A[1][2] * b[2]) -
            b[0] * (A[1][0] * A[2][2] - A[1][2] * A[2][0]) +
            A[0][2] * (A[1][0] * b[2] - b[1] * A[2][0])) * inv;
    x[2] = (A[0][0] * (A[1][1] * b[2] - b[1] * A[2][1]) -
            A[0][1] * (A[1][0] * b[2] - b[1] * A[2][0]) +
            b[0] * (A[1][0] * A[2][1] - A[1][1] * A[2][0])) * inv;
    return 0;
}

typedef struct {
    int octave;
    int scale_idx;
    float x;         /* octave coordinates */
    float y;
    float s;         /* refined scale index */
    float sigma_oct;
    float angle;
    float response;
} raw_kp_t;

static int cmp_raw_kp_desc(const void *a, const void *b) {
    float ra = ((const raw_kp_t *)a)->response;
    float rb = ((const raw_kp_t *)b)->response;
    return (rb > ra) - (rb < ra);
}

/* Refine extremum (x, y, s) in DoG stack and check contrast & edge curvature. */
static int refine_extremum(const fimg_t dog[SIFT_DOG_SCALES], int s, int x, int y,
                           float *out_x, float *out_y, float *out_s,
                           float *out_resp) {
    int w = dog[0].w, h = dog[0].h;
    float ox = 0.0f, oy = 0.0f, os = 0.0f;

    int iter;
    for (iter = 0; iter < 5; iter++) {
        if (s < 1 || s >= SIFT_DOG_SCALES - 1 ||
            x < SIFT_BORDER || x >= w - SIFT_BORDER ||
            y < SIFT_BORDER || y >= h - SIFT_BORDER)
            return -1;

        const float *dm = dog[s - 1].data;
        const float *dc = dog[s].data;
        const float *dp = dog[s + 1].data;
        int idx = y * w + x;
        float v = dc[idx];

        float dx = 0.5f * (dc[idx + 1] - dc[idx - 1]);
        float dy = 0.5f * (dc[idx + w] - dc[idx - w]);
        float ds = 0.5f * (dp[idx] - dm[idx]);

        float dxx = dc[idx + 1] + dc[idx - 1] - 2.0f * v;
        float dyy = dc[idx + w] + dc[idx - w] - 2.0f * v;
        float dss = dp[idx] + dm[idx] - 2.0f * v;
        float dxy = 0.25f * (dc[idx + w + 1] - dc[idx + w - 1] -
                             dc[idx - w + 1] + dc[idx - w - 1]);
        float dxs = 0.25f * (dp[idx + 1] - dp[idx - 1] -
                             dm[idx + 1] + dm[idx - 1]);
        float dys = 0.25f * (dp[idx + w] - dp[idx - w] -
                             dm[idx + w] + dm[idx - w]);

        float H[3][3] = {
            { dxx, dxy, dxs },
            { dxy, dyy, dys },
            { dxs, dys, dss }
        };
        float neg_g[3] = { -dx, -dy, -ds };
        float sol[3];
        if (solve_3x3(H, neg_g, sol) != 0) return -1;

        ox = sol[0];
        oy = sol[1];
        os = sol[2];

        if (fabsf(ox) < 0.5f && fabsf(oy) < 0.5f && fabsf(os) < 0.5f)
            break;

        x += (int)roundf(ox);
        y += (int)roundf(oy);
        s += (int)roundf(os);
    }

    if (iter >= 5) return -1;
    if (s < 1 || s >= SIFT_DOG_SCALES - 1 ||
        x < SIFT_BORDER || x >= w - SIFT_BORDER ||
        y < SIFT_BORDER || y >= h - SIFT_BORDER)
        return -1;

    const float *dm = dog[s - 1].data;
    const float *dc = dog[s].data;
    const float *dp = dog[s + 1].data;
    int idx = y * w + x;
    float v = dc[idx];

    float dx = 0.5f * (dc[idx + 1] - dc[idx - 1]);
    float dy = 0.5f * (dc[idx + w] - dc[idx - w]);
    float ds = 0.5f * (dp[idx] - dm[idx]);

    float contrast = fabsf(v + 0.5f * (dx * ox + dy * oy + ds * os));
    if (contrast < SIFT_CONTRAST_THRESH / (float)SIFT_INTVLS)
        return -1;

    /* 2D Hessian edge rejection */
    float dxx = dc[idx + 1] + dc[idx - 1] - 2.0f * v;
    float dyy = dc[idx + w] + dc[idx - w] - 2.0f * v;
    float dxy = 0.25f * (dc[idx + w + 1] - dc[idx + w - 1] -
                         dc[idx - w + 1] + dc[idx - w - 1]);
    float tr = dxx + dyy;
    float det = dxx * dyy - dxy * dxy;
    float r = SIFT_EDGE_RATIO;
    if (det <= 0.0f || tr * tr * r >= (r + 1.0f) * (r + 1.0f) * det)
        return -1;

    *out_x = (float)x + ox;
    *out_y = (float)y + oy;
    *out_s = (float)s + os;
    *out_resp = contrast;
    return 0;
}

/* Assign dominant orientation(s) to a localized keypoint. */
static void assign_orientations(const fimg_t *gimg, int octave, int s_idx,
                                float kx, float ky, float ks, float resp,
                                raw_kp_t *raw_list, int *raw_count) {
    float sigma_oct = SIFT_SIGMA0 * powf(2.0f, ks / (float)SIFT_INTVLS);
    float sig = 1.5f * sigma_oct;
    int rad = (int)roundf(3.0f * sig);
    int cx = (int)roundf(kx);
    int cy = (int)roundf(ky);
    int w = gimg->w, h = gimg->h;

    float hist[SIFT_ORI_BINS];
    memset(hist, 0, sizeof(hist));
    float inv2s2 = 1.0f / (2.0f * sig * sig);
    const float two_pi = 2.0f * (float)M_PI;

    for (int dy = -rad; dy <= rad; dy++) {
        int py = cy + dy;
        if (py <= 0 || py >= h - 1) continue;
        for (int dx = -rad; dx <= rad; dx++) {
            int px = cx + dx;
            if (px <= 0 || px >= w - 1) continue;

            float gx = gimg->data[py * w + (px + 1)] - gimg->data[py * w + (px - 1)];
            float gy = gimg->data[(py + 1) * w + px] - gimg->data[(py - 1) * w + px];
            float mag = sqrtf(gx * gx + gy * gy);
            float ang = atan2f(gy, gx);
            if (ang < 0.0f) ang += two_pi;

            float weight = expf(-(float)(dx * dx + dy * dy) * inv2s2);
            int bin = (int)floorf(ang * (float)SIFT_ORI_BINS / two_pi) % SIFT_ORI_BINS;
            if (bin < 0) bin += SIFT_ORI_BINS;
            hist[bin] += weight * mag;
        }
    }

    /* Smooth circular orientation histogram twice. */
    for (int pass = 0; pass < 2; pass++) {
        float tmp[SIFT_ORI_BINS];
        for (int i = 0; i < SIFT_ORI_BINS; i++) {
            int m2 = (i + SIFT_ORI_BINS - 2) % SIFT_ORI_BINS;
            int m1 = (i + SIFT_ORI_BINS - 1) % SIFT_ORI_BINS;
            int p1 = (i + 1) % SIFT_ORI_BINS;
            int p2 = (i + 2) % SIFT_ORI_BINS;
            tmp[i] = (hist[m2] + 4.0f * hist[m1] + 6.0f * hist[i] +
                      4.0f * hist[p1] + hist[p2]) / 16.0f;
        }
        memcpy(hist, tmp, sizeof(hist));
    }

    float max_val = 0.0f;
    for (int i = 0; i < SIFT_ORI_BINS; i++)
        if (hist[i] > max_val) max_val = hist[i];
    if (max_val <= 1e-8f) return;

    float thresh = SIFT_ORI_PEAK_RATIO * max_val;
    for (int i = 0; i < SIFT_ORI_BINS; i++) {
        int prev = (i + SIFT_ORI_BINS - 1) % SIFT_ORI_BINS;
        int next = (i + 1) % SIFT_ORI_BINS;
        if (hist[i] > hist[prev] && hist[i] >= hist[next] && hist[i] >= thresh) {
            if (*raw_count >= SIFT_MAX_RAW_KP) return;
            float denom = hist[prev] - 2.0f * hist[i] + hist[next];
            float interp = (fabsf(denom) > 1e-8f)
                           ? 0.5f * (hist[prev] - hist[next]) / denom
                           : 0.0f;
            float bin_f = (float)i + 0.5f + interp;
            while (bin_f < 0.0f) bin_f += (float)SIFT_ORI_BINS;
            while (bin_f >= (float)SIFT_ORI_BINS) bin_f -= (float)SIFT_ORI_BINS;

            raw_kp_t *kp = &raw_list[(*raw_count)++];
            kp->octave = octave;
            kp->scale_idx = s_idx;
            kp->x = kx;
            kp->y = ky;
            kp->s = ks;
            kp->sigma_oct = sigma_oct;
            kp->angle = bin_f * two_pi / (float)SIFT_ORI_BINS;
            kp->response = resp;
        }
    }
}

/* Compute 128-D SIFT descriptor quantized to uint8[128]. */
static void compute_descriptor(const fimg_t *gimg, const raw_kp_t *kp,
                               uint8_t out_desc[GOODIX_MATCH_DESC_LEN]) {
    const int d = SIFT_DESC_WIDTH;
    const int n = SIFT_DESC_BINS;
    const float two_pi = 2.0f * (float)M_PI;
    const float bins_per_rad = (float)n / two_pi;

    float hist[SIFT_DESC_WIDTH * SIFT_DESC_WIDTH * SIFT_DESC_BINS];
    memset(hist, 0, sizeof(hist));

    float cos_t = cosf(kp->angle);
    float sin_t = sinf(kp->angle);
    float hist_width = 3.0f * kp->sigma_oct;
    int rad = (int)roundf(hist_width * 1.41421356f * (float)(d + 1) * 0.5f);
    if (rad > 60) rad = 60;

    int cx = (int)roundf(kp->x);
    int cy = (int)roundf(kp->y);
    int w = gimg->w, h = gimg->h;
    float exp_scale = -1.0f / (0.5f * (float)d * (float)d);

    for (int dy = -rad; dy <= rad; dy++) {
        int py = cy + dy;
        if (py <= 0 || py >= h - 1) continue;
        for (int dx = -rad; dx <= rad; dx++) {
            int px = cx + dx;
            if (px <= 0 || px >= w - 1) continue;

            float fx = ((float)px - kp->x) / hist_width;
            float fy = ((float)py - kp->y) / hist_width;

            /* Rotate sample position into keypoint frame. */
            float c_rot = fx * cos_t + fy * sin_t;
            float r_rot = -fx * sin_t + fy * cos_t;

            float rbin = r_rot + 0.5f * (float)d - 0.5f;
            float cbin = c_rot + 0.5f * (float)d - 0.5f;
            if (rbin <= -1.0f || rbin >= (float)d ||
                cbin <= -1.0f || cbin >= (float)d)
                continue;

            float gx = gimg->data[py * w + (px + 1)] - gimg->data[py * w + (px - 1)];
            float gy = gimg->data[(py + 1) * w + px] - gimg->data[(py - 1) * w + px];
            float mag = sqrtf(gx * gx + gy * gy);
            float ori = atan2f(gy, gx) - kp->angle;
            while (ori < 0.0f) ori += two_pi;
            while (ori >= two_pi) ori -= two_pi;

            float obin = ori * bins_per_rad;
            float weight = expf((r_rot * r_rot + c_rot * c_rot) * exp_scale) * mag;

            int r0 = (int)floorf(rbin);
            int c0 = (int)floorf(cbin);
            int o0 = (int)floorf(obin);
            float dr = rbin - (float)r0;
            float dc = cbin - (float)c0;
            float do_ = obin - (float)o0;

            for (int ri = 0; ri < 2; ri++) {
                int rb = r0 + ri;
                if (rb < 0 || rb >= d) continue;
                float wr = (ri == 0) ? (1.0f - dr) : dr;
                for (int ci = 0; ci < 2; ci++) {
                    int cb = c0 + ci;
                    if (cb < 0 || cb >= d) continue;
                    float wc = (ci == 0) ? (1.0f - dc) : dc;
                    for (int oi = 0; oi < 2; oi++) {
                        int ob = (o0 + oi) % n;
                        if (ob < 0) ob += n;
                        float wo = (oi == 0) ? (1.0f - do_) : do_;
                        hist[(rb * d + cb) * n + ob] += weight * wr * wc * wo;
                    }
                }
            }
        }
    }

    /* L2 normalize, clip at 0.2, re-normalize, quantize to uint8. */
    float norm2 = 0.0f;
    for (int i = 0; i < GOODIX_MATCH_DESC_LEN; i++) norm2 += hist[i] * hist[i];
    float thr = sqrtf(norm2) * 0.2f;
    norm2 = 0.0f;
    for (int i = 0; i < GOODIX_MATCH_DESC_LEN; i++) {
        if (hist[i] > thr) hist[i] = thr;
        norm2 += hist[i] * hist[i];
    }
    float inv_norm = (norm2 > 1e-12f) ? (512.0f / sqrtf(norm2)) : 0.0f;
    for (int i = 0; i < GOODIX_MATCH_DESC_LEN; i++) {
        int v = (int)(hist[i] * inv_norm + 0.5f);
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        out_desc[i] = (uint8_t)v;
    }
}

int goodix_match_extract(const uint8_t *img8, int width, int height,
                         goodix_template_t *out) {
    if (!img8 || !out || width < 32 || height < 32) return -1;
    memset(out, 0, sizeof(*out));
    out->width = width;
    out->height = height;

    /* 1. CLAHE local contrast enhancement. */
    uint8_t *eq = (uint8_t *)malloc((size_t)width * (size_t)height);
    if (!eq) return -1;
    int tx = width / 18;
    int ty = height / 18;
    if (tx < 4) tx = 4;
    if (ty < 4) ty = 4;
    apply_clahe(img8, eq, width, height, tx, ty, 2.5f);

    /* 2. Build Gaussian and DoG pyramids. */
    fimg_t gauss[SIFT_OCTAVES][SIFT_SCALES];
    fimg_t dog[SIFT_OCTAVES][SIFT_DOG_SCALES];
    memset(gauss, 0, sizeof(gauss));
    memset(dog, 0, sizeof(dog));

    /* Precompute incremental sigmas within an octave. */
    float sig_inc[SIFT_SCALES];
    float k = powf(2.0f, 1.0f / (float)SIFT_INTVLS);
    sig_inc[0] = SIFT_SIGMA0;
    for (int s = 1; s < SIFT_SCALES; s++) {
        float prev = SIFT_SIGMA0 * powf(k, (float)(s - 1));
        float curr = prev * k;
        sig_inc[s] = sqrtf(curr * curr - prev * prev);
    }

    int rc = -1;
    fimg_t base2x = { 0, 0, NULL };
    if (upsample_2x(eq, width, height, &base2x) != 0) goto cleanup;

    /* Initial blur from doubled image (assumed sigma 2 * 0.5 = 1.0) to SIGMA0. */
    float sig_init = sqrtf(SIFT_SIGMA0 * SIFT_SIGMA0 -
                           4.0f * SIFT_INIT_SIGMA * SIFT_INIT_SIGMA);

    int built_octaves = 0;
    for (int o = 0; o < SIFT_OCTAVES; o++) {
        if (o == 0) {
            if (fimg_alloc(&gauss[0][0], base2x.w, base2x.h) != 0) goto cleanup;
            if (gaussian_blur(&base2x, &gauss[0][0], sig_init) != 0) goto cleanup;
        } else {
            if (downsample_2x(&gauss[o - 1][SIFT_INTVLS], &gauss[o][0]) != 0)
                break;
        }
        built_octaves++;

        int ow = gauss[o][0].w, oh = gauss[o][0].h;
        for (int s = 1; s < SIFT_SCALES; s++) {
            if (fimg_alloc(&gauss[o][s], ow, oh) != 0) goto cleanup;
            if (gaussian_blur(&gauss[o][s - 1], &gauss[o][s], sig_inc[s]) != 0)
                goto cleanup;
        }
        for (int s = 0; s < SIFT_DOG_SCALES; s++) {
            if (fimg_alloc(&dog[o][s], ow, oh) != 0) goto cleanup;
            int n = ow * oh;
            for (int i = 0; i < n; i++)
                dog[o][s].data[i] = gauss[o][s + 1].data[i] - gauss[o][s].data[i];
        }
    }

    /* 3. Scale-space extrema detection, refinement, and orientation. */
    raw_kp_t *raw = (raw_kp_t *)malloc(sizeof(raw_kp_t) * SIFT_MAX_RAW_KP);
    if (!raw) goto cleanup;
    int raw_count = 0;
    float prelim_thresh = 0.5f * (SIFT_CONTRAST_THRESH / (float)SIFT_INTVLS);

    for (int o = 0; o < built_octaves; o++) {
        int ow = dog[o][0].w, oh = dog[o][0].h;
        for (int s = 1; s < SIFT_DOG_SCALES - 1; s++) {
            const float *dm = dog[o][s - 1].data;
            const float *dc = dog[o][s].data;
            const float *dp = dog[o][s + 1].data;

            for (int y = SIFT_BORDER; y < oh - SIFT_BORDER; y++) {
                for (int x = SIFT_BORDER; x < ow - SIFT_BORDER; x++) {
                    float val = dc[y * ow + x];
                    if (fabsf(val) < prelim_thresh) continue;

                    int is_max = (val > 0.0f);
                    int is_min = (val < 0.0f);
                    for (int dy = -1; dy <= 1 && (is_max || is_min); dy++) {
                        int row = (y + dy) * ow;
                        for (int dx = -1; dx <= 1 && (is_max || is_min); dx++) {
                            int idx = row + x + dx;
                            float vm = dm[idx], vc = dc[idx], vp = dp[idx];
                            if (is_max) {
                                if (vm >= val || vp >= val ||
                                    ((dx != 0 || dy != 0) && vc >= val))
                                    is_max = 0;
                            }
                            if (is_min) {
                                if (vm <= val || vp <= val ||
                                    ((dx != 0 || dy != 0) && vc <= val))
                                    is_min = 0;
                            }
                        }
                    }
                    if (!is_max && !is_min) continue;

                    float rx, ry, rs, resp;
                    if (refine_extremum(dog[o], s, x, y, &rx, &ry, &rs, &resp) != 0)
                        continue;

                    int gs = (int)roundf(rs);
                    if (gs < 1) gs = 1;
                    if (gs >= SIFT_SCALES - 1) gs = SIFT_SCALES - 2;
                    assign_orientations(&gauss[o][gs], o, gs, rx, ry, rs, resp,
                                        raw, &raw_count);
                }
            }
        }
    }

    /* 4. Keep strongest keypoints and compute 128-D descriptors. */
    if (raw_count > GOODIX_MATCH_MAX_KEYPOINTS) {
        qsort(raw, (size_t)raw_count, sizeof(raw_kp_t), cmp_raw_kp_desc);
        raw_count = GOODIX_MATCH_MAX_KEYPOINTS;
    }

    for (int i = 0; i < raw_count; i++) {
        const raw_kp_t *rk = &raw[i];
        float oct_scale = 0.5f * (float)(1 << rk->octave);
        goodix_keypoint_t *dst = &out->kp[out->num_kp++];
        dst->x = rk->x * oct_scale;
        dst->y = rk->y * oct_scale;
        dst->size = rk->sigma_oct * oct_scale;
        dst->angle = rk->angle;
        dst->response = rk->response;
        compute_descriptor(&gauss[rk->octave][rk->scale_idx], rk, dst->desc);
    }

    free(raw);
    rc = out->num_kp;

cleanup:
    fimg_free(&base2x);
    for (int o = 0; o < SIFT_OCTAVES; o++) {
        for (int s = 0; s < SIFT_SCALES; s++) fimg_free(&gauss[o][s]);
        for (int s = 0; s < SIFT_DOG_SCALES; s++) fimg_free(&dog[o][s]);
    }
    free(eq);
    return rc;
}

/* ------------------------------------------------------------------ */
/* Matching & 2D rigid-transform geometric consensus                   */
/* ------------------------------------------------------------------ */

typedef struct {
    int p_idx;
    int e_idx;
    int dist2;
    float ratio;
} cand_match_t;

static int cmp_cand_ratio(const void *a, const void *b) {
    float ra = ((const cand_match_t *)a)->ratio;
    float rb = ((const cand_match_t *)b)->ratio;
    return (ra > rb) - (ra < rb);
}

static inline float wrap_angle(float a) {
    const float pi = (float)M_PI;
    const float two_pi = 2.0f * pi;
    while (a > pi) a -= two_pi;
    while (a <= -pi) a += two_pi;
    return a;
}

static inline int desc_dist2(const uint8_t a[GOODIX_MATCH_DESC_LEN],
                             const uint8_t b[GOODIX_MATCH_DESC_LEN]) {
    int sum = 0;
    for (int i = 0; i < GOODIX_MATCH_DESC_LEN; i++) {
        int d = (int)a[i] - (int)b[i];
        sum += d * d;
    }
    return sum;
}

/* Count spatially distinct 1-to-1 inliers for a rigid transform (theta, tx, ty). */
static int count_rigid_inliers(const goodix_template_t *probe,
                               const goodix_template_t *enrolled,
                               const cand_match_t *cands, int n_cands,
                               float cos_t, float sin_t, float theta,
                               float tx, float ty) {
    const float tol2 = MATCH_POS_TOL_PX * MATCH_POS_TOL_PX;
    uint8_t used_e[GOODIX_MATCH_MAX_KEYPOINTS];
    memset(used_e, 0, (size_t)enrolled->num_kp);

    float inlier_x[MATCH_MAX_CANDIDATES];
    float inlier_y[MATCH_MAX_CANDIDATES];
    int count = 0;

    for (int k = 0; k < n_cands; k++) {
        int pi = cands[k].p_idx;
        int ei = cands[k].e_idx;
        if (used_e[ei]) continue;

        const goodix_keypoint_t *pk = &probe->kp[pi];
        const goodix_keypoint_t *ek = &enrolled->kp[ei];

        /* Scale ratio consistency (same physical sensor -> ~1:1). */
        float sr = (pk->size > 1e-4f) ? (ek->size / pk->size) : 1.0f;
        if (sr < MATCH_SCALE_MIN || sr > MATCH_SCALE_MAX) continue;

        /* Orientation consistency. */
        float da = fabsf(wrap_angle((ek->angle - pk->angle) - theta));
        if (da > MATCH_ANGLE_TOL_RAD) continue;

        /* Position consistency under rigid transform. */
        float px_t = cos_t * pk->x - sin_t * pk->y + tx;
        float py_t = sin_t * pk->x + cos_t * pk->y + ty;
        float dx = px_t - ek->x;
        float dy = py_t - ek->y;
        if (dx * dx + dy * dy > tol2) continue;

        /* Spatial deduplication: don't double-count co-located keypoints. */
        int dup = 0;
        for (int u = 0; u < count; u++) {
            float ux = pk->x - inlier_x[u];
            float uy = pk->y - inlier_y[u];
            if (ux * ux + uy * uy < MATCH_DEDUP_DIST_SQ) {
                dup = 1;
                break;
            }
        }
        if (dup) continue;

        used_e[ei] = 1;
        inlier_x[count] = pk->x;
        inlier_y[count] = pk->y;
        count++;
    }
    return count;
}

static int match_score_one_way(const goodix_template_t *probe,
                               const goodix_template_t *enrolled) {
    if (!probe || !enrolled || probe->num_kp < 2 || enrolled->num_kp < 2)
        return 0;

    cand_match_t cands[MATCH_MAX_CANDIDATES];
    int n_cands = 0;
    const float ratio2 = MATCH_RATIO_THRESH * MATCH_RATIO_THRESH;

    /* Lowe's ratio test: probe -> enrolled. */
    for (int i = 0; i < probe->num_kp && n_cands < MATCH_MAX_CANDIDATES; i++) {
        int best_d2 = 0x7FFFFFFF, second_d2 = 0x7FFFFFFF;
        int best_j = -1;
        for (int j = 0; j < enrolled->num_kp; j++) {
            int d2 = desc_dist2(probe->kp[i].desc, enrolled->kp[j].desc);
            if (d2 < best_d2) {
                second_d2 = best_d2;
                best_d2 = d2;
                best_j = j;
            } else if (d2 < second_d2) {
                second_d2 = d2;
            }
        }
        if (best_j >= 0 && second_d2 > 0 &&
            (float)best_d2 < ratio2 * (float)second_d2) {
            cands[n_cands].p_idx = i;
            cands[n_cands].e_idx = best_j;
            cands[n_cands].dist2 = best_d2;
            cands[n_cands].ratio = (float)best_d2 / (float)second_d2;
            n_cands++;
        }
    }

    if (n_cands < 2) return n_cands;

    /* Sort best-ratio matches first so 1-to-1 deduplication prefers strongest. */
    qsort(cands, (size_t)n_cands, sizeof(cand_match_t), cmp_cand_ratio);

    int best_score = 0;

    /* 1-point hypotheses using each keypoint's orientation. */
    for (int i = 0; i < n_cands; i++) {
        const goodix_keypoint_t *pi = &probe->kp[cands[i].p_idx];
        const goodix_keypoint_t *ei = &enrolled->kp[cands[i].e_idx];
        float theta = wrap_angle(ei->angle - pi->angle);
        float c = cosf(theta), s = sinf(theta);
        float tx = ei->x - (c * pi->x - s * pi->y);
        float ty = ei->y - (s * pi->x + c * pi->y);
        int sc = count_rigid_inliers(probe, enrolled, cands, n_cands,
                                     c, s, theta, tx, ty);
        if (sc > best_score) best_score = sc;
    }

    /* 2-point hypotheses for exact rotation without relying on single-keypoint
     * orientation accuracy. Cap pairs to top 80 candidates (<= 3160 pairs). */
    int pair_lim = n_cands < 80 ? n_cands : 80;
    for (int i = 0; i < pair_lim; i++) {
        const goodix_keypoint_t *pi = &probe->kp[cands[i].p_idx];
        const goodix_keypoint_t *ei = &enrolled->kp[cands[i].e_idx];
        for (int j = i + 1; j < pair_lim; j++) {
            if (cands[i].e_idx == cands[j].e_idx) continue;
            const goodix_keypoint_t *pj = &probe->kp[cands[j].p_idx];
            const goodix_keypoint_t *ej = &enrolled->kp[cands[j].e_idx];

            float dpx = pj->x - pi->x, dpy = pj->y - pi->y;
            float dqx = ej->x - ei->x, dqy = ej->y - ei->y;
            float dp = sqrtf(dpx * dpx + dpy * dpy);
            float dq = sqrtf(dqx * dqx + dqy * dqy);
            if (dp < 8.0f || dq < 8.0f) continue;

            /* Pairwise Euclidean distance must be preserved under rigid motion. */
            if (fabsf(dp - dq) > MATCH_POS_TOL_PX) continue;

            float theta = wrap_angle(atan2f(dqy, dqx) - atan2f(dpy, dpx));
            float c = cosf(theta), s = sinf(theta);
            float pmx = 0.5f * (pi->x + pj->x), pmy = 0.5f * (pi->y + pj->y);
            float emx = 0.5f * (ei->x + ej->x), emy = 0.5f * (ei->y + ej->y);
            float tx = emx - (c * pmx - s * pmy);
            float ty = emy - (s * pmx + c * pmy);

            int sc = count_rigid_inliers(probe, enrolled, cands, n_cands,
                                         c, s, theta, tx, ty);
            if (sc > best_score) best_score = sc;
        }
    }

    return best_score;
}

int goodix_match_score(const goodix_template_t *probe,
                       const goodix_template_t *enrolled) {
    int fwd = match_score_one_way(probe, enrolled);
    int rev = match_score_one_way(enrolled, probe);
    return fwd > rev ? fwd : rev;
}

int goodix_match_find(const goodix_template_t *probe,
                      const goodix_template_t *gallery, int count,
                      int early_threshold, int *out_best_idx) {
    int best = 0;
    int best_idx = -1;
    for (int i = 0; i < count; i++) {
        int fwd = match_score_one_way(probe, &gallery[i]);
        if (early_threshold > 0 && fwd >= early_threshold) {
            if (out_best_idx) *out_best_idx = i;
            return fwd;
        }
        int rev = match_score_one_way(&gallery[i], probe);
        int sc = fwd > rev ? fwd : rev;
        if (sc > best) {
            best = sc;
            best_idx = i;
        }
        if (early_threshold > 0 && sc >= early_threshold) {
            if (out_best_idx) *out_best_idx = i;
            return sc;
        }
    }
    if (out_best_idx) *out_best_idx = best_idx;
    return best;
}

int goodix_match_best(const goodix_template_t *probe,
                      const goodix_template_t *gallery, int count,
                      int *out_best_idx) {
    return goodix_match_find(probe, gallery, count, 0, out_best_idx);
}

/* ------------------------------------------------------------------ */
/* Binary serialization                                                */
/* ------------------------------------------------------------------ */

static void put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint32_t get_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void put_f32le(uint8_t *p, float v) {
    uint32_t u = 0;
    memcpy(&u, &v, sizeof(u));
    put_u32le(p, u);
}

static float get_f32le(const uint8_t *p) {
    uint32_t u = get_u32le(p);
    float v = 0.0f;
    memcpy(&v, &u, sizeof(v));
    return v;
}

int goodix_match_save_templates(const char *path,
                                const goodix_template_t *tmpls, int count) {
    if (!path || !tmpls || count <= 0) return -1;
    FILE *f = fopen(path, "wb");
    if (!f) return -1;

    uint8_t hdr[12];
    memcpy(hdr, GOODIX_MATCH_TEMPLATE_MAGIC, 4);
    put_u32le(hdr + 4, GOODIX_MATCH_TEMPLATE_VER);
    put_u32le(hdr + 8, (uint32_t)count);
    if (fwrite(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) {
        fclose(f);
        return -1;
    }

    for (int t = 0; t < count; t++) {
        int n = tmpls[t].num_kp;
        if (n < 0) n = 0;
        if (n > GOODIX_MATCH_MAX_KEYPOINTS) n = GOODIX_MATCH_MAX_KEYPOINTS;

        uint8_t thdr[12];
        put_u32le(thdr + 0, (uint32_t)tmpls[t].width);
        put_u32le(thdr + 4, (uint32_t)tmpls[t].height);
        put_u32le(thdr + 8, (uint32_t)n);
        if (fwrite(thdr, 1, sizeof(thdr), f) != sizeof(thdr)) {
            fclose(f);
            return -1;
        }

        for (int k = 0; k < n; k++) {
            uint8_t rec[20 + GOODIX_MATCH_DESC_LEN];
            put_f32le(rec + 0, tmpls[t].kp[k].x);
            put_f32le(rec + 4, tmpls[t].kp[k].y);
            put_f32le(rec + 8, tmpls[t].kp[k].size);
            put_f32le(rec + 12, tmpls[t].kp[k].angle);
            put_f32le(rec + 16, tmpls[t].kp[k].response);
            memcpy(rec + 20, tmpls[t].kp[k].desc, GOODIX_MATCH_DESC_LEN);
            if (fwrite(rec, 1, sizeof(rec), f) != sizeof(rec)) {
                fclose(f);
                return -1;
            }
        }
    }

    fclose(f);
    return 0;
}

int goodix_match_load_templates(const char *path,
                                goodix_template_t *tmpls, int max_count,
                                int *out_count) {
    if (!path || !tmpls || max_count <= 0 || !out_count) return -1;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;

    uint8_t hdr[12];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr) ||
        memcmp(hdr, GOODIX_MATCH_TEMPLATE_MAGIC, 4) != 0 ||
        get_u32le(hdr + 4) != GOODIX_MATCH_TEMPLATE_VER) {
        fclose(f);
        return -1;
    }

    int count = (int)get_u32le(hdr + 8);
    if (count <= 0 || count > max_count) {
        fclose(f);
        return -1;
    }

    for (int t = 0; t < count; t++) {
        memset(&tmpls[t], 0, sizeof(tmpls[t]));
        uint8_t thdr[12];
        if (fread(thdr, 1, sizeof(thdr), f) != sizeof(thdr)) {
            fclose(f);
            return -1;
        }
        tmpls[t].width = (int)get_u32le(thdr + 0);
        tmpls[t].height = (int)get_u32le(thdr + 4);
        int n = (int)get_u32le(thdr + 8);
        if (n < 0 || n > GOODIX_MATCH_MAX_KEYPOINTS) {
            fclose(f);
            return -1;
        }
        tmpls[t].num_kp = n;

        for (int k = 0; k < n; k++) {
            uint8_t rec[20 + GOODIX_MATCH_DESC_LEN];
            if (fread(rec, 1, sizeof(rec), f) != sizeof(rec)) {
                fclose(f);
                return -1;
            }
            tmpls[t].kp[k].x = get_f32le(rec + 0);
            tmpls[t].kp[k].y = get_f32le(rec + 4);
            tmpls[t].kp[k].size = get_f32le(rec + 8);
            tmpls[t].kp[k].angle = get_f32le(rec + 12);
            tmpls[t].kp[k].response = get_f32le(rec + 16);
            memcpy(tmpls[t].kp[k].desc, rec + 20, GOODIX_MATCH_DESC_LEN);
        }
    }

    fclose(f);
    *out_count = count;
    return 0;
}
