#include "disc_files.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace fsys {
namespace {

namespace fs = std::filesystem;

bool slurp(const fs::path& p, std::vector<uint8_t>& out) {
    std::ifstream f(p, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

}  // namespace

bool DiscFiles::open(const fs::path& root, std::string& err) {
    if (!slurp(root / "sys" / "boot.bin", header_) || header_.size() < 0x440) {
        err = "missing or short sys/boot.bin";
        return false;
    }
    if (!slurp(root / "sys" / "fst.bin", fst_) || fst_.size() < 12) {
        err = "missing sys/fst.bin";
        return false;
    }
    // Wii partitions store offsets divided by 4 in the header and the FST.
    const uint64_t dol = uint64_t(be32(&header_[0x420])) << 2, fst = uint64_t(be32(&header_[0x424])) << 2;
    auto add = [&](uint64_t off, const fs::path& p) {
        std::error_code ec;
        uint64_t size = fs::file_size(p, ec);
        if (!ec) extents_.push_back({off, size, p});
    };
    add(0, root / "sys" / "boot.bin");
    add(0x440, root / "sys" / "bi2.bin");
    add(0x2440, root / "sys" / "apploader.img");
    add(dol, root / "sys" / "main.dol");
    add(fst, root / "sys" / "fst.bin");

    // Walk the FST: 12-byte entries, then the name table. Directories hold the index
    // just past their last child, so a stack of (end index, path) tracks nesting.
    const uint32_t count = be32(&fst_[8]);
    if (uint64_t(count) * 12 > fst_.size()) {
        err = "fst.bin is damaged";
        return false;
    }
    const char* names = reinterpret_cast<const char*>(fst_.data()) + count * 12;
    const size_t names_len = fst_.size() - size_t(count) * 12;
    std::vector<std::pair<uint32_t, fs::path>> dirs{{count, root / "files"}};
    for (uint32_t i = 1; i < count; ++i) {
        while (dirs.size() > 1 && i >= dirs.back().first) dirs.pop_back();
        const uint8_t* e = &fst_[i * 12];
        uint32_t name_off = be32(e) & 0xFFFFFF;
        std::string name = name_off < names_len ? std::string(names + name_off, strnlen(names + name_off, names_len - name_off)) : "";
        if (e[0] == 1) {
            dirs.push_back({be32(e + 8), dirs.back().second / name});
        } else {
            extents_.push_back({uint64_t(be32(e + 4)) << 2, be32(e + 8), dirs.back().second / name});
        }
    }
    std::sort(extents_.begin(), extents_.end(), [](const Extent& a, const Extent& b) { return a.offset < b.offset; });
    return true;
}

bool DiscFiles::read(uint64_t offset, uint32_t len, uint8_t* out) {
    std::memset(out, 0, len);
    bool any = false;
    const uint64_t end = offset + len;
    // First extent that could overlap: the last one starting at or before `offset`.
    auto it = std::upper_bound(extents_.begin(), extents_.end(), offset,
                               [](uint64_t o, const Extent& e) { return o < e.offset; });
    if (it != extents_.begin()) --it;
    for (; it != extents_.end() && it->offset < end; ++it) {
        uint64_t lo = std::max(offset, it->offset), hi = std::min(end, it->offset + it->size);
        if (lo >= hi) continue;
        std::ifstream f(it->path, std::ios::binary);
        if (!f) continue;
        f.seekg(std::streamoff(lo - it->offset));
        f.read(reinterpret_cast<char*>(out + (lo - offset)), std::streamsize(hi - lo));
        any = true;
    }
    return any;
}

}  // namespace fsys
