#include "input.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <sstream>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <xinput.h>
#endif

namespace input {
namespace {

const char* const kActionNames[kActionCount] = {"Left", "Right", "Up", "Down", "Jump", "Run",
                                                "A",    "B",     "Plus", "Minus", "Home", "Shake"};

// Remote bits for each action, for a remote held sideways (D-pad on the left):
// pushing the pad towards the screen's left is the remote's "up", and so on.
const uint32_t kActionBits[kActionCount] = {kWpadUp, kWpadDown, kWpadRight, kWpadLeft, kWpadTwo, kWpadOne,
                                            kWpadA,  kWpadB,    kWpadPlus,  kWpadMinus, kWpadHome, 0};

struct Name {
    const char* name;
    int code;
};
// Keyboard: Windows virtual-key codes (left/right Shift and Ctrl are merged).
const Name kKeys[] = {
    {"Left", 0x25}, {"Up", 0x26}, {"Right", 0x27}, {"Down", 0x28}, {"Space", 0x20}, {"Enter", 0x0D},
    {"Shift", 0x10}, {"Ctrl", 0x11}, {"Alt", 0x12}, {"Tab", 0x09}, {"Backspace", 0x08},
    {"F1", 0x70}, {"F2", 0x71}, {"F3", 0x72}, {"F4", 0x73}, {"F5", 0x74}, {"F6", 0x75},
    {"F7", 0x76}, {"F8", 0x77}, {"F9", 0x78}, {"F10", 0x79}, {"F11", 0x7A}, {"F12", 0x7B},
    {"Insert", 0x2D}, {"Delete", 0x2E}, {"Home", 0x24}, {"End", 0x23}, {"PageUp", 0x21}, {"PageDown", 0x22},
    {"Semicolon", 0xBA}, {"Equals", 0xBB}, {"Comma", 0xBC}, {"Dash", 0xBD}, {"Period", 0xBE}, {"Slash", 0xBF},
    {"Backquote", 0xC0}, {"LBracket", 0xDB}, {"Backslash", 0xDC}, {"RBracket", 0xDD}, {"Quote", 0xDE},
    {"Num0", 0x60}, {"Num1", 0x61}, {"Num2", 0x62}, {"Num3", 0x63}, {"Num4", 0x64}, {"Num5", 0x65},
    {"Num6", 0x66}, {"Num7", 0x67}, {"Num8", 0x68}, {"Num9", 0x69}, {"NumPlus", 0x6B}, {"NumMinus", 0x6D},
    {"NumStar", 0x6A}, {"NumSlash", 0x6F}, {"NumPeriod", 0x6E}, {"CapsLock", 0x14},
};
// Gamepad (XInput) buttons; triggers and stick directions are given bits above 16.
const Name kPad[] = {
    {"DUp", 0x0001}, {"DDown", 0x0002}, {"DLeft", 0x0004}, {"DRight", 0x0008}, {"Start", 0x0010},
    {"Back", 0x0020}, {"LStick", 0x0040}, {"RStick", 0x0080}, {"LB", 0x0100}, {"RB", 0x0200},
    {"A", 0x1000}, {"B", 0x2000}, {"X", 0x4000}, {"Y", 0x8000}, {"LT", 0x10000}, {"RT", 0x20000},
    {"StickLeft", 0x40000}, {"StickRight", 0x80000}, {"StickUp", 0x100000}, {"StickDown", 0x200000},
};

std::mutex g_mutex;
std::array<std::vector<int>, kActionCount> g_key_map, g_pad_map;
std::array<bool, 256> g_down{};

struct Press {
    int action;
    double at;
};
std::vector<Press> g_autopress;
const auto g_start = std::chrono::steady_clock::now();

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}
bool iequal(const std::string& a, const char* b) {
    size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i)
        if (std::tolower((unsigned char)a[i]) != std::tolower((unsigned char)b[i])) return false;
    return true;
}
int key_code(const std::string& name) {
    if (name.size() == 1 && std::isalnum((unsigned char)name[0])) return std::toupper((unsigned char)name[0]);
    for (const Name& k : kKeys)
        if (iequal(name, k.name)) return k.code;
    if (name.size() > 2 && (name[0] == 'V' || name[0] == 'v') && (name[1] == 'K' || name[1] == 'k')) {  // VK<hex>
        char* end = nullptr;
        long v = std::strtol(name.c_str() + 2, &end, 16);
        if (end && !*end && v > 0 && v < 256) return int(v);
    }
    return -1;
}
int pad_code(const std::string& name) {
    for (const Name& p : kPad)
        if (iequal(name, p.name)) return p.code;
    return -1;
}
int action_of(const std::string& name) {
    for (int a = 0; a < kActionCount; ++a)
        if (iequal(name, kActionNames[a])) return a;
    return -1;
}

