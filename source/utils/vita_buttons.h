/*
 * PS Vita button icon font inspector & procedural atlas replacement.
 * Hooks LoadButtonFont (0x3ffe40) to dump QFont2DButtons glyph metadata (0x531..0x53f)
 * and optionally replace button glyphs with crisp PS Vita icons (RGBA8888).
 */

#ifndef SOLOADER_VITA_BUTTONS_H
#define SOLOADER_VITA_BUTTONS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Called when NuIOS_CreateGLTexFromPlatformInMemory runs inside LoadButtonFont
void vita_buttons_capture_atlas(uint32_t tex_id, int width, int height);

// Called right after LoadButtonFont returns a non-null NuQFnt* pointer
void vita_buttons_on_loaded(void *font_ptr);

// Procedural RGBA8888 icon generator (size x size, antialiased PS Vita glyph)
// kind: 0=Cross, 1=Circle, 2=Square, 3=Triangle, 4=L, 5=R, 6=L2, 7=R2,
//       8=L3, 9=R3, 10=Start, 11=Select, 12=Dpad
void vita_buttons_render_icon(uint32_t *rgba_out, int size, int kind);

#ifdef __cplusplus
}
#endif

#endif // SOLOADER_VITA_BUTTONS_H
