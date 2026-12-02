#include "disc.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace nsmbw {

constexpr uint64_t kClusterSize = 0x8000;
constexpr uint64_t kClusterData = 0x7C00;
constexpr uint64_t kClusterHash = 0x400;

uint32_t be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }

namespace {

class FileReader {
public:
    bool open(const std::string& path) {
        f_.open(path, std::ios::binary);
        return f_.good();
    }
    bool read(uint64_t off, void* out, size_t len) {
        f_.clear();
        f_.seekg(static_cast<std::streamoff>(off));
        f_.read(static_cast<char*>(out), static_cast<std::streamsize>(len));
        return static_cast<size_t>(f_.gcount()) == len;
    }

private:
    std::ifstream f_;
};

class IsoReader : public DiscReader {
public:
    explicit IsoReader(FileReader f) : f_(std::move(f)) {}
    bool read(uint64_t off, void* out, size_t len) override { return f_.read(off, out, len); }
    std::string format_name() const override { return "ISO"; }

private:
    FileReader f_;
};

// WBFS: the disc is stored in "WBFS sectors"; a lookup table maps each
// disc-sized block to its location in the file (0 = not stored, reads as zero).
class WbfsReader : public DiscReader {
public:
    static std::unique_ptr<WbfsReader> open(FileReader f, std::string& err) {
        uint8_t hdr[16];
        if (!f.read(0, hdr, sizeof hdr) || std::memcmp(hdr, "WBFS", 4) != 0) {
            err = "not a WBFS file";
            return nullptr;
        }
        auto r = std::unique_ptr<WbfsReader>(new WbfsReader(std::move(f)));
        uint8_t hd_shift = hdr[8], wbfs_shift = hdr[9];
        if (hd_shift < 9 || hd_shift > 16 || wbfs_shift < 15 || wbfs_shift > 31) {
            err = "WBFS header has unexpected sector sizes";
            return nullptr;
        }
        r->hd_sec_size_ = 1ull << hd_shift;
        r->wbfs_sec_size_ = 1ull << wbfs_shift;
        // A dual-layer Wii disc is 143432 * 2 sectors of 0x8000 bytes.
        const uint64_t wii_secs = 143432ull * 2;
        const uint64_t blocks = wii_secs >> (wbfs_shift - 15);
        // First disc's info starts one HD sector in: 0x100 bytes of disc header, then the table.
        std::vector<uint8_t> table(blocks * 2);
        if (!r->f_.read(r->hd_sec_size_ + 0x100, table.data(), table.size())) {
            err = "WBFS block table is truncated";
            return nullptr;
        }
        r->wlba_.resize(blocks);
        for (uint64_t i = 0; i < blocks; ++i) r->wlba_[i] = be16(&table[i * 2]);
        return r;
    }

    bool read(uint64_t off, void* out, size_t len) override {
        auto* dst = static_cast<uint8_t*>(out);
        while (len) {
            uint64_t block = off / wbfs_sec_size_;
            uint64_t in_block = off % wbfs_sec_size_;
            size_t chunk = static_cast<size_t>(std::min<uint64_t>(len, wbfs_sec_size_ - in_block));
            if (block >= wlba_.size()) return false;
            if (wlba_[block] == 0) {
                std::memset(dst, 0, chunk);
            } else if (!f_.read(uint64_t(wlba_[block]) * wbfs_sec_size_ + in_block, dst, chunk)) {
                return false;
            }
            dst += chunk;
            off += chunk;
            len -= chunk;
        }
        return true;
    }
    std::string format_name() const override { return "WBFS"; }

private:
    explicit WbfsReader(FileReader f) : f_(std::move(f)) {}
    FileReader f_;
    uint64_t hd_sec_size_ = 0, wbfs_sec_size_ = 0;
    std::vector<uint16_t> wlba_;
};

}  // namespace

std::unique_ptr<DiscReader> open_disc(const std::string& path, std::string& err) {
    FileReader f;
    if (!f.open(path)) {
        err = "cannot open " + path;
        return nullptr;
    }
    uint8_t magic[4];
    if (!f.read(0, magic, 4)) {
        err = "file is too small to be a disc image";
        return nullptr;
    }
    if (std::memcmp(magic, "WBFS", 4) == 0) return WbfsReader::open(std::move(f), err);
    if (std::memcmp(magic, "RVZ\x01", 4) == 0 || std::memcmp(magic, "WIA\x01", 4) == 0) {
        err = "RVZ/WIA images are not supported yet; use the WBFS or ISO copy";
        return nullptr;
    }
    uint8_t wii_magic[4];
    if (!f.read(0x18, wii_magic, 4) || be32(wii_magic) != 0x5D1C9EA3) {
        err = "not a Wii disc image (missing Wii magic at 0x18)";
        return nullptr;
    }
    return std::make_unique<IsoReader>(std::move(f));
}

