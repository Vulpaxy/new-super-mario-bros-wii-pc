// CPU state and memory access used by recompiled PowerPC (Broadway) code.
// Generated code includes this header; keep it small and inline-friendly.
#pragma once
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace ppc {

struct Context {
    uint32_t gpr[32]{};
    double fpr[32]{};
    double ps1[32]{};  // second paired-single slot
    uint32_t cr = 0;   // 8 fields of 4 bits, field 0 in the top nibble: LT GT EQ SO
    uint32_t lr = 0, ctr = 0;
    uint32_t xer_ca = 0, xer_so = 0, xer_ov = 0;
    uint32_t fpscr = 0;
    uint32_t msr = 0;
    uint32_t gqr[8]{};
    uint8_t* mem1 = nullptr;  // 24 MB at 0x80000000 (cached) / 0xC0000000 (uncached)
    uint8_t* mem2 = nullptr;  // 64 MB at 0x90000000 / 0xD0000000
    int32_t poll_budget = 0;  // loop back-edges left before the next interrupt check
};

constexpr uint32_t kMem1Size = 24u << 20;
constexpr uint32_t kMem2Size = 64u << 20;

// Hooks the runtime provides.
void unimplemented(Context& ctx, uint32_t addr, uint32_t raw);  // instruction the recompiler can't translate
uint8_t* translate_slow(Context& ctx, uint32_t ea);          // MMIO and anything outside MEM1/MEM2
uint32_t read_spr(Context& ctx, uint32_t spr);               // hardware SPRs (HID, WPAR, ...)
void write_spr(Context& ctx, uint32_t spr, uint32_t value);
uint32_t read_timebase(Context& ctx, int upper);

// The game branched to itself ("b ."): it has stopped on purpose, usually after an error report.
[[noreturn]] void halt_forever(Context& ctx, uint32_t addr);
// High-level replacement for a game function listed in the HLE table. Returns true if handled.
bool hle_dispatch(Context& ctx, uint32_t addr);
void hle_init(const std::string& game_root);  // extracted game folder (for REL modules)

// Interrupt check: generated code runs PPC_POLL() at loop back-edges and calls poll()
// directly when mtmsr turns interrupts on.
void poll(Context& ctx);
#define PPC_POLL() do { if (--ctx.poll_budget < 0) ::ppc::poll(ctx); } while (0)
// In the game's idle loop (nothing to run until an interrupt): wait for one instead
// of spinning a core, then check.
void idle(Context& ctx);
#define PPC_IDLE() ::ppc::idle(ctx)
// Runtime start-up (fibers, interrupt state). Call once before running guest code.
void runtime_init(Context& ctx);
uint32_t read_decrementer();
std::string interrupt_summary();  // counts per exception / interrupt cause, for reports
void write_decrementer(uint32_t value);
// Replacements for the SDK's context switch (see exceptions.cpp).
bool hle_os_save_context(Context& ctx);
bool hle_os_load_context(Context& ctx);

// Hardware registers (0xCC000000 / 0xCD000000 and their cached mirrors).
uint32_t mmio_read(Context& ctx, uint32_t ea, int size);
void mmio_write(Context& ctx, uint32_t ea, uint32_t value, int size);
inline bool is_mmio(uint32_t ea) {
    uint32_t top = ea >> 24;
    return top == 0xCC || top == 0xCD || top == 0x0C || top == 0x0D;
}

// Tail calls: guaranteed with Clang so loops that cross function splits don't grow the stack.
#if defined(__clang__)
#define PPC_TAILCALL(fn) [[clang::musttail]] return fn(ctx)
#define PPC_TAILCALL_INDIRECT(target) [[clang::musttail]] return ::ppc::lookup_function(ctx, target)(ctx)
#else
#define PPC_TAILCALL(fn) return fn(ctx)
#define PPC_TAILCALL_INDIRECT(target) return ::ppc::call_indirect(ctx, target)
#endif

#ifdef PPC_ENABLE_TRACE
void trace_enter(Context& ctx, uint32_t addr);
#define PPC_TRACE(addr) ::ppc::trace_enter(ctx, addr)
#else
#define PPC_TRACE(addr) ((void)0)
#endif

using Function = void (*)(Context&);
struct FunctionEntry {
    uint32_t address;
    Function fn;
};
// Sorted table emitted by the recompiler, used by call_indirect.
extern const FunctionEntry kFunctionTable[];
extern const uint32_t kFunctionCount;
// Functions the runtime replaces (address, name), terminated by {0, nullptr}.
struct HleEntry {
    uint32_t address;
    const char* name;
};
extern const HleEntry kHleTable[];
// REL modules the recompiler linked at fixed addresses, terminated by a null name.
struct RelModuleEntry {
    uint32_t id, address, bss_address, bss_size, image_size;
    const char* name;
};
extern const RelModuleEntry kRelModules[];
extern const uint32_t kRelRegionStart;  // 0 if there are none
// Runtime hook: the recompiled function at target (bctr/bctrl/blrl and unknown branches).
Function lookup_function(Context& ctx, uint32_t target);
inline void call_indirect(Context& ctx, uint32_t target) { lookup_function(ctx, target)(ctx); }

inline uint8_t* host(Context& ctx, uint32_t ea) {
    uint32_t off = ea & 0x0FFFFFFF;
    if ((ea & 0xB0000000) == 0x80000000 && off < kMem1Size) return ctx.mem1 + off;
    if ((ea & 0xB0000000) == 0x90000000 && off < kMem2Size) return ctx.mem2 + off;
    return translate_slow(ctx, ea);
}

inline uint32_t bswap32(uint32_t v) {
    return (v >> 24) | ((v >> 8) & 0xFF00) | ((v << 8) & 0xFF0000) | (v << 24);
}
inline uint16_t bswap16(uint16_t v) { return static_cast<uint16_t>((v >> 8) | (v << 8)); }

inline uint8_t read8(Context& c, uint32_t ea) {
    if (is_mmio(ea)) return uint8_t(mmio_read(c, ea, 1));
    return *host(c, ea);
}
inline uint16_t read16(Context& c, uint32_t ea) {
    if (is_mmio(ea)) return uint16_t(mmio_read(c, ea, 2));
    uint16_t v;
    std::memcpy(&v, host(c, ea), 2);
    return bswap16(v);
}
inline uint32_t read32(Context& c, uint32_t ea) {
    if (is_mmio(ea)) return mmio_read(c, ea, 4);
    uint32_t v;
    std::memcpy(&v, host(c, ea), 4);
    return bswap32(v);
}
inline uint64_t read64(Context& c, uint32_t ea) { return (uint64_t(read32(c, ea)) << 32) | read32(c, ea + 4); }
inline void write8(Context& c, uint32_t ea, uint8_t v) {
    if (is_mmio(ea)) return mmio_write(c, ea, v, 1);
    *host(c, ea) = v;
}
inline void write16(Context& c, uint32_t ea, uint16_t v) {
    if (is_mmio(ea)) return mmio_write(c, ea, v, 2);
    v = bswap16(v);
    std::memcpy(host(c, ea), &v, 2);
}
inline void write32(Context& c, uint32_t ea, uint32_t v) {
    if (is_mmio(ea)) return mmio_write(c, ea, v, 4);
    v = bswap32(v);
    std::memcpy(host(c, ea), &v, 4);
}
inline void write64(Context& c, uint32_t ea, uint64_t v) {
    write32(c, ea, uint32_t(v >> 32));
    write32(c, ea + 4, uint32_t(v));
}

inline float read_f32(Context& c, uint32_t ea) {
    uint32_t b = read32(c, ea);
    float f;
    std::memcpy(&f, &b, 4);
    return f;
}
inline double read_f64(Context& c, uint32_t ea) {
    uint64_t b = read64(c, ea);
    double d;
    std::memcpy(&d, &b, 8);
    return d;
}
inline void write_f32(Context& c, uint32_t ea, float f) {
    uint32_t b;
    std::memcpy(&b, &f, 4);
    write32(c, ea, b);
}
inline void write_f64(Context& c, uint32_t ea, double d) {
    uint64_t b;
    std::memcpy(&b, &d, 8);
    write64(c, ea, b);
}

// CR helpers. Field n occupies bits (28 - 4n)..(31 - 4n) counting from the LSB.
inline void set_cr_field(Context& c, int field, uint32_t bits4) {
    int shift = 28 - 4 * field;
    c.cr = (c.cr & ~(0xFu << shift)) | ((bits4 & 0xF) << shift);
}
inline bool cr_bit(const Context& c, int bit) { return (c.cr >> (31 - bit)) & 1; }
inline void set_cr_bit(Context& c, int bit, bool v) {
    uint32_t m = 1u << (31 - bit);
    c.cr = v ? (c.cr | m) : (c.cr & ~m);
}
inline void cmp_signed(Context& c, int field, int32_t a, int32_t b) {
    set_cr_field(c, field, (a < b ? 8 : a > b ? 4 : 2) | (c.xer_so & 1));
}
inline void cmp_unsigned(Context& c, int field, uint32_t a, uint32_t b) {
    set_cr_field(c, field, (a < b ? 8 : a > b ? 4 : 2) | (c.xer_so & 1));
}
inline void record(Context& c, uint32_t result) { cmp_signed(c, 0, int32_t(result), 0); }
inline void fcmp(Context& c, int field, double a, double b) {
    uint32_t bits = std::isnan(a) || std::isnan(b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
    set_cr_field(c, field, bits);
}

inline uint32_t rotl32(uint32_t v, uint32_t n) {
    n &= 31;
    return n ? (v << n) | (v >> (32 - n)) : v;
}
// PowerPC mask with bits mb..me set (bit 0 = MSB), wrapping when mb > me.
inline uint32_t mask(uint32_t mb, uint32_t me) {
    uint32_t a = 0xFFFFFFFFu >> mb, b = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
    return mb <= me ? (a & b) : (a | b);
}

inline uint32_t cntlzw(uint32_t v) {
    uint32_t n = 0;
    if (!v) return 32;
    while (!(v & 0x80000000u)) {
        v <<= 1;
        ++n;
    }
    return n;
}

// fctiwz: convert toward zero with saturation; result goes in the low word of the FPR bits.
inline double fctiwz(double v) {
    int32_t r;
    if (std::isnan(v)) r = INT32_MIN;
    else if (v >= 2147483647.0) r = INT32_MAX;
    else if (v <= -2147483648.0) r = INT32_MIN;
    else r = static_cast<int32_t>(v);
    uint64_t bits = 0xFFF8000000000000ull | uint32_t(r);
    double d;
    std::memcpy(&d, &bits, 8);
    return d;
}
inline uint32_t fpr_low_word(double d) {
    uint64_t b;
    std::memcpy(&b, &d, 8);
    return uint32_t(b);
}

// --- Paired singles (Gekko/Broadway) -------------------------------------
// GQRn: bits 0-2 store type, 8-13 store scale, 16-18 load type, 24-29 load scale.
// Types: 0 float, 4 u8, 5 u16, 6 s8, 7 s16.
inline double gqr_scale(uint32_t scale6) {
    int s = int(scale6 & 0x3F);
    if (s & 0x20) s -= 64;  // 6-bit signed
    return std::ldexp(1.0, s);
}

inline double psq_load_one(Context& c, uint32_t ea, uint32_t type, double scale) {
    switch (type) {
    case 4: return double(read8(c, ea)) / scale;
    case 5: return double(read16(c, ea)) / scale;
    case 6: return double(int8_t(read8(c, ea))) / scale;
    case 7: return double(int16_t(read16(c, ea))) / scale;
    default: return double(read_f32(c, ea));
    }
}

inline uint32_t psq_type_size(uint32_t type) { return type == 4 || type == 6 ? 1 : type == 5 || type == 7 ? 2 : 4; }

inline void psq_load(Context& c, uint32_t ea, int d, bool w, uint32_t i) {
    uint32_t g = c.gqr[i & 7], type = (g >> 16) & 7;
    double scale = gqr_scale(g >> 24);
    c.fpr[d] = psq_load_one(c, ea, type, scale);
    c.ps1[d] = w ? 1.0 : psq_load_one(c, ea + psq_type_size(type), type, scale);
}

inline double clampd(double v, double lo, double hi) { return v < lo ? lo : v > hi ? hi : v; }

inline void psq_store_one(Context& c, uint32_t ea, double v, uint32_t type, double scale) {
    switch (type) {
    case 4: write8(c, ea, uint8_t(clampd(v * scale, 0, 255))); break;
    case 5: write16(c, ea, uint16_t(clampd(v * scale, 0, 65535))); break;
    case 6: write8(c, ea, uint8_t(int8_t(clampd(v * scale, -128, 127)))); break;
    case 7: write16(c, ea, uint16_t(int16_t(clampd(v * scale, -32768, 32767)))); break;
    default: write_f32(c, ea, float(v)); break;
    }
}

inline void psq_store(Context& c, uint32_t ea, int s, bool w, uint32_t i) {
    uint32_t g = c.gqr[i & 7], type = g & 7;
    double scale = gqr_scale(g >> 8);
    psq_store_one(c, ea, c.fpr[s], type, scale);
    if (!w) psq_store_one(c, ea + psq_type_size(type), c.ps1[s], type, scale);
}

inline double rnd(double v) { return double(float(v)); }

}  // namespace ppc
