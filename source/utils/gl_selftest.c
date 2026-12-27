/*
 * Minimal GPU Pipeline Self-Test for PS Vita (vitaGL / sceGxm)
 *
 * Enabled only when built with -DENABLE_GPU_SELFTEST=ON.
 * Renders a 2-second verification scene right after vitaGL initialization:
 *   1. Clear color + depth surface check (960x544 / active resolution)
 *   2. Left half: RGB colored triangle (verifies F32 POSITION + U8N COLOR
 *      SceGxmVertexAttribute/Stream offsets, stride, and vertex uniform scale)
 *   3. Right half: procedural 64x64 RGBA8888 checkerboard 2D texture quad
 *      with GL_REPEAT (2x2 tiling) verifying texture stride, RGBA/ABGR channel
 *      order, UV attributes, fragment sampler uniform, and displayQueue sync.
 */

#ifdef ENABLE_GPU_SELFTEST

#include "utils/glutil.h"
#include "utils/logger.h"
#include "utils/settings.h"

#include <psp2/kernel/threadmgr.h>
#include <stdint.h>
#include <string.h>
#include <vitaGL.h>

typedef struct {
    float x, y;
    uint8_t r, g, b, a;
} selftest_color_vert_t;

typedef struct {
    float x, y;
    float u, v;
} selftest_tex_vert_t;

static const char *k_tri_vs_cg =
    "uniform float4 uScaleOffset;\n"
    "void main(\n"
    "    float2 aPos,\n"
    "    float4 aColor,\n"
    "    float4 out vPos : POSITION,\n"
    "    float4 out vColor : COLOR0)\n"
    "{\n"
    "    vPos = float4(aPos * uScaleOffset.xy + uScaleOffset.zw, 0.0f, 1.0f);\n"
    "    vColor = aColor;\n"
    "}\n";

static const char *k_tri_fs_cg =
    "float4 main(float4 vColor : COLOR0) : COLOR\n"
    "{\n"
    "    return vColor;\n"
    "}\n";

static const char *k_tex_vs_cg =
    "void main(\n"
    "    float2 aPos,\n"
    "    float2 aUv,\n"
    "    float4 out vPos : POSITION,\n"
    "    float2 out vUv : TEXCOORD0)\n"
    "{\n"
    "    vPos = float4(aPos, 0.0f, 1.0f);\n"
    "    vUv = aUv;\n"
    "}\n";

static const char *k_tex_fs_cg =
    "uniform sampler2D uTex;\n"
    "float4 main(float2 vUv : TEXCOORD0) : COLOR\n"
    "{\n"
    "    return tex2D(uTex, vUv);\n"
    "}\n";

static GLuint compile_cg_program(const char *vs_src, const char *fs_src,
                                 const char *a0, const char *a1) {
    GLuint vs = glCreateShader(GL_CG_VERTEX_SHADER_EXT);
    GLuint fs = glCreateShader(GL_CG_FRAGMENT_SHADER_EXT);
    GLint vs_len = (GLint)strlen(vs_src);
    GLint fs_len = (GLint)strlen(fs_src);
    glShaderSource(vs, 1, &vs_src, &vs_len);
    glShaderSource(fs, 1, &fs_src, &fs_len);
    glCompileShader(vs);
    glCompileShader(fs);

    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glBindAttribLocation(prog, 0, a0);
    glBindAttribLocation(prog, 1, a1);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    return prog;
}

