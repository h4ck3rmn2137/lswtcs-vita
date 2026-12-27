/*
 * Native OpenGL ES 2.0 in-game overlay, live brightness pass & mini-HUD for LEGO Star Wars: TCS (PS Vita).
 *
 * Features:
 *   - Configurable shortcut (default: L + R + START).
 *   - Zero ImGui overhead: single 128x128 RGBA font+solid atlas + one Cg shader program.
 *   - Full GL state save/restore (program, VBO/IBO, texture unit/binding, blend,
 *     depth, cull, scissor, depthMask, viewport, and full attrib 0..2 state/pointers).
 *   - Dynamic layout + scrollbar for 960x544, 720x408, and 640x368.
 *   - Live brightness/gamma fullscreen tint pass (since NuVideoSetBrightnessPS is a stub).
 *   - 4 tabs (switch with L / R):
 *       0: GRAPHICS (LIVE)
 *       1: DISPLAY [RESTART]
 *       2: CONTROLS
 *       3: SYSTEM
 *   - 100% English UI, NO system clock.
 */

#include "utils/overlay.h"

#include "utils/font8x8.h"
#include "utils/settings.h"

#include <psp2/appmgr.h>
#include <psp2/ctrl.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/power.h>
#include <vitaGL.h>

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void patch_apply_live_settings(void);

#define DXT_CACHE_PATH DATA_PATH "tex_dxt1.cache"

// ---------------------------------------------------------------------------
// State
// ---------------------------------------------------------------------------
static atomic_bool g_open = ATOMIC_VAR_INIT(false);
static atomic_int g_tab = ATOMIC_VAR_INIT(0);
static atomic_int g_sel = ATOMIC_VAR_INIT(0);
static atomic_int g_capture_kind = ATOMIC_VAR_INIT(0); // 0=none, 1=btnMap, 2=rearZone
static atomic_int g_capture_idx = ATOMIC_VAR_INIT(-1);
static atomic_int g_toast_frames = ATOMIC_VAR_INIT(0);
static char g_toast_msg[64] = "";

static float g_stat_fps = 0.0f;
static float g_stat_render_ms = 0.0f;
static float g_stat_swap_ms = 0.0f;

// Cached system stats (updated every ~30 frames to avoid per-frame syscall overhead)
static int g_cached_bat = -1;
static int g_cached_ram_mb = -1;
static uint32_t g_sys_stat_tick = 0;

// Cached DXT1 cache file size (refreshed when overlay opens)
static int64_t g_dxt_cache_bytes = -1;

// ---------------------------------------------------------------------------
// Menu definitions
// ---------------------------------------------------------------------------
#define TAB_COUNT 4
static const char *k_tab_names[TAB_COUNT] = {
    "GRAPHICS (LIVE)",
    "DISPLAY [RESTART]",
    "CONTROLS",
    "SYSTEM",
};

static const int k_tab_items[TAB_COUNT] = {
    9,  // GRAPHICS (LIVE)
    7,  // DISPLAY [RESTART]
    25, // CONTROLS (8 stick/touch + 12 btns + 4 zones + reset)
    8,  // SYSTEM
};

static const char *k_action_names[SETTING_BTN_MAP_COUNT] = {
    "Jump (A)",
    "Special (B)",
    "Action (X)",
    "Tag / Switch (Y)",
    "L1",
    "R1",
    "L2",
    "R2",
    "L3",
    "R3",
    "START",
    "SELECT",
};

static const char *k_rear_zone_names[SETTING_REAR_ZONE_COUNT] = {
    "Rear Touch: Top-Left",
    "Rear Touch: Top-Right",
    "Rear Touch: Bottom-Left",
    "Rear Touch: Bottom-Right",
};

static const int k_rear_zone_cycle[] = {
    0, SCE_CTRL_L2, SCE_CTRL_R2, SCE_CTRL_L3, SCE_CTRL_R3, SCE_CTRL_L1, SCE_CTRL_R1
};
#define REAR_CYCLE_LEN (int)(sizeof(k_rear_zone_cycle) / sizeof(k_rear_zone_cycle[0]))

static const char *combo_name(int c) {
    switch (c) {
        case OVERLAY_COMBO_SELECT_START: return "SELECT+START";
        case OVERLAY_COMBO_L_SELECT:     return "L+SELECT";
        case OVERLAY_COMBO_LR_START:
        default:                         return "L+R+START";
    }
}

static const char *vita_btn_name(int btn) {
    switch (btn) {
        case 0:                  return "Disabled";
        case SCE_CTRL_CROSS:     return "Cross (X)";
        case SCE_CTRL_CIRCLE:    return "Circle (O)";
        case SCE_CTRL_SQUARE:    return "Square ([])";
        case SCE_CTRL_TRIANGLE:  return "Triangle (/\\)";
        case SCE_CTRL_L1:        return "L1";
        case SCE_CTRL_R1:        return "R1";
        case SCE_CTRL_L2:        return "L2";
        case SCE_CTRL_R2:        return "R2";
        case SCE_CTRL_L3:        return "L3";
        case SCE_CTRL_R3:        return "R3";
        case SCE_CTRL_START:     return "START";
        case SCE_CTRL_SELECT:    return "SELECT";
        case SCE_CTRL_UP:        return "D-Pad Up";
        case SCE_CTRL_DOWN:      return "D-Pad Down";
        case SCE_CTRL_LEFT:      return "D-Pad Left";
        case SCE_CTRL_RIGHT:     return "D-Pad Right";
        default:                 return "Custom";
    }
}

static void show_toast(const char *msg) {
    snprintf(g_toast_msg, sizeof(g_toast_msg), "%s", msg);
    atomic_store_explicit(&g_toast_frames, 120, memory_order_release);
}

static void refresh_dxt_cache_size(void) {
    SceIoStat st;
    if (sceIoGetstat(DXT_CACHE_PATH, &st) >= 0) {
        g_dxt_cache_bytes = (int64_t)st.st_size;
    } else {
        g_dxt_cache_bytes = 0;
    }
}

