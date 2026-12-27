/*
 * Copyright (C) 2021      Andy Nguyen
 * Copyright (C) 2021      Rinnegatamante
 * Copyright (C) 2022-2023 Volodymyr Atamanenko
 * Copyright (C) 2024      Jan Smialkowski
 * Copyright (C) 2026      lswtcs-vita contributors
 *
 * This software may be modified and distributed under the terms
 * of the MIT license. See the LICENSE file for details.
 */

#include "utils/glutil.h"

#include <reimpl/gl.h>

#include "utils/utils.h"
#include "utils/dialog.h"
#include "utils/logger.h"

#include <xxhash/xxhash.h>
#include <psp2/io/fcntl.h>
#include <psp2/kernel/clib.h>
#include <psp2/kernel/threadmgr.h>

#include <stdio.h>
#include <stdlib.h>
#include <malloc.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

_Thread_local _egl_context* current_context = NULL;

GLint uniforms[GLUTIL_MAX_PROGRAMS * GLUTIL_MAX_UNIFORMS];
SceKernelLwMutexWork g_uniform_mutex;
bool g_uniform_mutex_inited = false;

// Per-shader compile tracking (avoids clobbering when glShaderSource is interleaved)
#define MAX_TRACKED_SHADERS 2048
typedef struct {
    bool skip_compile;
    bool dump_binary;
    uint64_t hash;
} shader_state_t;

static shader_state_t g_shader_states[MAX_TRACKED_SHADERS];

// ---------------------------------------------------------------------------
// In-RAM GXP Shader Cache + Single-File Persistent Cache (ux0:data/lswtcs/shaders_v3.cache)
// Eliminates hundreds of individual SD card file opens during level loads!
// ---------------------------------------------------------------------------
#define SHADER_CACHE_FILE  DATA_PATH "shaders_v3.cache"
#define SHADER_CACHE_MAGIC 0x33435847u // "GXC3"
#define RAM_CACHE_SLOTS    1024        // Power of two; holds ~410 shaders at <45% load factor

typedef struct {
    uint64_t hash;
    uint8_t *data;
    uint32_t size;
    bool owned; // true if malloc'd separately, false if pointing into bulk buffer
} ram_gxp_slot_t;

static ram_gxp_slot_t g_ram_cache[RAM_CACHE_SLOTS];
static uint8_t *g_ram_cache_bulk = NULL;
static SceKernelLwMutexWork g_shader_cache_lock;
static bool g_shader_cache_lock_inited = false;

// Optional pre-built packed GXP archive (shaders.pack)
#define SHADER_PACK_MAGIC 0x5058474Cu // "LGXP"
typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t version;
    uint32_t count;
    uint32_t reserved;
} shader_pack_header_t;

typedef struct __attribute__((packed)) {
    uint64_t hash;
    uint32_t offset;
    uint32_t size;
} shader_pack_entry_t;

static uint8_t *g_shader_pack_data = NULL;

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint32_t size;
    uint64_t hash;
} cache_rec_hdr_t;

static inline uint32_t hash_slot(uint64_t h) {
    return (uint32_t)((h ^ (h >> 32)) & (RAM_CACHE_SLOTS - 1));
}

static const uint8_t *ram_cache_find(uint64_t hash, uint32_t *out_size) {
    if (hash == 0) return NULL;
    if (g_shader_cache_lock_inited) sceKernelLockLwMutex(&g_shader_cache_lock, 1, NULL);

    uint32_t idx = hash_slot(hash);
    for (uint32_t probe = 0; probe < RAM_CACHE_SLOTS; ++probe) {
        ram_gxp_slot_t *s = &g_ram_cache[(idx + probe) & (RAM_CACHE_SLOTS - 1)];
        if (s->data == NULL) {
            break;
        }
        if (s->hash == hash) {
            *out_size = s->size;
            const uint8_t *ptr = s->data;
            if (g_shader_cache_lock_inited) sceKernelUnlockLwMutex(&g_shader_cache_lock, 1);
            return ptr;
        }
    }

    if (g_shader_cache_lock_inited) sceKernelUnlockLwMutex(&g_shader_cache_lock, 1);
    return NULL;
}

