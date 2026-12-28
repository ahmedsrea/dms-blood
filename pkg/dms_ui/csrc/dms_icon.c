#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/stat.h>
#include <png.h>
#include <cairo.h>
#include <librsvg/rsvg.h>

#define ICON_CACHE_CAP 96
#define ICON_MAX_PX 128

typedef struct {
    char name[256];
    int32_t px;
    int valid;
    int missing;
    uint64_t stamp;
    uint32_t *argb;
} CachedAppIcon;

static CachedAppIcon g_icons[ICON_CACHE_CAP];
static uint64_t g_icon_clock = 1;

static int file_exists_regular(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0 && S_ISREG(st.st_mode)) ? 1 : 0;
}

static int resolve_icon_path(const char *name, char *out, size_t out_cap) {
    if (!name || name[0] == '\0') return 0;
    if (name[0] == '/') {
        if (file_exists_regular(name)) {
            snprintf(out, out_cap, "%s", name);
            return 1;
        }
        return 0;
    }

    const char *exts[] = { ".png", ".svg", "" };
    const char *sizes[] = {
        "64x64", "48x48", "128x128", "256x256", "512x512", "scalable",
        "32x32", "96x96", "192x192", "1024x1024", "24x24", "22x22", "16x16", "symbolic"
    };
    const int n_sizes = (int)(sizeof(sizes) / sizeof(sizes[0]));
    const char *themes[] = { "hicolor", "Adwaita", "AdwaitaLegacy", "Papirus", "Papirus-Dark", "breeze", "default" };
    const int n_themes = (int)(sizeof(themes) / sizeof(themes[0]));
    const char *cats[] = { "apps", "categories", "places", "devices", "mimetypes", "status", "actions", "legacy", "emblems" };
    const int n_cats = (int)(sizeof(cats) / sizeof(cats[0]));

    const char *home = getenv("HOME");
    if (home && home[0]) {
        for (int s = 0; s < n_sizes; s++) {
            for (int e = 0; e < 2; e++) {
                snprintf(out, out_cap, "%s/.local/share/icons/hicolor/%s/apps/%s%s", home, sizes[s], name, exts[e]);
                if (file_exists_regular(out)) return 1;
            }
        }
        for (int e = 0; e < 3; e++) {
            snprintf(out, out_cap, "%s/.local/share/icons/%s%s", home, name, exts[e]);
            if (file_exists_regular(out)) return 1;
        }
    }

    /* Fast path: apps & categories across installed themes */
    for (int t = 0; t < n_themes; t++) {
        for (int s = 0; s < n_sizes; s++) {
            for (int c = 0; c < 2; c++) {
                for (int e = 0; e < 2; e++) {
                    snprintf(out, out_cap, "/usr/share/icons/%s/%s/%s/%s%s", themes[t], sizes[s], cats[c], name, exts[e]);
                    if (file_exists_regular(out)) return 1;
                }
            }
        }
    }

    for (int e = 0; e < 3; e++) {
        snprintf(out, out_cap, "/usr/share/pixmaps/%s%s", name, exts[e]);
        if (file_exists_regular(out)) return 1;
    }

    for (int s = 0; s < n_sizes; s++) {
        for (int e = 0; e < 2; e++) {
            snprintf(out, out_cap, "/var/lib/flatpak/exports/share/icons/hicolor/%s/apps/%s%s", sizes[s], name, exts[e]);
            if (file_exists_regular(out)) return 1;
        }
    }

    /* Broader categories (places, devices, mimetypes, status, actions, legacy, emblems) */
    for (int t = 0; t < 3; t++) {
        for (int s = 0; s < n_sizes; s++) {
            for (int c = 2; c < n_cats; c++) {
                for (int e = 0; e < 2; e++) {
                    snprintf(out, out_cap, "/usr/share/icons/%s/%s/%s/%s%s", themes[t], sizes[s], cats[c], name, exts[e]);
                    if (file_exists_regular(out)) return 1;
                }
            }
        }
    }

    /* Symbolic fallback (e.g. `security-medium` -> `security-medium-symbolic.svg`) */
    if (!strstr(name, "-symbolic")) {
        for (int t = 0; t < 2; t++) {
            for (int c = 0; c < n_cats; c++) {
                snprintf(out, out_cap, "/usr/share/icons/%s/symbolic/%s/%s-symbolic.svg", themes[t], cats[c], name);
                if (file_exists_regular(out)) return 1;
            }
        }
    }
    return 0;
}

