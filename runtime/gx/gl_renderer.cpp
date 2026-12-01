#include "gl_renderer.h"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define GLAPI_CALL __stdcall
#else
#include <dlfcn.h>
#define GLAPI_CALL
#endif

namespace gx {
namespace {

// Only the parts of the OpenGL API used here, loaded at run time, so nothing
// needs linking and a missing driver just means drawing on the CPU.
using GLenum = unsigned;
using GLuint = unsigned;
using GLint = int;
using GLsizei = int;
using GLboolean = unsigned char;
using GLbitfield = unsigned;
using GLchar = char;
using GLsizeiptr = std::ptrdiff_t;
using GLintptr = std::ptrdiff_t;

enum : GLenum {
    GL_TRIANGLES = 4,
    GL_NEVER = 0x0200,
    GL_DEPTH_BUFFER_BIT = 0x100,
    GL_COLOR_BUFFER_BIT = 0x4000,
    GL_SRC_COLOR = 0x0300,
    GL_ONE_MINUS_SRC_COLOR = 0x0301,
    GL_DST_ALPHA = 0x0304,
    GL_ONE_MINUS_DST_ALPHA = 0x0305,
    GL_DST_COLOR = 0x0306,
    GL_ONE_MINUS_DST_COLOR = 0x0307,
    GL_SRC1_ALPHA = 0x8589,
    GL_ONE_MINUS_SRC1_ALPHA = 0x88FB,
    GL_FUNC_ADD = 0x8006,
    GL_FUNC_REVERSE_SUBTRACT = 0x800B,
    GL_FRONT = 0x0404,
    GL_BACK = 0x0405,
    GL_FRONT_AND_BACK = 0x0408,
    GL_CCW = 0x0901,
    GL_CULL_FACE = 0x0B44,
    GL_DEPTH_TEST = 0x0B71,
    GL_BLEND = 0x0BE2,
    GL_COLOR_LOGIC_OP = 0x0BF2,
    GL_SCISSOR_TEST = 0x0C11,
    GL_UNPACK_ALIGNMENT = 0x0CF5,
    GL_PACK_ROW_LENGTH = 0x0D02,
    GL_PACK_ALIGNMENT = 0x0D05,
    GL_TEXTURE_2D = 0x0DE1,
    GL_UNSIGNED_BYTE = 0x1401,
    GL_FLOAT = 0x1406,
    GL_CLEAR = 0x1500,
    GL_RGBA = 0x1908,
    GL_VENDOR = 0x1F00,
    GL_RENDERER = 0x1F01,
    GL_VERSION = 0x1F02,
    GL_NEAREST = 0x2600,
    GL_TEXTURE_MAG_FILTER = 0x2800,
    GL_TEXTURE_MIN_FILTER = 0x2801,
    GL_CLIP_DISTANCE0 = 0x3000,
    GL_RGBA8 = 0x8058,
    GL_TEXTURE_MAX_LEVEL = 0x813D,
    GL_DEPTH_COMPONENT24 = 0x81A6,
    GL_TEXTURE0 = 0x84C0,
    GL_DEPTH_CLAMP = 0x864F,
    GL_ARRAY_BUFFER = 0x8892,
    GL_STREAM_DRAW = 0x88E0,
    GL_UNIFORM_BUFFER = 0x8A11,
    GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT = 0x8A34,
    GL_FRAGMENT_SHADER = 0x8B30,
    GL_VERTEX_SHADER = 0x8B31,
    GL_COMPILE_STATUS = 0x8B81,
    GL_LINK_STATUS = 0x8B82,
    GL_INFO_LOG_LENGTH = 0x8B84,
    GL_FRAMEBUFFER_COMPLETE = 0x8CD5,
    GL_COLOR_ATTACHMENT0 = 0x8CE0,
    GL_DEPTH_ATTACHMENT = 0x8D00,
    GL_FRAMEBUFFER = 0x8D40,
    GL_RENDERBUFFER = 0x8D41,
    GL_RGBA8UI = 0x8D7C,
    GL_RGBA_INTEGER = 0x8D99,
};

#define GL_FUNCS(X)                                                                                         \
    X(const unsigned char*, glGetString, (GLenum))                                                          \
    X(GLenum, glGetError, ())                                                                               \
    X(void, glGetIntegerv, (GLenum, GLint*))                                                                \
    X(void, glViewport, (GLint, GLint, GLsizei, GLsizei))                                                   \
    X(void, glEnable, (GLenum))                                                                             \
    X(void, glDisable, (GLenum))                                                                            \
    X(void, glDepthFunc, (GLenum))                                                                          \
    X(void, glDepthMask, (GLboolean))                                                                       \
    X(void, glColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                                      \
    X(void, glClear, (GLbitfield))                                                                          \
    X(void, glClearColor, (float, float, float, float))                                                     \
    X(void, glClearDepth, (double))                                                                         \
    X(void, glScissor, (GLint, GLint, GLsizei, GLsizei))                                                    \
    X(void, glReadPixels, (GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void*))                          \
    X(void, glPixelStorei, (GLenum, GLint))                                                                 \
    X(void, glGenTextures, (GLsizei, GLuint*))                                                              \
    X(void, glDeleteTextures, (GLsizei, const GLuint*))                                                     \
    X(void, glBindTexture, (GLenum, GLuint))                                                                \
    X(void, glTexImage2D, (GLenum, GLint, GLint, GLsizei, GLsizei, GLint, GLenum, GLenum, const void*))     \
    X(void, glTexParameteri, (GLenum, GLenum, GLint))                                                       \
    X(void, glCullFace, (GLenum))                                                                           \
    X(void, glFrontFace, (GLenum))                                                                          \
    X(void, glLogicOp, (GLenum))                                                                            \
    X(void, glDrawArrays, (GLenum, GLint, GLsizei))                                                         \
    X(void, glBlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                                          \
    X(void, glBlendEquationSeparate, (GLenum, GLenum))                                                      \
    X(void, glActiveTexture, (GLenum))                                                                      \
    X(void, glGenFramebuffers, (GLsizei, GLuint*))                                                          \
    X(void, glBindFramebuffer, (GLenum, GLuint))                                                            \
    X(void, glFramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                                    \
    X(GLenum, glCheckFramebufferStatus, (GLenum))                                                           \
    X(void, glGenRenderbuffers, (GLsizei, GLuint*))                                                         \
    X(void, glBindRenderbuffer, (GLenum, GLuint))                                                           \
    X(void, glRenderbufferStorage, (GLenum, GLenum, GLsizei, GLsizei))                                      \
    X(GLuint, glCreateShader, (GLenum))                                                                     \
    X(void, glShaderSource, (GLuint, GLsizei, const GLchar* const*, const GLint*))                          \
    X(void, glCompileShader, (GLuint))                                                                      \
    X(void, glGetShaderiv, (GLuint, GLenum, GLint*))                                                        \
    X(void, glGetShaderInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*))                                       \
    X(GLuint, glCreateProgram, ())                                                                          \
    X(void, glAttachShader, (GLuint, GLuint))                                                               \
    X(void, glLinkProgram, (GLuint))                                                                        \
    X(void, glGetProgramiv, (GLuint, GLenum, GLint*))                                                       \
    X(void, glGetProgramInfoLog, (GLuint, GLsizei, GLsizei*, GLchar*))                                      \
    X(void, glUseProgram, (GLuint))                                                                         \
    X(void, glBindFragDataLocationIndexed, (GLuint, GLuint, GLuint, const GLchar*))                         \
    X(GLint, glGetUniformLocation, (GLuint, const GLchar*))                                                 \
    X(void, glUniform1i, (GLint, GLint))                                                                    \
    X(GLuint, glGetUniformBlockIndex, (GLuint, const GLchar*))                                              \
    X(void, glUniformBlockBinding, (GLuint, GLuint, GLuint))                                                \
    X(void, glGenBuffers, (GLsizei, GLuint*))                                                               \
    X(void, glBindBuffer, (GLenum, GLuint))                                                                 \
    X(void, glBufferData, (GLenum, GLsizeiptr, const void*, GLenum))                                        \
    X(void, glBufferSubData, (GLenum, GLintptr, GLsizeiptr, const void*))                                   \
    X(void, glBindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr))                              \
    X(void, glGenVertexArrays, (GLsizei, GLuint*))                                                          \
    X(void, glBindVertexArray, (GLuint))                                                                    \
    X(void, glVertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void*))                \
    X(void, glEnableVertexAttribArray, (GLuint))

struct Api {
#define X(ret, name, args) ret(GLAPI_CALL* name) args = nullptr;
    GL_FUNCS(X)
#undef X
};

// ---------------------------------------------------------------------------
// Shaders.

const char* const kVertexShader = R"(#version 330 core
layout(location = 0) in vec4 a_pos;
layout(location = 1) in float a_near;
layout(location = 2) in vec4 a_c0;
layout(location = 3) in vec4 a_c1;
layout(location = 4) in vec3 a_t0;
layout(location = 5) in vec3 a_t1;
layout(location = 6) in vec3 a_t2;
layout(location = 7) in vec3 a_t3;
layout(location = 8) in vec3 a_t4;
layout(location = 9) in vec3 a_t5;
layout(location = 10) in vec3 a_t6;
layout(location = 11) in vec3 a_t7;
out vec4 v_c0;
out vec4 v_c1;
out vec3 v_t[8];
out float gl_ClipDistance[1];
void main() {
    gl_Position = a_pos;
    gl_ClipDistance[0] = a_near;
    v_c0 = a_c0;
    v_c1 = a_c1;
    v_t[0] = a_t0; v_t[1] = a_t1; v_t[2] = a_t2; v_t[3] = a_t3;
    v_t[4] = a_t4; v_t[5] = a_t5; v_t[6] = a_t6; v_t[7] = a_t7;
}
)";

// The colour combiner, alpha test and fog: the CPU renderer's shade(), per pixel.
const char* const kFragmentShader = R"(#version 330 core
in vec4 v_c0;
in vec4 v_c1;
in vec3 v_t[8];
layout(location = 0, index = 0) out vec4 o_color;
layout(location = 0, index = 1) out vec4 o_alpha;
uniform usampler2D u_tex0, u_tex1, u_tex2, u_tex3, u_tex4, u_tex5, u_tex6, u_tex7;
layout(std140) uniform Tev {
    ivec4 bank[25];
    ivec4 st[160];
    vec4 csize[8];
    ivec4 misc0;
    ivec4 misc1;
    ivec4 misc2;
    ivec4 ind[16];
    ivec4 ind2[16];
    ivec4 ind_map[4];
    ivec4 ind_map2[4];
    ivec4 ind_mtx[6];
    ivec4 fog_i;
    vec4 fog_f;
    ivec4 fog_col;
};

uvec4 fetch(int u, ivec2 p) {
    switch (u) {
    case 0: return texelFetch(u_tex0, p, 0);
    case 1: return texelFetch(u_tex1, p, 0);
    case 2: return texelFetch(u_tex2, p, 0);
    case 3: return texelFetch(u_tex3, p, 0);
    case 4: return texelFetch(u_tex4, p, 0);
    case 5: return texelFetch(u_tex5, p, 0);
    case 6: return texelFetch(u_tex6, p, 0);
    default: return texelFetch(u_tex7, p, 0);
    }
}
ivec2 tex_size(int u) {
    switch (u) {
    case 0: return textureSize(u_tex0, 0);
    case 1: return textureSize(u_tex1, 0);
    case 2: return textureSize(u_tex2, 0);
    case 3: return textureSize(u_tex3, 0);
    case 4: return textureSize(u_tex4, 0);
    case 5: return textureSize(u_tex5, 0);
    case 6: return textureSize(u_tex6, 0);
    default: return textureSize(u_tex7, 0);
    }
}
int posmod(int i, int n) {
    if (i >= 0) return i % n;
    int m = (-i) % n;
    return m == 0 ? 0 : n - m;
}
int wrapc(int i, int n, int mode) {
    if (mode == 1) return posmod(i, n);
    if (mode == 2) {
        int m = posmod(i, 2 * n);
        return m < n ? m : 2 * n - 1 - m;
    }
    return clamp(i, 0, n - 1);
}
// A texel at (U, V) in 1/256 texel.
ivec4 sample_tex(int u, int U, int V, int ws, int wt, bool linear) {
    ivec2 sz = tex_size(u);
    if (!linear) return ivec4(fetch(u, ivec2(wrapc(U >> 8, sz.x, ws), wrapc(V >> 8, sz.y, wt))));
    U -= 128;
    V -= 128;
    int iu = U >> 8, iv = V >> 8, wu = U & 255, wv = V & 255;
    int u0 = wrapc(iu, sz.x, ws), u1 = wrapc(iu + 1, sz.x, ws);
    int v0 = wrapc(iv, sz.y, wt), v1 = wrapc(iv + 1, sz.y, wt);
    ivec4 a = ivec4(fetch(u, ivec2(u0, v0))), b = ivec4(fetch(u, ivec2(u1, v0)));
    ivec4 c = ivec4(fetch(u, ivec2(u0, v1))), d = ivec4(fetch(u, ivec2(u1, v1)));
    ivec4 top = a * (256 - wu) + b * wu, bot = c * (256 - wu) + d * wu;
    return (top * (256 - wv) + bot * wv + 32768) >> 16;
}
int fixed8(float v) { return int(floor(clamp(v, -4.0e6, 4.0e6) * 256.0)); }
int fixed7(float v) { return int(floor(clamp(v, -8.0e6, 8.0e6) * 128.0)); }
int ind_wrap(int c, int mode) {
    if (mode == 0) return c;
    if (mode >= 6) return 0;
    return c & (((256 >> (mode - 1)) << 7) - 1);
}
bool compare(int f, int a, int b) {
    switch (f) {
    case 0: return false;
    case 1: return a < b;
    case 2: return a == b;
    case 3: return a <= b;
    case 4: return a > b;
    case 5: return a != b;
    case 6: return a >= b;
    default: return true;
    }
}
int sat(int v, bool clamp8) { return clamp8 ? clamp(v, 0, 255) : clamp(v, -1024, 1023); }

void main() {
    int bk[100];
    for (int r = 0; r < 25; ++r) {
        bk[4 * r] = bank[r].x;
        bk[4 * r + 1] = bank[r].y;
        bk[4 * r + 2] = bank[r].z;
        bk[4 * r + 3] = bank[r].w;
    }
    ivec4 ras0 = clamp(ivec4(v_c0 + 0.5), 0, 255), ras1 = clamp(ivec4(v_c1 + 0.5), 0, 255);
    ivec3 indm[4];
    for (int n = 0; n < 4; ++n) indm[n] = ivec3(0);
    if (misc2.x != 0) {
        for (int n = 0; n < misc2.y; ++n) {
            ivec4 l = ind_map[n], l2 = ind_map2[n];
            if (l.x < 0) continue;
            vec3 tc = v_t[l.y];
            float q = tc.z != 0.0 ? tc.z : 1.0;
            int S = fixed7(tc.x / q * csize[l.y].x) >> l.z, T = fixed7(tc.y / q * csize[l.y].y) >> l.w;
            ivec4 c = sample_tex(l.x, S * 2, T * 2, l2.x, l2.y, l2.z != 0);
            indm[n] = ivec3(c.w, c.z, c.y);
        }
    }
    int tev_s = 0, tev_t = 0;
    for (int i = 0; i < misc0.x; ++i) {
        ivec4 in_c = st[i * 10], step = st[i * 10 + 1], in_a = st[i * 10 + 2];
        ivec4 cp = st[i * 10 + 3], ap = st[i * 10 + 4], dst = st[i * 10 + 5];
        ivec4 ras_swap = st[i * 10 + 6], tex_swap = st[i * 10 + 7], tx = st[i * 10 + 8], ex = st[i * 10 + 9];
        ivec4 tex = ivec4(255);
        int bump = 0;
        int tc_i = dst.w;
        vec3 tc = v_t[tc_i];
        float q = tc.z != 0.0 ? tc.z : 1.0;
        if (misc2.x != 0) {
            int us = fixed7(tc.x / q * csize[tc_i].x), ut = fixed7(tc.y / q * csize[tc_i].y);
            ivec4 id = ind[i], id2 = ind2[i];
            if (id.x != 0) {
                ivec3 im = indm[id.y];
                int fmt_mask = id.z == 0 ? 255 : id.z == 1 ? 31 : id.z == 2 ? 15 : 7;
                int bump_mask = id.z == 1 ? 224 : id.z == 2 ? 240 : 248;
                ivec3 ic = im & fmt_mask;
                int b = id.z == 0 ? -128 : 1;
                if ((id.w & 1) != 0) ic.x += b;
                if ((id.w & 2) != 0) ic.y += b;
                if ((id.w & 4) != 0) ic.z += b;
                if (id2.x != 0) bump = im[id2.x - 1] & bump_mask;
                int ts = 0, tt = 0;
                int m = id2.y & 3;
                if (m != 0) {
                    ivec4 r0 = ind_mtx[2 * (m - 1)], r1 = ind_mtx[2 * (m - 1) + 1];
                    int shift = r0.w;
                    if ((id2.y & 12) == 0) {
                        ts = (r0.x * ic.x + r0.y * ic.y + r0.z * ic.z) >> 3;
                        tt = (r1.x * ic.x + r1.y * ic.y + r1.z * ic.z) >> 3;
                    } else {
                        int k = (id2.y & 12) == 4 ? ic.x : ic.y;
                        ts = (us * k) >> 8;
                        tt = (ut * k) >> 8;
                    }
                    if (shift >= 0) { ts >>= shift; tt >>= shift; }
                    else { ts <<= -shift; tt <<= -shift; }
                }
                int ws = ind_wrap(us, id2.z) + ts, wt = ind_wrap(ut, id2.w) + tt;
                if (ex.z != 0) { tev_s += ws; tev_t += wt; }
                else { tev_s = ws; tev_t = wt; }
                tev_s = (tev_s << 8) >> 8;
                tev_t = (tev_t << 8) >> 8;
            } else {
                tev_s = us;
                tev_t = ut;
            }
            if (tx.x >= 0) tex = sample_tex(tx.x, tev_s * 2, tev_t * 2, tx.y, tx.z, tx.w != 0);
        } else if (tx.x >= 0) {
            int U = fixed8(tc.x / q * csize[tc_i].x), V = fixed8(tc.y / q * csize[tc_i].y);
            tex = sample_tex(tx.x, U, V, tx.y, tx.z, tx.w != 0);
        }
        if (tx.x >= 0) tex = ivec4(tex[tex_swap.x], tex[tex_swap.y], tex[tex_swap.z], tex[tex_swap.w]);
        bk[16] = tex.x; bk[17] = tex.y; bk[18] = tex.z; bk[19] = tex.w;
        ivec4 rs = dst.z == 0 ? ras0 : dst.z == 1 ? ras1 : ivec4(0);
        if (ex.w != 0) rs = ivec4(ex.w == 2 ? (bump | (bump >> 5)) : bump);
        bk[20] = rs[ras_swap.x]; bk[21] = rs[ras_swap.y]; bk[22] = rs[ras_swap.z]; bk[23] = rs[ras_swap.w];

        ivec3 oc;
        if (ex.x == 0) {
            for (int k = 0; k < 3; ++k) {
                int A = bk[in_c.x + k * step.x] & 255, B = bk[in_c.y + k * step.y] & 255;
                int C = bk[in_c.z + k * step.z] & 255;
                int D = bk[in_c.w + k * step.w];
                C += C >> 7;
                int lerp = (A * (256 - C) + B * C + 128) >> 8;
                int v = D + (cp.y != 0 ? -lerp : lerp) + cp.x;
                v = cp.z == 3 ? (v < 0 ? -((-v) / 2) : v / 2) : (v << cp.z);
                oc[k] = sat(v, cp.w != 0);
            }
        } else {
            ivec3 ca = ivec3(bk[in_c.x] & 255, bk[in_c.x + step.x] & 255, bk[in_c.x + 2 * step.x] & 255);
            ivec3 cb = ivec3(bk[in_c.y] & 255, bk[in_c.y + step.y] & 255, bk[in_c.y + 2 * step.y] & 255);
            for (int k = 0; k < 3; ++k) {
                int A, B;
                if (cp.z == 0) { A = ca.x; B = cb.x; }
                else if (cp.z == 1) { A = (ca.y << 8) | ca.x; B = (cb.y << 8) | cb.x; }
                else if (cp.z == 2) { A = (ca.z << 16) | (ca.y << 8) | ca.x; B = (cb.z << 16) | (cb.y << 8) | cb.x; }
                else { A = ca[k]; B = cb[k]; }
                bool pass = cp.y != 0 ? A == B : A > B;
                int v = bk[in_c.w + k * step.w] + (pass ? (bk[in_c.z + k * step.z] & 255) : 0);
                oc[k] = sat(v, cp.w != 0);
            }
        }
        int oa;
        {
            int A = bk[in_a.x] & 255, B = bk[in_a.y] & 255, C = bk[in_a.z] & 255, D = bk[in_a.w];
            int v;
            if (ex.y == 0) {
                C += C >> 7;
                int lerp = (A * (256 - C) + B * C + 128) >> 8;
                v = D + (ap.y != 0 ? -lerp : lerp) + ap.x;
                v = ap.z == 3 ? (v < 0 ? -((-v) / 2) : v / 2) : (v << ap.z);
            } else {
                int a2, b2;
                if (ap.z == 0) { a2 = bk[in_c.x] & 255; b2 = bk[in_c.y] & 255; }
                else if (ap.z == 1) {
                    a2 = ((bk[in_c.x + step.x] & 255) << 8) | (bk[in_c.x] & 255);
                    b2 = ((bk[in_c.y + step.y] & 255) << 8) | (bk[in_c.y] & 255);
                } else if (ap.z == 2) {
                    a2 = ((bk[in_c.x + 2 * step.x] & 255) << 16) | ((bk[in_c.x + step.x] & 255) << 8) | (bk[in_c.x] & 255);
                    b2 = ((bk[in_c.y + 2 * step.y] & 255) << 16) | ((bk[in_c.y + step.y] & 255) << 8) | (bk[in_c.y] & 255);
                } else { a2 = A; b2 = B; }
                bool pass = ap.y != 0 ? a2 == b2 : a2 > b2;
                v = D + (pass ? C : 0);
            }
            oa = sat(v, ap.w != 0);
        }
        bk[dst.x * 4] = oc.x; bk[dst.x * 4 + 1] = oc.y; bk[dst.x * 4 + 2] = oc.z;
        bk[dst.y * 4 + 3] = oa;
    }
    int last = misc0.x - 1;
    ivec4 ld = st[last * 10 + 5];
    ivec4 src = clamp(ivec4(bk[ld.x * 4], bk[ld.x * 4 + 1], bk[ld.x * 4 + 2], bk[ld.y * 4 + 3]), 0, 255);

    // Alpha test.
    bool p0 = compare(misc0.w, src.w, misc0.y), p1 = compare(misc1.x, src.w, misc0.z);
    bool pass = misc1.y == 0 ? (p0 && p1) : misc1.y == 1 ? (p0 || p1) : misc1.y == 2 ? (p0 != p1) : (p0 == p1);
    if (!pass) discard;

    // Fog.
    if (fog_i.x != 0) {
        int z = int(gl_FragCoord.z * 16777215.0 + 0.5);
        float ze;
        if (fog_i.y == 0) {
            int denom = fog_i.z - (z >> fog_i.w);
            ze = denom != 0 ? fog_f.x / float(denom) : 0.0;
        } else {
            ze = fog_f.x * (float(z) / 16777215.0);
        }
        float f = clamp(ze - fog_f.y, 0.0, 1.0);
        if (fog_i.x == 4) f = 1.0 - exp2(-8.0 * f);
        else if (fog_i.x == 5) f = 1.0 - exp2(-8.0 * f * f);
        else if (fog_i.x == 6) f = exp2(-8.0 * (1.0 - f));
        else if (fog_i.x == 7) f = exp2(-8.0 * (1.0 - f) * (1.0 - f));
        int fi = int(f * 256.0), inv = 256 - fi;
        src.xyz = (src.xyz * inv + fog_col.xyz * fi) >> 8;
    }
    o_color = vec4(vec3(src.xyz), float(misc1.z != 0 ? misc1.w : src.w)) / 255.0;
    o_alpha = vec4(float(src.w) / 255.0);
}
)";

