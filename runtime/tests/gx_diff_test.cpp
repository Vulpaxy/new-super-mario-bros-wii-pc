// Draws the same random scenes with the CPU renderer and through OpenGL and
// compares the pixels: colour combiner (TEV) settings, textures, indirect lookups,
// alpha test, fog, depth and blending. Skipped where OpenGL isn't available.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "gpu.h"

namespace {

std::vector<uint8_t> g_mem(4u << 20);

struct Scene {
    std::vector<uint32_t> bp;
    std::vector<std::pair<uint32_t, uint32_t>> xf;  // address, value
    std::vector<std::vector<uint8_t>> quads;       // vertex data for one quad each
};

void put32(std::vector<uint8_t>& v, uint32_t x) {
    for (int i = 3; i >= 0; --i) v.push_back(uint8_t(x >> (8 * i)));
}
uint32_t fbits(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}

constexpr int kSize = 64;  // drawn area, EFB pixels

Scene make_scene(uint32_t seed, bool& efb_alpha) {
    // efb_alpha comes back false when the EFB has no alpha or OpenGL can't match it
    // (a logic op with a constant destination alpha).
    std::mt19937 r(seed);
    auto rnd = [&](uint32_t n) { return uint32_t(r() % n); };
    Scene s;
    auto bp = [&](uint32_t reg, uint32_t v) { s.bp.push_back(reg << 24 | (v & 0xFFFFFF)); };
    auto xf = [&](uint32_t a, uint32_t v) { s.xf.push_back({a, v}); };
    // Textures: two 8x8 RGBA8 with random texels (keep the first few cases smooth).
    for (int t = 0; t < 2; ++t)
        for (int i = 0; i < 256; ++i) g_mem[0x100000 + t * 0x1000 + i] = uint8_t(r());
    const int nstages = 1 + int(rnd(4)), nind = rnd(4) == 0 ? 1 : 0;
    bp(0x00, 2 | 2 << 4 | uint32_t(nstages - 1) << 10 | uint32_t(nind) << 16);
    bp(0x20, 342 << 12 | 342), bp(0x21, (342 + kSize - 1) << 12 | (342 + kSize - 1));
    bp(0x59, 171 << 10 | 171);
    for (int m = 0; m < 2; ++m) {
        bp(0x80 + m, rnd(3) | rnd(3) << 2 | rnd(2) << 4);
        bp(0x88 + m, 6 << 20 | 7 << 10 | 7);
        bp(0x94 + m, (0x100000 + m * 0x1000) >> 5);
    }
    bp(0x30, 7), bp(0x31, 7), bp(0x32, 7), bp(0x33, 7);
    for (int i = 0; i < 8; ++i) bp(0xE0 + i, (r() & 0x7FF) | (r() & 0x7FF) << 12 | (rnd(2) << 23));
    for (int i = 0; i < 8; ++i) bp(0xF6 + i, r());
    for (int i = 0; i < nstages; ++i) {
        // Colour: inputs 0-15, bias 0-2 (sometimes the compare mode), sub, clamp, shift, dest.
        const uint32_t cbias = rnd(8) == 0 ? 3 : rnd(3);
        bp(0xC0 + 2 * i, rnd(16) | rnd(16) << 4 | rnd(16) << 8 | rnd(16) << 12 | cbias << 16 | rnd(2) << 18 | rnd(2) << 19 |
                             rnd(4) << 20 | rnd(4) << 22);
        const uint32_t abias = rnd(8) == 0 ? 3 : rnd(3);
        bp(0xC1 + 2 * i, rnd(4) | rnd(4) << 2 | rnd(8) << 4 | rnd(8) << 7 | rnd(8) << 10 | rnd(8) << 13 | abias << 16 |
                             rnd(2) << 18 | rnd(2) << 19 | rnd(4) << 20 | rnd(4) << 22);
        const uint32_t tref = rnd(2) | rnd(2) << 3 | rnd(2) << 6 | (rnd(4) == 0 ? 7u : rnd(2)) << 7;
        const uint32_t reg = 0x28 + i / 2;
        uint32_t old = 0;
        for (uint32_t c : s.bp)
            if ((c >> 24) == reg) old = c & 0xFFFFFF;
        bp(reg, (i & 1) ? (old & 0xFFF) | tref << 12 : tref);
        // Indirect for some stages.
        bp(0x10 + i, nind && rnd(2) ? (0 | rnd(4) << 2 | rnd(8) << 4 | rnd(4) << 7 | (1 + rnd(3)) << 9 | rnd(6) << 13 |
                                       rnd(6) << 16 | rnd(2) << 20)
                                    : 0);
    }
    bp(0x27, 1 | 0 << 3);  // lookup 0: map 1, coordinate 0
    bp(0x25, rnd(3) | rnd(3) << 4);
    for (int m = 0; m < 3; ++m)
        bp(0x06 + 3 * m, (r() & 0x3FFFFF) | rnd(4) << 22), bp(0x07 + 3 * m, (r() & 0x3FFFFF) | rnd(4) << 22),
            bp(0x08 + 3 * m, (r() & 0x3FFFFF) | rnd(2) << 22);
    bp(0xF3, r() & 0xFFFFFF);
    if (rnd(3) == 0) bp(0xF3, 7 << 16 | 7 << 19);  // always passes
    const uint32_t blend_kind = rnd(4);
    if (blend_kind == 0) bp(0x41, 0x18);
    else if (blend_kind == 1) bp(0x41, 0x18 | 1 | rnd(8) << 8 | rnd(8) << 5);
    else if (blend_kind == 2) bp(0x41, 0x18 | 1 | 0x800);
    else bp(0x41, 0x18 | 2 | rnd(16) << 12);
    efb_alpha = rnd(2);
    bp(0x43, efb_alpha ? 1 : 0);
    const bool const_alpha = rnd(3) == 0;
    bp(0x42, const_alpha ? 0x100 | rnd(256) : 0);
    if (const_alpha && blend_kind == 3) efb_alpha = false;  // compared without alpha
    bp(0x40, rnd(2) ? (1 | rnd(8) << 1 | 0x10) : 0);
    if (rnd(4) == 0) {  // linear fog, orthographic
        const float a = 1.0f + float(rnd(4)), c = float(rnd(3)) * 0.25f;
        auto ff = [](float f) { uint32_t u = fbits(f); return (u >> 31) << 19 | ((u >> 23) & 0xFF) << 11 | ((u >> 12) & 0x7FF); };
        bp(0xEE, ff(a)), bp(0xF1, ff(c) | 1 << 20 | 2 << 21), bp(0xF2, r() & 0xFFFFFF);
    } else {
        bp(0xF1, 0);
    }
    // Transform: identity, orthographic, viewport over the drawn area.
    const float id[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    for (int i = 0; i < 12; ++i) xf(i, fbits(id[i])), xf(12 + i, fbits(id[i]));
    xf(0x1018, 3 << 6 | 3 << 12), xf(0x1019, 0);
    xf(0x1009, 2), xf(0x100E, 1), xf(0x100F, 1), xf(0x1010, 1), xf(0x1011, 1);
    xf(0x103F, 2), xf(0x1040, 5 << 7), xf(0x1041, 5 << 7);
    xf(0x101A, fbits(kSize / 2)), xf(0x101B, fbits(-kSize / 2)), xf(0x101C, fbits(16777215));
    xf(0x101D, fbits(342 + kSize / 2)), xf(0x101E, fbits(342 + kSize / 2)), xf(0x101F, fbits(16777215));
    const float proj[6] = {1, 0, 1, 0, 1, 0};
    for (int i = 0; i < 6; ++i) xf(0x1020 + i, fbits(proj[i]));
    xf(0x1026, 1);
    xf(0x1012, 0);
    // Two quads over the area, the second over the first.
    for (int q = 0; q < 2; ++q) {
        std::vector<uint8_t> v;
        const float xy[4][2] = {{-1, 1}, {1, 1}, {1, -1}, {-1, -1}};
        const float z = -float(rnd(1000)) / 1000.0f;
        for (int k = 0; k < 4; ++k) {
            put32(v, fbits(xy[k][0])), put32(v, fbits(xy[k][1])), put32(v, fbits(z));
            put32(v, r()), put32(v, r());
            put32(v, fbits(float(int(rnd(5)) - 1) * 0.5f + (xy[k][0] + 1) * 0.5f)), put32(v, fbits((1 - xy[k][1]) * 0.5f * float(1 + rnd(2))));
        }
        s.quads.push_back(v);
    }
    return s;
}

void run(gx::Gpu& g, const Scene& s) {
    g.cp(0x50, 0x200 | 0x2000 | 0x8000), g.cp(0x60, 1);
    g.cp(0x70, 0x9 | 5 << 14 | 5 << 18 | 1 << 21 | 4 << 22);
    // Clear the area to a known colour and depth first.
    g.bp(0x4F000000 | 0x8040), g.bp(0x50000000 | 0x2010), g.bp(0x51000000 | 0x800000);
    g.bp(0x41000018), g.bp(0x40000010);
    g.bp(0x49000000), g.bp(0x4A000000 | (kSize - 1) << 10 | (kSize - 1));
    g.bp(0x4B000000 | (0x200000 >> 5)), g.bp(0x4D000000 | 8);
    g.bp(0x52000800 | 6 << 4);  // copy to a texture (RGBA8) and clear
    for (uint32_t c : s.bp) g.bp(c);
    for (const auto& x : s.xf) {
        uint8_t be[4] = {uint8_t(x.second >> 24), uint8_t(x.second >> 16), uint8_t(x.second >> 8), uint8_t(x.second)};
        g.xf_load(x.first, be, 1);
    }
    for (const auto& q : s.quads) g.draw(0x80, q.data(), 4);
    g.bp(0x45000002);  // draw done: everything filled
}

}  // namespace

int main() {
    gx::Gpu cpu, gl;
    auto mem = [](uint32_t addr, uint32_t len) -> uint8_t* {
        addr &= 0x3FFFFFFF;
        return addr + uint64_t(len) <= g_mem.size() ? g_mem.data() + addr : nullptr;
    };
    cpu.memory = mem, gl.memory = mem;
#ifdef _WIN32
    _putenv_s("NSMBW_RENDERER", "cpu");
#else
    setenv("NSMBW_RENDERER", "cpu", 1);
#endif
    cpu.efb_pixel(0, 0);  // each renderer picks its drawing when first used
#ifdef _WIN32
    _putenv_s("NSMBW_RENDERER", "gl");
    _putenv_s("NSMBW_FPS", "60");
#else
    setenv("NSMBW_RENDERER", "gl", 1);
    setenv("NSMBW_FPS", "60", 1);
#endif
    gl.efb_pixel(0, 0);
    if (gl.renderer() == "CPU") {
        std::printf("gx diff: no OpenGL here, skipped\n");
        return 0;
    }
    int bad_cases = 0;
    const int cases = std::getenv("GX_DIFF_CASES") ? std::atoi(std::getenv("GX_DIFF_CASES")) : 150;
    for (int c = 0; c < cases; ++c) {
        bool efb_alpha = false;
        const Scene s = make_scene(uint32_t(c) * 7919u + 1, efb_alpha);
        run(cpu, s);
        run(gl, s);
        int differ = 0, worst = 0, wx = 0, wy = 0;
        gx::Rgba wa{}, wb{};
        for (int y = 0; y < kSize; ++y)
            for (int x = 0; x < kSize; ++x) {
                const gx::Rgba a = cpu.efb_pixel(x, y), b = gl.efb_pixel(x, y);
                int d = std::max({std::abs(a.r - b.r), std::abs(a.g - b.g), std::abs(a.b - b.b)});
                if (efb_alpha) d = std::max(d, std::abs(a.a - b.a));
                if (d > 2) ++differ;
                if (d > worst) worst = d, wx = x, wy = y, wa = a, wb = b;
            }
        if (differ > kSize * kSize / 50) {
            ++bad_cases;
            if (bad_cases <= 12)
            {
                std::printf("case %d: %d pixels differ (worst %d at %d,%d: cpu %d %d %d %d, gl %d %d %d %d)\n", c, differ, worst, wx,
                            wy, wa.r, wa.g, wa.b, wa.a, wb.r, wb.g, wb.b, wb.a);
                if (std::getenv("GX_DIFF_VERBOSE"))
                    for (uint32_t b : s.bp)
                        if ((b >> 24) == 0x41 || (b >> 24) == 0x42 || (b >> 24) == 0x43 || (b >> 24) == 0x40 || (b >> 24) == 0xF3 || (b >> 24) == 0x00 || (b>>24) >= 0xC0 && (b>>24) <= 0xC7)
                            std::printf("  bp %08X\n", b);
            }
        }
    }
    std::printf("gx diff: %d of %d scenes differ\n", bad_cases, cases);
    return bad_cases ? 1 : 0;
}
