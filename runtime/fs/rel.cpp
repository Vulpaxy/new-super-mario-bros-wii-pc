#include "rel.h"

#include <algorithm>
#include <fstream>

namespace rel {
namespace {

namespace fs = std::filesystem;

uint32_t rd32(const std::vector<uint8_t>& b, uint32_t at) {
    return at + 4 <= b.size() ? uint32_t(b[at]) << 24 | uint32_t(b[at + 1]) << 16 | uint32_t(b[at + 2]) << 8 | b[at + 3] : 0;
}
uint16_t rd16(const std::vector<uint8_t>& b, uint32_t at) {
    return at + 2 <= b.size() ? uint16_t(b[at] << 8 | b[at + 1]) : 0;
}
void wr32(std::vector<uint8_t>& b, uint32_t at, uint32_t v) {
    if (at + 4 <= b.size()) b[at] = uint8_t(v >> 24), b[at + 1] = uint8_t(v >> 16), b[at + 2] = uint8_t(v >> 8), b[at + 3] = uint8_t(v);
}
void wr16(std::vector<uint8_t>& b, uint32_t at, uint16_t v) {
    if (at + 2 <= b.size()) b[at] = uint8_t(v >> 8), b[at + 1] = uint8_t(v);
}
uint32_t align_up(uint32_t v, uint32_t a) { return a > 1 ? (v + a - 1) / a * a : v; }

// OSModuleHeader fields.
constexpr uint32_t kNumSections = 0x0C, kSectionInfo = 0x10, kNameOffset = 0x14, kVersion = 0x1C, kBssSize = 0x20,
                   kImpOffset = 0x28, kImpSize = 0x2C, kPrologSection = 0x30, kAlign = 0x40, kBssAlign = 0x44;

uint32_t module_align(const Module& m) { return rd32(m.image, kVersion) >= 2 ? std::max<uint32_t>(32, rd32(m.image, kAlign)) : 32; }
uint32_t bss_align(const Module& m) { return rd32(m.image, kVersion) >= 2 ? std::max<uint32_t>(32, rd32(m.image, kBssAlign)) : 32; }

// Address of section `s` of module `m` once placed (offsets still relative).
uint32_t section_address(const Module& m, uint32_t s) {
    uint32_t info = rd32(m.image, kSectionInfo) + 8 * s;
    uint32_t off = rd32(m.image, info) & ~1u, size = rd32(m.image, info + 4);
    if (off) return m.address + off;
    return size ? m.bss_address : 0;  // the bss section has no data in the file
}

}  // namespace

std::vector<uint8_t> decompress(const std::vector<uint8_t>& in) {
    if (in.size() < 4 || in[0] != 0x11) return in;
    size_t at = 4;
    uint32_t size = in[1] | in[2] << 8 | in[3] << 16;
    if (!size && in.size() >= 8) size = in[4] | in[5] << 8 | in[6] << 16 | uint32_t(in[7]) << 24, at = 8;
    std::vector<uint8_t> out;
    out.reserve(size);
    while (out.size() < size && at < in.size()) {
        uint8_t flags = in[at++];
        for (int bit = 7; bit >= 0 && out.size() < size && at < in.size(); --bit) {
            if (!(flags >> bit & 1)) {
                out.push_back(in[at++]);
                continue;
            }
            uint32_t b0 = in[at], len, disp;
            if (b0 >> 4 == 0) {
                if (at + 3 > in.size()) return out;
                len = ((b0 & 0xF) << 4 | in[at + 1] >> 4) + 0x11;
                disp = ((in[at + 1] & 0xFu) << 8 | in[at + 2]) + 1;
                at += 3;
            } else if (b0 >> 4 == 1) {
                if (at + 4 > in.size()) return out;
                len = ((b0 & 0xF) << 12 | uint32_t(in[at + 1]) << 4 | in[at + 2] >> 4) + 0x111;
                disp = ((in[at + 2] & 0xFu) << 8 | in[at + 3]) + 1;
                at += 4;
            } else {
                if (at + 2 > in.size()) return out;
                len = (b0 >> 4) + 1;
                disp = ((b0 & 0xF) << 8 | in[at + 1]) + 1;
                at += 2;
            }
            if (disp > out.size()) return out;  // corrupt
            for (uint32_t i = 0; i < len && out.size() < size; ++i) out.push_back(out[out.size() - disp]);
        }
    }
    return out;
}

std::vector<Module> load_folder(const fs::path& folder, std::string& err) {
    std::vector<Module> mods;
    std::error_code ec;
    for (auto& e : fs::directory_iterator(folder, ec)) {
        std::string name = e.path().filename().string();
        auto ends = [&](const std::string& suf) { return name.size() >= suf.size() && name.compare(name.size() - suf.size(), suf.size(), suf) == 0; };
        if (!ends(".rel") && !ends(".rel.LZ") && !ends(".rel.lz")) continue;
        std::ifstream f(e.path(), std::ios::binary);
        std::vector<uint8_t> raw((std::istreambuf_iterator<char>(f)), {});
        Module m;
        m.name = name;
        m.image = decompress(raw);
        m.id = rd32(m.image, 0);
        if (m.image.size() < 0x40 || !m.id) {
            err = name + ": not a REL module";
            return {};
        }
        m.bss_size = rd32(m.image, kBssSize);
        mods.push_back(std::move(m));
    }
    std::sort(mods.begin(), mods.end(), [](const Module& a, const Module& b) { return a.name < b.name; });
    return mods;
}

uint32_t link_all(std::vector<Module>& mods, uint32_t region_end, std::string& err) {
    // Place: measure, then lay out upward from the start.
    uint32_t total = 0;
    for (auto& m : mods) {
        total = align_up(total, module_align(m)) + uint32_t(m.image.size());
        total = align_up(total, bss_align(m)) + m.bss_size;
    }
    uint32_t start = (region_end - total) & ~0xFFFFu, at = start;
    for (auto& m : mods) {
        at = align_up(at, module_align(m));
        m.address = at;
        at += uint32_t(m.image.size());
        at = align_up(at, bss_align(m));
        m.bss_address = at;
        at += m.bss_size;
    }
    auto find = [&](uint32_t id) -> const Module* {
        for (auto& m : mods)
            if (m.id == id) return &m;
        return nullptr;
    };
    // Relocate each module: its import table lists, per target module (0 = main.dol),
    // a run of 8-byte entries (u16 offset delta, u8 type, u8 section, u32 addend).
    for (auto& m : mods) {
        std::vector<uint8_t>& b = m.image;
        uint32_t imp = rd32(b, kImpOffset), imp_size = rd32(b, kImpSize);
        for (uint32_t i = 0; i + 8 <= imp_size; i += 8) {
            uint32_t target_id = rd32(b, imp + i), rp = rd32(b, imp + i + 4);
            const Module* target = target_id ? find(target_id) : nullptr;
            if (target_id && !target) {
                err = m.name + ": imports module " + std::to_string(target_id) + ", which is missing";
                return 0;
            }
            uint32_t pos_off = 0;  // file offset of the place being patched
            for (;; rp += 8) {
                uint16_t delta = rd16(b, rp);
                uint8_t type = b.size() > rp + 2 ? b[rp + 2] : 203, sec = b.size() > rp + 3 ? b[rp + 3] : 0;
                uint32_t addend = rd32(b, rp + 4);
                if (type == 203) break;  // R_DOLPHIN_END
                if (type == 202) {       // R_DOLPHIN_SECTION: continue in section `sec` of this module
                    pos_off = rd32(b, rd32(b, kSectionInfo) + 8 * sec) & ~1u;
                    continue;
                }
                pos_off += delta;
                if (type == 201 || type == 0) continue;  // R_DOLPHIN_NOP / R_PPC_NONE
                uint32_t S = target ? section_address(*target, sec) + addend : addend;
                uint32_t P = m.address + pos_off;
                uint32_t x = rd32(b, pos_off);
                switch (type) {
                case 1: wr32(b, pos_off, S); break;                                           // ADDR32
                case 2: wr32(b, pos_off, (x & ~0x03FFFFFCu) | (S & 0x03FFFFFCu)); break;    // ADDR24
                case 3: case 4: wr16(b, pos_off, uint16_t(S)); break;                         // ADDR16, ADDR16_LO
                case 5: wr16(b, pos_off, uint16_t(S >> 16)); break;                           // ADDR16_HI
                case 6: wr16(b, pos_off, uint16_t((S + 0x8000) >> 16)); break;                // ADDR16_HA
                case 7: case 8: case 9:                                                       // ADDR14 (+ hints)
                    wr32(b, pos_off, (x & ~0xFFFCu) | (S & 0xFFFCu));
                    break;
                case 10:  // REL24
                    wr32(b, pos_off, (x & ~0x03FFFFFCu) | ((S - P) & 0x03FFFFFCu));
                    m.branch_targets.push_back({P, S});
                    break;
                case 11: case 12: case 13:  // REL14
                    wr32(b, pos_off, (x & ~0xFFFCu) | ((S - P) & 0xFFFCu));
                    m.branch_targets.push_back({P, S});
                    break;
                case 26: wr32(b, pos_off, S - P); break;                                      // REL32
                default:
                    err = m.name + ": unknown relocation type " + std::to_string(type);
                    return 0;
                }
            }
        }
    }
    // Absolute header fields, as OSLink leaves them.
    for (auto& m : mods) {
        std::vector<uint8_t>& b = m.image;
        uint32_t n = rd32(b, kNumSections), info = rd32(b, kSectionInfo);
        uint32_t pro[3];
        for (int k = 0; k < 3; ++k) {
            uint8_t sec = b[kPrologSection + k];
            uint32_t off = rd32(b, kPrologOffset + 4 * k);
            pro[k] = sec ? section_address(m, sec) + off : 0;
        }
        for (uint32_t s = 0; s < n; ++s) {
            uint32_t off = rd32(b, info + 8 * s), size = rd32(b, info + 8 * s + 4);
            if (off & ~1u) wr32(b, info + 8 * s, off + m.address);
            else if (size) wr32(b, info + 8 * s, m.bss_address);
        }
        uint32_t imp = rd32(b, kImpOffset), imp_size = rd32(b, kImpSize);
        for (uint32_t i = 0; i + 8 <= imp_size; i += 8) wr32(b, imp + i + 4, rd32(b, imp + i + 4) + m.address);
        wr32(b, kSectionInfo, info + m.address);
        if (rd32(b, kNameOffset)) wr32(b, kNameOffset, rd32(b, kNameOffset) + m.address);
        wr32(b, kImpOffset, imp + m.address);
        for (int k = 0; k < 3; ++k) wr32(b, kPrologOffset + 4 * k, pro[k]);
    }
    return start;
}

std::vector<Section> sections(const Module& m) {
    std::vector<Section> out;
    uint32_t n = rd32(m.image, kNumSections), info = rd32(m.image, kSectionInfo) - m.address;
    for (uint32_t s = 0; s < n; ++s) {
        uint32_t off = rd32(m.image, info + 8 * s), size = rd32(m.image, info + 8 * s + 4);
        if (!size) continue;
        out.push_back({off & ~1u, size, bool(off & 1)});
    }
    return out;
}

}  // namespace rel
