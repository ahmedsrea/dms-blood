#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <math.h>
#include <limits.h>
#include <malloc.h>
#include <setjmp.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H
#include FT_LCD_FILTER_H
#include <png.h>
#include <jpeglib.h>
#include <webp/decode.h>

#define GLYPH_CACHE_BITS 11
#define GLYPH_CACHE_SIZE (1u << GLYPH_CACHE_BITS)
#define GLYPH_CACHE_MASK (GLYPH_CACHE_SIZE - 1u)
#define GLYPH_HALF_CAP   (256u * 1024u)
#define MAX_ELLIP_BM     8192u
#define MAX_IMAGE_DIM    8192u
#define MAX_FALLBACKS    4

typedef struct {
    uint64_t key;
    int16_t left;
    int16_t top;
    uint16_t width;
    uint16_t rows;
    float advance;
    uint32_t offset;
    uint32_t gen;
    uint8_t half;
    uint8_t is_lcd;
    uint8_t valid;
} CachedGlyph;

typedef struct {
    FT_Library lib;
    FT_Face face_regular;
    FT_Face face_bold;
    FT_Face face_mono;
    FT_Face face_mono_bold;
    FT_Face fallbacks[MAX_FALLBACKS];
    int num_fallbacks;
    int fallbacks_loaded;
    int cjk_fallback_loaded;
    int shared_var_face;
    int shared_mono_var_face;
    int last_var_bold;
    int last_mono_var_bold;
    int bold_needs_embolden;
    int mono_bold_needs_embolden;
    int initialized;
    float font_scale;
    char req_sans[128];
    char req_mono[128];
    uint16_t last_reg_sz;
    uint16_t last_bold_sz;
    uint16_t last_mono_sz;
    uint16_t last_mono_bold_sz;
    float last_reg_asc;
    float last_bold_asc;
    float last_mono_asc;
    float last_mono_bold_asc;
    uint16_t last_fb_sz[MAX_FALLBACKS];
    CachedGlyph cache[GLYPH_CACHE_SIZE];
    uint8_t *halves[2];
    uint32_t half_used[2];
    uint32_t half_gen[2];
    uint8_t active_half;
} DmsFontCtx;

static DmsFontCtx g_ctx = { .font_scale = 1.0f };

/* Compact cached 320x180 wallpaper thumbnail (only ~230 KiB!) for true Liquid Glass backdrop sampling in layer popouts. */
#define GLASS_THUMB_W 320u
#define GLASS_THUMB_H 180u
static uint32_t *g_glass_thumb = NULL;
static char g_glass_path[1024] = {0};
static int g_glass_fit = -1;
static uint32_t *g_glass_roi_a = NULL;
static uint32_t *g_glass_roi_b = NULL;
static size_t g_glass_roi_cap = 0;

static const char *find_first_existing(const char *const *paths) {
    for (int i = 0; paths[i] != NULL; i++) {
        if (access(paths[i], R_OK) == 0) return paths[i];
    }
    return NULL;
}

static int apply_variable_weight(FT_Face face, long weight) {
    if (!face || !FT_HAS_MULTIPLE_MASTERS(face)) return 0;
    FT_MM_Var *mm = NULL;
    if (FT_Get_MM_Var(face, &mm) != 0 || !mm) return 0;
    int applied = 0;
    FT_Fixed coords[16];
    FT_UInt n = mm->num_axis < 16 ? mm->num_axis : 16;
    for (FT_UInt i = 0; i < n; i++) {
        coords[i] = mm->axis[i].def;
        if (mm->axis[i].tag == FT_MAKE_TAG('w', 'g', 'h', 't')) {
            FT_Fixed w = (FT_Fixed)(weight << 16);
            if (w < mm->axis[i].minimum) w = mm->axis[i].minimum;
            if (w > mm->axis[i].maximum) w = mm->axis[i].maximum;
            coords[i] = w;
            applied = 1;
        }
    }
    if (applied) {
        FT_Set_Var_Design_Coordinates(face, n, coords);
    }
    FT_Done_MM_Var(g_ctx.lib, mm);
    return applied;
}


static void load_fallbacks_lazy(uint32_t cp) {
    if (!g_ctx.lib) return;
    if (!g_ctx.fallbacks_loaded) {
        g_ctx.fallbacks_loaded = 1;
        static const char *const FB_CANDIDATES[] = {
            "/usr/share/fonts/TTF/DejaVuSans.ttf",
            "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf",
            "/usr/share/fonts/noto/NotoSansSymbols-Regular.ttf",
            "/usr/share/fonts/noto/NotoSansArabic-Regular.ttf",
            "/usr/share/fonts/gnu-free/FreeSans.otf",
            NULL
        };
        for (int i = 0; FB_CANDIDATES[i] != NULL && g_ctx.num_fallbacks < MAX_FALLBACKS - 1; i++) {
            if (access(FB_CANDIDATES[i], R_OK) == 0) {
                FT_Face fb = NULL;
                if (FT_New_Face(g_ctx.lib, FB_CANDIDATES[i], 0, &fb) == 0 && fb) {
                    g_ctx.fallbacks[g_ctx.num_fallbacks++] = fb;
                }
            }
        }
    }
    /* Defer heavy NotoSansCJK-Regular.ttc (~20MB TTC) until a CJK codepoint is actually requested. */
    if (!g_ctx.cjk_fallback_loaded && cp >= 0x2E80u && g_ctx.num_fallbacks < MAX_FALLBACKS) {
        g_ctx.cjk_fallback_loaded = 1;
        const char *cjk = "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc";
        if (access(cjk, R_OK) == 0) {
            FT_Face fb = NULL;
            if (FT_New_Face(g_ctx.lib, cjk, 0, &fb) == 0 && fb) {
                g_ctx.fallbacks[g_ctx.num_fallbacks++] = fb;
            }
        }
    }
}

static int resolve_family_path(const char *family, int mono, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return 0;
    out[0] = '\0';
    if (!family || family[0] == '\0' || strcasecmp(family, "Auto") == 0) return 0;
    if (family[0] == '/' && access(family, R_OK) == 0) {
        size_t n = strlen(family);
        if (n >= out_cap) return 0;
        memcpy(out, family, n + 1);
        return 1;
    }
    /* Safe bounded fc-match lookup only when user explicitly configures a custom font family (cached once). */
    for (size_t i = 0; family[i]; i++) {
        unsigned char c = (unsigned char)family[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == ' ' || c == '-' || c == '_')) {
            return 0;
        }
    }
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "fc-match -f '%%{file}' '%s%s' 2>/dev/null", family, mono ? ":monospace" : "");
    FILE *fp = popen(cmd, "r");
    if (!fp) return 0;
    size_t n = fread(out, 1, out_cap - 1, fp);
    pclose(fp);
    out[n] = '\0';
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' || out[n - 1] == ' ')) {
        out[--n] = '\0';
    }
    return (n > 0 && access(out, R_OK) == 0) ? 1 : 0;
}

static void reset_glyph_cache(void) {
    memset(g_ctx.cache, 0, sizeof(g_ctx.cache));
    g_ctx.half_used[0] = 0;
    g_ctx.half_used[1] = 0;
    g_ctx.half_gen[0]++;
    if (g_ctx.half_gen[0] == 0) g_ctx.half_gen[0] = 1;
    g_ctx.half_gen[1] = 0;
    g_ctx.active_half = 0;
    g_ctx.last_reg_sz = 0;
    g_ctx.last_bold_sz = 0;
    g_ctx.last_mono_sz = 0;
    g_ctx.last_mono_bold_sz = 0;
}

static void load_mono_faces(void) {
    if (!g_ctx.lib) return;
    if (g_ctx.face_mono_bold && g_ctx.face_mono_bold != g_ctx.face_mono) {
        FT_Done_Face(g_ctx.face_mono_bold);
    }
    if (g_ctx.face_mono) {
        FT_Done_Face(g_ctx.face_mono);
    }
    g_ctx.face_mono = NULL;
    g_ctx.face_mono_bold = NULL;
    g_ctx.shared_mono_var_face = 0;
    g_ctx.mono_bold_needs_embolden = 0;

    static const char *const MONO_CANDIDATES[] = {
        "/usr/share/fonts/TTF/JetBrainsMonoNerdFont-Regular.ttf",
        "/usr/share/fonts/TTF/JetBrainsMono-Regular.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaMono-Regular.ttf",
        "/usr/share/fonts/noto/NotoSansMono-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/liberation/LiberationMono-Regular.ttf",
        "/usr/share/fonts/gnu-free/FreeMono.otf",
        NULL
    };
    static const char *const MONO_BOLD_CANDIDATES[] = {
        "/usr/share/fonts/TTF/JetBrainsMonoNerdFont-Bold.ttf",
        "/usr/share/fonts/TTF/JetBrainsMono-Bold.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaMono-Bold.ttf",
        "/usr/share/fonts/noto/NotoSansMono-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSansMono-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationMono-Bold.ttf",
        NULL
    };
    char custom_path[512] = {0};
    const char *mpath = resolve_family_path(g_ctx.req_mono, 1, custom_path, sizeof(custom_path))
        ? custom_path
        : find_first_existing(MONO_CANDIDATES);
    if (!mpath) return;
    if (FT_New_Face(g_ctx.lib, mpath, 0, &g_ctx.face_mono) == 0 && g_ctx.face_mono) {
        if (FT_HAS_MULTIPLE_MASTERS(g_ctx.face_mono)) {
            apply_variable_weight(g_ctx.face_mono, 450);
            g_ctx.last_mono_var_bold = 0;
            /* Open a dedicated second FT_Face pinned ONCE to bold weight 650 so rendering
             * NEVER calls FT_Set_Var_Design_Coordinates on bold<->regular transitions! */
            if (FT_New_Face(g_ctx.lib, mpath, 0, &g_ctx.face_mono_bold) == 0 && g_ctx.face_mono_bold) {
                apply_variable_weight(g_ctx.face_mono_bold, 650);
                g_ctx.shared_mono_var_face = 0;
            } else {
                g_ctx.face_mono_bold = g_ctx.face_mono;
                g_ctx.shared_mono_var_face = 1;
            }
        } else {
            const char *mb = find_first_existing(MONO_BOLD_CANDIDATES);
            if (!custom_path[0] && mb && strcmp(mb, mpath) != 0) {
                FT_New_Face(g_ctx.lib, mb, 0, &g_ctx.face_mono_bold);
            }
            if (!g_ctx.face_mono_bold) {
                g_ctx.face_mono_bold = g_ctx.face_mono;
                g_ctx.mono_bold_needs_embolden = 1;
            }
        }
    }
}

static void load_sans_faces(void) {
    if (!g_ctx.lib) return;
    if (g_ctx.face_bold && g_ctx.face_bold != g_ctx.face_regular) {
        FT_Done_Face(g_ctx.face_bold);
    }
    if (g_ctx.face_regular) {
        FT_Done_Face(g_ctx.face_regular);
    }
    g_ctx.face_regular = NULL;
    g_ctx.face_bold = NULL;
    g_ctx.shared_var_face = 0;
    g_ctx.bold_needs_embolden = 0;

    static const char *const REG_CANDIDATES[] = {
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/inter/Inter-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/gnu-free/FreeSans.otf",
        NULL
    };
    static const char *const BOLD_CANDIDATES[] = {
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/inter/Inter-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
        NULL
    };

    char custom_path[512] = {0};
    const char *env_reg = getenv("DMS_FONT_REGULAR");
    const char *reg_path = resolve_family_path(g_ctx.req_sans, 0, custom_path, sizeof(custom_path))
        ? custom_path
        : ((env_reg && access(env_reg, R_OK) == 0) ? env_reg : find_first_existing(REG_CANDIDATES));
    if (reg_path) {
        if (FT_New_Face(g_ctx.lib, reg_path, 0, &g_ctx.face_regular) == 0 && g_ctx.face_regular) {
            apply_variable_weight(g_ctx.face_regular, 450);
            g_ctx.last_var_bold = 0;
        }
    }

    const char *env_bold = getenv("DMS_FONT_BOLD");
    const char *bold_path = custom_path[0]
        ? custom_path
        : ((env_bold && access(env_bold, R_OK) == 0) ? env_bold : find_first_existing(BOLD_CANDIDATES));
    int same_file = (reg_path && bold_path && strcmp(reg_path, bold_path) == 0);
    if (same_file && g_ctx.face_regular && FT_HAS_MULTIPLE_MASTERS(g_ctx.face_regular)) {
        /* Open a dedicated second FT_Face pinned ONCE to bold weight 650 so Settings/Launcher
         * alternating bold titles & regular subtitles NEVER re-parse OpenType fvar/gvar tables! */
        if (FT_New_Face(g_ctx.lib, bold_path, 0, &g_ctx.face_bold) == 0 && g_ctx.face_bold) {
            apply_variable_weight(g_ctx.face_bold, 650);
            g_ctx.shared_var_face = 0;
            g_ctx.bold_needs_embolden = 0;
        } else {
            g_ctx.face_bold = g_ctx.face_regular;
            g_ctx.shared_var_face = 1;
            g_ctx.bold_needs_embolden = 0;
        }
    } else if (bold_path && !same_file) {
        FT_New_Face(g_ctx.lib, bold_path, 0, &g_ctx.face_bold);
        if (g_ctx.face_bold && FT_HAS_MULTIPLE_MASTERS(g_ctx.face_bold)) {
            apply_variable_weight(g_ctx.face_bold, 650);
        }
    } else if (g_ctx.face_regular) {
        g_ctx.face_bold = g_ctx.face_regular;
        g_ctx.bold_needs_embolden = 1;
    }
}

static uint8_t g_gamma_light[256];
static uint8_t g_gamma_dark[256];
static int g_gamma_ready = 0;

static void init_gamma_luts(void) {
    if (g_gamma_ready) return;
    g_gamma_ready = 1;
    g_gamma_light[0] = 0;
    g_gamma_dark[0] = 0;
    for (int i = 1; i < 256; i++) {
        float x = (float)i / 255.0f;
        int vl = (int)roundf(powf(x, 0.74f) * 255.0f);
        int vd = (int)roundf(powf(x, 0.88f) * 255.0f);
        g_gamma_light[i] = (uint8_t)(vl > 255 ? 255 : (vl < 1 ? 1 : vl));
        g_gamma_dark[i] = (uint8_t)(vd > 255 ? 255 : (vd < 1 ? 1 : vd));
    }
}

