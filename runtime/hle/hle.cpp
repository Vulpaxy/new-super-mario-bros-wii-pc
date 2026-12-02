// High-level replacements for game/SDK functions listed in runtime/hle/*.txt.
// The recompiler puts `if (ppc::hle_dispatch(ctx, addr)) return;` at the top of
// each listed function; handlers here run instead of the recompiled body.
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <vector>
#include <cstring>
#include <string>
#include <unordered_map>

#include "input.h"
#include "ppc_context.h"
#include "rel.h"

namespace ppc {
namespace {

using Handler = bool (*)(Context&);

std::string read_cstring(Context& c, uint32_t ea, size_t max = 4096) {
    std::string s;
    for (size_t i = 0; i < max; ++i) {
        char ch = char(read8(c, ea + uint32_t(i)));
        if (!ch) break;
        s += ch;
    }
    return s;
}

// printf for guest varargs: integer args in r4..r10 then the stack, doubles in f1..f8.
std::string guest_format(Context& c, const std::string& fmt, int first_gpr) {
    std::string out;
    int gpr = first_gpr, fpr = 1;
    uint32_t stack = c.gpr[1] + 8;
    auto next_int = [&]() -> uint32_t {
        if (gpr <= 10) return c.gpr[gpr++];
        uint32_t v = read32(c, stack);
        stack += 4;
        return v;
    };
    auto next_double = [&]() -> double { return fpr <= 8 ? c.fpr[fpr++] : 0.0; };
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') {
            out += fmt[i];
            continue;
        }
        size_t j = i + 1;
        while (j < fmt.size() && std::strchr("-+ #0123456789.lhz", fmt[j])) ++j;
        if (j >= fmt.size()) break;
        std::string spec = fmt.substr(i, j - i + 1);
        for (const char* mod : {"l", "h", "z"}) {
            for (size_t p; (p = spec.find(mod)) != std::string::npos;) spec.erase(p, 1);
        }
        char conv = fmt[j], buf[512];
        switch (conv) {
        case '%': out += '%'; break;
        case 'd': case 'i': std::snprintf(buf, sizeof buf, spec.c_str(), int32_t(next_int())); out += buf; break;
        case 'u': case 'x': case 'X': case 'o': case 'c':
            std::snprintf(buf, sizeof buf, spec.c_str(), next_int()); out += buf; break;
        case 'p': std::snprintf(buf, sizeof buf, "0x%08X", next_int()); out += buf; break;
        case 's': {
            std::string s = read_cstring(c, next_int());
            std::snprintf(buf, sizeof buf, spec.c_str(), s.c_str());
            out += buf;
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G':
            std::snprintf(buf, sizeof buf, spec.c_str(), next_double()); out += buf; break;
        default: out += spec; break;
        }
        i = j;
    }
    return out;
}

bool os_report(Context& c) {
    std::string msg = guest_format(c, read_cstring(c, c.gpr[3]), 4);
    std::fprintf(stderr, "[game] %s", msg.c_str());
    if (msg.empty() || msg.back() != '\n') std::fputc('\n', stderr);
    return true;
}

// OSPanic(file, line, fmt, ...): print and stop.
bool os_panic(Context& c) {
    std::string msg = guest_format(c, read_cstring(c, c.gpr[5]), 6);
    std::fprintf(stderr, "[game] PANIC in \"%s\" line %u: %s\n", read_cstring(c, c.gpr[3]).c_str(), c.gpr[4], msg.c_str());
    halt_forever(c, c.lr);
}

// --- REL modules ---------------------------------------------------------------
// The recompiler linked every module at a fixed address (kRelModules). When the game
// links a module it has read into its heap, the pre-linked image is copied to that
// address instead, the module's header in the heap is given the same (absolute)
// fields OSLink would set, and the module joins the SDK's module list. The heap copy
// itself is not used.
std::filesystem::path g_game_root;
std::vector<rel::Module> g_modules;  // linked once, on first use

bool os_link(Context& c) {
    uint32_t hdr = c.gpr[3], id = read32(c, hdr);
    if (g_modules.empty()) {
        std::string err;
        g_modules = rel::load_folder(g_game_root / "files" / "rels", err);
        if (err.empty() && !g_modules.empty()) rel::link_all(g_modules, 0x94000000, err);
        if (!err.empty()) std::fprintf(stderr, "[rel] %s\n", err.c_str());
    }
    const rel::Module* m = nullptr;
    for (auto& mod : g_modules)
        if (mod.id == id) m = &mod;
    const RelModuleEntry* e = nullptr;
    for (const RelModuleEntry* t = kRelModules; t->name; ++t)
        if (t->id == id) e = t;
    if (!m || !e || e->address != m->address) {
        std::fprintf(stderr, "[rel] module %u at %08X was not recompiled (regenerate with --rels <game>/files/rels)\n", id, hdr);
        halt_forever(c, c.lr);
    }
    for (size_t i = 0; i < m->image.size(); ++i) write8(c, m->address + uint32_t(i), m->image[i]);
    for (uint32_t i = 0; i < m->bss_size; ++i) write8(c, m->bss_address + i, 0);
    // Header in the game's copy: everything after the list links, from the linked image.
    for (uint32_t off = 0x0C; off < 0x4C && off < m->image.size(); ++off) write8(c, hdr + off, m->image[off]);
    // Append to the module list (head 0x800030C8, tail 0x800030CC).
    uint32_t tail = read32(c, 0x800030CC);
    if (tail) write32(c, tail + 4, hdr);
    else write32(c, 0x800030C8, hdr);
    write32(c, hdr + 4, 0);
    write32(c, hdr + 8, tail);
    write32(c, 0x800030CC, hdr);
    std::fprintf(stderr, "[rel] linked %s (id %u) at %08X, bss %08X; prolog %08X\n", m->name.c_str(), id, m->address,
                 m->bss_address, read32(c, hdr + rel::kPrologOffset));
    c.gpr[3] = 1;
    return true;
}

// Unlinking would undo relocations in the fixed image; modules simply stay.
bool os_unlink(Context& c) {
    std::fprintf(stderr, "[rel] module %u unlink ignored\n", read32(c, c.gpr[3]));
    c.gpr[3] = 1;
    return true;
}

// --- Controllers. The game reads Wii Remotes through KPAD; these report one remote
// on channel 0, driven by the keyboard and gamepads (runtime/input), and no others.

constexpr int32_t kWpadErrNone = 0, kWpadErrNoController = -1;
constexpr uint32_t kKpadStatusSize = 0xB0;  // this game's KPAD (from the size of its read buffer)

struct RemoteMemory {
    uint32_t last_buttons = 0;
    int shake_frames = 0;  // frames left of the current shake
    bool was_shaking = false;
};
RemoteMemory g_remote[4];
uint32_t g_connect_callback[4] = {};
bool g_connect_sent[4] = {};
// Callbacks of asynchronous requests, answered at the game's next controller read
// (calling them from inside the request could run before the game marks it pending).
struct PendingCallback {
    uint32_t fn, chan;
    int32_t result;
};
std::vector<PendingCallback> g_pending;

// Calls a guest function, keeping the registers our caller expects us to keep.
void call_guest(Context& c, uint32_t fn, uint32_t a0, uint32_t a1) {
    uint32_t saved[13];
    std::memcpy(saved, c.gpr, sizeof saved);
    const uint32_t lr = c.lr, ctr = c.ctr;
    c.gpr[3] = a0, c.gpr[4] = a1;
    c.lr = 0;
    call_indirect(c, fn);
    std::memcpy(c.gpr, saved, sizeof saved);
    c.lr = lr, c.ctr = ctr;
}

// Tell the game the remote on channel 0 is connected, once it is listening.
void announce_connection(Context& c) {
    if (g_connect_callback[0] && !g_connect_sent[0]) {
        g_connect_sent[0] = true;
        std::fprintf(stderr, "[input] remote 0 connected (callback %08X)\n", g_connect_callback[0]);
        call_guest(c, g_connect_callback[0], 0, uint32_t(kWpadErrNone));
    }
}

// One KPADStatus sample: buttons with their edges, gravity at rest (a shake swings
// the acceleration hard for a few frames), no pointer, plain remote.
void write_kpad_status(Context& c, int chan, uint32_t buf) {
    const input::Remote r = input::poll(chan);
    RemoteMemory& m = g_remote[chan];
    for (uint32_t i = 0; i < kKpadStatusSize; i += 4) write32(c, buf + i, 0);
    write32(c, buf + 0x00, r.buttons);
    write32(c, buf + 0x04, r.buttons & ~m.last_buttons);
    write32(c, buf + 0x08, m.last_buttons & ~r.buttons);
    m.last_buttons = r.buttons;
    if (r.shaking && !m.was_shaking) m.shake_frames = 8;
    m.was_shaking = r.shaking;
    float ax = 0.0f, ay = -1.0f, az = 0.0f;  // guess: resting remote reads 1 g along -y
    if (m.shake_frames > 0) {
        const float swing = (m.shake_frames & 1) ? 3.0f : -3.0f;
        ax += swing, ay += swing;
        --m.shake_frames;
    }
    write_f32(c, buf + 0x0C, ax), write_f32(c, buf + 0x10, ay), write_f32(c, buf + 0x14, az);
    write_f32(c, buf + 0x18, std::sqrt(ax * ax + ay * ay + az * az));  // acc_value
    write_f32(c, buf + 0x48, 1.0f);                                    // dist: a typical distance
    write_f32(c, buf + 0x54, 0.0f), write_f32(c, buf + 0x58, -1.0f);    // acc_vertical
    write8(c, buf + 0x5C, 0);  // dev_type: plain Wii Remote
    write8(c, buf + 0x5D, 0);  // wpad_err: none
    write8(c, buf + 0x5E, 0);  // dpd_valid_fg: pointer not seen
    write8(c, buf + 0x5F, 3);  // data_format: buttons, motion, pointer (guess)
}

int32_t kpad_read_common(Context& c, uint32_t err_ptr) {
    const int32_t chan = int32_t(c.gpr[3]);
    const uint32_t buf = c.gpr[4], len = c.gpr[5];
    if (chan < 0 || chan > 3 || !input::connected(chan)) {
        if (err_ptr) write32(c, err_ptr, uint32_t(kWpadErrNoController));
        return 0;
    }
    announce_connection(c);
    if (!g_pending.empty()) {
        std::vector<PendingCallback> now;
        now.swap(g_pending);
        for (const PendingCallback& p : now) call_guest(c, p.fn, p.chan, uint32_t(p.result));
    }
    if (err_ptr) write32(c, err_ptr, uint32_t(kWpadErrNone));
    if (!len || !buf) return 0;
    write_kpad_status(c, chan, buf);
    return 1;
}

// s32 KPADRead(s32 chan, KPADStatus* buf, u32 length)
bool kpad_read(Context& c) {
    c.gpr[3] = uint32_t(kpad_read_common(c, 0));
    return true;
}
// s32 KPADReadEx(s32 chan, KPADStatus* buf, u32 length, s32* result)
bool kpad_read_ex(Context& c) {
    c.gpr[3] = uint32_t(kpad_read_common(c, c.gpr[6]));
    return true;
}
// s32 WPADProbe(s32 chan, u32* type)
bool wpad_probe(Context& c) {
    const int32_t chan = int32_t(c.gpr[3]);
    const bool on = chan >= 0 && chan <= 3 && input::connected(chan);
    if (c.gpr[4]) write32(c, c.gpr[4], on ? 0u : 253u);  // WPAD_DEV_CORE, or WPAD_DEV_NOT_FOUND
    c.gpr[3] = uint32_t(on ? kWpadErrNone : kWpadErrNoController);
    return true;
}
// WPADConnectCallback WPADSetConnectCallback(s32 chan, WPADConnectCallback cb)
bool wpad_set_connect_callback(Context& c) {
    const int32_t chan = int32_t(c.gpr[3]);
    uint32_t old = 0;
    if (chan >= 0 && chan <= 3) {
        old = g_connect_callback[chan];
        g_connect_callback[chan] = c.gpr[4];
        if (c.gpr[4] != old) g_connect_sent[chan] = false;  // a new listener hears about it again
    }
    c.gpr[3] = old;
    return true;
}

// s32 WPADGetInfoAsync(s32 chan, WPADInfo* info, WPADCallback cb): the remote's
// status (the game asks before building the player entry screen). Full battery,
// LED 1 lit, nothing plugged in, pointer and speaker off.
bool wpad_get_info_async(Context& c) {
    const int32_t chan = int32_t(c.gpr[3]);
    const uint32_t info = c.gpr[4], cb = c.gpr[5];
    if (chan < 0 || chan > 3 || !input::connected(chan)) {
        c.gpr[3] = uint32_t(kWpadErrNoController);
        return true;
    }
    if (info) {
        for (uint32_t i = 0; i < 0x18; i += 4) write32(c, info + i, 0);  // dpd, speaker, attach, low battery, near empty
        write8(c, info + 0x14, 4);                    // battery level (0-4)
        write8(c, info + 0x15, uint8_t(1u << chan));  // LEDs
    }
    static bool logged = false;
    if (!logged) logged = true, std::fprintf(stderr, "[input] remote %d status requested (callback %08X)\n", chan, cb);
    if (cb) g_pending.push_back({cb, uint32_t(chan), kWpadErrNone});
    c.gpr[3] = uint32_t(kWpadErrNone);
    return true;
}
// s32 WPADGetInfo(s32 chan, WPADInfo* info): the same, at once.
bool wpad_get_info(Context& c) {
    c.gpr[5] = 0;
    return wpad_get_info_async(c);
}

// s32 WPADControlSpeaker(s32 chan, u32 command, WPADCallback cb): off 0, on 1,
// mute 2, unmute 3, play 4. The sound library turns the remote's speaker on when
// a player joins and retries until it hears back. Accepted (the sound is not
// played), with the callback at the next controller read.
bool g_speaker_on[4] = {};
bool wpad_control_speaker(Context& c) {
    const int32_t chan = int32_t(c.gpr[3]);
    const uint32_t cmd = c.gpr[4], cb = c.gpr[5];
    if (chan < 0 || chan > 3 || !input::connected(chan)) {
        c.gpr[3] = uint32_t(kWpadErrNoController);
        return true;
    }
    if (cmd == 0) g_speaker_on[chan] = false;
    else if (cmd == 1) g_speaker_on[chan] = true;
    static bool logged = false;
    if (!logged) logged = true, std::fprintf(stderr, "[input] remote %d speaker command %u (callback %08X)\n", chan, cmd, cb);
    if (cb) g_pending.push_back({cb, uint32_t(chan), kWpadErrNone});
    c.gpr[3] = uint32_t(kWpadErrNone);
    return true;
}
// BOOL WPADIsSpeakerEnabled(s32 chan)
bool wpad_is_speaker_enabled(Context& c) {
    const int32_t chan = int32_t(c.gpr[3]);
    c.gpr[3] = chan >= 0 && chan <= 3 && g_speaker_on[chan] ? 1u : 0u;
    return true;
}

// The game's "is this sound still playing?" (sound manager, id). No sound is mixed
// yet, so the sound library would report every started sound as playing for
// ever, and scenes that wait for a jingle to end (after Select Players, for one)
// never move on. Until voices are processed: nothing is playing.
bool sound_is_playing(Context& c) {
    c.gpr[3] = 0;
    return true;
}

// Cache maintenance has no meaning on PC.
bool no_op(Context&) { return true; }

const std::unordered_map<std::string, Handler>& handlers_by_name() {
    static const std::unordered_map<std::string, Handler> m = {
        {"OSReport", os_report},
        {"OSPanic", os_panic},
        {"DCFlushRange", no_op},
        {"DCStoreRange", no_op},
        {"DCInvalidateRange", no_op},
        {"OSLink", os_link},
        {"OSLinkFixed", os_link},
        {"OSUnlink", os_unlink},
        {"KPADRead", kpad_read},
        {"KPADReadEx", kpad_read_ex},
        {"WPADProbe", wpad_probe},
        {"WPADSetConnectCallback", wpad_set_connect_callback},
        {"WPADGetInfoAsync", wpad_get_info_async},
        {"WPADGetInfo", wpad_get_info},
        {"WPADControlSpeaker", wpad_control_speaker},
        {"WPADIsSpeakerEnabled", wpad_is_speaker_enabled},
        {"SoundIsPlaying", sound_is_playing},
        {"OSSaveContext", hle_os_save_context},
        {"OSLoadContext", hle_os_load_context},
    };
    return m;
}

const std::unordered_map<uint32_t, Handler>& handlers_by_address() {
    static const std::unordered_map<uint32_t, Handler> m = [] {
        std::unordered_map<uint32_t, Handler> r;
        for (const HleEntry* e = kHleTable; e->name; ++e) {
            auto it = handlers_by_name().find(e->name);
            if (it != handlers_by_name().end()) r[e->address] = it->second;
            else std::fprintf(stderr, "[hle] no handler for %s (%08X)\n", e->name, e->address);
        }
        for (const char* needed : {"OSSaveContext", "OSLoadContext"}) {
            bool found = false;
            for (const HleEntry* e = kHleTable; e->name; ++e) found |= std::strcmp(e->name, needed) == 0;
            if (!found) std::fprintf(stderr, "[hle] %s not found in this game: threads will not switch\n", needed);
        }
        return r;
    }();
    return m;
}

}  // namespace

void hle_init(const std::string& game_root) { g_game_root = game_root; }

bool hle_dispatch(Context& ctx, uint32_t addr) {
    auto it = handlers_by_address().find(addr);
    return it != handlers_by_address().end() && it->second(ctx);
}

}  // namespace ppc
