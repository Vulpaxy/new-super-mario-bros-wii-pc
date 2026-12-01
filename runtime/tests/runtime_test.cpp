// Tests for the runtime pieces that don't need a game: thread switching on fibers,
// interrupt delivery, and the IOS stand-in reached through the IPC registers.
// "Guest" functions here are hand-written C++ in the shape the recompiler emits.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "ios.h"
#include "mmio.h"
#include "ppc_context.h"

namespace fs = std::filesystem;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAILED line %d: %s\n", __LINE__, #cond);                 \
            std::exit(1);                                                        \
        }                                                                        \
    } while (0)

namespace {

constexpr uint32_t kCtxMain = 0x80010000, kCtxB = 0x80011000, kCtxIrq = 0x80012000;
constexpr uint32_t kThreadB = 0x80001000, kExitB = 0x80001100, kIrqHandler = 0x80001200;
int g_counter = 0, g_irqs = 0, g_b_exited = 0;

void save_ctx(ppc::Context& ctx, uint32_t c) {
    ctx.gpr[3] = c;
    ppc::hle_os_save_context(ctx);
}
void load_ctx(ppc::Context& ctx, uint32_t c) {
    ctx.gpr[3] = c;
    ppc::hle_os_load_context(ctx);
}

// Thread B: count three times, yielding back to main each time, then return.
void thread_b(ppc::Context& ctx) {
    CHECK(ctx.gpr[3] == 1234);  // its argument
    CHECK(ctx.gpr[1] == 0x80F00000);
    for (int i = 0; i < 3; ++i) {
        ++g_counter;
        uint32_t sp = ctx.gpr[1];
        save_ctx(ctx, kCtxB);
        CHECK(ctx.gpr[3] == 0);
        load_ctx(ctx, kCtxMain);
        CHECK(ctx.gpr[1] == sp);  // own registers back when resumed
    }
    ctx.gpr[3] = 99;
}
// Where thread B goes when its function returns (OSExitThread in the SDK).
void exit_b(ppc::Context& ctx) {
    CHECK(ctx.gpr[3] == 99);
    g_b_exited = 1;
    load_ctx(ctx, kCtxMain);
    CHECK(!"exited thread resumed");
}
// External interrupt handler: acknowledge the video interrupt and return.
void irq_handler(ppc::Context& ctx) {
    CHECK(ctx.gpr[3] == 4);
    CHECK(ctx.gpr[4] == kCtxIrq);
    CHECK(!(ctx.msr & 0x8000));
    CHECK(ppc::read32(ctx, kCtxIrq + 5 * 4) == 0x55555555);  // r5 saved into the context
    ++g_irqs;
    ppc::write32(ctx, 0xCC002030, 0x10000000);  // clear the status bit, keep it enabled
    ctx.gpr[5] = 0;                             // trash a register; it must come back
    load_ctx(ctx, ctx.gpr[4]);
    CHECK(!"OSLoadContext returned into the handler");
}

const ppc::FunctionEntry kTable[] = {{kThreadB, thread_b}, {kExitB, exit_b}, {kIrqHandler, irq_handler}};

void put32(std::vector<uint8_t>& b, size_t at, uint32_t v) {
    b[at] = uint8_t(v >> 24), b[at + 1] = uint8_t(v >> 16), b[at + 2] = uint8_t(v >> 8), b[at + 3] = uint8_t(v);
}

}  // namespace

namespace ppc {
const FunctionEntry kFunctionTable[] = {{0, nullptr}};
const uint32_t kFunctionCount = 0;
const HleEntry kHleTable[] = {{0, nullptr}};
Function lookup_function(Context&, uint32_t target) {
    for (auto& e : kTable)
        if (e.address == target) return e.fn;
    std::printf("FAILED: call to %08X\n", target);
    std::exit(1);
}
void unimplemented(Context&, uint32_t, uint32_t) { std::exit(1); }
uint8_t* translate_slow(Context&, uint32_t ea) {
    std::printf("FAILED: bad address %08X\n", ea);
    std::exit(1);
}
uint32_t read_spr(Context&, uint32_t) { return 0; }
void write_spr(Context&, uint32_t, uint32_t) {}
void halt_forever(Context&, uint32_t addr) {
    std::printf("FAILED: halt at %08X\n", addr);
    std::exit(1);
}
uint32_t mmio_read(Context&, uint32_t ea, int size) { return hw::read(ea, size); }
void mmio_write(Context&, uint32_t ea, uint32_t v, int size) { hw::write(ea, v, size); }
}  // namespace ppc

