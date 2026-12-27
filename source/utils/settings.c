/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 * Copyright (C) 2026      lswtcs-vita contributors
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include <stdio.h>
#include <string.h>
#include "settings.h"
#include <psp2/ctrl.h>

#define CONFIG_FILE_PATH DATA_PATH"config.txt"

// Graphics settings
int  setting_resolution;
int  setting_msaa;
int  setting_targetFps;
bool setting_vsync;
bool setting_tripleBuffering;
int  setting_shadows;
bool setting_reflections;
bool setting_bloom;
bool setting_speedBlur;
bool setting_fpsDisplay;
int  setting_anisotropy;
int  setting_textureFilter;
bool setting_mipmaps;
int  setting_cpuClock;
int  setting_brightness;
int  setting_hudFps;
int  setting_hudPos;
bool setting_vitaIcons;
bool setting_debugLogs;
int  setting_overlayCombo;

// Controls & Misc settings
bool setting_openWebBrowser;
bool setting_patchControls;
int  setting_deadzone;
bool setting_frontTouch;
bool setting_rearTouch;
int  setting_language;
bool setting_rightStickInvertX;
bool setting_rightStickInvertY;
int  setting_rightStickSensitivity;
int  setting_rightStickSensX;
int  setting_rightStickSensY;
bool setting_swapSticks;
int  setting_btnMap[SETTING_BTN_MAP_COUNT];
int  setting_rearZone[SETTING_REAR_ZONE_COUNT];

// Default physical Vita buttons for the 12 logical game actions:
// 0=JUMP(A), 1=SPECIAL(B), 2=ACTION(X), 3=TAG(Y),
// 4=L1, 5=R1, 6=L2, 7=R2, 8=L3, 9=R3, 10=START, 11=SELECT
static const int k_default_btn_map[SETTING_BTN_MAP_COUNT] = {
    SCE_CTRL_CROSS,
    SCE_CTRL_CIRCLE,
    SCE_CTRL_SQUARE,
    SCE_CTRL_TRIANGLE,
    SCE_CTRL_L1,
    SCE_CTRL_R1,
    SCE_CTRL_L2,
    SCE_CTRL_R2,
    SCE_CTRL_L3,
    SCE_CTRL_R3,
    SCE_CTRL_START,
    SCE_CTRL_SELECT,
};

// Default rear touchpad zones (TL, TR, BL, BR):
// Values match SCE_CTRL_* flags or 0 = disabled
static const int k_default_rear_zone[SETTING_REAR_ZONE_COUNT] = {
    SCE_CTRL_L2,
    SCE_CTRL_R2,
    SCE_CTRL_L3,
    SCE_CTRL_R3,
};

// Fast boot cache
uint32_t setting_soVerifiedSize;

int settings_get_width(void) {
    switch (setting_resolution) {
        case RES_MEDIUM_720x408: return 720;
        case RES_LOW_640x368:    return 640;
        case RES_NATIVE_960x544:
        default:                 return 960;
    }
}

int settings_get_height(void) {
    switch (setting_resolution) {
        case RES_MEDIUM_720x408: return 408;
        case RES_LOW_640x368:    return 368;
        case RES_NATIVE_960x544:
        default:                 return 544;
    }
}

void settings_reset_controls(void) {
    setting_patchControls         = true;
    setting_deadzone              = 12;
    setting_frontTouch            = true;
    setting_rearTouch             = true;
    setting_rightStickInvertX     = false;
    setting_rightStickInvertY     = false;
    setting_rightStickSensitivity = 100;
    setting_rightStickSensX       = 100;
    setting_rightStickSensY       = 100;
    setting_swapSticks            = false;
    for (int i = 0; i < SETTING_BTN_MAP_COUNT; ++i) {
        setting_btnMap[i] = k_default_btn_map[i];
    }
    for (int i = 0; i < SETTING_REAR_ZONE_COUNT; ++i) {
        setting_rearZone[i] = k_default_rear_zone[i];
    }
}