int32_t dms_font_init(void) {
    if (g_ctx.initialized) return g_ctx.face_regular ? 1 : 0;
    g_ctx.initialized = 1;
    /* Force all >=128 KiB allocations (PNG/WebP/JPEG decodes & thumbnails) to use mmap()/munmap()
     * so freed image buffers return 100% of RAM to Linux immediately instead of sticking in glibc thread arenas! */
    mallopt(M_ARENA_MAX, 2);
    mallopt(M_MMAP_THRESHOLD, 131072);
    mallopt(M_TRIM_THRESHOLD, 131072);
    init_gamma_luts();
    if (g_ctx.font_scale <= 0.0f) g_ctx.font_scale = 1.0f;
    if (FT_Init_FreeType(&g_ctx.lib) != 0) return 0;
    FT_Library_SetLcdFilter(g_ctx.lib, FT_LCD_FILTER_DEFAULT);

    load_sans_faces();
    g_ctx.halves[0] = (uint8_t *)malloc(GLYPH_HALF_CAP);
    g_ctx.halves[1] = NULL; /* Lazy-allocated only on first arena rollover (-256 KiB idle heap!) */
    g_ctx.half_used[0] = 0;
    g_ctx.half_used[1] = 0;
    g_ctx.half_gen[0] = 1;
    g_ctx.half_gen[1] = 0;
    g_ctx.active_half = 0;
    return g_ctx.face_regular ? 1 : 0;
}

void dms_font_set_families(const uint8_t *sans, size_t sans_len, const uint8_t *mono, size_t mono_len) {
    char ns[128] = {0}, nm[128] = {0};
    if (sans && sans_len > 0) {
        size_t n = sans_len < sizeof(ns) - 1 ? sans_len : sizeof(ns) - 1;
        memcpy(ns, sans, n); ns[n] = '\0';
    }
    if (mono && mono_len > 0) {
        size_t n = mono_len < sizeof(nm) - 1 ? mono_len : sizeof(nm) - 1;
        memcpy(nm, mono, n); nm[n] = '\0';
    }
    int sans_changed = strcmp(g_ctx.req_sans, ns) != 0;
    int mono_changed = strcmp(g_ctx.req_mono, nm) != 0;
    if (!sans_changed && !mono_changed) return;
    memcpy(g_ctx.req_sans, ns, sizeof(g_ctx.req_sans));
    memcpy(g_ctx.req_mono, nm, sizeof(g_ctx.req_mono));
    if (g_ctx.initialized && g_ctx.lib) {
        if (sans_changed) load_sans_faces();
        if (mono_changed && g_ctx.face_mono) load_mono_faces();
        reset_glyph_cache();
    }
}

void dms_font_set_scale(float scale) {
    if (!isfinite(scale) || scale < 0.7f) scale = 0.7f;
    if (scale > 2.5f) scale = 2.5f;
    g_ctx.font_scale = scale;
}

void dms_font_trim_memory(void) {
    free(g_glass_roi_a);
    free(g_glass_roi_b);
    g_glass_roi_a = NULL;
    g_glass_roi_b = NULL;
    g_glass_roi_cap = 0;
    malloc_trim(0);
}

/* Strict RFC 3629 UTF-8 decoder. */
static inline uint32_t decode_utf8(const uint8_t *s, size_t len, size_t *pos) {
    uint8_t c = s[*pos];
    if (c < 0x80u) {
        (*pos)++;
        return c;
    }
    if (c >= 0xC2u && c <= 0xDFu && *pos + 1 < len) {
        uint8_t b1 = s[*pos + 1];
        if ((b1 & 0xC0u) == 0x80u) {
            *pos += 2;
            return ((uint32_t)(c & 0x1Fu) << 6) | (uint32_t)(b1 & 0x3Fu);
        }
    } else if (c >= 0xE0u && c <= 0xEFu && *pos + 2 < len) {
        uint8_t b1 = s[*pos + 1];
        uint8_t b2 = s[*pos + 2];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(c & 0x0Fu) << 12) | ((uint32_t)(b1 & 0x3Fu) << 6) | (uint32_t)(b2 & 0x3Fu);
            if (cp >= 0x800u && !(cp >= 0xD800u && cp <= 0xDFFFu)) {
                *pos += 3;
                return cp;
            }
        }
    } else if (c >= 0xF0u && c <= 0xF4u && *pos + 3 < len) {
        uint8_t b1 = s[*pos + 1];
        uint8_t b2 = s[*pos + 2];
        uint8_t b3 = s[*pos + 3];
        if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
            uint32_t cp = ((uint32_t)(c & 0x07u) << 18) | ((uint32_t)(b1 & 0x3Fu) << 12)
                        | ((uint32_t)(b2 & 0x3Fu) << 6) | (uint32_t)(b3 & 0x3Fu);
            if (cp >= 0x10000u && cp <= 0x10FFFFu) {
                *pos += 4;
                return cp;
            }
        }
    }
    (*pos)++;
    return 0xFFFDu;
}

static inline uint16_t clamp_px_size(float px_size) {
    float eff = px_size * (g_ctx.font_scale > 0.0f ? g_ctx.font_scale : 1.0f);
    if (!isfinite(eff) || eff < 6.0f) return 6u;
    if (eff > 512.0f) return 512u;
    return (uint16_t)roundf(eff);
}

typedef struct {
    FT_Face face;
    uint16_t sz;
    float asc;
} AscCacheEntry;

static AscCacheEntry g_asc_cache[32];

static float cached_ascender(FT_Face face, uint16_t sz) {
    uint32_t slot = (((uint32_t)(uintptr_t)face >> 4) ^ ((uint32_t)sz * 2654435761u)) & 31u;
    if (g_asc_cache[slot].face == face && g_asc_cache[slot].sz == sz) {
        return g_asc_cache[slot].asc;
    }
    if (face->units_per_EM > 0) {
        float asc = ((float)face->ascender * (float)sz) / (float)face->units_per_EM;
        g_asc_cache[slot].face = face;
        g_asc_cache[slot].sz = sz;
        g_asc_cache[slot].asc = asc;
        return asc;
    }
    return (float)sz * 0.8f;
}

static FT_Face select_face_ex(int32_t bold, int32_t mono, uint16_t sz, float *out_asc) {
    if (!g_ctx.initialized) dms_font_init();
    int want_bold = bold ? 1 : 0;
    if (mono) {
        if (!g_ctx.face_mono) load_mono_faces();
        if (g_ctx.face_mono) {
            FT_Face mface = (want_bold && g_ctx.face_mono_bold) ? g_ctx.face_mono_bold : g_ctx.face_mono;
            if (out_asc) *out_asc = cached_ascender(mface, sz);
            return mface;
        }
    }
    FT_Face face = (want_bold && g_ctx.face_bold) ? g_ctx.face_bold : g_ctx.face_regular;
    if (!face) return NULL;
    if (out_asc) *out_asc = cached_ascender(face, sz);
    return face;
}

static int ensure_face_size(FT_Face face, uint16_t sz, int32_t bold, int32_t mono) {
    int want_bold = bold ? 1 : 0;
    if (mono) {
        if (g_ctx.shared_mono_var_face && g_ctx.last_mono_var_bold != want_bold) {
            apply_variable_weight(face, want_bold ? 650 : 450);
            g_ctx.last_mono_var_bold = want_bold;
            g_ctx.last_mono_sz = 0;
        }
        if (want_bold && g_ctx.face_mono_bold && g_ctx.face_mono_bold != g_ctx.face_mono) {
            if (g_ctx.last_mono_bold_sz != sz) {
                if (FT_Set_Pixel_Sizes(face, 0, sz) != 0) return 0;
                g_ctx.last_mono_bold_sz = sz;
            }
        } else if (g_ctx.last_mono_sz != sz) {
            if (FT_Set_Pixel_Sizes(face, 0, sz) != 0) return 0;
            g_ctx.last_mono_sz = sz;
        }
        return 1;
    }
    if (g_ctx.shared_var_face && g_ctx.last_var_bold != want_bold) {
        apply_variable_weight(face, want_bold ? 650 : 450);
        g_ctx.last_var_bold = want_bold;
        g_ctx.last_reg_sz = 0;
    }
    if (want_bold && g_ctx.face_bold && g_ctx.face_bold != g_ctx.face_regular) {
        if (g_ctx.last_bold_sz != sz) {
            if (FT_Set_Pixel_Sizes(face, 0, sz) != 0) return 0;
            g_ctx.last_bold_sz = sz;
        }
    } else if (g_ctx.last_reg_sz != sz) {
        if (FT_Set_Pixel_Sizes(face, 0, sz) != 0) return 0;
        g_ctx.last_reg_sz = sz;
    }
    return 1;
}

static inline uint32_t hash_key(uint64_t k) {
    k ^= k >> 33;
    k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33;
    return (uint32_t)(k & GLYPH_CACHE_MASK);
}

static inline int glyph_entry_live(const CachedGlyph *e, uint64_t key) {
    if (!e->valid || e->key != key) return 0;
    if (e->width == 0 || e->rows == 0) return 1;
    return e->gen == g_ctx.half_gen[e->half];
}

static const CachedGlyph *get_glyph(FT_Face face, uint32_t cp, uint16_t sz, int32_t bold, int32_t mono) {
    uint64_t key = ((uint64_t)cp << 21) | ((uint64_t)sz << 2) | ((uint64_t)(mono ? 1 : 0) << 1) | (uint64_t)(bold ? 1 : 0);
    uint32_t slot_idx = hash_key(key);
    CachedGlyph *entry = &g_ctx.cache[slot_idx];
    if (glyph_entry_live(entry, key)) {
        return entry;
    }

    FT_Face use_face = face;
    FT_UInt idx = FT_Get_Char_Index(face, cp);
    if (idx == 0 && cp >= 0x80u) {
        load_fallbacks_lazy(cp);
        for (int f = 0; f < g_ctx.num_fallbacks; f++) {
            FT_UInt fidx = FT_Get_Char_Index(g_ctx.fallbacks[f], cp);
            if (fidx != 0) {
                if (g_ctx.last_fb_sz[f] != sz) {
                    if (FT_Set_Pixel_Sizes(g_ctx.fallbacks[f], 0, sz) != 0) continue;
                    g_ctx.last_fb_sz[f] = sz;
                }
                use_face = g_ctx.fallbacks[f];
                idx = fidx;
                break;
            }
        }
    }
    if (use_face == face && !ensure_face_size(face, sz, bold, mono)) return NULL;

    if (FT_Load_Glyph(use_face, idx, FT_LOAD_DEFAULT | FT_LOAD_TARGET_LCD) != 0) return NULL;
    int need_emb = bold && (mono ? g_ctx.mono_bold_needs_embolden : (g_ctx.bold_needs_embolden || use_face != face));
    if (need_emb && use_face->glyph->format == FT_GLYPH_FORMAT_OUTLINE) {
        FT_Outline_Embolden(&use_face->glyph->outline, 32);
    }
    if (FT_Render_Glyph(use_face->glyph, FT_RENDER_MODE_LCD) != 0) {
        if (FT_Render_Glyph(use_face->glyph, FT_RENDER_MODE_NORMAL) != 0) return NULL;
    }

    FT_GlyphSlot slot = use_face->glyph;
    FT_Bitmap *bm = &slot->bitmap;
    uint8_t is_lcd = (bm->pixel_mode == FT_PIXEL_MODE_LCD) ? 1u : 0u;
    uint32_t row_bytes = bm->width;
    uint32_t bw = is_lcd ? (bm->width / 3u) : bm->width;
    uint32_t bh = bm->rows;
    uint32_t bytes = row_bytes * bh;

    uint32_t off = 0;
    uint8_t half = g_ctx.active_half;
    uint32_t gen = g_ctx.half_gen[half];
    if (bytes > 0 && g_ctx.halves[0]) {
        if (bytes > GLYPH_HALF_CAP) {
            bw = 0;
            bh = 0;
        } else {
            if (g_ctx.half_used[half] + bytes > GLYPH_HALF_CAP) {
                uint8_t next_half = half ^ 1u;
                if (!g_ctx.halves[next_half]) {
                    g_ctx.halves[next_half] = (uint8_t *)malloc(GLYPH_HALF_CAP);
                }
                if (!g_ctx.halves[next_half]) next_half = half;
                uint32_t next_gen = g_ctx.half_gen[half] + 1u;
                if (next_gen == 0u) next_gen = 1u;
                g_ctx.active_half = next_half;
                g_ctx.half_used[next_half] = 0;
                g_ctx.half_gen[next_half] = next_gen;
                half = next_half;
                gen = next_gen;
            }
            off = g_ctx.half_used[half];
            uint8_t *dst = g_ctx.halves[half] + off;
            uint32_t pitch = (uint32_t)abs(bm->pitch);
            for (uint32_t r = 0; r < bh; r++) {
                memcpy(dst + r * row_bytes, bm->buffer + r * pitch, row_bytes);
            }
            g_ctx.half_used[half] += bytes;
        }
    }

    entry->key = key;
    entry->left = (int16_t)slot->bitmap_left;
    entry->top = (int16_t)slot->bitmap_top;
    entry->width = (uint16_t)bw;
    entry->rows = (uint16_t)bh;
    entry->advance = (float)(slot->advance.x) / 64.0f;
    entry->offset = off;
    entry->half = half;
    entry->gen = gen;
    entry->is_lcd = is_lcd;
    entry->valid = 1;
    return entry;
}

float dms_font_measure_w_ex(const uint8_t *text, size_t text_len, float px_size, int32_t bold, int32_t mono) {
    uint16_t sz = clamp_px_size(px_size);
    FT_Face face = select_face_ex(bold, mono, sz, NULL);
    if (!face || !text || text_len == 0) return 0.0f;
    float pen_x = 0.0f;
    size_t pos = 0;
    while (pos < text_len) {
        uint32_t cp = decode_utf8(text, text_len, &pos);
        const CachedGlyph *g = get_glyph(face, cp, sz, bold, mono);
        if (g) pen_x += g->advance;
    }
    return pen_x;
}

float dms_font_measure_w(const uint8_t *text, size_t text_len, float px_size, int32_t bold) {
    return dms_font_measure_w_ex(text, text_len, px_size, bold, 0);
}