static int ends_with_ci(const char *s, const char *suf) {
    size_t sl = strlen(s);
    size_t fl = strlen(suf);
    if (sl < fl) return 0;
    for (size_t i = 0; i < fl; i++) {
        char a = s[sl - fl + i];
        char b = suf[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
    }
    return 1;
}

static uint32_t *decode_png_icon(const char *path, int32_t dst_px) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    uint8_t sig[8];
    if (fread(sig, 1, 8, fp) != 8 || png_sig_cmp(sig, 0, 8) != 0) {
        fclose(fp);
        return NULL;
    }
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return NULL; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); fclose(fp); return NULL; }

    uint8_t *rgba = NULL;
    png_bytep *rows = NULL;
    if (setjmp(png_jmpbuf(png))) {
        free(rows);
        free(rgba);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return NULL;
    }

    png_init_io(png, fp);
    png_set_sig_bytes(png, 8);
    png_read_info(png, info);

    png_uint_32 w = png_get_image_width(png, info);
    png_uint_32 h = png_get_image_height(png, info);
    int ct = png_get_color_type(png, info);
    int bd = png_get_bit_depth(png, info);
    if (w == 0 || h == 0 || w > 2048 || h > 2048) {
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return NULL;
    }

    if (bd == 16) png_set_strip_16(png);
    if (ct == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (ct == PNG_COLOR_TYPE_GRAY && bd < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (ct == PNG_COLOR_TYPE_RGB || ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_PALETTE) {
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    }
    if (ct == PNG_COLOR_TYPE_GRAY || ct == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    png_set_interlace_handling(png);
    png_read_update_info(png, info);

    rgba = (uint8_t *)malloc((size_t)w * (size_t)h * 4u);
    rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!rgba || !rows) {
        free(rows);
        free(rgba);
        png_destroy_read_struct(&png, &info, NULL);
        fclose(fp);
        return NULL;
    }
    for (png_uint_32 y = 0; y < h; y++) rows[y] = rgba + (size_t)y * (size_t)w * 4u;
    png_read_image(png, rows);
    free(rows);
    png_destroy_read_struct(&png, &info, NULL);
    fclose(fp);

    uint32_t *out = (uint32_t *)calloc((size_t)dst_px * (size_t)dst_px, sizeof(uint32_t));
    if (!out) { free(rgba); return NULL; }

    /* Bilinear resize + premultiply into ARGB8888 */
    for (int32_t dy = 0; dy < dst_px; dy++) {
        float sy = ((float)dy + 0.5f) * (float)h / (float)dst_px - 0.5f;
        if (sy < 0.0f) sy = 0.0f;
        int32_t y0 = (int32_t)sy;
        int32_t y1 = y0 + 1 < (int32_t)h ? y0 + 1 : (int32_t)h - 1;
        float fy = sy - (float)y0;
        for (int32_t dx = 0; dx < dst_px; dx++) {
            float sx = ((float)dx + 0.5f) * (float)w / (float)dst_px - 0.5f;
            if (sx < 0.0f) sx = 0.0f;
            int32_t x0 = (int32_t)sx;
            int32_t x1 = x0 + 1 < (int32_t)w ? x0 + 1 : (int32_t)w - 1;
            float fx = sx - (float)x0;

            const uint8_t *p00 = rgba + ((size_t)y0 * (size_t)w + (size_t)x0) * 4u;
            const uint8_t *p10 = rgba + ((size_t)y0 * (size_t)w + (size_t)x1) * 4u;
            const uint8_t *p01 = rgba + ((size_t)y1 * (size_t)w + (size_t)x0) * 4u;
            const uint8_t *p11 = rgba + ((size_t)y1 * (size_t)w + (size_t)x1) * 4u;

            float w00 = (1.0f - fx) * (1.0f - fy);
            float w10 = fx * (1.0f - fy);
            float w01 = (1.0f - fx) * fy;
            float w11 = fx * fy;

            float r = p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11;
            float g = p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11;
            float b = p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11;
            float a = p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11;

            uint32_t ia = (uint32_t)(a + 0.5f);
            if (ia > 255u) ia = 255u;
            uint32_t ir = (uint32_t)(r * (a / 255.0f) + 0.5f);
            uint32_t ig = (uint32_t)(g * (a / 255.0f) + 0.5f);
            uint32_t ib = (uint32_t)(b * (a / 255.0f) + 0.5f);
            if (ir > ia) ir = ia;
            if (ig > ia) ig = ia;
            if (ib > ia) ib = ia;
            out[(size_t)dy * (size_t)dst_px + (size_t)dx] = (ia << 24) | (ir << 16) | (ig << 8) | ib;
        }
    }
    free(rgba);
    return out;
}

static uint32_t *decode_svg_icon(const char *path, int32_t dst_px) {
    GError *err = NULL;
    RsvgHandle *handle = rsvg_handle_new_from_file(path, &err);
    if (!handle) {
        if (err) g_error_free(err);
        return NULL;
    }
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, dst_px, dst_px);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        g_object_unref(handle);
        return NULL;
    }
    cairo_t *cr = cairo_create(surf);
    RsvgRectangle vp = { 0.0, 0.0, (double)dst_px, (double)dst_px };
    gboolean ok = rsvg_handle_render_document(handle, cr, &vp, &err);
    if (err) g_error_free(err);
    cairo_destroy(cr);
    g_object_unref(handle);

    if (!ok) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    cairo_surface_flush(surf);
    uint32_t *out = (uint32_t *)malloc((size_t)dst_px * (size_t)dst_px * sizeof(uint32_t));
    if (!out) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    const uint8_t *src = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int32_t y = 0; y < dst_px; y++) {
        memcpy(out + (size_t)y * (size_t)dst_px, src + (size_t)y * (size_t)stride, (size_t)dst_px * 4u);
    }
    cairo_surface_destroy(surf);
    return out;
}

