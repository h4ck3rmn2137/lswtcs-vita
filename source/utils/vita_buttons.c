/*
 * PS Vita button icon font inspector & procedural icon generator.
 *
 * Verified from libTTapp.so disassembly (LoadButtonFont 0x3ffe40, FixUpButtonsInFont 0x3fff88):
 *   NuQFnt layout (partial, verified offsets):
 *     +0x0c (int32_t) : glyph count (num_chars)
 *     +0x14 (float)   : font height
 *     +0x18 (float)   : scale / baseline
 *     +0x34 (void *)  : glyph metrics array (12 bytes per glyph, float width/adv at +0x08)
 *     +0x38 (void *)  : charmap array (4 bytes per entry: uint16_t code, uint16_t glyph_idx)
 *   Button icon Unicode range copied by FixUpButtonsInFont: 0x531 .. 0x53f (15 glyphs).
 */

#include "utils/vita_buttons.h"
#include "utils/font8x8.h"
#include "utils/settings.h"

#include <math.h>
#include <psp2/kernel/clib.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vitaGL.h>

typedef struct __attribute__((packed)) {
    uint16_t code;
    uint16_t glyph_idx;
} qfnt_charmap_t;

typedef struct __attribute__((packed)) {
    float f0;
    float f1;
    float advance;
} qfnt_glyph_t;

static int g_dumped_once = 0;
static GLuint g_atlas_tex_id = 0;
static int g_atlas_w = 0;
static int g_atlas_h = 0;

void vita_buttons_capture_atlas(uint32_t tex_id, int width, int height) {
    if (tex_id != 0 && width > 0 && height > 0) {
        g_atlas_tex_id = (GLuint)tex_id;
        g_atlas_w = width;
        g_atlas_h = height;
        sceClibPrintf("[btn_font] captured atlas tex_id=%u w=%d h=%d\n", tex_id, width, height);
    }
}

// Draw centered short ASCII label into an RGBA8888 sub-rect using font8x8 (LSB-first)
static void draw_label_rgba(uint32_t *buf, int buf_w, int buf_h,
                            int rx, int ry, int rw, int rh,
                            const char *txt, uint32_t col, int scale) {
    if (!txt || !*txt || scale < 1) return;
    int len = (int)strlen(txt);
    int tw = len * 8 * scale;
    int th = 8 * scale;
    int sx = rx + (rw - tw) / 2;
    int sy = ry + (rh - th) / 2;
    for (int i = 0; i < len; ++i) {
        unsigned char ch = (unsigned char)txt[i];
        if (ch < 32 || ch > 126) continue;
        int ci = (int)(ch - 32);
        for (int py = 0; py < 8; ++py) {
            uint8_t bits = FONT8X8_ASCII[ci][py];
            for (int px = 0; px < 8; ++px) {
                if (!(bits & (1u << px))) continue;
                for (int dy = 0; dy < scale; ++dy) {
                    int oy = sy + py * scale + dy;
                    if (oy < 0 || oy >= buf_h) continue;
                    for (int dx = 0; dx < scale; ++dx) {
                        int ox = sx + (i * 8 + px) * scale + dx;
                        if (ox < 0 || ox >= buf_w) continue;
                        buf[oy * buf_w + ox] = col;
                    }
                }
            }
        }
    }
}

// Map LEGO Star Wars button font codes (0x531..0x53f) to PS Vita glyph kind & optional pill label.
// Exact visual labels allow immediate 1:1 verification on hardware in one test run.
static void code_to_icon(uint16_t code, int *out_kind, const char **out_label) {
    *out_label = NULL;
    switch (code) {
        case 0x531: *out_kind = 0;  break;                   // Cross (X) - Jump
        case 0x532: *out_kind = 1;  break;                   // Circle (O) - Special
        case 0x533: *out_kind = 2;  break;                   // Square ([]) - Action
        case 0x534: *out_kind = 3;  break;                   // Triangle (/\) - Tag
        case 0x535: *out_kind = 10; *out_label = "ST"; break; // Wide slot (adv=51) - Start
        case 0x536: *out_kind = 11; *out_label = "SL"; break; // Wide slot (adv=51) - Select
        case 0x537: *out_kind = 4;  *out_label = "L";  break; // L1
        case 0x538: *out_kind = 5;  *out_label = "R";  break; // R1
        case 0x539: *out_kind = 6;  *out_label = "L2"; break; // L2
        case 0x53a: *out_kind = 7;  *out_label = "R2"; break; // R2
        case 0x53b: *out_kind = 8;  *out_label = "L3"; break; // L3
        case 0x53c: *out_kind = 9;  *out_label = "R3"; break; // R3
        case 0x53d: *out_kind = 12; break;                   // D-Pad
        case 0x53e: *out_kind = 12; break;                   // D-Pad alt
        case 0x53f: *out_kind = 12; break;                   // D-Pad alt
        default:    *out_kind = 0;  break;
    }
}

