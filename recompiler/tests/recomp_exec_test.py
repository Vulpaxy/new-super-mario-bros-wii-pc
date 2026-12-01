"""Recompiles a small hand-assembled PowerPC program, compiles the C++ output and runs it.

No game code is involved: the test program is assembled here.
Usage: recomp_exec_test.py <nsmbw-recomp> <runtime/cpu dir> <c++ compiler>
"""
import os
import struct
import subprocess
import sys
import tempfile

TEXT, DATA = 0x80003100, 0x80200000


def d_form(op, rt, ra, imm):
    return (op << 26) | (rt << 21) | (ra << 16) | (imm & 0xFFFF)


def x_form(xo, rs, ra, rb, rc=0, op=31):
    return (op << 26) | (rs << 21) | (ra << 16) | (rb << 11) | (xo << 1) | rc


def rlwinm(ra, rs, sh, mb, me, rc=0):
    return (21 << 26) | (rs << 21) | (ra << 16) | (sh << 11) | (mb << 6) | (me << 1) | rc


li = lambda rt, v: d_form(14, rt, 0, v)
addi = lambda rt, ra, v: d_form(14, rt, ra, v)
lis = lambda rt, v: d_form(15, rt, 0, v)
cmpwi = lambda ra, v, crf=0: (11 << 26) | (crf << 23) | (ra << 16) | (v & 0xFFFF)
cmplwi = lambda ra, v, crf=0: (10 << 26) | (crf << 23) | (ra << 16) | (v & 0xFFFF)
mr = lambda ra, rs: x_form(444, rs, ra, rs)
mullw = lambda rt, ra, rb: x_form(235, rt, ra, rb)
stw = lambda rs, d, ra: d_form(36, rs, ra, d)
stwu = lambda rs, d, ra: d_form(37, rs, ra, d)
lwz = lambda rt, d, ra: d_form(32, rt, ra, d)
lwzx = lambda rt, ra, rb: x_form(23, rt, ra, rb)
lfs = lambda ft, d, ra: d_form(48, ft, ra, d)
stfs = lambda fs, d, ra: d_form(52, fs, ra, d)
fadds = lambda ft, fa, fb: (59 << 26) | (ft << 21) | (fa << 16) | (fb << 11) | (21 << 1)
srawi = lambda ra, rs, sh: x_form(824, rs, ra, sh)
addze = lambda rt, ra: x_form(202, rt, ra, 0)
subf = lambda rt, ra, rb: x_form(40, rt, ra, rb)
psq_l = lambda fd, d, ra, w, i: (56 << 26) | (fd << 21) | (ra << 16) | (w << 15) | (i << 12) | (d & 0xFFF)
psq_st = lambda fs, d, ra, w, i: (60 << 26) | (fs << 21) | (ra << 16) | (w << 15) | (i << 12) | (d & 0xFFF)
ps_a = lambda xo, d, a, b, c=0: (4 << 26) | (d << 21) | (a << 16) | (b << 11) | (c << 6) | (xo << 1)
ps_x = lambda xo, d, a, b: (4 << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1)
mtspr = lambda spr, rs: (31 << 26) | (rs << 21) | ((spr & 31) << 16) | ((spr >> 5) << 11) | (467 << 1)
BLR, BCTR, MFLR_R0, MTLR_R0, MTCTR_R0 = 0x4E800020, 0x4E800420, 0x7C0802A6, 0x7C0803A6, 0x7C0903A6


class Asm:
    def __init__(self, base):
        self.base, self.words, self.labels, self.fixups = base, [], {}, []

    def pc(self):
        return self.base + 4 * len(self.words)

    def label(self, name):
        self.labels[name] = self.pc()

    def emit(self, *ws):
        self.words.extend(ws)

    def branch(self, kind, target, bo=20, bi=0, lk=0):
        self.fixups.append((len(self.words), kind, target, bo, bi, lk))
        self.words.append(0)

    def finish(self):
        for i, kind, target, bo, bi, lk in self.fixups:
            off = self.labels[target] - (self.base + 4 * i)
            if kind == "hi":
                v = self.labels[target]
                self.words[i] = lis(12, ((v + 0x8000) >> 16) & 0xFFFF)
                continue
            if kind == "lo":
                self.words[i] = addi(12, 12, self.labels[target] & 0xFFFF)
                continue
            if kind == "b":
                self.words[i] = (18 << 26) | (off & 0x3FFFFFC) | lk
            else:
                self.words[i] = (16 << 26) | (bo << 21) | (bi << 16) | (off & 0xFFFC) | lk
        return b"".join(struct.pack(">I", w) for w in self.words)


