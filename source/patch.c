/*
 * Copyright (C) 2023 Volodymyr Atamanenko
 * Copyright (C) 2024 Jan Smialkowski
 * Copyright (C) 2026 lswtcs-vita contributors
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

/**
 * @file  patch.c
 * @brief Patching .so internal functions, thread affinities, UI touch outlines,
 *        language-select gamepad routing, loading yield throttle, and graphics globals.
 */

#include <math.h>
#include <psp2/apputil.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <psp2/system_param.h>
#include <vitaGL.h>

#include <sched.h>
#include <stdint.h>
#include <string.h>

#include <kubridge.h>
#include <so_util/so_util.h>

#include "reimpl/keycodes.h"
#include "reimpl/native_window.h"
#include "reimpl/pthr.h"
#include "utils/gamepad.h"
#include "utils/logger.h"
#include "utils/settings.h"
#include "utils/utils.h"
#include "utils/vita_buttons.h"

extern so_module so_mod;

so_hook _ZN15NuInputDevicePS21GetGamePadButtonIndexEiPi_hook;

static uint32_t *g_pad_buttons = NULL;
static uint32_t *g_device_buttons = NULL;
static float *g_pad_axis = NULL;
static int32_t *g_menu_level = NULL;
static int32_t *g_loadperm_lang_select = NULL;
static int32_t *g_config_set_language = NULL;
static int32_t *g_language_index = NULL;
static int32_t *g_language_selected = NULL;
static void (*g_text_set_language_fn)(int) = NULL;
static void (*g_nu_language_set_fn)(int) = NULL;
static void (**g_text_game_set_lang_fn)(int) = NULL;

static int resolve_effective_language(void) {
    if (setting_language > LANG_AUTO) {
        return setting_language;
    }
    int sys_lang = -1;
    if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &sys_lang) >= 0) {
        switch (sys_lang) {
            case SCE_SYSTEM_PARAM_LANG_FRENCH:  return LANG_FRENCH;
            case SCE_SYSTEM_PARAM_LANG_GERMAN:  return LANG_GERMAN;
            case SCE_SYSTEM_PARAM_LANG_SPANISH: return LANG_SPANISH;
            case SCE_SYSTEM_PARAM_LANG_ITALIAN: return LANG_ITALIAN;
            case SCE_SYSTEM_PARAM_LANG_DANISH:  return LANG_DANISH;
            default:                            return LANG_ENGLISH;
        }
    }
    return LANG_ENGLISH;
}

static int NuLanguageConsoleSelectable_soloader(bool *out) {
    (void)out;
    return 0;
}

static void apply_configured_language(void) {
    if (g_loadperm_lang_select) {
        *g_loadperm_lang_select = 0;
    }

    // Engine language IDs match LANGUAGEDATA:
    // 1=EN, 2=FR, 3=DE, 4=ES, 5=IT, 6=DA (verified in libTTapp.so)
    int lang_id = resolve_effective_language();
    if (g_config_set_language) {
        *g_config_set_language = lang_id;
    }
    if (g_language_index) {
        *g_language_index = lang_id;
    }
    if (g_language_selected) {
        *g_language_selected = 1;
    }
    if (g_nu_language_set_fn) {
        g_nu_language_set_fn(lang_id);
    }
    if (g_text_game_set_lang_fn && *g_text_game_set_lang_fn) {
        (*g_text_game_set_lang_fn)(lang_id);
    }
}

static void Text_SetLanguage_soloader(int lang) {
    if (g_loadperm_lang_select) {
        *g_loadperm_lang_select = 0;
    }
    if (setting_language > LANG_AUTO) {
        lang = setting_language;
    } else if (lang <= 0) {
        lang = resolve_effective_language();
    }
    if (lang <= 0) {
        lang = LANG_ENGLISH;
    }
    if (g_config_set_language) {
        *g_config_set_language = lang;
    }
    if (g_language_index) {
        *g_language_index = lang;
    }
    if (g_language_selected) {
        *g_language_selected = 1;
    }
    if (g_nu_language_set_fn) {
        g_nu_language_set_fn(lang);
    }
    if (g_text_game_set_lang_fn && *g_text_game_set_lang_fn) {
        (*g_text_game_set_lang_fn)(lang);
    }
}