// A buffer written a piece at a time and started over (orphaned) when full.
struct Ring {
    GLuint name = 0;
    GLenum target = 0;
    size_t size = 0, used = 0;
};

}  // namespace

struct GlRenderer::Impl {
    Api gl;
    std::string renderer;
#ifdef _WIN32
    HMODULE lib = nullptr;
    HWND window = nullptr;
    HDC dc = nullptr;
    HGLRC rc = nullptr;
    BOOL(WINAPI* make_current)(HDC, HGLRC) = nullptr;
#else
    void* lib = nullptr;
    void* display = nullptr;
    void* context = nullptr;
    unsigned (*make_current)(void*, void*, void*, void*) = nullptr;
#endif
    GLuint fbo = 0, color = 0, depth = 0, program = 0, vao = 0;
    Ring vbo, ubo;
    GLint ubo_align = 256;

    void* proc(const char* name);
    bool load(std::string& error);
    bool setup(std::string& error);
    size_t put(Ring& r, const void* data, size_t bytes, size_t align);
    GLuint texture(const Gpu::Texture& t);
};

#ifdef _WIN32
void* GlRenderer::Impl::proc(const char* name) {
    using GetProc = PROC(WINAPI*)(LPCSTR);
    static GetProc wgl_get = nullptr;
    if (!wgl_get) wgl_get = reinterpret_cast<GetProc>(GetProcAddress(lib, "wglGetProcAddress"));
    void* p = wgl_get ? reinterpret_cast<void*>(wgl_get(name)) : nullptr;
    const intptr_t v = reinterpret_cast<intptr_t>(p);
    if (v == 0 || v == 1 || v == 2 || v == 3 || v == -1) p = reinterpret_cast<void*>(GetProcAddress(lib, name));
    return p;
}

