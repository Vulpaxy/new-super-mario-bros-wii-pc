// nsmbw-extract: unpack the user's own NSMBW disc image into a local folder.
//
//   nsmbw-extract <disc image> <output dir> [--dolphin <folder>]... [--info] [--builtin]
//
// Decryption is done by the user's own Dolphin install (DolphinTool extract),
// so this project never handles the disc key. If DolphinTool is missing, a
// built-in ISO/WBFS reader is used with a keys.bin dump from the user's console.
//
// Output layout (all git-ignored, never redistributed):
//   sys/boot.bin sys/bi2.bin sys/apploader.img sys/main.dol sys/fst.bin
//   files/...           every file from the game's file system
//   disc/               disc header (when extracted with DolphinTool)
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
#include "dolphintool.h"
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

void print_header(const uint8_t* header, const std::string& format) {
    std::string game_id(reinterpret_cast<const char*>(header), 6);
    std::string title(reinterpret_cast<const char*>(header + 0x20),
                      strnlen(reinterpret_cast<const char*>(header + 0x20), 0x40));
    std::printf("%s image: %s rev %d \"%s\"\n", format.c_str(), game_id.c_str(), int(header[7]), title.c_str());
    if (game_id.compare(0, 3, "SMN") != 0)
        std::fprintf(stderr, "warning: this does not look like New Super Mario Bros. Wii (SMNxxx)\n");
}

std::string sniff_format(const std::string& path) {
    char m[4]{};
    std::ifstream(path, std::ios::binary).read(m, 4);
    if (std::memcmp(m, "RVZ\x01", 4) == 0) return "RVZ";
    if (std::memcmp(m, "WIA\x01", 4) == 0) return "WIA";
    if (std::memcmp(m, "\x01\xC0\x0B\xB1", 4) == 0) return "GCZ";
    return "other";
}

int usage() {
    std::fprintf(stderr,
                 "usage: nsmbw-extract <disc image> <output dir> [--dolphin <folder>]... [--info] [--builtin]\n"
                 "Unpacks your own NSMBW disc image (ISO, WBFS, RVZ...) using your Dolphin install's\n"
                 "DolphinTool. Pass --dolphin if Dolphin is not in a standard location.\n");
    return 2;
}

// Built-in reader: used only when DolphinTool is unavailable. Needs a keys.bin/otp.bin dump.
int extract_builtin(DiscReader& disc_ref, const std::vector<std::string>& dolphin_dirs, const fs::path& out) {
    auto* disc = &disc_ref;
    std::string err;
    PartitionInfo part;
    if (!find_game_partition(*disc, part, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return -1;
    }
    if (part.common_key_index != 0) {
        std::fprintf(stderr, "error: disc uses common key %d, only the standard key is supported\n",
                     part.common_key_index);
        return -1;
    }

    std::vector<std::string> files;
    for (auto& d : dolphin_dirs) {
        auto f = dolphin_candidate_files(d);
        files.insert(files.end(), f.begin(), f.end());
    }
    uint8_t key[16];
    std::string found_in;
    std::printf("Looking for a keys.bin / otp.bin dump in %zu file(s)...\n", files.size());
    if (!find_common_key(*disc, part, files, key, found_in)) {
        std::fprintf(stderr,
                     "error: no DolphinTool found and no key dump decrypts this disc. Install Dolphin\n"
                     "       (or pass --dolphin <folder> pointing at it).\n");
        return -1;
    }
    std::printf("Key found in %s\n", found_in.c_str());

    PartitionReader reader(*disc, part, key);
    std::vector<uint8_t> boot(0x440), bi2(0x2000), app_hdr(0x20);
    if (!reader.read(0, boot.data(), boot.size()) || !reader.read(0x440, bi2.data(), bi2.size()) ||
        !reader.read(0x2440, app_hdr.data(), app_hdr.size())) {
        std::fprintf(stderr, "error: cannot read partition system files\n");
        return -1;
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
        return -1;
    }

    uint64_t fst_off = uint64_t(be32(boot.data() + 0x424)) << 2;
    uint64_t fst_size = uint64_t(be32(boot.data() + 0x428)) << 2;
    std::vector<uint8_t> fst(fst_size);
    if (!reader.read(fst_off, fst.data(), fst.size())) {
        std::fprintf(stderr, "error: cannot read file system table\n");
        return -1;
    }
    write_file(out / "sys" / "fst.bin", fst);
    int n = extract_fst(reader, fst, out / "files");
    if (n < 0) {
        std::fprintf(stderr, "error: file system table is damaged or a file could not be read\n");
        return -1;
    }
    return n;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> positional, dolphin_dirs;
    bool info_only = false, builtin_only = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--dolphin" && i + 1 < argc) dolphin_dirs.push_back(argv[++i]);
        else if (a == "--info") info_only = true;
        else if (a == "--builtin") builtin_only = true;
        else if (a.rfind("--", 0) == 0) return usage();
        else positional.push_back(a);
    }
    if (positional.size() != (info_only ? 1u : 2u)) return usage();
    if (dolphin_dirs.empty()) dolphin_dirs = default_dolphin_dirs();

    std::string err;
    auto disc = open_disc(positional[0], err);
    if (disc) {
        uint8_t header[0x80];
        if (!disc->read(0, header, sizeof header)) {
            std::fprintf(stderr, "error: cannot read disc header\n");
            return 1;
        }
        print_header(header, disc->format_name());
    } else if (info_only || builtin_only) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    if (info_only) return 0;

    fs::path out = positional[1];
    std::error_code ec;
    fs::create_directories(out, ec);
    fs::path tool = builtin_only ? fs::path() : find_dolphin_tool(dolphin_dirs);
    std::string format = disc ? disc->format_name() : sniff_format(positional[0]);
    if (!tool.empty()) {
        std::printf("Extracting with %s...\n", tool.string().c_str());
        if (!extract_with_dolphin_tool(tool, positional[0], out, err)) {
            std::fprintf(stderr, "error: %s\n", err.c_str());
            return 1;
        }
        if (!disc) {
            std::ifstream hb(out / "disc" / "header.bin", std::ios::binary);
            uint8_t header[0x80]{};
            hb.read(reinterpret_cast<char*>(header), sizeof header);
            print_header(header, "Disc");
        }
    } else {
        if (!disc) {
            std::fprintf(stderr, "error: %s, and no DolphinTool was found to read it\n", err.c_str());
            return 1;
        }
        if (extract_builtin(*disc, dolphin_dirs, out) < 0) return 1;
    }

    // Record what was extracted, from the partition's own boot.bin.
    uint8_t boot[8]{};
    std::ifstream bf(out / "sys" / "boot.bin", std::ios::binary);
    bf.read(reinterpret_cast<char*>(boot), sizeof boot);
    size_t files = 0;
    for (auto it = fs::recursive_directory_iterator(out / "files", ec); it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (ec) break;
        if (it->is_regular_file(ec)) ++files;
    }
    std::ofstream info(out / "disc.txt");
    info << "game_id=" << std::string(reinterpret_cast<char*>(boot), 6) << "\nrevision=" << int(boot[7])
         << "\nformat=" << format << "\nextracted_with=" << (tool.empty() ? "builtin" : "DolphinTool") << "\n";
    std::printf("Extracted main.dol and %zu files to %s\n", files, out.string().c_str());
    return 0;
}