static void restart_game(void) {
    settings_save();
    sceAppMgrLoadExec("app0:/eboot.bin", NULL, NULL);
}

// ---------------------------------------------------------------------------
// Input handling (called from controls_thread @ 60 Hz)
// ---------------------------------------------------------------------------
bool overlay_is_open(void) {
    return atomic_load_explicit(&g_open, memory_order_acquire);
}

static void adjust_current_item(int tab, int sel, int dir, bool confirm) {
    if (tab == 0) {
        // GRAPHICS (LIVE)
        bool changed = false;
        switch (sel) {
            case 0: // Shadows
                setting_shadows = (setting_shadows + dir + 3) % 3;
                changed = true;
                break;
            case 1: // Reflections
                setting_reflections = !setting_reflections;
                changed = true;
                break;
            case 2: // Bloom
                setting_bloom = !setting_bloom;
                changed = true;
                break;
            case 3: // Speed Blur
                setting_speedBlur = !setting_speedBlur;
                changed = true;
                break;
            case 4: // Brightness (50..150%, step 5%)
                setting_brightness += dir * 5;
                if (setting_brightness < 50) setting_brightness = 50;
                if (setting_brightness > 150) setting_brightness = 150;
                changed = true;
                break;
            case 5: // Mini-HUD mode (0..4)
                setting_hudFps = (setting_hudFps + dir + 5) % 5;
                changed = true;
                break;
            case 6: // HUD Position (0..3)
                setting_hudPos = (setting_hudPos + dir + 4) % 4;
                changed = true;
                break;
            case 7: // Game FPS (FPSDISPLAY)
                setting_fpsDisplay = !setting_fpsDisplay;
                changed = true;
                break;
            case 8: // PS Vita Icons (restart required)
                setting_vitaIcons = !setting_vitaIcons;
                settings_save();
                show_toast("Restart required for icons");
                return;
            default:
                break;
        }
        if (changed) {
            patch_apply_live_settings();
            settings_save();
        }
    } else if (tab == 1) {
        // DISPLAY [RESTART]
        switch (sel) {
            case 0:
                setting_resolution = (setting_resolution + dir + 3) % 3;
                settings_save();
                show_toast("Saved (restart required)");
                break;
            case 1:
                setting_msaa = (setting_msaa + dir + 3) % 3;
                settings_save();
                show_toast("Saved (restart required)");
                break;
            case 2:
                setting_tripleBuffering = !setting_tripleBuffering;
                settings_save();
                show_toast("Saved (restart required)");
                break;
            case 3: {
                static const int aniso_vals[4] = {0, 2, 4, 8};
                int idx = 0;
                for (int i = 0; i < 4; ++i) if (aniso_vals[i] == setting_anisotropy) idx = i;
                idx = (idx + dir + 4) % 4;
                setting_anisotropy = aniso_vals[idx];
                settings_save();
                show_toast("Saved (restart required)");
                break;
            }
            case 4:
                setting_textureFilter = (setting_textureFilter + dir + 4) % 4;
                settings_save();
                show_toast("Saved (restart required)");
                break;
            case 5:
                setting_mipmaps = !setting_mipmaps;
                settings_save();
                show_toast("Saved (restart required)");
                break;
            case 6:
                if (confirm) restart_game();
                break;
            default:
                break;
        }
    } else if (tab == 2) {
        // CONTROLS
        if (sel == 0) {
            setting_deadzone += dir * 2;
            if (setting_deadzone < 0) setting_deadzone = 0;
            if (setting_deadzone > 35) setting_deadzone = 35;
            settings_save();
        } else if (sel == 1) {
            setting_rightStickSensX += dir * 10;
            if (setting_rightStickSensX < 50) setting_rightStickSensX = 50;
            if (setting_rightStickSensX > 200) setting_rightStickSensX = 200;
            setting_rightStickSensitivity = setting_rightStickSensX;
            settings_save();
        } else if (sel == 2) {
            setting_rightStickSensY += dir * 10;
            if (setting_rightStickSensY < 50) setting_rightStickSensY = 50;
            if (setting_rightStickSensY > 200) setting_rightStickSensY = 200;
            settings_save();
        } else if (sel == 3) {
            setting_rightStickInvertX = !setting_rightStickInvertX;
            settings_save();
        } else if (sel == 4) {
            setting_rightStickInvertY = !setting_rightStickInvertY;
            settings_save();
        } else if (sel == 5) {
            setting_swapSticks = !setting_swapSticks;
            settings_save();
        } else if (sel == 6) {
            setting_frontTouch = !setting_frontTouch;
            settings_save();
        } else if (sel == 7) {
            setting_rearTouch = !setting_rearTouch;
            settings_save();
        } else if (sel >= 8 && sel < 8 + SETTING_BTN_MAP_COUNT) {
            if (confirm) {
                atomic_store_explicit(&g_capture_idx, sel - 8, memory_order_release);
                atomic_store_explicit(&g_capture_kind, 1, memory_order_release);
            }
        } else if (sel >= 20 && sel < 24) {
            int zi = sel - 20;
            if (confirm) {
                atomic_store_explicit(&g_capture_idx, zi, memory_order_release);
                atomic_store_explicit(&g_capture_kind, 2, memory_order_release);
            } else {
                int cur = 0;
                for (int i = 0; i < REAR_CYCLE_LEN; ++i) {
                    if (k_rear_zone_cycle[i] == setting_rearZone[zi]) cur = i;
                }
                cur = (cur + dir + REAR_CYCLE_LEN) % REAR_CYCLE_LEN;
                setting_rearZone[zi] = k_rear_zone_cycle[cur];
                settings_save();
            }
        } else if (sel == 24 && confirm) {
            settings_reset_controls();
            settings_save();
            show_toast("Controls reset to defaults");
        }
    } else if (tab == 3) {
        // SYSTEM
        switch (sel) {
            case 0: // Live Stats (read-only)
                break;
            case 1: // Language
                setting_language = (setting_language + dir + 7) % 7;
                patch_apply_live_settings();
                settings_save();
                break;
            case 2: // Overlay Shortcut
                setting_overlayCombo = (setting_overlayCombo + dir + 3) % 3;
                settings_save();
                show_toast(combo_name(setting_overlayCombo));
                break;
            case 3: // DXT1 Cache clear & restart
                if (confirm) {
                    refresh_dxt_cache_size();
                    if (g_dxt_cache_bytes > 0) {
                        sceIoRemove(DXT_CACHE_PATH);
                        g_dxt_cache_bytes = 0;
                        show_toast("DXT1 cache cleared - restarting...");
                        restart_game();
                    } else {
                        show_toast("DXT1 cache already empty");
                    }
                }
                break;
            case 4: // Debug Logs
                setting_debugLogs = !setting_debugLogs;
                settings_save();
                show_toast(setting_debugLogs ? "Debug Logs: On" : "Debug Logs: Off");
                break;
            case 5: // Reset All Defaults
                if (confirm) {
                    settings_reset();
                    patch_apply_live_settings();
                    settings_save();
                    show_toast("All settings reset to defaults");
                }
                break;
            case 6: // Save & Close
                if (confirm) {
                    settings_save();
                    atomic_store_explicit(&g_open, false, memory_order_release);
                }
                break;
            case 7: // Restart Game
                if (confirm) restart_game();
                break;
            default:
                break;
        }
    }
}

