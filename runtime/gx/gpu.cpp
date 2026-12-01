#include "gpu.h"

#include "gl_renderer.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <type_traits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>

namespace gx {
namespace {

constexpr int kAttrs = 32;  // colour 0 RGBA, colour 1 RGBA, then 8 texture coordinates (s, t, q)

inline uint32_t be16(const uint8_t* p) { return uint32_t(p[0]) << 8 | p[1]; }
inline uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
inline uint32_t bits(uint32_t v, int lo, int n) { return (v >> lo) & ((1u << n) - 1); }
inline float as_float(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
inline uint8_t ex3(uint32_t v) { return uint8_t(v << 5 | v << 2 | v >> 1); }
inline uint8_t ex4(uint32_t v) { return uint8_t(v * 17); }
inline uint8_t ex5(uint32_t v) { return uint8_t(v << 3 | v >> 2); }
inline uint8_t ex6(uint32_t v) { return uint8_t(v << 2 | v >> 4); }

uint32_t comp_size(uint32_t fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : 4; }  // u8 s8 | u16 s16 | f32
uint32_t color_size(uint32_t fmt) {
    static const uint32_t s[8] = {2, 3, 4, 2, 3, 4, 4, 4};  // 565, 888, 888x, 4444, 6666, 8888
    return s[fmt & 7];
}

float read_comp(const uint8_t* p, uint32_t fmt, float scale) {
    switch (fmt) {
    case 0: return float(p[0]) * scale;
    case 1: return float(int8_t(p[0])) * scale;
    case 2: return float(be16(p)) * scale;
    case 3: return float(int16_t(be16(p))) * scale;
    default: return as_float(be32(p));
    }
}

void read_color(const uint8_t* q, uint32_t fmt, float c[4]) {
    uint32_t r = 255, g = 255, b = 255, a = 255;
    switch (fmt) {
    case 0: { uint32_t v = be16(q); r = ex5(v >> 11), g = ex6((v >> 5) & 63), b = ex5(v & 31); break; }
    case 1: case 2: r = q[0], g = q[1], b = q[2]; break;
    case 3: { uint32_t v = be16(q); r = ex4(v >> 12), g = ex4((v >> 8) & 15), b = ex4((v >> 4) & 15), a = ex4(v & 15); break; }
    case 4: {
        uint32_t v = uint32_t(q[0]) << 16 | uint32_t(q[1]) << 8 | q[2];
        r = ex6(v >> 18), g = ex6((v >> 12) & 63), b = ex6((v >> 6) & 63), a = ex6(v & 63);
        break;
    }
    default: r = q[0], g = q[1], b = q[2], a = q[3]; break;
    }
    c[0] = float(r), c[1] = float(g), c[2] = float(b), c[3] = float(a);
}

Rgba from565(uint32_t v) { return {ex5(v >> 11), ex6((v >> 5) & 63), ex5(v & 31), 255}; }
Rgba from5a3(uint32_t v) {
    if (v & 0x8000) return {ex5((v >> 10) & 31), ex5((v >> 5) & 31), ex5(v & 31), 255};
    return {ex4((v >> 8) & 15), ex4((v >> 4) & 15), ex4(v & 15), ex3((v >> 12) & 7)};
}

bool compare(int func, uint32_t a, uint32_t b) {  // never, <, ==, <=, >, !=, >=, always
    switch (func & 7) {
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

int sext11(uint32_t v) { return int32_t(v << 21) >> 21; }

// Texture block shapes: (width, height, bytes) of one tile, by texture format.
struct Block {
    int w, h, bytes;
};
Block block_of(uint32_t fmt) {
    switch (fmt) {
    case 0: case 8: case 14: return {8, 8, 32};  // I4, C4, CMPR
    case 1: case 2: case 9: return {8, 4, 32};   // I8, IA4, C8
    case 6: return {4, 4, 64};                   // RGBA8
    default: return {4, 4, 32};                  // IA8, RGB565, RGB5A3, C14X2
    }
}

uint64_t fnv(uint64_t h, const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// Fast content hash of texture bytes, 8 at a time.
uint64_t hash_words(const uint8_t* p, size_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 0xFF51AFD7ED558CCDull;
        h ^= h >> 29;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

int cull_flip() {
    static const int v = [] {
        const char* e = std::getenv("NSMBW_CULL");
        if (!e) return 0;
        return std::strcmp(e, "flip") == 0 ? 1 : std::strcmp(e, "off") == 0 ? 2 : 0;
    }();
    return v;
}

}  // namespace

struct Gpu::Vtx {
    float clip[4];
    float attr[kAttrs];
};

struct Gpu::Sv {
    int64_t x, y;  // 1/16 pixel
    float z, iw;
    float attr[kAttrs];  // premultiplied by iw
};

// Rows of the per-pixel TEV input bank: PREV, C0, C1, C2, then the texture colour,
// the rasterised colour, constants 255 / 128 / 0, then each stage's konst colour.
constexpr int kRowTex = 4, kRowRas = 5, kRowOne = 6, kRowHalf = 7, kRowZero = 8, kRowKonst = 9;
constexpr int kBankRows = kRowKonst + 16;

struct Stage {
    int ca, cb, cc, cd, cbias, csub, cshift, cclamp, cdest;
    int aa, ab, ac, ad, abias, asub, ashift, aclamp, adest;
    int cbias_v, abias_v;
    int in[4], step[4];  // colour inputs a b c d: bank position of component 0, and stride
    int ain[4];          // alpha inputs: bank position
    int ras_swap[4], tex_swap[4];
    bool tex_swapped;
    int kc[3], ka;
    int chan;  // 0, 1, or -1 for zero
    int texcoord;
    const Gpu::Texture* tex;  // nullptr: no texture (reads as white)
    int map;
    std::shared_ptr<const Gpu::Texture> hold;  // keeps it alive until filled
    float ssize, tsize;
    int wrap_s, wrap_t;
    bool linear;
    int bump;  // rasterised colour is the alpha bump: 0 no, 1 yes, 2 normalised
    // Indirect texturing for this stage (BP 0x10 + stage).
    bool ind_on;
    int ind_bt, ind_fmt, ind_bias, ind_bs, ind_mid, ind_sw, ind_tw;
    bool ind_addprev;
};

// An indirect texture lookup (up to four per draw), sampled before the stages.
struct IndLookup {
    const Gpu::Texture* tex = nullptr;
    std::shared_ptr<const Gpu::Texture> hold;
    int map = 0;
    int coord = 0, shift_s = 0, shift_t = 0;
    float ssize = 1, tsize = 1;
    int wrap_s = 0, wrap_t = 0;
    bool linear = false;
};

// Everything a draw's pixels depend on, decoded from the registers when the draw
// starts. Triangles keep a pointer to it, so many draws can be filled together.
struct Gpu::DrawState {
    int bank[kBankRows][4];  // TEV inputs that are fixed for a draw
    int bank_rows = kRowKonst;
    int nstages = 1, ntex = 0, nattr = 8;
    Stage stage[16];
    int sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;  // scissor, EFB pixels, inclusive
    float offx = 0, offy = 0;
    bool ztest = false, zwrite = false, early_z = false;
    int zfunc = 7, cull = 0;
    uint32_t blend = 0, alpha_func = 0, dst_alpha = 0;
    bool efb_alpha = false;
    bool trivial_alpha = true;
    int nind = 0;
    bool any_ind = false;
    IndLookup ind[4];
    int ind_mtx[3][6] = {};  // a c e / b d f, signed 0.10
    int ind_shift[3] = {};   // 17 - scale
    int fog_sel = 0;
    bool fog_ortho = false;
    float fog_a = 0, fog_c = 0;
    int fog_bmag = 0, fog_bshift = 0, fog_col[3] = {};
};

// A triangle ready to fill: three screen vertices, edge ownership, bounds, and how
// each interpolated value (depth, 1/w, attributes) changes per pixel step in x.
struct Tri {
    const Gpu::DrawState* ds;
    Gpu::Sv p[3];
    int64_t bias[3];
    int x0, x1, y0, y1;
    double inv_area;
    float d0[kAttrs + 2], d1[kAttrs + 2], dx[kAttrs + 2];  // [0] depth, [1] 1/w, then attributes
};

// Worker threads for filling. The calling thread takes part as worker 0; rows are
// dealt out in bands of 8, so each pixel belongs to one thread and the order of
// triangles at that pixel is kept.
class Pool {
public:
    explicit Pool(int n) : n_(n) {
        for (int i = 1; i < n; ++i)
            threads_.emplace_back([this, i] {
                uint64_t seen = 0;
                for (;;) {
                    std::unique_lock<std::mutex> lock(m_);
                    wake_.wait(lock, [&] { return quit_ || gen_ != seen; });
                    if (quit_) return;
                    seen = gen_;
                    const std::function<void(int)>* job = job_;
                    lock.unlock();
                    (*job)(i);
                    lock.lock();
                    if (--remaining_ == 0) done_.notify_one();
                }
            });
    }
    ~Pool() {
        {
            std::lock_guard<std::mutex> lock(m_);
            quit_ = true;
        }
        wake_.notify_all();
        for (std::thread& t : threads_) t.join();
    }
    int size() const { return n_; }
    void run(const std::function<void(int)>& job) {
        {
            std::lock_guard<std::mutex> lock(m_);
            job_ = &job;
            remaining_ = n_ - 1;
            ++gen_;
        }
        wake_.notify_all();
        job(0);
        std::unique_lock<std::mutex> lock(m_);
        done_.wait(lock, [&] { return remaining_ == 0; });
    }

private:
    int n_;
    std::vector<std::thread> threads_;
    std::mutex m_;
    std::condition_variable wake_, done_;
    uint64_t gen_ = 0;
    int remaining_ = 0;
    bool quit_ = false;
    const std::function<void(int)>* job_ = nullptr;
};

// Picture quality. In low quality only every other pixel in each direction is
// drawn, and copies out of the EFB fill in the rest (a quarter of the work, a
// blockier picture). NSMBW_QUALITY=high|low fixes it; by default (auto) it drops
// to low while drawing can't keep up with 60 frames a second.
int quality_setting() {  // 0 auto, 1 high, 2 low
    static const int v = [] {
        const char* e = std::getenv("NSMBW_QUALITY");
        if (!e) return 0;
        return std::strcmp(e, "high") == 0 ? 1 : std::strcmp(e, "low") == 0 ? 2 : 0;
    }();
    return v;
}

// Frames drawn per second: 30 (the default) draws every other frame and shows each
// one twice; the game itself still runs 60 times a second. NSMBW_FPS=60 draws all.
bool every_other_frame() {
    static const bool v = [] {
        const char* e = std::getenv("NSMBW_FPS");
        return !(e && std::atoi(e) >= 60);
    }();
    return v;
}

int render_threads() {
    if (const char* e = std::getenv("NSMBW_RENDER_THREADS")) return std::max(1, std::atoi(e));
    unsigned n = std::thread::hardware_concurrency();
    return int(std::min(16u, std::max(1u, n)));
}

inline int64_t floor_div(int64_t a, int64_t b) {  // b > 0
    int64_t q = a / b;
    return (a % b != 0 && a < 0) ? q - 1 : q;
}

struct Gpu::State {
    std::deque<DrawState> batch;  // states of the draws whose triangles are waiting
    DrawState* cur = nullptr;      // the draw being assembled
    std::vector<Tri> tris;
    std::unique_ptr<Pool> pool;
    std::vector<Vtx> verts;
    std::vector<GlVertex> glv;
    GlTev gltev;
};

Gpu::Gpu() : tmem_(1u << 20), color_(size_t(kEfbWidth) * kEfbHeight, Rgba{0, 0, 0, 0}),
             depth_(size_t(kEfbWidth) * kEfbHeight, 0xFFFFFF), st_(new State) {}
Gpu::~Gpu() = default;

float Gpu::xfloat(uint32_t addr) const { return as_float(xf_[addr]); }

void Gpu::cp(uint8_t reg, uint32_t value) { cp_[reg] = value; }

void Gpu::xf_load(uint32_t first, const uint8_t* w, uint32_t count) {
    for (uint32_t i = 0; i < count; ++i)
        if (first + i < 0x1058) xf_[first + i] = be32(w + 4 * i);
}

void Gpu::xf_indexed(int array, uint32_t word) {
    uint32_t index = word >> 16, size = bits(word, 12, 4) + 1, addr = word & 0xFFF;
    uint32_t src = cp_[0xAC + array] + index * (cp_[0xBC + array] & 0xFF);
    if (!memory) return;
    if (const uint8_t* p = memory(src, size * 4)) xf_load(addr, p, size);
}

// Bytes per vertex for vertex attribute table `vat`, from the descriptor (CP 0x50/0x60)
// and the formats (CP 0x70/0x80/0x90 + vat).
uint32_t Gpu::vertex_size(int vat) const {
    uint32_t lo = cp_[0x50], hi = cp_[0x60], a = cp_[0x70 + vat], b = cp_[0x80 + vat], c = cp_[0x90 + vat];
    uint32_t size = bits(lo, 0, 1);
    for (int i = 0; i < 8; ++i) size += bits(lo, 1 + i, 1);
    auto attr = [](uint32_t type, uint32_t direct_size, uint32_t index_count) -> uint32_t {
        return type == 1 ? direct_size : type == 2 ? index_count : type == 3 ? 2 * index_count : 0;
    };
    size += attr(bits(lo, 9, 2), (bits(a, 0, 1) ? 3 : 2) * comp_size(bits(a, 1, 3)), 1);
    {
        bool nbt = bits(a, 9, 1);
        uint32_t idx = nbt && bits(a, 31, 1) ? 3 : 1;
        size += attr(bits(lo, 11, 2), (nbt ? 9 : 3) * comp_size(bits(a, 10, 3)), idx);
    }
    size += attr(bits(lo, 13, 2), color_size(bits(a, 14, 3)), 1);
    size += attr(bits(lo, 15, 2), color_size(bits(a, 18, 3)), 1);
    const uint32_t tex_elem[8] = {bits(a, 21, 1), bits(b, 0, 1), bits(b, 9, 1), bits(b, 18, 1),
                                  bits(b, 27, 1), bits(c, 5, 1), bits(c, 14, 1), bits(c, 23, 1)};
    const uint32_t tex_fmt[8] = {bits(a, 22, 3), bits(b, 1, 3), bits(b, 10, 3), bits(b, 19, 3),
                                 bits(b, 28, 3), bits(c, 6, 3), bits(c, 15, 3), bits(c, 24, 3)};
    for (int i = 0; i < 8; ++i) size += attr(bits(hi, 2 * i, 2), (tex_elem[i] ? 2 : 1) * comp_size(tex_fmt[i]), 1);
    return size;
}

// ---------------------------------------------------------------------------
// Vertices: decode, transform, light, generate texture coordinates.

void Gpu::decode_vertex(const uint8_t* p, int vat, Vtx& v) {
    const uint32_t lo = cp_[0x50], hi = cp_[0x60], A = cp_[0x70 + vat], B = cp_[0x80 + vat], C = cp_[0x90 + vat];
    const uint32_t mia = xr(0x18), mib = xr(0x19);
    uint32_t pnmtx = bits(mia, 0, 6);
    uint32_t texmtx[8] = {bits(mia, 6, 6), bits(mia, 12, 6), bits(mia, 18, 6), bits(mia, 24, 6),
                          bits(mib, 0, 6), bits(mib, 6, 6), bits(mib, 12, 6), bits(mib, 18, 6)};
    if (bits(lo, 0, 1)) pnmtx = *p++ & 63;
    for (int i = 0; i < 8; ++i)
        if (bits(lo, 1 + i, 1)) texmtx[i] = *p++ & 63;

    auto index = [&](uint32_t type) -> uint32_t {
        if (type == 2) return *p++;
        uint32_t i = be16(p);
        p += 2;
        return i;
    };
    auto from_array = [&](int array, uint32_t idx, uint32_t size) -> const uint8_t* {
        if (!memory) return nullptr;
        return memory(cp_[0xA0 + array] + idx * (cp_[0xB0 + array] & 0xFF), size);
    };
    auto fetch = [&](uint32_t type, int array, uint32_t size) -> const uint8_t* {
        if (type == 0) return nullptr;
        if (type == 1) {
            const uint8_t* q = p;
            p += size;
            return q;
        }
        return from_array(array, index(type), size);
    };

    float pos[3] = {0, 0, 0};
    if (uint32_t t = bits(lo, 9, 2)) {
        uint32_t n = bits(A, 0, 1) ? 3 : 2, fmt = bits(A, 1, 3), cs = comp_size(fmt);
        float sc = 1.0f / float(1u << bits(A, 4, 5));
        if (const uint8_t* q = fetch(t, 0, n * cs))
            for (uint32_t k = 0; k < n; ++k) pos[k] = read_comp(q + k * cs, fmt, sc);
    }
    float nrm[3] = {0, 0, 1};
    if (uint32_t t = bits(lo, 11, 2)) {
        bool nbt = bits(A, 9, 1);
        uint32_t fmt = bits(A, 10, 3), cs = comp_size(fmt);
        float sc = fmt <= 1 ? 1.0f / 64 : fmt <= 3 ? 1.0f / 16384 : 1.0f;
        const uint8_t* q = nullptr;
        if (t == 1) {
            q = p;
            p += (nbt ? 9 : 3) * cs;
        } else if (nbt && bits(A, 31, 1)) {
            uint32_t i0 = index(t);
            index(t), index(t);
            q = from_array(1, i0, 3 * cs);
        } else {
            q = from_array(1, index(t), (nbt ? 9 : 3) * cs);
        }
        if (q)
            for (int k = 0; k < 3; ++k) nrm[k] = read_comp(q + k * cs, fmt, sc);
    }
    float col[2][4] = {{255, 255, 255, 255}, {255, 255, 255, 255}};
    for (int c = 0; c < 2; ++c)
        if (uint32_t t = bits(lo, 13 + 2 * c, 2)) {
            uint32_t fmt = bits(A, 14 + 4 * c, 3);
            if (const uint8_t* q = fetch(t, 2 + c, color_size(fmt))) read_color(q, fmt, col[c]);
        }
    const uint32_t tex_elem[8] = {bits(A, 21, 1), bits(B, 0, 1), bits(B, 9, 1), bits(B, 18, 1),
                                  bits(B, 27, 1), bits(C, 5, 1), bits(C, 14, 1), bits(C, 23, 1)};
    const uint32_t tex_fmt[8] = {bits(A, 22, 3), bits(B, 1, 3), bits(B, 10, 3), bits(B, 19, 3),
                                 bits(B, 28, 3), bits(C, 6, 3), bits(C, 15, 3), bits(C, 24, 3)};
    const uint32_t tex_frac[8] = {bits(A, 25, 5), bits(B, 4, 5), bits(B, 13, 5), bits(B, 22, 5),
                                  bits(C, 0, 5), bits(C, 9, 5), bits(C, 18, 5), bits(C, 27, 5)};
    float tc[8][2] = {};
    for (int i = 0; i < 8; ++i)
        if (uint32_t t = bits(hi, 2 * i, 2)) {
            uint32_t n = tex_elem[i] ? 2 : 1, fmt = tex_fmt[i], cs = comp_size(fmt);
            float sc = 1.0f / float(1u << tex_frac[i]);
            if (const uint8_t* q = fetch(t, 4 + i, n * cs))
                for (uint32_t k = 0; k < n; ++k) tc[i][k] = read_comp(q + k * cs, fmt, sc);
        }

    // Position: model -> view (position matrix), view -> clip (projection).
    const uint32_t pm = pnmtx * 4;
    float view[3];
    for (int r = 0; r < 3; ++r)
        view[r] = xfloat(pm + r * 4) * pos[0] + xfloat(pm + r * 4 + 1) * pos[1] + xfloat(pm + r * 4 + 2) * pos[2] +
                  xfloat(pm + r * 4 + 3);
    float pr[6];
    for (int i = 0; i < 6; ++i) pr[i] = as_float(xr(0x20 + i));
    if (xr(0x26) & 1) {  // orthographic
        v.clip[0] = pr[0] * view[0] + pr[1];
        v.clip[1] = pr[2] * view[1] + pr[3];
        v.clip[2] = pr[4] * view[2] + pr[5];
        v.clip[3] = 1.0f;
    } else {
        v.clip[0] = pr[0] * view[0] + pr[1] * view[2];
        v.clip[1] = pr[2] * view[1] + pr[3] * view[2];
        v.clip[2] = pr[4] * view[2] + pr[5];
        v.clip[3] = -view[2];
    }

    // Normal in view space, for lighting and texture generation.
    float vn[3];
    {
        const uint32_t nm = 0x400 + (pnmtx & 31) * 3;
        for (int r = 0; r < 3; ++r)
            vn[r] = xfloat(nm + r * 3) * nrm[0] + xfloat(nm + r * 3 + 1) * nrm[1] + xfloat(nm + r * 3 + 2) * nrm[2];
        float len = std::sqrt(vn[0] * vn[0] + vn[1] * vn[1] + vn[2] * vn[2]);
        if (len > 0)
            for (float& x : vn) x /= len;
    }

    // Colour channels: material colour, optionally lit.
    for (int ch = 0; ch < 2; ++ch) {
        for (int part = 0; part < 2; ++part) {  // 0: RGB, 1: alpha
            const uint32_t ctrl = xr(part ? 0x10 + ch : 0x0E + ch);
            const uint32_t mat_reg = xr(0x0C + ch), amb_reg = xr(0x0A + ch);
            const int k0 = part ? 3 : 0, k1 = part ? 4 : 3;
            for (int k = k0; k < k1; ++k) {
                float mat = (ctrl & 1) ? col[ch][k] : float((mat_reg >> (24 - 8 * k)) & 0xFF);
                if (!(ctrl & 2)) {
                    v.attr[ch * 4 + k] = mat;
                    continue;
                }
                float lit = (ctrl & 0x40) ? col[ch][k] : float((amb_reg >> (24 - 8 * k)) & 0xFF);
                const uint32_t mask = bits(ctrl, 2, 4) | bits(ctrl, 11, 4) << 4;
                const uint32_t diff = bits(ctrl, 7, 2), attn = bits(ctrl, 9, 2);
                for (int l = 0; l < 8; ++l) {
                    if (!(mask & (1u << l))) continue;
                    const uint32_t L = 0x600 + l * 16;
                    float lc = float((xf_[L + 3] >> (24 - 8 * k)) & 0xFF);
                    float cosatt[3] = {xfloat(L + 4), xfloat(L + 5), xfloat(L + 6)};
                    float distatt[3] = {xfloat(L + 7), xfloat(L + 8), xfloat(L + 9)};
                    float lpos[3] = {xfloat(L + 10), xfloat(L + 11), xfloat(L + 12)};
                    float ldir[3] = {xfloat(L + 13), xfloat(L + 14), xfloat(L + 15)};
                    float d[3] = {lpos[0] - view[0], lpos[1] - view[1], lpos[2] - view[2]};
                    float dist2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2], dist = std::sqrt(dist2);
                    if (dist > 0)
                        for (float& x : d) x /= dist;
                    float att = 1.0f;
                    if (attn == 3) {  // spotlight
                        float cs = std::max(0.0f, d[0] * ldir[0] + d[1] * ldir[1] + d[2] * ldir[2]);
                        float num = std::max(0.0f, cosatt[0] + cosatt[1] * cs + cosatt[2] * cs * cs);
                        float den = distatt[0] + distatt[1] * dist + distatt[2] * dist2;
                        att = den != 0 ? num / den : 0;
                    } else if (attn == 1) {  // specular
                        float ln = std::sqrt(lpos[0] * lpos[0] + lpos[1] * lpos[1] + lpos[2] * lpos[2]);
                        float s = 0;
                        if (ln > 0 && (vn[0] * lpos[0] + vn[1] * lpos[1] + vn[2] * lpos[2]) >= 0)
                            s = std::max(0.0f, vn[0] * ldir[0] + vn[1] * ldir[1] + vn[2] * ldir[2]);
                        float num = std::max(0.0f, cosatt[0] + cosatt[1] * s + cosatt[2] * s * s);
                        float den = distatt[0] + distatt[1] * s + distatt[2] * s * s;
                        att = den != 0 ? num / den : 0;
                        if (ln > 0)
                            for (int j = 0; j < 3; ++j) d[j] = lpos[j] / ln;
                    }
                    float nd = vn[0] * d[0] + vn[1] * d[1] + vn[2] * d[2];
                    float df = diff == 0 ? 1.0f : diff == 1 ? nd : std::max(0.0f, nd);
                    lit += lc * df * att;
                }
                lit = std::min(255.0f, std::max(0.0f, lit));
                v.attr[ch * 4 + k] = mat * lit / 255.0f;
            }
        }
    }

    // Texture coordinates.
    const int ntex = int(xr(0x3F) & 15);
    for (int i = 0; i < 8; ++i) {
        float* out = &v.attr[8 + 3 * i];
        out[0] = out[1] = 0, out[2] = 1;
        if (i >= ntex) continue;
        const uint32_t info = xr(0x40 + i);
        const uint32_t type = bits(info, 4, 3), src = bits(info, 7, 5);
        const bool stq = bits(info, 1, 1), abc1 = bits(info, 2, 1);
        if (type == 0) {
            float in[4] = {0, 0, 1, 1};
            if (src == 0) in[0] = pos[0], in[1] = pos[1], in[2] = pos[2];
            else if (src >= 1 && src <= 4) in[0] = nrm[0], in[1] = nrm[1], in[2] = nrm[2];
            else if (src >= 5 && src <= 12) in[0] = tc[src - 5][0], in[1] = tc[src - 5][1];
            if (!abc1) in[2] = 1;
            const uint32_t m = texmtx[i] * 4;
            float o[3];
            for (int r = 0; r < (stq ? 3 : 2); ++r)
                o[r] = xfloat(m + r * 4) * in[0] + xfloat(m + r * 4 + 1) * in[1] + xfloat(m + r * 4 + 2) * in[2] +
                       xfloat(m + r * 4 + 3) * in[3];
            out[0] = o[0], out[1] = o[1], out[2] = stq ? o[2] : 1.0f;
        } else if (type == 1) {  // emboss: the source coordinate (no bump offset)
            uint32_t s = bits(info, 12, 3);
            if (int(s) < i) out[0] = v.attr[8 + 3 * s], out[1] = v.attr[8 + 3 * s + 1], out[2] = v.attr[8 + 3 * s + 2];
        } else {  // colour as coordinates
            int ch = type == 2 ? 0 : 1;
            out[0] = v.attr[ch * 4] / 255.0f, out[1] = v.attr[ch * 4 + 1] / 255.0f;
        }
        if (xr(0x12) & 1) {  // post-transform ("dual texture") matrix
            const uint32_t post = xr(0x50 + i);
            float in[3] = {out[0], out[1], out[2]};
            if (!stq) in[2] = 1.0f;
            if (post & 0x100) {
                float len = std::sqrt(in[0] * in[0] + in[1] * in[1] + in[2] * in[2]);
                if (len > 0)
                    for (float& x : in) x /= len;
            }
            const uint32_t m = 0x500 + (post & 63) * 4;
            for (int r = 0; r < 3; ++r)
                out[r] = xfloat(m + r * 4) * in[0] + xfloat(m + r * 4 + 1) * in[1] + xfloat(m + r * 4 + 2) * in[2] +
                         xfloat(m + r * 4 + 3);
        }
    }
}

// ---------------------------------------------------------------------------
// Primitive assembly and clipping.

void Gpu::draw(uint8_t op, const uint8_t* data, uint32_t count) {
    const int vat = op & 7, prim = (op >> 3) & 7;
    const uint32_t vsize = vertex_size(vat);
    State& s = *st_;
    if (skip_) return;  // a frame that isn't drawn
    prepare();
    s.verts.resize(count);
    for (uint32_t i = 0; i < count; ++i) decode_vertex(data + size_t(i) * vsize, vat, s.verts[i]);
    if (gl()) {
        draw_gl(prim);
        s.batch.clear(), s.cur = nullptr;
        return;
    }
    const std::vector<Vtx>& v = s.verts;
    switch (prim) {
    case 0: case 1:  // quads
        for (uint32_t i = 0; i + 3 < count; i += 4) triangle(v[i], v[i + 1], v[i + 2]), triangle(v[i], v[i + 2], v[i + 3]);
        break;
    case 2:
        for (uint32_t i = 0; i + 2 < count; i += 3) triangle(v[i], v[i + 1], v[i + 2]);
        break;
    case 3:  // strip: every other triangle is reversed to keep the winding
        for (uint32_t i = 0; i + 2 < count; ++i)
            if (i & 1) triangle(v[i + 1], v[i], v[i + 2]);
            else triangle(v[i], v[i + 1], v[i + 2]);
        break;
    case 4:
        for (uint32_t i = 1; i + 1 < count; ++i) triangle(v[0], v[i], v[i + 1]);
        break;
    case 5:
        for (uint32_t i = 0; i + 1 < count; i += 2) line(v[i], v[i + 1]);
        break;
    case 6:
        for (uint32_t i = 0; i + 1 < count; ++i) line(v[i], v[i + 1]);
        break;
    default:
        for (uint32_t i = 0; i < count; ++i) point(v[i]);
        break;
    }
}

void Gpu::triangle(const Vtx& a, const Vtx& b, const Vtx& c) {
    // Clip against the near plane (z >= -w), w > 0 and a wide guard band in x and y.
    Vtx buf[2][12];
    int n = 3;
    buf[0][0] = a, buf[0][1] = b, buf[0][2] = c;
    auto dist = [](const Vtx& v, int plane) -> float {
        const float* p = v.clip;
        switch (plane) {
        case 0: return p[2] + p[3];
        case 1: return p[3] - 1e-5f;
        case 2: return 8 * p[3] - p[0];
        case 3: return 8 * p[3] + p[0];
        case 4: return 8 * p[3] - p[1];
        default: return 8 * p[3] + p[1];
        }
    };
    int cur = 0;
    for (int plane = 0; plane < 6; ++plane) {
        bool all_in = true;
        for (int i = 0; i < n; ++i)
            if (dist(buf[cur][i], plane) < 0) all_in = false;
        if (all_in) continue;
        int m = 0;
        for (int i = 0; i < n && m < 10; ++i) {
            const Vtx& p = buf[cur][i];
            const Vtx& q = buf[cur][(i + 1) % n];
            float dp = dist(p, plane), dq = dist(q, plane);
            if (dp >= 0) buf[cur ^ 1][m++] = p;
            if ((dp >= 0) != (dq >= 0)) {
                float t = dp / (dp - dq);
                Vtx& r = buf[cur ^ 1][m++];
                for (int k = 0; k < 4; ++k) r.clip[k] = p.clip[k] + (q.clip[k] - p.clip[k]) * t;
                for (int k = 0; k < kAttrs; ++k) r.attr[k] = p.attr[k] + (q.attr[k] - p.attr[k]) * t;
            }
        }
        cur ^= 1;
        n = m;
        if (n < 3) {
            ++stats_.clipped;
            return;
        }
    }
    Sv sv[12];
    for (int i = 0; i < n; ++i)
        if (!to_screen(buf[cur][i], sv[i])) return;
    for (int i = 1; i + 1 < n; ++i) raster(sv[0], sv[i], sv[i + 1], true);
}

bool Gpu::to_screen(const Vtx& v, Sv& o) const {
    if (!(v.clip[3] > 0)) return false;
    const float iw = 1.0f / v.clip[3];
    const float wd = as_float(xr(0x1A)), ht = as_float(xr(0x1B)), zr = as_float(xr(0x1C));
    const float xo = as_float(xr(0x1D)), yo = as_float(xr(0x1E)), fz = as_float(xr(0x1F));
    const float x = v.clip[0] * iw * wd + xo - st_->cur->offx;
    const float y = v.clip[1] * iw * ht + yo - st_->cur->offy;
    o.x = int64_t(std::llround(double(x) * 16.0));
    o.y = int64_t(std::llround(double(y) * 16.0));
    o.z = fz + v.clip[2] * iw * zr;
    o.iw = iw;
    for (int k = 0; k < st_->cur->nattr; ++k) o.attr[k] = v.attr[k] * iw;
    return true;
}

void Gpu::line(const Vtx& a, const Vtx& b) {
    Sv p, q;
    if (!to_screen(a, p) || !to_screen(b, q)) return;
    const float width = float(bits(bp_[0x22], 0, 8)) / 6.0f;
    double dx = double(q.x - p.x), dy = double(q.y - p.y), len = std::sqrt(dx * dx + dy * dy);
    if (len == 0) return;
    int64_t ox = int64_t(-dy / len * width * 8), oy = int64_t(dx / len * width * 8);  // half width, 1/16 px
    Sv c[4] = {p, p, q, q};
    c[0].x += ox, c[0].y += oy, c[1].x -= ox, c[1].y -= oy;
    c[2].x -= ox, c[2].y -= oy, c[3].x += ox, c[3].y += oy;
    raster(c[0], c[1], c[2], false), raster(c[0], c[2], c[3], false);
}

void Gpu::point(const Vtx& a) {
    Sv p;
    if (!to_screen(a, p)) return;
    const int64_t h = int64_t(float(bits(bp_[0x22], 8, 8)) / 6.0f * 8);
    Sv c[4] = {p, p, p, p};
    c[0].x -= h, c[0].y -= h, c[1].x += h, c[1].y -= h, c[2].x += h, c[2].y += h, c[3].x -= h, c[3].y += h;
    raster(c[0], c[1], c[2], false), raster(c[0], c[2], c[3], false);
}

// ---------------------------------------------------------------------------
// Rasterisation: exact edge functions on a 1/16-pixel grid, pixel centres at +0.5,
// a top-left style rule so shared edges are drawn once, perspective-correct
// attributes and screen-linear depth.

void Gpu::raster(const Sv& a, const Sv& b0, const Sv& c0, bool may_cull) {
    State& st = *st_;
    const DrawState& s = *st.cur;
    const Sv* v[3] = {&a, &b0, &c0};
    auto edge = [](const Sv& p, const Sv& q, int64_t x, int64_t y) {
        return (q.x - p.x) * (y - p.y) - (q.y - p.y) * (x - p.x);
    };
    int64_t area = edge(a, b0, c0.x, c0.y);
    if (area == 0) return;
    if (may_cull && s.cull) {
        // Clockwise on screen (positive area here) is the front face.
        bool back = area < 0;
        if (cull_flip() == 1) back = !back;
        bool culled = s.cull == 3 || (s.cull == 1 && back) || (s.cull == 2 && !back);
        if (cull_flip() == 2) culled = false;
        if (culled) {
            ++stats_.culled;
            return;
        }
    }
    if (area < 0) std::swap(v[1], v[2]), area = -area;
    const Sv &p0 = *v[0], &p1 = *v[1], &p2 = *v[2];
    int64_t minx = std::min({p0.x, p1.x, p2.x}), maxx = std::max({p0.x, p1.x, p2.x});
    int64_t miny = std::min({p0.y, p1.y, p2.y}), maxy = std::max({p0.y, p1.y, p2.y});
    Tri t;
    t.ds = &s;
    t.x0 = int(std::max<int64_t>(s.sx0, (minx - 8 + 15) >> 4)), t.x1 = int(std::min<int64_t>(s.sx1, (maxx - 8) >> 4));
    t.y0 = int(std::max<int64_t>(s.sy0, (miny - 8 + 15) >> 4)), t.y1 = int(std::min<int64_t>(s.sy1, (maxy - 8) >> 4));
    ++stats_.triangles;
    if (t.x0 > t.x1 || t.y0 > t.y1) {
        ++stats_.offscreen;
        return;
    }
    auto owns = [](const Sv& p, const Sv& q) {
        int64_t dx = q.x - p.x, dy = q.y - p.y;
        return dy > 0 || (dy == 0 && dx < 0);
    };
    t.p[0] = p0, t.p[1] = p1, t.p[2] = p2;
    t.bias[0] = owns(p1, p2) ? 0 : -1, t.bias[1] = owns(p2, p0) ? 0 : -1, t.bias[2] = owns(p0, p1) ? 0 : -1;
    t.inv_area = 1.0 / double(area);
    // Value = A2 + b0 (A0 - A2) + b1 (A1 - A2); b0 and b1 change by these per pixel in x.
    const double db0 = double(-(p2.y - p1.y) * 16) * t.inv_area, db1 = double(-(p0.y - p2.y) * 16) * t.inv_area;
    auto plane = [&](int k, float a0, float a1, float a2) {
        t.d0[k] = a0 - a2, t.d1[k] = a1 - a2;
        t.dx[k] = float(db0 * t.d0[k] + db1 * t.d1[k]);
    };
    plane(0, p0.z, p1.z, p2.z);
    plane(1, p0.iw, p1.iw, p2.iw);
    for (int k = 0; k < s.nattr; ++k) plane(2 + k, p0.attr[k], p1.attr[k], p2.attr[k]);
    st.tris.push_back(t);
}

// Fills the triangles collected so far, from any number of draws, in order: on the
// calling thread when they are small, otherwise spread over the worker threads by
// rows. Called before anything that reads or depends on the EFB or on finished
// drawing (copies, draw-done, tokens).
void Gpu::flush() {
    State& s = *st_;
    if (s.tris.empty()) {
        s.batch.clear(), s.cur = nullptr;
        return;
    }
    const auto started = std::chrono::steady_clock::now();
    uint64_t area = 0;
    for (const Tri& t : s.tris) area += uint64_t(t.x1 - t.x0 + 1) * uint64_t(t.y1 - t.y0 + 1);
    if (!s.pool) s.pool.reset(new Pool(render_threads()));
    const int n = s.pool->size();
    uint64_t counts[3] = {};  // written, failed depth, failed alpha
    if (n <= 1 || area < 4096) {
        for (const Tri& t : s.tris) fill(&t, 0, kEfbHeight - 1, counts);
    } else {
        // Bands of rows are handed out one at a time, so fast and slow cores (or a
        // busy one) each take as many as they can; within a band triangles keep
        // their order.
        constexpr int kBand = 16;
        const int bands = (kEfbHeight + kBand - 1) / kBand;
        std::atomic<int> next{0};
        std::atomic<uint64_t> total[3] = {{0}, {0}, {0}};
        const std::function<void(int)> job = [&](int) {
            uint64_t local[3] = {};
            for (int b; (b = next++) < bands;) {
                const int y0 = b * kBand, y1 = y0 + kBand - 1;
                for (const Tri& t : s.tris)
                    if (t.y1 >= y0 && t.y0 <= y1) fill(&t, y0, y1, local);
            }
            for (int i = 0; i < 3; ++i) total[i] += local[i];
        };
        s.pool->run(job);
        for (int i = 0; i < 3; ++i) counts[i] = total[i].load();
    }
    stats_.pixels += counts[0], stats_.z_rejected += counts[1], stats_.alpha_rejected += counts[2];
    fill_us_ += uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count());
    s.tris.clear();
    s.batch.clear(), s.cur = nullptr;
}

// Fills the rows of one triangle between `row0` and `row1`: for each row, the exact
// span of covered pixels, then values stepped along it.
void Gpu::fill(const void* tri, int row0, int row1, uint64_t* counts) {
    const Tri& t = *static_cast<const Tri*>(tri);
    const Sv &p0 = t.p[0], &p1 = t.p[1], &p2 = t.p[2];
    const DrawState& ds = *t.ds;
    const int na = ds.nattr, nv = na + 2;
    auto edge = [](const Sv& p, const Sv& q, int64_t x, int64_t y) {
        return (q.x - p.x) * (y - p.y) - (q.y - p.y) * (x - p.x);
    };
    const int64_t step[3] = {-(p2.y - p1.y) * 16, -(p0.y - p2.y) * 16, -(p1.y - p0.y) * 16};
    float val[kAttrs + 2], attr[kAttrs];
    const bool half = half_;
    for (int y = std::max(t.y0, row0); y <= std::min(t.y1, row1); ++y) {
        if (half && (y & 1)) continue;
        const int64_t py = int64_t(y) * 16 + 8, px = int64_t(t.x0) * 16 + 8;
        int64_t w[3] = {edge(p1, p2, px, py), edge(p2, p0, px, py), edge(p0, p1, px, py)};
        int64_t kmin = 0, kmax = t.x1 - t.x0;
        for (int e = 0; e < 3 && kmin <= kmax; ++e) {
            const int64_t v = w[e] + t.bias[e], st = step[e];
            if (st == 0) {
                if (v < 0) kmin = kmax + 1;
            } else if (st > 0) {
                kmin = std::max(kmin, -floor_div(v, st));  // smallest k with v + st k >= 0
            } else {
                kmax = std::min(kmax, floor_div(v, -st));
            }
        }
        if (half && ((t.x0 + kmin) & 1)) ++kmin;
        if (kmin > kmax) continue;
        const double b0 = double(w[0] + step[0] * kmin) * t.inv_area, b1 = double(w[1] + step[1] * kmin) * t.inv_area;
        const float base[2] = {p2.z, p2.iw};
        for (int k = 0; k < nv; ++k) {
            const float a2 = k < 2 ? base[k] : p2.attr[k - 2];
            val[k] = float(a2 + b0 * t.d0[k] + b1 * t.d1[k]);
        }
        // Fixed-length loops (padded to 16 or 34 values) so the compiler can vectorise them.
        auto span = [&](auto n) {
            constexpr int N = decltype(n)::value;
            alignas(16) float v[N], dx[N];
            const int64_t kstep = half ? 2 : 1;
            for (int j = 0; j < N; ++j) v[j] = j < nv ? val[j] : 0.0f, dx[j] = j < nv ? t.dx[j] * float(kstep) : 0.0f;
            for (int64_t k = kmin; k <= kmax; k += kstep) {
                const float rw = v[1] != 0 ? 1.0f / v[1] : 0.0f;
                for (int j = 0; j < N - 2; ++j) attr[j] = v[2 + j] * rw;
                ++counts[shade(ds, t.x0 + int(k), y, v[0], attr)];
                for (int j = 0; j < N; ++j) v[j] += dx[j];
            }
        };
        if (nv <= 16) span(std::integral_constant<int, 16>());
        else span(std::integral_constant<int, kAttrs + 2>());
    }
}

// ---------------------------------------------------------------------------
// Per-draw state.

void Gpu::prepare() {
    State& st = *st_;
    if (st.tris.size() > 50000 || st.batch.size() > 4096) flush();
    if (textures_.size() > 4096) textures_.clear();  // waiting draws hold their own textures
    DrawState& s = st.batch.emplace_back();
    st.cur = &s;
    const uint32_t gen = bp_[0x00];
    s.nstages = int(bits(gen, 10, 4)) + 1;
    s.nind = int(bits(gen, 16, 3));
    if (s.nind > 4) s.nind = 4;
    ++stats_.draws;
    if (bits(gen, 16, 3)) ++stats_.indirect_draws;  // indirect texture stages: not drawn yet
    {
        bool ind = false;
        for (int i = 0; i < s.nstages; ++i) ind |= (bp_[0x10 + i] & 0x1FFFFF) != 0;
        if (ind) ++stats_.indirect_draws;
    }
    if (bits(bp_[0xF1], 21, 3)) ++stats_.fog_draws;  // fog: not applied yet
    s.ntex = int(xr(0x3F) & 15);
    if (s.ntex > 8) s.ntex = 8;
    s.nattr = 8 + 3 * s.ntex;
    s.cull = int(bits(gen, 14, 2));
    // Scissor (with the 342 offset the hardware uses) and the offset of the EFB in it.
    const uint32_t ox = bits(bp_[0x59], 0, 10) * 2, oy = bits(bp_[0x59], 10, 10) * 2;
    s.offx = float(ox), s.offy = float(oy);
    s.sx0 = std::max(0, int(bits(bp_[0x20], 12, 11)) - int(ox));
    s.sy0 = std::max(0, int(bits(bp_[0x20], 0, 11)) - int(oy));
    s.sx1 = std::min(kEfbWidth - 1, int(bits(bp_[0x21], 12, 11)) - int(ox));
    s.sy1 = std::min(kEfbHeight - 1, int(bits(bp_[0x21], 0, 11)) - int(oy));
    const uint32_t zm = bp_[0x40];
    s.ztest = zm & 1, s.zwrite = (zm & 1) && (zm & 0x10), s.zfunc = int(bits(zm, 1, 3));
    s.early_z = bp_[0x43] & 0x40;
    s.efb_alpha = (bp_[0x43] & 7) == 1;
    s.blend = bp_[0x41], s.alpha_func = bp_[0xF3], s.dst_alpha = bp_[0x42];
    // Alpha test that always passes: early depth is then the same as late.
    {
        uint32_t af = s.alpha_func, c0 = bits(af, 16, 3), c1 = bits(af, 19, 3), logic = bits(af, 22, 2);
        s.trivial_alpha = (logic == 0 && c0 == 7 && c1 == 7) || (logic == 1 && (c0 == 7 || c1 == 7));
    }

    // Swap tables from the KSEL registers.
    int swap[4][4];
    for (int t = 0; t < 4; ++t) {
        uint32_t k0 = bp_[0xF6 + 2 * t], k1 = bp_[0xF7 + 2 * t];
        swap[t][0] = int(bits(k0, 0, 2)), swap[t][1] = int(bits(k0, 2, 2));
        swap[t][2] = int(bits(k1, 0, 2)), swap[t][3] = int(bits(k1, 2, 2));
    }
    auto konst_rgb = [&](uint32_t sel, int out[3]) {
        static const int frac[8] = {255, 223, 191, 159, 128, 96, 64, 32};
        if (sel < 8) {
            out[0] = out[1] = out[2] = frac[sel];
        } else if (sel >= 12 && sel < 16) {
            for (int k = 0; k < 3; ++k) out[k] = konst_[sel - 12][k];
        } else if (sel >= 16) {
            int comp = int((sel - 16) / 4), reg = int((sel - 16) % 4);
            out[0] = out[1] = out[2] = konst_[reg][comp];
        } else {
            out[0] = out[1] = out[2] = 0;
        }
    };
    auto konst_a = [&](uint32_t sel) -> int {
        static const int frac[8] = {255, 223, 191, 159, 128, 96, 64, 32};
        if (sel < 8) return frac[sel];
        if (sel >= 16) return konst_[(sel - 16) % 4][(sel - 16) / 4];
        return 0;
    };
    std::memcpy(s.bank, tev_reg_, sizeof tev_reg_);
    for (int k = 0; k < 4; ++k)
        s.bank[kRowTex][k] = s.bank[kRowRas][k] = 0, s.bank[kRowOne][k] = 255, s.bank[kRowHalf][k] = 128, s.bank[kRowZero][k] = 0;
    s.bank_rows = kRowKonst + s.nstages;
    for (int i = 0; i < s.nstages; ++i) {
        Stage& g = s.stage[i];
        const uint32_t ce = bp_[0xC0 + 2 * i], ae = bp_[0xC1 + 2 * i];
        g.cd = int(bits(ce, 0, 4)), g.cc = int(bits(ce, 4, 4)), g.cb = int(bits(ce, 8, 4)), g.ca = int(bits(ce, 12, 4));
        g.cbias = int(bits(ce, 16, 2)), g.csub = int(bits(ce, 18, 1)), g.cclamp = int(bits(ce, 19, 1));
        g.cshift = int(bits(ce, 20, 2)), g.cdest = int(bits(ce, 22, 2));
        g.ad = int(bits(ae, 4, 3)), g.ac = int(bits(ae, 7, 3)), g.ab = int(bits(ae, 10, 3)), g.aa = int(bits(ae, 13, 3));
        g.abias = int(bits(ae, 16, 2)), g.asub = int(bits(ae, 18, 1)), g.aclamp = int(bits(ae, 19, 1));
        g.ashift = int(bits(ae, 20, 2)), g.adest = int(bits(ae, 22, 2));
        std::memcpy(g.ras_swap, swap[bits(ae, 0, 2)], sizeof g.ras_swap);
        std::memcpy(g.tex_swap, swap[bits(ae, 2, 2)], sizeof g.tex_swap);
        const uint32_t ks = bp_[0xF6 + i / 2];
        konst_rgb(bits(ks, (i & 1) ? 14 : 4, 5), g.kc);
        g.ka = konst_a(bits(ks, (i & 1) ? 19 : 9, 5));
        const uint32_t tref = bp_[0x28 + i / 2] >> ((i & 1) ? 12 : 0);
        const int map = int(bits(tref, 0, 3));
        g.texcoord = int(bits(tref, 3, 3));
        const uint32_t chan = bits(tref, 7, 3);
        g.chan = chan == 0 ? 0 : chan == 1 ? 1 : -1;
        g.bump = chan == 5 ? 1 : chan == 6 ? 2 : 0;
        {
            const uint32_t ti = bp_[0x10 + i];
            g.ind_on = (ti & 0x1FFFFF) != 0 && s.nind > 0;
            g.ind_bt = int(bits(ti, 0, 2)), g.ind_fmt = int(bits(ti, 2, 2)), g.ind_bias = int(bits(ti, 4, 3));
            g.ind_bs = int(bits(ti, 7, 2)), g.ind_mid = int(bits(ti, 9, 4)), g.ind_sw = int(bits(ti, 13, 3));
            g.ind_tw = int(bits(ti, 16, 3)), g.ind_addprev = bits(ti, 20, 1);
            s.any_ind |= g.ind_on;
        }
        g.cbias_v = g.cbias == 1 ? 128 : g.cbias == 2 ? -128 : 0;
        g.abias_v = g.abias == 1 ? 128 : g.abias == 2 ? -128 : 0;
        const int krow = kRowKonst + i;
        s.bank[krow][0] = g.kc[0], s.bank[krow][1] = g.kc[1], s.bank[krow][2] = g.kc[2], s.bank[krow][3] = g.ka;
        const int csel[4] = {g.ca, g.cb, g.cc, g.cd};
        for (int j = 0; j < 4; ++j) {
            const int sel = csel[j];
            int row, rep;
            if (sel < 8) row = sel / 2, rep = sel & 1;
            else if (sel < 12) row = sel < 10 ? kRowTex : kRowRas, rep = sel & 1;
            else row = sel == 12 ? kRowOne : sel == 13 ? kRowHalf : sel == 14 ? krow : kRowZero, rep = 0;
            g.in[j] = row * 4 + (rep ? 3 : 0), g.step[j] = rep ? 0 : 1;
        }
        const int asel[4] = {g.aa, g.ab, g.ac, g.ad};
        for (int j = 0; j < 4; ++j) {
            const int sel = asel[j];
            const int row = sel < 4 ? sel : sel == 4 ? kRowTex : sel == 5 ? kRowRas : sel == 6 ? krow : kRowZero;
            g.ain[j] = row * 4 + 3;
        }
        g.tex_swapped = !(g.tex_swap[0] == 0 && g.tex_swap[1] == 1 && g.tex_swap[2] == 2 && g.tex_swap[3] == 3);
        g.tex = nullptr, g.hold.reset();
        g.map = map;
        if (bits(tref, 6, 1)) {
            g.hold = texture(map);
            g.tex = g.hold.get();
            if (g.tex && !g.tex->width) g.tex = nullptr;
            const uint32_t mode0 = bp_[0x80 + (map < 4 ? map : 0x20 + map - 4)];
            g.wrap_s = int(bits(mode0, 0, 2)), g.wrap_t = int(bits(mode0, 2, 2));
            g.linear = bits(mode0, 4, 1);
            g.ssize = float(bits(bp_[0x30 + 2 * g.texcoord], 0, 16) + 1);
            g.tsize = float(bits(bp_[0x31 + 2 * g.texcoord], 0, 16) + 1);
        } else {
            g.ssize = float(bits(bp_[0x30 + 2 * g.texcoord], 0, 16) + 1);
            g.tsize = float(bits(bp_[0x31 + 2 * g.texcoord], 0, 16) + 1);
        }
    }
    // Indirect texture lookups and matrices.
    for (int n = 0; n < s.nind; ++n) {
        IndLookup& l = s.ind[n];
        const int map = int(bits(bp_[0x27], 6 * n, 3));
        l.coord = int(bits(bp_[0x27], 6 * n + 3, 3));
        l.map = map;
        const uint32_t ss = bp_[0x25 + n / 2] >> ((n & 1) ? 8 : 0);
        l.shift_s = int(bits(ss, 0, 4)), l.shift_t = int(bits(ss, 4, 4));
        l.hold = texture(map);
        l.tex = l.hold.get();
        if (l.tex && !l.tex->width) l.tex = nullptr;
        const uint32_t mode0 = bp_[0x80 + (map < 4 ? map : 0x20 + map - 4)];
        l.wrap_s = int(bits(mode0, 0, 2)), l.wrap_t = int(bits(mode0, 2, 2)), l.linear = bits(mode0, 4, 1);
        l.ssize = float(bits(bp_[0x30 + 2 * l.coord], 0, 16) + 1);
        l.tsize = float(bits(bp_[0x31 + 2 * l.coord], 0, 16) + 1);
    }
    for (int m = 0; m < 3; ++m) {
        const uint32_t a = bp_[0x06 + 3 * m], b = bp_[0x07 + 3 * m], c = bp_[0x08 + 3 * m];
        s.ind_mtx[m][0] = sext11(bits(a, 0, 11)), s.ind_mtx[m][1] = sext11(bits(b, 0, 11)), s.ind_mtx[m][2] = sext11(bits(c, 0, 11));
        s.ind_mtx[m][3] = sext11(bits(a, 11, 11)), s.ind_mtx[m][4] = sext11(bits(b, 11, 11)), s.ind_mtx[m][5] = sext11(bits(c, 11, 11));
        s.ind_shift[m] = 17 - int(bits(a, 22, 2) | bits(b, 22, 2) << 2 | bits(c, 22, 2) << 4);
    }
    // Fog.
    {
        auto fog_float = [](uint32_t v) {  // 11-bit mantissa, 8-bit exponent, sign
            return as_float(bits(v, 19, 1) << 31 | bits(v, 11, 8) << 23 | bits(v, 0, 11) << 12);
        };
        const uint32_t f3 = bp_[0xF1];
        s.fog_sel = int(bits(f3, 21, 3));
        s.fog_ortho = bits(f3, 20, 1);
        s.fog_a = fog_float(bp_[0xEE]), s.fog_c = fog_float(f3);
        s.fog_bmag = int(bp_[0xEF] & 0xFFFFFF), s.fog_bshift = int(bits(bp_[0xF0], 0, 5));
        s.fog_col[0] = int(bits(bp_[0xF2], 16, 8)), s.fog_col[1] = int(bits(bp_[0xF2], 8, 8)), s.fog_col[2] = int(bits(bp_[0xF2], 0, 8));
    }
}

// ---------------------------------------------------------------------------
// Textures.

std::shared_ptr<const Gpu::Texture> Gpu::texture(int map) {
    const int o = map < 4 ? map : 0x20 + map - 4;
    const uint32_t img0 = bp_[0x88 + o], img3 = bp_[0x94 + o], tlut = bp_[0x98 + o];
    const int w = int(bits(img0, 0, 10)) + 1, h = int(bits(img0, 10, 10)) + 1;
    const uint32_t fmt = bits(img0, 20, 4), addr = (img3 & 0xFFFFFF) << 5;
    const uint32_t tl_off = (tlut & 0x3FF) << 9, tl_fmt = bits(tlut, 10, 2);
    const bool paletted = fmt == 8 || fmt == 9 || fmt == 10;
    const uint32_t pal_entries = fmt == 8 ? 16 : fmt == 9 ? 256 : 16384;
    uint64_t key = 1469598103934665603ull;
    const uint32_t desc[4] = {addr, img0, paletted ? tlut : 0, 0};
    key = fnv(key, desc, sizeof desc);
    if (paletted) key = fnv(key, &tmem_[std::min<size_t>(tl_off, tmem_.size() - 2 * pal_entries)], 2 * pal_entries);
    const Block bl = block_of(fmt);
    const int bx_n = (w + bl.w - 1) / bl.w, by_n = (h + bl.h - 1) / bl.h;
    const size_t bytes = size_t(bx_n) * size_t(by_n) * size_t(bl.bytes);
    const uint8_t* src = memory ? memory(addr, uint32_t(bytes)) : nullptr;
    // The game invalidates texture memory often (every frame); a texture whose
    // bytes have not changed since it was decoded is used again.
    TexEntry& e = textures_[key];
    if (e.tex && e.gen == tex_gen_) return e.tex;
    const uint64_t content = src ? hash_words(src, bytes) : 0;
    if (e.tex && e.hash == content) {
        e.gen = tex_gen_;
        return e.tex;
    }
    // Draws still waiting to be filled keep the old version alive.
    auto fresh = std::make_shared<Texture>();
    e.tex = fresh, e.gen = tex_gen_, e.hash = content;
    Texture& t = *fresh;
    ++stats_.textures_decoded;
    t.width = w, t.height = h;
    t.texels.assign(size_t(w) * h, Rgba{255, 0, 255, 255});
    if (!src) return e.tex;
    auto pal = [&](uint32_t i) -> Rgba {
        size_t at = (size_t(tl_off) + 2 * size_t(i)) & (tmem_.size() - 2);
        uint32_t v = be16(&tmem_[at]);
        if (tl_fmt == 0) return {uint8_t(v), uint8_t(v), uint8_t(v), uint8_t(v >> 8)};
        if (tl_fmt == 1) return from565(v);
        return from5a3(v);
    };
    auto put = [&](int x, int y, Rgba c) {
        if (x < w && y < h) t.texels[size_t(y) * w + x] = c;
    };
    for (int by = 0; by < by_n; ++by)
        for (int bx = 0; bx < bx_n; ++bx, src += bl.bytes) {
            const int X = bx * bl.w, Y = by * bl.h;
            switch (fmt) {
            case 0: case 8:  // I4, C4
                for (int i = 0; i < 64; ++i) {
                    uint32_t n = (src[i / 2] >> ((i & 1) ? 0 : 4)) & 15;
                    put(X + i % 8, Y + i / 8, fmt == 0 ? Rgba{ex4(n), ex4(n), ex4(n), ex4(n)} : pal(n));
                }
                break;
            case 1: case 9:  // I8, C8
                for (int i = 0; i < 32; ++i)
                    put(X + i % 8, Y + i / 8, fmt == 1 ? Rgba{src[i], src[i], src[i], src[i]} : pal(src[i]));
                break;
            case 2:  // IA4
                for (int i = 0; i < 32; ++i) {
                    uint8_t in = ex4(src[i] & 15), al = ex4(src[i] >> 4);
                    put(X + i % 8, Y + i / 8, {in, in, in, al});
                }
                break;
            case 3:  // IA8
                for (int i = 0; i < 16; ++i) put(X + i % 4, Y + i / 4, {src[2 * i + 1], src[2 * i + 1], src[2 * i + 1], src[2 * i]});
                break;
            case 4:
                for (int i = 0; i < 16; ++i) put(X + i % 4, Y + i / 4, from565(be16(src + 2 * i)));
                break;
            case 5:
                for (int i = 0; i < 16; ++i) put(X + i % 4, Y + i / 4, from5a3(be16(src + 2 * i)));
                break;
            case 6:  // RGBA8: AR pairs, then GB pairs
                for (int i = 0; i < 16; ++i)
                    put(X + i % 4, Y + i / 4, {src[2 * i + 1], src[32 + 2 * i], src[32 + 2 * i + 1], src[2 * i]});
                break;
            case 10:  // C14X2
                for (int i = 0; i < 16; ++i) put(X + i % 4, Y + i / 4, pal(be16(src + 2 * i) & 0x3FFF));
                break;
            case 14:  // CMPR: four 4x4 DXT1-style sub-blocks
                for (int sb = 0; sb < 4; ++sb) {
                    const uint8_t* q = src + 8 * sb;
                    uint32_t c0 = be16(q), c1 = be16(q + 2);
                    Rgba p[4] = {from565(c0), from565(c1), {}, {}};
                    if (c0 > c1) {
                        for (int k = 0; k < 3; ++k) {
                            int a0 = (&p[0].r)[k], a1 = (&p[1].r)[k];
                            (&p[2].r)[k] = uint8_t((2 * a0 + a1) / 3);
                            (&p[3].r)[k] = uint8_t((a0 + 2 * a1) / 3);
                        }
                        p[2].a = p[3].a = 255;
                    } else {
                        for (int k = 0; k < 3; ++k) (&p[2].r)[k] = uint8_t(((&p[0].r)[k] + (&p[1].r)[k]) / 2);
                        p[2].a = 255;
                        p[3] = {0, 0, 0, 0};
                    }
                    for (int i = 0; i < 16; ++i) {
                        uint32_t idx = (q[4 + i / 4] >> (6 - 2 * (i % 4))) & 3;
                        put(X + (sb & 1) * 4 + i % 4, Y + (sb >> 1) * 4 + i / 4, p[idx]);
                    }
                }
                break;
            default:
                ++stats_.unknown_textures;
                break;  // unknown format: magenta
            }
        }
    return e.tex;
}

namespace {
inline int wrap(int i, int n, int mode) {
    if (mode == 0) return i < 0 ? 0 : i >= n ? n - 1 : i;
    if ((n & (n - 1)) == 0) {  // power of two (the usual case): no division
        if (mode == 1) return i & (n - 1);
        int m = i & (2 * n - 1);
        return m < n ? m : 2 * n - 1 - m;
    }
    if (mode == 1) {
        i %= n;
        return i < 0 ? i + n : i;
    }
    if (mode == 2) {
        int p = 2 * n, m = i % p;
        if (m < 0) m += p;
        return m < n ? m : p - 1 - m;
    }
    return i < 0 ? 0 : i >= n ? n - 1 : i;
}
// Texel position in 1/256 texel, floored; clamped so far-off coordinates stay in range.
inline int fixed8(float v) {
    v = v < -4.0e6f ? -4.0e6f : v > 4.0e6f ? 4.0e6f : v;
    float f = v * 256.0f;
    int i = int(f);
    return (float(i) > f) ? i - 1 : i;
}
inline int div255(int x) { return (x + 128 + ((x + 128) >> 8)) >> 8; }

// A texel at (U, V) in 1/256 texel, nearest or bilinear.
inline void sample(const Gpu::Texture& t, int U, int V, int ws, int wt, bool linear, int* out) {
    if (!linear) {
        const int iu = wrap(U >> 8, t.width, ws), iv = wrap(V >> 8, t.height, wt);
        const Rgba c = t.texels[size_t(iv) * t.width + iu];
        out[0] = c.r, out[1] = c.g, out[2] = c.b, out[3] = c.a;
        return;
    }
    U -= 128, V -= 128;
    const int iu = U >> 8, iv = V >> 8, wu = U & 255, wv = V & 255;
    const int u0 = wrap(iu, t.width, ws), u1 = wrap(iu + 1, t.width, ws);
    const int v0 = wrap(iv, t.height, wt), v1 = wrap(iv + 1, t.height, wt);
    const Rgba &a = t.texels[size_t(v0) * t.width + u0], &b = t.texels[size_t(v0) * t.width + u1];
    const Rgba &c2 = t.texels[size_t(v1) * t.width + u0], &d = t.texels[size_t(v1) * t.width + u1];
    for (int k = 0; k < 4; ++k) {
        const int top = (&a.r)[k] * (256 - wu) + (&b.r)[k] * wu;
        const int bot = (&c2.r)[k] * (256 - wu) + (&d.r)[k] * wu;
        out[k] = (top * (256 - wv) + bot * wv + 32768) >> 16;
    }
}
// A texture coordinate in 1/128 texel (as the indirect unit works), saturated.
inline int fixed7(float v) {
    v = v < -8.0e6f ? -8.0e6f : v > 8.0e6f ? 8.0e6f : v;
    return int(std::floor(v * 128.0f));
}
// Wraps an indirect coordinate: off, 256, 128, 64, 32, 16 texels, or 0.
inline int ind_wrap(int c, int mode) {
    if (mode == 0) return c;
    if (mode >= 6) return 0;
    return c & ((256 >> (mode - 1) << 7) - 1);
}
}  // namespace

// ---------------------------------------------------------------------------
// Pixels: texture lookup, colour combining (TEV), alpha test, depth, blending.

int Gpu::shade(const DrawState& s, int x, int y, float zf, const float* attr) {
    const size_t at = size_t(y) * kEfbWidth + size_t(x);
    const uint32_t z = zf <= 0 ? 0 : zf >= 16777215.0f ? 0xFFFFFF : uint32_t(zf);
    const bool early = s.ztest && (s.early_z || s.trivial_alpha);
    if (early) {
        if (!compare(s.zfunc, z, depth_[at])) return 1;
    }
    // The TEV's inputs as one bank of 4-component rows, so that each stage input is
    // a fixed position (and a stride of 0 to repeat alpha). See Stage.
    int bank[kBankRows][4];
    std::memcpy(bank, s.bank, sizeof(int) * 4 * size_t(s.bank_rows));
    int ras_all[4][4];
    for (int c = 0; c < 2; ++c)
        for (int k = 0; k < 4; ++k) ras_all[c][k] = clamp255(int(attr[4 * c + k] + 0.5f));
    for (int k = 0; k < 4; ++k) ras_all[2][k] = 0;
    int* const flat = &bank[0][0];
    // Indirect lookups: their alpha, blue and green offset later stages' coordinates.
    int indmap[4][3] = {};
    int tev_s = 0, tev_t = 0;  // the coordinate of the previous stage, 1/128 texel
    if (s.any_ind)
        for (int n = 0; n < s.nind; ++n) {
            const IndLookup& l = s.ind[n];
            if (!l.tex) continue;
            const float* tc = &attr[8 + 3 * l.coord];
            const float q = tc[2] != 0 ? tc[2] : 1.0f;
            const int S = fixed7(tc[0] / q * l.ssize) >> l.shift_s, T = fixed7(tc[1] / q * l.tsize) >> l.shift_t;
            int c[4];
            sample(*l.tex, S * 2, T * 2, l.wrap_s, l.wrap_t, l.linear, c);
            indmap[n][0] = c[3], indmap[n][1] = c[2], indmap[n][2] = c[1];
        }

    for (int i = 0; i < s.nstages; ++i) {
        const Stage& g = s.stage[i];
        int* tex = bank[kRowTex];
        tex[0] = tex[1] = tex[2] = tex[3] = 255;
        int bump = 0;
        if (s.any_ind) {
            // Regular coordinate of this stage, then the indirect offset (Dolphin's model).
            const float* tc = &attr[8 + 3 * g.texcoord];
            const float q = tc[2] != 0 ? tc[2] : 1.0f;
            const int us = fixed7(tc[0] / q * g.ssize), ut = fixed7(tc[1] / q * g.tsize);
            if (g.ind_on) {
                static const int fmt_mask[4] = {255, 31, 15, 7}, bump_mask[4] = {248, 224, 240, 248};
                const int* im = indmap[g.ind_bt];
                int ic[3];
                for (int k = 0; k < 3; ++k) {
                    ic[k] = im[k] & fmt_mask[g.ind_fmt];
                    if (g.ind_bias & (1 << k)) ic[k] += g.ind_fmt == 0 ? -128 : 1;
                }
                if (g.ind_bs) bump = im[g.ind_bs - 1] & bump_mask[g.ind_fmt];
                int64_t ts = 0, tt = 0;
                const int m = g.ind_mid & 3;
                if (m) {
                    const int* mx = s.ind_mtx[m - 1];
                    int shift = s.ind_shift[m - 1];
                    if ((g.ind_mid & 12) == 0) {
                        ts = (int64_t(mx[0]) * ic[0] + int64_t(mx[1]) * ic[1] + int64_t(mx[2]) * ic[2]) >> 3;
                        tt = (int64_t(mx[3]) * ic[0] + int64_t(mx[4]) * ic[1] + int64_t(mx[5]) * ic[2]) >> 3;
                    } else {
                        const int k = (g.ind_mid & 12) == 4 ? 0 : 1;
                        ts = (int64_t(us) * ic[k]) >> 8, tt = (int64_t(ut) * ic[k]) >> 8;
                    }
                    if (shift >= 0) ts >>= shift, tt >>= shift;
                    else ts <<= -shift, tt <<= -shift;
                }
                const int ws = ind_wrap(us, g.ind_sw) + int(ts), wt = ind_wrap(ut, g.ind_tw) + int(tt);
                if (g.ind_addprev) tev_s += ws, tev_t += wt;
                else tev_s = ws, tev_t = wt;
                tev_s = int32_t(uint32_t(tev_s) << 8) >> 8, tev_t = int32_t(uint32_t(tev_t) << 8) >> 8;  // 24 bits
            } else {
                tev_s = us, tev_t = ut;
            }
        }
        if (g.tex && s.any_ind) {
            sample(*g.tex, tev_s * 2, tev_t * 2, g.wrap_s, g.wrap_t, g.linear, tex);
            if (g.tex_swapped) {
                const int t0 = tex[g.tex_swap[0]], t1 = tex[g.tex_swap[1]], t2 = tex[g.tex_swap[2]], t3 = tex[g.tex_swap[3]];
                tex[0] = t0, tex[1] = t1, tex[2] = t2, tex[3] = t3;
            }
        } else if (g.tex) {
            const Texture& t = *g.tex;
            const float* tc = &attr[8 + 3 * g.texcoord];
            const float q = tc[2] != 0 ? tc[2] : 1.0f;
            const float u = tc[0] / q * g.ssize, v = tc[1] / q * g.tsize;
            if (!g.linear) {
                const int iu = wrap(fixed8(u) >> 8, t.width, g.wrap_s), iv = wrap(fixed8(v) >> 8, t.height, g.wrap_t);
                const Rgba c = t.texels[size_t(iv) * t.width + iu];
                tex[0] = c.r, tex[1] = c.g, tex[2] = c.b, tex[3] = c.a;
            } else {
                const int U = fixed8(u - 0.5f), V = fixed8(v - 0.5f);
                const int iu = U >> 8, iv = V >> 8, wu = U & 255, wv = V & 255;
                const int u0 = wrap(iu, t.width, g.wrap_s), u1 = wrap(iu + 1, t.width, g.wrap_s);
                const int v0 = wrap(iv, t.height, g.wrap_t), v1 = wrap(iv + 1, t.height, g.wrap_t);
                const Rgba &a = t.texels[size_t(v0) * t.width + u0], &b = t.texels[size_t(v0) * t.width + u1];
                const Rgba &c2 = t.texels[size_t(v1) * t.width + u0], &d = t.texels[size_t(v1) * t.width + u1];
                for (int k = 0; k < 4; ++k) {
                    const int top = (&a.r)[k] * (256 - wu) + (&b.r)[k] * wu;
                    const int bot = (&c2.r)[k] * (256 - wu) + (&d.r)[k] * wu;
                    tex[k] = (top * (256 - wv) + bot * wv + 32768) >> 16;
                }
            }
            if (g.tex_swapped) {
                const int t0 = tex[g.tex_swap[0]], t1 = tex[g.tex_swap[1]], t2 = tex[g.tex_swap[2]], t3 = tex[g.tex_swap[3]];
                tex[0] = t0, tex[1] = t1, tex[2] = t2, tex[3] = t3;
            }
        }
        if (g.bump) {
            const int b = g.bump == 2 ? (bump | bump >> 5) : bump;
            for (int k = 0; k < 4; ++k) ras_all[3][k] = b;
        }
        const int* rs = ras_all[g.bump ? 3 : g.chan < 0 ? 2 : g.chan];
        int* ras = bank[kRowRas];
        for (int k = 0; k < 4; ++k) ras[k] = rs[g.ras_swap[k]];

        int out[4];
        if (g.cbias != 3) {
            for (int k = 0; k < 3; ++k) {
                const int A = flat[g.in[0] + k * g.step[0]] & 255, B = flat[g.in[1] + k * g.step[1]] & 255;
                int C = flat[g.in[2] + k * g.step[2]] & 255;
                const int D = flat[g.in[3] + k * g.step[3]];
                C += C >> 7;
                const int lerp = (A * (256 - C) + B * C + 128) >> 8;
                int v = D + (g.csub ? -lerp : lerp) + g.cbias_v;
                v = g.cshift == 3 ? v / 2 : v << g.cshift;
                out[k] = g.cclamp ? clamp255(v) : std::min(1023, std::max(-1024, v));
            }
        } else {  // compare modes
            int ca[3], cb[3];
            for (int k = 0; k < 3; ++k) ca[k] = flat[g.in[0] + k * g.step[0]] & 255, cb[k] = flat[g.in[1] + k * g.step[1]] & 255;
            for (int k = 0; k < 3; ++k) {
                uint32_t A, B;
                if (g.cshift == 0) A = uint32_t(ca[0]), B = uint32_t(cb[0]);
                else if (g.cshift == 1) A = uint32_t(ca[1] << 8 | ca[0]), B = uint32_t(cb[1] << 8 | cb[0]);
                else if (g.cshift == 2) A = uint32_t(ca[2] << 16 | ca[1] << 8 | ca[0]), B = uint32_t(cb[2] << 16 | cb[1] << 8 | cb[0]);
                else A = uint32_t(ca[k]), B = uint32_t(cb[k]);
                const bool pass = g.csub ? A == B : A > B;
                const int v = flat[g.in[3] + k * g.step[3]] + (pass ? (flat[g.in[2] + k * g.step[2]] & 255) : 0);
                out[k] = g.cclamp ? clamp255(v) : std::min(1023, std::max(-1024, v));
            }
        }
        {
            const int A = flat[g.ain[0]] & 255, B = flat[g.ain[1]] & 255, D = flat[g.ain[3]];
            int C = flat[g.ain[2]] & 255;
            int v;
            if (g.abias != 3) {
                C += C >> 7;
                const int lerp = (A * (256 - C) + B * C + 128) >> 8;
                v = D + (g.asub ? -lerp : lerp) + g.abias_v;
                v = g.ashift == 3 ? v / 2 : v << g.ashift;
            } else {
                uint32_t a2, b2;
                const int* ca = &flat[g.in[0]];
                const int* cb = &flat[g.in[1]];
                const int s0 = g.step[0], s1 = g.step[1];
                if (g.ashift == 0) a2 = uint32_t(ca[0] & 255), b2 = uint32_t(cb[0] & 255);
                else if (g.ashift == 1) a2 = uint32_t((ca[s0] & 255) << 8 | (ca[0] & 255)), b2 = uint32_t((cb[s1] & 255) << 8 | (cb[0] & 255));
                else if (g.ashift == 2)
                    a2 = uint32_t((ca[2 * s0] & 255) << 16 | (ca[s0] & 255) << 8 | (ca[0] & 255)),
                    b2 = uint32_t((cb[2 * s1] & 255) << 16 | (cb[s1] & 255) << 8 | (cb[0] & 255));
                else a2 = uint32_t(A), b2 = uint32_t(B);
                const bool pass = g.asub ? a2 == b2 : a2 > b2;
                v = D + (pass ? C : 0);
            }
            out[3] = g.aclamp ? clamp255(v) : std::min(1023, std::max(-1024, v));
        }
        int* cd = bank[g.cdest];
        cd[0] = out[0], cd[1] = out[1], cd[2] = out[2];
        bank[g.adest][3] = out[3];
    }
    int src[4];
    {
        const Stage& last = s.stage[s.nstages - 1];
        for (int k = 0; k < 3; ++k) src[k] = clamp255(bank[last.cdest][k]);
        src[3] = clamp255(bank[last.adest][3]);
    }

    // Alpha test.
    {
        const uint32_t af = s.alpha_func;
        bool p0 = compare(int(bits(af, 16, 3)), uint32_t(src[3]), bits(af, 0, 8));
        bool p1 = compare(int(bits(af, 19, 3)), uint32_t(src[3]), bits(af, 8, 8));
        bool pass;
        switch (bits(af, 22, 2)) {
        case 0: pass = p0 && p1; break;
        case 1: pass = p0 || p1; break;
        case 2: pass = p0 != p1; break;
        default: pass = p0 == p1; break;
        }
        if (!pass) {
            if (s.ztest && s.early_z && s.zwrite) depth_[at] = z;  // depth was already decided
            return 2;
        }
    }
    if (s.ztest && !early && !compare(s.zfunc, z, depth_[at])) return 1;
    if (s.zwrite) depth_[at] = z;

    // Fog: towards the fog colour by distance.
    if (s.fog_sel) {
        float ze;
        if (!s.fog_ortho) {
            const int denom = s.fog_bmag - int(z >> s.fog_bshift);
            ze = denom != 0 ? s.fog_a / float(denom) : 0.0f;
        } else {
            ze = s.fog_a * (float(z) / 16777215.0f);
        }
        float f = std::min(1.0f, std::max(0.0f, ze - s.fog_c));
        switch (s.fog_sel) {
        case 4: f = 1.0f - std::exp2(-8.0f * f); break;
        case 5: f = 1.0f - std::exp2(-8.0f * f * f); break;
        case 6: f = std::exp2(-8.0f * (1.0f - f)); break;
        case 7: f = std::exp2(-8.0f * (1.0f - f) * (1.0f - f)); break;
        default: break;
        }
        const int fi = int(f * 256.0f), inv = 256 - fi;
        for (int k = 0; k < 3; ++k) src[k] = (src[k] * inv + s.fog_col[k] * fi) >> 8;
    }

    // Blending.
    Rgba& dst = color_[at];
    const int d[4] = {dst.r, dst.g, dst.b, s.efb_alpha ? dst.a : 255};
    int out[4];
    const uint32_t bm = s.blend;
    if (bm & 1) {
        if (bm & 0x800) {
            for (int k = 0; k < 4; ++k) out[k] = clamp255(d[k] - src[k]);
        } else {
            // Factors: zero, one, the other side's colour (and inverse), source alpha
            // (and inverse), destination alpha (and inverse).
            const int sf = int(bits(bm, 8, 3)), df = int(bits(bm, 5, 3));
            int fs[4], fd[4];
            for (int k = 0; k < 4; ++k) {
                const int per[8] = {0, 255, d[k], 255 - d[k], src[3], 255 - src[3], d[3], 255 - d[3]};
                const int perd[8] = {0, 255, src[k], 255 - src[k], src[3], 255 - src[3], d[3], 255 - d[3]};
                fs[k] = per[sf], fd[k] = perd[df];
            }
            for (int k = 0; k < 4; ++k) out[k] = clamp255(div255(src[k] * fs[k] + d[k] * fd[k]));
        }
    } else if (bm & 2) {
        for (int k = 0; k < 4; ++k) {
            const uint32_t a = uint32_t(src[k]), b = uint32_t(d[k]);
            uint32_t r;
            switch (bits(bm, 12, 4)) {
            case 0: r = 0; break;
            case 1: r = a & b; break;
            case 2: r = a & ~b; break;
            case 3: r = a; break;
            case 4: r = ~a & b; break;
            case 5: r = b; break;
            case 6: r = a ^ b; break;
            case 7: r = a | b; break;
            case 8: r = ~(a | b); break;
            case 9: r = ~(a ^ b); break;
            case 10: r = ~b; break;
            case 11: r = a | ~b; break;
            case 12: r = ~a; break;
            case 13: r = ~a | b; break;
            case 14: r = ~(a & b); break;
            default: r = 0xFF; break;
            }
            out[k] = int(r & 0xFF);
        }
    } else {
        for (int k = 0; k < 4; ++k) out[k] = src[k];
    }
    if (bm & 8) dst.r = uint8_t(out[0]), dst.g = uint8_t(out[1]), dst.b = uint8_t(out[2]);
    if ((bm & 0x10) && s.efb_alpha) dst.a = uint8_t((s.dst_alpha & 0x100) ? (s.dst_alpha & 0xFF) : out[3]);
    return 0;
}

// ---------------------------------------------------------------------------
// BP registers, and copies out of the EFB.

void Gpu::bp(uint32_t cmd) {
    const uint32_t reg = cmd >> 24;
    uint32_t value = cmd & 0xFFFFFF;
    if (reg == 0xFE) {  // mask for the next BP load
        bp_mask_ = value;
        return;
    }
    value = (bp_[reg] & ~bp_mask_) | (value & bp_mask_);
    bp_mask_ = 0xFFFFFF;
    // Copies, draw-done, tokens and texture invalidation see all drawing so far.
    if (reg == 0x45 || reg == 0x47 || reg == 0x48 || reg == 0x52) flush();
    bp_[reg] = value;
    if (reg >= 0xE0 && reg <= 0xE7) {
        const int i = int(reg - 0xE0) / 2;
        int(*dst)[4] = bits(value, 23, 1) ? konst_ : tev_reg_;
        if (!(reg & 1)) dst[i][0] = sext11(bits(value, 0, 11)), dst[i][3] = sext11(bits(value, 12, 11));
        else dst[i][2] = sext11(bits(value, 0, 11)), dst[i][1] = sext11(bits(value, 12, 11));
        return;
    }
    switch (reg) {
    case 0x52:
        efb_copy(value);
        break;
    case 0x65: {  // load a palette into TMEM: source BP 0x64, TMEM offset and size here
        const uint32_t src = (bp_[0x64] & 0xFFFFFF) << 5;
        const uint32_t dst = (value & 0x3FF) << 9, bytes = bits(value, 10, 11) * 32;
        if (memory && dst + bytes <= tmem_.size())
            if (const uint8_t* p = memory(src, bytes)) std::memcpy(&tmem_[dst], p, bytes);
        break;
    }
    case 0x66:  // the game may have changed texture memory: check textures again
        ++tex_gen_;
        break;
    default:
        break;
    }
}

void Gpu::clear_efb(int x0, int y0, int w, int h) {
    const bool rgb = bp_[0x41] & 8, alpha = bp_[0x41] & 0x10, z = bp_[0x40] & 0x10;
    const Rgba c = {uint8_t(bp_[0x4F]), uint8_t(bp_[0x50] >> 8), uint8_t(bp_[0x50]), uint8_t(bp_[0x4F] >> 8)};
    const uint32_t zv = bp_[0x51] & 0xFFFFFF;
    if (gl()) {
        gl_->clear(x0, y0, std::min(w, kEfbWidth - x0), std::min(h, kEfbHeight - y0), c, zv, rgb, alpha, z);
        return;
    }
    if (rgb && alpha) {  // the usual case: whole rows at once
        const int x1 = std::min(kEfbWidth, x0 + w);
        for (int y = y0; y < y0 + h && y < kEfbHeight; ++y) {
            const size_t row = size_t(y) * kEfbWidth;
            std::fill(color_.begin() + std::ptrdiff_t(row + size_t(x0)), color_.begin() + std::ptrdiff_t(row + size_t(x1)), c);
            if (z) std::fill(depth_.begin() + std::ptrdiff_t(row + size_t(x0)), depth_.begin() + std::ptrdiff_t(row + size_t(x1)), zv);
        }
        return;
    }
    for (int y = y0; y < y0 + h && y < kEfbHeight; ++y)
        for (int x = x0; x < x0 + w && x < kEfbWidth; ++x) {
            const size_t at = size_t(y) * kEfbWidth + size_t(x);
            Rgba& d = color_[at];
            if (rgb) d.r = c.r, d.g = c.g, d.b = c.b;
            if (alpha) d.a = c.a;
            if (z) depth_[at] = zv;
        }
}

void Gpu::efb_copy(uint32_t trigger) {
    const int x0 = int(bits(bp_[0x49], 0, 10)), y0 = int(bits(bp_[0x49], 10, 10));
    const int w = int(bits(bp_[0x4A], 0, 10)) + 1, h = int(bits(bp_[0x4A], 10, 10)) + 1;
    if (skip_) {
        // Nothing was drawn this frame: show the last picture again.
        if (trigger & 0x4000) {
            const uint32_t dest = (bp_[0x4B] & 0xFFFFFF) << 5;
            if (uint8_t* p = memory && dest && !last_xfb_.empty() ? memory(dest, uint32_t(last_xfb_.size())) : nullptr)
                std::memcpy(p, last_xfb_.data(), last_xfb_.size());
            ++stats_.xfb_copies;
            skip_ = false;
            if (on_xfb_copy) on_xfb_copy(dest, last_xfb_info_[0], last_xfb_info_[1], last_xfb_info_[2]);
        }
        return;
    }
    if (gl()) {  // the pixels are on the graphics chip
        const int rx = std::min(x0, kEfbWidth), ry = std::min(y0, kEfbHeight);
        const int rw = std::min(w, kEfbWidth - rx), rh = std::min(h, kEfbHeight - ry);
        if (rw > 0 && rh > 0) gl_->read(rx, ry, rw, rh, &color_[size_t(ry) * kEfbWidth + size_t(rx)], kEfbWidth);
    }
    if (half_) {  // spread each drawn pixel over its 2x2 block
        for (int y = y0 & ~1; y < std::min(kEfbHeight, y0 + h); y += 2)
            for (int x = x0 & ~1; x < std::min(kEfbWidth, x0 + w); x += 2) {
                const size_t at = size_t(y) * kEfbWidth + size_t(x);
                const Rgba c = color_[at];
                if (x + 1 < kEfbWidth) color_[at + 1] = c;
                if (y + 1 < kEfbHeight) {
                    color_[at + kEfbWidth] = c;
                    if (x + 1 < kEfbWidth) color_[at + kEfbWidth + 1] = c;
                }
            }
    }
    if (trigger & 0x4000) {  // to an external frame buffer, as YUV 4:2:2
        const uint32_t dest = (bp_[0x4B] & 0xFFFFFF) << 5;
        uint32_t stride = (bp_[0x4D] & 0x3FF) << 5;
        if (!stride) stride = uint32_t(w) * 2;
        const uint32_t ys = bp_[0x4E] & 0x1FF;
        int out_h = (ys && ys != 256) ? int(uint32_t(h) * 256 / ys) : h;
        if (out_h > 1024) out_h = h;
        uint8_t* p = memory && dest ? memory(dest, stride * uint32_t(out_h)) : nullptr;
        if (p) {
            for (int row = 0; row < out_h; ++row) {
                const int sy = std::min(kEfbHeight - 1, y0 + row * h / out_h);
                uint8_t* q = p + size_t(row) * stride;
                for (int x = 0; x + 1 < w; x += 2) {
                    const int sx = std::min(kEfbWidth - 2, x0 + x);
                    const Rgba a = color_[size_t(sy) * kEfbWidth + size_t(sx)], b = color_[size_t(sy) * kEfbWidth + size_t(sx) + 1];
                    auto Y = [](const Rgba& c) { return uint8_t(clamp255(((66 * c.r + 129 * c.g + 25 * c.b + 128) >> 8) + 16)); };
                    const int r = (a.r + b.r) / 2, g = (a.g + b.g) / 2, bl = (a.b + b.b) / 2;
                    q[2 * x + 0] = Y(a);
                    q[2 * x + 1] = uint8_t(clamp255(((-38 * r - 74 * g + 112 * bl + 128) >> 8) + 128));
                    q[2 * x + 2] = Y(b);
                    q[2 * x + 3] = uint8_t(clamp255(((112 * r - 94 * g - 18 * bl + 128) >> 8) + 128));
                }
            }
        }
        ++stats_.xfb_copies;
        choose_quality();
        if (p) last_xfb_.assign(p, p + size_t(stride) * size_t(out_h));
        last_xfb_info_[0] = stride, last_xfb_info_[1] = uint32_t(w), last_xfb_info_[2] = uint32_t(out_h);
        skip_ = every_other_frame();
        if (on_xfb_copy) on_xfb_copy(dest, stride, uint32_t(w), uint32_t(out_h));
    } else {
        copy_to_texture(trigger, x0, y0, w, h);
    }
    if (trigger & 0x800) clear_efb(x0, y0, w, h);
}

void Gpu::copy_to_texture(uint32_t trigger, int x0, int y0, int w, int h) {
    ++stats_.texture_copies;
    const uint32_t tpf = bits(trigger, 3, 4);
    const uint32_t fmt = tpf / 2 + (tpf & 1) * 8;
    const bool intensity = trigger & 0x8000, half = trigger & 0x200;
    // Source pixels, box-filtered when halving.
    const int ow = half ? std::max(1, w / 2) : w, oh = half ? std::max(1, h / 2) : h;
    std::vector<Rgba> img(size_t(ow) * oh);
    for (int y = 0; y < oh; ++y)
        for (int x = 0; x < ow; ++x) {
            if (!half) {
                img[size_t(y) * ow + x] = color_[size_t(std::min(kEfbHeight - 1, y0 + y)) * kEfbWidth + size_t(std::min(kEfbWidth - 1, x0 + x))];
                continue;
            }
            int acc[4] = {};
            for (int dy = 0; dy < 2; ++dy)
                for (int dx = 0; dx < 2; ++dx) {
                    const Rgba c = color_[size_t(std::min(kEfbHeight - 1, y0 + 2 * y + dy)) * kEfbWidth +
                                          size_t(std::min(kEfbWidth - 1, x0 + 2 * x + dx))];
                    acc[0] += c.r, acc[1] += c.g, acc[2] += c.b, acc[3] += c.a;
                }
            img[size_t(y) * ow + x] = {uint8_t(acc[0] / 4), uint8_t(acc[1] / 4), uint8_t(acc[2] / 4), uint8_t(acc[3] / 4)};
        }
    if (!bp_[0x43] || (bp_[0x43] & 7) != 1)
        for (Rgba& c : img) c.a = 255;  // no alpha in the EFB
    // Block layout of the destination format.
    int bw, bh, bytes;
    switch (fmt) {
    case 0: bw = 8, bh = 8, bytes = 32; break;
    case 1: case 2: case 7: case 8: case 9: case 10: bw = 8, bh = 4, bytes = 32; break;
    case 3: case 4: case 5: case 11: case 12: bw = 4, bh = 4, bytes = 32; break;
    case 6: bw = 4, bh = 4, bytes = 64; break;
    default: return;
    }
    const uint32_t dest = (bp_[0x4B] & 0xFFFFFF) << 5;
    const int bx_n = (ow + bw - 1) / bw, by_n = (oh + bh - 1) / bh;
    uint32_t stride = (bp_[0x4D] & 0x3FF) << 5;
    if (!stride) stride = uint32_t(bx_n * bytes);
    uint8_t* base = memory ? memory(dest, stride * uint32_t(by_n)) : nullptr;
    if (!base) return;
    auto px = [&](int x, int y) -> Rgba {
        return img[size_t(std::min(oh - 1, y)) * ow + size_t(std::min(ow - 1, x))];
    };
    auto lum = [&](const Rgba& c) -> int {
        return intensity ? clamp255(((66 * c.r + 129 * c.g + 25 * c.b + 128) >> 8) + 16) : c.r;
    };
    for (int by = 0; by < by_n; ++by)
        for (int bx = 0; bx < bx_n; ++bx) {
            uint8_t* q = base + size_t(by) * stride + size_t(bx) * bytes;
            const int X = bx * bw, Y = by * bh;
            for (int i = 0; i < bw * bh; ++i) {
                const Rgba c = px(X + i % bw, Y + i / bw);
                switch (fmt) {
                case 0: {
                    uint8_t n = uint8_t(lum(c) >> 4);
                    if (i & 1) q[i / 2] = uint8_t((q[i / 2] & 0xF0) | n);
                    else q[i / 2] = uint8_t(n << 4);
                    break;
                }
                case 1: q[i] = uint8_t(lum(c)); break;
                case 2: q[i] = uint8_t((c.a >> 4) << 4 | (lum(c) >> 4)); break;
                case 3: q[2 * i] = c.a, q[2 * i + 1] = uint8_t(lum(c)); break;
                case 4: {
                    uint32_t v = uint32_t(c.r >> 3) << 11 | uint32_t(c.g >> 2) << 5 | uint32_t(c.b >> 3);
                    q[2 * i] = uint8_t(v >> 8), q[2 * i + 1] = uint8_t(v);
                    break;
                }
                case 5: {
                    uint32_t v;
                    if ((c.a >> 5) == 7) v = 0x8000 | uint32_t(c.r >> 3) << 10 | uint32_t(c.g >> 3) << 5 | uint32_t(c.b >> 3);
                    else v = uint32_t(c.a >> 5) << 12 | uint32_t(c.r >> 4) << 8 | uint32_t(c.g >> 4) << 4 | uint32_t(c.b >> 4);
                    q[2 * i] = uint8_t(v >> 8), q[2 * i + 1] = uint8_t(v);
                    break;
                }
                case 6:
                    q[2 * i] = c.a, q[2 * i + 1] = c.r, q[32 + 2 * i] = c.g, q[32 + 2 * i + 1] = c.b;
                    break;
                case 7: q[i] = c.a; break;
                case 8: q[i] = c.r; break;
                case 9: q[i] = c.g; break;
                case 10: q[i] = c.b; break;
                case 11: q[2 * i] = c.g, q[2 * i + 1] = c.r; break;   // guess: second channel first, as in IA8
                default: q[2 * i] = c.b, q[2 * i + 1] = c.g; break;  // GB8, same guess
                }
            }
        }
    ++tex_gen_;  // a texture may have been drawn into
}

// After each frame: with automatic quality, go to low quality when filling pixels
// took more than ~12 ms per frame for a while, and back when high quality would
// fit again (low quality does about a quarter of the work).
void Gpu::choose_quality() {
    const int setting = quality_setting();
    const double ms = double(fill_us_) / 1000.0;
    fill_us_ = 0;
    if (gl_) {  // the graphics chip draws every pixel
        half_ = false;
        return;
    }
    if (setting) {
        half_ = setting == 2;
        return;
    }
    fill_avg_ms_ = fill_avg_ms_ * 0.9 + ms * 0.1;
    if (++frames_since_switch_ < 30) return;
    // A drawn frame has two refreshes (33 ms) at 30 fps, one (16.7 ms) at 60.
    const double budget = every_other_frame() ? 24.0 : 12.0;
    const bool want_low = half_ ? fill_avg_ms_ * 4 > budget * 0.75 : fill_avg_ms_ > budget;
    if (want_low != half_) {
        half_ = want_low;
        frames_since_switch_ = 0;
        fill_avg_ms_ = half_ ? fill_avg_ms_ / 4 : fill_avg_ms_ * 4;  // expected cost in the new quality
        std::fprintf(stderr, "[gx] quality: %s\n", half_ ? "low (drawing can't keep up)" : "high");
    }
}

GlRenderer* Gpu::gl() {
    if (!gl_tried_) {
        gl_tried_ = true;
        // NSMBW_RENDERER=cpu draws on the CPU; otherwise the graphics chip when it can.
        const char* e = std::getenv("NSMBW_RENDERER");
        if (!(e && (std::strcmp(e, "cpu") == 0 || std::strcmp(e, "software") == 0))) {
            std::string error;
            gl_ = GlRenderer::create(error);
            if (gl_) std::fprintf(stderr, "[gx] drawing on the graphics chip: %s\n", gl_->description().c_str());
            else std::fprintf(stderr, "[gx] can't draw on the graphics chip (%s): drawing on the CPU\n", error.c_str());
        }
        gl_thread_ = std::this_thread::get_id();
    }
    if (gl_ && gl_thread_ != std::this_thread::get_id()) {
        gl_->acquire();
        gl_thread_ = std::this_thread::get_id();
    }
    return gl_.get();
}

void Gpu::release_thread() {
    if (gl_) gl_->release();
    gl_thread_ = std::thread::id();
}

std::string Gpu::renderer() const { return gl_ ? "graphics chip: " + gl_->description() : "CPU"; }

Rgba Gpu::efb_pixel(int x, int y) {
    if (gl()) {
        Rgba c{};
        gl_->read(x, y, 1, 1, &c, 1);
        return c;
    }
    return color_[size_t(y) * kEfbWidth + size_t(x)];
}

// One draw on the graphics chip: the vertices as OpenGL clip space (the viewport,
// the EFB offset and the depth range folded in), and the draw's settings.
void Gpu::draw_gl(int prim) {
    State& st = *st_;
    const DrawState& s = *st.cur;
    const std::vector<Vtx>& v = st.verts;
    const float wd = as_float(xr(0x1A)), ht = as_float(xr(0x1B)), zr = as_float(xr(0x1C));
    const float xo = as_float(xr(0x1D)) - s.offx, yo = as_float(xr(0x1E)) - s.offy, fz = as_float(xr(0x1F));
    std::vector<GlVertex>& out = st.glv;
    out.clear();
    auto put = [&](const Vtx& a, float px, float py) {
        GlVertex o;
        const float w = a.clip[3];
        const float sx = a.clip[0] * wd + (xo + px) * w, sy = a.clip[1] * ht + (yo + py) * w;
        const float sz = fz * w + zr * a.clip[2];
        o.pos[0] = 2.0f * sx / float(kEfbWidth) - w;
        o.pos[1] = 2.0f * sy / float(kEfbHeight) - w;
        o.pos[2] = 2.0f * sz / 16777215.0f - w;
        o.pos[3] = w;
        o.near_ = a.clip[2] + a.clip[3];
        std::memcpy(o.col, a.attr, sizeof o.col);
        std::memcpy(o.tc, a.attr + 8, sizeof o.tc);
        out.push_back(o);
    };
    auto tri = [&](const Vtx& a, const Vtx& b, const Vtx& c) { put(a, 0, 0), put(b, 0, 0), put(c, 0, 0); };
    auto screen = [&](const Vtx& a, float& x, float& y) {
        if (!(a.clip[3] > 0)) return false;
        x = a.clip[0] / a.clip[3] * wd + xo, y = a.clip[1] / a.clip[3] * ht + yo;
        return true;
    };
    // Lines and points become quads of the size the registers give, in pixels.
    auto line = [&](const Vtx& a, const Vtx& b) {
        float ax, ay, bx, by;
        if (!screen(a, ax, ay) || !screen(b, bx, by)) return;
        const float width = float(bits(bp_[0x22], 0, 8)) / 6.0f;
        const float dx = bx - ax, dy = by - ay, len = std::sqrt(dx * dx + dy * dy);
        if (len == 0) return;
        const float ox = -dy / len * width / 2, oy = dx / len * width / 2;
        put(a, ox, oy), put(a, -ox, -oy), put(b, -ox, -oy);
        put(a, ox, oy), put(b, -ox, -oy), put(b, ox, oy);
    };
    auto point = [&](const Vtx& a) {
        float x, y;
        if (!screen(a, x, y)) return;
        const float h = float(bits(bp_[0x22], 8, 8)) / 6.0f / 2;
        put(a, -h, -h), put(a, h, -h), put(a, h, h);
        put(a, -h, -h), put(a, h, h), put(a, -h, h);
    };
    const uint32_t count = uint32_t(v.size());
    switch (prim) {
    case 0: case 1:
        for (uint32_t i = 0; i + 3 < count; i += 4) tri(v[i], v[i + 1], v[i + 2]), tri(v[i], v[i + 2], v[i + 3]);
        break;
    case 2:
        for (uint32_t i = 0; i + 2 < count; i += 3) tri(v[i], v[i + 1], v[i + 2]);
        break;
    case 3:
        for (uint32_t i = 0; i + 2 < count; ++i)
            if (i & 1) tri(v[i + 1], v[i], v[i + 2]);
            else tri(v[i], v[i + 1], v[i + 2]);
        break;
    case 4:
        for (uint32_t i = 1; i + 1 < count; ++i) tri(v[0], v[i], v[i + 1]);
        break;
    case 5:
        for (uint32_t i = 0; i + 1 < count; i += 2) line(v[i], v[i + 1]);
        break;
    case 6:
        for (uint32_t i = 0; i + 1 < count; ++i) line(v[i], v[i + 1]);
        break;
    default:
        for (uint32_t i = 0; i < count; ++i) point(v[i]);
        break;
    }
    if (out.empty()) return;
    stats_.triangles += out.size() / 3;

    GlFixed f;
    f.sx0 = s.sx0, f.sy0 = s.sy0, f.sx1 = s.sx1, f.sy1 = s.sy1;
    f.ztest = s.ztest, f.zwrite = s.zwrite, f.zfunc = s.zfunc;
    f.cull = prim >= 5 ? 0 : s.cull;
    if (cull_flip() == 1 && (f.cull == 1 || f.cull == 2)) f.cull = 3 - f.cull;
    if (cull_flip() == 2) f.cull = 0;
    f.blend = s.blend, f.efb_alpha = s.efb_alpha, f.dst_alpha = s.dst_alpha;

    GlTev& t = st.gltev;
    std::memset(&t, 0, sizeof t);
    std::memcpy(t.bank, s.bank, sizeof t.bank);
    for (int i = 0; i < s.nstages; ++i) {
        const Stage& g = s.stage[i];
        int32_t(*r)[4] = &t.stage[i * GlTev::kStageRows];
        for (int k = 0; k < 4; ++k) r[0][k] = g.in[k], r[1][k] = g.step[k], r[2][k] = g.ain[k], r[6][k] = g.ras_swap[k], r[7][k] = g.tex_swap[k];
        r[3][0] = g.cbias_v, r[3][1] = g.csub, r[3][2] = g.cshift, r[3][3] = g.cclamp;
        r[4][0] = g.abias_v, r[4][1] = g.asub, r[4][2] = g.ashift, r[4][3] = g.aclamp;
        r[5][0] = g.cdest, r[5][1] = g.adest, r[5][2] = g.chan < 0 ? 2 : g.chan, r[5][3] = g.texcoord;
        r[8][0] = g.tex ? g.map : -1, r[8][1] = g.wrap_s, r[8][2] = g.wrap_t, r[8][3] = g.linear;
        r[9][0] = g.cbias == 3, r[9][1] = g.abias == 3, r[9][2] = g.ind_addprev, r[9][3] = g.bump;
        if (g.tex) f.tex[g.map] = g.tex;
        t.ind[i][0] = g.ind_on, t.ind[i][1] = g.ind_bt, t.ind[i][2] = g.ind_fmt, t.ind[i][3] = g.ind_bias;
        t.ind2[i][0] = g.ind_bs, t.ind2[i][1] = g.ind_mid, t.ind2[i][2] = g.ind_sw, t.ind2[i][3] = g.ind_tw;
    }
    for (int c = 0; c < 8; ++c)
        t.csize[c][0] = float(bits(bp_[0x30 + 2 * c], 0, 16) + 1), t.csize[c][1] = float(bits(bp_[0x31 + 2 * c], 0, 16) + 1);
    const uint32_t af = s.alpha_func;
    t.misc0[0] = s.nstages, t.misc0[1] = int(bits(af, 0, 8)), t.misc0[2] = int(bits(af, 8, 8)), t.misc0[3] = int(bits(af, 16, 3));
    t.misc1[0] = int(bits(af, 19, 3)), t.misc1[1] = int(bits(af, 22, 2));
    t.misc1[2] = (s.dst_alpha & 0x100) != 0, t.misc1[3] = int(s.dst_alpha & 0xFF);
    t.misc2[0] = s.any_ind, t.misc2[1] = s.nind;
    for (int n = 0; n < s.nind; ++n) {
        const IndLookup& l = s.ind[n];
        t.ind_map[n][0] = l.tex ? l.map : -1, t.ind_map[n][1] = l.coord, t.ind_map[n][2] = l.shift_s, t.ind_map[n][3] = l.shift_t;
        t.ind_map2[n][0] = l.wrap_s, t.ind_map2[n][1] = l.wrap_t, t.ind_map2[n][2] = l.linear;
        if (l.tex) f.tex[l.map] = l.tex;
    }
    for (int m = 0; m < 3; ++m)
        for (int k = 0; k < 3; ++k) {
            t.ind_mtx[2 * m][k] = s.ind_mtx[m][k], t.ind_mtx[2 * m + 1][k] = s.ind_mtx[m][3 + k];
            t.ind_mtx[2 * m][3] = t.ind_mtx[2 * m + 1][3] = s.ind_shift[m];
        }
    t.fog_i[0] = s.fog_sel, t.fog_i[1] = s.fog_ortho, t.fog_i[2] = s.fog_bmag, t.fog_i[3] = s.fog_bshift;
    t.fog_f[0] = s.fog_a, t.fog_f[1] = s.fog_c;
    for (int k = 0; k < 3; ++k) t.fog_col[k] = s.fog_col[k];
    gl_->draw(t, f, out.data(), out.size());
}

std::string Gpu::summary() const {
    char b[512];
    std::snprintf(b, sizeof b,
                  "render: %llu draws, %llu triangles (%llu culled, %llu clipped away, %llu off screen), %llu pixels "
                  "(%llu failed depth, %llu failed alpha), %llu frame copies, %llu texture copies, %llu textures decoded; "
                  "not drawn yet: %llu draws with indirect textures, %llu with fog, %llu unknown texture formats",
                  (unsigned long long)stats_.draws, (unsigned long long)stats_.triangles, (unsigned long long)stats_.culled,
                  (unsigned long long)stats_.clipped, (unsigned long long)stats_.offscreen, (unsigned long long)stats_.pixels,
                  (unsigned long long)stats_.z_rejected, (unsigned long long)stats_.alpha_rejected,
                  (unsigned long long)stats_.xfb_copies, (unsigned long long)stats_.texture_copies,
                  (unsigned long long)stats_.textures_decoded, (unsigned long long)stats_.indirect_draws,
                  (unsigned long long)stats_.fog_draws, (unsigned long long)stats_.unknown_textures);
    return b;
}

}  // namespace gx
