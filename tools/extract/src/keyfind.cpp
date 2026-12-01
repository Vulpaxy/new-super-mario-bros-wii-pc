#include "keyfind.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <cctype>

namespace fs = std::filesystem;

namespace nsmbw {

std::vector<std::string> dolphin_candidate_files(const std::string& dolphin_dir) {
    std::vector<std::string> out;
    std::error_code ec;
    if (!fs::is_directory(dolphin_dir, ec)) {
        if (fs::is_regular_file(dolphin_dir, ec)) out.push_back(dolphin_dir);
        return out;
    }
    // Dolphin executables, plus BootMii-style keys.bin / otp.bin dumps.
    for (auto it = fs::recursive_directory_iterator(dolphin_dir, fs::directory_options::skip_permission_denied, ec);
         it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (ec) break;
        if (it.depth() > 3) {
            it.disable_recursion_pending();
            continue;
        }
        if (!it->is_regular_file(ec)) continue;
        auto name = it->path().filename().string();
        auto ext = it->path().extension().string();
        for (auto& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool is_exe = ext == ".exe" && (name.rfind("Dolphin", 0) == 0 || name.rfind("dolphin", 0) == 0);
        bool is_keys = name == "keys.bin" || name == "otp.bin";
        if (is_exe || is_keys) out.push_back(it->path().string());
    }
    return out;
}

bool find_common_key(DiscReader& disc, const PartitionInfo& part, const std::vector<std::string>& files,
                     uint8_t key[16], std::string& found_in) {
    KeyProbe probe;
    if (!make_key_probe(disc, part, probe)) return false;
    for (const auto& path : files) {
        std::ifstream f(path, std::ios::binary);
        if (!f) continue;
        std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        if (data.size() < 16) continue;
        for (size_t i = 0; i + 16 <= data.size(); ++i) {
            const uint8_t* cand = data.data() + i;
            // Skip obviously non-random windows to save time.
            if (cand[0] == cand[1] && cand[1] == cand[2] && cand[2] == cand[3]) continue;
            if (key_matches(probe, part, cand)) {
                std::memcpy(key, cand, 16);
                found_in = path;
                return true;
            }
        }
    }
    return false;
}

}  // namespace nsmbw
