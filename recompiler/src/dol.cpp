#include "dol.h"

#include <fstream>
#include <iterator>

namespace recomp {

static uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

bool Dol::load(const std::string& path, std::string& err) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        err = "cannot open " + path;
        return false;
    }
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (file.size() < 0x100) {
        err = "file too small to be a DOL";
        return false;
    }
    for (int i = 0; i < 18; ++i) {
        uint32_t off = be32(&file[i * 4]), addr = be32(&file[0x48 + i * 4]), size = be32(&file[0x90 + i * 4]);
        if (!size) continue;
        if (uint64_t(off) + size > file.size()) {
            err = "DOL section " + std::to_string(i) + " runs past end of file";
            return false;
        }
        Section s;
        s.address = addr;
        s.is_text = i < 7;
        s.data.assign(file.begin() + off, file.begin() + off + size);
        sections.push_back(std::move(s));
    }
    bss_address = be32(&file[0xD8]);
    bss_size = be32(&file[0xDC]);
    entry = be32(&file[0xE0]);
    return true;
}

const Section* Dol::text_section_for(uint32_t addr) const {
    for (const auto& s : sections)
        if (s.is_text && addr >= s.address && addr - s.address < s.data.size()) return &s;
    return nullptr;
}

bool Dol::text_word(uint32_t addr, uint32_t& out) const {
    const Section* s = text_section_for(addr);
    if (!s || (addr & 3) || addr - s->address + 4 > s->data.size()) return false;
    out = be32(&s->data[addr - s->address]);
    return true;
}

}  // namespace recomp
