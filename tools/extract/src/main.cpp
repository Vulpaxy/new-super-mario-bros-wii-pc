// nsmbw-extract: unpack the user's own NSMBW disc image into a local folder.
//
//   nsmbw-extract <disc image> <output dir> [--dolphin <folder>]... [--info]
//
// Output layout (all git-ignored, never redistributed):
//   sys/boot.bin sys/bi2.bin sys/apploader.img sys/main.dol sys/fst.bin
//   files/...           every file from the game's file system
//   disc.txt            game ID, revision and container format
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "disc.h"
#include "keyfind.h"

namespace fs = std::filesystem;
using namespace nsmbw;

namespace {

bool write_file(const fs::path& path, const std::vector<uint8_t>& data) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
    return f.good();
}

bool copy_out(PartitionReader& part, uint64_t off, uint64_t size, const fs::path& dest) {
    std::error_code ec;
    fs::create_directories(dest.parent_path(), ec);
    std::ofstream f(dest, std::ios::binary);
    std::vector<uint8_t> buf(1 << 20);
    while (size) {
        size_t chunk = static_cast<size_t>(std::min<uint64_t>(size, buf.size()));
        if (!part.read(off, buf.data(), chunk)) return false;
        f.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(chunk));
        off += chunk;
        size -= chunk;
    }
    return f.good();
}

uint64_t dol_size(const uint8_t* hdr) {
    uint64_t end = 0x100;
    for (int i = 0; i < 18; ++i) {
        uint64_t off = be32(hdr + i * 4), size = be32(hdr + 0x90 + i * 4);
        if (size) end = std::max(end, off + size);
    }
    return end;
}

// Walks the FST and extracts each file. Returns the number written, or -1 on error.
int extract_fst(PartitionReader& part, const std::vector<uint8_t>& fst, const fs::path& root) {
    if (fst.size() < 12) return -1;
    uint32_t count = be32(fst.data() + 8);
    if (uint64_t(count) * 12 > fst.size()) return -1;
    const char* names = reinterpret_cast<const char*>(fst.data() + count * 12);
    size_t names_len = fst.size() - count * 12;

    struct Dir { uint32_t end; fs::path path; };
    std::vector<Dir> stack{{count, root}};
    int written = 0;
    for (uint32_t i = 1; i < count; ++i) {
        while (stack.size() > 1 && i >= stack.back().end) stack.pop_back();
        const uint8_t* e = fst.data() + i * 12;
        uint32_t name_off = be32(e) & 0xFFFFFF;
        if (name_off >= names_len) return -1;
        std::string name(names + name_off, strnlen(names + name_off, names_len - name_off));
        if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos)
            return -1;  // refuse anything that could escape the output folder
        fs::path path = stack.back().path / name;
        if (e[0] & 1) {
            stack.push_back({be32(e + 8), path});
            std::error_code ec;
            fs::create_directories(path, ec);
        } else {
            uint64_t off = uint64_t(be32(e + 4)) << 2;
            if (!copy_out(part, off, be32(e + 8), path)) return -1;
            ++written;
        }
    }
    return written;
}

std::vector<std::string> default_dolphin_dirs() {
    std::vector<std::string> dirs;
    for (const char* var : {"ProgramFiles", "ProgramFiles(x86)", "LOCALAPPDATA"}) {
        if (const char* v = std::getenv(var)) dirs.push_back((fs::path(v) / "Dolphin").string());
    }
    if (const char* home = std::getenv("USERPROFILE")) {
        std::error_code ec;
        fs::path dl = fs::path(home) / "Downloads";
        for (auto& e : fs::directory_iterator(dl, ec)) {
            auto n = e.path().filename().string();
            if (e.is_directory(ec) && (n.rfind("dolphin", 0) == 0 || n.rfind("Dolphin", 0) == 0))
                dirs.push_back(e.path().string());
        }
    }
    dirs.push_back("/usr/bin/dolphin-emu");
    dirs.push_back("/Applications/Dolphin.app");
    return dirs;
}

