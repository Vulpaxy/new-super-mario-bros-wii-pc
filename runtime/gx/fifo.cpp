#include "fifo.h"

#include <cstdio>

namespace gx {
namespace {

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint32_t bits(uint32_t v, int lo, int n) { return (v >> lo) & ((1u << n) - 1); }

uint32_t comp_size(uint32_t fmt) { return fmt <= 1 ? 1 : fmt <= 3 ? 2 : 4; }  // u8 s8 | u16 s16 | f32
uint32_t color_size(uint32_t fmt) {
    static const uint32_t s[8] = {2, 3, 4, 2, 3, 4, 4, 4};  // 565, 888, 888x, 4444, 6666, 8888
    return s[fmt & 7];
}

}  // namespace

// Bytes per vertex for vertex attribute table `vat`, from the descriptor (CP 0x50/0x60)
// and the formats (CP 0x70/0x80/0x90 + vat).
uint32_t Fifo::vertex_size(int vat) const {
    uint32_t lo = cp_[0x50], hi = cp_[0x60], a = cp_[0x70 + vat], b = cp_[0x80 + vat], c = cp_[0x90 + vat];
    uint32_t size = bits(lo, 0, 1);                           // position matrix index
    for (int i = 0; i < 8; ++i) size += bits(lo, 1 + i, 1);  // texture matrix indices
    auto attr = [](uint32_t type, uint32_t direct_size, uint32_t index_count) -> uint32_t {
        return type == 1 ? direct_size : type == 2 ? index_count : type == 3 ? 2 * index_count : 0;
    };
    // Position
    size += attr(bits(lo, 9, 2), (bits(a, 0, 1) ? 3 : 2) * comp_size(bits(a, 1, 3)), 1);
    // Normal (3 components, or 9 for normal/binormal/tangent)
    {
        bool nbt = bits(a, 9, 1);
        uint32_t idx = nbt && bits(a, 31, 1) ? 3 : 1;
        size += attr(bits(lo, 11, 2), (nbt ? 9 : 3) * comp_size(bits(a, 10, 3)), idx);
    }
    size += attr(bits(lo, 13, 2), color_size(bits(a, 14, 3)), 1);
    size += attr(bits(lo, 15, 2), color_size(bits(a, 18, 3)), 1);
    // Texture coordinates 0-7: (elements bit, format) positions across VAT A/B/C.
    const uint32_t tex_elem[8] = {bits(a, 21, 1), bits(b, 0, 1), bits(b, 9, 1), bits(b, 18, 1),
                                  bits(b, 27, 1), bits(c, 5, 1), bits(c, 14, 1), bits(c, 23, 1)};
    const uint32_t tex_fmt[8] = {bits(a, 22, 3), bits(b, 1, 3), bits(b, 10, 3), bits(b, 19, 3),
                                 bits(b, 28, 3), bits(c, 6, 3), bits(c, 15, 3), bits(c, 24, 3)};
    for (int i = 0; i < 8; ++i) size += attr(bits(hi, 2 * i, 2), (tex_elem[i] ? 2 : 1) * comp_size(tex_fmt[i]), 1);
    return size;
}

size_t Fifo::command(const uint8_t* d, size_t len, int depth) {
    const uint8_t op = d[0];
    switch (op) {
    case 0x00: return 1;  // NOP
    case 0x48: return 1;  // invalidate vertex cache
    case 0x08:            // CP register load: register byte, 32-bit value
        if (len < 6) return 0;
        cp_[d[1]] = be32(d + 2);
        ++stats_.cp;
        return 6;
    case 0x10: {  // XF load: (count-1) << 16 | address, then count words
        if (len < 5) return 0;
        uint32_t n = (be32(d + 1) >> 16) + 1;
        if (n > 0x1000) return lost_sync(op);
        if (len < 5 + 4 * size_t(n)) return 0;
        ++stats_.xf;
        return 5 + 4 * size_t(n);
    }
    case 0x20: case 0x28: case 0x30: case 0x38:  // XF indexed loads
        if (len < 5) return 0;
        ++stats_.xf;
        return 5;
    case 0x40: {  // call display list: address, size
        if (len < 9) return 0;
        uint32_t addr = be32(d + 1), size = be32(d + 5);
        ++stats_.display_lists;
        if (depth < 4 && memory)
            if (const uint8_t* p = memory(addr, size)) run(p, size, depth + 1);
        return 9;
    }
    case 0x61: {  // BP register load
        if (len < 5) return 0;
        ++stats_.bp;
        if (on_bp) on_bp(be32(d + 1));
        return 5;
    }
    default:
        if (op >= 0x80 && op < 0xC0) {  // draw: primitive in bits 3-6, VAT in bits 0-2, then a 16-bit count
            if (len < 3) return 0;
            uint32_t count = uint32_t(d[1]) << 8 | d[2];
            size_t total = 3 + size_t(count) * vertex_size(op & 7);
            if (total > 0x10000) return lost_sync(op);
            if (len < total) return 0;
            ++stats_.draws;
            stats_.vertices += count;
            return total;
        }
        return lost_sync(op);
    }
}

// An unknown byte, or a command too big to be real: the parse has gone wrong. Skip
// one byte (so a bad command can't stall the stream) and log the first few.
size_t Fifo::lost_sync(uint8_t op) {
    if (++stats_.unknown <= 16) std::fprintf(stderr, "[gx] lost sync at command byte %02X\n", op);
    return 1;
}

void Fifo::run(const uint8_t* data, size_t len, int depth) {
    size_t at = 0;
    while (at < len) {
        size_t n = command(data + at, len - at, depth);
        if (!n) break;  // a display list cut short: ignore the rest
        at += n;
    }
}

void Fifo::write(uint32_t value, int size) {
    for (int i = size - 1; i >= 0; --i) pending_.push_back(uint8_t(value >> (8 * i)));
    stats_.bytes += uint64_t(size);
    size_t at = 0;
    while (at < pending_.size()) {
        size_t n = command(pending_.data() + at, pending_.size() - at, 0);
        if (!n) break;
        at += n;
    }
    pending_.erase(pending_.begin(), pending_.begin() + std::ptrdiff_t(at));
}

std::string Fifo::summary() const {
    char b[256];
    std::snprintf(b, sizeof b, "gx: %llu bytes (%zu waiting), %llu draws (%llu vertices), %llu BP, %llu CP, %llu XF, %llu display lists, %llu lost sync",
                  (unsigned long long)stats_.bytes, pending_.size(), (unsigned long long)stats_.draws, (unsigned long long)stats_.vertices,
                  (unsigned long long)stats_.bp, (unsigned long long)stats_.cp, (unsigned long long)stats_.xf,
                  (unsigned long long)stats_.display_lists, (unsigned long long)stats_.unknown);
    return b;
}

}  // namespace gx
