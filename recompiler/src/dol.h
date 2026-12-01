// Loader for the GameCube/Wii DOL executable format.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace recomp {

struct Section {
    uint32_t address = 0;
    std::vector<uint8_t> data;
    bool is_text = false;
};

struct Dol {
    std::vector<Section> sections;
    uint32_t bss_address = 0, bss_size = 0, entry = 0;

    bool load(const std::string& path, std::string& err);
    // Big-endian word at addr if it lies in a text section.
    bool text_word(uint32_t addr, uint32_t& out) const;
    const Section* text_section_for(uint32_t addr) const;
};

}  // namespace recomp