static inline uint32_t blend_pixel(uint32_t dst, uint32_t sr, uint32_t sg, uint32_t sb, uint32_t sa) {
    if (sa == 0) return dst;
    uint32_t pr = (sr * sa + 127) / 255;
    uint32_t pg = (sg * sa + 127) / 255;
    uint32_t pb = (sb * sa + 127) / 255;
    if (sa == 255) return (255u << 24) | (pr << 16) | (pg << 8) | pb;
    uint32_t inv = 255u - sa;
    uint32_t da = (dst >> 24) & 255u;
    uint32_t dr = (dst >> 16) & 255u;
    uint32_t dg = (dst >> 8) & 255u;
    uint32_t db = dst & 255u;
    uint32_t oa = sa + (da * inv + 127) / 255;
    uint32_t or_ = pr + (dr * inv + 127) / 255;
    uint32_t og = pg + (dg * inv + 127) / 255;
    uint32_t ob = pb + (db * inv + 127) / 255;
    if (oa > 255) oa = 255;
    if (or_ > 255) or_ = 255;
    if (og > 255) og = 255;
    if (ob > 255) ob = 255;
    return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static inline void blit_bitmap(
    uint32_t *pixels, uint32_t width, uint32_t height, float clip_right,
    const uint8_t *bm, int16_t left, int16_t top, uint16_t bw, uint16_t bh, uint8_t is_lcd,
    float pen_x, float baseline_y,
    uint32_t cr, uint32_t cg, uint32_t cb, uint32_t ca
) {
    if (!bm || bw == 0 || bh == 0) return;
    int gx = (int)roundf(pen_x) + (int)left;
    int gy = (int)roundf(baseline_y) - (int)top;
    int max_x = (int)clip_right;
    if (max_x > (int)width) max_x = (int)width;
    const uint8_t *lut = (((cr * 77u + cg * 150u + cb * 29u) >> 8) >= 128u) ? g_gamma_light : g_gamma_dark;
    uint32_t row_stride = is_lcd ? ((uint32_t)bw * 3u) : (uint32_t)bw;

    for (uint32_t row = 0; row < bh; row++) {
        int dy = gy + (int)row;
        if (dy < 0 || dy >= (int)height) continue;
        const uint8_t *src_row = bm + row * row_stride;
        uint32_t *dst_row = pixels + (size_t)dy * (size_t)width;
        if (is_lcd) {
            for (uint32_t col = 0; col < bw; col++) {
                int dx = gx + (int)col;
                if (dx < 0 || dx >= max_x) continue;
                uint32_t rr = src_row[col * 3u];
                uint32_t rg = src_row[col * 3u + 1u];
                uint32_t rb = src_row[col * 3u + 2u];
                if ((rr | rg | rb) == 0) continue;
                uint32_t ar = (ca * (uint32_t)lut[rr] + 127u) / 255u;
                uint32_t ag = (ca * (uint32_t)lut[rg] + 127u) / 255u;
                uint32_t ab = (ca * (uint32_t)lut[rb] + 127u) / 255u;
                uint32_t dst = dst_row[dx];
                uint32_t da = (dst >> 24) & 255u;
                if (da >= 245u) {
                    /* True 3x horizontal LCD RGB subpixel antialiasing on opaque/near-opaque surfaces! */
                    uint32_t dr = (dst >> 16) & 255u;
                    uint32_t dg = (dst >> 8) & 255u;
                    uint32_t db = dst & 255u;
                    uint32_t or_ = (cr * ar + dr * (255u - ar) + 127u) / 255u;
                    uint32_t og = (cg * ag + dg * (255u - ag) + 127u) / 255u;
                    uint32_t ob = (cb * ab + db * (255u - ab) + 127u) / 255u;
                    dst_row[dx] = (255u << 24) | (or_ << 16) | (og << 8) | ob;
                } else {
                    /* Fringe-free averaged coverage on transparent surfaces (e.g. transparent bar). */
                    uint32_t avg = (ar + ag + ab + 1u) / 3u;
                    if (avg > 0) dst_row[dx] = blend_pixel(dst, cr, cg, cb, avg);
                }
            }
        } else {
            for (uint32_t col = 0; col < bw; col++) {
                int dx = gx + (int)col;
                if (dx < 0 || dx >= max_x) continue;
                uint32_t raw = src_row[col];
                if (raw == 0) continue;
                uint32_t cov = lut[raw];
                uint32_t eff_a = (ca * cov + 127) / 255;
                dst_row[dx] = blend_pixel(dst_row[dx], cr, cg, cb, eff_a);
            }
        }
    }
}

static inline void blit_cached_glyph(
    uint32_t *pixels, uint32_t width, uint32_t height, float clip_right,
    const CachedGlyph *g, float pen_x, float baseline_y,
    uint32_t cr, uint32_t cg, uint32_t cb, uint32_t ca
) {
    if (!g || g->width == 0 || g->rows == 0 || !g_ctx.halves[g->half]) return;
    const uint8_t *bm = g_ctx.halves[g->half] + g->offset;
    blit_bitmap(pixels, width, height, clip_right, bm, g->left, g->top, g->width, g->rows, g->is_lcd, pen_x, baseline_y, cr, cg, cb, ca);
}

int32_t dms_font_draw_text_ex(
    uint32_t *pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    const uint8_t *text,
    size_t text_len,
    float box_x,
    float box_y,
    float box_w,
    float box_h,
    float px_size,
    int32_t bold,
    int32_t mono,
    int32_t align,
    uint32_t rgba_color
) {
    uint16_t sz = clamp_px_size(px_size);
    float asc = 0.0f;
    FT_Face face = select_face_ex(bold, mono, sz, &asc);
    if (!face || !pixels || !text || text_len == 0) return 0;
    if ((size_t)width * (size_t)height > pixels_len) return 0;

    uint32_t cr = (rgba_color >> 24) & 255u;
    uint32_t cg = (rgba_color >> 16) & 255u;
    uint32_t cb = (rgba_color >> 8) & 255u;
    uint32_t ca = rgba_color & 255u;
    if (ca == 0) return 1;

    float total_w = 0.0f;
    if (align != 0 || box_w > 0.0f) {
        size_t p = 0;
        while (p < text_len) {
            uint32_t cp = decode_utf8(text, text_len, &p);
            const CachedGlyph *g = get_glyph(face, cp, sz, bold, mono);
            if (g) total_w += g->advance;
        }
    }

    float pen_x = box_x;
    if (align == 1 && box_w > 0.0f) {
        pen_x = box_x + (box_w - total_w) * 0.5f;
        if (pen_x < box_x) pen_x = box_x;
    } else if (align == 2 && box_w > 0.0f) {
        pen_x = box_x + (box_w - total_w);
        if (pen_x < box_x) pen_x = box_x;
    }

    float cap_h = asc * 0.72f;
    float baseline_y = (box_h > 0.0f) ? (box_y + (box_h + cap_h) * 0.5f) : (box_y + asc);
    float clip_right = (box_w > 0.0f) ? (box_x + box_w) : (float)width;

    int has_ellip = 0;
    CachedGlyph ellip_copy = {0};
    uint8_t ellip_bm[MAX_ELLIP_BM];
    if (box_w > 0.0f && total_w > box_w) {
        const CachedGlyph *eg = get_glyph(face, 0x2026u, sz, bold, mono);
        if (eg) {
            uint32_t eb = (uint32_t)eg->width * (eg->is_lcd ? 3u : 1u) * (uint32_t)eg->rows;
            if (eb <= MAX_ELLIP_BM && (eb == 0 || g_ctx.halves[eg->half])) {
                ellip_copy = *eg;
                if (eb > 0) memcpy(ellip_bm, g_ctx.halves[eg->half] + eg->offset, eb);
                has_ellip = 1;
            }
        }
    }

    size_t pos = 0;
    while (pos < text_len) {
        size_t next_pos = pos;
        uint32_t cp = decode_utf8(text, text_len, &next_pos);
        const CachedGlyph *g = get_glyph(face, cp, sz, bold, mono);
        if (!g) { pos = next_pos; continue; }
        if (has_ellip) {
            int overflows = (next_pos < text_len)
                ? (pen_x + g->advance + ellip_copy.advance > clip_right)
                : (pen_x + g->advance > clip_right);
            if (overflows) {
                blit_bitmap(pixels, width, height, clip_right,
                    ellip_bm, ellip_copy.left, ellip_copy.top, ellip_copy.width, ellip_copy.rows, ellip_copy.is_lcd,
                    pen_x, baseline_y, cr, cg, cb, ca);
                break;
            }
        }
        blit_cached_glyph(pixels, width, height, clip_right, g, pen_x, baseline_y, cr, cg, cb, ca);
        pen_x += g->advance;
        pos = next_pos;
    }
    return 1;
}

int32_t dms_font_draw_text(
    uint32_t *pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height,
    const uint8_t *text,
    size_t text_len,
    float box_x,
    float box_y,
    float box_w,
    float box_h,
    float px_size,
    int32_t bold,
    int32_t align,
    uint32_t rgba_color
) {
    return dms_font_draw_text_ex(pixels, pixels_len, width, height, text, text_len, box_x, box_y, box_w, box_h, px_size, bold, 0, align, rgba_color);
}

int32_t dms_font_save_png(
    const uint8_t *path_bytes,
    size_t path_len,
    const uint32_t *pixels,
    size_t pixels_len,
    uint32_t width,
    uint32_t height
) {
    if (!path_bytes || path_len == 0 || !pixels || width == 0 || height == 0) return -1;
    if (width > MAX_IMAGE_DIM || height > MAX_IMAGE_DIM) return -1;
    if ((size_t)width * (size_t)height > pixels_len) return -1;

    char *path = (char *)malloc(path_len + 1);
    if (!path) return -1;
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';

    FILE *fp = fopen(path, "wb");
    free(path);
    if (!fp) return -1;

    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) { fclose(fp); return -1; }
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_write_struct(&png, NULL); fclose(fp); return -1; }

    uint8_t *volatile row_buf = (uint8_t *)malloc((size_t)width * 4u);
    if (!row_buf) {
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return -1;
    }

    if (setjmp(png_jmpbuf(png))) {
        free(row_buf);
        png_destroy_write_struct(&png, &info);
        fclose(fp);
        return -1;
    }

    png_init_io(png, fp);
    png_set_compression_level(png, 1);
    png_set_filter(png, PNG_FILTER_TYPE_BASE, PNG_FILTER_SUB);
    png_set_IHDR(png, info, width, height, 8, PNG_COLOR_TYPE_RGBA,
                 PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);

    for (uint32_t y = 0; y < height; y++) {
        const uint32_t *src = pixels + (size_t)y * (size_t)width;
        for (uint32_t x = 0; x < width; x++) {
            uint32_t px = src[x];
            uint32_t a = (px >> 24) & 255u;
            uint32_t r = (px >> 16) & 255u;
            uint32_t g = (px >> 8) & 255u;
            uint32_t b = px & 255u;
            if (a > 0 && a < 255) {
                r = (r * 255u + a / 2) / a; if (r > 255) r = 255;
                g = (g * 255u + a / 2) / a; if (g > 255) g = 255;
                b = (b * 255u + a / 2) / a; if (b > 255) b = 255;
            }
            row_buf[x * 4 + 0] = (uint8_t)r;
            row_buf[x * 4 + 1] = (uint8_t)g;
            row_buf[x * 4 + 2] = (uint8_t)b;
            row_buf[x * 4 + 3] = (uint8_t)a;
        }
        png_write_row(png, row_buf);
    }

    free(row_buf);
    png_write_end(png, NULL);
    png_destroy_write_struct(&png, &info);
    fclose(fp);
    return 0;
}

/* ── Fast PNG / JPEG wallpaper decoder + streaming low-RAM seed sampler ── */

typedef struct {
    struct jpeg_error_mgr pub;
    jmp_buf env;
} JpegErrMgr;

static void jpeg_err_exit(j_common_ptr cinfo) {
    JpegErrMgr *err = (JpegErrMgr *)cinfo->err;
    longjmp(err->env, 1);
}

static void configure_png_rgb_transforms(png_structp png, png_infop info) {
    int color_type = png_get_color_type(png, info);
    int bit_depth = png_get_bit_depth(png, info);
    if (bit_depth == 16) png_set_strip_16(png);
    if (color_type == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color_type == PNG_COLOR_TYPE_GRAY && bit_depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (color_type == PNG_COLOR_TYPE_GRAY || color_type == PNG_COLOR_TYPE_GRAY_ALPHA) png_set_gray_to_rgb(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    /* Composite alpha cleanly over deep neutral background instead of stripping raw unblended RGB! */
    if ((color_type & PNG_COLOR_MASK_ALPHA) || png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_color_16 bg = { .index = 0, .red = 0x10, .green = 0x0E, .blue = 0x14, .gray = 0x10 };
        png_set_background(png, &bg, PNG_BACKGROUND_GAMMA_SCREEN, 0, 1.0);
    }
    png_set_interlace_handling(png);
    png_read_update_info(png, info);
}

static uint8_t *decode_png_rgb(FILE *fp, uint32_t *out_w, uint32_t *out_h) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return NULL;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); return NULL; }

    uint8_t *volatile rgb = NULL;
    png_bytep *volatile rows = NULL;
    if (setjmp(png_jmpbuf(png))) {
        free(rows);
        free(rgb);
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    png_uint_32 w = png_get_image_width(png, info);
    png_uint_32 h = png_get_image_height(png, info);
    if (w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) {
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }

    configure_png_rgb_transforms(png, info);

    size_t rowbytes = png_get_rowbytes(png, info);
    if (rowbytes < (size_t)w * 3u) {
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }
    rgb = (uint8_t *)malloc(rowbytes * (size_t)h);
    rows = (png_bytep *)malloc((size_t)h * sizeof(png_bytep));
    if (!rgb || !rows) {
        free(rows);
        free(rgb);
        png_destroy_read_struct(&png, &info, NULL);
        return NULL;
    }
    for (png_uint_32 y = 0; y < h; y++) rows[y] = rgb + (size_t)y * rowbytes;
    png_read_image(png, rows);
    png_destroy_read_struct(&png, &info, NULL);
    free(rows);

    *out_w = (uint32_t)w;
    *out_h = (uint32_t)h;
    return rgb;
}