static CachedAppIcon *get_or_load_icon(const char *name, int32_t px) {
    int victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < ICON_CACHE_CAP; i++) {
        if (g_icons[i].valid && g_icons[i].px == px && strcmp(g_icons[i].name, name) == 0) {
            g_icons[i].stamp = ++g_icon_clock;
            return &g_icons[i];
        }
        if (!g_icons[i].valid) {
            victim = i;
            oldest = 0;
        } else if (g_icons[i].stamp < oldest) {
            oldest = g_icons[i].stamp;
            victim = i;
        }
    }

    CachedAppIcon *slot = &g_icons[victim];
    if (slot->argb) { free(slot->argb); slot->argb = NULL; }
    memset(slot, 0, sizeof(*slot));
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->px = px;
    slot->valid = 1;
    slot->stamp = ++g_icon_clock;

    char path[1024];
    if (!resolve_icon_path(name, path, sizeof(path))) {
        slot->missing = 1;
        return slot;
    }

    uint32_t *argb = NULL;
    if (ends_with_ci(path, ".svg")) {
        argb = decode_svg_icon(path, px);
    } else {
        argb = decode_png_icon(path, px);
    }
    if (!argb) {
        slot->missing = 1;
        return slot;
    }
    slot->argb = argb;
    slot->missing = 0;
    return slot;
}

