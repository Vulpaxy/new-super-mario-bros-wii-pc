// nsmbw: boots the recompiled game.
//
//   nsmbw <extracted game folder>
//
// This first version sets up memory the way the Wii's boot process leaves it,
// loads main.dol, jumps to the entry point, and logs where execution stops
// (unknown indirect call, untranslated instruction, hardware access) so the
// runtime can be filled in step by step.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "dol_loader.h"
#include "ppc_context.h"

namespace fs = std::filesystem;

namespace {

std::map<uint32_t, uint32_t> g_sprs;
std::set<uint32_t> g_logged_pages;
std::vector<uint8_t> g_scratch(0x10000);  // backing for unknown/MMIO addresses
uint64_t g_indirect_calls = 0;
const auto g_start = std::chrono::steady_clock::now();

[[noreturn]] void stop(ppc::Context& ctx, const char* why) {
    std::fprintf(stderr, "\n=== stopped: %s\n", why);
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
}

}  // namespace

namespace ppc {

void call_indirect(Context& ctx, uint32_t target) {
    ++g_indirect_calls;
    uint32_t lo = 0, hi = kFunctionCount;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (kFunctionTable[mid].address < target) lo = mid + 1;
        else hi = mid;
    }
    if (lo < kFunctionCount && kFunctionTable[lo].address == target) return kFunctionTable[lo].fn(ctx);
    char why[96];
    std::snprintf(why, sizeof why, "indirect call to %08X, which is not the start of a known function", target);
    stop(ctx, why);
}

void unimplemented(Context& ctx, uint32_t addr, uint32_t raw) {
    char why[96];
    std::snprintf(why, sizeof why, "untranslated instruction %08X at %08X", raw, addr);
    stop(ctx, why);
}

uint8_t* translate_slow(Context& ctx, uint32_t ea) {
    // Hardware registers (0xCC000000 / 0xCD000000) and anything unmapped: log the first
    // access to each 4 KB page and back it with scratch memory that reads as zero.
    if (g_logged_pages.insert(ea & ~0xFFFu).second)
        std::fprintf(stderr, "[hw] first access to %08X (lr=%08X)\n", ea, ctx.lr);
    if (g_logged_pages.size() > 512) stop(ctx, "too many unknown memory pages touched");
    return g_scratch.data() + (ea & 0xFFFC);
}

uint32_t read_spr(Context&, uint32_t spr) { return g_sprs[spr]; }
void write_spr(Context&, uint32_t spr, uint32_t value) { g_sprs[spr] = value; }

uint32_t read_timebase(Context&, int upper) {
    // Broadway's timebase runs at 60.75 MHz.
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_start).count();
    uint64_t tb = uint64_t(ns) * 6075 / 100000;
    return upper ? uint32_t(tb >> 32) : uint32_t(tb);
}

}  // namespace ppc

int main(int argc, char** argv) {
    if (argc != 2) {
        std::fprintf(stderr, "usage: nsmbw <extracted game folder>\n");
        return 2;
    }
    fs::path game = argv[1];
    if (!fs::exists(game / "sys" / "main.dol") && fs::exists(game / "DATA" / "sys" / "main.dol")) game /= "DATA";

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
    ctx.gpr[1] = 0x816FFFF0;  // provisional stack until the game sets its own
    std::fprintf(stderr, "booting %s at %08X (%u recompiled functions)\n", game.string().c_str(), entry,
                 ppc::kFunctionCount);
    ppc::call_indirect(ctx, entry);
    std::fprintf(stderr, "entry point returned\n");
    return 0;
}
