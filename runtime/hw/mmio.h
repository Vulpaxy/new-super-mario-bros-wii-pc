#pragma once
#include <cstdint>
#include <utility>
#include <vector>

namespace hw {

struct MmioStats {
    uint64_t reads = 0, writes = 0;
    uint32_t last_value = 0;
};

uint32_t read(uint32_t ea, int size);
void write(uint32_t ea, uint32_t value, int size);
std::vector<std::pair<uint32_t, MmioStats>> stats();

}  // namespace hw
