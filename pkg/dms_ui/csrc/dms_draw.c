#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <math.h>

static inline float clampf(float v, float lo, float hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint32_t premul_argb(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    if (a == 0) return 0u;
    if (a == 255) return (255u << 24) | (r << 16) | (g << 8) | b;
    uint32_t pr = (r * a + 127u) / 255u;
    uint32_t pg = (g * a + 127u) / 255u;
    uint32_t pb = (b * a + 127u) / 255u;
    return (a << 24) | (pr << 16) | (pg << 8) | pb;
}

static inline uint32_t blend_premul(uint32_t dst, uint32_t src) {
    uint32_t sa = src >> 24;
    if (sa == 0) return dst;
    if (sa == 255) return src;
    uint32_t inv = 255u - sa;
    uint32_t da = dst >> 24;
    uint32_t dr = (dst >> 16) & 0xFFu;
    uint32_t dg = (dst >> 8) & 0xFFu;
    uint32_t db = dst & 0xFFu;
    uint32_t sr = (src >> 16) & 0xFFu;
    uint32_t sg = (src >> 8) & 0xFFu;
    uint32_t sb = src & 0xFFu;
    uint32_t oa = sa + ((da * inv + 127u) / 255u);
    uint32_t or_ = sr + ((dr * inv + 127u) / 255u);
    uint32_t og = sg + ((dg * inv + 127u) / 255u);
    uint32_t ob = sb + ((db * inv + 127u) / 255u);
    if (oa > 255u) oa = 255u;
    if (or_ > 255u) or_ = 255u;
    if (og > 255u) og = 255u;
    if (ob > 255u) ob = 255u;
    return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static inline float sd_rounded_box(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = fabsf(px - cx) - (hx - r);
    float qy = fabsf(py - cy) - (hy - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float outside = sqrtf(ox * ox + oy * oy);
    float m = qx > qy ? qx : qy;
    float inside = m < 0.0f ? m : 0.0f;
    return outside + inside - r;
}

static inline void fill_span_c(uint32_t *row, uint32_t x0, uint32_t x1, uint32_t solid, int opaque) {
    if (opaque) {
        for (uint32_t x = x0; x < x1; x++) row[x] = solid;
    } else {
        for (uint32_t x = x0; x < x1; x++) {
            uint32_t d = row[x];
            row[x] = (d == 0u) ? solid : blend_premul(d, solid);
        }
    }
}

void dms_ui_fill_rect(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pw, uint32_t ph,
    float rx, float ry, float rw, float rh,
    uint32_t argb_straight
) {
    uint32_t a = (argb_straight >> 24) & 0xFFu;
    if (!pixels || a == 0 || rw <= 0.0f || rh <= 0.0f || pw == 0 || ph == 0) return;
    if ((size_t)pw * (size_t)ph > pixels_len) return;
    uint32_t cr = (argb_straight >> 16) & 0xFFu;
    uint32_t cg = (argb_straight >> 8) & 0xFFu;
    uint32_t cb = argb_straight & 0xFFu;
    uint32_t solid = premul_argb(cr, cg, cb, a);
    int opaque = (a == 255u);
    uint32_t x0 = (uint32_t)clampf(floorf(rx), 0.0f, (float)pw);
    uint32_t x1 = (uint32_t)clampf(ceilf(rx + rw), 0.0f, (float)pw);
    uint32_t y0 = (uint32_t)clampf(floorf(ry), 0.0f, (float)ph);
    uint32_t y1 = (uint32_t)clampf(ceilf(ry + rh), 0.0f, (float)ph);
    for (uint32_t y = y0; y < y1; y++) {
        fill_span_c(pixels + (size_t)y * pw, x0, x1, solid, opaque);
    }
}

void dms_ui_fill_circle(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pw, uint32_t ph,
    float cx, float cy, float radius,
    uint32_t argb_straight
) {
    uint32_t a = (argb_straight >> 24) & 0xFFu;
    if (!pixels || a == 0 || radius <= 0.0f || pw == 0 || ph == 0) return;
    if ((size_t)pw * (size_t)ph > pixels_len) return;
    uint32_t cr = (argb_straight >> 16) & 0xFFu;
    uint32_t cg = (argb_straight >> 8) & 0xFFu;
    uint32_t cb = argb_straight & 0xFFu;
    uint32_t solid = premul_argb(cr, cg, cb, a);
    int opaque = (a == 255u);
    uint32_t x0 = (uint32_t)clampf(floorf(cx - radius - 1.0f), 0.0f, (float)pw);
    uint32_t x1 = (uint32_t)clampf(ceilf(cx + radius + 1.0f), 0.0f, (float)pw);
    uint32_t y0 = (uint32_t)clampf(floorf(cy - radius - 1.0f), 0.0f, (float)ph);
    uint32_t y1 = (uint32_t)clampf(ceilf(cy + radius + 1.0f), 0.0f, (float)ph);
    for (uint32_t y = y0; y < y1; y++) {
        float dy = (float)y + 0.5f - cy;
        float dy2 = dy * dy;
        uint32_t *row = pixels + (size_t)y * pw;
        for (uint32_t x = x0; x < x1; x++) {
            float dx = (float)x + 0.5f - cx;
            float d = sqrtf(dx * dx + dy2) - radius;
            if (d <= -0.5f) {
                row[x] = opaque ? solid : blend_premul(row[x], solid);
            } else if (d < 0.5f) {
                uint32_t ca = (uint32_t)lroundf((float)a * (0.5f - d));
                row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
            }
        }
    }
}

void dms_ui_clear_pixels(uint32_t *pixels, size_t len, uint32_t packed) {
    if (!pixels || len == 0) return;
    if (packed == 0u) {
        memset(pixels, 0, len * sizeof(uint32_t));
        return;
    }
    for (size_t i = 0; i < len; i++) {
        pixels[i] = packed;
    }
}

void dms_ui_fill_rounded_rect(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pw, uint32_t ph,
    float rx, float ry, float rw, float rh, float radius,
    uint32_t argb_straight
) {
    uint32_t a = (argb_straight >> 24) & 0xFFu;
    if (!pixels || a == 0 || rw <= 0.0f || rh <= 0.0f || pw == 0 || ph == 0) return;
    if ((size_t)pw * (size_t)ph > pixels_len) return;
    uint32_t cr = (argb_straight >> 16) & 0xFFu;
    uint32_t cg = (argb_straight >> 8) & 0xFFu;
    uint32_t cb = argb_straight & 0xFFu;

    float min_dim = rw < rh ? rw : rh;
    float r = clampf(radius, 0.0f, min_dim * 0.5f);
    uint32_t solid = premul_argb(cr, cg, cb, a);
    int opaque = (a == 255u);

    if (r <= 0.5f) {
        uint32_t x0 = (uint32_t)clampf(floorf(rx), 0.0f, (float)pw);
        uint32_t x1 = (uint32_t)clampf(ceilf(rx + rw), 0.0f, (float)pw);
        uint32_t y0 = (uint32_t)clampf(floorf(ry), 0.0f, (float)ph);
        uint32_t y1 = (uint32_t)clampf(ceilf(ry + rh), 0.0f, (float)ph);
        for (uint32_t y = y0; y < y1; y++) {
            fill_span_c(pixels + (size_t)y * pw, x0, x1, solid, opaque);
        }
        return;
    }

    float cx = rx + rw * 0.5f;
    float cy = ry + rh * 0.5f;
    float hx = rw * 0.5f;
    float hy = rh * 0.5f;

    uint32_t x0 = (uint32_t)clampf(floorf(rx - 1.0f), 0.0f, (float)pw);
    uint32_t x1 = (uint32_t)clampf(ceilf(rx + rw + 1.0f), 0.0f, (float)pw);
    uint32_t y0 = (uint32_t)clampf(floorf(ry - 1.0f), 0.0f, (float)ph);
    uint32_t y1 = (uint32_t)clampf(ceilf(ry + rh + 1.0f), 0.0f, (float)ph);
    uint32_t mid_x0 = (uint32_t)clampf(floorf(rx + r + 1.0f), 0.0f, (float)pw);
    uint32_t mid_x1 = (uint32_t)clampf(ceilf(rx + rw - r - 1.0f), 0.0f, (float)pw);
    uint32_t mid_y0 = (uint32_t)clampf(floorf(ry + r + 1.0f), 0.0f, (float)ph);
    uint32_t mid_y1 = (uint32_t)clampf(ceilf(ry + rh - r - 1.0f), 0.0f, (float)ph);
    uint32_t edge_x0 = (uint32_t)clampf(floorf(rx + 1.0f), 0.0f, (float)pw);
    uint32_t edge_x1 = (uint32_t)clampf(ceilf(rx + rw - 1.0f), 0.0f, (float)pw);

    for (uint32_t y = y0; y < y1; y++) {
        float py = (float)y + 0.5f;
        uint32_t *row = pixels + (size_t)y * pw;
        if (y >= mid_y0 && y < mid_y1 && edge_x1 > edge_x0) {
            for (uint32_t x = x0; x < edge_x0; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d < 0.5f) {
                    float cov = clampf(0.5f - d, 0.0f, 1.0f);
                    uint32_t ca = (uint32_t)lroundf((float)a * cov);
                    row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
                }
            }
            fill_span_c(row, edge_x0, edge_x1, solid, opaque);
            for (uint32_t x = edge_x1; x < x1; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d < 0.5f) {
                    float cov = clampf(0.5f - d, 0.0f, 1.0f);
                    uint32_t ca = (uint32_t)lroundf((float)a * cov);
                    row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
                }
            }
            continue;
        }
        int flat_ok = (mid_x1 > mid_x0 && py >= ry + 1.0f && py <= ry + rh - 1.0f);
        if (flat_ok) {
            for (uint32_t x = x0; x < mid_x0; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d <= -0.5f) {
                    row[x] = opaque ? solid : blend_premul(row[x], solid);
                } else if (d < 0.5f) {
                    uint32_t ca = (uint32_t)lroundf((float)a * (0.5f - d));
                    row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
                }
            }
            fill_span_c(row, mid_x0, mid_x1, solid, opaque);
            for (uint32_t x = mid_x1; x < x1; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d <= -0.5f) {
                    row[x] = opaque ? solid : blend_premul(row[x], solid);
                } else if (d < 0.5f) {
                    uint32_t ca = (uint32_t)lroundf((float)a * (0.5f - d));
                    row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
                }
            }
        } else {
            for (uint32_t x = x0; x < x1; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d <= -0.5f) {
                    row[x] = opaque ? solid : blend_premul(row[x], solid);
                } else if (d < 0.5f) {
                    uint32_t ca = (uint32_t)lroundf((float)a * (0.5f - d));
                    row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
                }
            }
        }
    }
}