bool create_context(GlRenderer::Impl& d, std::string& error) {
    d.lib = LoadLibraryA("opengl32.dll");
    if (!d.lib) return error = "opengl32.dll not found", false;
    auto create = reinterpret_cast<HGLRC(WINAPI*)(HDC)>(GetProcAddress(d.lib, "wglCreateContext"));
    auto del = reinterpret_cast<BOOL(WINAPI*)(HGLRC)>(GetProcAddress(d.lib, "wglDeleteContext"));
    d.make_current = reinterpret_cast<BOOL(WINAPI*)(HDC, HGLRC)>(GetProcAddress(d.lib, "wglMakeCurrent"));
    if (!create || !del || !d.make_current) return error = "WGL functions missing", false;
    WNDCLASSA wc{};
    wc.style = CS_OWNDC;
    wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr);
    wc.lpszClassName = "nsmbw-gl";
    RegisterClassA(&wc);
    d.window = CreateWindowA("nsmbw-gl", "", WS_OVERLAPPEDWINDOW, 0, 0, 16, 16, nullptr, nullptr, wc.hInstance, nullptr);
    if (!d.window) return error = "can't create a window for OpenGL", false;
    d.dc = GetDC(d.window);
    PIXELFORMATDESCRIPTOR pfd{};
    pfd.nSize = sizeof pfd;
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    const int pf = ChoosePixelFormat(d.dc, &pfd);
    if (!pf || !SetPixelFormat(d.dc, pf, &pfd)) return error = "no OpenGL pixel format", false;
    HGLRC legacy = create(d.dc);
    if (!legacy || !d.make_current(d.dc, legacy)) return error = "wglCreateContext failed", false;
    d.rc = legacy;
    // A 3.3 core context when the driver offers one; otherwise the legacy one
    // (which drivers give their highest version anyway).
    using CreateAttribs = HGLRC(WINAPI*)(HDC, HGLRC, const int*);
    if (auto attribs = reinterpret_cast<CreateAttribs>(d.proc("wglCreateContextAttribsARB"))) {
        const int a[] = {0x2091, 3, 0x2092, 3, 0x9126, 1, 0};  // major, minor, core profile
        if (HGLRC core = attribs(d.dc, nullptr, a)) {
            d.make_current(d.dc, core);
            del(legacy);
            d.rc = core;
        }
    }
    return true;
}
#else
void* GlRenderer::Impl::proc(const char* name) {
    using GetProc = void* (*)(const char*);
    static GetProc get = reinterpret_cast<GetProc>(dlsym(lib, "eglGetProcAddress"));
    return get ? get(name) : nullptr;
}

