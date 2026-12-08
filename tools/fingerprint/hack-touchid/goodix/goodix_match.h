/*
 * goodix_match.h
 *
 * Self-contained BSD-3-Clause keypoint matcher for small-area capacitive
 * fingerprint sensors (108x88 Goodix HTK32 / 53x5).
 *
 * Small-area (~5x4 mm) frames do not contain enough ridge endings or
 * bifurcations for NBIS mindtct/bozorth3 (which typically finds 1-8 minutiae
 * at 108x88). This module implements a standalone, zero-dependency pipeline:
 *   1. CLAHE local contrast enhancement
 *   2. Multi-scale DoG keypoint detection with sub-pixel refinement (Lowe 2004)
 *   3. Rotation-invariant 128-D gradient descriptors (quantized uint8)
 *   4. Lowe ratio test + 2D rigid-transform geometric inlier consensus
 */

#ifndef GOODIX_MATCH_H
#define GOODIX_MATCH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GOODIX_MATCH_MAX_KEYPOINTS   256
#define GOODIX_MATCH_DESC_LEN        128
#define GOODIX_MATCH_TEMPLATE_MAGIC  "G53M"
#define GOODIX_MATCH_TEMPLATE_VER    1

/* Recommended default verification threshold (spatially distinct rigid-
 * transform inliers). Empirically calibrated on 108x88 Goodix 5395 captures
 * (impostors <= 4, genuine cross-press 13-26); callers can override. */
#define GOODIX_MATCH_DEFAULT_THRESHOLD 10
#define GOODIX_MATCH_MIN_ENROLL_KP     25

typedef struct {
    float x;                                   /* coordinate in input image */
    float y;
    float size;                                /* effective scale sigma */
    float angle;                               /* dominant orientation [0, 2*pi) */
    float response;                            /* |DoG| peak strength */
    uint8_t desc[GOODIX_MATCH_DESC_LEN];       /* quantized 128-D SIFT descriptor */
} goodix_keypoint_t;

typedef struct {
    int width;
    int height;
    int num_kp;
    goodix_keypoint_t kp[GOODIX_MATCH_MAX_KEYPOINTS];
} goodix_template_t;

/* Extract keypoints and 128-D descriptors from an 8-bit grayscale image.
 * Returns number of keypoints extracted (>= 0), or -1 on invalid input / OOM. */
int goodix_match_extract(const uint8_t *img8, int width, int height,
                         goodix_template_t *out);

/* Match a probe template against an enrolled template using Lowe's ratio test
 * followed by 2D rigid-transform geometric consensus (translation + rotation,
 * scale constrained near 1.0, spatially deduplicated inliers).
 *
 * Returns the number of geometrically consistent inliers (>= 0). Higher is
 * a stronger match. */
int goodix_match_score(const goodix_template_t *probe,
                       const goodix_template_t *enrolled);

/* Match a probe against an array of enrolled templates; returns the maximum
 * score across all templates, and optionally writes the winning index. */
int goodix_match_best(const goodix_template_t *probe,
                      const goodix_template_t *gallery, int count,
                      int *out_best_idx);

/* Early-exit variant of goodix_match_best(): stops immediately as soon as any
 * gallery template scores >= early_threshold (when early_threshold > 0), also
 * skipping the reverse direction if the forward pass already meets threshold. */
int goodix_match_find(const goodix_template_t *probe,
                      const goodix_template_t *gallery, int count,
                      int early_threshold, int *out_best_idx);

/* Serialize/deserialize a single template or multi-template gallery to disk.
 * Returns 0 on success, -1 on error. */
int goodix_match_save_templates(const char *path,
                                const goodix_template_t *tmpls, int count);
int goodix_match_load_templates(const char *path,
                                goodix_template_t *tmpls, int max_count,
                                int *out_count);

#ifdef __cplusplus
}
#endif

#endif /* GOODIX_MATCH_H */
