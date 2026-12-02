// nsmbw: boots the recompiled game.
//
//   nsmbw <extracted game folder> [--nand <folder>] [--controls <file>] [--no-window] [--watchdog <seconds>]
//
// --nand: folder standing in for the console's internal storage (saves, settings).
// --controls: which keys and gamepad buttons do what (default: controls.ini next to
// the game folder, written with the defaults if it does not exist).
//
// --watchdog N: after N seconds, print the most recently entered functions, the
// most-called functions and the most-polled hardware registers, then exit.
// Function tracing needs a build with -DNSMBW_TRACE=ON.
//
// This first version sets up memory the way the Wii's boot process leaves it,
// loads main.dol, jumps to the entry point, and logs where execution stops
// (unknown indirect call, untranslated instruction, hardware access) so the
// runtime can be filled in step by step.
#include <algorithm>
#include <fstream>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <timeapi.h>
#endif

#include "disc_files.h"
#include "dol_loader.h"
#include "ios.h"
#include "input.h"
#include "mmio.h"
#include "window.h"
#include "ppc_context.h"

namespace fs = std::filesystem;

namespace {

std::map<uint32_t, uint32_t> g_sprs;
std::set<uint32_t> g_logged_pages;
std::vector<uint8_t> g_scratch(0x10000);  // backing for unknown/MMIO addresses
uint64_t g_indirect_calls = 0;

// --- Tracing (only fed when built with PPC_ENABLE_TRACE) ---------------------
std::array<std::atomic<uint32_t>, 256> g_recent{};
std::atomic<uint32_t> g_recent_pos{0};
std::unordered_map<uint32_t, uint64_t> g_calls;  // written by the game thread only
std::atomic<uint64_t> g_total_calls{0};

ppc::Context* g_ctx = nullptr;

// The SDK's thread list (OSThread: state +0x2C8, suspend +0x2CC, priority +0x2D0,
// waiting queue +0x2DC, next active +0x2FC; list head at 0x800000DC), with each
// thread's saved call chain, so it is clear what everything is waiting for.
void dump_threads() {
    if (!g_ctx) return;
    ppc::Context& c = *g_ctx;
    static const char* states[] = {"?", "ready", "running", "?", "waiting", "?", "?", "?", "dead"};
    std::fprintf(stderr, "OS threads (current %08X):\n", ppc::read32(c, 0x800000E4));
    uint32_t t = ppc::read32(c, 0x800000DC);
    for (int n = 0; t && n < 64; ++n, t = ppc::read32(c, t + 0x2FC)) {
        if ((t >> 28) != 8) break;
        uint16_t state = ppc::read16(c, t + 0x2C8);
        std::fprintf(stderr, "  thread %08X %-7s prio %2u suspend %d queue %08X  frames:", t, state < 9 ? states[state] : "?",
                     ppc::read32(c, t + 0x2D0), int32_t(ppc::read32(c, t + 0x2CC)), ppc::read32(c, t + 0x2DC));
        uint32_t sp = ppc::read32(c, t + 4);
        for (int f = 0; f < 10 && (sp >> 28) == 8; ++f) {
            uint32_t lr = ppc::read32(c, sp + 4);
            if (lr) std::fprintf(stderr, " %08X", lr);
            uint32_t next = ppc::read32(c, sp);
            if (next <= sp) break;
            sp = next;
        }
        std::fprintf(stderr, "\n");
    }
}

void report(const char* why) {
    std::fprintf(stderr, "\n=== %s\n", why);
    uint32_t pos = g_recent_pos.load();
    if (g_total_calls.load()) {
        std::fprintf(stderr, "last functions entered (oldest first):\n ");
        for (uint32_t i = 0; i < 64; ++i) {
            uint32_t a = g_recent[(pos - 64 + i) & 255].load();
            if (a) std::fprintf(stderr, " %08X", a);
        }
        std::vector<std::pair<uint64_t, uint32_t>> top;
        for (auto& [a, n] : g_calls) top.push_back({n, a});
        std::sort(top.rbegin(), top.rend());
        std::fprintf(stderr, "\nmost-called functions (of %llu calls):\n", (unsigned long long)g_total_calls.load());
        for (size_t i = 0; i < top.size() && i < 20; ++i)
            std::fprintf(stderr, "  %08X  %llu\n", top[i].second, (unsigned long long)top[i].first);
    } else {
        std::fprintf(stderr, "(function trace off: build with -DNSMBW_TRACE=ON)\n");
    }
    auto regs = hw::stats();
    std::sort(regs.begin(), regs.end(), [](auto& x, auto& y) { return x.second.reads + x.second.writes > y.second.reads + y.second.writes; });
    std::fprintf(stderr, "hardware registers (most used first):\n");
    for (size_t i = 0; i < regs.size() && i < 24; ++i)
        std::fprintf(stderr, "  %08X  reads %-10llu writes %-8llu last %08X\n", regs[i].first,
                     (unsigned long long)regs[i].second.reads, (unsigned long long)regs[i].second.writes,
                     regs[i].second.last_value);
    std::fprintf(stderr, "%s\n%s\n", ppc::interrupt_summary().c_str(), hw::summary().c_str());
    dump_threads();
}

[[noreturn]] void stop(ppc::Context& ctx, const char* why) {
    report(why);
    std::fprintf(stderr, "lr=%08X ctr=%08X cr=%08X sp(r1)=%08X\n", ctx.lr, ctx.ctr, ctx.cr, ctx.gpr[1]);
    for (int i = 0; i < 32; i += 4)
        std::fprintf(stderr, "r%-2d %08X  r%-2d %08X  r%-2d %08X  r%-2d %08X\n", i, ctx.gpr[i], i + 1, ctx.gpr[i + 1],
                     i + 2, ctx.gpr[i + 2], i + 3, ctx.gpr[i + 3]);
    std::fprintf(stderr, "indirect calls made: %llu\n", (unsigned long long)g_indirect_calls);
    std::exit(1);
}

void put32(ppc::Context& ctx, uint32_t ea, uint32_t v) { ppc::write32(ctx, ea, v); }

// Low-memory values the Wii's boot code normally leaves behind. Approximate:
// they follow what emulators set up when booting a DOL directly.
void setup_low_memory(ppc::Context& ctx, const fs::path& game) {
    std::ifstream boot(game / "sys" / "boot.bin", std::ios::binary);
    uint8_t hdr[0x20]{};
    boot.read(reinterpret_cast<char*>(hdr), sizeof hdr);
    for (uint32_t i = 0; i < 0x20; ++i) ppc::write8(ctx, 0x80000000 + i, hdr[i]);  // disc ID etc.
    put32(ctx, 0x80000020, 0x0D15EA5E);  // boot magic
    put32(ctx, 0x80000024, 0x00000001);  // version
    put32(ctx, 0x80000028, ppc::kMem1Size);
    put32(ctx, 0x8000002C, 0x00000023);  // console type: retail Wii
    put32(ctx, 0x800000F8, 243000000);   // bus clock
    put32(ctx, 0x800000FC, 729000000);   // CPU clock
    put32(ctx, 0x80003100, ppc::kMem1Size);
    put32(ctx, 0x80003104, ppc::kMem1Size);
    put32(ctx, 0x80003118, ppc::kMem2Size);
    put32(ctx, 0x8000311C, ppc::kMem2Size);
    put32(ctx, 0x80003120, 0x93400000);  // end of usable MEM2
    put32(ctx, 0x80003124, 0x90000800);  // MEM2 arena lo
    put32(ctx, 0x80003128, 0x933E0000);  // MEM2 arena hi (REL modules sit above 0x93400000)
    put32(ctx, 0x80003130, 0x933E0000);  // IPC buffer lo
    put32(ctx, 0x80003134, 0x93400000);  // IPC buffer hi
    put32(ctx, 0x80003138, 0x00000011);  // Hollywood version
    put32(ctx, 0x80003140, 0x00380000);  // IOS version (IOS56)
    put32(ctx, 0x80003188, 0x00380000);  // IOS version the game asked for

    // The disc's file system table, which the apploader would have loaded: top of MEM1.
    fsys::DiscFiles disc;
    std::string err;
    if (disc.open(game, err)) {
        const auto& fst = disc.fst();
        uint32_t at = (0x81800000u - uint32_t(fst.size())) & ~0x1Fu;
        for (size_t i = 0; i < fst.size(); ++i) ppc::write8(ctx, at + uint32_t(i), fst[i]);
        put32(ctx, 0x80000038, at);                       // FST location
        put32(ctx, 0x8000003C, uint32_t(fst.size()));     // FST max size
    } else {
        std::fprintf(stderr, "warning: %s; the game will not find its files\n", err.c_str());
    }
}

}  // namespace