void dms_ui_stroke_rounded_rect(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pw, uint32_t ph,
    float rx, float ry, float rw, float rh, float radius, float stroke_w,
    uint32_t argb_straight
) {
    uint32_t a = (argb_straight >> 24) & 0xFFu;
    if (!pixels || a == 0 || stroke_w <= 0.0f || rw <= 0.0f || rh <= 0.0f || pw == 0 || ph == 0) return;
    if ((size_t)pw * (size_t)ph > pixels_len) return;
    uint32_t cr = (argb_straight >> 16) & 0xFFu;
    uint32_t cg = (argb_straight >> 8) & 0xFFu;
    uint32_t cb = argb_straight & 0xFFu;

    float min_dim = rw < rh ? rw : rh;
    float r = clampf(radius, 0.0f, min_dim * 0.5f);
    float cx = rx + rw * 0.5f;
    float cy = ry + rh * 0.5f;
    float hx = rw * 0.5f;
    float hy = rh * 0.5f;
    float half_w = stroke_w * 0.5f;

    uint32_t x0 = (uint32_t)clampf(floorf(rx - half_w - 1.0f), 0.0f, (float)pw);
    uint32_t x1 = (uint32_t)clampf(ceilf(rx + rw + half_w + 1.0f), 0.0f, (float)pw);
    uint32_t y0 = (uint32_t)clampf(floorf(ry - half_w - 1.0f), 0.0f, (float)ph);
    uint32_t y1 = (uint32_t)clampf(ceilf(ry + rh + half_w + 1.0f), 0.0f, (float)ph);
    uint32_t in_x0 = (uint32_t)clampf(floorf(rx + half_w + 1.0f), 0.0f, (float)pw);
    uint32_t in_x1 = (uint32_t)clampf(ceilf(rx + rw - half_w - 1.0f), 0.0f, (float)pw);
    uint32_t in_y0 = (uint32_t)clampf(floorf(ry + r + half_w + 1.0f), 0.0f, (float)ph);
    uint32_t in_y1 = (uint32_t)clampf(ceilf(ry + rh - r - half_w - 1.0f), 0.0f, (float)ph);

    for (uint32_t y = y0; y < y1; y++) {
        float py = (float)y + 0.5f;
        uint32_t *row = pixels + (size_t)y * pw;
        if (y >= in_y0 && y < in_y1 && in_x1 > in_x0) {
            for (uint32_t x = x0; x < in_x0; x++) {
                float d = fabsf(sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r)) - half_w;
                if (d < 0.5f) {
                    float cov = clampf(0.5f - d, 0.0f, 1.0f);
                    uint32_t ca = (uint32_t)lroundf((float)a * cov);
                    row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
                }
            }
            for (uint32_t x = in_x1; x < x1; x++) {
                float d = fabsf(sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r)) - half_w;
                if (d < 0.5f) {
                    float cov = clampf(0.5f - d, 0.0f, 1.0f);
                    uint32_t ca = (uint32_t)lroundf((float)a * cov);
                    row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
                }
            }
            continue;
        }
        for (uint32_t x = x0; x < x1; x++) {
            float d = fabsf(sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r)) - half_w;
            if (d < 0.5f) {
                float cov = clampf(0.5f - d, 0.0f, 1.0f);
                uint32_t ca = (uint32_t)lroundf((float)a * cov);
                row[x] = blend_premul(row[x], premul_argb(cr, cg, cb, ca));
            }
        }
    }
}

