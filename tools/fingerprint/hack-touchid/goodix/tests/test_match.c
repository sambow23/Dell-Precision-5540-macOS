/*
 * test_match.c
 *
 * Self-contained unit tests for goodix_match.c (CLAHE + DoG/SIFT + 2D rigid
 * geometric consensus + template serialization). Runs with no hardware or
 * external files attached.
 *
 * Build & run (from repo root):
 *   clang -O2 -Wall -Wextra -Igoodix goodix/tests/test_match.c \
 *         goodix/goodix_match.c -lm -o /tmp/test_match && /tmp/test_match
 */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "goodix_match.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define W 108
#define H 88

static int g_failures = 0;

static void check(const char *name, int cond, const char *detail) {
    if (!cond) {
        fprintf(stderr, "FAIL %s (%s)\n", name, detail ? detail : "");
        g_failures++;
    } else {
        printf("PASS %s (%s)\n", name, detail ? detail : "");
    }
}

/* Deterministic synthetic 108x88 ridge+pore texture with distinct local features. */
static void gen_finger_pattern(uint8_t *out, uint32_t seed,
                               float shift_x, float shift_y, float rot_deg,
                               int noise_amp) {
    float rad = rot_deg * (float)M_PI / 180.0f;
    float c = cosf(rad), s = sinf(rad);
    float cx = W * 0.5f, cy = H * 0.5f;

    /* Seeded pore / minutia blob centers so local descriptors are distinct. */
    float bx[28], by[28], bs[28], ba[28];
    uint32_t rng = seed;
    for (int i = 0; i < 28; i++) {
        rng = rng * 1664525u + 1013904223u;
        bx[i] = 10.0f + (float)(rng % (W - 20));
        rng = rng * 1664525u + 1013904223u;
        by[i] = 10.0f + (float)(rng % (H - 20));
        rng = rng * 1664525u + 1013904223u;
        bs[i] = 1.6f + 0.01f * (float)(rng % 160);
        rng = rng * 1664525u + 1013904223u;
        ba[i] = ((rng & 1) ? 1.0f : -1.0f) * (35.0f + (float)(rng % 45));
    }

    uint32_t nrng = seed ^ 0x9E3779B9u;
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            float dx = (float)x - cx - shift_x;
            float dy = (float)y - cy - shift_y;
            float u = c * dx + s * dy + cx;
            float v = -s * dx + c * dy + cy;

            /* Curved ridge field */
            float phase = 0.72f * v + 4.5f * sinf(0.055f * u + (float)(seed & 7)) +
                          0.008f * (u - cx) * (u - cx);
            float val = 128.0f + 55.0f * sinf(phase);

            /* Local ridge interruptions / pores */
            for (int i = 0; i < 28; i++) {
                float du = u - bx[i];
                float dv = v - by[i];
                float d2 = du * du + dv * dv;
                if (d2 < 36.0f) {
                    val += ba[i] * expf(-d2 / (2.0f * bs[i] * bs[i]));
                }
            }

            if (noise_amp > 0) {
                nrng = nrng * 1664525u + 1013904223u;
                int n = (int)((nrng >> 16) % (uint32_t)(2 * noise_amp + 1)) - noise_amp;
                val += (float)n;
            }

            int iv = (int)(val + 0.5f);
            if (iv < 0) iv = 0;
            if (iv > 255) iv = 255;
            out[y * W + x] = (uint8_t)iv;
        }
    }
}

static void flip_h(const uint8_t *src, uint8_t *dst) {
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            dst[y * W + (W - 1 - x)] = src[y * W + x];
}