/// NuInputDevicePS::GetGamePadButtonIndex(int, int*)
/// Note: *is_pad_button = 1 writes to m_padButtons, 0 writes to m_deviceButtons (e.g. Android BACK).
unsigned int _ZN15NuInputDevicePS21GetGamePadButtonIndexEiPi_soloader(int android_code, int *is_pad_button) {
    *is_pad_button = 1;

    switch (android_code) {
        case AKEYCODE_HOME:
        case AKEYCODE_BUTTON_START:
            return GAMEPAD_START;
        case AKEYCODE_BACK:
            *is_pad_button = 0;
            return 0x80000000u; // Android Back / Cancel in menus
        case AKEYCODE_BUTTON_SELECT:
            return GAMEPAD_SELECT;
        case AKEYCODE_DPAD_UP:
            return GAMEPAD_DUP;
        case AKEYCODE_DPAD_DOWN:
            return GAMEPAD_DDOWN;
        case AKEYCODE_DPAD_LEFT:
            return GAMEPAD_DLEFT;
        case AKEYCODE_DPAD_RIGHT:
            return GAMEPAD_DRIGHT;
        case AKEYCODE_BUTTON_A:
            return GAMEPAD_JUMP;
        case AKEYCODE_BUTTON_B:
            return GAMEPAD_SPECIAL;
        case AKEYCODE_BUTTON_X:
            return GAMEPAD_ACTION;
        case AKEYCODE_BUTTON_Y:
            return GAMEPAD_TAG;
        case AKEYCODE_BUTTON_L1:
            return GAMEPAD_L1;
        case AKEYCODE_BUTTON_R1:
            return GAMEPAD_R1;
        case AKEYCODE_BUTTON_L2:
            return GAMEPAD_L2;
        case AKEYCODE_BUTTON_R2:
            return GAMEPAD_R2;
        case AKEYCODE_BUTTON_THUMBL:
            return GAMEPAD_L3;
        case AKEYCODE_BUTTON_THUMBR:
            return GAMEPAD_R3;
        default:
            *is_pad_button = 0;
            return 0;
    }
}

/// Always report physical Vita controller as connected from frame 0 (including first-run Language Select).
static int Controller_IsConnected_soloader(void) {
    return 1;
}

/// Mirror gamepad buttons onto Device 0 while ANY menu is open (GameMenuLevel > 0) so
/// menus that read GamePad[0] (notably first-run Language Select in LoadPerm) respond
/// immediately to D-Pad, Cross, Circle, Start, and Select without spawning Player 2 in-game.
static void ReadButtonsPS_soloader(uint32_t device_idx, uint32_t *out) {
    if (!out) return;
    *out = 0;
    if (device_idx == 1) {
        if (g_pad_buttons) *out = *g_pad_buttons;
    } else if (device_idx == 0) {
        uint32_t v = g_device_buttons ? *g_device_buttons : 0;
        if (g_menu_level && *g_menu_level > 0 && g_pad_buttons) {
            v |= *g_pad_buttons;
        } else if (setting_debugLogs && g_pad_buttons && *g_pad_buttons != 0) {
            static uint64_t last_log_us = 0;
            uint64_t now = sceKernelGetProcessTimeWide();
            if (now - last_log_us >= 1000000ULL) {
                last_log_us = now;
                sceClibPrintf("[pad_dbg] dev0 read while menu_level=%d pad=0x%08x\n",
                              g_menu_level ? *g_menu_level : -1, *g_pad_buttons);
            }
        }
        *out = v;
    }
}

static inline float clamp_unit(float v) {
    if (v < -1.0f) return -1.0f;
    if (v > 1.0f) return 1.0f;
    return v;
}

