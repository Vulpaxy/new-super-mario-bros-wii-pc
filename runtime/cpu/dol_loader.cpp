#include "dol_loader.h"

#include <fstream>
#include <iterator>
#include <vector>

namespace ppc {

bool load_dol(Context& ctx, const std::string& path, uint32_t& entry, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (file.size() < 0x100) {
        err = "cannot read DOL " + path;
        return false;
    }
    auto be = [&](size_t o) {
        return (uint32_t(file[o]) << 24) | (uint32_t(file[o + 1]) << 16) | (uint32_t(file[o + 2]) << 8) | file[o + 3];
    };
    uint32_t bss = be(0xD8), bss_size = be(0xDC);
    for (uint32_t i = 0; i < bss_size; ++i) write8(ctx, bss + i, 0);
    for (int i = 0; i < 18; ++i) {
        uint32_t off = be(i * 4), addr = be(0x48 + i * 4), size = be(0x90 + i * 4);
        if (!size) continue;
        if (uint64_t(off) + size > file.size()) {
            err = "DOL section runs past end of file";
            return false;
        }
        for (uint32_t j = 0; j < size; ++j) write8(ctx, addr + j, file[off + j]);
    }
    entry = be(0xE0);
    return true;
}

}  // namespace ppc