void settings_reset(void) {
    // Defaults tuned for stable 60 FPS at native 960x544
    setting_resolution            = RES_NATIVE_960x544;
    setting_msaa                  = MSAA_OFF;
    setting_targetFps             = 60;
    setting_vsync                 = true;
    setting_tripleBuffering       = true;
    setting_shadows               = SHADOWS_SIMPLE;
    setting_reflections           = true;
    setting_bloom                 = false;
    setting_speedBlur             = false;
    setting_fpsDisplay            = false;
    setting_anisotropy            = 0;
    setting_textureFilter         = TEXFILTER_DEFAULT;
    setting_mipmaps               = true;
    setting_cpuClock              = 444;
    setting_brightness            = 100;
    setting_hudFps                = HUD_FPS_OFF;
    setting_hudPos                = HUD_POS_TOP_LEFT;
    setting_vitaIcons             = true;
    setting_debugLogs             = false;
    setting_overlayCombo          = OVERLAY_COMBO_LR_START;

    setting_openWebBrowser        = false;
    setting_language              = LANG_ENGLISH;
    settings_reset_controls();

    setting_soVerifiedSize        = 0;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int sanitize_anisotropy(int v) {
    if (v >= 8) return 8;
    if (v >= 4) return 4;
    if (v >= 2) return 2;
    return 0;
}

void settings_load(void) {
    settings_reset();

    char buffer[64];
    unsigned int value = 0;

    FILE *config = fopen(CONFIG_FILE_PATH, "r");
    if (config) {
        bool has_sens_x = false;
        bool has_sens_y = false;
        while (fscanf(config, "%63s %u", buffer, &value) == 2) {
            if      (strcmp("setting_resolution", buffer) == 0)            setting_resolution = clamp_int((int)value, RES_NATIVE_960x544, RES_LOW_640x368);
            else if (strcmp("setting_msaa", buffer) == 0)                  setting_msaa = clamp_int((int)value, MSAA_OFF, MSAA_4X);
            else if (strcmp("setting_targetFps", buffer) == 0)             setting_targetFps = 60; // fixed 60 FPS cap
            else if (strcmp("setting_vsync", buffer) == 0)                 setting_vsync = true; // always hardware V-Sync
            else if (strcmp("setting_tripleBuffering", buffer) == 0)       setting_tripleBuffering = (value != 0);
            else if (strcmp("setting_shadows", buffer) == 0)               setting_shadows = clamp_int((int)value, SHADOWS_OFF, SHADOWS_COMPLEX);
            else if (strcmp("setting_reflections", buffer) == 0)           setting_reflections = (value != 0);
            else if (strcmp("setting_bloom", buffer) == 0)                 setting_bloom = (value != 0);
            else if (strcmp("setting_speedBlur", buffer) == 0)             setting_speedBlur = (value != 0);
            else if (strcmp("setting_fpsDisplay", buffer) == 0)            setting_fpsDisplay = (value != 0);
            else if (strcmp("setting_anisotropy", buffer) == 0)            setting_anisotropy = sanitize_anisotropy((int)value);
            else if (strcmp("setting_textureFilter", buffer) == 0)         setting_textureFilter = clamp_int((int)value, TEXFILTER_DEFAULT, TEXFILTER_NEAREST);
            else if (strcmp("setting_mipmaps", buffer) == 0)               setting_mipmaps = (value != 0);
            else if (strcmp("setting_cpuClock", buffer) == 0)              setting_cpuClock = 444;
            else if (strcmp("setting_brightness", buffer) == 0)            setting_brightness = clamp_int((int)value, 50, 150);
            else if (strcmp("setting_hudFps", buffer) == 0)                setting_hudFps = clamp_int((int)value, HUD_FPS_OFF, HUD_FPS_FULL);
            else if (strcmp("setting_hudPos", buffer) == 0)                setting_hudPos = clamp_int((int)value, HUD_POS_TOP_LEFT, HUD_POS_BOTTOM_RIGHT);
            else if (strcmp("setting_vitaIcons", buffer) == 0)             setting_vitaIcons = (value != 0);
            else if (strcmp("setting_debugLogs", buffer) == 0)             setting_debugLogs = (value != 0);
            else if (strcmp("setting_overlayCombo", buffer) == 0)          setting_overlayCombo = clamp_int((int)value, OVERLAY_COMBO_LR_START, OVERLAY_COMBO_L_SELECT);
            else if (strcmp("setting_openWebBrowser", buffer) == 0)        setting_openWebBrowser = (value != 0);
            else if (strcmp("setting_patchControls", buffer) == 0)         setting_patchControls = (value != 0);
            else if (strcmp("setting_deadzone", buffer) == 0)              setting_deadzone = clamp_int((int)value, 0, 35);
            else if (strcmp("setting_frontTouch", buffer) == 0 || strcmp("frontTouch", buffer) == 0) setting_frontTouch = (value != 0);
            else if (strcmp("setting_rearTouch", buffer) == 0)             setting_rearTouch = (value != 0);
            else if (strcmp("setting_language", buffer) == 0)              setting_language = clamp_int((int)value, LANG_AUTO, LANG_DANISH);
            else if (strcmp("setting_rightStickInvertX", buffer) == 0)     setting_rightStickInvertX = (value != 0);
            else if (strcmp("setting_rightStickInvertY", buffer) == 0)     setting_rightStickInvertY = (value != 0);
            else if (strcmp("setting_rightStickSensitivity", buffer) == 0) setting_rightStickSensitivity = clamp_int((int)value, 50, 200);
            else if (strcmp("setting_rightStickSensX", buffer) == 0)       { setting_rightStickSensX = clamp_int((int)value, 50, 200); has_sens_x = true; }
            else if (strcmp("setting_rightStickSensY", buffer) == 0)       { setting_rightStickSensY = clamp_int((int)value, 50, 200); has_sens_y = true; }
            else if (strcmp("setting_swapSticks", buffer) == 0)            setting_swapSticks = (value != 0);
            else if (strcmp("setting_soVerifiedSize", buffer) == 0)        setting_soVerifiedSize = (uint32_t)value;
            else if (strncmp("setting_btnMap_", buffer, 15) == 0) {
                int idx = -1;
                if (sscanf(buffer + 15, "%d", &idx) == 1 && idx >= 0 && idx < SETTING_BTN_MAP_COUNT) {
                    setting_btnMap[idx] = (int)value;
                }
            } else if (strncmp("setting_rearZone_", buffer, 17) == 0) {
                int idx = -1;
                if (sscanf(buffer + 17, "%d", &idx) == 1 && idx >= 0 && idx < SETTING_REAR_ZONE_COUNT) {
                    setting_rearZone[idx] = (int)value;
                }
            }
        }
        fclose(config);
        setting_targetFps = 60; // fixed 60 FPS cap regardless of old config.txt
        // Backward compatibility with legacy single rightStickSensitivity
        if (!has_sens_x) setting_rightStickSensX = setting_rightStickSensitivity;
        if (!has_sens_y) setting_rightStickSensY = setting_rightStickSensitivity;
    }
}

void settings_save(void) {
    FILE *config = fopen(CONFIG_FILE_PATH, "w+");

    if (config) {
        fprintf(config, "setting_resolution %d\n", setting_resolution);
        fprintf(config, "setting_msaa %d\n", setting_msaa);
        fprintf(config, "setting_targetFps %d\n", setting_targetFps);
        fprintf(config, "setting_vsync %d\n", setting_vsync ? 1 : 0);
        fprintf(config, "setting_tripleBuffering %d\n", setting_tripleBuffering ? 1 : 0);
        fprintf(config, "setting_shadows %d\n", setting_shadows);
        fprintf(config, "setting_reflections %d\n", setting_reflections ? 1 : 0);
        fprintf(config, "setting_bloom %d\n", setting_bloom ? 1 : 0);
        fprintf(config, "setting_speedBlur %d\n", setting_speedBlur ? 1 : 0);
        fprintf(config, "setting_fpsDisplay %d\n", setting_fpsDisplay ? 1 : 0);
        fprintf(config, "setting_anisotropy %d\n", setting_anisotropy);
        fprintf(config, "setting_textureFilter %d\n", setting_textureFilter);
        fprintf(config, "setting_mipmaps %d\n", setting_mipmaps ? 1 : 0);
        fprintf(config, "setting_cpuClock %d\n", setting_cpuClock);
        fprintf(config, "setting_brightness %d\n", setting_brightness);
        fprintf(config, "setting_hudFps %d\n", setting_hudFps);
        fprintf(config, "setting_hudPos %d\n", setting_hudPos);
        fprintf(config, "setting_vitaIcons %d\n", setting_vitaIcons ? 1 : 0);
        fprintf(config, "setting_debugLogs %d\n", setting_debugLogs ? 1 : 0);
        fprintf(config, "setting_overlayCombo %d\n", setting_overlayCombo);
        fprintf(config, "setting_openWebBrowser %d\n", setting_openWebBrowser ? 1 : 0);
        fprintf(config, "setting_patchControls %d\n", setting_patchControls ? 1 : 0);
        fprintf(config, "setting_deadzone %d\n", setting_deadzone);
        fprintf(config, "frontTouch %d\n", setting_frontTouch ? 1 : 0);
        fprintf(config, "setting_rearTouch %d\n", setting_rearTouch ? 1 : 0);
        fprintf(config, "setting_language %d\n", setting_language);
        fprintf(config, "setting_rightStickInvertX %d\n", setting_rightStickInvertX ? 1 : 0);
        fprintf(config, "setting_rightStickInvertY %d\n", setting_rightStickInvertY ? 1 : 0);
        fprintf(config, "setting_rightStickSensitivity %d\n", setting_rightStickSensX);
        fprintf(config, "setting_rightStickSensX %d\n", setting_rightStickSensX);
        fprintf(config, "setting_rightStickSensY %d\n", setting_rightStickSensY);
        fprintf(config, "setting_swapSticks %d\n", setting_swapSticks ? 1 : 0);
        for (int i = 0; i < SETTING_BTN_MAP_COUNT; ++i) {
            fprintf(config, "setting_btnMap_%d %u\n", i, (unsigned int)setting_btnMap[i]);
        }
        for (int i = 0; i < SETTING_REAR_ZONE_COUNT; ++i) {
            fprintf(config, "setting_rearZone_%d %u\n", i, (unsigned int)setting_rearZone[i]);
        }
        fprintf(config, "setting_soVerifiedSize %u\n", (unsigned int)setting_soVerifiedSize);
        fclose(config);
    }
}
