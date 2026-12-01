#include "dolphintool.h"

#include <cstdlib>

namespace fs = std::filesystem;

namespace nsmbw {

fs::path find_dolphin_tool(const std::vector<std::string>& dirs) {
    for (const auto& d : dirs) {
        std::error_code ec;
        fs::path p(d);
        if (fs::is_regular_file(p, ec)) {
            auto n = p.filename().string();
            if (n == "DolphinTool.exe" || n == "dolphin-tool") return p;
            p = p.parent_path();  // e.g. --dolphin pointing at Dolphin.exe
        }
        if (!fs::is_directory(p, ec)) continue;
        for (auto it = fs::recursive_directory_iterator(p, fs::directory_options::skip_permission_denied, ec);
             it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (ec) break;
            if (it.depth() > 3) {
                it.disable_recursion_pending();
                continue;
            }
            auto n = it->path().filename().string();
            if ((n == "DolphinTool.exe" || n == "dolphin-tool") && it->is_regular_file(ec)) return it->path();
        }
    }
    return {};
}

namespace {
std::string quote(const std::string& s) { return "\"" + s + "\""; }
}  // namespace

bool extract_with_dolphin_tool(const fs::path& tool, const std::string& image, const fs::path& out_dir,
                               std::string& err) {
    std::error_code ec;
    fs::path tmp = out_dir / ".dolphintool-tmp";
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    std::string cmd = quote(tool.string()) + " extract -i " + quote(image) + " -o " + quote(tmp.string()) + " -g -q";
#ifdef _WIN32
    cmd = "\"" + cmd + "\"";  // cmd.exe strips one outer pair of quotes
#endif
    int rc = std::system(cmd.c_str());
    if (rc != 0) {
        err = "DolphinTool extract failed (exit " + std::to_string(rc) + ")";
        return false;
    }

    // DolphinTool puts the game partition under DATA/ (older builds may not).
    fs::path src = fs::is_directory(tmp / "DATA", ec) ? tmp / "DATA" : tmp;
    if (!fs::is_regular_file(src / "sys" / "main.dol", ec)) {
        err = "DolphinTool ran but produced no sys/main.dol";
        return false;
    }
    for (const char* sub : {"sys", "files", "disc"}) {
        if (!fs::exists(src / sub, ec)) continue;
        fs::remove_all(out_dir / sub, ec);
        fs::rename(src / sub, out_dir / sub, ec);
        if (ec) {
            err = std::string("could not move ") + sub + ": " + ec.message();
            return false;
        }
    }
    fs::remove_all(tmp, ec);
    return true;
}

}  // namespace nsmbw