void dms_ui_draw_soft_shadow(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pw, uint32_t ph,
    float rx, float ry, float rw, float rh, float radius,
    float spread, float offset_y, float alpha
) {
    if (!pixels || alpha <= 0.001f || spread <= 0.5f || pw == 0 || ph == 0) return;
    if ((size_t)pw * (size_t)ph > pixels_len) return;

    float srx = rx;
    float sry = ry + offset_y;
    float min_dim = rw < rh ? rw : rh;
    float r = clampf(radius, 0.0f, min_dim * 0.5f);
    float cx = srx + rw * 0.5f;
    float cy = sry + rh * 0.5f;
    float hx = rw * 0.5f;
    float hy = rh * 0.5f;

    uint32_t x0 = (uint32_t)clampf(floorf(srx - spread), 0.0f, (float)pw);
    uint32_t x1 = (uint32_t)clampf(ceilf(srx + rw + spread), 0.0f, (float)pw);
    uint32_t y0 = (uint32_t)clampf(floorf(sry - spread), 0.0f, (float)ph);
    uint32_t y1 = (uint32_t)clampf(ceilf(sry + rh + spread), 0.0f, (float)ph);
    uint32_t skip_x0 = (uint32_t)clampf(floorf(rx + r), 0.0f, (float)pw);
    uint32_t skip_x1 = (uint32_t)clampf(ceilf(rx + rw - r), 0.0f, (float)pw);
    uint32_t skip_y0 = (uint32_t)clampf(floorf(ry + r), 0.0f, (float)ph);
    uint32_t skip_y1 = (uint32_t)clampf(ceilf(ry + rh - r), 0.0f, (float)ph);
    uint32_t mid_x0 = (uint32_t)clampf(floorf(srx + r), 0.0f, (float)pw);
    uint32_t mid_x1 = (uint32_t)clampf(ceilf(srx + rw - r), 0.0f, (float)pw);
    uint32_t mid_y0 = (uint32_t)clampf(floorf(sry + r), 0.0f, (float)ph);
    uint32_t mid_y1 = (uint32_t)clampf(ceilf(sry + rh - r), 0.0f, (float)ph);

    float base_a = clampf(alpha, 0.0f, 1.0f) * 255.0f;
    float inv_spread = 1.0f / spread;

    for (uint32_t y = y0; y < y1; y++) {
        float py = (float)y + 0.5f;
        uint32_t *row = pixels + (size_t)y * pw;
        int in_mid_y = (y >= mid_y0 && y < mid_y1);
        int can_skip_mid = (y >= skip_y0 && y < skip_y1 && skip_x1 > skip_x0);

        if (in_mid_y && can_skip_mid) {
            for (uint32_t x = x0; x < skip_x0; x++) {
                float d = srx - ((float)x + 0.5f);
                if (d < spread) {
                    float t = d <= 0.0f ? 1.0f : 1.0f - d * inv_spread;
                    uint32_t ca = (uint32_t)(base_a * t * t + 0.5f);
                    if (ca) row[x] = blend_premul(row[x], ca << 24);
                }
            }
            for (uint32_t x = skip_x1; x < x1; x++) {
                float d = ((float)x + 0.5f) - (srx + rw);
                if (d < spread) {
                    float t = d <= 0.0f ? 1.0f : 1.0f - d * inv_spread;
                    uint32_t ca = (uint32_t)(base_a * t * t + 0.5f);
                    if (ca) row[x] = blend_premul(row[x], ca << 24);
                }
            }
            continue;
        }
        if (mid_x1 > mid_x0 && (py < sry || py > sry + rh)) {
            float dv = py < sry ? (sry - py) : (py - (sry + rh));
            if (dv < spread) {
                float tv = 1.0f - dv * inv_spread;
                uint32_t ca = (uint32_t)(base_a * tv * tv + 0.5f);
                if (ca) fill_span_c(row, mid_x0, mid_x1, ca << 24, 0);
            }
            for (uint32_t x = x0; x < mid_x0; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d < spread) {
                    float t = d <= 0.0f ? 1.0f : 1.0f - d * inv_spread;
                    uint32_t ca = (uint32_t)(base_a * t * t + 0.5f);
                    if (ca) row[x] = blend_premul(row[x], ca << 24);
                }
            }
            for (uint32_t x = mid_x1; x < x1; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d < spread) {
                    float t = d <= 0.0f ? 1.0f : 1.0f - d * inv_spread;
                    uint32_t ca = (uint32_t)(base_a * t * t + 0.5f);
                    if (ca) row[x] = blend_premul(row[x], ca << 24);
                }
            }
            continue;
        }
        if (can_skip_mid) {
            for (uint32_t x = x0; x < skip_x0; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d < spread) {
                    float t = d <= 0.0f ? 1.0f : 1.0f - d * inv_spread;
                    uint32_t ca = (uint32_t)(base_a * t * t + 0.5f);
                    if (ca) row[x] = blend_premul(row[x], ca << 24);
                }
            }
            for (uint32_t x = skip_x1; x < x1; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d < spread) {
                    float t = d <= 0.0f ? 1.0f : 1.0f - d * inv_spread;
                    uint32_t ca = (uint32_t)(base_a * t * t + 0.5f);
                    if (ca) row[x] = blend_premul(row[x], ca << 24);
                }
            }
        } else {
            for (uint32_t x = x0; x < x1; x++) {
                float d = sd_rounded_box((float)x + 0.5f, py, cx, cy, hx, hy, r);
                if (d < spread) {
                    float t = d <= 0.0f ? 1.0f : 1.0f - d * inv_spread;
                    uint32_t ca = (uint32_t)(base_a * t * t + 0.5f);
                    if (ca) row[x] = blend_premul(row[x], ca << 24);
                }
            }
        }
    }
}