static bool check_toggle_combo(uint32_t cur, uint32_t pressed) {
    switch (setting_overlayCombo) {
        case OVERLAY_COMBO_SELECT_START:
            return (cur & SCE_CTRL_SELECT) && (pressed & SCE_CTRL_START);
        case OVERLAY_COMBO_L_SELECT:
            return (cur & SCE_CTRL_L1) && (pressed & SCE_CTRL_SELECT);
        case OVERLAY_COMBO_LR_START:
        default: {
            const uint32_t lr = SCE_CTRL_L1 | SCE_CTRL_R1;
            return ((cur & lr) == lr) && (pressed & SCE_CTRL_START);
        }
    }
}

void overlay_handle_input(uint32_t cur_buttons, uint32_t pressed_buttons) {
    if (check_toggle_combo(cur_buttons, pressed_buttons)) {
        bool was = atomic_load_explicit(&g_open, memory_order_acquire);
        atomic_store_explicit(&g_capture_kind, 0, memory_order_release);
        if (!was) {
            refresh_dxt_cache_size();
        }
        atomic_store_explicit(&g_open, !was, memory_order_release);
        if (was) {
            settings_save();
        }
        return;
    }

    if (!atomic_load_explicit(&g_open, memory_order_acquire)) {
        return;
    }

    // Button capture mode for remapper
    int cap_kind = atomic_load_explicit(&g_capture_kind, memory_order_acquire);
    if (cap_kind != 0 && pressed_buttons != 0) {
        if (pressed_buttons & SCE_CTRL_SELECT) {
            atomic_store_explicit(&g_capture_kind, 0, memory_order_release);
            show_toast("Cancelled");
            return;
        }
        static const uint32_t k_capturable[] = {
            SCE_CTRL_CROSS, SCE_CTRL_CIRCLE, SCE_CTRL_SQUARE, SCE_CTRL_TRIANGLE,
            SCE_CTRL_L1, SCE_CTRL_R1, SCE_CTRL_L2, SCE_CTRL_R2,
            SCE_CTRL_L3, SCE_CTRL_R3, SCE_CTRL_START,
            SCE_CTRL_UP, SCE_CTRL_DOWN, SCE_CTRL_LEFT, SCE_CTRL_RIGHT,
        };
        for (size_t i = 0; i < sizeof(k_capturable) / sizeof(k_capturable[0]); ++i) {
            if (pressed_buttons & k_capturable[i]) {
                int idx = atomic_load_explicit(&g_capture_idx, memory_order_acquire);
                if (cap_kind == 1 && idx >= 0 && idx < SETTING_BTN_MAP_COUNT) {
                    setting_btnMap[idx] = (int)k_capturable[i];
                } else if (cap_kind == 2 && idx >= 0 && idx < SETTING_REAR_ZONE_COUNT) {
                    setting_rearZone[idx] = (int)k_capturable[i];
                }
                settings_save();
                atomic_store_explicit(&g_capture_kind, 0, memory_order_release);
                show_toast("Button mapped");
                return;
            }
        }
        return;
    }

    int tab = atomic_load_explicit(&g_tab, memory_order_relaxed);
    int sel = atomic_load_explicit(&g_sel, memory_order_relaxed);
    int count = k_tab_items[tab];

    if (pressed_buttons & SCE_CTRL_CIRCLE) {
        settings_save();
        atomic_store_explicit(&g_open, false, memory_order_release);
        return;
    }
    if (pressed_buttons & SCE_CTRL_L1) {
        tab = (tab - 1 + TAB_COUNT) % TAB_COUNT;
        sel = 0;
        atomic_store_explicit(&g_tab, tab, memory_order_relaxed);
        atomic_store_explicit(&g_sel, sel, memory_order_relaxed);
        return;
    }
    if (pressed_buttons & SCE_CTRL_R1) {
        tab = (tab + 1) % TAB_COUNT;
        sel = 0;
        atomic_store_explicit(&g_tab, tab, memory_order_relaxed);
        atomic_store_explicit(&g_sel, sel, memory_order_relaxed);
        return;
    }
    if (pressed_buttons & SCE_CTRL_UP) {
        sel = (sel - 1 + count) % count;
        atomic_store_explicit(&g_sel, sel, memory_order_relaxed);
        return;
    }
    if (pressed_buttons & SCE_CTRL_DOWN) {
        sel = (sel + 1) % count;
        atomic_store_explicit(&g_sel, sel, memory_order_relaxed);
        return;
    }
    if (pressed_buttons & SCE_CTRL_LEFT) {
        adjust_current_item(tab, sel, -1, false);
        return;
    }
    if (pressed_buttons & SCE_CTRL_RIGHT) {
        adjust_current_item(tab, sel, +1, false);
        return;
    }
    if (pressed_buttons & SCE_CTRL_CROSS) {
        adjust_current_item(tab, sel, +1, true);
        return;
    }
}

