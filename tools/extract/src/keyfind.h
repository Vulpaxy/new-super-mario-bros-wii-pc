// Locates the Wii common key in files the user already has (e.g. a Dolphin
// install) by trying every 16-byte window against the user's own disc.
// The key itself is never stored in this project.
#pragma once
#include <string>
#include <vector>

#include "disc.h"

namespace nsmbw {

// Candidate files to scan inside a Dolphin folder (Dolphin.exe, keys.bin, ...).
std::vector<std::string> dolphin_candidate_files(const std::string& dolphin_dir);

// Scans the given files. On success fills key and returns the file it came from.
bool find_common_key(DiscReader& disc, const PartitionInfo& part, const std::vector<std::string>& files,
                     uint8_t key[16], std::string& found_in);

}  // namespace nsmbw
