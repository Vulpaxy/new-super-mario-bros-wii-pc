// The GPU command stream (gather pipe at 0xCC008000).
//
// The game writes graphics commands as a byte stream. This splits the stream into
// commands: register loads for the command processor (CP), transform unit (XF) and
// pixel/blending side (BP), display-list calls, and draws, whose vertex data is
// sized from the vertex descriptor and attribute formats in CP registers. Every
// command goes to the renderer (gpu.h); BP writes are also passed on so the pixel
// engine can signal "draw done".
#pragma once
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "gpu.h"

namespace gx {

struct FifoStats {
    uint64_t bytes = 0, draws = 0, vertices = 0, bp = 0, cp = 0, xf = 0, display_lists = 0, unknown = 0;
};

class Fifo {
public:
    // Guest memory, for display lists (physical address -> pointer, or nullptr).
    std::function<const uint8_t*(uint32_t addr, uint32_t len)> memory;
    // Every BP register load: (register << 24) | value.
    std::function<void(uint32_t)> on_bp;

    Gpu gpu;

    void write(uint32_t value, int size);  // a gather-pipe write of 1, 2 or 4 bytes
    void write_bytes(const uint8_t* data, size_t len);
    const FifoStats& stats() const { return stats_; }
    std::string summary() const;

private:
    // Parses one command at data[0..len). Returns bytes used, or 0 if incomplete.
    size_t command(const uint8_t* data, size_t len, int depth);
    void run(const uint8_t* data, size_t len, int depth);  // a whole display list
    size_t lost_sync(uint8_t op);

    std::vector<uint8_t> pending_;
    FifoStats stats_;
};

}  // namespace gx