int main(int argc, char** argv) {
    std::vector<uint8_t> mem1(ppc::kMem1Size), mem2(ppc::kMem2Size);
    ppc::Context ctx;
    ctx.mem1 = mem1.data();
    ctx.mem2 = mem2.data();
    ppc::runtime_init(ctx);

    // --- Threads: main <-> B ping-pong, then B exits.
    ppc::write32(ctx, kCtxB + 4, 0x80F00000);      // r1
    ppc::write32(ctx, kCtxB + 12, 1234);           // r3
    ppc::write32(ctx, kCtxB + 0x84, kExitB);       // lr
    ppc::write32(ctx, kCtxB + 0x198, kThreadB);    // srr0
    ctx.gpr[1] = 0x80E00000;
    ctx.gpr[31] = 0xABCD;
    for (int round = 1; round <= 4; ++round) {
        save_ctx(ctx, kCtxMain);
        load_ctx(ctx, kCtxB);
        CHECK(ctx.gpr[1] == 0x80E00000 && ctx.gpr[31] == 0xABCD);
        CHECK(g_counter == (round < 4 ? round : 3));
    }
    CHECK(g_b_exited == 1);
    std::printf("threads ok\n");

    // --- Interrupts: a pending, unmasked video interrupt runs the handler once.
    ppc::write32(ctx, 0x80003000 + 4 * 4, kIrqHandler);
    ppc::write32(ctx, 0x800000D4, kCtxIrq);
    ppc::write32(ctx, 0xCC003004, 0x100);       // PI mask: VI
    ppc::write32(ctx, 0xCC002030, 0x10000000);  // display interrupt 0 enabled
    hw::tick();                                 // first retrace
    CHECK(hw::pending_interrupts() == 0x100);
    ctx.msr = 0;
    ctx.gpr[5] = 0x55555555;
    ppc::poll(ctx);
    CHECK(g_irqs == 0);  // interrupts off: nothing happens
    ctx.msr = 0x8000;
    ppc::poll(ctx);
    CHECK(g_irqs == 1);
    CHECK(ctx.gpr[5] == 0x55555555 && ctx.msr == 0x8000);
    CHECK(hw::pending_interrupts() == 0);

    // DSP: booting a task is answered with DSP_INIT and a DSP interrupt.
    ppc::write32(ctx, 0xCC003004, 0x40);       // PI mask: DSP
    ppc::write16(ctx, 0xCC00500A, 0x0100);     // DSPINTMSK
    CHECK(hw::pending_interrupts() == 0);
    ppc::write32(ctx, 0xCC005000, 0x80F3D001);
    ppc::write32(ctx, 0xCC005000, 0x00000010);
    CHECK(hw::pending_interrupts() == 0x40);
    CHECK(ppc::read16(ctx, 0xCC005004) == 0xDCD1 && ppc::read16(ctx, 0xCC005006) == 0x0000);
    ppc::write16(ctx, 0xCC00500A, 0x0180);     // acknowledge (write 1 to clear)
    CHECK(hw::pending_interrupts() == 0);
    ppc::write32(ctx, 0xCC003004, 0);

    // GPU: a draw (sized from the vertex format) then PE_DONE raises the finish interrupt.
    hw::set_memory(ctx.mem1, ctx.mem2);
    ppc::write32(ctx, 0xCC003004, 0x400);
    ppc::write16(ctx, 0xCC00100A, 0x0002);  // finish interrupt enabled
    // CPU and GPU FIFO: the same 64 KB at 0x00400000, linked.
    ppc::write32(ctx, 0xCC00300C, 0x00400000), ppc::write32(ctx, 0xCC003010, 0x0040FFFC), ppc::write32(ctx, 0xCC003014, 0x00400000);
    ppc::write16(ctx, 0xCC000020, 0x0000), ppc::write16(ctx, 0xCC000022, 0x0040), ppc::write16(ctx, 0xCC000002, 0x0011);
    auto gp8 = [&](uint8_t v) { ppc::write8(ctx, 0xCC008000, v); };
    auto gp32 = [&](uint32_t v) { ppc::write32(ctx, 0xCC008000, v); };
    gp8(0x08), gp8(0x50), gp32(0x00000200);  // VCD: position direct
    gp8(0x08), gp8(0x70), gp32(0x00000009);  // VAT0: position xyz, f32
    gp8(0x90), ppc::write16(ctx, 0xCC008000, 3);  // triangles, VAT0, 3 vertices of 12 bytes
    for (int i = 0; i < 9; ++i) gp32(0x61454545);  // vertex data that looks like BP loads
    CHECK(hw::pending_interrupts() == 0);           // ...and is not taken for them
    gp8(0x61), gp32(0x45000002);                     // PE_DONE
    CHECK(hw::pending_interrupts() == 0x400);
    ppc::write16(ctx, 0xCC00100A, 0x000A);          // acknowledge, keep enabled
    CHECK(hw::pending_interrupts() == 0);
    CHECK(hw::summary().find("1 draws (3 vertices)") != std::string::npos);
    CHECK(ppc::read32(ctx, 0xCC003014) == 0x00400000 + 6 + 6 + 3 + 36 + 5 + 0);  // write pointer advanced
    CHECK(ppc::read8(ctx, 0x80400000) == 0x08);                              // bytes landed in memory
    // Recording a display list: CPU FIFO elsewhere, unlinked; PE_DONE is not seen.
    ppc::write32(ctx, 0xCC00300C, 0x00500000), ppc::write32(ctx, 0xCC003010, 0x00500FFC), ppc::write32(ctx, 0xCC003014, 0x00500000);
    ppc::write16(ctx, 0xCC000002, 0x0001);
    gp8(0x61), gp32(0x45000002);
    CHECK(hw::pending_interrupts() == 0 && ppc::read32(ctx, 0xCC003014) == 0x00500005);
    ppc::write32(ctx, 0xCC003004, 0);
    std::printf("interrupts ok\n");

    // --- IOS: open /dev/di and read a file back through the IPC registers.
    fs::path game = fs::path(argc > 1 ? argv[1] : ".") / "runtime_test_game";
    fs::remove_all(game);
    fs::create_directories(game / "sys");
    fs::create_directories(game / "files" / "dir");
    std::vector<uint8_t> boot(0x440, 0);
    std::memcpy(boot.data(), "SMNE01", 6);
    put32(boot, 0x424, 0x1000 >> 2);  // fst at 0x1000
    std::ofstream(game / "sys" / "boot.bin", std::ios::binary).write((char*)boot.data(), boot.size());
    // FST: root, dir "dir", file "dir/a.bin" at partition offset 0x20000, 5 bytes.
    std::vector<uint8_t> fst(3 * 12, 0);
    fst[0] = 1, put32(fst, 8, 3);
    put32(fst, 12, 0x01000000), put32(fst, 20, 3);  // directory, name at 0, ends before entry 3
    put32(fst, 24, 4), put32(fst, 28, 0x20000 >> 2), put32(fst, 32, 5);
    const char names[] = "dir\0a.bin";
    fst.insert(fst.end(), names, names + sizeof names);
    std::ofstream(game / "sys" / "fst.bin", std::ios::binary).write((char*)fst.data(), fst.size());
    std::ofstream(game / "files" / "dir" / "a.bin", std::ios::binary) << "hello";
    CHECK(ios::init(ctx.mem1, ctx.mem2, game, game / "nand"));
    CHECK(fs::exists(game / "nand" / "shared2" / "sys" / "SYSCONF"));

    auto ipc = [&](uint32_t req) -> int32_t {
        ppc::write32(ctx, 0xCD000034, 0x40000000);  // Hollywood mask: IPC
        ppc::write32(ctx, 0xCD000000, req & 0x3FFFFFFF);
        ppc::write32(ctx, 0xCD000004, 0x31);        // execute, both interrupts enabled
        CHECK((ppc::read32(ctx, 0xCD000004) & 0x02) && (ppc::read32(ctx, 0xCD000030) & 0x40000000));  // acknowledged
        ppc::write32(ctx, 0xCD000004, 0x32);        // take the acknowledgement
        CHECK(ppc::read32(ctx, 0xCD000004) & 0x04); // reply ready
        CHECK(ppc::read32(ctx, 0xCD000008) == (req & 0x3FFFFFFF));
        ppc::write32(ctx, 0xCD000004, 0x34);        // take the reply
        ppc::write32(ctx, 0xCD000030, 0x40000000);
        CHECK(!(ppc::read32(ctx, 0xCD000030) & 0x40000000));
        CHECK(ppc::read32(ctx, req) == 8);          // reply
        return int32_t(ppc::read32(ctx, req + 4));
    };
    const uint32_t req = 0x93000000, path = 0x93000100, in = 0x93000200, out = 0x93000300;
    const char dev[] = "/dev/di";
    for (size_t i = 0; i < sizeof dev; ++i) ppc::write8(ctx, path + uint32_t(i), uint8_t(dev[i]));
    ppc::write32(ctx, req, 1), ppc::write32(ctx, req + 0xC, path), ppc::write32(ctx, req + 0x10, 0);
    int32_t fd = ipc(req);
    CHECK(fd >= 0);
    ppc::write32(ctx, in, 0x71000000), ppc::write32(ctx, in + 4, 8), ppc::write32(ctx, in + 8, 0x20000 >> 2);
    ppc::write32(ctx, req, 6), ppc::write32(ctx, req + 8, uint32_t(fd));
    ppc::write32(ctx, req + 0xC, 0x71), ppc::write32(ctx, req + 0x10, in), ppc::write32(ctx, req + 0x14, 0x20);
    ppc::write32(ctx, req + 0x18, out), ppc::write32(ctx, req + 0x1C, 8);
    CHECK(ipc(req) == 1);
    CHECK(std::memcmp(ctx.mem2 + (out - 0x90000000), "hello\0\0\0", 8) == 0);
    for (size_t i = 0; i < 9; ++i) ppc::write8(ctx, path + uint32_t(i), uint8_t("/dev/xyz"[i]));
    ppc::write32(ctx, req, 1), ppc::write32(ctx, req + 0xC, path);
    CHECK(ipc(req) == -6);

    // Bluetooth: a pending event read is answered by the HCI command that follows.
    const char bt[] = "/dev/usb/oh1/57e/305";
    for (size_t i = 0; i < sizeof bt; ++i) ppc::write8(ctx, path + uint32_t(i), uint8_t(bt[i]));
    ppc::write32(ctx, req, 1), ppc::write32(ctx, req + 0xC, path);
    int32_t bt_fd = ipc(req);
    CHECK(bt_fd >= 0);
    const uint32_t read_req = 0x93000400, vec = 0x93000500, ep = 0x93000600, evbuf = 0x93000700, cmdbuf = 0x93000800;
    ppc::write8(ctx, ep, 0x81);
    ppc::write32(ctx, vec, ep), ppc::write32(ctx, vec + 4, 1), ppc::write32(ctx, vec + 8, ep), ppc::write32(ctx, vec + 12, 2);
    ppc::write32(ctx, vec + 16, evbuf), ppc::write32(ctx, vec + 20, 0x40);
    ppc::write32(ctx, read_req, 7), ppc::write32(ctx, read_req + 8, uint32_t(bt_fd)), ppc::write32(ctx, read_req + 0xC, 2);
    ppc::write32(ctx, read_req + 0x10, 2), ppc::write32(ctx, read_req + 0x14, 1), ppc::write32(ctx, read_req + 0x18, vec);
    CHECK(!ios::execute(read_req & 0x3FFFFFFF));  // waits for an event
    const uint32_t ctl_vec = 0x93000900;
    for (int i = 0; i < 6; ++i) ppc::write32(ctx, ctl_vec + 8 * i, ep), ppc::write32(ctx, ctl_vec + 8 * i + 4, 1);
    ppc::write32(ctx, ctl_vec + 48, cmdbuf), ppc::write32(ctx, ctl_vec + 52, 3);
    ppc::write8(ctx, cmdbuf, 0x03), ppc::write8(ctx, cmdbuf + 1, 0x0C), ppc::write8(ctx, cmdbuf + 2, 0);  // HCI Reset
    ppc::write32(ctx, req, 7), ppc::write32(ctx, req + 8, uint32_t(bt_fd)), ppc::write32(ctx, req + 0xC, 0);
    ppc::write32(ctx, req + 0x10, 6), ppc::write32(ctx, req + 0x14, 1), ppc::write32(ctx, req + 0x18, ctl_vec);
    CHECK(ios::execute(req & 0x3FFFFFFF));
    std::vector<uint32_t> done;
    ios::take_completed(done);
    CHECK(done.size() == 1 && done[0] == (read_req & 0x3FFFFFFF));
    CHECK(ppc::read32(ctx, read_req + 4) == 6);  // event length
    CHECK(ppc::read8(ctx, evbuf) == 0x0E && ppc::read8(ctx, evbuf + 3) == 0x03 && ppc::read8(ctx, evbuf + 4) == 0x0C);

    fs::remove_all(game);
    std::printf("ios ok\n");
    return 0;
}