// ---------------------------------------------------------------------------
// Minimal GLES2 / Cg renderer (single atlas + single batch, full state restore)
// ---------------------------------------------------------------------------
typedef struct {
    float x, y;
    float u, v;
    uint8_t r, g, b, a;
} ov_vert_t;

#define MAX_OV_QUADS 1024
static ov_vert_t g_verts[MAX_OV_QUADS * 6];
static int g_vert_count = 0;

static GLuint g_prog = 0;
static GLuint g_tex = 0;
static GLint g_loc_inv_screen = -1;
static GLint g_loc_tex = -1;
static int g_gl_inited = 0;
static int g_gl_failed = 0;

static const char *k_ov_vs_cg =
    "void main(\n"
    "  float2 aPos : POSITION,\n"
    "  float2 aUV : TEXCOORD0,\n"
    "  float4 aCol : COLOR0,\n"
    "  uniform float2 uInvScreen,\n"
    "  float2 out vUV : TEXCOORD0,\n"
    "  float4 out vCol : COLOR0,\n"
    "  float4 out vPos : POSITION)\n"
    "{\n"
    "  float2 ndc = aPos * uInvScreen * 2.0f - 1.0f;\n"
    "  vPos = float4(ndc.x, -ndc.y, 0.0f, 1.0f);\n"
    "  vUV = aUV;\n"
    "  vCol = aCol;\n"
    "}\n";

static const char *k_ov_fs_cg =
    "float4 main(\n"
    "  float2 vUV : TEXCOORD0,\n"
    "  float4 vCol : COLOR0,\n"
    "  uniform sampler2D uTex)\n"
    "{\n"
    "  return tex2D(uTex, vUV) * vCol;\n"
    "}\n";

static void overlay_init_gl(void) {
    if (g_gl_inited || g_gl_failed) return;

    GLuint vs = glCreateShader(GL_CG_VERTEX_SHADER_EXT);
    GLuint fs = glCreateShader(GL_CG_FRAGMENT_SHADER_EXT);
    if (!vs || !fs) {
        g_gl_failed = 1;
        return;
    }

    GLint vs_len = (GLint)strlen(k_ov_vs_cg);
    GLint fs_len = (GLint)strlen(k_ov_fs_cg);
    glShaderSource(vs, 1, &k_ov_vs_cg, &vs_len);
    glShaderSource(fs, 1, &k_ov_fs_cg, &fs_len);
    glCompileShader(vs);
    glCompileShader(fs);

    g_prog = glCreateProgram();
    glAttachShader(g_prog, vs);
    glAttachShader(g_prog, fs);
    glBindAttribLocation(g_prog, 0, "aPos");
    glBindAttribLocation(g_prog, 1, "aUV");
    glBindAttribLocation(g_prog, 2, "aCol");
    glLinkProgram(g_prog);

    GLint linked = 0;
    glGetProgramiv(g_prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        g_gl_failed = 1;
        return;
    }

    g_loc_inv_screen = glGetUniformLocation(g_prog, "uInvScreen");
    g_loc_tex = glGetUniformLocation(g_prog, "uTex");

    // Build 128x128 RGBA8888 atlas: ASCII 32..126 in 16x6 grid + white solid pixel at (2, 122)
    uint32_t *atlas = (uint32_t *)calloc(128 * 128, sizeof(uint32_t));
    if (!atlas) {
        g_gl_failed = 1;
        return;
    }
    for (int ci = 0; ci < 95; ++ci) {
        int col = ci & 15;
        int row = ci >> 4;
        int bx = col * 8;
        int by = row * 8;
        for (int py = 0; py < 8; ++py) {
            uint8_t bits = FONT8X8_ASCII[ci][py];
            for (int px = 0; px < 8; ++px) {
                if (bits & (1u << px)) { // LSB = leftmost pixel
                    atlas[(by + py) * 128 + (bx + px)] = 0xffffffffu;
                }
            }
        }
    }
    for (int y = 120; y < 126; ++y) {
        for (int x = 0; x < 6; ++x) {
            atlas[y * 128 + x] = 0xffffffffu;
        }
    }

    glGenTextures(1, &g_tex);
    glBindTexture(GL_TEXTURE_2D, g_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 128, 128, 0, GL_RGBA, GL_UNSIGNED_BYTE, atlas);
    free(atlas);

    g_gl_inited = 1;
}

static void push_quad(float x, float y, float w, float h,
                      float u0, float v0, float u1, float v1,
                      uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (g_vert_count + 6 > MAX_OV_QUADS * 6) return;
    ov_vert_t *v = &g_verts[g_vert_count];
    v[0] = (ov_vert_t){x,     y,     u0, v0, r, g, b, a};
    v[1] = (ov_vert_t){x + w, y,     u1, v0, r, g, b, a};
    v[2] = (ov_vert_t){x + w, y + h, u1, v1, r, g, b, a};
    v[3] = (ov_vert_t){x,     y,     u0, v0, r, g, b, a};
    v[4] = (ov_vert_t){x + w, y + h, u1, v1, r, g, b, a};
    v[5] = (ov_vert_t){x,     y + h, u0, v1, r, g, b, a};
    g_vert_count += 6;
}

static void draw_rect(float x, float y, float w, float h, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    const float su = 3.0f / 128.0f;
    const float sv = 123.0f / 128.0f;
    push_quad(x, y, w, h, su, sv, su, sv, r, g, b, a);
}

static void draw_border(float x, float y, float w, float h, float t, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    draw_rect(x, y, w, t, r, g, b, a);
    draw_rect(x, y + h - t, w, t, r, g, b, a);
    draw_rect(x, y, t, h, r, g, b, a);
    draw_rect(x + w - t, y, t, h, r, g, b, a);
}

