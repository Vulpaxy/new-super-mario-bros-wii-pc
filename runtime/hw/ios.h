// A stand-in for IOS, the Wii's I/O processor firmware.
//
// The game talks to IOS by writing a 0x40-byte request into memory and handing its
// address to the IPC registers. Here requests are answered at once, on the PC:
// /dev/di reads come from the extracted disc files, NAND paths map to a folder on
// disk, and the few other devices the game opens get plausible answers.
#pragma once
#include <cstdint>
#include <filesystem>
#include <vector>

namespace ios {

// mem1/mem2: guest memory. game: the extracted game folder (holding sys/ and files/).
// nand: folder that stands in for the console's internal storage (created if missing).
bool init(uint8_t* mem1, uint8_t* mem2, const std::filesystem::path& game, const std::filesystem::path& nand);

// Runs the request at physical address `req`. Returns true if a reply was written
// (and should be signalled), false if the request stays pending, as some do forever.
bool execute(uint32_t req);

// Requests left pending earlier that have since been answered (oldest first).
void take_completed(std::vector<uint32_t>& out);

}  // namespace ios