def build_program():
    a = Asm(TEXT)
    # fact(n): iterative factorial (reached by bl, so discovered automatically)
    a.label("fact")
    a.emit(li(4, 1))
    a.label("fact_loop")
    a.emit(cmpwi(3, 1))
    a.branch("bc", "fact_done", bo=4, bi=1)  # ble
    a.emit(mullw(4, 4, 3), addi(3, 3, -1))
    a.branch("b", "fact_loop")
    a.label("fact_done")
    a.emit(mr(3, 4), BLR)
    # caller(): returns fact(5) + 1 using a real stack frame
    a.label("caller")
    a.emit(MFLR_R0, stw(0, 4, 1), stwu(1, -16, 1), li(3, 5))
    a.branch("b", "fact", lk=1)
    a.emit(addi(3, 3, 1), addi(1, 1, 16), lwz(0, 4, 1), MTLR_R0, BLR)
    # bits(x): ((x >> 24) & 0xFF) + carry(srawi x,4) - (x >>a 4)
    a.label("bits")
    a.emit(rlwinm(4, 3, 8, 24, 31), srawi(5, 3, 4), addze(6, 4), subf(3, 5, 6), BLR)
    # sw(i): jump-table switch over 0..2, default -1
    a.label("sw")
    a.emit(cmplwi(3, 2))
    a.branch("bc", "sw_default", bo=12, bi=1)  # bgt
    a.emit(lis(4, DATA >> 16), addi(4, 4, DATA & 0xFFFF), rlwinm(0, 3, 2, 0, 29), lwzx(0, 4, 0), MTCTR_R0, BCTR)
    for n, v in enumerate((10, 20, 30)):
        a.label(f"case{n}")
        a.emit(li(3, v), BLR)
    a.label("sw_default")
    a.emit(li(3, -1), BLR)
    # flt(p): *(float*)(p+4) = *(float*)p * 2
    a.label("flt")
    a.emit(lfs(1, 0, 3), fadds(1, 1, 1), stfs(1, 4, 3), BLR)
    # ps(p): paired singles. p[0..8) = floats (1.5, 2.5), p[8..10) = u8 (4, 8).
    a.label("ps")
    a.emit(psq_l(1, 0, 3, 0, 0),             # f1 = (1.5, 2.5)
           ps_a(21, 2, 1, 1),                # ps_add f2 = (3, 5)
           ps_x(592, 3, 2, 1),               # ps_merge10 f3 = (f2.ps1, f1.ps0) = (5, 1.5)
           psq_st(3, 16, 3, 0, 0),           # p[16] = 5, p[20] = 1.5
           lis(4, 0x0204), mtspr(913, 4),    # GQR1: load u8, scale 2 (divide by 4)
           psq_l(4, 8, 3, 0, 1),             # f4 = (1, 2)
           ps_a(12, 5, 4, 0, 2),             # ps_muls0 f5 = f4 * f2.ps0 = (3, 6)
           psq_st(5, 24, 3, 0, 0),           # p[24] = 3, p[28] = 6
           0, 0, BLR)                        # padding words must be skipped
    # cb_user(): passes "cb" as a callback built with lis/addi and calls it through ctr.
    a.label("cb_user")
    a.emit(MFLR_R0, stw(0, 4, 1), stwu(1, -16, 1))
    a.fixups.append((len(a.words), "hi", "cb", 0, 0, 0)); a.words.append(0)
    a.fixups.append((len(a.words), "lo", "cb", 0, 0, 0)); a.words.append(0)
    a.emit(MTCTR_R0 & ~(31 << 21) | (12 << 21), 0x4E800421,  # mtctr r12 ; bctrl
           addi(1, 1, 16), lwz(0, 4, 1), MTLR_R0, BLR)
    a.label("cb")  # directly after a blr, reachable only through the lis/addi constant
    a.emit(li(3, 77), BLR)
    text = a.finish()
    data = b"".join(struct.pack(">I", a.labels[f"case{n}"]) for n in range(3))
    return text, data, a.labels


def build_dol(text, data):
    hdr = bytearray(0x100)
    struct.pack_into(">I", hdr, 0x00, 0x100)
    struct.pack_into(">I", hdr, 0x48, TEXT)
    struct.pack_into(">I", hdr, 0x90, len(text))
    struct.pack_into(">I", hdr, 0x1C, 0x100 + len(text))  # data0 offset
    struct.pack_into(">I", hdr, 0x64, DATA)
    struct.pack_into(">I", hdr, 0xAC, len(data))
    struct.pack_into(">I", hdr, 0xE0, TEXT)
    return bytes(hdr) + text + data


