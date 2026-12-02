#include "emit.h"

#include <cstdarg>
#include <cstdio>

namespace recomp {
namespace {

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    return buf;
}

std::string hex(uint32_t v) { return fmt("0x%08Xu", v); }
std::string fn_name(uint32_t addr) { return fmt("f_%08X", addr); }
std::string label(uint32_t addr) { return fmt("L_%08X", addr); }

struct Fields {
    uint32_t raw;
    uint32_t op() const { return raw >> 26; }
    uint32_t rd() const { return (raw >> 21) & 31; }
    uint32_t ra() const { return (raw >> 16) & 31; }
    uint32_t rb() const { return (raw >> 11) & 31; }
    uint32_t rc() const { return (raw >> 6) & 31; }
    int32_t simm() const { return int16_t(raw & 0xFFFF); }
    uint32_t uimm() const { return raw & 0xFFFF; }
    bool rc_bit() const { return raw & 1; }
    uint32_t xo10() const { return (raw >> 1) & 0x3FF; }
    uint32_t xo9() const { return (raw >> 1) & 0x1FF; }
    uint32_t xo5() const { return (raw >> 1) & 0x1F; }
    uint32_t crfd() const { return (raw >> 23) & 7; }
    uint32_t crfs() const { return (raw >> 18) & 7; }
};

// Base register value for D/X-form addressing: rA = 0 means literal zero.
std::string base(uint32_t ra) { return ra == 0 ? std::string("0u") : fmt("r[%u]", ra); }

std::string rec(const Fields& f, uint32_t reg) { return f.rc_bit() ? fmt(" ppc::record(ctx, r[%u]);", reg) : ""; }

// Code to transfer control to an address outside the current function and not return here.
std::string tail_jump(uint32_t target, const EmitEnv& env) {
    if (env.is_function && env.is_function(target)) return fmt("{ PPC_TAILCALL(%s); }", fn_name(target).c_str());
    return fmt("{ PPC_TAILCALL_INDIRECT(%s); }", hex(target).c_str());
}

std::string call(uint32_t target, uint32_t ret, const EmitEnv& env) {
    std::string c = fmt("ctx.lr = %s; ", hex(ret).c_str());
    if (env.is_function && env.is_function(target)) return c + fn_name(target) + "(ctx);";
    return c + fmt("ppc::call_indirect(ctx, %s);", hex(target).c_str());
}

bool inside(uint32_t a, const EmitEnv& env) { return a >= env.func_start && a < env.func_end; }

// Condition for bc/bclr/bcctr. Appends any CTR decrement to `pre`.
std::string branch_condition(uint32_t bo, uint32_t bi, std::string& pre) {
    std::string cond;
    if (!(bo & 4)) {
        pre = "ctx.ctr--; ";
        cond = (bo & 2) ? "ctx.ctr == 0" : "ctx.ctr != 0";
    }
    if (!(bo & 16)) {
        std::string c = fmt("%sppc::cr_bit(ctx, %u)", (bo & 8) ? "" : "!", bi);
        cond = cond.empty() ? c : "(" + cond + ") && " + c;
    }
    return cond;
}

std::string guarded(const std::string& pre, const std::string& cond, const std::string& body) {
    if (cond.empty()) return pre + body;
    return pre + "if (" + cond + ") " + body;
}

EmitResult unimpl(uint32_t addr, uint32_t raw, const std::string& name) {
    EmitResult r;
    r.handled = false;
    r.mnemonic = name;
    r.code = fmt("ppc::unimplemented(ctx, %s, %s); // %s", hex(addr).c_str(), hex(raw).c_str(), name.c_str());
    return r;
}

EmitResult ok(const std::string& mnem, const std::string& code) {
    EmitResult r;
    r.mnemonic = mnem;
    r.code = code;
    return r;
}

// Integer loads/stores. `upd` = update form (writes EA back to rA).
EmitResult load_store(const char* mnem, uint32_t rd, uint32_t ra, const std::string& ea_expr, bool upd,
                      const std::string& action) {
    std::string c = "{ uint32_t ea = " + ea_expr + "; " + action;
    if (upd) c += fmt(" r[%u] = ea;", ra);
    c += " }";
    (void)rd;
    return ok(mnem, c);
}

std::string int_load(const char* kind, uint32_t rd) {
    std::string k = kind;
    if (k == "w") return fmt("r[%u] = ppc::read32(ctx, ea);", rd);
    if (k == "b") return fmt("r[%u] = ppc::read8(ctx, ea);", rd);
    if (k == "h") return fmt("r[%u] = ppc::read16(ctx, ea);", rd);
    if (k == "ha") return fmt("r[%u] = uint32_t(int32_t(int16_t(ppc::read16(ctx, ea))));", rd);
    if (k == "wbr") return fmt("r[%u] = ppc::bswap32(ppc::read32(ctx, ea));", rd);
    if (k == "hbr") return fmt("r[%u] = ppc::bswap16(ppc::read16(ctx, ea));", rd);
    return "";
}
std::string int_store(const char* kind, uint32_t rs) {
    std::string k = kind;
    if (k == "w") return fmt("ppc::write32(ctx, ea, r[%u]);", rs);
    if (k == "b") return fmt("ppc::write8(ctx, ea, uint8_t(r[%u]));", rs);
    if (k == "h") return fmt("ppc::write16(ctx, ea, uint16_t(r[%u]));", rs);
    if (k == "wbr") return fmt("ppc::write32(ctx, ea, ppc::bswap32(r[%u]));", rs);
    if (k == "hbr") return fmt("ppc::write16(ctx, ea, ppc::bswap16(uint16_t(r[%u])));", rs);
    return "";
}

// Single-precision result: round to float and mirror into ps1 (Broadway behaviour).
std::string single(uint32_t d, const std::string& expr) {
    return fmt("f[%u] = double(float(%s)); ctx.ps1[%u] = f[%u];", d, expr.c_str(), d, d);
}

EmitResult emit_op31(uint32_t addr, const Fields& f) {
    uint32_t d = f.rd(), a = f.ra(), b = f.rb();
    // XO-form arithmetic (OE bit ignored: overflow tracking is rarely used by games).
    switch (f.xo9()) {
    case 266: return ok("add", fmt("r[%u] = r[%u] + r[%u];", d, a, b) + rec(f, d));
    case 10: return ok("addc", fmt("{ uint64_t t = uint64_t(r[%u]) + r[%u]; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, b, d) + rec(f, d));
    case 138: return ok("adde", fmt("{ uint64_t t = uint64_t(r[%u]) + r[%u] + ctx.xer_ca; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, b, d) + rec(f, d));
    case 234: return ok("addme", fmt("{ uint64_t t = uint64_t(r[%u]) + 0xFFFFFFFFu + ctx.xer_ca; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, d) + rec(f, d));
    case 202: return ok("addze", fmt("{ uint64_t t = uint64_t(r[%u]) + ctx.xer_ca; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, d) + rec(f, d));
    case 40: return ok("subf", fmt("r[%u] = r[%u] - r[%u];", d, b, a) + rec(f, d));
    case 8: return ok("subfc", fmt("{ uint64_t t = uint64_t(~r[%u]) + r[%u] + 1; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, b, d) + rec(f, d));
    case 136: return ok("subfe", fmt("{ uint64_t t = uint64_t(~r[%u]) + r[%u] + ctx.xer_ca; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, b, d) + rec(f, d));
    case 232: return ok("subfme", fmt("{ uint64_t t = uint64_t(~r[%u]) + 0xFFFFFFFFu + ctx.xer_ca; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, d) + rec(f, d));
    case 200: return ok("subfze", fmt("{ uint64_t t = uint64_t(~r[%u]) + ctx.xer_ca; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, d) + rec(f, d));
    case 104: return ok("neg", fmt("r[%u] = 0u - r[%u];", d, a) + rec(f, d));
    case 235: return ok("mullw", fmt("r[%u] = uint32_t(int32_t(r[%u]) * int64_t(int32_t(r[%u])));", d, a, b) + rec(f, d));
    case 75: return ok("mulhw", fmt("r[%u] = uint32_t((int64_t(int32_t(r[%u])) * int32_t(r[%u])) >> 32);", d, a, b) + rec(f, d));
    case 11: return ok("mulhwu", fmt("r[%u] = uint32_t((uint64_t(r[%u]) * r[%u]) >> 32);", d, a, b) + rec(f, d));
    case 491: return ok("divw", fmt("{ int32_t x = int32_t(r[%u]), y = int32_t(r[%u]); r[%u] = (y == 0 || (x == INT32_MIN && y == -1)) ? (x < 0 ? 0xFFFFFFFFu : 0u) : uint32_t(x / y); }", a, b, d) + rec(f, d));
    case 459: return ok("divwu", fmt("r[%u] = r[%u] ? r[%u] / r[%u] : 0u;", d, b, a, b) + rec(f, d));
    default: break;
    }
    switch (f.xo10()) {
    case 0: return ok("cmp", fmt("ppc::cmp_signed(ctx, %u, int32_t(r[%u]), int32_t(r[%u]));", f.crfd(), a, b));
    case 32: return ok("cmpl", fmt("ppc::cmp_unsigned(ctx, %u, r[%u], r[%u]);", f.crfd(), a, b));
    // Logical X-form: rS is in the rD slot, result goes to rA.
    case 28: return ok("and", fmt("r[%u] = r[%u] & r[%u];", a, d, b) + rec(f, a));
    case 60: return ok("andc", fmt("r[%u] = r[%u] & ~r[%u];", a, d, b) + rec(f, a));
    case 444: return ok(d == b ? "mr" : "or", fmt("r[%u] = r[%u] | r[%u];", a, d, b) + rec(f, a));
    case 412: return ok("orc", fmt("r[%u] = r[%u] | ~r[%u];", a, d, b) + rec(f, a));
    case 124: return ok("nor", fmt("r[%u] = ~(r[%u] | r[%u]);", a, d, b) + rec(f, a));
    case 316: return ok("xor", fmt("r[%u] = r[%u] ^ r[%u];", a, d, b) + rec(f, a));
    case 284: return ok("eqv", fmt("r[%u] = ~(r[%u] ^ r[%u]);", a, d, b) + rec(f, a));
    case 476: return ok("nand", fmt("r[%u] = ~(r[%u] & r[%u]);", a, d, b) + rec(f, a));
    case 24: return ok("slw", fmt("r[%u] = (r[%u] & 32) ? 0u : (r[%u] << (r[%u] & 31));", a, b, d, b) + rec(f, a));
    case 536: return ok("srw", fmt("r[%u] = (r[%u] & 32) ? 0u : (r[%u] >> (r[%u] & 31));", a, b, d, b) + rec(f, a));
    case 792: return ok("sraw", fmt("{ int32_t s = int32_t(r[%u]); uint32_t n = r[%u] & 63; if (n > 31) { r[%u] = s < 0 ? 0xFFFFFFFFu : 0u; ctx.xer_ca = s < 0; } else { ctx.xer_ca = (s < 0 && (uint32_t(s) & ((1u << n) - 1))) ? 1u : 0u; r[%u] = uint32_t(s >> n); } }", d, b, a, a) + rec(f, a));
    case 824: {
        uint32_t sh = b;
        return ok("srawi", fmt("{ int32_t s = int32_t(r[%u]); ctx.xer_ca = (s < 0 && (uint32_t(s) & %s)) ? 1u : 0u; r[%u] = uint32_t(s >> %u); }", d, hex(sh ? (1u << sh) - 1 : 0).c_str(), a, sh) + rec(f, a));
    }
    case 26: return ok("cntlzw", fmt("r[%u] = ppc::cntlzw(r[%u]);", a, d) + rec(f, a));
    case 954: return ok("extsb", fmt("r[%u] = uint32_t(int32_t(int8_t(r[%u])));", a, d) + rec(f, a));
    case 922: return ok("extsh", fmt("r[%u] = uint32_t(int32_t(int16_t(r[%u])));", a, d) + rec(f, a));
    case 19: return ok("mfcr", fmt("r[%u] = ctx.cr;", d));
    case 144: {
        uint32_t crm = (f.raw >> 12) & 0xFF, m = 0;
        for (int i = 0; i < 8; ++i)
            if (crm & (0x80 >> i)) m |= 0xFu << (28 - 4 * i);
        return ok("mtcrf", fmt("ctx.cr = (ctx.cr & ~%s) | (r[%u] & %s);", hex(m).c_str(), d, hex(m).c_str()));
    }
    case 339: case 467: {
        uint32_t spr = ((f.raw >> 16) & 0x1F) | (((f.raw >> 11) & 0x1F) << 5);
        bool from = f.xo10() == 339;
        std::string reg;
        if (spr == 8) reg = "ctx.lr";
        else if (spr == 9) reg = "ctx.ctr";
        else if (spr >= 912 && spr <= 919) reg = fmt("ctx.gqr[%u]", spr - 912);
        if (spr == 1) {
            if (from) return ok("mfxer", fmt("r[%u] = (ctx.xer_so << 31) | (ctx.xer_ov << 30) | (ctx.xer_ca << 29);", d));
            return ok("mtxer", fmt("ctx.xer_so = r[%u] >> 31; ctx.xer_ov = (r[%u] >> 30) & 1; ctx.xer_ca = (r[%u] >> 29) & 1;", d, d, d));
        }
        if (!reg.empty())
            return ok(from ? "mfspr" : "mtspr", from ? fmt("r[%u] = %s;", d, reg.c_str()) : fmt("%s = r[%u];", reg.c_str(), d));
        // Hardware config registers (HID, BAT, WPAR...) have no meaning on PC.
        if (from) return ok("mfspr.hw", fmt("r[%u] = ppc::read_spr(ctx, %u);", d, spr));
        return ok("mtspr.hw", fmt("ppc::write_spr(ctx, %u, r[%u]);", spr, d));
    }
    case 371: {
        uint32_t tbr = ((f.raw >> 16) & 0x1F) | (((f.raw >> 11) & 0x1F) << 5);
        return ok("mftb", fmt("r[%u] = ppc::read_timebase(ctx, %d);", d, tbr == 269 ? 1 : 0));
    }
    case 83: return ok("mfmsr", fmt("r[%u] = ctx.msr;", d));
    case 595: case 659: return ok("mfsr", fmt("r[%u] = 0u; /* segment registers unused */", d));
    case 210: case 242: return ok("mtsr", "/* segment registers unused */");
    case 146:  // interrupts may have just been turned on
        return ok("mtmsr", fmt("{ uint32_t old_msr = ctx.msr; ctx.msr = r[%u]; if (ctx.msr & ~old_msr & 0x8000u) ppc::poll(ctx); }", d));
    case 86: case 54: case 470: case 982: case 598: case 854: case 278: case 246:
        return ok("cache/sync", "/* cache or sync: no-op */");
    case 1014: return ok("dcbz", fmt("{ uint32_t ea = (%s + r[%u]) & ~31u; for (uint32_t i = 0; i < 32; i += 4) ppc::write32(ctx, ea + i, 0); }", base(a).c_str(), b));
    case 20: return ok("lwarx", fmt("r[%u] = ppc::read32(ctx, %s + r[%u]);", d, base(a).c_str(), b));
    case 150: return ok("stwcx.", fmt("ppc::write32(ctx, %s + r[%u], r[%u]); ppc::set_cr_field(ctx, 0, 2 | ctx.xer_so);", base(a).c_str(), b, d));
    default: break;
    }
    // Indexed loads/stores.
    struct IdxLS { uint32_t xo; const char* mnem; const char* kind; bool store, upd; };
    static const IdxLS idx[] = {
        {23, "lwzx", "w", false, false}, {55, "lwzux", "w", false, true}, {87, "lbzx", "b", false, false},
        {119, "lbzux", "b", false, true}, {279, "lhzx", "h", false, false}, {311, "lhzux", "h", false, true},
        {343, "lhax", "ha", false, false}, {375, "lhaux", "ha", false, true}, {534, "lwbrx", "wbr", false, false},
        {790, "lhbrx", "hbr", false, false}, {151, "stwx", "w", true, false}, {183, "stwux", "w", true, true},
        {215, "stbx", "b", true, false}, {247, "stbux", "b", true, true}, {407, "sthx", "h", true, false},
        {439, "sthux", "h", true, true}, {662, "stwbrx", "wbr", true, false}, {918, "sthbrx", "hbr", true, false},
    };
    for (const auto& e : idx) {
        if (e.xo != f.xo10()) continue;
        std::string ea = (e.upd ? fmt("r[%u]", a) : base(a)) + fmt(" + r[%u]", b);
        return load_store(e.mnem, d, a, ea, e.upd, e.store ? int_store(e.kind, d) : int_load(e.kind, d));
    }
    // Indexed float loads/stores.
    std::string fea = fmt("%s + r[%u]", base(a).c_str(), b), fuea = fmt("r[%u] + r[%u]", a, b);
    switch (f.xo10()) {
    case 535: return ok("lfsx", fmt("{ uint32_t ea = %s; f[%u] = ppc::read_f32(ctx, ea); ctx.ps1[%u] = f[%u]; }", fea.c_str(), d, d, d));
    case 567: return ok("lfsux", fmt("{ uint32_t ea = %s; f[%u] = ppc::read_f32(ctx, ea); ctx.ps1[%u] = f[%u]; r[%u] = ea; }", fuea.c_str(), d, d, d, a));
    case 599: return ok("lfdx", fmt("{ uint32_t ea = %s; f[%u] = ppc::read_f64(ctx, ea); }", fea.c_str(), d));
    case 631: return ok("lfdux", fmt("{ uint32_t ea = %s; f[%u] = ppc::read_f64(ctx, ea); r[%u] = ea; }", fuea.c_str(), d, a));
    case 663: return ok("stfsx", fmt("{ uint32_t ea = %s; ppc::write_f32(ctx, ea, float(f[%u])); }", fea.c_str(), d));
    case 695: return ok("stfsux", fmt("{ uint32_t ea = %s; ppc::write_f32(ctx, ea, float(f[%u])); r[%u] = ea; }", fuea.c_str(), d, a));
    case 727: return ok("stfdx", fmt("{ uint32_t ea = %s; ppc::write_f64(ctx, ea, f[%u]); }", fea.c_str(), d));
    case 759: return ok("stfdux", fmt("{ uint32_t ea = %s; ppc::write_f64(ctx, ea, f[%u]); r[%u] = ea; }", fuea.c_str(), d, a));
    case 983: return ok("stfiwx", fmt("ppc::write32(ctx, %s, ppc::fpr_low_word(f[%u]));", fea.c_str(), d));
    default: break;
    }
    return unimpl(addr, f.raw, fmt("op31.%u", f.xo10()));
}

EmitResult emit_fp63(uint32_t addr, const Fields& f) {
    uint32_t d = f.rd(), a = f.ra(), b = f.rb(), c = f.rc();
    switch (f.xo5()) {
    case 18: return ok("fdiv", fmt("f[%u] = f[%u] / f[%u];", d, a, b));
    case 20: return ok("fsub", fmt("f[%u] = f[%u] - f[%u];", d, a, b));
    case 21: return ok("fadd", fmt("f[%u] = f[%u] + f[%u];", d, a, b));
    case 23: return ok("fsel", fmt("f[%u] = f[%u] >= 0.0 ? f[%u] : f[%u];", d, a, c, b));
    case 25: return ok("fmul", fmt("f[%u] = f[%u] * f[%u];", d, a, c));
    case 26: return ok("frsqrte", fmt("f[%u] = 1.0 / std::sqrt(f[%u]);", d, b));
    case 28: return ok("fmsub", fmt("f[%u] = std::fma(f[%u], f[%u], -f[%u]);", d, a, c, b));
    case 29: return ok("fmadd", fmt("f[%u] = std::fma(f[%u], f[%u], f[%u]);", d, a, c, b));
    case 30: return ok("fnmsub", fmt("f[%u] = -std::fma(f[%u], f[%u], -f[%u]);", d, a, c, b));
    case 31: return ok("fnmadd", fmt("f[%u] = -std::fma(f[%u], f[%u], f[%u]);", d, a, c, b));
    default: break;
    }
    switch (f.xo10()) {
    case 0: case 32: return ok("fcmp", fmt("ppc::fcmp(ctx, %u, f[%u], f[%u]);", f.crfd(), a, b));
    case 12: return ok("frsp", fmt("f[%u] = double(float(f[%u]));", d, b));
    case 14: case 15: return ok("fctiwz", fmt("f[%u] = ppc::fctiwz(f[%u]);", d, b));
    case 40: return ok("fneg", fmt("f[%u] = -f[%u];", d, b));
    case 72: return ok("fmr", fmt("f[%u] = f[%u];", d, b));
    case 136: return ok("fnabs", fmt("f[%u] = -std::fabs(f[%u]);", d, b));
    case 264: return ok("fabs", fmt("f[%u] = std::fabs(f[%u]);", d, b));
    case 583: return ok("mffs", fmt("{ uint64_t bits = ctx.fpscr; std::memcpy(&f[%u], &bits, 8); }", d));
    case 711: return ok("mtfsf", fmt("ctx.fpscr = ppc::fpr_low_word(f[%u]);", b));
    case 38: case 70: case 134: case 64: return ok("fpscr-bits", "/* FPSCR bit update: ignored */");
    default: break;
    }
    return unimpl(addr, f.raw, fmt("op63.%u", f.xo10()));
}

EmitResult emit_fp59(uint32_t addr, const Fields& f) {
    uint32_t d = f.rd(), a = f.ra(), b = f.rb(), c = f.rc();
    switch (f.xo5()) {
    case 18: return ok("fdivs", single(d, fmt("f[%u] / f[%u]", a, b)));
    case 20: return ok("fsubs", single(d, fmt("f[%u] - f[%u]", a, b)));
    case 21: return ok("fadds", single(d, fmt("f[%u] + f[%u]", a, b)));
    case 24: return ok("fres", single(d, fmt("1.0 / f[%u]", b)));
    case 25: return ok("fmuls", single(d, fmt("f[%u] * f[%u]", a, c)));
    case 28: return ok("fmsubs", single(d, fmt("std::fma(f[%u], f[%u], -f[%u])", a, c, b)));
    case 29: return ok("fmadds", single(d, fmt("std::fma(f[%u], f[%u], f[%u])", a, c, b)));
    case 30: return ok("fnmsubs", single(d, fmt("-std::fma(f[%u], f[%u], -f[%u])", a, c, b)));
    case 31: return ok("fnmadds", single(d, fmt("-std::fma(f[%u], f[%u], f[%u])", a, c, b)));
    default: break;
    }
    return unimpl(addr, f.raw, fmt("op59.%u", f.xo5()));
}


// Paired-single arithmetic (primary opcode 4). Results are computed into temporaries
// first because the destination may alias a source.
EmitResult emit_ps(uint32_t addr, const Fields& f) {
    uint32_t d = f.rd(), a = f.ra(), b = f.rb(), c = f.rc();
    auto pair = [&](const char* mn, const std::string& e0, const std::string& e1) {
        return ok(mn, fmt("{ double t0 = ppc::rnd(%s), t1 = ppc::rnd(%s); f[%u] = t0; ctx.ps1[%u] = t1; }",
                          e0.c_str(), e1.c_str(), d, d));
    };
    auto A0 = fmt("f[%u]", a), A1 = fmt("ctx.ps1[%u]", a);
    auto B0 = fmt("f[%u]", b), B1 = fmt("ctx.ps1[%u]", b);
    auto C0 = fmt("f[%u]", c), C1 = fmt("ctx.ps1[%u]", c);
    auto bin = [&](const char* mn, const char* op, const std::string& x0, const std::string& x1,
                   const std::string& y0, const std::string& y1) {
        return pair(mn, x0 + " " + op + " " + y0, x1 + " " + op + " " + y1);
    };
    auto fma3 = [&](const char* mn, bool neg, bool sub, const std::string& c0, const std::string& c1) {
        auto one = [&](const std::string& x, const std::string& y, const std::string& z) {
            std::string e = "std::fma(" + x + ", " + y + ", " + (sub ? "-" : "") + z + ")";
            return neg ? "-" + e : e;
        };
        return pair(mn, one(A0, c0, B0), one(A1, c1, B1));
    };
    switch (f.xo5()) {
    case 10: return ok("ps_sum0", fmt("{ double t0 = ppc::rnd(f[%u] + ctx.ps1[%u]), t1 = ctx.ps1[%u]; f[%u] = t0; ctx.ps1[%u] = t1; }", a, b, c, d, d));
    case 11: return ok("ps_sum1", fmt("{ double t0 = f[%u], t1 = ppc::rnd(f[%u] + ctx.ps1[%u]); f[%u] = t0; ctx.ps1[%u] = t1; }", c, a, b, d, d));
    case 12: return bin("ps_muls0", "*", A0, A1, C0, C0);
    case 13: return bin("ps_muls1", "*", A0, A1, C1, C1);
    case 14: return pair("ps_madds0", "std::fma(" + A0 + ", " + C0 + ", " + B0 + ")", "std::fma(" + A1 + ", " + C0 + ", " + B1 + ")");
    case 15: return pair("ps_madds1", "std::fma(" + A0 + ", " + C1 + ", " + B0 + ")", "std::fma(" + A1 + ", " + C1 + ", " + B1 + ")");
    case 18: return bin("ps_div", "/", A0, A1, B0, B1);
    case 20: return bin("ps_sub", "-", A0, A1, B0, B1);
    case 21: return bin("ps_add", "+", A0, A1, B0, B1);
    case 23: return pair("ps_sel", A0 + " >= 0.0 ? " + C0 + " : " + B0, A1 + " >= 0.0 ? " + C1 + " : " + B1);
    case 24: return pair("ps_res", "1.0 / " + B0, "1.0 / " + B1);
    case 25: return bin("ps_mul", "*", A0, A1, C0, C1);
    case 26: return pair("ps_rsqrte", "1.0 / std::sqrt(" + B0 + ")", "1.0 / std::sqrt(" + B1 + ")");
    case 28: return fma3("ps_msub", false, true, C0, C1);
    case 29: return fma3("ps_madd", false, false, C0, C1);
    case 30: return fma3("ps_nmsub", true, true, C0, C1);
    case 31: return fma3("ps_nmadd", true, false, C0, C1);
    default: break;
    }
    uint32_t xo6 = (f.raw >> 1) & 0x3F;
    if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) {
        bool store = xo6 & 1, upd = xo6 >= 38, w = (f.raw >> 10) & 1;
        uint32_t i = (f.raw >> 7) & 7;
        std::string ea = (upd ? fmt("r[%u]", a) : base(a)) + fmt(" + r[%u]", b);
        std::string act = fmt("ppc::%s(ctx, ea, %u, %s, %u);", store ? "psq_store" : "psq_load", d, w ? "true" : "false", i);
        static const char* names[] = {"psq_lx", "psq_stx", "psq_lux", "psq_stux"};
        return load_store(names[(store ? 1 : 0) + (upd ? 2 : 0)], d, a, ea, upd, act);
    }
    switch (f.xo10()) {
    case 0: case 32: return ok("ps_cmp0", fmt("ppc::fcmp(ctx, %u, f[%u], f[%u]);", f.crfd(), a, b));
    case 64: case 96: return ok("ps_cmp1", fmt("ppc::fcmp(ctx, %u, ctx.ps1[%u], ctx.ps1[%u]);", f.crfd(), a, b));
    case 40: return ok("ps_neg", fmt("{ double t0 = -f[%u], t1 = -ctx.ps1[%u]; f[%u] = t0; ctx.ps1[%u] = t1; }", b, b, d, d));
    case 72: return ok("ps_mr", fmt("{ double t0 = f[%u], t1 = ctx.ps1[%u]; f[%u] = t0; ctx.ps1[%u] = t1; }", b, b, d, d));
    case 136: return ok("ps_nabs", fmt("{ double t0 = -std::fabs(f[%u]), t1 = -std::fabs(ctx.ps1[%u]); f[%u] = t0; ctx.ps1[%u] = t1; }", b, b, d, d));
    case 264: return ok("ps_abs", fmt("{ double t0 = std::fabs(f[%u]), t1 = std::fabs(ctx.ps1[%u]); f[%u] = t0; ctx.ps1[%u] = t1; }", b, b, d, d));
    case 528: return ok("ps_merge00", fmt("{ double t0 = f[%u], t1 = f[%u]; f[%u] = t0; ctx.ps1[%u] = t1; }", a, b, d, d));
    case 560: return ok("ps_merge01", fmt("{ double t0 = f[%u], t1 = ctx.ps1[%u]; f[%u] = t0; ctx.ps1[%u] = t1; }", a, b, d, d));
    case 592: return ok("ps_merge10", fmt("{ double t0 = ctx.ps1[%u], t1 = f[%u]; f[%u] = t0; ctx.ps1[%u] = t1; }", a, b, d, d));
    case 624: return ok("ps_merge11", fmt("{ double t0 = ctx.ps1[%u], t1 = ctx.ps1[%u]; f[%u] = t0; ctx.ps1[%u] = t1; }", a, b, d, d));
    case 1014: return ok("dcbz_l", fmt("{ uint32_t ea = (%s + r[%u]) & ~31u; for (uint32_t i = 0; i < 32; i += 4) ppc::write32(ctx, ea + i, 0); }", base(a).c_str(), b));
    default: break;
    }
    return unimpl(addr, f.raw, fmt("ps.%u", f.xo10()));
}

}  // namespace

std::unordered_map<uint32_t, uint32_t> g_branch_override;
std::set<uint32_t> g_idle_points;

// What runs before a backward branch: an interrupt check, or a wait in idle loops.
static std::string back_edge(uint32_t addr, uint32_t target) {
    return g_idle_points.count(addr) || g_idle_points.count(target) ? "PPC_IDLE(); " : "PPC_POLL(); ";
}

bool branch_target(uint32_t addr, uint32_t raw, uint32_t& target) {
    uint32_t op = raw >> 26;
    if (op == 18 || op == 16) {
        auto it = g_branch_override.find(addr);
        if (it != g_branch_override.end()) {
            target = it->second;
            return true;
        }
    }
    bool aa = raw & 2;
    if (op == 18) {
        int32_t li = int32_t(raw << 6) >> 6 & ~3;
        target = aa ? uint32_t(li) : addr + uint32_t(li);
        return true;
    }
    if (op == 16) {
        int32_t bd = int16_t(raw & 0xFFFC);
        target = aa ? uint32_t(bd) : addr + uint32_t(bd);
        return true;
    }
    return false;
}

EmitResult emit_instruction(uint32_t addr, uint32_t raw, const EmitEnv& env) {
    Fields f{raw};
    uint32_t d = f.rd(), a = f.ra();
    int32_t s = f.simm();
    uint32_t u = f.uimm();
    switch (f.op()) {
    case 7: return ok("mulli", fmt("r[%u] = uint32_t(int32_t(r[%u]) * %d);", d, a, s));
    case 8: return ok("subfic", fmt("{ uint64_t t = uint64_t(~r[%u]) + %s + 1; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, hex(uint32_t(s)).c_str(), d));
    case 10: return ok("cmpli", fmt("ppc::cmp_unsigned(ctx, %u, r[%u], %uu);", f.crfd(), a, u));
    case 11: return ok("cmpi", fmt("ppc::cmp_signed(ctx, %u, int32_t(r[%u]), %d);", f.crfd(), a, s));
    case 12: case 13: {
        std::string c = fmt("{ uint64_t t = uint64_t(r[%u]) + %s; ctx.xer_ca = uint32_t(t >> 32); r[%u] = uint32_t(t); }", a, hex(uint32_t(s)).c_str(), d);
        if (f.op() == 13) c += fmt(" ppc::record(ctx, r[%u]);", d);
        return ok(f.op() == 13 ? "addic." : "addic", c);
    }
    case 14: return ok(a ? "addi" : "li", a ? fmt("r[%u] = r[%u] + %s;", d, a, hex(uint32_t(s)).c_str()) : fmt("r[%u] = %s;", d, hex(uint32_t(s)).c_str()));
    case 15: return ok(a ? "addis" : "lis", a ? fmt("r[%u] = r[%u] + %s;", d, a, hex(u << 16).c_str()) : fmt("r[%u] = %s;", d, hex(u << 16).c_str()));
    case 20: {
        uint32_t sh = f.rb(), mb = f.rc(), me = f.xo5();
        return ok("rlwimi", fmt("{ uint32_t m = ppc::mask(%u, %u); r[%u] = (ppc::rotl32(r[%u], %u) & m) | (r[%u] & ~m); }", mb, me, a, d, sh, a) + rec(f, a));
    }
    case 21: {
        uint32_t sh = f.rb(), mb = f.rc(), me = f.xo5();
        return ok("rlwinm", fmt("r[%u] = ppc::rotl32(r[%u], %u) & ppc::mask(%u, %u);", a, d, sh, mb, me) + rec(f, a));
    }
    case 23: {
        uint32_t mb = f.rc(), me = f.xo5();
        return ok("rlwnm", fmt("r[%u] = ppc::rotl32(r[%u], r[%u] & 31) & ppc::mask(%u, %u);", a, d, f.rb(), mb, me) + rec(f, a));
    }
    case 24: return ok(raw == 0x60000000 ? "nop" : "ori", raw == 0x60000000 ? "/* nop */" : fmt("r[%u] = r[%u] | %uu;", a, d, u));
    case 25: return ok("oris", fmt("r[%u] = r[%u] | %s;", a, d, hex(u << 16).c_str()));
    case 26: return ok("xori", fmt("r[%u] = r[%u] ^ %uu;", a, d, u));
    case 27: return ok("xoris", fmt("r[%u] = r[%u] ^ %s;", a, d, hex(u << 16).c_str()));
    case 28: return ok("andi.", fmt("r[%u] = r[%u] & %uu; ppc::record(ctx, r[%u]);", a, d, u, a));
    case 29: return ok("andis.", fmt("r[%u] = r[%u] & %s; ppc::record(ctx, r[%u]);", a, d, hex(u << 16).c_str(), a));
    case 31: return emit_op31(addr, f);
    case 59: return emit_fp59(addr, f);
    case 63: return emit_fp63(addr, f);

    case 18: {  // b / bl / ba / bla
        uint32_t t;
        branch_target(addr, raw, t);
        if (raw & 1) return ok("bl", call(t, addr + 4, env));
        // "b ." is how the game halts itself on a fatal error; an empty C++ loop would be UB.
        if (t == addr) return ok("b.", fmt("ppc::halt_forever(ctx, %s);", hex(addr).c_str()));
        if (inside(t, env)) return ok("b", std::string(t <= addr ? back_edge(addr, t) : "") + "goto " + label(t) + ";");
        return ok("b", tail_jump(t, env));
    }
    case 16: {  // bc
        uint32_t t;
        branch_target(addr, raw, t);
        std::string pre, cond = branch_condition(d, a, pre);
        std::string body;
        if (raw & 1) body = "{ " + call(t, addr + 4, env) + " }";
        else if (inside(t, env)) body = t <= addr ? "{ " + back_edge(addr, t) + "goto " + label(t) + "; }" : "goto " + label(t) + ";";
        else body = tail_jump(t, env);
        return ok("bc", guarded(pre, cond, body));
    }
    case 19: {
        std::string pre, cond = branch_condition(d, a, pre);
        switch (f.xo10()) {
        case 16:  // bclr
            if (raw & 1)
                return ok("blrl", guarded(pre, cond, fmt("{ uint32_t t = ctx.lr; ctx.lr = %s; ppc::call_indirect(ctx, t); }", hex(addr + 4).c_str())));
            return ok("blr", guarded(pre, cond, "return;"));
        case 528:  // bcctr (CTR decrement is invalid here, so pre is empty)
            if (raw & 1)
                return ok("bctrl", guarded("", cond, fmt("{ ctx.lr = %s; ppc::call_indirect(ctx, ctx.ctr); }", hex(addr + 4).c_str())));
            return ok("bctr", guarded("", cond, "goto bctr_dispatch_;"));
        case 0: return ok("mcrf", fmt("ppc::set_cr_field(ctx, %u, ctx.cr >> %u);", f.crfd(), 28 - 4 * f.crfs()));
        case 150: return ok("isync", "/* isync */");
        case 50: return ok("rfi", "return; /* rfi: exception handlers are replaced by the runtime */");
        default: break;
        }
        const char* op = nullptr;
        bool inv = false;
        switch (f.xo10()) {
        case 257: op = "&&"; break;               // crand
        case 449: op = "||"; break;               // cror
        case 193: op = "!="; break;               // crxor
        case 225: op = "&&"; inv = true; break;   // crnand
        case 33: op = "||"; inv = true; break;    // crnor
        case 289: op = "=="; break;               // creqv
        default: break;
        }
        uint32_t bt = d, ba = a, bb = f.rb();
        if (op)
            return ok("crop", fmt("ppc::set_cr_bit(ctx, %u, %s(ppc::cr_bit(ctx, %u) %s ppc::cr_bit(ctx, %u)));", bt, inv ? "!" : "", ba, op, bb));
        if (f.xo10() == 129) return ok("crandc", fmt("ppc::set_cr_bit(ctx, %u, ppc::cr_bit(ctx, %u) && !ppc::cr_bit(ctx, %u));", bt, ba, bb));
        if (f.xo10() == 417) return ok("crorc", fmt("ppc::set_cr_bit(ctx, %u, ppc::cr_bit(ctx, %u) || !ppc::cr_bit(ctx, %u));", bt, ba, bb));
        return unimpl(addr, raw, fmt("op19.%u", f.xo10()));
    }

    case 32: case 33: case 34: case 35: case 40: case 41: case 42: case 43:
    case 36: case 37: case 38: case 39: case 44: case 45: {
        static const char* names[] = {"lwz", "lwzu", "lbz", "lbzu", "stw", "stwu", "stb", "stbu",
                                      "lhz", "lhzu", "lha", "lhau", "sth", "sthu"};
        static const char* kinds[] = {"w", "w", "b", "b", "w", "w", "b", "b", "h", "h", "ha", "ha", "h", "h"};
        uint32_t i = f.op() - 32;
        bool upd = i & 1, store = (f.op() >= 36 && f.op() <= 39) || f.op() >= 44;
        std::string ea = (upd ? fmt("r[%u]", a) : base(a)) + " + " + hex(uint32_t(s));
        return load_store(names[i], d, a, ea, upd, store ? int_store(kinds[i], d) : int_load(kinds[i], d));
    }
    case 46: return ok("lmw", fmt("{ uint32_t ea = %s + %s; for (uint32_t i = %u; i < 32; ++i, ea += 4) r[i] = ppc::read32(ctx, ea); }", base(a).c_str(), hex(uint32_t(s)).c_str(), d));
    case 47: return ok("stmw", fmt("{ uint32_t ea = %s + %s; for (uint32_t i = %u; i < 32; ++i, ea += 4) ppc::write32(ctx, ea, r[i]); }", base(a).c_str(), hex(uint32_t(s)).c_str(), d));

    case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: {
        bool upd = f.op() & 1;
        std::string ea = (upd ? fmt("r[%u]", a) : base(a)) + " + " + hex(uint32_t(s));
        std::string act;
        const char* mn = "";
        switch (f.op() & ~1u) {
        case 48: mn = upd ? "lfsu" : "lfs"; act = fmt("f[%u] = ppc::read_f32(ctx, ea); ctx.ps1[%u] = f[%u];", d, d, d); break;
        case 50: mn = upd ? "lfdu" : "lfd"; act = fmt("f[%u] = ppc::read_f64(ctx, ea);", d); break;
        case 52: mn = upd ? "stfsu" : "stfs"; act = fmt("ppc::write_f32(ctx, ea, float(f[%u]));", d); break;
        case 54: mn = upd ? "stfdu" : "stfd"; act = fmt("ppc::write_f64(ctx, ea, f[%u]);", d); break;
        }
        return load_store(mn, d, a, ea, upd, act);
    }

    case 4: return emit_ps(addr, f);
    case 56: case 57: case 60: case 61: {
        bool upd = f.op() & 1, store = f.op() >= 60, w = (raw >> 15) & 1;
        uint32_t i = (raw >> 12) & 7;
        int32_t disp = int32_t(raw << 20) >> 20;  // 12-bit signed
        std::string ea = (upd ? fmt("r[%u]", a) : base(a)) + " + " + hex(uint32_t(disp));
        std::string act = fmt("ppc::%s(ctx, ea, %u, %s, %u);", store ? "psq_store" : "psq_load", d, w ? "true" : "false", i);
        static const char* names[] = {"psq_l", "psq_lu", "", "", "psq_st", "psq_stu"};
        return load_store(names[f.op() - 56], d, a, ea, upd, act);
    }
    case 17: return ok("sc", "/* sc: the Wii OS uses it only as a sync barrier */");
    case 3: return unimpl(addr, raw, "twi");
    default: break;
    }
    return unimpl(addr, raw, fmt("op%u", f.op()));
}

}  // namespace recomp