bool create_context(GlRenderer::Impl& d, std::string& error) {
    d.lib = dlopen("libEGL.so.1", RTLD_NOW | RTLD_LOCAL);
    if (!d.lib) return error = "libEGL.so.1 not found", false;
    using GetDisplay = void* (*)(unsigned, void*, const intptr_t*);
    using Init = unsigned (*)(void*, int*, int*);
    using Bind = unsigned (*)(unsigned);
    using Create = void* (*)(void*, void*, void*, const int*);
    auto get_display = reinterpret_cast<GetDisplay>(dlsym(d.lib, "eglGetPlatformDisplay"));
    if (!get_display) get_display = reinterpret_cast<GetDisplay>(d.proc("eglGetPlatformDisplayEXT"));
    auto init = reinterpret_cast<Init>(dlsym(d.lib, "eglInitialize"));
    auto bind = reinterpret_cast<Bind>(dlsym(d.lib, "eglBindAPI"));
    auto create = reinterpret_cast<Create>(dlsym(d.lib, "eglCreateContext"));
    d.make_current = reinterpret_cast<unsigned (*)(void*, void*, void*, void*)>(dlsym(d.lib, "eglMakeCurrent"));
    if (!get_display || !init || !bind || !create || !d.make_current) return error = "EGL functions missing", false;
    d.display = get_display(0x31DD, nullptr, nullptr);  // EGL_PLATFORM_SURFACELESS_MESA
    if (!d.display || !init(d.display, nullptr, nullptr)) return error = "no surfaceless EGL display", false;
    if (!bind(0x30A2)) return error = "eglBindAPI(OpenGL) failed", false;
    const int attribs[] = {0x3098, 3, 0x30FB, 3, 0x30FD, 1, 0x3038};  // 3.3 core
    d.context = create(d.display, nullptr, nullptr, attribs);
    if (!d.context) return error = "eglCreateContext failed", false;
    if (!d.make_current(d.display, nullptr, nullptr, d.context)) return error = "eglMakeCurrent failed", false;
    return true;
}
#endif