static void draw_text(float x, float y, float scale, uint8_t r, uint8_t g, uint8_t b, uint8_t a, const char *s) {
    if (!s) return;
    float cx = x;
    float step = 8.0f * scale;
    while (*s) {
        unsigned char ch = (unsigned char)*s++;
        if (ch < 32 || ch > 126) ch = '?';
        int ci = (int)(ch - 32);
        int col = ci & 15;
        int row = ci >> 4;
        float u0 = (float)(col * 8) / 128.0f;
        float v0 = (float)(row * 8) / 128.0f;
        float u1 = (float)(col * 8 + 8) / 128.0f;
        float v1 = (float)(row * 8 + 8) / 128.0f;
        push_quad(cx, y, step, step, u0, v0, u1, v1, r, g, b, a);
        cx += step;
    }
}

static const char *shadows_str(int v) {
    return (v == 0) ? "Off" : (v == 1) ? "Simple" : "Complex";
}

static const char *texfilter_str(int v) {
    switch (v) {
        case 1:  return "Bilinear";
        case 2:  return "Trilinear";
        case 3:  return "Nearest";
        default: return "Default";
    }
}

static const char *hudfps_str(int v) {
    switch (v) {
        case HUD_FPS_ONLY:    return "FPS";
        case HUD_FPS_AND_MS:  return "FPS + ms";
        case HUD_FPS_AND_BAT: return "FPS + Bat%";
        case HUD_FPS_FULL:    return "Full";
        default:              return "Off";
    }
}

static const char *hudpos_str(int v) {
    switch (v) {
        case HUD_POS_TOP_RIGHT:    return "Top-Right";
        case HUD_POS_BOTTOM_LEFT:  return "Bottom-Left";
        case HUD_POS_BOTTOM_RIGHT: return "Bottom-Right";
        default:                   return "Top-Left";
    }
}

static const char *lang_str(int v) {
    switch (v) {
        case 1:  return "EN";
        case 2:  return "FR";
        case 3:  return "DE";
        case 4:  return "ES";
        case 5:  return "IT";
        case 6:  return "DA";
        default: return "Auto";
    }
}

static const char *res_str(int v) {
    return (v == 1) ? "720x408" : (v == 2) ? "640x368" : "960x544";
}

static const char *msaa_str(int v) {
    return (v == 1) ? "2x" : (v == 2) ? "4x" : "Off";
}

static void refresh_cached_sys_stats(void) {
    if ((g_sys_stat_tick++ % 30u) != 0 && g_cached_bat >= 0) {
        return;
    }
    int bat = scePowerGetBatteryLifePercent();
    g_cached_bat = (bat >= 0 && bat <= 100) ? bat : -1;

    SceKernelFreeMemorySizeInfo info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    if (sceKernelGetFreeMemorySize(&info) >= 0) {
        g_cached_ram_mb = (int)(info.size_user / (1024 * 1024));
    }
}