static inline uint32_t blend_premul(uint32_t dst, uint32_t src) {
    uint32_t sa = src >> 24;
    if (sa == 0) return dst;
    if (sa == 255) return src;
    uint32_t inv = 255u - sa;
    uint32_t da = (dst >> 24) & 0xFFu;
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
    return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

/* Draw a crisp desktop application icon (PNG or SVG) into a premultiplied ARGB8888 Pixmap.
 * Returns 1 if drawn, 0 if icon was not found (caller draws fallback monogram badge). */
int32_t dms_ui_draw_app_icon(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pm_w, uint32_t pm_h,
    const uint8_t *icon_name, size_t icon_len,
    float x, float y, float size, float alpha_scale
) {
    if (!pixels || !icon_name || icon_len == 0 || pm_w == 0 || pm_h == 0) return 0;
    if ((size_t)pm_w * (size_t)pm_h > pixels_len || size < 4.0f || alpha_scale <= 0.01f) return 0;

    char name[256];
    size_t n = icon_len < sizeof(name) - 1 ? icon_len : sizeof(name) - 1;
    memcpy(name, icon_name, n);
    name[n] = '\0';

    int32_t px = (int32_t)(size + 0.5f);
    if (px < 8) px = 8;
    if (px > ICON_MAX_PX) px = ICON_MAX_PX;

    CachedAppIcon *ic = get_or_load_icon(name, px);
    if (!ic || ic->missing || !ic->argb) return 0;

    int32_t ox = (int32_t)(x + 0.5f);
    int32_t oy = (int32_t)(y + 0.5f);
    uint32_t asc = alpha_scale >= 0.995f ? 255u : (uint32_t)(alpha_scale * 255.0f + 0.5f);

    for (int32_t iy = 0; iy < px; iy++) {
        int32_t py = oy + iy;
        if (py < 0 || py >= (int32_t)pm_h) continue;
        uint32_t *dst_row = pixels + (size_t)py * (size_t)pm_w;
        const uint32_t *src_row = ic->argb + (size_t)iy * (size_t)px;
        for (int32_t ix = 0; ix < px; ix++) {
            int32_t px_i = ox + ix;
            if (px_i < 0 || px_i >= (int32_t)pm_w) continue;
            uint32_t sp = src_row[ix];
            if ((sp >> 24) == 0) continue;
            if (asc < 255u) {
                uint32_t sa = (((sp >> 24) & 0xFFu) * asc + 127u) / 255u;
                uint32_t sr = (((sp >> 16) & 0xFFu) * asc + 127u) / 255u;
                uint32_t sg = (((sp >> 8) & 0xFFu) * asc + 127u) / 255u;
                uint32_t sb = ((sp & 0xFFu) * asc + 127u) / 255u;
                sp = (sa << 24) | (sr << 16) | (sg << 8) | sb;
            }
            dst_row[px_i] = blend_premul(dst_row[px_i], sp);
        }
    }
    return 1;
}

/* Draw a tray icon: if its name/path contains "symbolic", tint its alpha channel to `tint_rgba`
 * so monochrome symbolic tray icons (e.g. falak-symbolic.svg) adapt cleanly to Light & Dark mode! */
int32_t dms_ui_draw_tray_icon(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pm_w, uint32_t pm_h,
    const uint8_t *icon_name, size_t icon_len,
    float x, float y, float size, uint32_t tint_rgba
) {
    if (!pixels || !icon_name || icon_len == 0 || pm_w == 0 || pm_h == 0) return 0;
    if ((size_t)pm_w * (size_t)pm_h > pixels_len || size < 4.0f) return 0;

    char name[256];
    size_t n = icon_len < sizeof(name) - 1 ? icon_len : sizeof(name) - 1;
    memcpy(name, icon_name, n);
    name[n] = '\0';

    if (strstr(name, "symbolic") == NULL) {
        return dms_ui_draw_app_icon(pixels, pixels_len, pm_w, pm_h, icon_name, icon_len, x, y, size, 1.0f);
    }

    int32_t px = (int32_t)(size + 0.5f);
    if (px < 8) px = 8;
    if (px > ICON_MAX_PX) px = ICON_MAX_PX;

    CachedAppIcon *ic = get_or_load_icon(name, px);
    if (!ic || ic->missing || !ic->argb) return 0;

    uint32_t tr = (tint_rgba >> 24) & 0xFFu;
    uint32_t tg = (tint_rgba >> 16) & 0xFFu;
    uint32_t tb = (tint_rgba >> 8) & 0xFFu;
    uint32_t ta = tint_rgba & 0xFFu;
    if (ta == 0) return 1;

    int32_t ox = (int32_t)(x + 0.5f);
    int32_t oy = (int32_t)(y + 0.5f);
    for (int32_t iy = 0; iy < px; iy++) {
        int32_t py = oy + iy;
        if (py < 0 || py >= (int32_t)pm_h) continue;
        uint32_t *dst_row = pixels + (size_t)py * (size_t)pm_w;
        const uint32_t *src_row = ic->argb + (size_t)iy * (size_t)px;
        for (int32_t ix = 0; ix < px; ix++) {
            int32_t px_i = ox + ix;
            if (px_i < 0 || px_i >= (int32_t)pm_w) continue;
            uint32_t ma = (src_row[ix] >> 24) & 0xFFu;
            if (ma == 0) continue;
            uint32_t a = (ma * ta + 127u) / 255u;
            if (a == 0) continue;
            uint32_t pr = (tr * a + 127u) / 255u;
            uint32_t pg = (tg * a + 127u) / 255u;
            uint32_t pb = (tb * a + 127u) / 255u;
            dst_row[px_i] = blend_premul(dst_row[px_i], (a << 24) | (pr << 16) | (pg << 8) | pb);
        }
    }
    return 1;
}

/* ── High-Quality Built-in Lucide/Tabler 24x24 SVG UI Icons (Cairo + librsvg, cached 1-byte alpha masks!) ── */
#define UI_ICON_CACHE_CAP 128

typedef struct {
    int32_t kind;
    int32_t px;
    int valid;
    uint64_t stamp;
    uint8_t *alpha;
} CachedUiIcon;

static CachedUiIcon g_ui_icons[UI_ICON_CACHE_CAP];
static uint64_t g_ui_icon_clock = 1;

static const char *ui_icon_svg_body(int32_t kind) {
    switch (kind) {
        case 0: /* Search */
            return "<circle cx='11' cy='11' r='7.5'/><path d='m20 20-4.2-4.2'/>";
        case 1: /* Wifi (crisp 3-arc Lucide waves + dot) */
            return "<path d='M12 19.5h.01' stroke-width='2.6'/><path d='M8.5 16.4a5 5 0 0 1 7 0'/><path d='M5 12.8a10 10 0 0 1 14 0'/><path d='M2 9.2a15 15 0 0 1 20 0'/>";
        case 2: /* Bluetooth */
            return "<path d='m7 7 10 10-5 5V2l5 5L7 17'/>";
        case 3: /* VolumeHigh */
            return "<path d='M11 5 6 9H3a1 1 0 0 0-1 1v4a1 1 0 0 0 1 1h3l5 4V5Z'/><path d='M15.5 8.5a5 5 0 0 1 0 7'/><path d='M19 5a10 10 0 0 1 0 14'/>";
        case 4: /* VolumeMuted */
            return "<path d='M11 5 6 9H3a1 1 0 0 0-1 1v4a1 1 0 0 0 1 1h3l5 4V5Z'/><path d='m22 9-6 6'/><path d='m16 9 6 6'/>";
        case 5: /* Brightness */
        case 20: /* Sun */
            return "<circle cx='12' cy='12' r='4'/><path d='M12 2.5v2'/><path d='M12 19.5v2'/><path d='m4.9 4.9 1.4 1.4'/><path d='m17.7 17.7 1.4 1.4'/><path d='M2.5 12h2'/><path d='M19.5 12h2'/><path d='m6.3 17.7-1.4 1.4'/><path d='m19.1 4.9-1.4 1.4'/>";
        case 6: /* Battery */
            return "<rect x='2' y='6.5' width='17' height='11' rx='2.5'/><path d='M22 10v4' stroke-width='2.2'/><rect x='5' y='9.5' width='9' height='5' rx='1' fill='white' stroke='none'/>";
        case 7: /* Bell */
            return "<path d='M6 8a6 6 0 0 1 12 0c0 7 3 9 3 9H3s3-2 3-9'/><path d='M10.3 21a1.94 1.94 0 0 0 3.4 0'/>";
        case 8: /* BellOff */
            return "<path d='M8.7 3A6 6 0 0 1 18 8a21.3 21.3 0 0 0 .6 5'/><path d='M17 17H3s3-2 3-9a4.67 4.67 0 0 1 .3-1.7'/><path d='M10.3 21a1.94 1.94 0 0 0 3.4 0'/><path d='m2 2 20 20'/>";
        case 9: /* Power */
            return "<path d='M12 2.5v9.5'/><path d='M18.36 6.64a9 9 0 1 1-12.73 0'/>";
        case 10: /* Restart */
            return "<path d='M3 12a9 9 0 1 0 3-6.7L3 8'/><path d='M3 3v5h5'/>";
        case 11: /* Suspend */
        case 21: /* Moon (crescent + subtle star matching Noctalia!) */
            return "<path d='M12 3a6.5 6.5 0 0 0 9 9 9 9 0 1 1-9-9Z'/><path d='M19 4v3' stroke-width='1.5'/><path d='M17.5 5.5h3' stroke-width='1.5'/>";
        case 12: /* Lock */
            return "<rect x='4' y='11' width='16' height='10' rx='2.5'/><path d='M7.5 11V7.5a4.5 4.5 0 0 1 9 0V11'/>";
        case 13: /* Settings (crisp sliders / control center glyph) */
            return "<circle cx='12' cy='12' r='3'/><path d='M19.4 15a1.65 1.65 0 0 0 .33 1.82l.06.06a2 2 0 1 1-2.83 2.83l-.06-.06a1.65 1.65 0 0 0-1.82-.33 1.65 1.65 0 0 0-1 1.51V21a2 2 0 1 1-4 0v-.09a1.65 1.65 0 0 0-1-1.51 1.65 1.65 0 0 0-1.82.33l-.06.06a2 2 0 1 1-2.83-2.83l.06-.06a1.65 1.65 0 0 0 .33-1.82 1.65 1.65 0 0 0-1.51-1H3a2 2 0 1 1 0-4h.09a1.65 1.65 0 0 0 1.51-1 1.65 1.65 0 0 0-.33-1.82l-.06-.06a2 2 0 1 1 2.83-2.83l.06.06a1.65 1.65 0 0 0 1.82.33h.08a1.65 1.65 0 0 0 1-1.51V3a2 2 0 1 1 4 0v.09a1.65 1.65 0 0 0 1 1.51 1.65 1.65 0 0 0 1.82-.33l.06-.06a2 2 0 1 1 2.83 2.83l-.06.06a1.65 1.65 0 0 0-.33 1.82v.08a1.65 1.65 0 0 0 1.51 1H21a2 2 0 1 1 0 4h-.09a1.65 1.65 0 0 0-1.51 1Z'/>";
        case 14: /* Clipboard */
            return "<rect x='8' y='2.5' width='8' height='3.5' rx='1'/><path d='M16 4h2a2 2 0 0 1 2 2v14a2 2 0 0 1-2 2H6a2 2 0 0 1-2-2V6a2 2 0 0 1 2-2h2'/>";
        case 15: /* Wallpaper (photo gallery frame with mountain + sun) */
            return "<rect x='3' y='3' width='18' height='18' rx='3'/><circle cx='9' cy='9' r='1.8' fill='white' stroke='none'/><path d='m21 15.5-4.8-4.8a1.5 1.5 0 0 0-2.1 0L6 18.8'/>";
        case 16: /* Play */
            return "<polygon points='6.5,4.5 19.5,12 6.5,19.5' fill='white' stroke='white' stroke-width='1.5' stroke-linejoin='round'/>";
        case 17: /* Pause */
            return "<rect x='6' y='4.5' width='4' height='15' rx='1.2' fill='white' stroke='none'/><rect x='14' y='4.5' width='4' height='15' rx='1.2' fill='white' stroke='none'/>";
        case 18: /* Next */
            return "<polygon points='5,5 15,12 5,19' fill='white' stroke='none'/><path d='M18.5 5v14' stroke-width='2.4'/>";
        case 19: /* Prev */
            return "<polygon points='19,5 9,12 19,19' fill='white' stroke='none'/><path d='M5.5 5v14' stroke-width='2.4'/>";
        case 22: /* Close */
            return "<path d='M18 6 6 18'/><path d='m6 6 12 12'/>";
        case 23: /* Check */
            return "<path d='M20 6 9 17l-5-5'/>";
        case 24: /* ChevronRight */
            return "<path d='m9 6 6 6-6 6'/>";
        case 25: /* ChevronLeft */
            return "<path d='m15 6-6 6 6 6'/>";
        case 26: /* AppGrid */
            return "<rect x='3.5' y='3.5' width='7' height='7' rx='2'/><rect x='13.5' y='3.5' width='7' height='7' rx='2'/><rect x='3.5' y='13.5' width='7' height='7' rx='2'/><rect x='13.5' y='13.5' width='7' height='7' rx='2'/>";
        case 27: /* Window */
            return "<rect x='3' y='4' width='18' height='16' rx='2.5'/><path d='M3 9h18'/>";
        case 28: /* Logout (Lucide log-out) */
            return "<path d='M9 21H5a2 2 0 0 1-2-2V5a2 2 0 0 1 2-2h4'/><polyline points='16 17 21 12 16 7'/><line x1='21' x2='9' y1='12' y2='12'/>";
        case 29: /* Calculator (Lucide calculator) */
            return "<rect x='4' y='2' width='16' height='20' rx='2.5'/><line x1='8' x2='16' y1='6' y2='6'/><line x1='8' x2='8.01' y1='11' y2='11' stroke-width='2.4'/><line x1='12' x2='12.01' y1='11' y2='11' stroke-width='2.4'/><line x1='16' x2='16.01' y1='11' y2='11' stroke-width='2.4'/><line x1='8' x2='8.01' y1='15' y2='15' stroke-width='2.4'/><line x1='12' x2='12.01' y1='15' y2='15' stroke-width='2.4'/><line x1='16' x2='16.01' y1='15' y2='15' stroke-width='2.4'/><line x1='8' x2='12' y1='18.5' y2='18.5'/><line x1='16' x2='16.01' y1='18.5' y2='18.5' stroke-width='2.4'/>";
        default:
            return NULL;
    }
}

static CachedUiIcon *get_or_render_ui_icon(int32_t kind, int32_t px) {
    int victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < UI_ICON_CACHE_CAP; i++) {
        if (g_ui_icons[i].valid && g_ui_icons[i].kind == kind && g_ui_icons[i].px == px) {
            g_ui_icons[i].stamp = ++g_ui_icon_clock;
            return &g_ui_icons[i];
        }
        if (!g_ui_icons[i].valid) {
            victim = i;
            oldest = 0;
        } else if (g_ui_icons[i].stamp < oldest) {
            oldest = g_ui_icons[i].stamp;
            victim = i;
        }
    }

    const char *body = ui_icon_svg_body(kind);
    if (!body) return NULL;

    char svg[1400];
    int slen = snprintf(
        svg, sizeof(svg),
        "<svg xmlns='http://www.w3.org/2000/svg' viewBox='0 0 24 24' fill='none' "
        "stroke='white' stroke-width='2.0' stroke-linecap='round' stroke-linejoin='round'>%s</svg>",
        body
    );
    if (slen <= 0 || slen >= (int)sizeof(svg)) return NULL;

    GError *err = NULL;
    RsvgHandle *handle = rsvg_handle_new_from_data((const guint8 *)svg, (gsize)slen, &err);
    if (!handle) {
        if (err) g_error_free(err);
        return NULL;
    }

    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_A8, px, px);
    if (cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surf);
        g_object_unref(handle);
        return NULL;
    }
    cairo_t *cr = cairo_create(surf);
    RsvgRectangle vp = { 0.0, 0.0, (double)px, (double)px };
    gboolean ok = rsvg_handle_render_document(handle, cr, &vp, &err);
    if (err) g_error_free(err);
    cairo_destroy(cr);
    g_object_unref(handle);

    if (!ok) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    cairo_surface_flush(surf);

    uint8_t *alpha = (uint8_t *)malloc((size_t)px * (size_t)px);
    if (!alpha) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    const uint8_t *src = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int32_t y = 0; y < px; y++) {
        memcpy(alpha + (size_t)y * (size_t)px, src + (size_t)y * (size_t)stride, (size_t)px);
    }
    cairo_surface_destroy(surf);

    CachedUiIcon *slot = &g_ui_icons[victim];
    if (slot->alpha) free(slot->alpha);
    slot->kind = kind;
    slot->px = px;
    slot->valid = 1;
    slot->stamp = ++g_ui_icon_clock;
    slot->alpha = alpha;
    return slot;
}