/// Mirror analog stick + hat axes onto Device 0 while menus are active (matches ReadAnalogValuesPS layout).
static void ReadAnalogValuesPS_soloader(uint32_t device_idx, float *out) {
    if (!out) return;
    int mirror_menu = (device_idx == 0 && g_menu_level && *g_menu_level > 0);
    if (device_idx != 1 && !mirror_menu) {
        return;
    }
    memset(out, 0, 12 * sizeof(float));
    if (!g_pad_axis) return;

    out[6]  = g_pad_axis[4]; // L2 analog
    out[7]  = g_pad_axis[5]; // R2 analog
    out[8]  = clamp_unit(g_pad_axis[0] + g_pad_axis[6]); // lX + hatX
    out[9]  = clamp_unit(g_pad_axis[1] + g_pad_axis[7]); // lY + hatY
    out[10] = clamp_unit(g_pad_axis[2]); // rX
    out[11] = clamp_unit(g_pad_axis[3]); // rY
}

/// Throttle overly frequent sched_yield() calls inside NuIOS_CreateGLTexFromPlatfomSpecificFile
/// to speed up level & texture loading while keeping the loading screen responsive.
static void NuIOS_YieldThread_soloader(void) {
    static _Thread_local uint32_t yield_cnt = 0;
    if ((++yield_cnt & 31u) == 0) {
        sched_yield();
    }
}

static so_hook g_bloom_hook;
typedef void (*bloom_fn_t)(int);

static void NuPostEffectBloom_soloader(int enable) {
    if (!setting_bloom) {
        return;
    }
    SO_CONTINUE_VOID_TYPED(bloom_fn_t, g_bloom_hook, enable);
}

static _Thread_local int g_in_load_btn_font = 0;
static so_hook g_create_tex_mem_hook;
typedef GLuint (*create_tex_mem_fn_t)(void *data, int *w, int *h, bool flag);

static GLuint NuIOS_CreateGLTexFromPlatformInMemory_soloader(void *data, int *w, int *h, bool flag) {
    GLuint tex_id = SO_CONTINUE_TYPED(create_tex_mem_fn_t, GLuint, g_create_tex_mem_hook, data, w, h, flag);
    if (g_in_load_btn_font && tex_id != 0 && w && h) {
        vita_buttons_capture_atlas((uint32_t)tex_id, *w, *h);
    }
    return tex_id;
}

static so_hook g_load_btn_font_hook;
typedef void *(*load_btn_font_fn_t)(void *a0, int a1, int a2, int a3, int a4);

static void *LoadButtonFont_soloader(void *a0, int a1, int a2, int a3, int a4) {
    g_in_load_btn_font = 1;
    void *font = SO_CONTINUE_TYPED(load_btn_font_fn_t, void *, g_load_btn_font_hook, a0, a1, a2, a3, a4);
    g_in_load_btn_font = 0;
    if (font) {
        vita_buttons_on_loaded(font);
    }
    return font;
}