static void ram_cache_insert_locked(uint64_t hash, uint8_t *data, uint32_t size, bool owned) {
    if (hash == 0 || !data || size == 0) return;
    uint32_t idx = hash_slot(hash);
    for (uint32_t probe = 0; probe < RAM_CACHE_SLOTS; ++probe) {
        ram_gxp_slot_t *s = &g_ram_cache[(idx + probe) & (RAM_CACHE_SLOTS - 1)];
        if (s->data == NULL) {
            s->hash = hash;
            s->data = data;
            s->size = size;
            s->owned = owned;
            return;
        }
        if (s->hash == hash) {
            // Already cached
            if (owned) free(data);
            return;
        }
    }
    if (owned) free(data);
}

static void ram_cache_store_and_persist(uint64_t hash, const uint8_t *bin, uint32_t size) {
    if (hash == 0 || !bin || size == 0 || size > 64 * 1024) return;

    uint8_t *copy = (uint8_t *)malloc(size);
    if (!copy) return;
    sceClibMemcpy(copy, bin, size);

    if (g_shader_cache_lock_inited) sceKernelLockLwMutex(&g_shader_cache_lock, 1, NULL);
    ram_cache_insert_locked(hash, copy, size, true);

    // Append single record to ux0:data/lswtcs/shaders_v3.cache (one atomic write!)
    SceUID fd = sceIoOpen(SHADER_CACHE_FILE, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        cache_rec_hdr_t rec;
        rec.magic = SHADER_CACHE_MAGIC;
        rec.size = size;
        rec.hash = hash;
        sceIoWrite(fd, &rec, sizeof(rec));
        sceIoWrite(fd, bin, size);
        sceIoClose(fd);
    }

    if (g_shader_cache_lock_inited) sceKernelUnlockLwMutex(&g_shader_cache_lock, 1);
}

static void shader_pack_load(const char *path) {
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (!file_load(path, &buf, &sz) || !buf) {
        return;
    }

    if (sz < sizeof(shader_pack_header_t)) {
        free(buf);
        return;
    }

    const shader_pack_header_t *hdr = (const shader_pack_header_t *)buf;
    if (hdr->magic != SHADER_PACK_MAGIC || hdr->version != 1) {
        free(buf);
        return;
    }

    size_t table_end = sizeof(shader_pack_header_t) + (size_t)hdr->count * sizeof(shader_pack_entry_t);
    if (table_end > sz) {
        free(buf);
        return;
    }

    g_shader_pack_data = buf;
    const shader_pack_entry_t *entries = (const shader_pack_entry_t *)(buf + sizeof(shader_pack_header_t));
    uint32_t loaded = 0;
    for (uint32_t i = 0; i < hdr->count; ++i) {
        if ((size_t)entries[i].offset + (size_t)entries[i].size <= sz) {
            ram_cache_insert_locked(entries[i].hash, buf + entries[i].offset, entries[i].size, false);
            loaded++;
        }
    }
    l_success("Loaded shader pack %s (%u shaders, %zu KB in RAM).", path, loaded, sz / 1024);
}

static void shader_disk_cache_load_all(void) {
    uint8_t *buf = NULL;
    size_t sz = 0;
    if (!file_load(SHADER_CACHE_FILE, &buf, &sz) || !buf || sz < sizeof(cache_rec_hdr_t)) {
        if (buf) free(buf);
        return;
    }

    g_ram_cache_bulk = buf;
    size_t off = 0;
    uint32_t count = 0;
    while (off + sizeof(cache_rec_hdr_t) <= sz) {
        const cache_rec_hdr_t *rec = (const cache_rec_hdr_t *)(buf + off);
        if (rec->magic != SHADER_CACHE_MAGIC || rec->size == 0 || rec->size > 64 * 1024) {
            break;
        }
        off += sizeof(cache_rec_hdr_t);
        if (off + rec->size > sz) {
            break;
        }
        ram_cache_insert_locked(rec->hash, buf + off, rec->size, false);
        off += rec->size;
        count++;
    }
    l_success("Loaded %u compiled GXP shaders from %s into RAM (%zu KB).", count, SHADER_CACHE_FILE, sz / 1024);
}

static void load_shader(GLuint shader, const char *string, size_t length);