static void build_overlay_menu(float sw, float sh) {
    // Dynamic responsive scaling for 960x544, 720x408, and 640x368
    float margin = (sw >= 800.0f) ? 20.0f : 10.0f;
    float pw = sw - margin * 2.0f;
    float ph = sh - margin * 2.0f;
    if (pw > 820.0f) pw = 820.0f;
    if (ph > 480.0f) ph = 480.0f;
    float px = (sw - pw) * 0.5f;
    float py = (sh - ph) * 0.5f;

    float ui_s = sh / 544.0f;
    if (ui_s < 0.65f) ui_s = 0.65f;
    if (ui_s > 1.0f)  ui_s = 1.0f;

    float sc       = 1.45f * ui_s;
    float hdr_h    = 32.0f * ui_s;
    float tab_h    = 24.0f * ui_s;
    float foot_h   = 26.0f * ui_s;
    float row_h    = 24.0f * ui_s;
    float pad_x    = 14.0f * ui_s;
    if (row_h < 18.0f) row_h = 18.0f;

    // Dim backdrop + panel + frame
    draw_rect(0, 0, sw, sh, 0, 0, 0, 125);
    draw_rect(px, py, pw, ph, 16, 20, 30, 232);
    draw_border(px, py, pw, ph, 2.0f, 255, 204, 0, 220);

    // Header
    char hdr[64];
    snprintf(hdr, sizeof(hdr), "LEGO Star Wars TCS  [%s]", combo_name(setting_overlayCombo));
    draw_text(px + pad_x, py + (hdr_h - 8.0f * sc) * 0.5f, sc, 255, 214, 48, 255, hdr);

    // Tabs
    int tab = atomic_load_explicit(&g_tab, memory_order_relaxed);
    int sel = atomic_load_explicit(&g_sel, memory_order_relaxed);
    float tab_y = py + hdr_h;
    float tab_w = (pw - pad_x * 2.0f) / (float)TAB_COUNT;
    float tab_sc = sc * 0.80f;
    for (int t = 0; t < TAB_COUNT; ++t) {
        float tx = px + pad_x + (float)t * tab_w;
        if (t == tab) {
            draw_rect(tx, tab_y, tab_w - 3.0f, tab_h, 255, 204, 0, 215);
            draw_text(tx + 5.0f, tab_y + (tab_h - 8.0f * tab_sc) * 0.5f, tab_sc, 16, 20, 30, 255, k_tab_names[t]);
        } else {
            draw_rect(tx, tab_y, tab_w - 3.0f, tab_h, 34, 42, 60, 205);
            draw_text(tx + 5.0f, tab_y + (tab_h - 8.0f * tab_sc) * 0.5f, tab_sc, 200, 208, 220, 255, k_tab_names[t]);
        }
    }

    // Dynamic body & scrollable window
    float start_y = tab_y + tab_h + 6.0f;
    float foot_y  = py + ph - foot_h;
    float body_h  = foot_y - start_y - 4.0f;
    int max_vis = (int)(body_h / row_h);
    if (max_vis < 4) max_vis = 4;

    int total = k_tab_items[tab];
    if (sel >= total) sel = total - 1;
    if (sel < 0) sel = 0;
    int first = 0;
    if (sel >= max_vis) first = sel - max_vis + 1;
    if (first + max_vis > total && total > max_vis) first = total - max_vis;
    if (first < 0) first = 0;
    int last = first + max_vis;
    if (last > total) last = total;

    // Compact [first..last/total] counter in header right edge
    if (total > max_vis) {
        char range_buf[32];
        snprintf(range_buf, sizeof(range_buf), "[%d-%d/%d]", first + 1, last, total);
        float rw = (float)strlen(range_buf) * 8.0f * (sc * 0.8f);
        draw_text(px + pw - pad_x - rw, py + (hdr_h - 8.0f * sc * 0.8f) * 0.5f,
                  sc * 0.8f, 180, 195, 220, 255, range_buf);
    }

    float item_sc = sc * 0.88f;
    float sb_reserve = (total > max_vis) ? 12.0f : 0.0f;
    float val_col_x = px + pw * 0.58f;
    char label[64];
    char val[64];

    for (int i = first; i < last; ++i) {
        float ry = start_y + (float)(i - first) * row_h;
        int is_sel = (i == sel);
        if (is_sel) {
            draw_rect(px + pad_x, ry - 1.0f, pw - pad_x * 2.0f - sb_reserve, row_h - 2.0f, 52, 72, 110, 225);
        }

        label[0] = '\0';
        val[0] = '\0';

        if (tab == 0) {
            switch (i) {
                case 0: strcpy(label, "Shadows"); snprintf(val, sizeof(val), "< %s >", shadows_str(setting_shadows)); break;
                case 1: strcpy(label, "Reflections"); strcpy(val, setting_reflections ? "On" : "Off"); break;
                case 2: strcpy(label, "Bloom"); strcpy(val, setting_bloom ? "On" : "Off"); break;
                case 3: strcpy(label, "Speed Blur"); strcpy(val, setting_speedBlur ? "On" : "Off"); break;
                case 4: strcpy(label, "Brightness"); snprintf(val, sizeof(val), "< %d%% >", setting_brightness); break;
                case 5: strcpy(label, "Mini-HUD"); snprintf(val, sizeof(val), "< %s >", hudfps_str(setting_hudFps)); break;
                case 6: strcpy(label, "HUD Position"); snprintf(val, sizeof(val), "< %s >", hudpos_str(setting_hudPos)); break;
                case 7: strcpy(label, "Game FPS (FPSDISPLAY)"); strcpy(val, setting_fpsDisplay ? "On" : "Off"); break;
                case 8: strcpy(label, "PS Vita Icons [RESTART]"); strcpy(val, setting_vitaIcons ? "On" : "Off"); break;
                default: break;
            }
        } else if (tab == 1) {
            switch (i) {
                case 0: strcpy(label, "Resolution [RESTART]"); snprintf(val, sizeof(val), "< %s >", res_str(setting_resolution)); break;
                case 1: strcpy(label, "MSAA [RESTART]"); snprintf(val, sizeof(val), "< %s >", msaa_str(setting_msaa)); break;
                case 2: strcpy(label, "Triple Buffering [RESTART]"); strcpy(val, setting_tripleBuffering ? "On" : "Off"); break;
                case 3: strcpy(label, "Anisotropy [RESTART]"); if (setting_anisotropy > 0) snprintf(val, sizeof(val), "< %dx >", setting_anisotropy); else strcpy(val, "< Off >"); break;
                case 4: strcpy(label, "Texture Filter [RESTART]"); snprintf(val, sizeof(val), "< %s >", texfilter_str(setting_textureFilter)); break;
                case 5: strcpy(label, "Mipmaps [RESTART]"); strcpy(val, setting_mipmaps ? "On" : "Off"); break;
                case 6: strcpy(label, ">> SAVE & RESTART GAME <<"); strcpy(val, "[X]"); break;
                default: break;
            }
        } else if (tab == 2) {
            if (i == 0)      { strcpy(label, "Analog Deadzone"); snprintf(val, sizeof(val), "< %d%% >", setting_deadzone); }
            else if (i == 1) { strcpy(label, "Right Stick Sens X"); snprintf(val, sizeof(val), "< %d%% >", setting_rightStickSensX); }
            else if (i == 2) { strcpy(label, "Right Stick Sens Y"); snprintf(val, sizeof(val), "< %d%% >", setting_rightStickSensY); }
            else if (i == 3) { strcpy(label, "Invert Camera X"); strcpy(val, setting_rightStickInvertX ? "On" : "Off"); }
            else if (i == 4) { strcpy(label, "Invert Camera Y"); strcpy(val, setting_rightStickInvertY ? "On" : "Off"); }
            else if (i == 5) { strcpy(label, "Swap Analog Sticks"); strcpy(val, setting_swapSticks ? "On" : "Off"); }
            else if (i == 6) { strcpy(label, "Front Touchscreen"); strcpy(val, setting_frontTouch ? "On" : "Off"); }
            else if (i == 7) { strcpy(label, "Rear Touchpad"); strcpy(val, setting_rearTouch ? "On" : "Off"); }
            else if (i >= 8 && i < 20) {
                int bi = i - 8;
                snprintf(label, sizeof(label), "%s", k_action_names[bi]);
                snprintf(val, sizeof(val), "%s", vita_btn_name(setting_btnMap[bi]));
            } else if (i >= 20 && i < 24) {
                int zi = i - 20;
                snprintf(label, sizeof(label), "%s", k_rear_zone_names[zi]);
                snprintf(val, sizeof(val), "< %s >", vita_btn_name(setting_rearZone[zi]));
            } else if (i == 24) {
                strcpy(label, "Reset Controls to Defaults");
                strcpy(val, "[X]");
            }
        } else if (tab == 3) {
            switch (i) {
                case 0: strcpy(label, "Live Stats"); snprintf(val, sizeof(val), "%.1f FPS | r=%.1f s=%.1f ms", g_stat_fps, g_stat_render_ms, g_stat_swap_ms); break;
                case 1: strcpy(label, "Language"); snprintf(val, sizeof(val), "< %s >", lang_str(setting_language)); break;
                case 2: strcpy(label, "Overlay Shortcut"); snprintf(val, sizeof(val), "< %s >", combo_name(setting_overlayCombo)); break;
                case 3:
                    if (g_dxt_cache_bytes < 0) refresh_dxt_cache_size();
                    snprintf(label, sizeof(label), "DXT1 Cache: %.1f MB", (double)g_dxt_cache_bytes / (1024.0 * 1024.0));
                    strcpy(val, "[X: Clear & Restart]");
                    break;
                case 4: strcpy(label, "Debug Logs"); strcpy(val, setting_debugLogs ? "On" : "Off"); break;
                case 5: strcpy(label, "Reset All Defaults"); strcpy(val, "[X]"); break;
                case 6: strcpy(label, "Save & Close"); strcpy(val, "[X]"); break;
                case 7: strcpy(label, "Restart Game"); strcpy(val, "[X]"); break;
                default: break;
            }
        }

        uint8_t lr = is_sel ? 255 : 210;
        uint8_t lg = is_sel ? 235 : 215;
        uint8_t lb = is_sel ? 140 : 225;
        float ty = ry + (row_h - 8.0f * item_sc) * 0.5f - 1.0f;
        draw_text(px + pad_x + 6.0f, ty, item_sc, lr, lg, lb, 255, label);
        draw_text(val_col_x, ty, item_sc, 255, 255, 255, 255, val);
    }

    // Slim vertical scrollbar when list overflows
    if (total > max_vis) {
        float sb_x = px + pw - pad_x - 6.0f;
        float sb_h = (float)max_vis * row_h - 2.0f;
        float thumb_h = sb_h * ((float)max_vis / (float)total);
        if (thumb_h < 16.0f) thumb_h = 16.0f;
        float thumb_y = start_y + (sb_h - thumb_h) * ((float)first / (float)(total - max_vis));
        draw_rect(sb_x, start_y, 5.0f, sb_h, 36, 44, 62, 200);
        draw_rect(sb_x, thumb_y, 5.0f, thumb_h, 255, 204, 0, 225);
    }

    // Footer hints / capture prompt / toast
    int cap = atomic_load_explicit(&g_capture_kind, memory_order_acquire);
    int toast = atomic_load_explicit(&g_toast_frames, memory_order_relaxed);
    float ft_sc = sc * 0.78f;
    float ft_ty = foot_y + (foot_h - 8.0f * ft_sc) * 0.5f;
    if (cap != 0) {
        draw_rect(px + pad_x, foot_y + 1.0f, pw - pad_x * 2.0f, foot_h - 4.0f, 180, 100, 16, 235);
        draw_text(px + pad_x + 8.0f, ft_ty, ft_sc, 255, 255, 255, 255,
                  "Press a Vita button... (SELECT = cancel)");
    } else if (toast > 0) {
        atomic_store_explicit(&g_toast_frames, toast - 1, memory_order_relaxed);
        draw_text(px + pad_x + 4.0f, ft_ty, ft_sc, 120, 255, 140, 255, g_toast_msg);
    } else {
        draw_text(px + pad_x + 4.0f, ft_ty, ft_sc, 160, 175, 195, 255,
                  "L/R: Tabs | Up/Down: Select | Left/Right/X: Change | O: Close");
    }
}