static uint8_t *decode_jpeg_rgb_target(FILE *fp, uint32_t target_w, uint32_t target_h, uint32_t *out_w, uint32_t *out_h) {
    struct jpeg_decompress_struct cinfo;
    JpegErrMgr jerr;
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = jpeg_err_exit;

    uint8_t *volatile rgb = NULL;
    if (setjmp(jerr.env)) {
        free(rgb);
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_stdio_src(&cinfo, fp);
    jpeg_read_header(&cinfo, TRUE);
    cinfo.out_color_space = JCS_RGB;

    /* Use libjpeg native DCT downscaling when source is much larger than target (slashes decode RAM & CPU!). */
    if (target_w > 0 && target_h > 0) {
        unsigned int denom = 1;
        if (cinfo.image_width >= target_w * 8u && cinfo.image_height >= target_h * 8u) denom = 8;
        else if (cinfo.image_width >= target_w * 4u && cinfo.image_height >= target_h * 4u) denom = 4;
        else if (cinfo.image_width >= target_w * 2u && cinfo.image_height >= target_h * 2u) denom = 2;
        cinfo.scale_num = 1;
        cinfo.scale_denom = denom;
    }

    jpeg_start_decompress(&cinfo);

    uint32_t w = cinfo.output_width;
    uint32_t h = cinfo.output_height;
    if (w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM || cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    size_t stride = (size_t)w * 3u;
    rgb = (uint8_t *)malloc(stride * (size_t)h);
    if (!rgb) {
        jpeg_destroy_decompress(&cinfo);
        return NULL;
    }

    while (cinfo.output_scanline < h) {
        JSAMPROW row = rgb + (size_t)cinfo.output_scanline * stride;
        jpeg_read_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);

    *out_w = w;
    *out_h = h;
    return rgb;
}

static uint8_t *decode_webp_rgb_target(FILE *fp, uint32_t target_w, uint32_t target_h, uint32_t *out_w, uint32_t *out_h) {
    if (fseek(fp, 0, SEEK_END) != 0) return NULL;
    long fsz = ftell(fp);
    if (fsz <= 12 || fsz > 64L * 1024L * 1024L) return NULL;
    rewind(fp);
    uint8_t *data = (uint8_t *)malloc((size_t)fsz);
    if (!data) return NULL;
    if (fread(data, 1, (size_t)fsz, fp) != (size_t)fsz) {
        free(data);
        return NULL;
    }

    WebPDecoderConfig cfg;
    if (!WebPInitDecoderConfig(&cfg)) {
        free(data);
        return NULL;
    }
    if (WebPGetFeatures(data, (size_t)fsz, &cfg.input) != VP8_STATUS_OK) {
        free(data);
        return NULL;
    }
    uint32_t w = (uint32_t)cfg.input.width;
    uint32_t h = (uint32_t)cfg.input.height;
    if (w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) {
        free(data);
        return NULL;
    }

    uint32_t dw = w, dh = h;
    if (target_w > 0 && target_h > 0 && (w > target_w || h > target_h)) {
        float sx = (float)target_w / (float)w;
        float sy = (float)target_h / (float)h;
        float sc = sx > sy ? sx : sy;
        if (sc < 1.0f) {
            dw = (uint32_t)floorf((float)w * sc + 0.5f);
            dh = (uint32_t)floorf((float)h * sc + 0.5f);
            if (dw < 1) dw = 1;
            if (dh < 1) dh = 1;
            cfg.options.use_scaling = 1;
            cfg.options.scaled_width = (int)dw;
            cfg.options.scaled_height = (int)dh;
        }
    }

    uint8_t *rgb = (uint8_t *)malloc((size_t)dw * (size_t)dh * 3u);
    if (!rgb) {
        free(data);
        return NULL;
    }
    cfg.output.colorspace = MODE_RGB;
    cfg.output.is_external_memory = 1;
    cfg.output.u.RGBA.rgba = rgb;
    cfg.output.u.RGBA.stride = (int)(dw * 3u);
    cfg.output.u.RGBA.size = (size_t)dw * (size_t)dh * 3u;

    VP8StatusCode st = WebPDecode(data, (size_t)fsz, &cfg);
    free(data);
    if (st != VP8_STATUS_OK) {
        free(rgb);
        return NULL;
    }
    *out_w = dw;
    *out_h = dh;
    return rgb;
}

static uint8_t *decode_image_file_rgb(const uint8_t *path_bytes, size_t path_len, uint32_t target_w, uint32_t target_h, uint32_t *out_w, uint32_t *out_h) {
    if (!path_bytes || path_len == 0) return NULL;
    char *path = (char *)malloc(path_len + 1);
    if (!path) return NULL;
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';

    FILE *fp = fopen(path, "rb");
    free(path);
    if (!fp) return NULL;

    uint8_t magic[12] = {0};
    size_t n = fread(magic, 1, sizeof(magic), fp);
    rewind(fp);

    uint8_t *rgb = NULL;
    if (n >= 8 && png_sig_cmp(magic, 0, 8) == 0) {
        rgb = decode_png_rgb(fp, out_w, out_h);
    } else if (n >= 2 && magic[0] == 0xFFu && magic[1] == 0xD8u) {
        rgb = decode_jpeg_rgb_target(fp, target_w, target_h, out_w, out_h);
    } else if (n >= 12 && memcmp(magic, "RIFF", 4) == 0 && memcmp(magic + 8, "WEBP", 4) == 0) {
        rgb = decode_webp_rgb_target(fp, target_w, target_h, out_w, out_h);
    }
    fclose(fp);
    return rgb;
}

int32_t dms_font_load_wallpaper_argb(
    const uint8_t *path_bytes,
    size_t path_len,
    uint32_t *dst_pixels,
    size_t dst_len,
    uint32_t dst_w,
    uint32_t dst_h,
    int32_t fit_mode
) {
    if (!dst_pixels || dst_w == 0 || dst_h == 0 || (size_t)dst_w * (size_t)dst_h > dst_len) return 0;

    /* Instant 3ms SSD cache for full-screen desktop wallpapers (dst_w >= 800 && dst_h >= 480) so login
     * paints the live desktop wallpaper immediately without waiting 150-300ms for a 4K WebP/PNG decode! */
    char wcache_path[600] = {0};
    uint64_t wcache_key[5] = { 0x444D57505F31ULL, 0, 0, ((uint64_t)dst_w << 32) | (uint64_t)dst_h, (uint64_t)fit_mode };
    if (dst_w >= 800 && dst_h >= 480 && path_bytes && path_len > 0 && path_len < 512) {
        char pbuf[512];
        memcpy(pbuf, path_bytes, path_len);
        pbuf[path_len] = '\0';
        struct stat st;
        if (stat(pbuf, &st) == 0) {
            uint64_t ph = 14695981039346656037ULL;
            for (size_t i = 0; i < path_len; i++) { ph ^= path_bytes[i]; ph *= 1099511628211ULL; }
            wcache_key[1] = ph;
            wcache_key[2] = ((uint64_t)st.st_mtime << 24) ^ (uint64_t)st.st_size;
            const char *xdg = getenv("XDG_CACHE_HOME");
            const char *home = getenv("HOME");
            if (xdg && xdg[0]) {
                char dir[512];
                snprintf(dir, sizeof(dir), "%s/dms-blood", xdg);
                mkdir(dir, 0700);
                snprintf(wcache_path, sizeof(wcache_path), "%s/wallpaper_cache.raw", dir);
            } else if (home && home[0]) {
                char dir[512];
                snprintf(dir, sizeof(dir), "%s/.cache/dms-blood", home);
                mkdir(dir, 0700);
                snprintf(wcache_path, sizeof(wcache_path), "%s/wallpaper_cache.raw", dir);
            }
            if (wcache_path[0]) {
                FILE *cfp = fopen(wcache_path, "rb");
                if (cfp) {
                    uint64_t hdr[5] = {0};
                    size_t need = (size_t)dst_w * (size_t)dst_h;
                    if (fread(hdr, sizeof(uint64_t), 5, cfp) == 5 && memcmp(hdr, wcache_key, sizeof(hdr)) == 0) {
                        if (fread(dst_pixels, sizeof(uint32_t), need, cfp) == need) {
                            fclose(cfp);
                            return 1;
                        }
                    }
                    fclose(cfp);
                }
            }
        }
    }

    uint32_t sw = 0, sh = 0;
    uint8_t *rgb = decode_image_file_rgb(path_bytes, path_len, dst_w, dst_h, &sw, &sh);
    if (!rgb) return 0;

    float sx = (float)dst_w / (float)sw;
    float sy = (float)dst_h / (float)sh;
    float scale = (fit_mode == 1) ? (sx < sy ? sx : sy) : (sx > sy ? sx : sy);
    float draw_w = (float)sw * scale;
    float draw_h = (float)sh * scale;
    float off_x = ((float)dst_w - draw_w) * 0.5f;
    float off_y = ((float)dst_h - draw_h) * 0.5f;
    float inv_scale = 1.0f / scale;

    for (uint32_t y = 0; y < dst_h; y++) {
        float src_yf = ((float)y + 0.5f - off_y) * inv_scale - 0.5f;
        uint32_t *out_row = dst_pixels + (size_t)y * (size_t)dst_w;
        if (src_yf < -0.5f || src_yf > (float)sh - 0.5f) {
            for (uint32_t x = 0; x < dst_w; x++) out_row[x] = 0xFF100E14u;
            continue;
        }
        int y0 = (int)floorf(src_yf);
        float fy = src_yf - (float)y0;
        if (y0 < 0) { y0 = 0; fy = 0.0f; }
        int y1 = y0 + 1;
        if (y1 >= (int)sh) y1 = (int)sh - 1;
        const uint8_t *r0 = rgb + (size_t)y0 * (size_t)sw * 3u;
        const uint8_t *r1 = rgb + (size_t)y1 * (size_t)sw * 3u;

        for (uint32_t x = 0; x < dst_w; x++) {
            float src_xf = ((float)x + 0.5f - off_x) * inv_scale - 0.5f;
            if (src_xf < -0.5f || src_xf > (float)sw - 0.5f) {
                out_row[x] = 0xFF100E14u;
                continue;
            }
            int x0 = (int)floorf(src_xf);
            float fx = src_xf - (float)x0;
            if (x0 < 0) { x0 = 0; fx = 0.0f; }
            int x1 = x0 + 1;
            if (x1 >= (int)sw) x1 = (int)sw - 1;

            const uint8_t *p00 = r0 + (size_t)x0 * 3u;
            const uint8_t *p10 = r0 + (size_t)x1 * 3u;
            const uint8_t *p01 = r1 + (size_t)x0 * 3u;
            const uint8_t *p11 = r1 + (size_t)x1 * 3u;

            float w00 = (1.0f - fx) * (1.0f - fy);
            float w10 = fx * (1.0f - fy);
            float w01 = (1.0f - fx) * fy;
            float w11 = fx * fy;

            uint32_t rr = (uint32_t)(p00[0] * w00 + p10[0] * w10 + p01[0] * w01 + p11[0] * w11 + 0.5f);
            uint32_t gg = (uint32_t)(p00[1] * w00 + p10[1] * w10 + p01[1] * w01 + p11[1] * w11 + 0.5f);
            uint32_t bb = (uint32_t)(p00[2] * w00 + p10[2] * w10 + p01[2] * w01 + p11[2] * w11 + 0.5f);
            out_row[x] = 0xFF000000u | (rr << 16) | (gg << 8) | bb;
        }
    }

    free(rgb);
    if (wcache_path[0]) {
        char tmp[640];
        snprintf(tmp, sizeof(tmp), "%s.tmp", wcache_path);
        FILE *cfp = fopen(tmp, "wb");
        if (cfp) {
            size_t need = (size_t)dst_w * (size_t)dst_h;
            int ok = (fwrite(wcache_key, sizeof(uint64_t), 5, cfp) == 5 && fwrite(dst_pixels, sizeof(uint32_t), need, cfp) == need);
            fclose(cfp);
            if (ok) rename(tmp, wcache_path);
            else unlink(tmp);
        }
    }
    return 1;
}

/* Streaming single-row PNG sampler: samples 64x64 grid without allocating full w*h*3 buffer! */
static int32_t sample_png_streaming(FILE *fp, uint8_t *out_rgb, size_t out_cap) {
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
    if (!png) return 0;
    png_infop info = png_create_info_struct(png);
    if (!info) { png_destroy_read_struct(&png, NULL, NULL); return 0; }

    uint8_t *volatile row = NULL;
    if (setjmp(png_jmpbuf(png))) {
        free(row);
        png_destroy_read_struct(&png, &info, NULL);
        return 0;
    }

    png_init_io(png, fp);
    png_read_info(png, info);

    png_uint_32 w = png_get_image_width(png, info);
    png_uint_32 h = png_get_image_height(png, info);
    if (w == 0 || h == 0 || w > MAX_IMAGE_DIM || h > MAX_IMAGE_DIM) {
        png_destroy_read_struct(&png, &info, NULL);
        return 0;
    }
    int interlaced = (png_get_interlace_type(png, info) != PNG_INTERLACE_NONE);
    if (interlaced) {
        png_destroy_read_struct(&png, &info, NULL);
        return -1; /* Fallback to full decode for rare interlaced PNGs */
    }

    configure_png_rgb_transforms(png, info);
    size_t rowbytes = png_get_rowbytes(png, info);
    if (rowbytes < (size_t)w * 3u) {
        png_destroy_read_struct(&png, &info, NULL);
        return 0;
    }
    row = (uint8_t *)malloc(rowbytes);
    if (!row) {
        png_destroy_read_struct(&png, &info, NULL);
        return 0;
    }

    uint32_t grid = 64u;
    size_t written = 0;
    uint32_t next_gy = 0;
    uint32_t target_y = 0;
    for (png_uint_32 y = 0; y < h; y++) {
        png_read_row(png, row, NULL);
        while (next_gy < grid && y == target_y) {
            for (uint32_t gx = 0; gx < grid && written + 3 <= out_cap; gx++) {
                uint32_t sx = (gx * w) / grid;
                const uint8_t *p = row + (size_t)sx * 3u;
                out_rgb[written + 0] = p[0];
                out_rgb[written + 1] = p[1];
                out_rgb[written + 2] = p[2];
                written += 3;
            }
            next_gy++;
            if (next_gy < grid) target_y = (next_gy * h) / grid;
        }
    }

    free(row);
    png_destroy_read_struct(&png, &info, NULL);
    return (int32_t)written;
}

/* Sample up to 64x64 RGB8 pixels from a PNG/JPEG wallpaper using streaming / 1/8 DCT downscale (near-zero RAM!). */
int32_t dms_font_sample_image_rgb(
    const uint8_t *path_bytes,
    size_t path_len,
    uint8_t *out_rgb,
    size_t out_cap
) {
    if (!path_bytes || path_len == 0 || !out_rgb || out_cap < 3) return 0;
    char *path = (char *)malloc(path_len + 1);
    if (!path) return 0;
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';

    FILE *fp = fopen(path, "rb");
    free(path);
    if (!fp) return 0;

    uint8_t magic[8] = {0};
    size_t n = fread(magic, 1, sizeof(magic), fp);
    rewind(fp);

    if (n >= 8 && png_sig_cmp(magic, 0, 8) == 0) {
        int32_t streamed = sample_png_streaming(fp, out_rgb, out_cap);
        if (streamed >= 0) {
            fclose(fp);
            return streamed;
        }
        rewind(fp);
    }

    uint32_t sw = 0, sh = 0;
    uint8_t *rgb = NULL;
    if (n >= 8 && png_sig_cmp(magic, 0, 8) == 0) {
        rgb = decode_png_rgb(fp, &sw, &sh);
    } else if (n >= 2 && magic[0] == 0xFFu && magic[1] == 0xD8u) {
        rgb = decode_jpeg_rgb_target(fp, 64, 64, &sw, &sh);
    }
    fclose(fp);
    if (!rgb) return 0;

    uint32_t grid = 64u;
    size_t written = 0;
    for (uint32_t gy = 0; gy < grid && written + 3 <= out_cap; gy++) {
        uint32_t sy = (gy * sh) / grid;
        for (uint32_t gx = 0; gx < grid && written + 3 <= out_cap; gx++) {
            uint32_t sx = (gx * sw) / grid;
            const uint8_t *p = rgb + ((size_t)sy * (size_t)sw + (size_t)sx) * 3u;
            out_rgb[written + 0] = p[0];
            out_rgb[written + 1] = p[1];
            out_rgb[written + 2] = p[2];
            written += 3;
        }
    }
    free(rgb);
    return (int32_t)written;
}

/* ── True Liquid Glass optical renderer (230 KiB wallpaper thumb + O(1) separable blur + bevel refraction + CA + adaptive readability) ── */

void dms_glass_clear_wallpaper(void) {
    free(g_glass_thumb);
    g_glass_thumb = NULL;
    g_glass_path[0] = '\0';
    g_glass_fit = -1;
}

int32_t dms_glass_set_wallpaper(const uint8_t *path_bytes, size_t path_len, int32_t fit_mode) {
    if (!path_bytes || path_len == 0 || path_len >= sizeof(g_glass_path)) {
        dms_glass_clear_wallpaper();
        return 0;
    }
    char pbuf[sizeof(g_glass_path)];
    memcpy(pbuf, path_bytes, path_len);
    pbuf[path_len] = '\0';
    if (g_glass_thumb && g_glass_fit == fit_mode && strcmp(g_glass_path, pbuf) == 0) {
        return 1;
    }
    if (!g_glass_thumb) {
        g_glass_thumb = (uint32_t *)malloc((size_t)GLASS_THUMB_W * (size_t)GLASS_THUMB_H * sizeof(uint32_t));
        if (!g_glass_thumb) return 0;
    }
    int32_t ok = dms_font_load_wallpaper_argb(path_bytes, path_len, g_glass_thumb, (size_t)GLASS_THUMB_W * (size_t)GLASS_THUMB_H, GLASS_THUMB_W, GLASS_THUMB_H, fit_mode);
    if (!ok) {
        dms_glass_clear_wallpaper();
        return 0;
    }
    memcpy(g_glass_path, pbuf, path_len + 1);
    g_glass_fit = fit_mode;
    return 1;
}

static inline uint32_t sample_thumb_bilinear(float u, float v, uint32_t tint_r, uint32_t tint_g, uint32_t tint_b, uint32_t acc_r, uint32_t acc_g, uint32_t acc_b, int32_t is_light) {
    if (u < 0.0f) u = 0.0f; else if (u > 1.0f) u = 1.0f;
    if (v < 0.0f) v = 0.0f; else if (v > 1.0f) v = 1.0f;
    if (!g_glass_thumb) {
        /* Smooth M3 ambient gradient fallback when no wallpaper image is loaded. */
        float g1 = expf(-((u - 0.22f) * (u - 0.22f) + (v - 0.26f) * (v - 0.26f)) * 5.2f);
        float g2 = expf(-((u - 0.78f) * (u - 0.78f) + (v - 0.74f) * (v - 0.74f)) * 4.5f);
        float base = is_light ? 0.90f : 0.08f;
        float br = base * 255.0f * (1.0f - v * 0.14f) + (float)tint_r * v * 0.18f + (float)acc_r * g1 * 0.34f + (float)acc_g * g2 * 0.18f;
        float bg = base * 255.0f * (1.0f - v * 0.14f) + (float)tint_g * v * 0.18f + (float)acc_g * g1 * 0.28f + (float)acc_b * g2 * 0.24f;
        float bb = base * 255.0f * (1.0f - v * 0.10f) + (float)tint_b * v * 0.22f + (float)acc_b * g1 * 0.38f + (float)acc_r * g2 * 0.28f;
        if (br < 0.0f) br = 0.0f; else if (br > 255.0f) br = 255.0f;
        if (bg < 0.0f) bg = 0.0f; else if (bg > 255.0f) bg = 255.0f;
        if (bb < 0.0f) bb = 0.0f; else if (bb > 255.0f) bb = 255.0f;
        return 0xFF000000u | ((uint32_t)br << 16) | ((uint32_t)bg << 8) | (uint32_t)bb;
    }
    float fx = u * (float)(GLASS_THUMB_W - 1u);
    float fy = v * (float)(GLASS_THUMB_H - 1u);
    int x0 = (int)fx, y0 = (int)fy;
    int x1 = x0 + 1 < (int)GLASS_THUMB_W ? x0 + 1 : x0;
    int y1 = y0 + 1 < (int)GLASS_THUMB_H ? y0 + 1 : y0;
    float tx = fx - (float)x0, ty = fy - (float)y0;
    uint32_t p00 = g_glass_thumb[y0 * GLASS_THUMB_W + x0];
    uint32_t p10 = g_glass_thumb[y0 * GLASS_THUMB_W + x1];
    uint32_t p01 = g_glass_thumb[y1 * GLASS_THUMB_W + x0];
    uint32_t p11 = g_glass_thumb[y1 * GLASS_THUMB_W + x1];
    float w00 = (1.0f - tx) * (1.0f - ty), w10 = tx * (1.0f - ty);
    float w01 = (1.0f - tx) * ty, w11 = tx * ty;
    uint32_t r = (uint32_t)(((p00 >> 16) & 255u) * w00 + ((p10 >> 16) & 255u) * w10 + ((p01 >> 16) & 255u) * w01 + ((p11 >> 16) & 255u) * w11);
    uint32_t g = (uint32_t)(((p00 >> 8) & 255u) * w00 + ((p10 >> 8) & 255u) * w10 + ((p01 >> 8) & 255u) * w01 + ((p11 >> 8) & 255u) * w11);
    uint32_t b = (uint32_t)((p00 & 255u) * w00 + (p10 & 255u) * w10 + (p01 & 255u) * w01 + (p11 & 255u) * w11);
    return 0xFF000000u | (r << 16) | (g << 8) | b;
}

static void box_blur_h(const uint32_t *src, uint32_t *dst, int w, int h, int rad) {
    if (!src || !dst || w <= 0 || h <= 0 || rad <= 0) return;
    uint32_t win = (uint32_t)(rad * 2 + 1);
    uint32_t inv_win = ((1u << 20) + win - 1u) / win;
    for (int y = 0; y < h; y++) {
        const uint32_t *srow = src + (size_t)y * (size_t)w;
        uint32_t *drow = dst + (size_t)y * (size_t)w;
        uint32_t sr = 0, sg = 0, sb = 0;
        uint32_t edge_l = srow[0];
        uint32_t edge_r = srow[w - 1];
        sr += ((edge_l >> 16) & 255u) * (uint32_t)(rad + 1);
        sg += ((edge_l >> 8) & 255u) * (uint32_t)(rad + 1);
        sb += (edge_l & 255u) * (uint32_t)(rad + 1);
        for (int i = 1; i <= rad; i++) {
            uint32_t p = srow[i < w ? i : w - 1];
            sr += (p >> 16) & 255u; sg += (p >> 8) & 255u; sb += p & 255u;
        }
        for (int x = 0; x < w; x++) {
            drow[x] = 0xFF000000u | (((sr * inv_win) >> 20) << 16) | (((sg * inv_win) >> 20) << 8) | ((sb * inv_win) >> 20);
            int lx = x - rad;
            int rx = x + rad + 1;
            uint32_t pl = (lx < 0) ? edge_l : srow[lx];
            uint32_t pr = (rx >= w) ? edge_r : srow[rx];
            sr = sr - ((pl >> 16) & 255u) + ((pr >> 16) & 255u);
            sg = sg - ((pl >> 8) & 255u) + ((pr >> 8) & 255u);
            sb = sb - (pl & 255u) + (pr & 255u);
        }
    }
}

static void box_blur_v(const uint32_t *src, uint32_t *dst, int w, int h, int rad) {
    if (!src || !dst || w <= 0 || h <= 0 || rad <= 0) return;
    uint32_t win = (uint32_t)(rad * 2 + 1);
    uint32_t inv_win = ((1u << 20) + win - 1u) / win;
    for (int x = 0; x < w; x++) {
        uint32_t sr = 0, sg = 0, sb = 0;
        uint32_t edge_t = src[x];
        uint32_t edge_b = src[(size_t)(h - 1) * (size_t)w + x];
        sr += ((edge_t >> 16) & 255u) * (uint32_t)(rad + 1);
        sg += ((edge_t >> 8) & 255u) * (uint32_t)(rad + 1);
        sb += (edge_t & 255u) * (uint32_t)(rad + 1);
        for (int i = 1; i <= rad; i++) {
            int yi = i < h ? i : h - 1;
            uint32_t p = src[(size_t)yi * (size_t)w + x];
            sr += (p >> 16) & 255u; sg += (p >> 8) & 255u; sb += p & 255u;
        }
        for (int y = 0; y < h; y++) {
            dst[(size_t)y * (size_t)w + x] = 0xFF000000u | (((sr * inv_win) >> 20) << 16) | (((sg * inv_win) >> 20) << 8) | ((sb * inv_win) >> 20);
            int ty = y - rad;
            int by = y + rad + 1;
            uint32_t pt = (ty < 0) ? edge_t : src[(size_t)ty * (size_t)w + x];
            uint32_t pb = (by >= h) ? edge_b : src[(size_t)by * (size_t)w + x];
            sr = sr - ((pt >> 16) & 255u) + ((pb >> 16) & 255u);
            sg = sg - ((pt >> 8) & 255u) + ((pb >> 8) & 255u);
            sb = sb - (pt & 255u) + (pb & 255u);
        }
    }
}

static inline uint32_t sample_roi_rgb(const uint32_t *roi, int rw, int rh, float fx, float fy) {
    if (fx < 0.0f) fx = 0.0f; else if (fx > (float)(rw - 1)) fx = (float)(rw - 1);
    if (fy < 0.0f) fy = 0.0f; else if (fy > (float)(rh - 1)) fy = (float)(rh - 1);
    int x0 = (int)fx, y0 = (int)fy;
    int x1 = x0 + 1 < rw ? x0 + 1 : x0;
    int y1 = y0 + 1 < rh ? y0 + 1 : y0;
    float tx = fx - (float)x0, ty = fy - (float)y0;
    uint32_t p00 = roi[(size_t)y0 * (size_t)rw + x0];
    uint32_t p10 = roi[(size_t)y0 * (size_t)rw + x1];
    uint32_t p01 = roi[(size_t)y1 * (size_t)rw + x0];
    uint32_t p11 = roi[(size_t)y1 * (size_t)rw + x1];
    float w00 = (1.0f - tx) * (1.0f - ty), w10 = tx * (1.0f - ty);
    float w01 = (1.0f - tx) * ty, w11 = tx * ty;
    uint32_t r = (uint32_t)(((p00 >> 16) & 255u) * w00 + ((p10 >> 16) & 255u) * w10 + ((p01 >> 16) & 255u) * w01 + ((p11 >> 16) & 255u) * w11);
    uint32_t g = (uint32_t)(((p00 >> 8) & 255u) * w00 + ((p10 >> 8) & 255u) * w10 + ((p01 >> 8) & 255u) * w01 + ((p11 >> 8) & 255u) * w11);
    uint32_t b = (uint32_t)((p00 & 255u) * w00 + (p10 & 255u) * w10 + (p01 & 255u) * w01 + (p11 & 255u) * w11);
    return (r << 16) | (g << 8) | b;
}

static inline float sd_rbox(float px, float py, float cx, float cy, float hx, float hy, float r) {
    float qx = fabsf(px - cx) - (hx - r);
    float qy = fabsf(py - cy) - (hy - r);
    float ox = qx > 0.0f ? qx : 0.0f;
    float oy = qy > 0.0f ? qy : 0.0f;
    float inside = (qx > qy ? qx : qy);
    if (inside > 0.0f) inside = 0.0f;
    return sqrtf(ox * ox + oy * oy) + inside - r;
}

int32_t dms_ui_render_liquid_glass(
    uint32_t *pixels, size_t pixels_len,
    uint32_t width, uint32_t height,
    float rx, float ry, float rw, float rh,
    float radius,
    float screen_x, float screen_y,
    float out_w, float out_h,
    uint32_t tint_rgba, uint32_t accent_rgba,
    int32_t is_light, float alpha_scale,
    int32_t sample_existing_pm,
    float glass_opacity, float tint_strength,
    float rim_opacity, int32_t blur_level
) {
    if (!pixels || width == 0 || height == 0 || width > (uint32_t)INT_MAX || height > (uint32_t)INT_MAX) return 0;
    if (!isfinite(rx) || !isfinite(ry) || !isfinite(rw) || !isfinite(rh) || rw <= 4.0f || rh <= 4.0f) return 0;
    if ((size_t)width * (size_t)height > pixels_len) return 0;
    if (alpha_scale <= 0.01f) return 1;
    if (alpha_scale > 1.0f) alpha_scale = 1.0f;

    float hx = rw * 0.5f, hy = rh * 0.5f;
    float cx = rx + hx, cy = ry + hy;
    float r = radius;
    if (r < 0.0f) r = 0.0f;
    if (r > hx) r = hx;
    if (r > hy) r = hy;

    /* Integer ROI covering the glass panel + small shadow margin. */
    if (fabsf(rx) > 1e7f || fabsf(ry) > 1e7f || rw > 1e7f || rh > 1e7f) return 0;
    int x0 = (int)floorf(rx) - 1; if (x0 < 0) x0 = 0;
    int y0 = (int)floorf(ry) - 1; if (y0 < 0) y0 = 0;
    int x1 = (int)ceilf(rx + rw) + 1; if (x1 > (int)width) x1 = (int)width;
    int y1 = (int)ceilf(ry + rh) + 1; if (y1 > (int)height) y1 = (int)height;
    int roi_w = x1 - x0;
    int roi_h = y1 - y0;
    if (roi_w < 4 || roi_h < 4) return 0;

    uint32_t tr = (tint_rgba >> 24) & 255u;
    uint32_t tg = (tint_rgba >> 16) & 255u;
    uint32_t tb = (tint_rgba >> 8) & 255u;
    uint32_t ar = (accent_rgba >> 24) & 255u;
    uint32_t ag = (accent_rgba >> 16) & 255u;
    uint32_t ab = (accent_rgba >> 8) & 255u;

    /* Live Wayland layer-shell path (sample_existing_pm == 0):
     * True Apple-style 3D Optical Liquid Glass over Niri's live GPU blur (`dms-panel-glass`):
     * - Crystal-clear refractive body (0.42 light / 0.40 dark) so live windows & colors shine through
     * - Curved top glossy dome sheen + subtle internal caustics
     * - Thick 20px 3D glass bevel with bright top-left Fresnel specular arc, secondary bottom-right caustic,
     *   prismatic R/G/B chromatic dispersion fringe, and 2px inner glass-thickness depth shadow! */
    float gop = isfinite(glass_opacity) ? glass_opacity : 0.88f;
    if (gop < 0.45f) gop = 0.45f; else if (gop > 1.0f) gop = 1.0f;
    float ts = isfinite(tint_strength) ? tint_strength : 0.0f;
    if (ts < 0.0f) ts = 0.0f; else if (ts > 1.0f) ts = 1.0f;
    float rop = isfinite(rim_opacity) ? rim_opacity : 0.55f;
    if (rop < 0.0f) rop = 0.0f; else if (rop > 1.0f) rop = 1.0f;
    float rim_scale = rop / 0.55f;

    if (!sample_existing_pm) {
        /* Authentic Apple iOS 26 Optical Liquid Glass over Wayland compositor blur:
         * 1. Ultra-clear low-opacity optical center so desktop & wallpaper shine vividly through
         * 2. Glossy curved top dome catch + subtle bottom caustic bounce
         * 3. Sculpted 22px 3D bezel with distinct outer 1.6px specular lip, inner optical thickness groove,
         *    and visible cyan/coral chromatic dispersion arc that is NEVER washed out to flat white! */
        float base_a = (gop * (is_light ? 0.22f : 0.26f));
        if (base_a < 0.12f) base_a = 0.12f; else if (base_a > 0.44f) base_a = 0.44f;
        base_a *= alpha_scale;
        float sheen_r = 255.0f;
        float sheen_g = 255.0f;
        float sheen_b = 255.0f;
        float bevel_w = 22.0f;
        int mid_x0 = (int)ceilf(rx + r + bevel_w);
        int mid_x1 = (int)floorf(rx + rw - r - bevel_w);
        int mid_y0 = (int)ceilf(ry + r + bevel_w);
        int mid_y1 = (int)floorf(ry + rh - r - bevel_w);
        if (mid_x0 < x0) mid_x0 = x0;
        if (mid_x1 > x1) mid_x1 = x1;
        if (mid_y0 < y0) mid_y0 = y0;
        if (mid_y1 > y1) mid_y1 = y1;

        for (int py = y0; py < y1; py++) {
            uint32_t *row_out = pixels + (size_t)py * (size_t)width;
            float fy_c = (float)py + 0.5f;
            float vnorm = (fy_c - ry) / rh;
            if (vnorm < 0.0f) vnorm = 0.0f; else if (vnorm > 1.0f) vnorm = 1.0f;

            /* Glossy curved top dome light catch */
            float dome = vnorm < 0.38f ? (1.0f - vnorm / 0.38f) : 0.0f;
            float dome_k = dome * dome * (is_light ? 0.32f : 0.19f) * (0.45f + 0.55f * rop);
            /* Soft bottom internal bounce caustic */
            float bot_bounce = vnorm > 0.74f ? ((vnorm - 0.74f) / 0.26f) : 0.0f;
            float bounce_k = bot_bounce * bot_bounce * (is_light ? 0.14f : 0.10f) * (0.45f + 0.55f * rop);
            float br_c = 240.0f * (1.0f - ts) + (float)ar * ts;
            float bg_c = 246.0f * (1.0f - ts) + (float)ag * ts;
            float bb_c = 255.0f * (1.0f - ts) + (float)ab * ts;

            float base_r = (float)tr * (1.0f - dome_k) + sheen_r * dome_k + br_c * bounce_k * (0.14f + 0.24f * ts);
            float base_g = (float)tg * (1.0f - dome_k) + sheen_g * dome_k + bg_c * bounce_k * (0.14f + 0.24f * ts);
            float base_b = (float)tb * (1.0f - dome_k) + sheen_b * dome_k + bb_c * bounce_k * (0.16f + 0.24f * ts);
            if (base_r > 255.0f) base_r = 255.0f;
            if (base_g > 255.0f) base_g = 255.0f;
            if (base_b > 255.0f) base_b = 255.0f;

            float row_a = base_a + dome_k * (is_light ? 0.20f : 0.13f) + bounce_k * 0.08f;
            if (row_a > 0.94f) row_a = 0.94f;
            uint32_t ba = (uint32_t)(row_a * 255.0f + 0.5f);
            uint32_t solid_px = (ba << 24)
                | (((uint32_t)base_r * ba + 127u) / 255u << 16)
                | (((uint32_t)base_g * ba + 127u) / 255u << 8)
                | (((uint32_t)base_b * ba + 127u) / 255u);

            int in_mid_y = (py >= mid_y0 && py < mid_y1 && mid_x1 > mid_x0);
            for (int px = x0; px < x1; px++) {
                if (in_mid_y && px == mid_x0) {
                    for (int fx = mid_x0; fx < mid_x1; fx++) {
                        row_out[fx] = solid_px;
                    }
                    px = mid_x1 - 1;
                    continue;
                }
                float fx_c = (float)px + 0.5f;
                float d = sd_rbox(fx_c, fy_c, cx, cy, hx, hy, r);
                if (d > 0.7f) continue;
                float cov = 0.5f - d;
                if (cov <= 0.0f) continue;
                if (cov > 1.0f) cov = 1.0f;

                float edge_dist = -d;
                float sr = base_r, sg = base_g, sb = base_b;
                float pa = row_a;

                if (edge_dist >= 0.0f && edge_dist < bevel_w) {
                    float gx_n = sd_rbox(fx_c + 1.0f, fy_c, cx, cy, hx, hy, r) - sd_rbox(fx_c - 1.0f, fy_c, cx, cy, hx, hy, r);
                    float gy_n = sd_rbox(fx_c, fy_c + 1.0f, cx, cy, hx, hy, r) - sd_rbox(fx_c, fy_c - 1.0f, cx, cy, hx, hy, r);
                    float glen = sqrtf(gx_n * gx_n + gy_n * gy_n);
                    if (glen > 0.001f) { gx_n /= glen; gy_n /= glen; }

                    float k = 1.0f - edge_dist / bevel_w;
                    float ndl = -(gx_n * 0.60f + gy_n * 0.80f);
                    float fresnel = k * k * sqrtf(k); /* k^2.5: thicker, richer sculpted glass lens curve */

                    /* Dual specular Fresnel arcs (bright top-left + luminous bottom-right rim reflection) */
                    float top_arc = ndl > 0.0f ? ndl * fresnel * (is_light ? 0.78f : 0.70f) : 0.0f;
                    float bot_arc = ndl < 0.0f ? (-ndl) * fresnel * (is_light ? 0.52f : 0.42f) : 0.0f;
                    /* Crisp 1.6px outer specular glass lip */
                    float thin_rim = edge_dist < 1.6f ? (1.0f - edge_dist / 1.6f) * (is_light ? 0.94f : 0.80f) : 0.0f;
                    /* Inner optical glass-thickness groove right inside the lip (edge_dist 2.0..6.0px) */
                    float groove = (edge_dist >= 2.0f && edge_dist < 6.0f)
                        ? (1.0f - fabsf(edge_dist - 3.8f) / 2.0f) * (is_light ? 0.22f : 0.30f)
                        : 0.0f;
                    if (groove < 0.0f) groove = 0.0f;

                    /* Chromatic dispersion band sits just inside the outer white lip (edge_dist 1.4..14px)
                     * so cool cyan-blue (top-left) and warm rose-amber (bottom-right) dispersion is clearly
                     * visible instead of being clipped to flat white! */
                    float disp_band = (edge_dist >= 1.2f && edge_dist < 14.0f)
                        ? (1.0f - fabsf(edge_dist - 4.5f) / 9.5f)
                        : 0.0f;
                    if (disp_band < 0.0f) disp_band = 0.0f;
                    float disp_w = disp_band * fresnel * (0.55f + 0.45f * rop) * (is_light ? 0.42f : 0.52f);
                    float prism_r = ndl >= 0.0f ? 155.0f : 255.0f;
                    float prism_g = ndl >= 0.0f ? 228.0f : 196.0f;
                    float prism_b = ndl >= 0.0f ? 255.0f : 172.0f;

                    /* Apply inner groove darkening, then chromatic band, then specular rim */
                    float g_fac = 1.0f - groove * rim_scale * 0.78f;
                    sr *= g_fac; sg *= g_fac; sb *= g_fac;

                    sr = sr * (1.0f - disp_w) + prism_r * disp_w;
                    sg = sg * (1.0f - disp_w) + prism_g * disp_w;
                    sb = sb * (1.0f - disp_w) + prism_b * disp_w;

                    float arc_rim = (top_arc + bot_arc) * rim_scale;
                    if (arc_rim > 0.72f) arc_rim = 0.72f;
                    float lip_rim = thin_rim * rim_scale;
                    if (lip_rim > 0.94f) lip_rim = 0.94f;
                    float total_rim = arc_rim + (1.0f - arc_rim) * lip_rim;

                    sr = sr * (1.0f - total_rim) + sheen_r * total_rim;
                    sg = sg * (1.0f - total_rim) + sheen_g * total_rim;
                    sb = sb * (1.0f - total_rim) + sheen_b * total_rim;

                    pa += (1.0f - pa) * (total_rim * 0.92f + disp_w * 0.55f + groove * rim_scale * 0.35f);
                    if (sr > 255.0f) sr = 255.0f;
                    if (sg > 255.0f) sg = 255.0f;
                    if (sb > 255.0f) sb = 255.0f;
                    if (pa > 0.98f) pa = 0.98f;
                }

                uint32_t out_a = (uint32_t)(cov * pa * 255.0f + 0.5f);
                if (out_a == 0) continue;
                row_out[px] = blend_pixel(row_out[px], (uint32_t)sr, (uint32_t)sg, (uint32_t)sb, out_a);
            }
        }
        return 1;
    }

    /* Downscale ROI by 2x during blur -> 4x faster CPU & 4x smaller scratch buffer with even creamier Gaussian blur! */
    int bw = (roi_w + 1) / 2; if (bw < 2) bw = 2;
    int bh = (roi_h + 1) / 2; if (bh < 2) bh = 2;
    size_t bcells = (size_t)bw * (size_t)bh;
    if (bcells > g_glass_roi_cap) {
        uint32_t *na = (uint32_t *)realloc(g_glass_roi_a, bcells * sizeof(uint32_t));
        uint32_t *nb = (uint32_t *)realloc(g_glass_roi_b, bcells * sizeof(uint32_t));
        if (!na || !nb) {
            if (na) g_glass_roi_a = na;
            if (nb) g_glass_roi_b = nb;
            return 0;
        }
        g_glass_roi_a = na;
        g_glass_roi_b = nb;
        g_glass_roi_cap = bcells;
    }

    float inv_ow = out_w > 1.0f ? (1.0f / out_w) : (1.0f / (float)width);
    float inv_oh = out_h > 1.0f ? (1.0f / out_h) : (1.0f / (float)height);

    /* 1. Fill half-res ROI either from existing framebuffer or from compact 230 KiB wallpaper thumbnail. */
    double lum_sum = 0.0;
    for (int by = 0; by < bh; by++) {
        int sy = y0 + by * 2; if (sy >= (int)height) sy = (int)height - 1;
        float v = (screen_y + (float)(sy - y0)) * inv_oh;
        uint32_t *dst = g_glass_roi_a + (size_t)by * (size_t)bw;
        for (int bx = 0; bx < bw; bx++) {
            int sx = x0 + bx * 2; if (sx >= (int)width) sx = (int)width - 1;
            uint32_t px;
            if (sample_existing_pm) {
                px = pixels[(size_t)sy * (size_t)width + (size_t)sx];
            } else {
                float u = (screen_x + (float)(sx - x0)) * inv_ow;
                px = sample_thumb_bilinear(u, v, tr, tg, tb, ar, ag, ab, is_light);
            }
            dst[bx] = px;
            lum_sum += 0.2126 * (double)((px >> 16) & 255u) + 0.7152 * (double)((px >> 8) & 255u) + 0.0722 * (double)(px & 255u);
        }
    }
    float avg_lum = (float)(lum_sum / ((double)bcells * 255.0));

    /* 2. Crystal-clear light optical blur (keeps refracted background luminous like real iOS 26 Liquid Glass!). */
    int rad = (blur_level <= 0) ? 1 : (blur_level >= 2 ? 4 : 2);
    if (bw > rad * 2 + 2 && bh > rad * 2 + 2) {
        box_blur_h(g_glass_roi_a, g_glass_roi_b, bw, bh, rad);
        box_blur_v(g_glass_roi_b, g_glass_roi_a, bw, bh, rad);
        if (rad > 1) {
            box_blur_h(g_glass_roi_a, g_glass_roi_b, bw, bh, rad - 1);
            box_blur_v(g_glass_roi_b, g_glass_roi_a, bw, bh, rad - 1);
        }
    }

    /* 3. Ultra-clear adaptive glass veil so Snell refraction & chromatic dispersion shine vividly! */
    float veil_alpha;
    if (is_light) {
        veil_alpha = (gop * 0.28f) + (1.0f - avg_lum) * 0.10f;
    } else {
        veil_alpha = (gop * 0.32f) + avg_lum * 0.12f;
    }
    if (veil_alpha < 0.16f) veil_alpha = 0.16f;
    if (veil_alpha > 0.48f) veil_alpha = 0.48f;

    float bevel_w = 22.0f;
    float refract_px = 20.0f;
    float sheen_r = is_light ? 255.0f : 235.0f;
    float sheen_g = is_light ? 255.0f : 242.0f;
    float sheen_b = is_light ? 255.0f : 255.0f;

    /* 4. Render curved-bevel refraction + R/G/B chromatic dispersion + vibrancy + readability veil + Fresnel specular rim! */
    for (int py = y0; py < y1; py++) {
        uint32_t *row_out = pixels + (size_t)py * (size_t)width;
        float fy_c = (float)py + 0.5f;
        float dy_c = fy_c - cy;
        for (int px = x0; px < x1; px++) {
            float fx_c = (float)px + 0.5f;
            float d = sd_rbox(fx_c, fy_c, cx, cy, hx, hy, r);
            if (d > 0.9f) continue;
            float cov = 0.5f - d;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;

            float edge_dist = -d;
            float dx_c = fx_c - cx;

            /* Sample coordinate in half-res blurred ROI */
            float bx = (float)(px - x0) * 0.5f;
            float by = (float)(py - y0) * 0.5f;

            float sr, sg, sb;
            float rim_spec = 0.0f;
            if (edge_dist < bevel_w && edge_dist >= 0.0f) {
                /* Finite-difference SDF normal pointing inward for optical lens refraction */
                float gx_n = sd_rbox(fx_c + 1.0f, fy_c, cx, cy, hx, hy, r) - sd_rbox(fx_c - 1.0f, fy_c, cx, cy, hx, hy, r);
                float gy_n = sd_rbox(fx_c, fy_c + 1.0f, cx, cy, hx, hy, r) - sd_rbox(fx_c, fy_c - 1.0f, cx, cy, hx, hy, r);
                float glen = sqrtf(gx_n * gx_n + gy_n * gy_n);
                if (glen > 0.001f) { gx_n /= glen; gy_n /= glen; }
                float k = 1.0f - edge_dist / bevel_w;
                float lens = k * k * refract_px * 0.5f;
                /* Subtle chromatic dispersion across R/G/B along curved glass bevel */
                uint32_t pr_rgb = sample_roi_rgb(g_glass_roi_a, bw, bh, bx - gx_n * lens * 1.16f, by - gy_n * lens * 1.16f);
                uint32_t pg_rgb = sample_roi_rgb(g_glass_roi_a, bw, bh, bx - gx_n * lens * 1.00f, by - gy_n * lens * 1.00f);
                uint32_t pb_rgb = sample_roi_rgb(g_glass_roi_a, bw, bh, bx - gx_n * lens * 0.84f, by - gy_n * lens * 0.84f);
                sr = (float)((pr_rgb >> 16) & 255u);
                sg = (float)((pg_rgb >> 8) & 255u);
                sb = (float)(pb_rgb & 255u);

                /* Dual Fresnel specular rim (bright top-left sun arc + softer bottom-right caustic) */
                float ndl = -(gx_n * 0.62f + gy_n * 0.78f);
                float fresnel = k * k * k;
                float top_arc = ndl > 0.0f ? ndl * fresnel * (is_light ? 0.82f : 0.42f) : 0.0f;
                float bot_arc = ndl < 0.0f ? (-ndl) * fresnel * (is_light ? 0.35f : 0.16f) : 0.0f;
                float thin_rim = edge_dist < 1.5f ? (1.0f - edge_dist / 1.5f) * (is_light ? 0.58f : 0.28f) : 0.0f;
                rim_spec = (top_arc + bot_arc + thin_rim) * rim_scale;
                if (rim_spec > 0.90f) rim_spec = 0.90f;
            } else {
                uint32_t p_rgb = sample_roi_rgb(g_glass_roi_a, bw, bh, bx, by);
                sr = (float)((p_rgb >> 16) & 255u);
                sg = (float)((p_rgb >> 8) & 255u);
                sb = (float)(p_rgb & 255u);
            }

            /* Boost vibrancy slightly like Apple Liquid Glass (prevents muddy gray blur) */
            float lum = 0.2126f * sr + 0.7152f * sg + 0.0722f * sb;
            sr = lum + (sr - lum) * 1.24f;
            sg = lum + (sg - lum) * 1.24f;
            sb = lum + (sb - lum) * 1.24f;

            /* Subtle top-to-bottom internal sheen gradient + adaptive readability tint */
            float vnorm = (dy_c + hy) / rh;
            float inner_grad = (1.0f - vnorm) * (is_light ? 0.10f : 0.06f) * ts;
            sr = sr * (1.0f - veil_alpha) + (float)tr * veil_alpha + (float)ar * inner_grad * 0.25f;
            sg = sg * (1.0f - veil_alpha) + (float)tg * veil_alpha + (float)ag * inner_grad * 0.25f;
            sb = sb * (1.0f - veil_alpha) + (float)tb * veil_alpha + (float)ab * inner_grad * 0.25f;

            /* Subtle diagonal specular glass sheen across upper quarter */
            float sheen_band = 1.0f - fabsf((dx_c / hx) * 0.35f + (dy_c / hy) + 0.72f) * 2.2f;
            if (sheen_band > 0.0f && edge_dist >= 1.5f) {
                float sb_k = sheen_band * (is_light ? 0.12f : 0.055f);
                sr += (sheen_r - sr) * sb_k;
                sg += (sheen_g - sg) * sb_k;
                sb += (sheen_b - sb) * sb_k;
            }

            /* Blend Fresnel specular rim & caustic edge highlight */
            if (rim_spec > 0.0f) {
                sr += (sheen_r - sr) * rim_spec;
                sg += (sheen_g - sg) * rim_spec;
                sb += (sheen_b - sb) * rim_spec;
            }

            if (sr < 0.0f) sr = 0.0f; else if (sr > 255.0f) sr = 255.0f;
            if (sg < 0.0f) sg = 0.0f; else if (sg > 255.0f) sg = 255.0f;
            if (sb < 0.0f) sb = 0.0f; else if (sb > 255.0f) sb = 255.0f;

            uint32_t out_a = (uint32_t)(cov * alpha_scale * 255.0f + 0.5f);
            if (out_a == 0) continue;
            row_out[px] = blend_pixel(row_out[px], (uint32_t)sr, (uint32_t)sg, (uint32_t)sb, out_a);
        }
    }
    return 1;
}

/* ── True Frosted Acrylic Glass renderer (3-pass half-res separable Gaussian blur + frosted veil + crisp rim) ── */
int32_t dms_ui_render_frosted_glass(
    uint32_t *pixels, size_t pixels_len,
    uint32_t width, uint32_t height,
    float rx, float ry, float rw, float rh,
    float radius,
    uint32_t tint_rgba, uint32_t border_rgba,
    int32_t is_light, float alpha_scale,
    float rim_opacity, int32_t blur_level
) {
    if (!pixels || width == 0 || height == 0 || width > (uint32_t)INT_MAX || height > (uint32_t)INT_MAX) return 0;
    if (!isfinite(rx) || !isfinite(ry) || !isfinite(rw) || !isfinite(rh) || rw <= 4.0f || rh <= 4.0f) return 0;
    if ((size_t)width * (size_t)height > pixels_len) return 0;
    if (alpha_scale <= 0.01f) return 1;
    if (alpha_scale > 1.0f) alpha_scale = 1.0f;

    float hx = rw * 0.5f, hy = rh * 0.5f;
    float cx = rx + hx, cy = ry + hy;
    float r = radius;
    if (r < 0.0f) r = 0.0f;
    if (r > hx) r = hx;
    if (r > hy) r = hy;

    /* Expand sampling ROI by 16px around the panel so blur edges sample real surrounding backdrop without clamping artifacts. */
    int pad = 16;
    if (fabsf(rx) > 1e7f || fabsf(ry) > 1e7f || rw > 1e7f || rh > 1e7f) return 0;
    int px0 = (int)floorf(rx) - 1; if (px0 < 0) px0 = 0;
    int py0 = (int)floorf(ry) - 1; if (py0 < 0) py0 = 0;
    int px1 = (int)ceilf(rx + rw) + 1; if (px1 > (int)width) px1 = (int)width;
    int py1 = (int)ceilf(ry + rh) + 1; if (py1 > (int)height) py1 = (int)height;
    if (px1 - px0 < 4 || py1 - py0 < 4) return 0;

    int sx0 = px0 - pad; if (sx0 < 0) sx0 = 0;
    int sy0 = py0 - pad; if (sy0 < 0) sy0 = 0;
    int sx1 = px1 + pad; if (sx1 > (int)width) sx1 = (int)width;
    int sy1 = py1 + pad; if (sy1 > (int)height) sy1 = (int)height;
    int sroi_w = sx1 - sx0;
    int sroi_h = sy1 - sy0;

    int bw = (sroi_w + 1) / 2; if (bw < 2) bw = 2;
    int bh = (sroi_h + 1) / 2; if (bh < 2) bh = 2;
    size_t bcells = (size_t)bw * (size_t)bh;
    if (bcells > g_glass_roi_cap) {
        uint32_t *na = (uint32_t *)realloc(g_glass_roi_a, bcells * sizeof(uint32_t));
        uint32_t *nb = (uint32_t *)realloc(g_glass_roi_b, bcells * sizeof(uint32_t));
        if (!na || !nb) {
            if (na) g_glass_roi_a = na;
            if (nb) g_glass_roi_b = nb;
            return 0;
        }
        g_glass_roi_a = na;
        g_glass_roi_b = nb;
        g_glass_roi_cap = bcells;
    }

    /* 1. Downscale existing backdrop ROI by 2x (4-tap box downsample for smooth antialiasing). */
    for (int by = 0; by < bh; by++) {
        int y_a = sy0 + by * 2; if (y_a >= (int)height) y_a = (int)height - 1;
        int y_b = y_a + 1; if (y_b >= (int)height) y_b = (int)height - 1;
        const uint32_t *r0 = pixels + (size_t)y_a * (size_t)width;
        const uint32_t *r1 = pixels + (size_t)y_b * (size_t)width;
        uint32_t *dst = g_glass_roi_a + (size_t)by * (size_t)bw;
        for (int bx = 0; bx < bw; bx++) {
            int x_a = sx0 + bx * 2; if (x_a >= (int)width) x_a = (int)width - 1;
            int x_b = x_a + 1; if (x_b >= (int)width) x_b = (int)width - 1;
            uint32_t p00 = r0[x_a], p10 = r0[x_b], p01 = r1[x_a], p11 = r1[x_b];
            uint32_t cr = (((p00 >> 16) & 255u) + ((p10 >> 16) & 255u) + ((p01 >> 16) & 255u) + ((p11 >> 16) & 255u) + 2u) >> 2;
            uint32_t cg = (((p00 >> 8) & 255u) + ((p10 >> 8) & 255u) + ((p01 >> 8) & 255u) + ((p11 >> 8) & 255u) + 2u) >> 2;
            uint32_t cb = ((p00 & 255u) + (p10 & 255u) + (p01 & 255u) + (p11 & 255u) + 2u) >> 2;
            dst[bx] = 0xFF000000u | (cr << 16) | (cg << 8) | cb;
        }
    }

    /* 2. 3-pass separable box blur on half-res ROI -> silky ~18-22px full-res Gaussian frost! */
    int max_rad = (bw < bh ? bw : bh) / 2 - 1;
    if (max_rad >= 1) {
        int b1 = (blur_level <= 0) ? 3 : (blur_level >= 2 ? 9 : 6);
        int b2 = (blur_level <= 0) ? 3 : (blur_level >= 2 ? 8 : 5);
        int b3 = (blur_level <= 0) ? 2 : (blur_level >= 2 ? 7 : 4);
        int r1 = max_rad < b1 ? max_rad : b1;
        int r2 = max_rad < b2 ? max_rad : b2;
        int r3 = max_rad < b3 ? max_rad : b3;
        box_blur_h(g_glass_roi_a, g_glass_roi_b, bw, bh, r1);
        box_blur_v(g_glass_roi_b, g_glass_roi_a, bw, bh, r1);
        box_blur_h(g_glass_roi_a, g_glass_roi_b, bw, bh, r2);
        box_blur_v(g_glass_roi_b, g_glass_roi_a, bw, bh, r2);
        box_blur_h(g_glass_roi_a, g_glass_roi_b, bw, bh, r3);
        box_blur_v(g_glass_roi_b, g_glass_roi_a, bw, bh, r3);
    }

    float tr = (float)((tint_rgba >> 24) & 255u);
    float tg = (float)((tint_rgba >> 16) & 255u);
    float tb = (float)((tint_rgba >> 8) & 255u);
    float ta = (float)(tint_rgba & 255u) / 255.0f;

    float br_r = (float)((border_rgba >> 24) & 255u);
    float br_g = (float)((border_rgba >> 16) & 255u);
    float br_b = (float)((border_rgba >> 8) & 255u);
    float br_a = (float)(border_rgba & 255u) / 255.0f;

    /* Map user's glass_opacity (tint alpha) into a true frosted veil where blurred wallpaper always shines through. */
    float veil = ta * (is_light ? 0.78f : 0.74f);
    if (veil < 0.36f) veil = 0.36f;
    if (veil > 0.84f) veil = 0.84f;

    /* 3. Composite blurred backdrop + vibrancy lift + frosted tint + subtle top-edge light catch + crisp 1.2px rim. */
    for (int py = py0; py < py1; py++) {
        uint32_t *row_out = pixels + (size_t)py * (size_t)width;
        float fy_c = (float)py + 0.5f;
        float vnorm = (fy_c - ry) / rh;
        if (vnorm < 0.0f) vnorm = 0.0f; else if (vnorm > 1.0f) vnorm = 1.0f;
        float top_sheen = (1.0f - vnorm) * (1.0f - vnorm) * (is_light ? 0.08f : 0.045f);
        float by = (float)(py - sy0) * 0.5f;

        for (int px = px0; px < px1; px++) {
            float fx_c = (float)px + 0.5f;
            float d = sd_rbox(fx_c, fy_c, cx, cy, hx, hy, r);
            if (d > 0.85f) continue;
            float cov = 0.5f - d;
            if (cov <= 0.0f) continue;
            if (cov > 1.0f) cov = 1.0f;

            float bx = (float)(px - sx0) * 0.5f;
            uint32_t p_rgb = sample_roi_rgb(g_glass_roi_a, bw, bh, bx, by);
            float sr = (float)((p_rgb >> 16) & 255u);
            float sg = (float)((p_rgb >> 8) & 255u);
            float sb = (float)(p_rgb & 255u);

            /* Subtle saturation boost so blurred wallpaper colors stay lively behind the frost */
            float lum = 0.2126f * sr + 0.7152f * sg + 0.0722f * sb;
            sr = lum + (sr - lum) * 1.14f;
            sg = lum + (sg - lum) * 1.14f;
            sb = lum + (sb - lum) * 1.14f;

            /* Frosted matte tint + soft top ambient catch */
            sr = sr * (1.0f - veil) + tr * veil + (255.0f - sr) * top_sheen;
            sg = sg * (1.0f - veil) + tg * veil + (255.0f - sg) * top_sheen;
            sb = sb * (1.0f - veil) + tb * veil + (255.0f - sb) * top_sheen;

            /* Crisp 1.25px frosted rim border */
            float edge_dist = -d;
            if (edge_dist >= 0.0f && edge_dist < 1.35f) {
                float f_rop = isfinite(rim_opacity) ? rim_opacity : 0.55f;
                if (f_rop < 0.0f) f_rop = 0.0f; else if (f_rop > 1.0f) f_rop = 1.0f;
                float rim_k = (1.0f - edge_dist / 1.35f) * br_a * (f_rop / 0.55f);
                float top_boost = (1.0f - vnorm) * (is_light ? 0.22f : 0.16f) * (f_rop / 0.55f);
                float rk = rim_k + top_boost * (1.0f - edge_dist / 1.35f);
                if (rk > 0.92f) rk = 0.92f;
                sr = sr * (1.0f - rk) + br_r * rk;
                sg = sg * (1.0f - rk) + br_g * rk;
                sb = sb * (1.0f - rk) + br_b * rk;
            }

            if (sr < 0.0f) sr = 0.0f; else if (sr > 255.0f) sr = 255.0f;
            if (sg < 0.0f) sg = 0.0f; else if (sg > 255.0f) sg = 255.0f;
            if (sb < 0.0f) sb = 0.0f; else if (sb > 255.0f) sb = 255.0f;

            uint32_t out_a = (uint32_t)(cov * alpha_scale * 255.0f + 0.5f);
            if (out_a == 0) continue;
            row_out[px] = blend_pixel(row_out[px], (uint32_t)sr, (uint32_t)sg, (uint32_t)sb, out_a);
        }
    }
    return 1;
}

/* ── Async Bounded 64-slot LRU Wallpaper Thumbnail Cache + 3-thread parallel decode + instant on-disk cache! ── */
#define WP_THUMB_CAP 64
#define WP_WORKER_THREADS 3

typedef struct {
    char path[512];
    uint32_t w;
    uint32_t h;
    int valid;
    int loading;
    int claimed;
    int failed;
    uint64_t stamp;
    uint32_t *argb;
} WpThumbSlot;

static pthread_mutex_t g_wp_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_wp_cv = PTHREAD_COND_INITIALIZER;
static int g_wp_thread_started = 0;
static WpThumbSlot g_wp_thumbs[WP_THUMB_CAP];
static uint64_t g_wp_thumb_clock = 1;
static uint32_t g_wp_ready_seq = 0;

static uint64_t fnv1a_str(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    while (*s) {
        h ^= (uint8_t)(*s++);
        h *= 1099511628211ULL;
    }
    return h;
}

static int wp_thumb_cache_path(const char *img_path, uint32_t w, uint32_t h, char *out, size_t cap) {
    struct stat st;
    if (stat(img_path, &st) != 0) return 0;
    const char *xdg = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    char dir[512];
    char parent[512];
    if (xdg && xdg[0]) {
        snprintf(parent, sizeof(parent), "%s/dms-blood", xdg);
        snprintf(dir, sizeof(dir), "%s/dms-blood/thumbs", xdg);
    } else if (home && home[0]) {
        snprintf(parent, sizeof(parent), "%s/.cache/dms-blood", home);
        snprintf(dir, sizeof(dir), "%s/.cache/dms-blood/thumbs", home);
    } else {
        return 0;
    }
    mkdir(parent, 0700);
    mkdir(dir, 0700);
    uint64_t hval = fnv1a_str(img_path);
    snprintf(out, cap, "%s/%016llx_%lld_%lld_%ux%u.raw",
             dir, (unsigned long long)hval, (long long)st.st_mtime, (long long)st.st_size, w, h);
    return 1;
}

static int wp_thumb_load_disk(const char *cache_path, uint32_t *buf, uint32_t w, uint32_t h) {
    FILE *fp = fopen(cache_path, "rb");
    if (!fp) return 0;
    uint32_t hdr[3] = {0, 0, 0};
    int ok = 0;
    if (fread(hdr, sizeof(uint32_t), 3, fp) == 3 && hdr[0] == 0x444D5448u && hdr[1] == w && hdr[2] == h) {
        size_t need = (size_t)w * (size_t)h;
        if (fread(buf, sizeof(uint32_t), need, fp) == need) ok = 1;
    }
    fclose(fp);
    return ok;
}

static void wp_thumb_save_disk(const char *cache_path, const uint32_t *buf, uint32_t w, uint32_t h) {
    char tmp[600];
    snprintf(tmp, sizeof(tmp), "%s.%lu.tmp", cache_path, (unsigned long)pthread_self());
    FILE *fp = fopen(tmp, "wb");
    if (!fp) return;
    uint32_t hdr[3] = { 0x444D5448u, w, h };
    size_t need = (size_t)w * (size_t)h;
    int ok = (fwrite(hdr, sizeof(uint32_t), 3, fp) == 3 && fwrite(buf, sizeof(uint32_t), need, fp) == need);
    fclose(fp);
    if (ok) rename(tmp, cache_path);
    else unlink(tmp);
}

static void *wp_thumb_worker(void *arg) {
    (void)arg;
    /* Keep thumbnail decoder below UI thread priority so scrolling/opening panels stays 100% responsive! */
    setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), 10);
    for (;;) {
        char job_path[512] = {0};
        uint32_t job_w = 0, job_h = 0;
        int found = -1;

        pthread_mutex_lock(&g_wp_mu);
        for (;;) {
            found = -1;
            for (int i = 0; i < WP_THUMB_CAP; i++) {
                if (g_wp_thumbs[i].valid && g_wp_thumbs[i].loading && !g_wp_thumbs[i].claimed) {
                    found = i;
                    g_wp_thumbs[i].claimed = 1;
                    memcpy(job_path, g_wp_thumbs[i].path, sizeof(job_path));
                    job_w = g_wp_thumbs[i].w;
                    job_h = g_wp_thumbs[i].h;
                    break;
                }
            }
            if (found >= 0) break;
            pthread_mutex_unlock(&g_wp_mu);
            pthread_mutex_lock(&g_wp_mu);
            for (int i = 0; i < WP_THUMB_CAP; i++) {
                if (g_wp_thumbs[i].valid && g_wp_thumbs[i].loading && !g_wp_thumbs[i].claimed) {
                    found = i;
                    g_wp_thumbs[i].claimed = 1;
                    memcpy(job_path, g_wp_thumbs[i].path, sizeof(job_path));
                    job_w = g_wp_thumbs[i].w;
                    job_h = g_wp_thumbs[i].h;
                    break;
                }
            }
            if (found >= 0) break;
            pthread_cond_wait(&g_wp_cv, &g_wp_mu);
        }
        pthread_mutex_unlock(&g_wp_mu);

        uint32_t *buf = (uint32_t *)malloc((size_t)job_w * (size_t)job_h * sizeof(uint32_t));
        int ok = 0;
        if (buf) {
            char cpath[600];
            int have_cpath = wp_thumb_cache_path(job_path, job_w, job_h, cpath, sizeof(cpath));
            if (have_cpath && wp_thumb_load_disk(cpath, buf, job_w, job_h)) {
                ok = 1;
            } else {
                ok = dms_font_load_wallpaper_argb((const uint8_t *)job_path, strlen(job_path), buf, (size_t)job_w * (size_t)job_h, job_w, job_h, 0);
                if (ok && have_cpath) {
                    wp_thumb_save_disk(cpath, buf, job_w, job_h);
                }
            }
            if (!ok) {
                free(buf);
                buf = NULL;
            }
        }

        pthread_mutex_lock(&g_wp_mu);
        int attached = 0;
        for (int i = 0; i < WP_THUMB_CAP; i++) {
            if (g_wp_thumbs[i].valid && g_wp_thumbs[i].loading && g_wp_thumbs[i].w == job_w && g_wp_thumbs[i].h == job_h && strcmp(g_wp_thumbs[i].path, job_path) == 0) {
                if (g_wp_thumbs[i].argb) free(g_wp_thumbs[i].argb);
                g_wp_thumbs[i].argb = buf;
                g_wp_thumbs[i].loading = 0;
                g_wp_thumbs[i].claimed = 0;
                g_wp_thumbs[i].failed = ok ? 0 : 1;
                g_wp_ready_seq++;
                attached = 1;
                break;
            }
        }
        if (!attached && buf) free(buf);
        pthread_mutex_unlock(&g_wp_mu);
    }
    return NULL;
}