int32_t dms_ui_draw_ui_icon(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pm_w, uint32_t pm_h,
    int32_t kind,
    float x, float y, float size,
    uint32_t rgba_color
) {
    if (!pixels || pm_w == 0 || pm_h == 0 || (size_t)pm_w * (size_t)pm_h > pixels_len || size < 4.0f) return 0;
    uint32_t ca = rgba_color & 0xFFu;
    if (ca == 0) return 1;
    uint32_t cr = (rgba_color >> 24) & 0xFFu;
    uint32_t cg = (rgba_color >> 16) & 0xFFu;
    uint32_t cb = (rgba_color >> 8) & 0xFFu;

    int32_t px = (int32_t)(size + 0.5f);
    if (px < 8) px = 8;
    if (px > ICON_MAX_PX) px = ICON_MAX_PX;

    CachedUiIcon *ic = get_or_render_ui_icon(kind, px);
    if (!ic || !ic->alpha) return 0;

    int32_t ox = (int32_t)(x + 0.5f);
    int32_t oy = (int32_t)(y + 0.5f);
    for (int32_t iy = 0; iy < px; iy++) {
        int32_t py = oy + iy;
        if (py < 0 || py >= (int32_t)pm_h) continue;
        uint32_t *dst_row = pixels + (size_t)py * (size_t)pm_w;
        const uint8_t *src_row = ic->alpha + (size_t)iy * (size_t)px;
        for (int32_t ix = 0; ix < px; ix++) {
            int32_t px_i = ox + ix;
            if (px_i < 0 || px_i >= (int32_t)pm_w) continue;
            uint32_t cov = src_row[ix];
            if (cov == 0) continue;
            uint32_t ea = (cov * ca + 127u) / 255u;
            if (ea == 0) continue;
            uint32_t pr = (cr * ea + 127u) / 255u;
            uint32_t pg = (cg * ea + 127u) / 255u;
            uint32_t pb = (cb * ea + 127u) / 255u;
            uint32_t sp = (ea << 24) | (pr << 16) | (pg << 8) | pb;
            dst_row[px_i] = blend_premul(dst_row[px_i], sp);
        }
    }
    return 1;
}