void overlay_render(float avg_fps, float avg_render_ms, float avg_swap_ms) {
    g_stat_fps = avg_fps;
    g_stat_render_ms = avg_render_ms;
    g_stat_swap_ms = avg_swap_ms;

    bool show_hud = (setting_hudFps > HUD_FPS_OFF);
    bool is_open = atomic_load_explicit(&g_open, memory_order_acquire);
    bool apply_bright = (setting_brightness != 100);
    if (!show_hud && !is_open && !apply_bright) {
        return;
    }

    float sw = (float)settings_get_width();
    float sh = (float)settings_get_height();

    // Save FULL GL state BEFORE overlay_init_gl() so first-frame texture/shader creation
    // cannot leak into the game's active GL state or VBO/attrib bindings!
    GLint prev_prog = 0, prev_vbo = 0, prev_ibo = 0, prev_active = GL_TEXTURE0, prev_tex = 0;
    GLint prev_vp[4] = {0, 0, (GLint)sw, (GLint)sh};
    GLint prev_bsrc_rgb = GL_ONE, prev_bdst_rgb = GL_ZERO, prev_bsrc_a = GL_ONE, prev_bdst_a = GL_ZERO;
    GLboolean prev_blend = glIsEnabled(GL_BLEND);
    GLboolean prev_depth = glIsEnabled(GL_DEPTH_TEST);
    GLboolean prev_cull  = glIsEnabled(GL_CULL_FACE);
    GLboolean prev_sciss = glIsEnabled(GL_SCISSOR_TEST);
    GLboolean prev_dmask = GL_TRUE;
    GLint prev_va_en[3] = {0, 0, 0};
    GLint prev_va_vbo[3] = {0, 0, 0};
    GLint prev_va_size[3] = {0, 0, 0};
    GLint prev_va_type[3] = {0, 0, 0};
    GLint prev_va_norm[3] = {0, 0, 0};
    GLint prev_va_stride[3] = {0, 0, 0};
    void *prev_va_ptr[3] = {NULL, NULL, NULL};

    glGetIntegerv(GL_CURRENT_PROGRAM, &prev_prog);
    glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &prev_vbo);
    glGetIntegerv(GL_ELEMENT_ARRAY_BUFFER_BINDING, &prev_ibo);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_active);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_VIEWPORT, prev_vp);
    glGetIntegerv(GL_BLEND_SRC_RGB, &prev_bsrc_rgb);
    glGetIntegerv(GL_BLEND_DST_RGB, &prev_bdst_rgb);
    glGetIntegerv(GL_BLEND_SRC_ALPHA, &prev_bsrc_a);
    glGetIntegerv(GL_BLEND_DST_ALPHA, &prev_bdst_a);
    glGetBooleanv(GL_DEPTH_WRITEMASK, &prev_dmask);
    for (int i = 0; i < 3; ++i) {
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_ENABLED, &prev_va_en[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &prev_va_vbo[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_SIZE, &prev_va_size[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_TYPE, &prev_va_type[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &prev_va_norm[i]);
        glGetVertexAttribiv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_STRIDE, &prev_va_stride[i]);
        glGetVertexAttribPointerv((GLuint)i, GL_VERTEX_ATTRIB_ARRAY_POINTER, &prev_va_ptr[i]);
    }

    overlay_init_gl();
    if (g_gl_inited) {
        glViewport(0, 0, (GLsizei)sw, (GLsizei)sh);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_CULL_FACE);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_FALSE);
        glEnable(GL_BLEND);

        glUseProgram(g_prog);
        glUniform2f(g_loc_inv_screen, 1.0f / sw, 1.0f / sh);
        glUniform1i(g_loc_tex, 0);
        glBindTexture(GL_TEXTURE_2D, g_tex);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glEnableVertexAttribArray(2);

        // Pass 1: Live Brightness / Gamma fullscreen tint pass (BEFORE HUD & Overlay!)
        if (apply_bright) {
            g_vert_count = 0;
            if (setting_brightness < 100) {
                float alpha = ((float)(100 - setting_brightness) / 100.0f) * 0.72f;
                if (alpha > 0.72f) alpha = 0.72f;
                glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                draw_rect(0.0f, 0.0f, sw, sh, 0, 0, 0, (uint8_t)(alpha * 255.0f));
            } else {
                float alpha = ((float)(setting_brightness - 100) / 100.0f) * 0.45f;
                if (alpha > 0.45f) alpha = 0.45f;
                glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ONE, GL_ONE);
                draw_rect(0.0f, 0.0f, sw, sh, 255, 255, 255, (uint8_t)(alpha * 255.0f));
            }
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(ov_vert_t), &g_verts[0].x);
            glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(ov_vert_t), &g_verts[0].u);
            glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(ov_vert_t), &g_verts[0].r);
            glDrawArrays(GL_TRIANGLES, 0, g_vert_count);
        }

        // Pass 2: Mini-HUD & Overlay menu (always normal alpha blend)
        if (show_hud || is_open) {
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            g_vert_count = 0;

            if (show_hud) {
                if (setting_hudFps == HUD_FPS_AND_BAT || setting_hudFps == HUD_FPS_FULL) {
                    refresh_cached_sys_stats();
                }
                char hud[96];
                int fps_i = (int)(avg_fps + 0.5f);
                if (setting_hudFps == HUD_FPS_ONLY) {
                    snprintf(hud, sizeof(hud), "%d FPS", fps_i);
                } else if (setting_hudFps == HUD_FPS_AND_MS) {
                    snprintf(hud, sizeof(hud), "%d FPS | r=%.1f s=%.1f ms", fps_i, avg_render_ms, avg_swap_ms);
                } else if (setting_hudFps == HUD_FPS_AND_BAT) {
                    snprintf(hud, sizeof(hud), "%d FPS | BAT %d%%", fps_i, g_cached_bat >= 0 ? g_cached_bat : 0);
                } else {
                    snprintf(hud, sizeof(hud), "%d FPS | r=%.1f s=%.1f | RAM %dM | BAT %d%%",
                             fps_i, avg_render_ms, avg_swap_ms,
                             g_cached_ram_mb >= 0 ? g_cached_ram_mb : 0,
                             g_cached_bat >= 0 ? g_cached_bat : 0);
                }

                float h_sc = (sw >= 800.0f) ? 1.25f : 1.0f;
                float step = 8.0f * h_sc;
                float hw = (float)strlen(hud) * step + 12.0f;
                float hh = step + 10.0f;
                float hx = 8.0f;
                float hy = 8.0f;
                if (setting_hudPos == HUD_POS_TOP_RIGHT || setting_hudPos == HUD_POS_BOTTOM_RIGHT) {
                    hx = sw - hw - 8.0f;
                    if (hx < 4.0f) hx = 4.0f;
                }
                if (setting_hudPos == HUD_POS_BOTTOM_LEFT || setting_hudPos == HUD_POS_BOTTOM_RIGHT) {
                    hy = sh - hh - 8.0f;
                    if (hy < 4.0f) hy = 4.0f;
                }
                draw_rect(hx, hy, hw, hh, 10, 14, 22, 180);
                draw_text(hx + 6.0f, hy + 5.0f, h_sc, 255, 220, 64, 255, hud);
            }

            if (is_open) {
                build_overlay_menu(sw, sh);
            }

            if (g_vert_count > 0) {
                glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(ov_vert_t), &g_verts[0].x);
                glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(ov_vert_t), &g_verts[0].u);
                glVertexAttribPointer(2, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(ov_vert_t), &g_verts[0].r);
                glDrawArrays(GL_TRIANGLES, 0, g_vert_count);
            }
        }
    }

    // Restore FULL vertex attribute state (VBO, size, type, normalized, stride, pointer, enable)
    for (int i = 0; i < 3; ++i) {
        glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_va_vbo[i]);
        if (prev_va_size[i] >= 1 && prev_va_size[i] <= 4 && prev_va_type[i] != 0) {
            glVertexAttribPointer((GLuint)i, prev_va_size[i], (GLenum)prev_va_type[i],
                                  (GLboolean)prev_va_norm[i], prev_va_stride[i], prev_va_ptr[i]);
        }
        if (prev_va_en[i]) {
            glEnableVertexAttribArray((GLuint)i);
        } else {
            glDisableVertexAttribArray((GLuint)i);
        }
    }

    glBindBuffer(GL_ARRAY_BUFFER, (GLuint)prev_vbo);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, (GLuint)prev_ibo);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_active);
    glUseProgram((GLuint)prev_prog);
    glBlendFuncSeparate((GLenum)prev_bsrc_rgb, (GLenum)prev_bdst_rgb, (GLenum)prev_bsrc_a, (GLenum)prev_bdst_a);
    glDepthMask(prev_dmask);
    if (!prev_blend) glDisable(GL_BLEND);
    if (prev_depth)  glEnable(GL_DEPTH_TEST);
    if (prev_cull)   glEnable(GL_CULL_FACE);
    if (prev_sciss)  glEnable(GL_SCISSOR_TEST);
    glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
}