GLuint glCreateShader_soloader(GLenum shaderType) {
#if defined(USE_CG_SHADERS) || defined(USE_GXP_SHADERS)
    if (shaderType == GL_VERTEX_SHADER) {
        return glCreateShader(GL_CG_VERTEX_SHADER_EXT);
    } else if (shaderType == GL_FRAGMENT_SHADER) {
        return glCreateShader(GL_CG_FRAGMENT_SHADER_EXT);
    }
#endif
    return glCreateShader(shaderType);
}

void glCompileShader_soloader(GLuint shader) {
#ifdef DEBUG_OPENGL
    sceClibPrintf("[gl_dbg] glCompileShader<%p>(shader: %u)\n", __builtin_return_address(0), shader);
#endif

    if (shader < MAX_TRACKED_SHADERS) {
        if (g_shader_states[shader].skip_compile) {
            g_shader_states[shader].skip_compile = false;
            return;
        }

        glCompileShader(shader);

        if (g_shader_states[shader].dump_binary && g_shader_states[shader].hash != 0) {
            void *bin = vglMalloc(64 * 1024);
            if (bin) {
                GLsizei len = 0;
                vglGetShaderBinary(shader, 64 * 1024, &len, bin);
                if (len > 0) {
                    ram_cache_store_and_persist(g_shader_states[shader].hash, (const uint8_t *)bin, (uint32_t)len);
                }
                vglFree(bin);
            }
            g_shader_states[shader].dump_binary = false;
            g_shader_states[shader].hash = 0;
        }
    } else {
        glCompileShader(shader);
    }
}

void glShaderSource_soloader(GLuint handle, GLsizei count, const GLchar *const *string, const GLint *length) {
#ifdef DEBUG_OPENGL
    sceClibPrintf("[gl_dbg] glShaderSource<%p>(shader: %u, count: %i, string: %p, length: %p)\n",
                  __builtin_return_address(0), handle, count, string, length);
#endif
    if (!string || count <= 0) {
        l_error("<%p> Shader source string is NULL or count <= 0, count: %i",
                __builtin_return_address(0), count);
        if (handle < MAX_TRACKED_SHADERS) {
            g_shader_states[handle].skip_compile = true;
        }
        return;
    }

    size_t total_length = 0;
    for (GLsizei i = 0; i < count; ++i) {
        if (!string[i]) continue;
        if (!length || length[i] < 0) {
            total_length += strlen(string[i]);
        } else {
            total_length += (size_t)length[i];
        }
    }

    if (total_length == 0) {
        if (handle < MAX_TRACKED_SHADERS) {
            g_shader_states[handle].skip_compile = true;
        }
        return;
    }

    char *str = (char *)malloc(total_length + 1);
    if (!str) {
        l_error("glShaderSource: out of memory (%zu bytes)", total_length + 1);
        return;
    }

    size_t l = 0;
    for (GLsizei i = 0; i < count; ++i) {
        if (!string[i]) continue;
        size_t part_len = (!length || length[i] < 0) ? strlen(string[i]) : (size_t)length[i];
        sceClibMemcpy(str + l, string[i], part_len);
        l += part_len;
    }
    str[total_length] = '\0';

    load_shader(handle, str, total_length);
    free(str);
}

void gl_preload(void) {
    if (!file_exists("ur0:/data/libshacccg.suprx")
        && !file_exists("ur0:/data/external/libshacccg.suprx")) {
        fatal_error("Error: libshacccg.suprx is not installed. "
                    "Google \"ShaRKBR33D\" for quick installation.");
    }

    memset(uniforms, -1, sizeof(uniforms));
    memset(g_shader_states, 0, sizeof(g_shader_states));
    memset(g_ram_cache, 0, sizeof(g_ram_cache));

    if (!g_uniform_mutex_inited) {
        if (sceKernelCreateLwMutex(&g_uniform_mutex, "uniform_lock", 0, 0, NULL) >= 0) {
            g_uniform_mutex_inited = true;
        }
    }
    if (!g_shader_cache_lock_inited) {
        if (sceKernelCreateLwMutex(&g_shader_cache_lock, "shader_cache_lock", 0, 0, NULL) >= 0) {
            g_shader_cache_lock_inited = true;
        }
    }

    // Load precompiled GXP pack (if present) and single-file persistent cache into RAM
    shader_pack_load("app0:shaders.pack");
    if (!g_shader_pack_data) {
        shader_pack_load(DATA_PATH "shaders.pack");
    }
    shader_disk_cache_load_all();

#ifdef USE_GLSL_SHADERS
    vglSetSemanticBindingMode(VGL_MODE_POSTPONED);
#endif
}