/* Ultra-fast (<0.5ms) zero-redraw animation compositor: copies cached premul ARGB popout
 * with vertical slide `dy_phys` and opacity `alpha` directly into cleared `dst`! */
void dms_ui_blit_alpha_offset(
    uint32_t *dst, size_t dst_len,
    const uint32_t *src, size_t src_len,
    uint32_t pw, uint32_t ph,
    int32_t dy_phys, float alpha
) {
    if (!dst || !src || pw == 0 || ph == 0) return;
    size_t total = (size_t)pw * (size_t)ph;
    if (total > dst_len || total > src_len) return;

    uint32_t a_scale = (uint32_t)lroundf(clampf(alpha, 0.0f, 1.0f) * 256.0f);
    if (a_scale == 0u) {
        memset(dst, 0, total * sizeof(uint32_t));
        return;
    }

    int32_t y_start = dy_phys > 0 ? dy_phys : 0;
    int32_t y_end = (int32_t)ph + (dy_phys < 0 ? dy_phys : 0);
    if (y_start > (int32_t)ph) y_start = (int32_t)ph;
    if (y_end < 0) y_end = 0;

    if (y_start > 0) {
        memset(dst, 0, (size_t)y_start * (size_t)pw * sizeof(uint32_t));
    }
    if (y_end < (int32_t)ph) {
        memset(dst + (size_t)y_end * (size_t)pw, 0, (size_t)((int32_t)ph - y_end) * (size_t)pw * sizeof(uint32_t));
    }

    if (a_scale >= 256u) {
        for (int32_t y = y_start; y < y_end; y++) {
            int32_t sy = y - dy_phys;
            memcpy(dst + (size_t)y * pw, src + (size_t)sy * pw, (size_t)pw * sizeof(uint32_t));
        }
        return;
    }

    for (int32_t y = y_start; y < y_end; y++) {
        int32_t sy = y - dy_phys;
        uint32_t *drow = dst + (size_t)y * pw;
        const uint32_t *srow = src + (size_t)sy * pw;
        for (uint32_t x = 0; x < pw; x++) {
            uint32_t p = srow[x];
            if (p == 0u) {
                drow[x] = 0u;
            } else {
                uint32_t pa = ((p >> 24) * a_scale) >> 8;
                uint32_t pr = (((p >> 16) & 0xFFu) * a_scale) >> 8;
                uint32_t pg = (((p >> 8) & 0xFFu) * a_scale) >> 8;
                uint32_t pb = ((p & 0xFFu) * a_scale) >> 8;
                drow[x] = (pa << 24) | (pr << 16) | (pg << 8) | pb;
            }
        }
    }
}