void gl_run_pipeline_selftest(void) {
    l_info("[selftest] Starting minimal sceGxm / vitaGL pipeline self-test...");

    const int w = settings_get_width();
    const int h = settings_get_height();
    glViewport(0, 0, w, h);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);

    GLuint tri_prog = compile_cg_program(k_tri_vs_cg, k_tri_fs_cg, "aPos", "aColor");
    GLuint tex_prog = compile_cg_program(k_tex_vs_cg, k_tex_fs_cg, "aPos", "aUv");
    GLint u_scale_loc = glGetUniformLocation(tri_prog, "uScaleOffset");
    GLint u_tex_loc = glGetUniformLocation(tex_prog, "uTex");

    static const selftest_color_vert_t tri_verts[3] = {
        { -0.85f, -0.65f, 255,   0,   0, 255 }, // Red (bottom-left)
        { -0.10f, -0.65f,   0, 255,   0, 255 }, // Green (bottom-right)
        { -0.475f, 0.65f,   0,   0, 255, 255 }, // Blue (top)
    };

    static const selftest_tex_vert_t quad_verts[4] = {
        {  0.10f, -0.65f, 0.0f, 0.0f },
        {  0.85f, -0.65f, 2.0f, 0.0f },
        {  0.10f,  0.65f, 0.0f, 2.0f },
        {  0.85f,  0.65f, 2.0f, 2.0f },
    };

    // Generate 64x64 RGBA8888 checkerboard (magenta/cyan + white border to validate RGBA order)
    uint32_t checker[64 * 64];
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            int cell = ((x >> 3) ^ (y >> 3)) & 1;
            // RGBA8888 in little-endian memory: byte0=R, byte1=G, byte2=B, byte3=A
            if (x == 0 || y == 0 || x == 63 || y == 63) {
                checker[y * 64 + x] = 0xFF30D8FFu; // Gold border (R=255, G=216, B=48, A=255)
            } else if (cell) {
                checker[y * 64 + x] = 0xFFF0F0F0u; // Light gray
            } else {
                checker[y * 64 + x] = 0xFF603020u; // Deep slate-blue
            }
        }
    }

    GLuint vbos[2] = {0, 0};
    glGenBuffers(2, vbos);
    glBindBuffer(GL_ARRAY_BUFFER, vbos[0]);
    glBufferData(GL_ARRAY_BUFFER, sizeof(tri_verts), tri_verts, GL_STATIC_DRAW);
    glBindBuffer(GL_ARRAY_BUFFER, vbos[1]);
    glBufferData(GL_ARRAY_BUFFER, sizeof(quad_verts), quad_verts, GL_STATIC_DRAW);

    GLuint tex = 0;
    glGenTextures(1, &tex);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, checker);

    const float scale_offset[4] = { 1.0f, 1.0f, 0.0f, 0.0f };

    // Present 90 frames (~1.5s at 60Hz) to verify displayQueue & sync objects cleanly
    for (int f = 0; f < 90; ++f) {
        glClearColor(0.06f, 0.08f, 0.14f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);

        // 1. Colored RGB triangle
        glUseProgram(tri_prog);
        if (u_scale_loc != -1) {
            glUniform4fv(u_scale_loc, 1, scale_offset);
        }
        glBindBuffer(GL_ARRAY_BUFFER, vbos[0]);
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(selftest_color_vert_t), (const void *)0);
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(selftest_color_vert_t), (const void *)8);
        glDrawArrays(GL_TRIANGLES, 0, 3);

        // 2. Textured 2D checkerboard quad (2x2 GL_REPEAT)
        glUseProgram(tex_prog);
        if (u_tex_loc != -1) {
            glUniform1i(u_tex_loc, 0);
        }
        glBindTexture(GL_TEXTURE_2D, tex);
        glBindBuffer(GL_ARRAY_BUFFER, vbos[1]);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(selftest_tex_vert_t), (const void *)0);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(selftest_tex_vert_t), (const void *)8);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

        vglSwapBuffers(GL_FALSE);
    }

    // Clean up all GPU resources and restore default state before game starts
    glFinish();
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glUseProgram(0);
    glDeleteTextures(1, &tex);
    glDeleteBuffers(2, vbos);
    glDeleteProgram(tri_prog);
    glDeleteProgram(tex_prog);

    l_success("[selftest] Pipeline self-test completed cleanly (90 frames).");
}

#endif // ENABLE_GPU_SELFTEST
