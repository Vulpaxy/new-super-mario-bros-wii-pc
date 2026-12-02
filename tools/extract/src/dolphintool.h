// Uses the user's own Dolphin install (DolphinTool) to decrypt and unpack the
// disc. This keeps the key entirely inside Dolphin and also covers RVZ/WIA/GCZ.
#pragma once
#include <filesystem>
#include <string>
#include <vector>

namespace nsmbw {

// Looks for DolphinTool.exe / dolphin-tool in the given folders (up to 3 levels deep).
std::filesystem::path find_dolphin_tool(const std::vector<std::string>& dirs);

// Runs `DolphinTool extract -g` into a temporary folder, then moves the game
// partition's sys/, files/ and disc/ into out_dir. Returns false and sets err on failure.
bool extract_with_dolphin_tool(const std::filesystem::path& tool, const std::string& image,
                               const std::filesystem::path& out_dir, std::string& err);

}  // namespace nsmbw
