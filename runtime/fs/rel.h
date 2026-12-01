// REL modules: the game's code that is loaded from disc at run time.
//
// New Super Mario Bros. Wii keeps most of its game code in a few LZ11-compressed
// REL files under files/rels. On the Wii they are read into the heap and linked by
// OSLink. Here every module is linked ahead of time at a fixed address in a reserved
// part of MEM2 (where IOS lives on a real Wii), so the recompiler can translate it like main.dol. The recompiler and
// the runtime use this same code, so the image the runtime copies into memory is the
// image that was recompiled.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace rel {

// LZ11 ("0x11" header) decompression. Input that is not LZ11 is returned unchanged.
std::vector<uint8_t> decompress(const std::vector<uint8_t>& in);

struct Module {
    std::string name;            // file name, e.g. d_profileNP.rel.LZ
    uint32_t id = 0;
    std::vector<uint8_t> image;  // decompressed file; linked by link_all()
    uint32_t address = 0;        // where the image goes
    uint32_t bss_address = 0, bss_size = 0;
    // Relative branches (REL24/REL14) as (site, true target). From MEM2 a branch to
    // main.dol is out of range, so the patched instruction is wrong; the recompiler
    // uses these targets instead (the image's code is never executed from memory).
    std::vector<std::pair<uint32_t, uint32_t>> branch_targets;
};

struct Section {
    uint32_t address, size;
    bool exec;
};

// Reads every *.rel / *.rel.LZ in `folder` (sorted by name).
std::vector<Module> load_folder(const std::filesystem::path& folder, std::string& err);

// Places the modules one after another ending at `region_end` (32-byte aligned and
// honouring each module's alignment), links each against main.dol (absolute
// addresses) and the others, and makes the header fields absolute, as OSLink does.
// Returns the start of the region used.
uint32_t link_all(std::vector<Module>& modules, uint32_t region_end, std::string& err);

// Sections of a linked module (bss included, with exec = false and no data).
std::vector<Section> sections(const Module& m);

// Header fields used by the runtime.
constexpr uint32_t kPrologOffset = 0x34, kEpilogOffset = 0x38, kUnresolvedOffset = 0x3C;

}  // namespace rel