bool find_game_partition(DiscReader& disc, PartitionInfo& out, std::string& err) {
    uint8_t groups[32];
    if (!disc.read(0x40000, groups, sizeof groups)) {
        err = "cannot read partition table";
        return false;
    }
    for (int g = 0; g < 4; ++g) {
        uint32_t count = be32(groups + g * 8);
        uint64_t table = uint64_t(be32(groups + g * 8 + 4)) << 2;
        if (count > 64) continue;
        for (uint32_t i = 0; i < count; ++i) {
            uint8_t entry[8];
            if (!disc.read(table + i * 8, entry, 8)) continue;
            if (be32(entry + 4) != 0) continue;  // want the game partition
            PartitionInfo p;
            p.offset = uint64_t(be32(entry)) << 2;
            uint8_t hdr[0x2C0];
            if (!disc.read(p.offset, hdr, sizeof hdr)) continue;
            std::memcpy(p.encrypted_title_key, hdr + 0x1BF, 16);
            std::memcpy(p.title_id, hdr + 0x1DC, 8);
            p.common_key_index = hdr[0x1F1];
            p.data_offset = uint64_t(be32(hdr + 0x2B8)) << 2;
            p.data_size = uint64_t(be32(hdr + 0x2BC)) << 2;
            out = p;
            return true;
        }
    }
    err = "no game partition found";
    return false;
}

namespace {
void decrypt_title_key(const PartitionInfo& part, const uint8_t common_key[16], uint8_t out[16]) {
    uint8_t iv[16]{};
    std::memcpy(iv, part.title_id, 8);
    std::memcpy(out, part.encrypted_title_key, 16);
    Aes128Decryptor(common_key).decrypt_cbc(out, 16, iv);
}
}  // namespace

bool make_key_probe(DiscReader& disc, const PartitionInfo& part, KeyProbe& out) {
    uint8_t raw[kClusterHash + 16];
    if (!disc.read(0, out.header_id, 6)) return false;
    if (!disc.read(part.offset + part.data_offset, raw, sizeof raw)) return false;
    std::memcpy(out.first_block, raw + kClusterHash, 16);
    std::memcpy(out.iv, raw + 0x3D0, 16);
    return true;
}

bool key_matches(const KeyProbe& probe, const PartitionInfo& part, const uint8_t common_key[16]) {
    uint8_t title_key[16], block[16];
    decrypt_title_key(part, common_key, title_key);
    std::memcpy(block, probe.first_block, 16);
    Aes128Decryptor(title_key).decrypt_cbc(block, 16, probe.iv);
    return std::memcmp(block, probe.header_id, 6) == 0;
}

PartitionReader::PartitionReader(DiscReader& disc, const PartitionInfo& part, const uint8_t common_key[16])
    : disc_(disc), part_(part), cluster_(kClusterSize) {
    uint8_t title_key[16];
    decrypt_title_key(part, common_key, title_key);
    aes_ = std::make_unique<Aes128Decryptor>(title_key);
}

bool PartitionReader::load_cluster(uint64_t index) {
    if (index == cached_index_) return true;
    uint64_t off = part_.offset + part_.data_offset + index * kClusterSize;
    if (!disc_.read(off, cluster_.data(), kClusterSize)) return false;
    uint8_t iv[16];
    std::memcpy(iv, cluster_.data() + 0x3D0, 16);
    aes_->decrypt_cbc(cluster_.data() + kClusterHash, kClusterData, iv);
    cached_index_ = index;
    return true;
}

bool PartitionReader::read(uint64_t off, void* out, size_t len) {
    auto* dst = static_cast<uint8_t*>(out);
    while (len) {
        uint64_t index = off / kClusterData, in = off % kClusterData;
        size_t chunk = static_cast<size_t>(std::min<uint64_t>(len, kClusterData - in));
        if (!load_cluster(index)) return false;
        std::memcpy(dst, cluster_.data() + kClusterHash + in, chunk);
        dst += chunk;
        off += chunk;
        len -= chunk;
    }
    return true;
}

}  // namespace nsmbw