void so_patch(void) {
    // Register thread CPU affinities & priorities via pthread_create trampoline instead of
    // self-modifying SO_CONTINUE hooks (fixes race conditions & pins ALL NuThreads).
    void *android_main_fn = (void *)so_symbol(&so_mod, "_Z11AndroidMainPv");
    void *render_thread_fn = (void *)so_symbol(&so_mod, "_Z17renderThread_mainPv");
    void *nu_thread_fn = (void *)so_symbol(&so_mod, "_ZN8NuThread10ThreadMainEPv");
    void *sound_clock_fn = (void *)so_symbol(&so_mod, "_ZN14NuSoundAndroid25AndroidNuSoundClockThreadEPv");

    pthr_register_thread_affinity(android_main_fn, SCE_KERNEL_CPU_MASK_USER_0);
    pthr_register_thread_affinity(render_thread_fn, SCE_KERNEL_CPU_MASK_USER_1);
    pthr_register_thread_affinity(nu_thread_fn, SCE_KERNEL_CPU_MASK_USER_2);
    // Keep audio clock thread at higher priority (80) on Core 2 so bgProcInit I/O never stalls streams
    pthr_register_thread_rule(sound_clock_fn, SCE_KERNEL_CPU_MASK_USER_2, 80);

    // Cache engine input/menu/language globals for fast lock-free hooks
    g_pad_buttons          = (uint32_t *)so_symbol(&so_mod, "_ZN15NuInputDevicePS12m_padButtonsE");
    g_device_buttons       = (uint32_t *)so_symbol(&so_mod, "_ZN15NuInputDevicePS15m_deviceButtonsE");
    g_pad_axis             = (float *)so_symbol(&so_mod, "_ZN15NuInputDevicePS13m_gamePadAxisE");
    g_menu_level           = (int32_t *)so_symbol(&so_mod, "GameMenuLevel");
    g_loadperm_lang_select = (int32_t *)so_symbol(&so_mod, "LoadPerm_LanguageSelect");
    g_config_set_language  = (int32_t *)so_symbol(&so_mod, "config_setlanguage");
    g_language_index       = (int32_t *)so_symbol(&so_mod, "g_languageIndex");
    g_language_selected    = (int32_t *)so_symbol(&so_mod, "language_selected");
    g_text_set_language_fn = (void (*)(int))so_symbol(&so_mod, "_Z16Text_SetLanguagei");
    g_nu_language_set_fn   = (void (*)(int))so_symbol(&so_mod, "NuLanguageSet");
    g_text_game_set_lang_fn = (void (**)(int))so_symbol(&so_mod, "Text_GameSetLanguageFn");

    // Permanently disable the boot Language Select screen (language is configured via Overlay / config.txt)
    uintptr_t lang_sel_fn = so_symbol(&so_mod, "_Z27NuLanguageConsoleSelectablePb");
    if (lang_sel_fn) {
        hook_addr(lang_sel_fn, (uintptr_t)&NuLanguageConsoleSelectable_soloader);
    }
    if (g_text_set_language_fn) {
        hook_addr((uintptr_t)g_text_set_language_fn, (uintptr_t)&Text_SetLanguage_soloader);
        l_info("Permanently hooked Text_SetLanguage & disabled NuLanguageConsoleSelectable (boot lang=%d).", setting_language);
    }

    if (setting_patchControls == true) {
        _ZN15NuInputDevicePS21GetGamePadButtonIndexEiPi_hook = hook_addr(
            (uintptr_t) so_symbol(&so_mod, "_ZN15NuInputDevicePS21GetGamePadButtonIndexEiPi"),
            (uintptr_t) &_ZN15NuInputDevicePS21GetGamePadButtonIndexEiPi_soloader);
    }

    // Ensure Vita gamepad is always detected from frame 0 and works in first-run Language Select
    uintptr_t ctrl_conn_fn = so_symbol(&so_mod, "Controller_IsConnected");
    if (ctrl_conn_fn) {
        hook_addr(ctrl_conn_fn, (uintptr_t)&Controller_IsConnected_soloader);
    }
    uintptr_t read_btns_fn = so_symbol(&so_mod, "_ZN15NuInputDevicePS13ReadButtonsPSEjPj");
    if (read_btns_fn) {
        hook_addr(read_btns_fn, (uintptr_t)&ReadButtonsPS_soloader);
    }
    uintptr_t read_analog_fn = so_symbol(&so_mod, "_ZN15NuInputDevicePS18ReadAnalogValuesPSEjPf");
    if (read_analog_fn) {
        hook_addr(read_analog_fn, (uintptr_t)&ReadAnalogValuesPS_soloader);
    }

    // Remove rectangular touch-hitbox outline around menu text (SmartTextEx + 0x81c: beq -> b 0x3f36fc)
    // Preserves real standalone dialog boxes while stripping the mobile touch rectangle around menu labels.
    uintptr_t smart_text_fn = so_symbol(&so_mod, "SmartTextEx");
    if (smart_text_fn) {
        uintptr_t branch_addr = smart_text_fn + 0x81c;
        uint32_t orig_insn = *(volatile uint32_t *)branch_addr;
        if (orig_insn == 0x0a00009eu) { // beq 0x3f36fc
            uint32_t patched_insn = 0xea00009eu; // b 0x3f36fc (skip DrawMessageBoxRGBA)
            kuKernelCpuUnrestrictedMemcpy((void *)branch_addr, &patched_insn, sizeof(patched_insn));
            l_success("Patched SmartTextEx to remove touch-outline boxes around menu text.");
        } else {
            l_warn("SmartTextEx+0x81c unexpected opcode 0x%08x (skipped box patch).", orig_insn);
        }
    }

    // Throttle loading thread yield spam for faster level & texture loads
    uintptr_t yield_fn = so_symbol(&so_mod, "NuIOS_YieldThread");
    if (yield_fn) {
        hook_addr(yield_fn, (uintptr_t)&NuIOS_YieldThread_soloader);
    }

    // Fix right analog stick left/up camera rotation in MoveGameCamera:
    // Two vcvt.u32.f32 s0, s0 (0xeebc0ac0) convert signed lookRotX/lookRotY floats as unsigned,
    // saturating negative deflections (left/up) to 0 on ARMv7 VFP. Change to vcvt.s32.f32 (0xeebd0ac0).
    uintptr_t move_cam_fn = so_symbol(&so_mod, "_Z14MoveGameCameraP12GAMECAMERA_s");
    if (move_cam_fn) {
        const uint32_t cam_offsets[2] = { 0x3954u, 0x3970u };
        for (int k = 0; k < 2; ++k) {
            uintptr_t patch_addr = move_cam_fn + cam_offsets[k];
            uint32_t orig_insn = *(volatile uint32_t *)patch_addr;
            if (orig_insn == 0xeebc0ac0u) { // vcvt.u32.f32 s0, s0
                uint32_t patched_insn = 0xeebd0ac0u; // vcvt.s32.f32 s0, s0
                kuKernelCpuUnrestrictedMemcpy((void *)patch_addr, &patched_insn, sizeof(patched_insn));
                kuKernelFlushCaches((void *)patch_addr, sizeof(uint32_t));
                l_success("Patched MoveGameCamera+0x%x (0x%08x -> 0x%08x) for signed right-stick rotation.",
                          cam_offsets[k], orig_insn, patched_insn);
            } else {
                l_warn("MoveGameCamera+0x%x unexpected opcode 0x%08x (skipped right-stick patch).",
                       cam_offsets[k], orig_insn);
            }
        }
    } else {
        l_warn("Symbol _Z14MoveGameCameraP12GAMECAMERA_s not found (skipped right-stick patch).");
    }

    // Permanent, live-toggleable hook for bloom post-processing (uses SO_CONTINUE_VOID_TYPED)
    uintptr_t bloom_fn = so_symbol(&so_mod, "NuPostEffectBloom");
    if (bloom_fn) {
        g_bloom_hook = hook_addr(bloom_fn, (uintptr_t)&NuPostEffectBloom_soloader);
    }

    // Hook NuIOS_CreateGLTexFromPlatformInMemory + LoadButtonFont to capture & swap QFont2DButtons atlas
    uintptr_t create_tex_mem_fn = so_symbol(&so_mod, "_Z37NuIOS_CreateGLTexFromPlatformInMemoryPvPiS0_b");
    if (create_tex_mem_fn) {
        g_create_tex_mem_hook = hook_addr(create_tex_mem_fn, (uintptr_t)&NuIOS_CreateGLTexFromPlatformInMemory_soloader);
    }
    uintptr_t load_btn_fn = so_symbol(&so_mod, "LoadButtonFont");
    if (load_btn_fn) {
        g_load_btn_font_hook = hook_addr(load_btn_fn, (uintptr_t)&LoadButtonFont_soloader);
    }
}