static void ensure_wp_thumb_thread_locked(void) {
    if (g_wp_thread_started) return;
    g_wp_thread_started = 1;
    for (int t = 0; t < WP_WORKER_THREADS; t++) {
        pthread_t th;
        if (pthread_create(&th, NULL, wp_thumb_worker, NULL) == 0) {
            pthread_detach(th);
        }
    }
}

void dms_ui_clear_wallpaper_thumbs(void) {
    pthread_mutex_lock(&g_wp_mu);
    for (int i = 0; i < WP_THUMB_CAP; i++) {
        if (g_wp_thumbs[i].argb) {
            free(g_wp_thumbs[i].argb);
        }
        memset(&g_wp_thumbs[i], 0, sizeof(g_wp_thumbs[i]));
    }
    pthread_mutex_unlock(&g_wp_mu);
    malloc_trim(0);
}

uint32_t dms_ui_thumb_ready_seq(void) {
    pthread_mutex_lock(&g_wp_mu);
    uint32_t s = g_wp_ready_seq;
    pthread_mutex_unlock(&g_wp_mu);
    return s;
}

int32_t dms_ui_thumbs_pending(void) {
    pthread_mutex_lock(&g_wp_mu);
    int p = 0;
    for (int i = 0; i < WP_THUMB_CAP; i++) {
        if (g_wp_thumbs[i].valid && g_wp_thumbs[i].loading) { p = 1; break; }
    }
    pthread_mutex_unlock(&g_wp_mu);
    return p;
}