namespace ppc {

Function lookup_function(Context& ctx, uint32_t target) {
    ++g_indirect_calls;
    uint32_t lo = 0, hi = kFunctionCount;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (kFunctionTable[mid].address < target) lo = mid + 1;
        else hi = mid;
    }
    if (lo < kFunctionCount && kFunctionTable[lo].address == target) return kFunctionTable[lo].fn;
    char why[96];
    std::snprintf(why, sizeof why, "indirect call to %08X, which is not the start of a known function", target);
    stop(ctx, why);
}

void unimplemented(Context& ctx, uint32_t addr, uint32_t raw) {
    char why[96];
    std::snprintf(why, sizeof why, "untranslated instruction %08X at %08X", raw, addr);
    stop(ctx, why);
}

// L1 data cache locked as 16 KB of scratch memory at 0xE0000000 (LCEnable).
std::vector<uint8_t> g_locked_cache(0x4000);

uint8_t* translate_slow(Context& ctx, uint32_t ea) {
    if ((ea >> 14) == (0xE0000000u >> 14)) return g_locked_cache.data() + (ea & 0x3FFF);
    // Hardware registers (0xCC000000 / 0xCD000000) and anything unmapped: log the first
    // access to each 4 KB page and back it with scratch memory that reads as zero.
    if (g_logged_pages.insert(ea & ~0xFFFu).second)
        std::fprintf(stderr, "[hw] first access to %08X (lr=%08X)\n", ea, ctx.lr);
    if (g_logged_pages.size() > 512) stop(ctx, "too many unknown memory pages touched");
    return g_scratch.data() + (ea & 0xFFFC);
}