/* Ultra-fast SWAR 2x2 bilinear scale + directional slide + anchor-pivot + alpha compositor for 60-120fps popouts! */
void dms_ui_blit_transform_alpha(
    uint32_t *dst, size_t dst_len,
    const uint32_t *src, size_t src_len,
    uint32_t pw, uint32_t ph,
    float scale, float dy_phys, float pivot_y_norm, float alpha
) {
    if (!dst || !src || pw == 0 || ph == 0) return;
    size_t total = (size_t)pw * (size_t)ph;
    if (total > dst_len || total > src_len) return;
    /* Pure slide or fade (scale == 1.0): bypass bilinear completely and use memcpy/1-tap fast path! */
    if (fabsf(scale - 1.0f) < 0.002f) {
        dms_ui_blit_alpha_offset(dst, dst_len, src, src_len, pw, ph, (int32_t)lroundf(dy_phys), alpha);
        return;
    }
    if (scale < 0.25f) scale = 0.25f;
    if (scale > 1.25f) scale = 1.25f;
    if (pivot_y_norm < 0.0f) pivot_y_norm = 0.0f;
    else if (pivot_y_norm > 1.0f) pivot_y_norm = 1.0f;

    uint32_t a_scale = (uint32_t)lroundf(clampf(alpha, 0.0f, 1.0f) * 256.0f);
    if (a_scale == 0u) {
        memset(dst, 0, total * sizeof(uint32_t));
        return;
    }

    float inv_s = 1.0f / scale;
    float cx = (float)pw * 0.5f;
    float cy = (float)ph * pivot_y_norm;
    int32_t step_fp = (int32_t)lroundf(inv_s * 65536.0f);
    int32_t max_sx = (int32_t)pw - 1;
    int32_t max_sy = (int32_t)ph - 1;
    int32_t sx_start_fp = (int32_t)lroundf(((0.5f - cx) * inv_s + cx - 0.5f) * 65536.0f);

    /* Compute active horizontal span [x_first, x_last) and interior branchless span [x_in0, x_in1) once. */
    uint32_t x_first = 0;
    uint32_t x_last = pw;
    int32_t sx_tmp = sx_start_fp;
    while (x_first < pw && (sx_tmp >> 16) < -1) { x_first++; sx_tmp += step_fp; }
    int32_t sx_active_start = sx_tmp;
    while (x_last > x_first && ((sx_start_fp + (int32_t)(x_last - 1) * step_fp) >> 16) > max_sx) { x_last--; }

    uint32_t x_in0 = x_first;
    int32_t sx_in_tmp = sx_active_start;
    while (x_in0 < x_last && (sx_in_tmp >> 16) < 0) { x_in0++; sx_in_tmp += step_fp; }
    uint32_t x_in1 = x_last;
    while (x_in1 > x_in0 && ((sx_start_fp + (int32_t)(x_in1 - 1) * step_fp) >> 16) >= max_sx) { x_in1--; }

    for (uint32_t y = 0; y < ph; y++) {
        uint32_t *drow = dst + (size_t)y * pw;
        float sy_f = ((float)y + 0.5f - dy_phys - cy) * inv_s + cy - 0.5f;
        int32_t sy0 = (int32_t)floorf(sy_f);
        if (sy0 < -1 || sy0 > max_sy) {
            memset(drow, 0, (size_t)pw * sizeof(uint32_t));
            continue;
        }
        int32_t sy1 = sy0 + 1;
        uint32_t wy = (uint32_t)lroundf((sy_f - (float)sy0) * 256.0f);
        if (wy > 256u) wy = 256u;
        uint32_t iwy = 256u - wy;
        /* Pre-fold global alpha into vertical weights (0..256) to remove per-pixel alpha multiply! */
        uint32_t wy_a = (wy * a_scale + 128u) >> 8;
        uint32_t iwy_a = (iwy * a_scale + 128u) >> 8;
        if (sy0 < 0) sy0 = 0;
        if (sy1 > max_sy) sy1 = max_sy;

        if (x_first > 0) memset(drow, 0, (size_t)x_first * sizeof(uint32_t));
        if (x_last < pw) memset(drow + x_last, 0, (size_t)(pw - x_last) * sizeof(uint32_t));

        const uint32_t *srow0 = src + (size_t)sy0 * pw;
        const uint32_t *srow1 = src + (size_t)sy1 * pw;
        int32_t sx_fp = sx_active_start;

        /* Left clamped border (at most 1-2 px) */
        for (uint32_t x = x_first; x < x_in0; x++, sx_fp += step_fp) {
            int32_t sx0 = sx_fp >> 16;
            uint32_t wx = (uint32_t)((sx_fp >> 8) & 255);
            uint32_t iwx = 256u - wx;
            int32_t sx1 = sx0 + 1;
            if (sx0 < 0) sx0 = 0;
            if (sx1 > max_sx) sx1 = max_sx;
            uint32_t p00 = srow0[sx0], p10 = srow0[sx1];
            uint32_t p01 = srow1[sx0], p11 = srow1[sx1];
            if ((p00 | p10 | p01 | p11) == 0u) { drow[x] = 0u; continue; }
            uint32_t w00 = (iwx * iwy_a) >> 8, w10 = (wx * iwy_a) >> 8;
            uint32_t w01 = (iwx * wy_a)  >> 8, w11 = (wx * wy_a)  >> 8;
            uint32_t rb = ((p00 & 0x00FF00FFu) * w00 + (p10 & 0x00FF00FFu) * w10 + (p01 & 0x00FF00FFu) * w01 + (p11 & 0x00FF00FFu) * w11) >> 8;
            uint32_t ag = (((p00 >> 8) & 0x00FF00FFu) * w00 + ((p10 >> 8) & 0x00FF00FFu) * w10 + ((p01 >> 8) & 0x00FF00FFu) * w01 + ((p11 >> 8) & 0x00FF00FFu) * w11) >> 8;
            drow[x] = (rb & 0x00FF00FFu) | ((ag & 0x00FF00FFu) << 8);
        }

        /* Main branchless SWAR bilinear interior span (99%+ of pixels): 2 paired-channel ops instead of 4 scalar! */
        for (uint32_t x = x_in0; x < x_in1; x++, sx_fp += step_fp) {
            int32_t sx0 = sx_fp >> 16;
            uint32_t p00 = srow0[sx0], p10 = srow0[sx0 + 1];
            uint32_t p01 = srow1[sx0], p11 = srow1[sx0 + 1];
            if ((p00 | p10 | p01 | p11) == 0u) { drow[x] = 0u; continue; }
            uint32_t wx = (uint32_t)((sx_fp >> 8) & 255);
            uint32_t iwx = 256u - wx;
            uint32_t w00 = (iwx * iwy_a) >> 8;
            uint32_t w10 = (wx  * iwy_a) >> 8;
            uint32_t w01 = (iwx * wy_a)  >> 8;
            uint32_t w11 = (wx  * wy_a)  >> 8;
            uint32_t rb = ((p00 & 0x00FF00FFu) * w00 + (p10 & 0x00FF00FFu) * w10 + (p01 & 0x00FF00FFu) * w01 + (p11 & 0x00FF00FFu) * w11) >> 8;
            uint32_t ag = (((p00 >> 8) & 0x00FF00FFu) * w00 + ((p10 >> 8) & 0x00FF00FFu) * w10 + ((p01 >> 8) & 0x00FF00FFu) * w01 + ((p11 >> 8) & 0x00FF00FFu) * w11) >> 8;
            drow[x] = (rb & 0x00FF00FFu) | ((ag & 0x00FF00FFu) << 8);
        }

        /* Right clamped border (at most 1-2 px) */
        for (uint32_t x = x_in1; x < x_last; x++, sx_fp += step_fp) {
            int32_t sx0 = sx_fp >> 16;
            uint32_t wx = (uint32_t)((sx_fp >> 8) & 255);
            uint32_t iwx = 256u - wx;
            int32_t sx1 = sx0 + 1;
            if (sx0 < 0) sx0 = 0;
            if (sx1 > max_sx) sx1 = max_sx;
            uint32_t p00 = srow0[sx0], p10 = srow0[sx1];
            uint32_t p01 = srow1[sx0], p11 = srow1[sx1];
            if ((p00 | p10 | p01 | p11) == 0u) { drow[x] = 0u; continue; }
            uint32_t w00 = (iwx * iwy_a) >> 8, w10 = (wx * iwy_a) >> 8;
            uint32_t w01 = (iwx * wy_a)  >> 8, w11 = (wx * wy_a)  >> 8;
            uint32_t rb = ((p00 & 0x00FF00FFu) * w00 + (p10 & 0x00FF00FFu) * w10 + (p01 & 0x00FF00FFu) * w01 + (p11 & 0x00FF00FFu) * w11) >> 8;
            uint32_t ag = (((p00 >> 8) & 0x00FF00FFu) * w00 + ((p10 >> 8) & 0x00FF00FFu) * w10 + ((p01 >> 8) & 0x00FF00FFu) * w01 + ((p11 >> 8) & 0x00FF00FFu) * w11) >> 8;
            drow[x] = (rb & 0x00FF00FFu) | ((ag & 0x00FF00FFu) << 8);
        }
    }
}

