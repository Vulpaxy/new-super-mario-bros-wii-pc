// The game's disc partition, served from the folder the extractor wrote.
//
// The game asks for bytes at offsets inside its data partition. The extracted
// folder has those bytes split into files: sys/boot.bin, sys/bi2.bin,
// sys/apploader.img, sys/main.dol, sys/fst.bin and files/... . The file system
// table (fst.bin) says which offset each file came from, so a read can be put
// back together from the files.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace fsys {

class DiscFiles {
public:
    // Reads sys/boot.bin and sys/fst.bin under `root` (the folder holding sys/ and files/).
    bool open(const std::filesystem::path& root, std::string& err);

    // Fills `out` with `len` bytes from partition offset `offset`. Bytes not covered
    // by any extracted file read as zero. Returns false if nothing at all was found.
    bool read(uint64_t offset, uint32_t len, uint8_t* out);

    const std::vector<uint8_t>& fst() const { return fst_; }
    const std::vector<uint8_t>& header() const { return header_; }  // first 0x440 bytes (boot.bin)
    size_t file_count() const { return extents_.size(); }

private:
    struct Extent {
        uint64_t offset;
        uint64_t size;
        std::filesystem::path path;
    };
    std::vector<Extent> extents_;  // sorted by offset
    std::vector<uint8_t> fst_, header_;
};

}  // namespace fsys
