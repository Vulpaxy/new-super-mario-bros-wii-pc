#include "fifo.h"

#include <cstdio>

namespace gx {
namespace {

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

}  // namespace

size_t Fifo::command(const uint8_t* d, size_t len, int depth) {
    const uint8_t op = d[0];
    switch (op) {
    case 0x00: return 1;  // NOP
    case 0x48: return 1;  // invalidate vertex cache
    case 0x08:            // CP register load: register byte, 32-bit value
        if (len < 6) return 0;
        gpu.cp(d[1], be32(d + 2));
        ++stats_.cp;
        return 6;
    case 0x10: {  // XF load: (count-1) << 16 | address, then count words
        if (len < 5) return 0;
        uint32_t n = (be32(d + 1) >> 16) + 1;
        if (n > 0x1000) return lost_sync(op);
        if (len < 5 + 4 * size_t(n)) return 0;
        gpu.xf_load(be32(d + 1) & 0xFFFF, d + 5, n);
        ++stats_.xf;
        return 5 + 4 * size_t(n);
    }
    case 0x20: case 0x28: case 0x30: case 0x38:  // XF indexed loads
        if (len < 5) return 0;
        gpu.xf_indexed((op - 0x20) / 8, be32(d + 1));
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
        gpu.bp(be32(d + 1));
        if (on_bp) on_bp(be32(d + 1));
        return 5;
    }
    default:
        if (op >= 0x80 && op < 0xC0) {  // draw: primitive in bits 3-6, VAT in bits 0-2, then a 16-bit count
            if (len < 3) return 0;
            uint32_t count = uint32_t(d[1]) << 8 | d[2];
            size_t total = 3 + size_t(count) * gpu.vertex_size(op & 7);
            if (total > 0x10000) return lost_sync(op);
            if (len < total) return 0;
            ++stats_.draws;
            stats_.vertices += count;
            gpu.draw(op, d + 3, count);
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
    uint8_t b[4];
    for (int i = 0; i < size; ++i) b[i] = uint8_t(value >> (8 * (size - 1 - i)));
    write_bytes(b, size_t(size));
}

void Fifo::write_bytes(const uint8_t* data, size_t len) {
    pending_.insert(pending_.end(), data, data + len);
    stats_.bytes += uint64_t(len);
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
    return std::string(b) + "\n" + gpu.summary();
}

}  // namespace gx