bool GlRenderer::Impl::load(std::string& error) {
#define X(ret, name, args)                                                     \
    gl.name = reinterpret_cast<ret(GLAPI_CALL*) args>(proc(#name));            \
    if (!gl.name) return error = "OpenGL function " #name " missing", false;
    GL_FUNCS(X)
#undef X
    return true;
}

namespace {
GLuint compile(const Api& gl, GLenum type, const char* src, std::string& error) {
    GLuint s = gl.glCreateShader(type);
    gl.glShaderSource(s, 1, &src, nullptr);
    gl.glCompileShader(s);
    GLint ok = 0;
    gl.glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        GLint n = 0;
        gl.glGetShaderiv(s, GL_INFO_LOG_LENGTH, &n);
        std::string log(size_t(n > 1 ? n : 1), '\0');
        gl.glGetShaderInfoLog(s, n, nullptr, &log[0]);
        error = std::string(type == GL_VERTEX_SHADER ? "vertex" : "fragment") + " shader: " + log;
        return 0;
    }
    return s;
}
}  // namespace

bool GlRenderer::Impl::setup(std::string& error) {
    const char* version = reinterpret_cast<const char*>(gl.glGetString(GL_VERSION));
    const char* name = reinterpret_cast<const char*>(gl.glGetString(GL_RENDERER));
    const char* vendor = reinterpret_cast<const char*>(gl.glGetString(GL_VENDOR));
    renderer = std::string(name ? name : "?") + " (" + (vendor ? vendor : "?") + ", OpenGL " + (version ? version : "?") + ")";
    int major = version ? std::atoi(version) : 0, minor = 0;
    if (const char* dot = version ? std::strchr(version, '.') : nullptr) minor = std::atoi(dot + 1);
    if (major < 3 || (major == 3 && minor < 3)) return error = "OpenGL 3.3 needed, have " + std::string(version ? version : "none"), false;

    // The EFB: 640x528 colour and 24-bit depth.
    gl.glGenFramebuffers(1, &fbo);
    gl.glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    gl.glGenRenderbuffers(1, &color);
    gl.glBindRenderbuffer(GL_RENDERBUFFER, color);
    gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, Gpu::kEfbWidth, Gpu::kEfbHeight);
    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
    gl.glGenRenderbuffers(1, &depth);
    gl.glBindRenderbuffer(GL_RENDERBUFFER, depth);
    gl.glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, Gpu::kEfbWidth, Gpu::kEfbHeight);
    gl.glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    if (gl.glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) return error = "EFB framebuffer incomplete", false;
    gl.glViewport(0, 0, Gpu::kEfbWidth, Gpu::kEfbHeight);

    GLuint vs = compile(gl, GL_VERTEX_SHADER, kVertexShader, error);
    if (!vs) return false;
    GLuint fs = compile(gl, GL_FRAGMENT_SHADER, kFragmentShader, error);
    if (!fs) return false;
    program = gl.glCreateProgram();
    gl.glAttachShader(program, vs);
    gl.glAttachShader(program, fs);
    gl.glLinkProgram(program);
    GLint ok = 0;
    gl.glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        GLint n = 0;
        gl.glGetProgramiv(program, GL_INFO_LOG_LENGTH, &n);
        std::string log(size_t(n > 1 ? n : 1), '\0');
        gl.glGetProgramInfoLog(program, n, nullptr, &log[0]);
        return error = "shader link: " + log, false;
    }
    gl.glUseProgram(program);
    for (int i = 0; i < 8; ++i) {
        const std::string u = "u_tex" + std::to_string(i);
        gl.glUniform1i(gl.glGetUniformLocation(program, u.c_str()), i);
    }
    gl.glUniformBlockBinding(program, gl.glGetUniformBlockIndex(program, "Tev"), 0);
    gl.glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &ubo_align);
    if (ubo_align < 16) ubo_align = 16;

    gl.glGenVertexArrays(1, &vao);
    gl.glBindVertexArray(vao);
    vbo.target = GL_ARRAY_BUFFER, vbo.size = 8u << 20;
    gl.glGenBuffers(1, &vbo.name);
    gl.glBindBuffer(GL_ARRAY_BUFFER, vbo.name);
    gl.glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(vbo.size), nullptr, GL_STREAM_DRAW);
    const GLsizei stride = sizeof(GlVertex);
    gl.glVertexAttribPointer(0, 4, GL_FLOAT, 0, stride, reinterpret_cast<void*>(offsetof(GlVertex, pos)));
    gl.glVertexAttribPointer(1, 1, GL_FLOAT, 0, stride, reinterpret_cast<void*>(offsetof(GlVertex, near_)));
    gl.glVertexAttribPointer(2, 4, GL_FLOAT, 0, stride, reinterpret_cast<void*>(offsetof(GlVertex, col)));
    gl.glVertexAttribPointer(3, 4, GL_FLOAT, 0, stride, reinterpret_cast<void*>(offsetof(GlVertex, col) + 16));
    for (int i = 0; i < 8; ++i)
        gl.glVertexAttribPointer(GLuint(4 + i), 3, GL_FLOAT, 0, stride, reinterpret_cast<void*>(offsetof(GlVertex, tc) + 12 * size_t(i)));
    for (GLuint i = 0; i < 12; ++i) gl.glEnableVertexAttribArray(i);
    ubo.target = GL_UNIFORM_BUFFER, ubo.size = 4u << 20;
    gl.glGenBuffers(1, &ubo.name);
    gl.glBindBuffer(GL_UNIFORM_BUFFER, ubo.name);
    gl.glBufferData(GL_UNIFORM_BUFFER, GLsizeiptr(ubo.size), nullptr, GL_STREAM_DRAW);

    gl.glEnable(GL_DEPTH_CLAMP);  // depth saturates as in the CPU renderer
    gl.glEnable(GL_CLIP_DISTANCE0);
    gl.glEnable(GL_SCISSOR_TEST);
    gl.glFrontFace(GL_CCW);
    gl.glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    gl.glPixelStorei(GL_PACK_ALIGNMENT, 1);
    gl.glScissor(0, 0, Gpu::kEfbWidth, Gpu::kEfbHeight);
    gl.glClearColor(0, 0, 0, 0);
    gl.glClearDepth(1.0);
    gl.glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    if (GLenum e = gl.glGetError()) return error = "OpenGL error " + std::to_string(e) + " during setup", false;
    return true;
}

