/*
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 * Copyright (C) 2026      lswtcs-vita contributors
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

/**
 * @file  settings.h
 * @brief Loader & graphics settings configurable via in-game overlay (L+R+START) / config.txt.
 */

#ifndef SOLOADER_SETTINGS_H
#define SOLOADER_SETTINGS_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Resolution presets
#define RES_NATIVE_960x544   0
#define RES_MEDIUM_720x408   1
#define RES_LOW_640x368      2

// MSAA presets
#define MSAA_OFF             0
#define MSAA_2X              1
#define MSAA_4X              2

// Shadow quality presets
#define SHADOWS_OFF          0
#define SHADOWS_SIMPLE       1
#define SHADOWS_COMPLEX      2

// Texture filtering presets
#define TEXFILTER_DEFAULT    0
#define TEXFILTER_BILINEAR   1
#define TEXFILTER_TRILINEAR  2
#define TEXFILTER_NEAREST    3

// Language presets (0 = Auto / game default, matches libTTapp.so languages)
#define LANG_AUTO            0
#define LANG_ENGLISH         1
#define LANG_FRENCH          2
#define LANG_GERMAN          3
#define LANG_SPANISH         4
#define LANG_ITALIAN         5
#define LANG_DANISH          6

// Mini-HUD FPS presets (NO system clock!)
#define HUD_FPS_OFF          0
#define HUD_FPS_ONLY         1
#define HUD_FPS_AND_MS       2
#define HUD_FPS_AND_BAT      3
#define HUD_FPS_FULL         4

// Mini-HUD corner positions
#define HUD_POS_TOP_LEFT     0
#define HUD_POS_TOP_RIGHT    1
#define HUD_POS_BOTTOM_LEFT  2
#define HUD_POS_BOTTOM_RIGHT 3

// Overlay toggle shortcut presets
#define OVERLAY_COMBO_LR_START      0 // L+R+START
#define OVERLAY_COMBO_SELECT_START  1 // SELECT+START
#define OVERLAY_COMBO_L_SELECT      2 // L+SELECT

// Number of remappable physical buttons & rear touch zones
#define SETTING_BTN_MAP_COUNT  12
#define SETTING_REAR_ZONE_COUNT 4

// Graphics settings
extern int  setting_resolution;
extern int  setting_msaa;
extern int  setting_targetFps;
extern bool setting_vsync;
extern bool setting_tripleBuffering;
extern int  setting_shadows;
extern bool setting_reflections;
extern bool setting_bloom;
extern bool setting_speedBlur;
extern bool setting_fpsDisplay;
extern int  setting_anisotropy;
extern int  setting_textureFilter;
extern bool setting_mipmaps;
extern int  setting_cpuClock;
extern int  setting_brightness;
extern int  setting_hudFps;
extern int  setting_hudPos;
extern bool setting_vitaIcons;
extern bool setting_debugLogs;
extern int  setting_overlayCombo;

// Controls & Misc settings
extern bool setting_openWebBrowser;
extern bool setting_patchControls;
extern int  setting_deadzone;
extern bool setting_frontTouch;
extern bool setting_rearTouch;
extern int  setting_language;
extern bool setting_rightStickInvertX;
extern bool setting_rightStickInvertY;
extern int  setting_rightStickSensitivity;
extern int  setting_rightStickSensX;
extern int  setting_rightStickSensY;
extern bool setting_swapSticks;
extern int  setting_btnMap[SETTING_BTN_MAP_COUNT];
extern int  setting_rearZone[SETTING_REAR_ZONE_COUNT];

// Fast boot cache (avoids rehashing entire .so on every launch)
extern uint32_t setting_soVerifiedSize;

int settings_get_width(void);
int settings_get_height(void);

void settings_load(void);
void settings_save(void);
void settings_reset(void);
void settings_reset_controls(void);

#ifdef __cplusplus
};
#endif

#endif // SOLOADER_SETTINGS_H