void halt_forever(Context& ctx, uint32_t addr) {
    char why[96];
    std::snprintf(why, sizeof why, "game halted itself at %08X (b .), usually after printing an error", addr);
    stop(ctx, why);
}

uint32_t mmio_read(Context&, uint32_t ea, int size) { return hw::read(ea, size); }
void mmio_write(Context&, uint32_t ea, uint32_t value, int size) { hw::write(ea, value, size); }

void trace_enter(Context&, uint32_t addr) {
    g_recent[g_recent_pos.fetch_add(1) & 255].store(addr);
    ++g_calls[addr];
    g_total_calls.fetch_add(1, std::memory_order_relaxed);
}

constexpr uint32_t kSprDec = 22;
uint32_t read_spr(Context&, uint32_t spr) { return spr == kSprDec ? read_decrementer() : g_sprs[spr]; }
constexpr uint32_t kSprDmaU = 922, kSprDmaL = 923;
void write_spr(Context& ctx, uint32_t spr, uint32_t value) {
    if (spr == kSprDec) return write_decrementer(value);
    if (spr == kSprDmaL && (value & 2)) {
        // Locked-cache DMA (LCLoadBlocks / LCStoreBlocks): runs instantly.
        // DMAU holds a physical address (0x0xxxxxxx MEM1, 0x1xxxxxxx MEM2): reach it
        // through the cached mapping.
        uint32_t u = g_sprs[kSprDmaU], mem = (u & ~0x1Fu) | 0x80000000u, lc = value & ~0x1Fu;
        uint32_t blocks = ((u & 0x1F) << 2) | ((value >> 2) & 3);
        if (!blocks) blocks = 128;
        for (uint32_t i = 0; i < blocks * 32; ++i) {
            if (value & 0x10) ppc::write8(ctx, lc + i, ppc::read8(ctx, mem + i));  // load into the cache
            else ppc::write8(ctx, mem + i, ppc::read8(ctx, lc + i));
        }
        value &= ~2u;  // transfer done
    }
    g_sprs[spr] = value;
}

}  // namespace ppc

