/*
 * Copyright (C) 2024 Jan Smialkowski
 * Copyright (C) 2026 lswtcs-vita contributors
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "reimpl/gl.h"

#include "utils/glutil.h"
#include "utils/logger.h"
#include "utils/settings.h"

#include <psp2/kernel/clib.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <string.h>

extern atomic_uint_least64_t g_prof_fread_us;
extern atomic_uint_least64_t g_prof_fread_bytes;
extern atomic_uint g_prof_fread_calls;
extern atomic_uint g_prof_fseek_calls;
extern atomic_uint g_prof_buf_hits;
extern atomic_uint g_prof_buf_refills;
extern atomic_uint_least64_t g_prof_raw_read_bytes;
static atomic_uint_least64_t g_prof_ctex_us = ATOMIC_VAR_INIT(0);
static atomic_uint_least64_t g_prof_tex_us = ATOMIC_VAR_INIT(0);
static atomic_uint g_prof_ctex_cnt = ATOMIC_VAR_INIT(0);
static atomic_uint g_prof_tex_cnt = ATOMIC_VAR_INIT(0);
static atomic_uint_least64_t g_prof_last_tex_us = ATOMIC_VAR_INIT(0);

static void load_prof_maybe_report(uint64_t now_us) {
    uint64_t prev = atomic_exchange_explicit(&g_prof_last_tex_us, now_us, memory_order_relaxed);
    // Log summary whenever a loading burst finishes (>1.5s gap since previous texture upload)
    if (prev != 0 && (now_us - prev) > 1500000ULL) {
        uint32_t c_cnt = atomic_exchange_explicit(&g_prof_ctex_cnt, 0, memory_order_relaxed);
        uint32_t t_cnt = atomic_exchange_explicit(&g_prof_tex_cnt, 0, memory_order_relaxed);
        if ((c_cnt + t_cnt) >= 8) {
            uint64_t c_us   = atomic_exchange_explicit(&g_prof_ctex_us, 0, memory_order_relaxed);
            uint64_t t_us   = atomic_exchange_explicit(&g_prof_tex_us, 0, memory_order_relaxed);
            uint64_t f_us   = atomic_exchange_explicit(&g_prof_fread_us, 0, memory_order_relaxed);
            uint64_t f_b    = atomic_exchange_explicit(&g_prof_fread_bytes, 0, memory_order_relaxed);
            uint64_t raw_b  = atomic_exchange_explicit(&g_prof_raw_read_bytes, 0, memory_order_relaxed);
            uint32_t f_cnt  = atomic_exchange_explicit(&g_prof_fread_calls, 0, memory_order_relaxed);
            uint32_t sk_cnt = atomic_exchange_explicit(&g_prof_fseek_calls, 0, memory_order_relaxed);
            uint32_t hits   = atomic_exchange_explicit(&g_prof_buf_hits, 0, memory_order_relaxed);
            uint32_t refs   = atomic_exchange_explicit(&g_prof_buf_refills, 0, memory_order_relaxed);
            uint32_t avg_b  = f_cnt ? (uint32_t)(f_b / f_cnt) : 0;
            if (setting_debugLogs) {
                sceClibPrintf("[load_prof] burst: compTex=%u (%.1f ms) | tex2D=%u (%.1f ms) | fread=%.1f ms (%.1f MB, raw=%.1f MB, calls=%u, avg=%u B, seeks=%u, hits=%u, refills=%u)\n",
                              c_cnt, c_us / 1000.0, t_cnt, t_us / 1000.0,
                              f_us / 1000.0, f_b / (1024.0 * 1024.0), raw_b / (1024.0 * 1024.0),
                              f_cnt, avg_b, sk_cnt, hits, refs);
            }
            extern void tex_cache_flush(void);
            tex_cache_flush();
        }
    }
}

#define PROGRAM_UNIFORM_SPEEDHACK
#ifndef DEBUG_SOLOADER
#define SKIP_ERROR_HANDLING
#endif

extern _Thread_local _egl_context *current_context;
extern GLint uniforms[GLUTIL_MAX_PROGRAMS * GLUTIL_MAX_UNIFORMS];
extern SceKernelLwMutexWork g_uniform_mutex;
extern bool g_uniform_mutex_inited;

static GLint find_uniform(GLuint p, GLint u);

static inline size_t buffer_slot(GLenum target) {
    return (target == GL_ELEMENT_ARRAY_BUFFER) ? 1 : 0;
}

static inline size_t texture_slot(GLenum target) {
    return (target == GL_TEXTURE_2D) ? 0 : 1;
}

void glActiveTexture_soloader(GLenum texture) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glActiveTexture<%p>(texture: %u)\n", __builtin_return_address(0), texture);
#endif
        return;
    }
#endif

    size_t unit = (size_t)(texture - GL_TEXTURE0);
    if (unit >= 16) unit = 0;
    current_context->texture = unit;
    if (current_context->is_pbuffer == EGL_FALSE) {
        glActiveTexture(texture);
    }
}

void glBindBuffer_soloader(GLenum target, GLuint buffer) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glBindBuffer<%p>(target: %u, buffer: %u)\n", __builtin_return_address(0),
                      target, buffer);
#endif
        return;
    }
#endif

    current_context->buffers[buffer_slot(target)] = buffer;
    if (current_context->is_pbuffer == EGL_FALSE) {
        glBindBuffer(target, buffer);
    }
}

void glBindTexture_soloader(GLenum target, GLuint texture) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glBindTexture<%p>(target: %u, texture: %u)\n", __builtin_return_address(0),
                      target, texture);
#endif
        return;
    }
#endif

    const size_t i = texture_slot(target);
    current_context->textures[current_context->texture * 2 + i] = texture;
    if (current_context->is_pbuffer == EGL_FALSE) {
        glBindTexture(target, texture);
    }
}

void glBufferData_soloader(GLenum target, GLsizei size, const void *data, GLenum usage) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glBufferData<%p>(target: %u, size: %i, data: %p, usage: %u)\n",
                      __builtin_return_address(0), target, size, data, usage);
#endif
        return;
    }
#endif

    glNamedBufferData(current_context->buffers[buffer_slot(target)], size, data, usage);
}

void glBufferSubData_soloader(GLenum target, GLintptr offset, GLsizeiptr size, const void *data) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glBufferSubData<%p>(target: %u, offset: %i, size: %i, data: %p)\n",
                      __builtin_return_address(0), target, offset, size, data);
#endif
        return;
    }
#endif

    glNamedBufferSubData(current_context->buffers[buffer_slot(target)], offset, size, data);
}

static inline bool is_supported_compressed_fmt(GLenum fmt) {
    switch (fmt) {
        case GL_ETC1_RGB8_OES:
        case GL_COMPRESSED_RGB_S3TC_DXT1_EXT:
        case GL_COMPRESSED_RGBA_S3TC_DXT1_EXT:
        case GL_COMPRESSED_RGBA_S3TC_DXT3_EXT:
        case GL_COMPRESSED_RGBA_S3TC_DXT5_EXT:
        case GL_COMPRESSED_RGB_PVRTC_2BPPV1_IMG:
        case GL_COMPRESSED_RGBA_PVRTC_2BPPV1_IMG:
        case GL_COMPRESSED_RGB_PVRTC_4BPPV1_IMG:
        case GL_COMPRESSED_RGBA_PVRTC_4BPPV1_IMG:
            return true;
        default:
            return false;
    }
}

static inline bool is_supported_uncompressed_fmt(GLint internalformat, GLenum format, GLenum type) {
    bool fmt_ok = (format == GL_RGBA || format == GL_RGB || format == GL_LUMINANCE ||
                   format == GL_ALPHA || format == GL_LUMINANCE_ALPHA || format == GL_BGRA ||
                   format == GL_RED || format == GL_RG);
    bool type_ok = (type == GL_UNSIGNED_BYTE || type == GL_UNSIGNED_SHORT_5_6_5 ||
                    type == GL_UNSIGNED_SHORT_4_4_4_4 || type == GL_UNSIGNED_SHORT_5_5_5_1 ||
                    type == GL_HALF_FLOAT_OES || type == GL_HALF_FLOAT);
    bool ifmt_ok = (internalformat == GL_RGBA || internalformat == GL_RGB ||
                    internalformat == GL_LUMINANCE || internalformat == GL_ALPHA ||
                    internalformat == GL_LUMINANCE_ALPHA || internalformat == GL_RGBA8 ||
                    internalformat == GL_RGB8 || internalformat == GL_RGBA4 ||
                    internalformat == GL_RGB5_A1 || internalformat == GL_BGRA ||
                    internalformat == GL_RED || internalformat == GL_R8 ||
                    internalformat == GL_RG || internalformat == GL_RG8 ||
                    internalformat == 1 || internalformat == 2 ||
                    internalformat == 3 || internalformat == 4);
    return fmt_ok && type_ok && ifmt_ok;
}

static void log_bad_tex_once(uint32_t kind, uint32_t a, uint32_t b, uint32_t c, int w, int h, int extra) {
    static struct { uint32_t k, a, b, c; } seen[32];
    static int count = 0;
    for (int i = 0; i < count; ++i) {
        if (seen[i].k == kind && seen[i].a == a && seen[i].b == b && seen[i].c == c) {
            return;
        }
    }
    if (count < 32) {
        seen[count].k = kind;
        seen[count].a = a;
        seen[count].b = b;
        seen[count].c = c;
        count++;
        l_warn("[tex_diag] %s: a=0x%x b=0x%x c=0x%x %dx%d extra=%d",
               kind ? "glCompressedTexImage2D" : "glTexImage2D", a, b, c, w, h, extra);
    }
}

void glCompressedTexImage2D_soloader(GLenum target, GLint level, GLenum internalformat, GLsizei width, GLsizei height,
                                     GLint border, GLsizei imageSize, const void *data) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf(
            "[gl_dbg][no_context] glCompressedTexImage2D<%p>(target: %u, level: %i, internalformat: %u, width: %i, height: %i, border: %i, imageSize: %i, data: %p)\n",
            __builtin_return_address(0), target, level, internalformat, width, height, border, imageSize, data);
#endif
        return;
    }
#endif

    if (!setting_mipmaps && level > 0) {
        return;
    }

    if (!is_supported_compressed_fmt(internalformat) || width <= 0 || height <= 0 || imageSize <= 0) {
        log_bad_tex_once(1, target, internalformat, (uint32_t)level, width, height, imageSize);
    }

    const size_t i = texture_slot(target);
    const GLuint tex = current_context->textures[current_context->texture * 2 + i];
    uint64_t t0 = sceKernelGetProcessTimeWide();
    load_prof_maybe_report(t0);
    vglCompressedTextureImage2DTarget(tex, target, level, internalformat, width, height, border, imageSize, data);
    uint64_t t1 = sceKernelGetProcessTimeWide();
    atomic_fetch_add_explicit(&g_prof_ctex_us, t1 - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof_ctex_cnt, 1, memory_order_relaxed);
    if (level == 0 && setting_anisotropy > 0) {
        vglTextureParameteriTarget(tex, target, GL_TEXTURE_MAX_ANISOTROPY_EXT, setting_anisotropy);
    }
}

void glCopyTexImage2D_soloader(GLenum target, GLint level, GLenum internalformat, GLint x, GLint y, GLsizei width,
                               GLsizei height, GLint border) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf(
            "[gl_dbg][no_context] glCopyTexImage2D<%p>(target: %u, level: %i, internalformat: %u, x: %i, y: %i, width: %i, height: %i, border: %i)\n",
            __builtin_return_address(0), target, level, internalformat, x, y, width, height, border);
#endif
        return;
    }
#endif

    if (current_context->is_pbuffer == EGL_FALSE) {
        glCopyTexImage2D(target, level, internalformat, x, y, width, height, border);
    } else {
        l_error("glCopyTexImage2D called from a pbuffer context");
    }
}

void glDeleteProgram_soloader(GLuint program) {
    if (program > 0 && program <= GLUTIL_MAX_PROGRAMS) {
        if (g_uniform_mutex_inited) sceKernelLockLwMutex(&g_uniform_mutex, 1, NULL);
        memset(&uniforms[(program - 1) * GLUTIL_MAX_UNIFORMS], -1, GLUTIL_MAX_UNIFORMS * sizeof(GLint));
        if (g_uniform_mutex_inited) sceKernelUnlockLwMutex(&g_uniform_mutex, 1);
    }
    glDeleteProgram(program);
}

void glFinish_soloader(void) {
    if (current_context == NULL || current_context->is_pbuffer == EGL_TRUE) {
        return;
    }
    glFinish();
}

void glFlush_soloader(void) {
    // CRITICAL: libTTapp.so UnlockTexturePS calls glFlush() OUTSIDE
    // BeginCriticalSectionGL from the background loader thread (pbuffer context).
    // Calling vitaGL's glFlush() there races with renderThread_main and splits
    // the active sceGxm scene mid-frame!
    if (current_context == NULL || current_context->is_pbuffer == EGL_TRUE) {
        return;
    }
    glFlush();
}

void glGenerateMipmap_soloader(GLenum target) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glGenerateMipmap<%p>(target: %u)\n", __builtin_return_address(0), target);
#endif
        return;
    }
#endif

    if (!setting_mipmaps) {
        return;
    }

    const size_t i = texture_slot(target);
    glGenerateTextureMipmap(current_context->textures[current_context->texture * 2 + i]);
}

void glGetIntegerv_soloader(GLenum pname, GLint *data) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glGetIntegerv<%p>(pname: %u, data: %p)\n", __builtin_return_address(0),
                      pname, data);
#endif
        return;
    }
#endif

    switch (pname) {
        case GL_ACTIVE_TEXTURE:
            *data = (GLint)(current_context->texture + GL_TEXTURE0);
            return;
        case GL_ARRAY_BUFFER_BINDING:
            *data = (GLint)current_context->buffers[0];
            return;
        case GL_CURRENT_PROGRAM:
            *data = (current_context->program == UINT32_MAX) ? 0 : (GLint)(current_context->program + 1);
            return;
        case GL_ELEMENT_ARRAY_BUFFER_BINDING:
            *data = (GLint)current_context->buffers[1];
            return;
        case GL_TEXTURE_BINDING_2D:
            *data = (GLint)current_context->textures[current_context->texture * 2 + 0];
            return;
        case GL_TEXTURE_BINDING_CUBE_MAP:
            *data = (GLint)current_context->textures[current_context->texture * 2 + 1];
            return;
        default:
            glGetIntegerv(pname, data);
            return;
    }
}

const GLubyte *glGetString_soloader(GLenum name) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glGetString<%p>(name: %u)\n", __builtin_return_address(0), name);
#endif
        return NULL;
    }
#endif

    switch (name) {
        case GL_VENDOR:
            return (const GLubyte *)"Imagination Technologies";
        case GL_RENDERER:
            return (const GLubyte *)"PowerVR SGX 544MP";
        default:
            return glGetString(name);
    }
}

GLint glGetUniformLocation_soloader(GLuint program, const GLchar *name) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glGetUniformLocation<%p>(program: %u, name: %s)\n",
                      __builtin_return_address(0), program, name);
#endif
        return -1;
    }
#endif

    const GLint original = glGetUniformLocation(program, name);
    // IMPORTANT: In vitaGL, valid uniform locations are heap pointers (0x81XXXXXX),
    // which are negative when cast to GLint! ONLY -1 means "uniform not found".
    if (original == -1) {
        return -1;
    }

    const GLint mapped = find_uniform(program, original);
#ifdef DEBUG_OPENGL
    sceClibPrintf("[gl_dbg] glGetUniformLocation<%p>(program: %u, name: %s): %p => %d\n", __builtin_return_address(0),
                  program, name, (void *) original, mapped);
#endif
    return mapped;
}

void glLinkProgram_soloader(GLuint program) {
    // Workaround for double linking of some shaders in libTTapp.so v2.0.2.02
    if (__builtin_return_address(0) == (void *)0x98576668) {
        return;
    }
    glLinkProgram(program);
}

void glTexImage2D_soloader(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height,
                           GLint border, GLenum format, GLenum type, const void *pixels) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf(
            "[gl_dbg][no_context] glTexImage2D<%p>(target: %u, level: %i, internalformat: %i, width: %i, height: %i, border: %i, format: %u, type: %u, pixels: %p)\n",
            __builtin_return_address(0), target, level, internalformat, width, height, border, format, type, pixels);
#endif
        return;
    }
#endif

    if (!setting_mipmaps && level > 0) {
        return;
    }

    if (!is_supported_uncompressed_fmt(internalformat, format, type) || width <= 0 || height <= 0) {
        log_bad_tex_once(0, (uint32_t)internalformat, format, type, width, height, level);
    }

    const size_t i = texture_slot(target);
    const GLuint tex = current_context->textures[current_context->texture * 2 + i];
    uint64_t t0 = sceKernelGetProcessTimeWide();
    load_prof_maybe_report(t0);
    vglTextureImage2DTarget(tex, target, level, internalformat, width, height, border, format, type, pixels);
    uint64_t t1 = sceKernelGetProcessTimeWide();
    atomic_fetch_add_explicit(&g_prof_tex_us, t1 - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_prof_tex_cnt, 1, memory_order_relaxed);
    if (level == 0 && setting_anisotropy > 0) {
        vglTextureParameteriTarget(tex, target, GL_TEXTURE_MAX_ANISOTROPY_EXT, setting_anisotropy);
    }
}

static GLint filter_min_override(GLint param) {
    if (!setting_mipmaps) {
        if (param == GL_NEAREST_MIPMAP_NEAREST || param == GL_NEAREST_MIPMAP_LINEAR || param == GL_NEAREST) {
            return (setting_textureFilter == TEXFILTER_BILINEAR || setting_textureFilter == TEXFILTER_TRILINEAR)
                   ? GL_LINEAR : GL_NEAREST;
        }
        return (setting_textureFilter == TEXFILTER_NEAREST) ? GL_NEAREST : GL_LINEAR;
    }
    switch (setting_textureFilter) {
        case TEXFILTER_BILINEAR:
            if (param == GL_LINEAR_MIPMAP_LINEAR || param == GL_NEAREST_MIPMAP_LINEAR) return GL_LINEAR_MIPMAP_NEAREST;
            if (param == GL_NEAREST) return GL_LINEAR;
            return param;
        case TEXFILTER_TRILINEAR:
            if (param == GL_LINEAR_MIPMAP_NEAREST || param == GL_NEAREST_MIPMAP_NEAREST ||
                param == GL_NEAREST_MIPMAP_LINEAR || param == GL_LINEAR) {
                return GL_LINEAR_MIPMAP_LINEAR;
            }
            return param;
        case TEXFILTER_NEAREST:
            return GL_NEAREST;
        case TEXFILTER_DEFAULT:
        default:
            return param;
    }
}

static GLint filter_mag_override(GLint param) {
    switch (setting_textureFilter) {
        case TEXFILTER_BILINEAR:
        case TEXFILTER_TRILINEAR:
            return GL_LINEAR;
        case TEXFILTER_NEAREST:
            return GL_NEAREST;
        case TEXFILTER_DEFAULT:
        default:
            return param;
    }
}

void glTexParameteri_soloader(GLenum target, GLenum pname, GLint param) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
#ifdef DEBUG_OPENGL
        sceClibPrintf("[gl_dbg][no_context] glTexParameteri<%p>(target: %u, pname: %u, param: %i)\n",
                      __builtin_return_address(0), target, pname, param);
#endif
        return;
    }
#endif

    if (pname == GL_TEXTURE_MIN_FILTER) {
        param = filter_min_override(param);
    } else if (pname == GL_TEXTURE_MAG_FILTER) {
        param = filter_mag_override(param);
    } else if (pname == GL_TEXTURE_MAX_ANISOTROPY_EXT && setting_anisotropy > 0) {
        param = setting_anisotropy;
    }

    const size_t i = texture_slot(target);
    vglTextureParameteriTarget(current_context->textures[current_context->texture * 2 + i], target, pname, param);
}

static inline GLint resolve_uniform_loc(GLint location) {
    if (__builtin_expect(location < 0 || location >= GLUTIL_MAX_UNIFORMS, 0)) {
        return -1;
    }
    _egl_context *ctx = current_context;
#ifndef SKIP_ERROR_HANDLING
    if (__builtin_expect(ctx == NULL || ctx->program >= GLUTIL_MAX_PROGRAMS, 0)) {
        return -1;
    }
#else
    if (__builtin_expect(ctx->program >= GLUTIL_MAX_PROGRAMS, 0)) {
        return -1;
    }
#endif
    return uniforms[ctx->program * GLUTIL_MAX_UNIFORMS + (size_t)location];
}

void glUniform1fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    const GLint real_loc = resolve_uniform_loc(location);
    if (__builtin_expect(real_loc == -1 || real_loc == 0, 0)) return;

#ifdef PROGRAM_UNIFORM_SPEEDHACK
    if (__builtin_expect(current_context->is_pbuffer == EGL_FALSE, 1)) {
        glUniform1fv(real_loc, count, value);
    } else {
        glProgramUniform1fv(current_context->program + 1, real_loc, count, value);
    }
#else
    glProgramUniform1fv(current_context->program + 1, real_loc, count, value);
#endif
}

void glUniform1i_soloader(GLint location, GLint v0) {
    const GLint real_loc = resolve_uniform_loc(location);
    if (__builtin_expect(real_loc == -1 || real_loc == 0, 0)) return;

#ifdef PROGRAM_UNIFORM_SPEEDHACK
    if (__builtin_expect(current_context->is_pbuffer == EGL_FALSE, 1)) {
        glUniform1i(real_loc, v0);
    } else {
        glProgramUniform1i(current_context->program + 1, real_loc, v0);
    }
#else
    glProgramUniform1i(current_context->program + 1, real_loc, v0);
#endif
}

void glUniform2fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    const GLint real_loc = resolve_uniform_loc(location);
    if (__builtin_expect(real_loc == -1 || real_loc == 0, 0)) return;

#ifdef PROGRAM_UNIFORM_SPEEDHACK
    if (__builtin_expect(current_context->is_pbuffer == EGL_FALSE, 1)) {
        glUniform2fv(real_loc, count, value);
    } else {
        glProgramUniform2fv(current_context->program + 1, real_loc, count, value);
    }
#else
    glProgramUniform2fv(current_context->program + 1, real_loc, count, value);
#endif
}

void glUniform3fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    const GLint real_loc = resolve_uniform_loc(location);
    if (__builtin_expect(real_loc == -1 || real_loc == 0, 0)) return;

#ifdef PROGRAM_UNIFORM_SPEEDHACK
    if (__builtin_expect(current_context->is_pbuffer == EGL_FALSE, 1)) {
        glUniform3fv(real_loc, count, value);
    } else {
        glProgramUniform3fv(current_context->program + 1, real_loc, count, value);
    }
#else
    glProgramUniform3fv(current_context->program + 1, real_loc, count, value);
#endif
}

void glUniform4fv_soloader(GLint location, GLsizei count, const GLfloat *value) {
    const GLint real_loc = resolve_uniform_loc(location);
    if (__builtin_expect(real_loc == -1 || real_loc == 0, 0)) return;

#ifdef PROGRAM_UNIFORM_SPEEDHACK
    if (__builtin_expect(current_context->is_pbuffer == EGL_FALSE, 1)) {
        glUniform4fv(real_loc, count, value);
    } else {
        glProgramUniform4fv(current_context->program + 1, real_loc, count, value);
    }
#else
    glProgramUniform4fv(current_context->program + 1, real_loc, count, value);
#endif
}

void glUseProgram_soloader(GLuint program) {
#ifndef SKIP_ERROR_HANDLING
    if (current_context == NULL) {
        return;
    }
#endif
    current_context->program = (program == 0) ? UINT32_MAX : (program - 1);
    if (current_context->is_pbuffer == EGL_FALSE) {
        glUseProgram(program);
    }
}

static GLint find_uniform(const GLuint p, const GLint u) {
    if (u == -1 || p == 0 || p > GLUTIL_MAX_PROGRAMS) {
        if (p > GLUTIL_MAX_PROGRAMS) {
            l_error("MORE THAN %u PROGRAMS USED (got %u)", GLUTIL_MAX_PROGRAMS, p);
        }
        return -1;
    }

    if (g_uniform_mutex_inited) sceKernelLockLwMutex(&g_uniform_mutex, 1, NULL);

    const size_t begin = (size_t)(p - 1) * GLUTIL_MAX_UNIFORMS;
    const size_t end = begin + GLUTIL_MAX_UNIFORMS;

    for (size_t i = begin; i < end; ++i) {
        if (uniforms[i] == u) {
            if (g_uniform_mutex_inited) sceKernelUnlockLwMutex(&g_uniform_mutex, 1);
            return (GLint)(i - begin);
        }
        if (uniforms[i] == -1) {
            uniforms[i] = u;
            if (g_uniform_mutex_inited) sceKernelUnlockLwMutex(&g_uniform_mutex, 1);
            return (GLint)(i - begin);
        }
    }

    if (g_uniform_mutex_inited) sceKernelUnlockLwMutex(&g_uniform_mutex, 1);
    l_error("MORE THAN %u UNIFORMS USED in program %u", GLUTIL_MAX_UNIFORMS, p);
    return -1;
}