void set_defaults() {
    auto keys = [](int a, std::initializer_list<int> codes) { g_key_map[a] = codes; };
    auto pad = [](int a, std::initializer_list<int> codes) { g_pad_map[a] = codes; };
    keys(Left, {0x25}), keys(Right, {0x27}), keys(Up, {0x26}), keys(Down, {0x28});
    keys(Jump, {0x20, 'Z'}), keys(Run, {'X', 0x10}), keys(A, {0x0D}), keys(B, {'C'});
    keys(Plus, {'P'}), keys(Minus, {'M'}), keys(Home, {'H'}), keys(Shake, {0x11, 'S'});
    pad(Left, {0x0004, 0x40000}), pad(Right, {0x0008, 0x80000}), pad(Up, {0x0001, 0x100000}), pad(Down, {0x0002, 0x200000});
    pad(Jump, {0x1000}), pad(Run, {0x4000, 0x2000}), pad(A, {0x0200}), pad(B, {0x0100});
    pad(Plus, {0x0010}), pad(Minus, {0x0020}), pad(Home, {}), pad(Shake, {0x8000, 0x20000});
}
struct Init {
    Init() { set_defaults(); }
} g_init;

uint32_t pad_state();

std::string name_of(bool pad, int code) {
    if (!pad && code < 128 && std::isalnum(code)) return std::string(1, char(code));
    for (const Name& n : kKeys)
        if (!pad && n.code == code) return n.name;
    for (const Name& n : kPad)
        if (pad && n.code == code) return n.name;
    if (pad) return "?";
    char b[8];
    std::snprintf(b, sizeof b, "VK%02X", code);
    return b;
}