int main(int argc, char** argv) {
    std::vector<std::string> pos;
    int watchdog = 0;
    bool no_window = false;
    std::string nand_arg, controls_arg;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--watchdog" && i + 1 < argc) watchdog = std::atoi(argv[++i]);
        else if (a == "--nand" && i + 1 < argc) nand_arg = argv[++i];
        else if (a == "--controls" && i + 1 < argc) controls_arg = argv[++i];
        else if (a == "--no-window") no_window = true;
        else pos.push_back(a);
    }
    if (pos.size() != 1) {
        std::fprintf(stderr, "usage: nsmbw <extracted game folder> [--nand <folder>] [--controls <file>] [--no-window] [--watchdog <seconds>]\n");
        return 2;
    }
    fs::path game = pos[0];
    // Save data and system settings: a "nand" folder next to the extracted game by default.
    fs::path nand = nand_arg.empty() ? fs::absolute(game).lexically_normal().parent_path() / "nand" : fs::path(nand_arg);
    if (fs::absolute(game).lexically_normal().filename().empty())  // path ended in a slash
        nand = fs::absolute(game).lexically_normal().parent_path().parent_path() / "nand";
    if (!fs::exists(game / "sys" / "main.dol") && fs::exists(game / "DATA" / "sys" / "main.dol")) game /= "DATA";
    // Controls: keyboard and gamepad in place of a Wii Remote.
    {
        fs::path controls = controls_arg.empty() ? nand.parent_path() / "controls.ini" : fs::path(controls_arg);
        if (!fs::exists(controls)) {
            std::ofstream(controls) << input::to_text();
            std::fprintf(stderr, "[input] wrote default controls to %s\n", controls.string().c_str());
        }
        std::string problems = input::load(controls.string());
        if (!problems.empty()) std::fprintf(stderr, "[input] %s: %s", controls.string().c_str(), problems.c_str());
        if (const char* auto_press = std::getenv("NSMBW_AUTOPRESS")) input::set_autopress(auto_press);
    }

    std::vector<uint8_t> mem1(ppc::kMem1Size), mem2(ppc::kMem2Size);
    ppc::Context ctx;
    ctx.mem1 = mem1.data();
    ctx.mem2 = mem2.data();
    ctx.msr = 0x00002032;  // FP available, MMU on (as left by the boot code)

    uint32_t entry = 0;
    std::string err;
    if (!ppc::load_dol(ctx, (game / "sys" / "main.dol").string(), entry, err)) {
        std::fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }
    setup_low_memory(ctx, game);
    ios::init(ctx.mem1, ctx.mem2, game, nand);
    hw::set_memory(ctx.mem1, ctx.mem2);
    if (!std::getenv("NSMBW_SYNC_GPU")) hw::start_gpu_thread();  // set to draw on the game thread (debugging)
    ppc::hle_init(game.string());
    g_ctx = &ctx;
    if (!no_window && !video::open("New Super Mario Bros. Wii", 640, 456))
        std::fprintf(stderr, "warning: no window on this platform; running without a picture\n");
    ppc::runtime_init(ctx);
    ctx.gpr[1] = 0x816FFFF0;  // provisional stack until the game sets its own
    std::fprintf(stderr, "booting %s at %08X (%u recompiled functions)\n", game.string().c_str(), entry,
                 ppc::kFunctionCount);
#ifdef _WIN32
    timeBeginPeriod(1);  // 1 ms sleeps, so the idle loop wakes on time for each frame
    // A host crash inside recompiled code: print the trace and registers instead of vanishing.
    SetUnhandledExceptionFilter([](EXCEPTION_POINTERS* info) -> LONG {
        char why[96];
        std::snprintf(why, sizeof why, "host exception %08lX at %p", info->ExceptionRecord->ExceptionCode,
                      info->ExceptionRecord->ExceptionAddress);
        report(why);
        std::fflush(stderr);
        return EXCEPTION_EXECUTE_HANDLER;
    });
#endif
    if (watchdog > 0) {
        std::thread([watchdog] {
            std::this_thread::sleep_for(std::chrono::seconds(watchdog));
            report("watchdog: still running, snapshot follows");
            std::fflush(stderr);
            std::_Exit(3);
        }).detach();
    }
    ppc::call_indirect(ctx, entry);
    std::fprintf(stderr, "entry point returned\n");
    video::close();
    return 0;
}