size_t GlRenderer::Impl::put(Ring& r, const void* data, size_t bytes, size_t align) {
    size_t at = (r.used + align - 1) / align * align;
    gl.glBindBuffer(r.target, r.name);
    if (at + bytes > r.size) {
        gl.glBufferData(r.target, GLsizeiptr(r.size), nullptr, GL_STREAM_DRAW);  // a fresh buffer; the old one lives until drawn
        at = 0;
    }
    gl.glBufferSubData(r.target, GLintptr(at), GLsizeiptr(bytes), data);
    r.used = at + bytes;
    return at;
}

GLuint GlRenderer::Impl::texture(const Gpu::Texture& t) {
    if (t.gpu) return *static_cast<const GLuint*>(t.gpu.get());
    GLuint name = 0;
    gl.glGenTextures(1, &name);
    gl.glBindTexture(GL_TEXTURE_2D, name);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    gl.glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    gl.glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8UI, t.width, t.height, 0, GL_RGBA_INTEGER, GL_UNSIGNED_BYTE, t.texels.data());
    // Deleted with the decoded texture (on this thread: the texture cache lives here).
    auto del = gl.glDeleteTextures;
    t.gpu = std::shared_ptr<void>(new GLuint(name), [del](void* p) {
        GLuint* n = static_cast<GLuint*>(p);
        del(1, n);
        delete n;
    });
    return name;
}