extern uint32_t vsync_interval;

static void apply_fps_cap(void) {
    int32_t *nuapi_max_fps = (int32_t *)so_symbol(&so_mod, "nuapi_max_fps");
    if (nuapi_max_fps) {
        *nuapi_max_fps = 0;
    }
    uint8_t *g_nuapi = (uint8_t *)so_symbol(&so_mod, "nuapi");
    if (g_nuapi) {
        *(int32_t *)(g_nuapi + 0x44) = 0;
    }
    vsync_interval = 1u;
    vglWaitVblankStart(GL_TRUE);
}

void patch_apply_live_settings(void) {
    apply_fps_cap();

    int32_t *fps_display = (int32_t *)so_symbol(&so_mod, "FPSDISPLAY");
    if (fps_display) {
        *fps_display = setting_fpsDisplay ? 1 : 0;
    }

    int32_t *char_shadows = (int32_t *)so_symbol(&so_mod, "CHARSHADOWS_ON");
    int32_t *complex_shadows = (int32_t *)so_symbol(&so_mod, "COMPLEXSHADOWS");
    int32_t *hide_shadows = (int32_t *)so_symbol(&so_mod, "hideShadows");
    if (char_shadows && complex_shadows && hide_shadows) {
        if (setting_shadows == SHADOWS_OFF) {
            *char_shadows = 0;
            *complex_shadows = 0;
            *hide_shadows = 1;
        } else if (setting_shadows == SHADOWS_SIMPLE) {
            *char_shadows = 1;
            *complex_shadows = 0;
            *hide_shadows = 0;
        } else {
            *char_shadows = 1;
            *complex_shadows = 1;
            *hide_shadows = 0;
        }
    }

    uint8_t *reflections_on = (uint8_t *)so_symbol(&so_mod, "Reflections_On");
    if (reflections_on) {
        *reflections_on = setting_reflections ? 1 : 0;
    }

    int32_t *speedblur = (int32_t *)so_symbol(&so_mod, "speedblur_enabled");
    if (speedblur) {
        *speedblur = setting_speedBlur ? 1 : 0;
    }

    apply_configured_language();
}

