// Readers for Wii disc image containers and the encrypted game partition.
#pragma once
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "aes.h"

namespace nsmbw {

uint32_t be32(const uint8_t* p);
uint16_t be16(const uint8_t* p);

// Raw (encrypted) disc bytes, independent of the container format.
class DiscReader {
public:
    virtual ~DiscReader() = default;
    // Reads len bytes at disc offset off. Unallocated regions read as zero.
    virtual bool read(uint64_t off, void* out, size_t len) = 0;
    virtual std::string format_name() const = 0;
};

// Opens an ISO or WBFS image. Returns nullptr and sets err on failure.
std::unique_ptr<DiscReader> open_disc(const std::string& path, std::string& err);

struct PartitionInfo {
    uint64_t offset = 0;       // partition start on disc
    uint32_t type = 0;         // 0 = game data
    uint8_t encrypted_title_key[16]{};
    uint8_t title_id[8]{};
    uint8_t common_key_index = 0;
    uint64_t data_offset = 0;  // relative to partition start
    uint64_t data_size = 0;
};

// Finds the game (type 0) partition. Returns false and sets err if none.
bool find_game_partition(DiscReader& disc, PartitionInfo& out, std::string& err);

// Data needed to test a candidate common key without touching the disc again.
struct KeyProbe {
    uint8_t header_id[6]{};      // game ID from the disc header
    uint8_t first_block[16]{};   // first encrypted 16 bytes of partition data
    uint8_t iv[16]{};            // IV for that block (from the cluster's hash area)
};
bool make_key_probe(DiscReader& disc, const PartitionInfo& part, KeyProbe& out);

// Checks whether a candidate common key decrypts this partition correctly,
// by decrypting the first data block and comparing the game ID with the disc header.
bool key_matches(const KeyProbe& probe, const PartitionInfo& part, const uint8_t common_key[16]);

// Decrypted view of the partition's data area (0x7C00 usable bytes per 0x8000 cluster).
class PartitionReader {
public:
    PartitionReader(DiscReader& disc, const PartitionInfo& part, const uint8_t common_key[16]);
    bool read(uint64_t off, void* out, size_t len);

private:
    bool load_cluster(uint64_t index);
    DiscReader& disc_;
    PartitionInfo part_;
    std::unique_ptr<Aes128Decryptor> aes_;
    uint64_t cached_index_ = UINT64_MAX;
    std::vector<uint8_t> cluster_;
};

}  // namespace nsmbw
