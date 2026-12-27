/*
 * Lightweight native OpenGL ES 2.0 in-game overlay & FPS mini-HUD for PS Vita.
 * Replaces standalone configurator.bin; toggle anytime with L + R + START.
 */

#ifndef SOLOADER_OVERLAY_H
#define SOLOADER_OVERLAY_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Returns true while the overlay menu is open (game input is paused/routed to overlay)
bool overlay_is_open(void);

// Called from poll_pad() (60 Hz) to toggle on L+R+START and navigate menu items
void overlay_handle_input(uint32_t cur_buttons, uint32_t pressed_buttons);

// Called from eglSwapBuffers_soloader() just before vglSwapBuffers(GL_FALSE)
void overlay_render(float avg_fps, float avg_render_ms, float avg_swap_ms);

#ifdef __cplusplus
}
#endif

#endif // SOLOADER_OVERLAY_H