int main(void) {
    char msg[128];

    /* 1. Blank image -> 0 keypoints */
    uint8_t blank[W * H];
    memset(blank, 200, sizeof(blank));
    goodix_template_t t_blank;
    int kp_blank = goodix_match_extract(blank, W, H, &t_blank);
    snprintf(msg, sizeof(msg), "kp=%d", kp_blank);
    check("blank_image_no_kp", kp_blank == 0, msg);

    /* 2. Synthetic genuine vs transformed vs impostors */
    uint8_t f1_base[W * H], f1_moved[W * H], f1_mirror[W * H], f2_other[W * H];
    gen_finger_pattern(f1_base,  1001u,  0.0f,  0.0f,  0.0f, 3);
    gen_finger_pattern(f1_moved, 1001u,  5.5f, -3.5f, 12.0f, 6);
    flip_h(f1_base, f1_mirror);
    gen_finger_pattern(f2_other, 2029u,  0.0f,  0.0f,  0.0f, 3);

    goodix_template_t t_base, t_moved, t_mirror, t_other;
    int kp_base  = goodix_match_extract(f1_base,  W, H, &t_base);
    int kp_moved = goodix_match_extract(f1_moved, W, H, &t_moved);
    int kp_mirr  = goodix_match_extract(f1_mirror, W, H, &t_mirror);
    int kp_other = goodix_match_extract(f2_other, W, H, &t_other);

    snprintf(msg, sizeof(msg), "base=%d moved=%d mirr=%d other=%d",
             kp_base, kp_moved, kp_mirr, kp_other);
    check("extract_keypoints", kp_base >= 40 && kp_moved >= 40, msg);

    int sc_self  = goodix_match_score(&t_base, &t_base);
    int sc_moved = goodix_match_score(&t_base, &t_moved);
    int sc_mirr  = goodix_match_score(&t_base, &t_mirror);
    int sc_other = goodix_match_score(&t_base, &t_other);

    snprintf(msg, sizeof(msg), "score=%d (kp=%d)", sc_self, kp_base);
    check("self_match_high", sc_self >= 25 && sc_self >= kp_base / 2, msg);

    snprintf(msg, sizeof(msg), "score=%d (thresh=%d)", sc_moved, GOODIX_MATCH_DEFAULT_THRESHOLD);
    check("shifted_rotated_noisy_match", sc_moved >= GOODIX_MATCH_DEFAULT_THRESHOLD, msg);

    snprintf(msg, sizeof(msg), "score=%d", sc_mirr);
    check("mirror_impostor_rejected", sc_mirr < GOODIX_MATCH_DEFAULT_THRESHOLD, msg);

    snprintf(msg, sizeof(msg), "score=%d", sc_other);
    check("different_finger_rejected", sc_other < GOODIX_MATCH_DEFAULT_THRESHOLD, msg);

    /* 3. Gallery match_best */
    goodix_template_t gallery[2] = { t_other, t_base };
    int best_idx = -1;
    int best_sc = goodix_match_best(&t_moved, gallery, 2, &best_idx);
    snprintf(msg, sizeof(msg), "best_idx=%d score=%d", best_idx, best_sc);
    check("gallery_best_index", best_idx == 1 && best_sc == sc_moved, msg);

    /* 4. Binary save / load round-trip */
    const char *tmp_path = "/tmp/goodix_test_tmpl.bin";
    int save_rc = goodix_match_save_templates(tmp_path, gallery, 2);
    check("save_templates", save_rc == 0, tmp_path);

    goodix_template_t loaded[4];
    int loaded_n = 0;
    int load_rc = goodix_match_load_templates(tmp_path, loaded, 4, &loaded_n);
    int eq = (load_rc == 0 && loaded_n == 2 &&
              memcmp(&loaded[0], &gallery[0], sizeof(goodix_template_t)) == 0 &&
              memcmp(&loaded[1], &gallery[1], sizeof(goodix_template_t)) == 0);
    snprintf(msg, sizeof(msg), "rc=%d count=%d", load_rc, loaded_n);
    check("load_templates_exact_roundtrip", eq, msg);

    /* Corrupt magic must be rejected. */
    FILE *cf = fopen(tmp_path, "wb");
    if (cf) {
        fwrite("BAD!12345678", 1, 12, cf);
        fclose(cf);
    }
    int bad_rc = goodix_match_load_templates(tmp_path, loaded, 4, &loaded_n);
    check("reject_corrupt_template", bad_rc != 0, "bad magic");
    unlink(tmp_path);

    if (g_failures) {
        fprintf(stderr, "\n%d test(s) FAILED\n", g_failures);
        return 1;
    }
    printf("\nAll Goodix matcher tests passed.\n");
    return 0;
}