int32_t dms_ui_draw_wallpaper_thumb(
    uint32_t *pixels, size_t pixels_len,
    uint32_t pm_w, uint32_t pm_h,
    const uint8_t *path_bytes, size_t path_len,
    float rx, float ry, float rw, float rh,
    float radius, float alpha_scale
) {
    if (!pixels || !path_bytes || path_len == 0 || path_len >= 512 || pm_w == 0 || pm_h == 0) return 0;
    if ((size_t)pm_w * (size_t)pm_h > pixels_len || rw < 4.0f || rh < 4.0f || alpha_scale <= 0.01f) return 0;

    uint32_t tw = (uint32_t)(rw + 0.5f);
    uint32_t th = (uint32_t)(rh + 0.5f);
    if (tw > 640u) tw = 640u;
    if (th > 480u) th = 480u;

    char path[512];
    memcpy(path, path_bytes, path_len);
    path[path_len] = '\0';

    pthread_mutex_lock(&g_wp_mu);
    int hit = -1;
    int victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < WP_THUMB_CAP; i++) {
        if (g_wp_thumbs[i].valid && g_wp_thumbs[i].w == tw && g_wp_thumbs[i].h == th && strcmp(g_wp_thumbs[i].path, path) == 0) {
            hit = i;
            g_wp_thumbs[i].stamp = ++g_wp_thumb_clock;
            break;
        }
        if (!g_wp_thumbs[i].valid) {
            victim = i;
            oldest = 0;
        } else if (!g_wp_thumbs[i].loading && g_wp_thumbs[i].stamp < oldest) {
            oldest = g_wp_thumbs[i].stamp;
            victim = i;
        }
    }

    if (hit < 0) {
        WpThumbSlot *sl = &g_wp_thumbs[victim];
        if (sl->argb) { free(sl->argb); sl->argb = NULL; }
        memset(sl, 0, sizeof(*sl));
        memcpy(sl->path, path, path_len + 1);
        sl->w = tw;
        sl->h = th;
        sl->valid = 1;
        sl->loading = 1;
        sl->stamp = ++g_wp_thumb_clock;
        ensure_wp_thumb_thread_locked();
        pthread_cond_broadcast(&g_wp_cv);
        pthread_mutex_unlock(&g_wp_mu);
        return 0; /* Non-blocking: UI draws placeholder immediately and repaints when background decode finishes! */
    }

    WpThumbSlot *sl = &g_wp_thumbs[hit];
    if (sl->loading || sl->failed || !sl->argb) {
        pthread_mutex_unlock(&g_wp_mu);
        return 0;
    }

    float hx = rw * 0.5f, hy = rh * 0.5f;
    float cx = rx + hx, cy = ry + hy;
    float r = radius;
    float min_h = hx < hy ? hx : hy;
    if (r > min_h) r = min_h;
    if (r < 0.0f) r = 0.0f;

    int x0 = (int)floorf(rx); if (x0 < 0) x0 = 0;
    int y0 = (int)floorf(ry); if (y0 < 0) y0 = 0;
    int x1 = (int)ceilf(rx + rw); if (x1 > (int)pm_w) x1 = (int)pm_w;
    int y1 = (int)ceilf(ry + rh); if (y1 > (int)pm_h) y1 = (int)pm_h;

    for (int py = y0; py < y1; py++) {
        int ty = (int)(((float)py + 0.5f - ry) * (float)th / rh);
        if (ty < 0) ty = 0; else if (ty >= (int)th) ty = (int)th - 1;
        uint32_t *dst_row = pixels + (size_t)py * (size_t)pm_w;
        const uint32_t *src_row = sl->argb + (size_t)ty * (size_t)tw;
        float dy_c = ((float)py + 0.5f) - cy;
        float qy = fabsf(dy_c) - (hy - r);
        for (int px = x0; px < x1; px++) {
            float dx_c = ((float)px + 0.5f) - cx;
            float qx = fabsf(dx_c) - (hx - r);
            float cov = 1.0f;
            if (qx > 0.0f && qy > 0.0f) {
                float d = sqrtf(qx * qx + qy * qy) - r;
                if (d >= 0.5f) continue;
                if (d > -0.5f) cov = 0.5f - d;
            }
            int tx = (int)(((float)px + 0.5f - rx) * (float)tw / rw);
            if (tx < 0) tx = 0; else if (tx >= (int)tw) tx = (int)tw - 1;
            uint32_t sp = src_row[tx];
            uint32_t out_a = (uint32_t)(cov * alpha_scale * 255.0f + 0.5f);
            if (out_a == 255u) {
                dst_row[px] = sp;
            } else if (out_a > 0u) {
                dst_row[px] = blend_pixel(dst_row[px], (sp >> 16) & 0xFFu, (sp >> 8) & 0xFFu, sp & 0xFFu, out_a);
            }
        }
    }
    pthread_mutex_unlock(&g_wp_mu);
    return 1;
}

