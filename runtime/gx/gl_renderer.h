// Drawing on the graphics chip, through OpenGL 3.3.
//
// Gpu (gpu.cpp) still decodes the command stream, transforms and lights vertices
// and decodes textures on the CPU; this draws the triangles into an off-screen
// copy of the EFB on the graphics chip, with the colour combiner (TEV), alpha
// test, depth and blending done per pixel in a shader. Copies out of the EFB read
// the pixels back, so the game's frame buffers and copied textures are written in
// guest memory exactly as before.
//
// The context is private to the thread that creates it (the GPU thread) and has no
// window: the picture reaches the screen through the frame buffer copy as before.
// Windows uses WGL with a hidden window, other systems EGL without a surface.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "gpu.h"

namespace gx {

// One vertex as the shader reads it.
struct GlVertex {
    float pos[4];   // OpenGL clip space (EFB pixels mapped to -1..1, depth to -w..w)
    float near_;    // distance to the near plane (z + w in GX clip space); clipped below 0
    float col[8];   // colour 0 and 1, 0..255
    float tc[24];   // 8 texture coordinates (s, t, q)
};

// The colour combiner's settings for one draw, laid out as the shader's uniform
// block (std140; every member is a 16-byte row).
struct GlTev {
    static constexpr int kStageRows = 10;
    int32_t bank[25][4];                // fixed TEV inputs, as in the CPU renderer
    int32_t stage[16 * kStageRows][4];  // per stage, see the shader
    float csize[8][4];                  // texture coordinate scale (s, t) per coordinate
    int32_t misc0[4];                   // stages, alpha refs 0 and 1, alpha compare 0
    int32_t misc1[4];                   // alpha compare 1, alpha logic, constant alpha (on, value)
    int32_t misc2[4];                   // any stage indirect, indirect lookups
    int32_t ind[16][4];                 // per stage: on, lookup, format, bias
    int32_t ind2[16][4];                // per stage: alpha bump select, matrix, wrap s, wrap t
    int32_t ind_map[4][4];              // lookup: texture map (-1 none), coordinate, shift s, shift t
    int32_t ind_map2[4][4];             // lookup: wrap s, wrap t, bilinear
    int32_t ind_mtx[6][4];              // per matrix: (a, c, e, shift), (b, d, f, shift)
    int32_t fog_i[4];                   // curve (0 off), orthographic, b magnitude, b shift
    float fog_f[4];                     // a, c
    int32_t fog_col[4];                 // r, g, b
};

// Fixed-function settings for one draw.
struct GlFixed {
    int sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;  // scissor, EFB pixels, inclusive
    bool ztest = false, zwrite = false;
    int zfunc = 7;
    int cull = 0;  // 0 none, 1 back, 2 front, 3 all
    uint32_t blend = 0;
    bool efb_alpha = false;
    uint32_t dst_alpha = 0;
    const Gpu::Texture* tex[8] = {};  // by texture map
};

class GlRenderer {
public:
    // Creates a context on the calling thread. Returns nullptr (and says why in
    // `error`) when OpenGL 3.3 isn't available.
    static std::unique_ptr<GlRenderer> create(std::string& error);
    ~GlRenderer();

    void draw(const GlTev& tev, const GlFixed& fixed, const GlVertex* verts, size_t count);
    // Fills a rectangle of the EFB, as the copy-and-clear does.
    void clear(int x, int y, int w, int h, Rgba color, uint32_t z, bool rgb, bool alpha, bool depth);
    // Reads EFB pixels into `out` (rows of `stride` pixels).
    void read(int x, int y, int w, int h, Rgba* out, int stride);
    std::string description() const;
    // The context follows the GPU work to another thread: release on the old one,
    // acquire on the new one.
    void release();
    void acquire();

    struct Impl;  // the context and OpenGL objects (gl_renderer.cpp)

private:
    GlRenderer() = default;
    std::unique_ptr<Impl> d_;
};

}  // namespace gx