uint32_t pad_state() {
#ifdef _WIN32
    using GetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
    static GetState get = [] {
        for (const char* dll : {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"})
            if (HMODULE m = LoadLibraryA(dll)) return reinterpret_cast<GetState>(GetProcAddress(m, "XInputGetState"));
        return GetState(nullptr);
    }();
    if (!get) return 0;
    uint32_t bits = 0;
    for (DWORD i = 0; i < 4; ++i) {  // any connected pad drives player 1
        XINPUT_STATE s{};
        if (get(i, &s) != ERROR_SUCCESS) continue;
        bits |= s.Gamepad.wButtons;
        if (s.Gamepad.bLeftTrigger > 100) bits |= 0x10000;
        if (s.Gamepad.bRightTrigger > 100) bits |= 0x20000;
        const int dead = 16000;
        if (s.Gamepad.sThumbLX < -dead) bits |= 0x40000;
        if (s.Gamepad.sThumbLX > dead) bits |= 0x80000;
        if (s.Gamepad.sThumbLY > dead) bits |= 0x100000;
        if (s.Gamepad.sThumbLY < -dead) bits |= 0x200000;
    }
    return bits;
#else
    return 0;
#endif
}

}  // namespace

const char* action_name(int action) { return action >= 0 && action < kActionCount ? kActionNames[action] : "?"; }

std::string load(const std::string& path) {
    std::ifstream f(path);
    if (!f) return "";
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string problems, line;
    int n = 0;
    while (std::getline(f, line)) {
        ++n;
        line = trim(line.substr(0, line.find('#')));
        if (line.empty()) continue;
        size_t eq = line.find('='), dot = line.find('.');
        if (eq == std::string::npos || dot == std::string::npos || dot > eq) {
            problems += "line " + std::to_string(n) + ": expected key.<Action> = ... or pad.<Action> = ...\n";
            continue;
        }
        std::string kind = trim(line.substr(0, dot)), act = trim(line.substr(dot + 1, eq - dot - 1));
        int a = action_of(act);
        bool is_key = iequal(kind, "key"), is_pad = iequal(kind, "pad");
        if (a < 0 || (!is_key && !is_pad)) {
            problems += "line " + std::to_string(n) + ": unknown '" + kind + "." + act + "'\n";
            continue;
        }
        std::vector<int> codes;
        std::stringstream list(line.substr(eq + 1));
        for (std::string item; std::getline(list, item, ',');) {
            item = trim(item);
            if (item.empty()) continue;
            int code = is_key ? key_code(item) : pad_code(item);
            if (code < 0) problems += "line " + std::to_string(n) + ": unknown " + (is_key ? "key" : "pad button") + " '" + item + "'\n";
            else codes.push_back(code);
        }
        (is_key ? g_key_map : g_pad_map)[a] = codes;
    }
    return problems;
}

std::string to_text() {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string out =
        "# Controls for New Super Mario Bros. Wii on PC. The game sees a Wii Remote held sideways.\n"
        "# key.<Action> = keys (letters, digits, Left Right Up Down Space Enter Shift Ctrl Alt Tab Backspace F1-F12)\n"
        "# pad.<Action> = gamepad buttons (A B X Y LB RB LT RT Start Back LStick RStick DUp DDown DLeft DRight\n"
        "#                StickLeft StickRight StickUp StickDown)\n"
        "# Jump is the remote's 2 button, Run is 1, Shake is shaking the remote.\n";
    for (int kind = 0; kind < 2; ++kind)
        for (int a = 0; a < kActionCount; ++a) {
            out += std::string(kind ? "pad." : "key.") + kActionNames[a] + " =";
            const auto& codes = (kind ? g_pad_map : g_key_map)[a];
            for (size_t i = 0; i < codes.size(); ++i) out += (i ? ", " : " ") + name_of(kind != 0, codes[i]);
            out += "\n";
        }
    return out;
}

std::vector<int> bindings(bool pad, int action) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (action < 0 || action >= kActionCount) return {};
    return (pad ? g_pad_map : g_key_map)[size_t(action)];
}

void set_bindings(bool pad, int action, const std::vector<int>& codes) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (action >= 0 && action < kActionCount) (pad ? g_pad_map : g_key_map)[size_t(action)] = codes;
}

std::string code_name(bool pad, int code) { return name_of(pad, code); }

void reset_defaults() {
    std::lock_guard<std::mutex> lock(g_mutex);
    set_defaults();
}

uint32_t pad_buttons() { return pad_state(); }

void key(int code, bool down) {
    if (code == 0xA0 || code == 0xA1) code = 0x10;
    if (code == 0xA2 || code == 0xA3) code = 0x11;
    if (code >= 0 && code < 256) g_down[size_t(code)] = down;
}

void release_all_keys() { g_down.fill(false); }

bool connected(int chan) { return chan == 0; }

Remote poll(int chan) {
    Remote r;
    if (chan != 0) return r;
    const uint32_t pad = pad_state();
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    std::lock_guard<std::mutex> lock(g_mutex);
    for (int a = 0; a < kActionCount; ++a) {
        bool on = false;
        for (int k : g_key_map[a]) on |= g_down[size_t(k)];
        for (int p : g_pad_map[a]) on |= (pad & uint32_t(p)) != 0;
        for (const Press& p : g_autopress) on |= p.action == a && now >= p.at && now < p.at + 0.15;
        if (!on) continue;
        r.buttons |= kActionBits[a];
        if (a == Shake) r.shaking = true;
    }
    return r;
}

void set_autopress(const std::string& spec) {
    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_start).count();
    std::lock_guard<std::mutex> lock(g_mutex);
    std::stringstream list(spec);
    for (std::string item; std::getline(list, item, ',');) {
        size_t at = item.find('@');
        if (at == std::string::npos) continue;
        int a = action_of(trim(item.substr(0, at)));
        if (a >= 0) g_autopress.push_back({a, now + std::atof(item.substr(at + 1).c_str())});
        else std::fprintf(stderr, "[input] unknown action in autopress: %s\n", item.c_str());
    }
}

}  // namespace input