static void load_shader(GLuint shader, const char *string, size_t length) {
    uint64_t hash = XXH3_64bits(string, length);

    if (shader < MAX_TRACKED_SHADERS) {
        g_shader_states[shader].skip_compile = false;
        g_shader_states[shader].dump_binary = false;
        g_shader_states[shader].hash = 0;
    }

    // 1. Instant O(1) RAM hash-table lookup (ZERO SD card I/O!)
    uint32_t cached_sz = 0;
    const uint8_t *cached_bin = ram_cache_find(hash, &cached_sz);
    if (cached_bin) {
        glShaderBinary(1, &shader, 0, cached_bin, (GLsizei)cached_sz);
        if (shader < MAX_TRACKED_SHADERS) {
            g_shader_states[shader].skip_compile = true;
        }
        return;
    }

    char xxh_name[17];
    snprintf(xxh_name, sizeof(xxh_name), "%016llX", (unsigned long long)hash);

    // 2. Load bundled Cg shader (1 file open, no redundant file_exists) -> compile + cache in RAM & disk!
#if defined(USE_CG_SHADERS) || defined(USE_GXP_SHADERS)
    char cg_path[128];
    snprintf(cg_path, sizeof(cg_path), "app0:cg/%c/%s.cg", xxh_name[0], xxh_name);

    char *buffer = NULL;
    size_t size = 0;
    if (!file_load(cg_path, (uint8_t **)&buffer, &size) || !buffer) {
        snprintf(cg_path, sizeof(cg_path), DATA_PATH "cg/%c/%s.cg", xxh_name[0], xxh_name);
        file_load(cg_path, (uint8_t **)&buffer, &size);
    }

    if (buffer) {
        GLint cg_len = (GLint)size;
        const GLchar *cg_src = (const GLchar *)buffer;
        glShaderSource(shader, 1, &cg_src, &cg_len);
        free(buffer);
        if (shader < MAX_TRACKED_SHADERS) {
            g_shader_states[shader].skip_compile = false;
            g_shader_states[shader].dump_binary = true;
            g_shader_states[shader].hash = hash;
        }
        return;
    }
#endif

    // 3. Fallback for any shader outside the 410 bundled Cg shaders
#ifdef USE_GLSL_SHADERS
    l_warn("Shader %s not cached; compiling runtime GLSL.", xxh_name);
    GLint glsl_len = (GLint)length;
    glShaderSource(shader, 1, &string, &glsl_len);
    if (shader < MAX_TRACKED_SHADERS) {
        g_shader_states[shader].skip_compile = false;
        g_shader_states[shader].dump_binary = true;
        g_shader_states[shader].hash = hash;
    }
#else
    l_warn("Encountered an untranslated shader %s; saving GLSL and compiling safe Cg fallback.", xxh_name);
    char glsl_path[128];
    snprintf(glsl_path, sizeof(glsl_path), DATA_PATH "glsl/%c/%s.glsl", xxh_name[0], xxh_name);
    file_mkpath(glsl_path, 0777);
    file_save(glsl_path, (const uint8_t *)string, length);

    const char *dummy_shader = strstr(string, "gl_FragColor")
        ? "void main(float4 out gl_FragColor : COLOR) { gl_FragColor = float4(1.0f, 1.0f, 1.0f, 1.0f); }"
        : "void main(float4 out gl_Position : POSITION) { gl_Position = float4(0.0f, 0.0f, 0.0f, 1.0f); }";
    GLint dummy_len = (GLint)strlen(dummy_shader);
    glShaderSource(shader, 1, &dummy_shader, &dummy_len);
    if (shader < MAX_TRACKED_SHADERS) {
        g_shader_states[shader].skip_compile = false;
        g_shader_states[shader].dump_binary = false;
    }
#endif
}
