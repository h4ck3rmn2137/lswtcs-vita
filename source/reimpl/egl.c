/*
 * Copyright (C) 2022-2024 Volodymyr Atamanenko
 * Copyright (C) 2024      Jan Smialkowski
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/egl.h"

#include "utils/glutil.h"
#include "utils/logger.h"
#include "utils/overlay.h"
#include "utils/settings.h"

#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

extern _Thread_local _egl_context* current_context;
bool g_vgl_initialized = false;

static char g_egl_dummy_config[] = "conf";

EGLBoolean eglInitialize_soloader(EGLDisplay dpy, EGLint *major, EGLint *minor) {
    l_debug("eglInitialize(0x%x)", (int)dpy);

    if (!g_vgl_initialized) {
        int width = settings_get_width();
        int height = settings_get_height();

        SceGxmMultisampleMode msaa = SCE_GXM_MULTISAMPLE_NONE;
        if (setting_msaa == MSAA_2X) {
            msaa = SCE_GXM_MULTISAMPLE_2X;
        } else if (setting_msaa == MSAA_4X) {
            msaa = SCE_GXM_MULTISAMPLE_4X;
        }

        // Use full SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE (16 MB) to prevent
        // partial renders (tile flushes / depth loss / visual artifacts) in
        // brick-heavy scenes, and explicitly match VitaSDK/VitaGX ring buffers.
        vglSetParamBufferSize(SCE_GXM_DEFAULT_PARAMETER_BUFFER_SIZE);
        vglSetVDMBufferSize(SCE_GXM_DEFAULT_VDM_RING_BUFFER_SIZE);
        vglSetVertexBufferSize(SCE_GXM_DEFAULT_VERTEX_RING_BUFFER_SIZE);
        vglSetFragmentBufferSize(SCE_GXM_DEFAULT_FRAGMENT_RING_BUFFER_SIZE);
        vglSetUSSEBufferSize(SCE_GXM_DEFAULT_FRAGMENT_USSE_RING_BUFFER_SIZE);
        vglUseTripleBuffering(setting_tripleBuffering ? GL_TRUE : GL_FALSE);
        vglWaitVblankStart(setting_vsync ? GL_TRUE : GL_FALSE);
        // Enable maximum runtime Cg->GXP compiler optimizations (fastmath + fastprecision + fastint)
        vglSetupRuntimeShaderCompiler(SHARK_OPT_FAST, SHARK_ENABLE, SHARK_ENABLE, SHARK_ENABLE);

        // Leave 24 MB system RAM threshold for 16 MB PB + FIOS2 cache + SceShaccCg
        vglInitWithCustomThreshold(0, width, height, 24 * 1024 * 1024, 0, 0, 0, msaa);
        // When vitaGL is built with SAFE_ETC1=1, GL_NICEST enables recompress_non_native=GL_TRUE
        // so ETC1 textures are converted to native SGX543 UBC1/DXT1 (same 4bpp VRAM footprint).
        glHint(GL_TEXTURE_COMPRESSION_HINT, GL_NICEST);
        g_vgl_initialized = true;
#ifdef ENABLE_GPU_SELFTEST
        gl_run_pipeline_selftest();
#endif
    }

    if (major) *major = 2;
    if (minor) *minor = 2;

    return EGL_TRUE;
}

EGLBoolean eglQueryContext_soloader(EGLDisplay dpy, EGLContext ctx, EGLint attribute,
                           EGLint *value) {
    EGLBoolean ret = EGL_TRUE;
    switch (attribute) {
        case EGL_CONFIG_ID:
            *value = 0;
            break;
        case EGL_CONTEXT_CLIENT_TYPE:
            *value = EGL_OPENGL_ES_API;
            break;
        case EGL_CONTEXT_CLIENT_VERSION:
            *value = 2;
            break;
        case EGL_RENDER_BUFFER:
            *value = EGL_BACK_BUFFER;
            break;
        default:
            l_error("eglQueryContext / EGL_BAD_ATTRIBUTE: 0x%x", attribute);
            ret = EGL_FALSE;
            break;
    }

    return ret;
}


EGLBoolean eglQuerySurface_soloader(EGLDisplay dpy, EGLSurface eglSurface,
                           EGLint attribute, EGLint *value) {
    EGLBoolean ret = EGL_TRUE;
    switch (attribute) {
        case EGL_CONFIG_ID:
            *value = 0;
            break;
        case EGL_WIDTH:
            *value = settings_get_width();
            break;
        case EGL_HEIGHT:
            *value = settings_get_height();
            break;
        case EGL_TEXTURE_FORMAT:
            *value = EGL_TEXTURE_RGBA;
            break;
        case EGL_TEXTURE_TARGET:
            *value = EGL_TEXTURE_2D;
            break;
        case EGL_SWAP_BEHAVIOR:
            *value = EGL_BUFFER_PRESERVED;
            break;
        case EGL_LARGEST_PBUFFER:
        case EGL_MIPMAP_TEXTURE:
            *value = EGL_FALSE;
            break;
        case EGL_MIPMAP_LEVEL:
            *value = 0;
            break;
        case EGL_MULTISAMPLE_RESOLVE:
            // ignored when creating the surface, return default
            *value = EGL_MULTISAMPLE_RESOLVE_DEFAULT;
            break;
        case EGL_HORIZONTAL_RESOLUTION:
        case EGL_VERTICAL_RESOLUTION:
            *value = 220 * EGL_DISPLAY_SCALING; // VITA DPI is 220
            break;
        case EGL_PIXEL_ASPECT_RATIO:
            // Avoid integer truncation (960 / 544 == 1)
            *value = (settings_get_width() * EGL_DISPLAY_SCALING) / settings_get_height();
            break;
        case EGL_RENDER_BUFFER:
            *value = EGL_BACK_BUFFER;
            break;
        case EGL_VG_COLORSPACE:
            // ignored when creating the surface, return default
            *value = EGL_VG_COLORSPACE_sRGB;
            break;
        case EGL_VG_ALPHA_FORMAT:
            // ignored when creating the surface, return default
            *value = EGL_VG_ALPHA_FORMAT_NONPRE;
            break;
        case EGL_TIMESTAMPS_ANDROID:
            *value = EGL_FALSE;
            break;
        default:
            l_error("eglQuerySurface / EGL_BAD_ATTRIBUTE: 0x%x", attribute);
            ret = EGL_FALSE;
            break;
    }

    return ret;
}


EGLBoolean eglGetConfigAttrib_soloader(EGLDisplay display, EGLConfig config,
                              EGLint attribute, EGLint * value) {
    switch (attribute) {
        case EGL_ALPHA_SIZE: {
            *value = 8;
            break;
        }
        case EGL_ALPHA_MASK_SIZE: {
            *value = 8;
            break;
        }
        case EGL_BIND_TO_TEXTURE_RGB: {
            *value = EGL_TRUE;
            break;
        }
        case EGL_BIND_TO_TEXTURE_RGBA: {
            *value = EGL_TRUE;
            break;
        }
        case EGL_BLUE_SIZE: {
            *value = 8;
            break;
        }
        case EGL_BUFFER_SIZE: {
            *value = 32;
            break;
        }
        case EGL_COLOR_BUFFER_TYPE: {
            *value = EGL_RGB_BUFFER;
            break;
        }
        case EGL_CONFIG_CAVEAT: {
            *value = EGL_NONE;
            break;
        }
        case EGL_CONFIG_ID: {
            *value = 0;
            break;
        }
        case EGL_CONFORMANT: {
            *value = 0;
            break;
        }
        case EGL_DEPTH_SIZE: {
            *value = 24;
            break;
        }
        case EGL_GREEN_SIZE: {
            *value = 8;
            break;
        }
        case EGL_LEVEL: {
            *value = 0;
            break;
        }
        case EGL_LUMINANCE_SIZE: {
            *value = 0;
            break;
        }
        case EGL_MAX_PBUFFER_WIDTH: {
            *value = 0;
            break;
        }
        case EGL_MAX_PBUFFER_HEIGHT: {
            *value = 0;
            break;
        }
        case EGL_MAX_PBUFFER_PIXELS: {
            *value = 0;
            break;
        }
        case EGL_MAX_SWAP_INTERVAL: {
            *value = 0;
            break;
        }
        case EGL_MIN_SWAP_INTERVAL: {
            *value = 0;
            break;
        }
        case EGL_NATIVE_RENDERABLE: {
            *value = 0;
            break;
        }
        case EGL_NATIVE_VISUAL_ID: {
            *value = 0;
            break;
        }
        case EGL_NATIVE_VISUAL_TYPE: {
            *value = 0;
            break;
        }
        case EGL_RED_SIZE: {
            *value = 8;
            break;
        }
        case EGL_RENDERABLE_TYPE: {
            *value = EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT | EGL_OPENGL_BIT;
            break;
        }
        case EGL_SAMPLE_BUFFERS: {
            *value = 0;
            break;
        }
        case EGL_SAMPLES: {
            *value = 0;
            break;
        }
        case EGL_STENCIL_SIZE: {
            *value = 8;
            break;
        }
        case EGL_SURFACE_TYPE: {
            *value = 0 | EGL_WINDOW_BIT;
            break;
        }
        case EGL_TRANSPARENT_TYPE: {
            *value = 0;
            break;
        }
        case EGL_TRANSPARENT_RED_VALUE: {
            *value = 0;
            break;
        }
        case EGL_TRANSPARENT_GREEN_VALUE: {
            *value = 0;
            break;
        }
        case EGL_TRANSPARENT_BLUE_VALUE: {
            *value = 0;
            break;
        }
        default:
            l_error("eglGetConfigAttrib / EGL_BAD_ATTRIBUTE: 0x%x", attribute);
            return EGL_FALSE;
    }
    return EGL_TRUE;
}

EGLBoolean eglChooseConfig_soloader(EGLDisplay dpy, const EGLint *attrib_list,
                           EGLConfig *configs, EGLint config_size,
                           EGLint *num_config) {
    if (!num_config) {
        return EGL_FALSE;
    }

    if (!configs || config_size <= 0) {
        *num_config = 1;
        return EGL_TRUE;
    }

    *configs = g_egl_dummy_config;
    *num_config = 1;

    return EGL_TRUE;
}

EGLContext eglCreateContext_soloader(EGLDisplay dpy, EGLConfig config,
                            EGLContext share_context,
                            const EGLint *attrib_list) {
    _egl_context *context = calloc(1, sizeof(_egl_context));
    if (context) {
        context->program = UINT32_MAX;
    }
    return context;
}

EGLSurface eglCreatePbufferSurface_soloader(EGLDisplay dpy, EGLConfig config,
                                   const EGLint *attrib_list) {
    // Just something that is a valid pointer which can be freed later
    return strdup("pbuffer");
}

EGLSurface eglCreateWindowSurface_soloader(EGLDisplay dpy, EGLConfig config,
                                  void * win, const EGLint *attrib_list) {
    // Just something that is a valid pointer which can be freed later
    return strdup("window");
}

EGLBoolean eglMakeCurrent_soloader(EGLDisplay dpy, EGLSurface draw, EGLSurface read,
                          EGLContext ctx) {
    _egl_context *context = ctx;

    if (context == NULL) {
        current_context = NULL;
        return EGL_TRUE;
    }

    if (draw == NULL || read == NULL) {
        return EGL_FALSE;
    }

    context->is_pbuffer = ((char *) draw)[0] == 'p' ? EGL_TRUE : EGL_FALSE;
    current_context = context;

    return EGL_TRUE;
}

EGLBoolean eglDestroyContext_soloader (EGLDisplay dpy, EGLContext ctx) {
    if (ctx) free(ctx);
    return EGL_TRUE;
}

EGLBoolean eglDestroySurface_soloader (EGLDisplay dpy, EGLSurface surface) {
    if (surface) free(surface);
    return EGL_TRUE;
}

EGLBoolean eglTerminate_soloader(EGLDisplay dpy) {
    // TODO: Maybe keep track of contexts and free
    return EGL_TRUE;
}

EGLContext eglGetCurrentContext_soloader (void) {
    return current_context;
}

char const * eglQueryString_soloader(EGLDisplay display, EGLint name) {
    switch (name) {
    case EGL_CLIENT_APIS:
        return "OpenGL OpenGL_ES";
    case EGL_VENDOR:
        return "Rinnegatamante";
    case EGL_VERSION:
        return "2.2 VitaGL";
    case EGL_EXTENSIONS:
        return "EGL_KHR_image "
               "EGL_KHR_image_base "
               "EGL_KHR_image_pixmap "
               "EGL_KHR_gl_texture_2D_image "
               "EGL_KHR_gl_texture_cubemap_image "
               "EGL_KHR_gl_renderbuffer_image "
               "EGL_KHR_fence_sync "
               "EGL_NV_system_time "
               "EGL_ANDROID_image_native_buffer ";
    default:
        return NULL;
    }
}

EGLBoolean eglGetConfigs_soloader(EGLDisplay display, EGLConfig * configs,
                         EGLint config_size, EGLint * num_config) {
    if (!num_config) {
        l_error("eglGetConfigs / EGL_BAD_PARAMETER");
        return EGL_FALSE;
    }

    if (configs && config_size > 0) {
        *configs = g_egl_dummy_config;
    }

    *num_config = 1;

    return EGL_TRUE;
}

EGLBoolean eglSwapInterval_soloader(EGLDisplay dpy, EGLint interval) {
    if (setting_vsync) {
        vglWaitVblankStart(interval > 0 ? GL_TRUE : GL_FALSE);
    } else {
        vglWaitVblankStart(GL_FALSE);
    }
    return EGL_TRUE;
}

EGLBoolean eglSwapBuffers_soloader(EGLDisplay dpy, EGLSurface surface) {
    (void)dpy;
    (void)surface;

    static uint64_t prof_last_end = 0;
    static uint64_t prof_render_acc = 0;
    static uint64_t prof_swap_acc = 0;
    static uint64_t prof_total_acc = 0;
    static uint32_t prof_frames = 0;
    static float last_avg_fps = 0.0f;
    static float last_avg_render_ms = 0.0f;
    static float last_avg_swap_ms = 0.0f;

    uint64_t t_before = sceKernelGetProcessTimeWide();
    if (prof_last_end != 0) {
        prof_render_acc += (t_before - prof_last_end);
    }

    if (current_context != NULL && current_context->is_pbuffer == EGL_FALSE) {
        overlay_render(last_avg_fps, last_avg_render_ms, last_avg_swap_ms);
    }

    vglSwapBuffers(GL_FALSE);

    uint64_t t_after = sceKernelGetProcessTimeWide();
    prof_swap_acc += (t_after - t_before);
    if (prof_last_end != 0) {
        prof_total_acc += (t_after - prof_last_end);
        prof_frames++;
        if (prof_frames >= 60) {
            uint32_t avg_total_us  = (uint32_t)(prof_total_acc / prof_frames);
            uint32_t avg_render_us = (uint32_t)(prof_render_acc / prof_frames);
            uint32_t avg_swap_us   = (uint32_t)(prof_swap_acc / prof_frames);
            last_avg_fps       = avg_total_us ? (1000000.0f / (float)avg_total_us) : 0.0f;
            last_avg_render_ms = avg_render_us / 1000.0f;
            last_avg_swap_ms   = avg_swap_us / 1000.0f;
            if (setting_debugLogs) {
                sceClibPrintf("[perf] 60f avg: %.2f FPS | total=%.2f ms (render/core1=%.2f ms, swap/wait=%.2f ms)\n",
                              last_avg_fps, avg_total_us / 1000.0f, last_avg_render_ms, last_avg_swap_ms);
            }
            prof_render_acc = 0;
            prof_swap_acc = 0;
            prof_total_acc = 0;
            prof_frames = 0;
        }
    }
    prof_last_end = t_after;
    return EGL_TRUE;
}