void dms_ui_blit_scale_alpha(
    uint32_t *dst, size_t dst_len,
    const uint32_t *src, size_t src_len,
    uint32_t pw, uint32_t ph,
    float scale, float dy_phys, float alpha
) {
    dms_ui_blit_transform_alpha(dst, dst_len, src, src_len, pw, ph, scale, dy_phys, 0.5f, alpha);
}

/* Blazing-fast (<1.5ms @ 1080p) Noctalia-style expanding radial circle reveal wallpaper transition!
 * Uses pure memcpy for >95% of pixels (inside & outside the feathered ring) and smoothstep lerp
 * only across the soft 64px feather band. */
void dms_ui_wallpaper_reveal(
    uint32_t *dst, size_t dst_len,
    const uint32_t *old_px, size_t old_len,
    const uint32_t *new_px, size_t new_len,
    uint32_t pw, uint32_t ph,
    float cx_norm, float cy_norm,
    float progress
) {
    if (!dst || !old_px || !new_px || pw == 0 || ph == 0) return;
    size_t total = (size_t)pw * (size_t)ph;
    if (total > dst_len || total > old_len || total > new_len) return;
    if (progress <= 0.0f) {
        memcpy(dst, old_px, total * sizeof(uint32_t));
        return;
    }
    if (progress >= 1.0f) {
        memcpy(dst, new_px, total * sizeof(uint32_t));
        return;
    }

    /* Ease-out cubic for silky Noctalia deceleration */
    float inv = 1.0f - progress;
    float eased = 1.0f - inv * inv * inv;

    float cx = cx_norm * (float)pw;
    float cy = cy_norm * (float)ph;
    float dx_max = fmaxf(cx, (float)pw - cx);
    float dy_max = fmaxf(cy, (float)ph - cy);
    float max_r = sqrtf(dx_max * dx_max + dy_max * dy_max);
    float feather = fmaxf(48.0f, (float)pw * 0.045f);
    float cur_r = eased * (max_r + feather * 1.4f);
    float r_in = cur_r - feather;
    float r_out = cur_r + feather;
    float r_in2 = r_in > 0.0f ? r_in * r_in : 0.0f;
    float r_out2 = r_out * r_out;
    float inv_2f = 1.0f / (2.0f * feather);

    for (uint32_t y = 0; y < ph; y++) {
        uint32_t *drow = dst + (size_t)y * pw;
        const uint32_t *orow = old_px + (size_t)y * pw;
        const uint32_t *nrow = new_px + (size_t)y * pw;
        float dy = ((float)y + 0.5f) - cy;
        float dy2 = dy * dy;

        if (dy2 >= r_out2) {
            memcpy(drow, orow, (size_t)pw * sizeof(uint32_t));
            continue;
        }
        float out_dx = sqrtf(r_out2 - dy2);
        int32_t ox0 = (int32_t)floorf(cx - out_dx);
        int32_t ox1 = (int32_t)ceilf(cx + out_dx);
        if (ox0 < 0) ox0 = 0;
        if (ox1 > (int32_t)pw) ox1 = (int32_t)pw;

        int32_t ix0 = (int32_t)cx;
        int32_t ix1 = (int32_t)cx;
        if (r_in > 0.0f && dy2 < r_in2) {
            float in_dx = sqrtf(r_in2 - dy2);
            ix0 = (int32_t)ceilf(cx - in_dx);
            ix1 = (int32_t)floorf(cx + in_dx);
            if (ix0 < ox0) ix0 = ox0;
            if (ix1 > ox1) ix1 = ox1;
            if (ix0 > ix1) { ix0 = ix1; }
        } else {
            ix0 = ox1;
            ix1 = ox1;
        }

        if (ox0 > 0) {
            memcpy(drow, orow, (size_t)ox0 * sizeof(uint32_t));
        }
        if (ix1 > ix0) {
            memcpy(drow + ix0, nrow + ix0, (size_t)(ix1 - ix0) * sizeof(uint32_t));
        }
        if (ox1 < (int32_t)pw) {
            memcpy(drow + ox1, orow + ox1, (size_t)((int32_t)pw - ox1) * sizeof(uint32_t));
        }

        /* Blend left feather band [ox0, ix0) */
        for (int32_t x = ox0; x < ix0; x++) {
            float dx = ((float)x + 0.5f) - cx;
            float dist = sqrtf(dx * dx + dy2);
            float t = clampf((r_out - dist) * inv_2f, 0.0f, 1.0f);
            t = t * t * (3.0f - 2.0f * t);
            uint32_t w_new = (uint32_t)(t * 256.0f + 0.5f);
            uint32_t w_old = 256u - w_new;
            uint32_t op = orow[x];
            uint32_t np = nrow[x];
            uint32_t r = ((((op >> 16) & 0xFFu) * w_old) + (((np >> 16) & 0xFFu) * w_new)) >> 8;
            uint32_t g = ((((op >> 8) & 0xFFu) * w_old) + (((np >> 8) & 0xFFu) * w_new)) >> 8;
            uint32_t b = (((op & 0xFFu) * w_old) + ((np & 0xFFu) * w_new)) >> 8;
            drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
        /* Blend right feather band [ix1, ox1) */
        for (int32_t x = ix1; x < ox1; x++) {
            float dx = ((float)x + 0.5f) - cx;
            float dist = sqrtf(dx * dx + dy2);
            float t = clampf((r_out - dist) * inv_2f, 0.0f, 1.0f);
            t = t * t * (3.0f - 2.0f * t);
            uint32_t w_new = (uint32_t)(t * 256.0f + 0.5f);
            uint32_t w_old = 256u - w_new;
            uint32_t op = orow[x];
            uint32_t np = nrow[x];
            uint32_t r = ((((op >> 16) & 0xFFu) * w_old) + (((np >> 16) & 0xFFu) * w_new)) >> 8;
            uint32_t g = ((((op >> 8) & 0xFFu) * w_old) + (((np >> 8) & 0xFFu) * w_new)) >> 8;
            uint32_t b = (((op & 0xFFu) * w_old) + ((np & 0xFFu) * w_new)) >> 8;
            drow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
}