/* Lightweight append-only performance & frame-timing logger in user-private runtime/cache dir (auto-capped at 256 KiB). */
void dms_ui_perf_log(const uint8_t *msg, size_t len) {
    if (!msg || len == 0) return;

    char dir[4096];
    char path[4096];
    const char *xdg_rt = getenv("XDG_RUNTIME_DIR");
    const char *xdg_cache = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    int dn = 0;

    if (xdg_rt && xdg_rt[0] == '/') {
        dn = snprintf(dir, sizeof(dir), "%s/dms-blood", xdg_rt);
    } else if (xdg_cache && xdg_cache[0] == '/') {
        dn = snprintf(dir, sizeof(dir), "%s/dms-blood", xdg_cache);
    } else if (home && home[0] == '/') {
        char cache_dir[4096];
        int cn = snprintf(cache_dir, sizeof(cache_dir), "%s/.cache", home);
        if (cn <= 0 || (size_t)cn >= sizeof(cache_dir)) return;
        (void)mkdir(cache_dir, 0700);
        dn = snprintf(dir, sizeof(dir), "%s/.cache/dms-blood", home);
    } else {
        return;
    }
    if (dn <= 0 || (size_t)dn >= sizeof(dir)) return;

    if (mkdir(dir, 0700) != 0 && errno != EEXIST) return;
    struct stat dst;
    if (lstat(dir, &dst) != 0 || !S_ISDIR(dst.st_mode) || dst.st_uid != geteuid()) return;

    int pn = snprintf(path, sizeof(path), "%s/perf.log", dir);
    if (pn <= 0 || (size_t)pn >= sizeof(path)) return;

    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return;

    struct stat fst;
    if (fstat(fd, &fst) != 0 || !S_ISREG(fst.st_mode) || fst.st_uid != geteuid()) {
        close(fd);
        return;
    }
    if (fchmod(fd, 0600) != 0) {
        close(fd);
        return;
    }
    if (fst.st_size > 262144) {
        if (ftruncate(fd, 0) == 0) {
            (void)lseek(fd, 0, SEEK_SET);
        }
    }

    size_t off = 0;
    while (off < len) {
        ssize_t w = write(fd, msg + off, len - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
    const char nl = '\n';
    ssize_t wnl = write(fd, &nl, 1);
    (void)wnl;
    close(fd);
}