void vita_buttons_on_loaded(void *font_ptr) {
    if (!font_ptr || g_dumped_once) {
        return;
    }
    g_dumped_once = 1;

    uint8_t *base = (uint8_t *)font_ptr;
    int32_t num_chars = *(int32_t *)(base + 0x0c);
    float height      = *(float *)(base + 0x14);
    qfnt_glyph_t *glyphs     = *(qfnt_glyph_t **)(base + 0x34);
    qfnt_charmap_t *charmap  = *(qfnt_charmap_t **)(base + 0x38);

    sceClibPrintf("[btn_font] QFont2DButtons=%p num=%d h=%.2f atlas=(tex=%u %dx%d) icons=%d\n",
                  font_ptr, num_chars, height, (unsigned int)g_atlas_tex_id, g_atlas_w, g_atlas_h,
                  setting_vitaIcons ? 1 : 0);

    if (!charmap || !glyphs || num_chars <= 0 || num_chars > 512) {
        return;
    }

    int found = 0;
    for (int i = 0; i < num_chars; ++i) {
        uint16_t code = charmap[i].code;
        uint16_t gidx = charmap[i].glyph_idx;
        if (code >= 0x531u && code <= 0x53fu && gidx < (uint16_t)num_chars) {
            sceClibPrintf("[btn_font] code=0x%03x i=%d gidx=%u f0=%.1f f1=%.1f adv=%.1f\n",
                          code, i, gidx, glyphs[gidx].f0, glyphs[gidx].f1, glyphs[gidx].advance);
            found++;
        }
    }

    if (!setting_vitaIcons || g_atlas_tex_id == 0 || g_atlas_w < 256 || g_atlas_h < 128 || found == 0) {
        return;
    }

    // NuQFntReadBuffer (0x53a0e8..0x53a110) halves tex_entry->w/h on @2x atlases (512x256 -> 256x128),
    // while glyph metrics (f0, f1, advance, height) stay in logical coordinates.
    // Detect @2x scale so icons are placed into the real full-resolution atlas slots.
    float max_x = 0.0f;
    float max_y = 0.0f;
    const float base_slot_h = (height >= 16.0f && height <= 64.0f) ? height : 36.0f;
    for (int i = 0; i < num_chars; ++i) {
        uint16_t code = charmap[i].code;
        uint16_t gidx = charmap[i].glyph_idx;
        if (code < 0x531u || code > 0x53fu || gidx >= (uint16_t)num_chars) {
            continue;
        }
        float rx = glyphs[gidx].f0 + glyphs[gidx].advance;
        float ry = glyphs[gidx].f1 + base_slot_h;
        if (rx > max_x) max_x = rx;
        if (ry > max_y) max_y = ry;
    }

    int scale_x = 1;
    int scale_y = 1;
    if (max_x > 0.0f && max_y > 0.0f &&
        max_x <= (float)(g_atlas_w / 2) &&
        max_y <= (float)(g_atlas_h / 2)) {
        scale_x = 2;
        scale_y = 2;
    }
    sceClibPrintf("[btn_font] atlas=(%dx%d) max=(%.0f,%.0f) scale=%dx%d\n",
                  g_atlas_w, g_atlas_h, max_x, max_y, scale_x, scale_y);

    uint32_t *atlas = (uint32_t *)calloc((size_t)g_atlas_w * (size_t)g_atlas_h, sizeof(uint32_t));
    if (!atlas) {
        return;
    }

    const int slot_h = (int)base_slot_h * scale_y;
    static uint32_t icon_tmp[128 * 128];

    for (int i = 0; i < num_chars; ++i) {
        uint16_t code = charmap[i].code;
        uint16_t gidx = charmap[i].glyph_idx;
        if (code < 0x531u || code > 0x53fu || gidx >= (uint16_t)num_chars) {
            continue;
        }
        int sx = (int)(glyphs[gidx].f0 * (float)scale_x);
        int sy = (int)(glyphs[gidx].f1 * (float)scale_y);
        int sw = (int)(glyphs[gidx].advance * (float)scale_x);
        if (sw < 8 * scale_x) sw = 32 * scale_x;
        if (sw > 64 * scale_x) sw = 64 * scale_x;

        int isz = (sw < slot_h) ? sw : slot_h;
        if (isz > 120) isz = 120;
        int kind = 0;
        const char *lbl = NULL;
        code_to_icon(code, &kind, &lbl);

        vita_buttons_render_icon(icon_tmp, isz, kind);

        // Center icon inside the glyph's scaled (sx, sy, sw, slot_h) atlas slot
        int ox = sx + (sw - isz) / 2;
        int oy = sy + (slot_h - isz) / 2;
        for (int py = 0; py < isz; ++py) {
            int dy = oy + py;
            if (dy < 0 || dy >= g_atlas_h) continue;
            for (int px = 0; px < isz; ++px) {
                int dx = ox + px;
                if (dx < 0 || dx >= g_atlas_w) continue;
                atlas[dy * g_atlas_w + dx] = icon_tmp[py * isz + px];
            }
        }
        if (lbl) {
            draw_label_rgba(atlas, g_atlas_w, g_atlas_h, sx, sy, sw, slot_h, lbl, 0xffffffffu, scale_x);
        }
    }

    // Upload replacement atlas while preserving GL_ACTIVE_TEXTURE & GL_TEXTURE_BINDING_2D
    GLint prev_active = GL_TEXTURE0;
    GLint prev_tex = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);

    glBindTexture(GL_TEXTURE_2D, g_atlas_tex_id);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, g_atlas_w, g_atlas_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas);

    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_active);

    free(atlas);
    sceClibPrintf("[btn_font] Replaced %d glyphs in atlas tex_id=%u (%dx%d) with PS Vita icons!\n",
                  found, (unsigned int)g_atlas_tex_id, g_atlas_w, g_atlas_h);
}

