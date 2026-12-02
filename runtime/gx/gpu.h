// The GPU's drawing side: a software renderer for the GX command stream.
//
// The Fifo splits the stream into commands and hands them here. This keeps the
// state of the three register blocks (CP: vertex formats and arrays; XF: matrices,
// lighting and texture-coordinate generation; BP: textures, colour combining (TEV),
// depth, blending and copies) and draws primitives into an embedded frame buffer
// (EFB, 640x528 colour + depth). Copies out of the EFB write the guest's external
// frame buffer (YUV, shown by the window) or textures, in the formats the game
// expects, so everything that reads them back sees what the hardware would produce.
//
// Drawing happens on the graphics chip through OpenGL when it can (gl_renderer),
// otherwise here on the CPU, with large draws filled on several threads by rows.
// Not done yet: mipmaps.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace gx {

class GlRenderer;

struct GpuStats {
    uint64_t triangles = 0, culled = 0, pixels = 0, xfb_copies = 0, texture_copies = 0, textures_decoded = 0;
    uint64_t draws = 0, clipped = 0, offscreen = 0, z_rejected = 0, alpha_rejected = 0;
    uint64_t indirect_draws = 0, fog_draws = 0, unknown_textures = 0;  // features not drawn yet
};

struct Rgba {
    uint8_t r, g, b, a;
};

class Gpu {
public:
    static constexpr int kEfbWidth = 640, kEfbHeight = 528;

    // Guest memory by physical address (writable), or nullptr when out of range.
    std::function<uint8_t*(uint32_t addr, uint32_t len)> memory;
    // Called after every copy to an external frame buffer.
    std::function<void(uint32_t addr, uint32_t stride, uint32_t width, uint32_t height)> on_xfb_copy;

    Gpu();
    ~Gpu();
    void bp(uint32_t cmd);  // (register << 24) | value
    void cp(uint8_t reg, uint32_t value);
    void xf_load(uint32_t first, const uint8_t* be_words, uint32_t count);
    void xf_indexed(int array, uint32_t word);  // array 0..3 for opcodes 0x20/0x28/0x30/0x38
    void draw(uint8_t op, const uint8_t* data, uint32_t count);
    uint32_t vertex_size(int vat) const;

    const GpuStats& stats() const { return stats_; }
    std::string summary() const;
    Rgba efb_pixel(int x, int y);
    // Before the GPU work moves to another thread (the graphics chip's context
    // follows it).
    void release_thread();
    std::string renderer() const;

    struct Vtx;  // a transformed vertex, in clip space
    struct Sv;   // a vertex on screen
    struct DrawState;
    struct Texture {
        int width = 0, height = 0;
        std::vector<Rgba> texels;
        mutable std::shared_ptr<void> gpu;  // the graphics chip's copy, when drawing there
    };

private:
    uint32_t xr(int reg) const { return xf_[0x1000 + reg]; }
    float xfloat(uint32_t addr) const;
    void decode_vertex(const uint8_t* p, int vat, Vtx& v);
    void triangle(const Vtx& a, const Vtx& b, const Vtx& c);
    void line(const Vtx& a, const Vtx& b);
    void point(const Vtx& a);
    bool to_screen(const Vtx& v, Sv& out) const;
    void raster(const Sv& a, const Sv& b, const Sv& c, bool may_cull);
    void flush();  // fill the triangles collected so far
    void fill(const void* tri, int row0, int row1, uint64_t* counts);  // written, failed depth, failed alpha
    void prepare();  // per-draw state decoded from registers
    int shade(const DrawState& s, int x, int y, float z, const float* attr);  // 0 written, 1 failed depth, 2 failed alpha
    std::shared_ptr<const Texture> texture(int map);
    void efb_copy(uint32_t trigger);
    void copy_to_texture(uint32_t trigger, int x0, int y0, int w, int h);
    void clear_efb(int x0, int y0, int w, int h);
    void choose_quality();
    GlRenderer* gl();
    void draw_gl(int prim);

    uint32_t bp_[256]{};
    uint32_t bp_mask_ = 0xFFFFFF;
    uint32_t cp_[256]{};
    uint32_t xf_[0x1058]{};
    int tev_reg_[4][4]{};     // PREV, C0, C1, C2 as loaded through BP (s11)
    int konst_[4][4]{};
    std::vector<uint8_t> tmem_;
    std::vector<Rgba> color_;
    std::vector<uint32_t> depth_;
    struct TexEntry {
        std::shared_ptr<const Texture> tex;
        uint64_t gen = 0, hash = 0;  // checked against tex_gen_; hash of the source bytes
    };
    std::unordered_map<uint64_t, TexEntry> textures_;
    uint64_t tex_gen_ = 1;  // bumped when texture memory may have changed
    GpuStats stats_;
    bool half_ = false;  // low quality: every other pixel each way
    uint64_t fill_us_ = 0;
    double fill_avg_ms_ = 0;
    int frames_since_switch_ = 0;
    bool skip_ = false;  // this frame isn't drawn (30 fps)
    std::vector<uint8_t> last_xfb_;  // the last picture copied out, shown again on skipped frames
    uint32_t last_xfb_info_[3] = {};  // stride, width, height
    struct State;
    std::unique_ptr<State> st_;
    std::unique_ptr<GlRenderer> gl_;  // drawing on the graphics chip (unless NSMBW_RENDERER=cpu)
    bool gl_tried_ = false;
    std::thread::id gl_thread_;
};

}  // namespace gx