int usage() {
    std::fprintf(stderr,
                 "usage: nsmbw-extract <disc image> <output dir> [--dolphin <folder>]... [--info]\n"
                 "Reads your own NSMBW disc image (ISO or WBFS). The disc key is found in your\n"
                 "Dolphin install; pass --dolphin if it is not in a standard location.\n");
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> positional, dolphin_dirs;
    bool info_only = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--dolphin" && i + 1 < argc) dolphin_dirs.push_back(argv[++i]);
        else if (a == "--info") info_only = true;
        else if (a.rfind("--", 0) == 0) return usage();
        else positional.push_back(a);
    }
    if (positional.size() != (info_only ? 1u : 2u)) return usage();

    std::string err;
    auto disc = open_disc(positional[0], err);
    if (!disc) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    uint8_t header[0x80];
    if (!disc->read(0, header, sizeof header)) {
        std::fprintf(stderr, "error: cannot read disc header\n");
        return 1;
    }
    std::string game_id(reinterpret_cast<char*>(header), 6);
    std::string title(reinterpret_cast<char*>(header + 0x20), strnlen(reinterpret_cast<char*>(header + 0x20), 0x40));
    int revision = header[7];
    std::printf("%s image: %s rev %d \"%s\"\n", disc->format_name().c_str(), game_id.c_str(), revision, title.c_str());
    if (game_id.compare(0, 3, "SMN") != 0)
        std::fprintf(stderr, "warning: this does not look like New Super Mario Bros. Wii (SMNxxx)\n");
    if (info_only) return 0;

    PartitionInfo part;
    if (!find_game_partition(*disc, part, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    if (part.common_key_index != 0) {
        std::fprintf(stderr, "error: disc uses common key %d, only the standard key is supported\n",
                     part.common_key_index);
        return 1;
    }

    if (dolphin_dirs.empty()) dolphin_dirs = default_dolphin_dirs();
    std::vector<std::string> files;
    for (auto& d : dolphin_dirs) {
        auto f = dolphin_candidate_files(d);
        files.insert(files.end(), f.begin(), f.end());
    }
    uint8_t key[16];
    std::string found_in;
    std::printf("Looking for the disc key in %zu file(s)...\n", files.size());
    if (!find_common_key(*disc, part, files, key, found_in)) {
        std::fprintf(stderr,
                     "error: could not find a key that decrypts this disc. Install Dolphin or pass\n"
                     "       --dolphin <folder> pointing at your Dolphin install or a keys.bin dump.\n");
        return 1;
    }
    std::printf("Key found in %s\n", found_in.c_str());

    PartitionReader reader(*disc, part, key);
    fs::path out = positional[1];
    std::vector<uint8_t> boot(0x440), bi2(0x2000), app_hdr(0x20);
    if (!reader.read(0, boot.data(), boot.size()) || !reader.read(0x440, bi2.data(), bi2.size()) ||
        !reader.read(0x2440, app_hdr.data(), app_hdr.size())) {
        std::fprintf(stderr, "error: cannot read partition system files\n");
        return 1;
    }
    write_file(out / "sys" / "boot.bin", boot);
    write_file(out / "sys" / "bi2.bin", bi2);
    copy_out(reader, 0x2440, 0x20 + uint64_t(be32(app_hdr.data() + 0x14)) + be32(app_hdr.data() + 0x18),
             out / "sys" / "apploader.img");

    uint64_t dol_off = uint64_t(be32(boot.data() + 0x420)) << 2;
    uint8_t dol_hdr[0x100];
    if (!reader.read(dol_off, dol_hdr, sizeof dol_hdr) ||
        !copy_out(reader, dol_off, dol_size(dol_hdr), out / "sys" / "main.dol")) {
        std::fprintf(stderr, "error: cannot extract main.dol\n");
        return 1;
    }

    uint64_t fst_off = uint64_t(be32(boot.data() + 0x424)) << 2;
    uint64_t fst_size = uint64_t(be32(boot.data() + 0x428)) << 2;
    std::vector<uint8_t> fst(fst_size);
    if (!reader.read(fst_off, fst.data(), fst.size())) {
        std::fprintf(stderr, "error: cannot read file system table\n");
        return 1;
    }
    write_file(out / "sys" / "fst.bin", fst);
    int n = extract_fst(reader, fst, out / "files");
    if (n < 0) {
        std::fprintf(stderr, "error: file system table is damaged or a file could not be read\n");
        return 1;
    }

    std::ofstream info(out / "disc.txt");
    info << "game_id=" << game_id << "\nrevision=" << revision << "\nformat=" << disc->format_name() << "\n";
    std::printf("Extracted main.dol and %d files to %s\n", n, out.string().c_str());
    return 0;
}