void so_apply_graphics_settings(void) {
    // Assert gamepad connected immediately before AndroidMain/LoadPerm runs
    uint8_t *gp_conn = (uint8_t *)so_symbol(&so_mod, "_ZN15NuInputDevicePS18m_gamepadConnectedE");
    if (gp_conn) {
        *gp_conn = 1;
    }

    apply_fps_cap();

    apply_configured_language();

    int32_t *fps_display = (int32_t *)so_symbol(&so_mod, "FPSDISPLAY");
    if (fps_display) {
        *fps_display = setting_fpsDisplay ? 1 : 0;
    }

    int32_t *char_shadows = (int32_t *)so_symbol(&so_mod, "CHARSHADOWS_ON");
    int32_t *complex_shadows = (int32_t *)so_symbol(&so_mod, "COMPLEXSHADOWS");
    int32_t *hide_shadows = (int32_t *)so_symbol(&so_mod, "hideShadows");
    if (char_shadows && complex_shadows && hide_shadows) {
        if (setting_shadows == SHADOWS_OFF) {
            *char_shadows = 0;
            *complex_shadows = 0;
            *hide_shadows = 1;
        } else if (setting_shadows == SHADOWS_SIMPLE) {
            *char_shadows = 1;
            *complex_shadows = 0;
            *hide_shadows = 0;
        } else {
            *char_shadows = 1;
            *complex_shadows = 1;
            *hide_shadows = 0;
        }
    }

    uint8_t *reflections_on = (uint8_t *)so_symbol(&so_mod, "Reflections_On");
    if (reflections_on) {
        *reflections_on = setting_reflections ? 1 : 0;
    }

    int32_t *speedblur = (int32_t *)so_symbol(&so_mod, "speedblur_enabled");
    if (speedblur) {
        *speedblur = setting_speedBlur ? 1 : 0;
    }

    l_info("Applied graphics settings: %dx%d, MSAA=%d, FPS=%d, Shadows=%d, Reflections=%d, Bloom=%d, SpeedBlur=%d",
           settings_get_width(), settings_get_height(), setting_msaa, setting_targetFps,
           setting_shadows, setting_reflections ? 1 : 0, setting_bloom ? 1 : 0, setting_speedBlur ? 1 : 0);
}