static inline uint32_t pack_rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
}

static inline uint32_t blend_over(uint32_t dst, uint8_t r, uint8_t g, uint8_t b, float a) {
    if (a <= 0.0f) return dst;
    if (a > 1.0f) a = 1.0f;
    float da = (float)((dst >> 24) & 0xff) / 255.0f;
    float dr = (float)(dst & 0xff);
    float dg = (float)((dst >> 8) & 0xff);
    float db = (float)((dst >> 16) & 0xff);
    float oa = a + da * (1.0f - a);
    if (oa <= 0.0001f) return 0;
    float or_ = (r * a + dr * da * (1.0f - a)) / oa;
    float og_ = (g * a + dg * da * (1.0f - a)) / oa;
    float ob_ = (b * a + db * da * (1.0f - a)) / oa;
    return pack_rgba((uint8_t)or_, (uint8_t)og_, (uint8_t)ob_, (uint8_t)(oa * 255.0f));
}

static float seg_dist(float px, float py, float ax, float ay, float bx, float by) {
    float vx = bx - ax, vy = by - ay;
    float wx = px - ax, wy = py - ay;
    float denom = vx * vx + vy * vy;
    float t = (denom > 1e-6f) ? ((wx * vx + wy * vy) / denom) : 0.0f;
    if (t < 0.0f) t = 0.0f;
    else if (t > 1.0f) t = 1.0f;
    float dx = px - (ax + t * vx);
    float dy = py - (ay + t * vy);
    return sqrtf(dx * dx + dy * dy);
}