HARNESS = r"""
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <string>
#include "recomp.h"
#include "dol_loader.h"

namespace ppc {
Function lookup_function(Context& ctx, uint32_t target) {
    uint32_t lo = 0, hi = kFunctionCount;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if (kFunctionTable[mid].address < target) lo = mid + 1; else hi = mid;
    }
    if (lo < kFunctionCount && kFunctionTable[lo].address == target) return kFunctionTable[lo].fn;
    std::printf("bad indirect call %08X\n", target);
    std::exit(3);
}
void unimplemented(Context&, uint32_t addr, uint32_t raw) {
    std::printf("unimplemented %08X: %08X\n", addr, raw);
    std::exit(4);
}
uint8_t* translate_slow(Context&, uint32_t ea) {
    std::printf("bad address %08X\n", ea);
    std::exit(5);
}
uint32_t read_spr(Context&, uint32_t) { return 0; }
void write_spr(Context&, uint32_t, uint32_t) {}
uint32_t read_timebase(Context&, int) { return 0; }
void poll(Context& c) { c.poll_budget = 1000; }
uint32_t mmio_read(Context&, uint32_t ea, int) { std::printf("mmio read %08X\n", ea); std::exit(7); }
void mmio_write(Context&, uint32_t ea, uint32_t, int) { std::printf("mmio write %08X\n", ea); std::exit(7); }
}  // namespace ppc

int main() {
    std::vector<uint8_t> mem1(ppc::kMem1Size), mem2(ppc::kMem2Size);
    ppc::Context ctx;
    ctx.mem1 = mem1.data();
    ctx.mem2 = mem2.data();
    uint32_t entry;
    std::string err;
    if (!ppc::load_dol(ctx, DOL_PATH, entry, err)) { std::printf("%s\n", err.c_str()); return 6; }
    ctx.gpr[1] = 0x80100000;
    ctx.gpr[3] = 6; F_FACT(ctx); std::printf("fact %u\n", ctx.gpr[3]);
    F_CALLER(ctx); std::printf("caller %u sp %08X\n", ctx.gpr[3], ctx.gpr[1]);
    ctx.gpr[3] = 0xF1234567; F_BITS(ctx); std::printf("bits %08X\n", ctx.gpr[3]);
    ctx.gpr[3] = 0xFFFFFFF1; F_BITS(ctx); std::printf("bits2 %08X\n", ctx.gpr[3]);
    for (uint32_t i = 0; i < 4; ++i) { ctx.gpr[3] = i; F_SW(ctx); std::printf("sw%u %d\n", i, int32_t(ctx.gpr[3])); }
    ppc::write_f32(ctx, 0x80150000, 1.5f); ctx.gpr[3] = 0x80150000; F_FLT(ctx);
    std::printf("flt %g\n", ppc::read_f32(ctx, 0x80150004));
    F_CB_USER(ctx); std::printf("cb %u\n", ctx.gpr[3]);
    ppc::write_f32(ctx, 0x80160000, 1.5f); ppc::write_f32(ctx, 0x80160004, 2.5f);
    ppc::write8(ctx, 0x80160008, 4); ppc::write8(ctx, 0x80160009, 8);
    ctx.gpr[3] = 0x80160000; F_PS(ctx);
    std::printf("ps %g %g %g %g\n", ppc::read_f32(ctx, 0x80160010), ppc::read_f32(ctx, 0x80160014),
                ppc::read_f32(ctx, 0x80160018), ppc::read_f32(ctx, 0x8016001C));
    return 0;
}
"""


def bits_ref(x):
    s = x - (1 << 32) if x & 0x80000000 else x
    r4 = (x >> 24) & 0xFF
    ca = 1 if (s < 0 and (x & 0xF)) else 0
    r5 = (s >> 4) & 0xFFFFFFFF
    return (r4 + ca - r5) & 0xFFFFFFFF


def main():
    recomp, runtime_dir, cxx = sys.argv[1:4]
    text, data, labels = build_program()
    with tempfile.TemporaryDirectory() as tmp:
        dol = os.path.join(tmp, "test.dol")
        with open(dol, "wb") as f:
            f.write(build_dol(text, data))
        syms = os.path.join(tmp, "symbols.txt")
        with open(syms, "w") as f:
            for name in ("caller", "bits", "sw", "flt", "ps", "cb_user"):
                f.write(f"{labels[name]:08X} {name}\n")
        out = os.path.join(tmp, "out")
        r = subprocess.run([recomp, dol, out, "--symbols", syms], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        assert "translated: 66 (100.00%)" in r.stdout, r.stdout
        harness = os.path.join(out, "harness.cpp")
        defs = {f"F_{n.upper()}": f"f_{labels[n]:08X}" for n in ("fact", "caller", "bits", "sw", "flt", "ps", "cb_user")}
        src = HARNESS
        defs["DOL_PATH"] = '"' + dol.replace("\\", "/") + '"'
        for k, v in defs.items():
            src = src.replace(k, v)
        with open(harness, "w") as f:
            f.write(src)
        exe = os.path.join(tmp, "prog")
        sources = [os.path.join(out, n) for n in os.listdir(out) if n.endswith(".cpp")]
        sources.append(os.path.join(runtime_dir, "dol_loader.cpp"))
        r = subprocess.run([cxx, "-std=c++17", "-O1", "-Wall", "-I", runtime_dir, "-I", out, *sources, "-o", exe],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run([exe], capture_output=True, text=True)
        assert r.returncode == 0, r.stdout + r.stderr
        expected = [
            "fact 720",
            "caller 121 sp 80100000",
            f"bits {bits_ref(0xF1234567):08X}",
            f"bits2 {bits_ref(0xFFFFFFF1):08X}",
            "sw0 10", "sw1 20", "sw2 30", "sw3 -1",
            "flt 3",
            "cb 77",
            "ps 5 1.5 3 6",
        ]
        got = r.stdout.strip().splitlines()
        assert got == expected, f"\nexpected {expected}\n     got {got}"
        print("ok")


if __name__ == "__main__":
    main()
