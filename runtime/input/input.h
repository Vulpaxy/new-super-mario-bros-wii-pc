// Controls: the keyboard and gamepads stand in for a Wii Remote held sideways.
//
// The game reads its controllers through KPAD (the Wii Remote library). Those
// calls are replaced (runtime/hle) by ones that report a single remote on
// channel 0 whose buttons come from here. Which key or gamepad button acts as
// which remote button is read from a controls file (see load()), so a launcher
// can change it; without one the defaults below apply.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace input {

// Wii Remote button bits as the game sees them (WPAD_BUTTON_*).
enum : uint32_t {
    kWpadLeft = 0x0001,
    kWpadRight = 0x0002,
    kWpadDown = 0x0004,
    kWpadUp = 0x0008,
    kWpadPlus = 0x0010,
    kWpadTwo = 0x0100,
    kWpadOne = 0x0200,
    kWpadB = 0x0400,
    kWpadA = 0x0800,
    kWpadMinus = 0x1000,
    kWpadHome = 0x8000,
};

// What a player can do, independent of the remote's orientation.
enum Action { Left, Right, Up, Down, Jump, Run, A, B, Plus, Minus, Home, Shake, kActionCount };
const char* action_name(int action);

// Reads the controls file (lines like "key.Jump = Space, Z" and "pad.Jump = A").
// A missing file keeps the defaults. Returns a message for each line it skipped.
std::string load(const std::string& path);
// The controls as a file, for writing out the defaults or a launcher's edits.
std::string to_text();

// Keyboard events from the window (Windows virtual-key codes).
void key(int code, bool down);
void release_all_keys();  // the window lost focus

struct Remote {
    uint32_t buttons = 0;  // WPAD bits, already turned for a sideways remote
    bool shaking = false;
};
// The current state of the remote on `chan` (only channel 0 is connected).
Remote poll(int chan);
bool connected(int chan);

// For the launcher: the codes bound to an action (keyboard virtual-key codes, or
// gamepad bits as in the controls file), changing them, and their names.
std::vector<int> bindings(bool pad, int action);
void set_bindings(bool pad, int action, const std::vector<int>& codes);
std::string code_name(bool pad, int code);
void reset_defaults();
// Buttons held on any connected gamepad right now (the bits of the pad.* names).
uint32_t pad_buttons();

// For unattended tests: "A@20,Jump@31.5" taps that action at those seconds from now.
void set_autopress(const std::string& spec);

}  // namespace input