void vita_buttons_render_icon(uint32_t *rgba_out, int size, int kind) {
    if (!rgba_out || size < 8) return;
    memset(rgba_out, 0, (size_t)size * (size_t)size * sizeof(uint32_t));

    const float half = (float)size * 0.5f;
    const float rad  = (float)size * 0.44f;
    const float thick = (float)size * 0.085f;
    const float aa = 1.0f;

    // Accent color per PS Vita button
    uint8_t cr = 220, cg = 225, cb = 235;
    switch (kind) {
        case 0: cr = 96;  cg = 165; cb = 250; break; // Cross (blue)
        case 1: cr = 248; cg = 96;  cb = 96;  break; // Circle (red)
        case 2: cr = 236; cg = 114; cb = 182; break; // Square (pink)
        case 3: cr = 74;  cg = 222; cb = 128; break; // Triangle (green)
        default: cr = 210; cg = 216; cb = 228; break;
    }

    int is_pill = (kind >= 4 && kind <= 11);

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            float px = (float)x + 0.5f - half;
            float py = (float)y + 0.5f - half;
            float bg_d;

            if (is_pill) {
                float rx = half * 0.86f - 4.0f;
                float ry = half * 0.58f - 4.0f;
                float ax = fabsf(px) - rx;
                float ay = fabsf(py) - ry;
                float ox = ax > 0.0f ? ax : 0.0f;
                float oy = ay > 0.0f ? ay : 0.0f;
                bg_d = sqrtf(ox * ox + oy * oy) + (ax > ay ? (ax < 0 ? ax : 0) : (ay < 0 ? ay : 0)) - 4.0f;
            } else {
                bg_d = sqrtf(px * px + py * py) - rad;
            }

            uint32_t col = 0;
            if (bg_d < aa) {
                float bg_a = 0.5f - bg_d / (2.0f * aa);
                if (bg_a > 1.0f) bg_a = 1.0f;
                col = blend_over(col, 24, 28, 38, bg_a * 0.92f);

                // Subtle colored border ring
                float ring_d = fabsf(bg_d + 1.0f) - 1.1f;
                if (ring_d < aa) {
                    float ra = 0.5f - ring_d / (2.0f * aa);
                    col = blend_over(col, cr, cg, cb, ra * 0.85f);
                }
            }

            // Inner symbol SDF for face buttons and D-Pad
            float sym_d = 100.0f;
            float s = rad * 0.50f;
            switch (kind) {
                case 0: { // Cross
                    float d1 = seg_dist(px, py, -s, -s, s, s) - thick;
                    float d2 = seg_dist(px, py, -s, s, s, -s) - thick;
                    sym_d = (d1 < d2) ? d1 : d2;
                    break;
                }
                case 1: { // Circle
                    sym_d = fabsf(sqrtf(px * px + py * py) - s * 1.05f) - thick;
                    break;
                }
                case 2: { // Square
                    float bx = fabsf(px) - s * 0.95f;
                    float by = fabsf(py) - s * 0.95f;
                    float edge = (bx > by) ? bx : by;
                    sym_d = fabsf(edge) - thick;
                    break;
                }
                case 3: { // Triangle
                    float top_y = -s * 1.1f;
                    float bot_y = s * 0.88f;
                    float d1 = seg_dist(px, py, 0.0f, top_y, s * 1.12f, bot_y) - thick;
                    float d2 = seg_dist(px, py, s * 1.12f, bot_y, -s * 1.12f, bot_y) - thick;
                    float d3 = seg_dist(px, py, -s * 1.12f, bot_y, 0.0f, top_y) - thick;
                    sym_d = d1;
                    if (d2 < sym_d) sym_d = d2;
                    if (d3 < sym_d) sym_d = d3;
                    break;
                }
                case 12: { // D-Pad plus
                    float d1 = seg_dist(px, py, -s * 1.1f, 0.0f, s * 1.1f, 0.0f) - thick * 1.45f;
                    float d2 = seg_dist(px, py, 0.0f, -s * 1.1f, 0.0f, s * 1.1f) - thick * 1.45f;
                    sym_d = (d1 < d2) ? d1 : d2;
                    break;
                }
                default:
                    break;
            }

            if (sym_d < aa) {
                float sa = 0.5f - sym_d / (2.0f * aa);
                col = blend_over(col, cr, cg, cb, sa);
            }

            rgba_out[y * size + x] = col;
        }
    }
}