std::unique_ptr<GlRenderer> GlRenderer::create(std::string& error) {
    std::unique_ptr<GlRenderer> r(new GlRenderer);
    r->d_.reset(new Impl);
    Impl& d = *r->d_;
    if (!create_context(d, error) || !d.load(error) || !d.setup(error)) return nullptr;
    return r;
}

GlRenderer::~GlRenderer() = default;

std::string GlRenderer::description() const { return d_->renderer; }

void GlRenderer::release() {
#ifdef _WIN32
    d_->make_current(nullptr, nullptr);
#else
    d_->make_current(d_->display, nullptr, nullptr, nullptr);
#endif
}

void GlRenderer::acquire() {
#ifdef _WIN32
    d_->make_current(d_->dc, d_->rc);
#else
    d_->make_current(d_->display, nullptr, nullptr, d_->context);
#endif
}

void GlRenderer::draw(const GlTev& tev, const GlFixed& f, const GlVertex* verts, size_t count) {
    Impl& d = *d_;
    const Api& gl = d.gl;
    if (!count || f.sx1 < f.sx0 || f.sy1 < f.sy0) return;
    gl.glScissor(f.sx0, f.sy0, f.sx1 - f.sx0 + 1, f.sy1 - f.sy0 + 1);
    if (f.ztest) {
        gl.glEnable(GL_DEPTH_TEST);
        gl.glDepthFunc(GL_NEVER + GLenum(f.zfunc & 7));
        gl.glDepthMask(f.zwrite);
    } else {
        gl.glDisable(GL_DEPTH_TEST);
        gl.glDepthMask(0);
    }
    if (f.cull) {
        gl.glEnable(GL_CULL_FACE);
        gl.glCullFace(f.cull == 1 ? GL_BACK : f.cull == 2 ? GL_FRONT : GL_FRONT_AND_BACK);
    } else {
        gl.glDisable(GL_CULL_FACE);
    }
    // Blending (factors as in the CPU renderer), logic ops, or plain writes.
    const uint32_t bm = f.blend;
    const bool const_alpha = f.dst_alpha & 0x100;
    gl.glDisable(GL_COLOR_LOGIC_OP);
    if (bm & 1) {
        gl.glEnable(GL_BLEND);
        GLenum s, t, sa, ta;
        if (bm & 0x800) {
            gl.glBlendEquationSeparate(GL_FUNC_REVERSE_SUBTRACT, const_alpha ? GL_FUNC_ADD : GL_FUNC_REVERSE_SUBTRACT);
            s = t = sa = ta = 1;
        } else {
            gl.glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
            const GLenum dst_a = f.efb_alpha ? GL_DST_ALPHA : 1, inv_dst_a = f.efb_alpha ? GL_ONE_MINUS_DST_ALPHA : 0;
            const GLenum sf[8] = {0, 1, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR, GL_SRC1_ALPHA, GL_ONE_MINUS_SRC1_ALPHA, dst_a, inv_dst_a};
            const GLenum df[8] = {0, 1, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR, GL_SRC1_ALPHA, GL_ONE_MINUS_SRC1_ALPHA, dst_a, inv_dst_a};
            s = sa = sf[(bm >> 8) & 7], t = ta = df[(bm >> 5) & 7];
        }
        if (const_alpha) sa = 1, ta = 0;
        gl.glBlendFuncSeparate(s, t, sa, ta);
    } else {
        gl.glDisable(GL_BLEND);
        if (bm & 2) {  // (a constant destination alpha goes through the logic op too: a rare mix)
            gl.glEnable(GL_COLOR_LOGIC_OP);
            gl.glLogicOp(GL_CLEAR + ((bm >> 12) & 15));
        }
    }
    const GLboolean rgb = (bm & 8) != 0, alpha = (bm & 0x10) && f.efb_alpha;
    gl.glColorMask(rgb, rgb, rgb, alpha);

    for (int m = 0; m < 8; ++m)
        if (f.tex[m]) {
            gl.glActiveTexture(GL_TEXTURE0 + GLenum(m));
            gl.glBindTexture(GL_TEXTURE_2D, d.texture(*f.tex[m]));
        }
    const size_t uat = d.put(d.ubo, &tev, sizeof tev, size_t(d.ubo_align));
    gl.glBindBufferRange(GL_UNIFORM_BUFFER, 0, d.ubo.name, GLintptr(uat), GLsizeiptr(sizeof tev));
    const size_t vat = d.put(d.vbo, verts, count * sizeof(GlVertex), sizeof(GlVertex));
    gl.glBindBuffer(GL_ARRAY_BUFFER, d.vbo.name);
    gl.glDrawArrays(GL_TRIANGLES, GLint(vat / sizeof(GlVertex)), GLsizei(count));
}

void GlRenderer::clear(int x, int y, int w, int h, Rgba c, uint32_t z, bool rgb, bool alpha, bool depth) {
    const Api& gl = d_->gl;
    gl.glScissor(x, y, w, h);
    gl.glColorMask(rgb, rgb, rgb, alpha);
    gl.glDepthMask(depth);
    gl.glClearColor(c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f);
    gl.glClearDepth(double(z) / 16777215.0);
    gl.glClear((rgb || alpha ? GL_COLOR_BUFFER_BIT : 0) | (depth ? GL_DEPTH_BUFFER_BIT : 0));
}

void GlRenderer::read(int x, int y, int w, int h, Rgba* out, int stride) {
    const Api& gl = d_->gl;
    gl.glPixelStorei(GL_PACK_ROW_LENGTH, stride);
    gl.glReadPixels(x, y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
}

}  // namespace gx
