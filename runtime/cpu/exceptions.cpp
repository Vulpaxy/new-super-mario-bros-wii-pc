// Interrupts, the decrementer and guest threads.
//
// Interrupts: recompiled code calls ppc::poll() at loop back-edges and when it turns
// interrupts on (mtmsr). If interrupts are enabled (MSR[EE]) and the hardware has an
// unmasked cause, the game's own handler runs, the way the CPU would run it: the
// registers are saved into the current OSContext, and the handler from the SDK's
// exception table at 0x80003000 is called with r3 = exception number and r4 = context.
// The handler finishes with OSLoadContext(context), which comes back here.
//
// Threads: each guest thread runs on its own host fiber (a separate stack). The SDK
// switches threads with OSSaveContext (save registers; returns 0, or 1 when resumed)
// and OSLoadContext (resume a saved context). Both are replaced:
//   OSSaveContext(c)  stores the registers as the SDK would and notes that c belongs
//                     to the current fiber.
//   OSLoadContext(c)  switches to the fiber that owns c. A context nobody owns yet is a
//                     new thread: a fresh fiber starts it at the saved PC.
// A fiber that is switched away from is always inside OSLoadContext; when it is
// resumed it simply returns from there, with its registers as they were. The SDK's
// callers ignore what the scheduler returns, so this matches the real "return 1 from
// OSSaveContext" path.
#include <algorithm>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <ucontext.h>
#endif

#include "mmio.h"
#include "window.h"
#include "ppc_context.h"

namespace ppc {
namespace {

// --- Host fibers -------------------------------------------------------------------
constexpr size_t kFiberStack = 16u << 20;

struct HostFiber {
#ifdef _WIN32
    void* handle = nullptr;
#else
    ucontext_t uc{};
    void* stack = nullptr;
#endif
};

HostFiber* host_main_fiber() {
    static HostFiber f;
#ifdef _WIN32
    if (!f.handle) f.handle = ConvertThreadToFiberEx(nullptr, FIBER_FLAG_FLOAT_SWITCH);
#endif
    return &f;
}

using FiberProc = void (*)(void*);
#ifndef _WIN32
// makecontext passes int arguments only, so the pointer travels in two halves.
FiberProc g_start_proc;
void posix_trampoline(unsigned hi, unsigned lo) {
    g_start_proc(reinterpret_cast<void*>(uintptr_t(hi) << 32 | uintptr_t(lo)));
}
#endif

HostFiber* host_create(FiberProc proc, void* arg) {
    auto* f = new HostFiber;
#ifdef _WIN32
    f->handle = CreateFiberEx(64 << 10, kFiberStack, FIBER_FLAG_FLOAT_SWITCH, reinterpret_cast<LPFIBER_START_ROUTINE>(proc), arg);
#else
    getcontext(&f->uc);
    f->stack = std::malloc(kFiberStack);
    f->uc.uc_stack.ss_sp = f->stack;
    f->uc.uc_stack.ss_size = kFiberStack;
    f->uc.uc_link = nullptr;
    g_start_proc = proc;
    uintptr_t a = reinterpret_cast<uintptr_t>(arg);
    makecontext(&f->uc, reinterpret_cast<void (*)()>(posix_trampoline), 2, unsigned(uint64_t(a) >> 32), unsigned(a));
#endif
    return f;
}

void host_switch(HostFiber* from, HostFiber* to) {
#ifdef _WIN32
    (void)from;
    SwitchToFiber(to->handle);
#else
    swapcontext(&from->uc, &to->uc);
#endif
}

// --- Guest view ----------------------------------------------------------------------
// OSContext layout (RVL SDK).
constexpr uint32_t kCtxCr = 0x80, kCtxLr = 0x84, kCtxCtr = 0x88, kCtxXer = 0x8C, kCtxSrr0 = 0x198,
                   kCtxSrr1 = 0x19C, kCtxState = 0x1A2, kCtxGqr = 0x1A4;
constexpr uint16_t kStateExc = 0x02;       // context was saved by an exception
constexpr uint32_t kCurrentContext = 0x800000D4;
constexpr uint32_t kExceptionTable = 0x80003000;
constexpr uint32_t kMsrEE = 0x8000;
constexpr uint32_t kInterruptedPc = 0xFFFFFFF0;  // srr0 we store for an interrupted context (no real PC exists)

struct Delivery {
    uint32_t context;
    std::jmp_buf back;
};

struct GuestFiber {
    HostFiber* host = nullptr;
    Context regs;                     // registers while switched away
    std::vector<Delivery*> deliveries;  // interrupt handlers running on this fiber, innermost last
    uint32_t start_context = 0;       // for a new thread: the context it starts from
};

// Who owns each OSContext, and what was stored in it then (to spot a context the SDK
// has since re-initialised for a new thread).
struct Owner {
    GuestFiber* fiber;
    uint32_t sp, pc;
};

Context* g_ctx = nullptr;
GuestFiber g_main_fiber;
GuestFiber* g_cur = &g_main_fiber;
std::unordered_map<uint32_t, Owner> g_owners;
int g_threads_started = 0;

uint32_t xer_value(const Context& c) { return (c.xer_so & 1) << 31 | (c.xer_ov & 1) << 30 | (c.xer_ca & 1) << 29; }

void store_context(Context& c, uint32_t at, uint32_t pc) {
    for (int i = 0; i < 32; ++i) write32(c, at + 4 * i, c.gpr[i]);
    write32(c, at + kCtxCr, c.cr);
    write32(c, at + kCtxLr, c.lr);
    write32(c, at + kCtxCtr, c.ctr);
    write32(c, at + kCtxXer, xer_value(c));
    write32(c, at + kCtxSrr0, pc);
    write32(c, at + kCtxSrr1, c.msr);
    for (int i = 1; i < 8; ++i) write32(c, at + kCtxGqr + 4 * i, c.gqr[i]);
}

void load_context(Context& c, uint32_t at) {
    for (int i = 0; i < 32; ++i) c.gpr[i] = read32(c, at + 4 * i);
    c.cr = read32(c, at + kCtxCr);
    c.lr = read32(c, at + kCtxLr);
    c.ctr = read32(c, at + kCtxCtr);
    uint32_t xer = read32(c, at + kCtxXer);
    c.xer_so = xer >> 31 & 1, c.xer_ov = xer >> 30 & 1, c.xer_ca = xer >> 29 & 1;
    c.msr = read32(c, at + kCtxSrr1);
    for (int i = 1; i < 8; ++i) c.gqr[i] = read32(c, at + kCtxGqr + 4 * i);
}

void set_owner(Context& c, uint32_t context, GuestFiber* f) {
    g_owners[context] = {f, read32(c, context + 4), read32(c, context + kCtxSrr0)};
}

GuestFiber* owner_of(Context& c, uint32_t context) {
    auto it = g_owners.find(context);
    if (it == g_owners.end()) return nullptr;
    if (it->second.sp != read32(c, context + 4) || it->second.pc != read32(c, context + kCtxSrr0)) return nullptr;
    return it->second.fiber;
}

// Leave the current fiber for `to`. Returns when something switches back here.
void switch_to(Context& c, GuestFiber* to) {
    GuestFiber* me = g_cur;
    me->regs = c;
    g_cur = to;
    host_switch(me->host, to->host);
    c = me->regs;  // resumed
}

void thread_main(void* p) {
    auto* me = static_cast<GuestFiber*>(p);
    Context& c = *g_ctx;
    load_context(c, me->start_context);
    uint32_t pc = read32(c, me->start_context + kCtxSrr0), exit_fn = c.lr;
    if (++g_threads_started <= 32) std::fprintf(stderr, "[os] thread starts at %08X (context %08X, stack %08X)\n", pc, me->start_context, c.gpr[1]);
    call_indirect(c, pc);
    // The thread function returned: the SDK set lr to OSExitThread, which never returns.
    c.lr = 0;
    call_indirect(c, exit_fn);
    halt_forever(c, exit_fn);
}

// --- Decrementer -------------------------------------------------------------------
const auto g_clock_start = std::chrono::steady_clock::now();
uint64_t g_dec_deadline = 0;
bool g_dec_armed = false;

uint64_t timebase() {
    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - g_clock_start).count();
    return uint64_t(ns) * 6075 / 100000;  // Broadway's timebase runs at 60.75 MHz
}

int g_deliveries_logged = 0;
std::unordered_map<uint32_t, uint64_t> g_delivered;  // (exception << 16 | PI causes) -> count

void deliver(Context& c, uint32_t exception) {
    uint32_t handler = read32(c, kExceptionTable + 4 * exception), context = read32(c, kCurrentContext);
    if (!handler || !context) return;
    uint32_t causes = exception == 4 ? hw::pending_interrupts() : 0;
    ++g_delivered[exception << 16 | causes];
    if (g_deliveries_logged < 12) {
        ++g_deliveries_logged;
        std::fprintf(stderr, "[irq] exception %u -> handler %08X (context %08X, causes %04X)\n", exception, handler,
                     context, causes);
    }
    Context saved = c;
    store_context(c, context, kInterruptedPc);
    write16(c, context + kCtxState, uint16_t(read16(c, context + kCtxState) | kStateExc));
    set_owner(c, context, g_cur);
    Delivery d{context, {}};
    g_cur->deliveries.push_back(&d);
    if (setjmp(d.back) == 0) {
        c.msr &= ~kMsrEE;
        c.gpr[3] = exception;
        c.gpr[4] = context;
        c.lr = kInterruptedPc;
        call_indirect(c, handler);  // normally leaves through OSLoadContext -> longjmp
    }
    g_cur->deliveries.pop_back();
    c = saved;
}

}  // namespace

std::string interrupt_summary() {
    std::string out = "interrupts delivered:";
    if (g_delivered.empty()) out += " none";
    for (auto& [k, n] : g_delivered) {
        char b[64];
        if (k >> 16 == 4) std::snprintf(b, sizeof b, " external(causes %04X) x%llu;", k & 0xFFFF, (unsigned long long)n);
        else std::snprintf(b, sizeof b, " exception %u x%llu;", k >> 16, (unsigned long long)n);
        out += b;
    }
    return out;
}

void runtime_init(Context& ctx) {
    g_ctx = &ctx;
    g_main_fiber.host = host_main_fiber();
}

uint32_t read_timebase(Context&, int upper) {
    uint64_t tb = timebase();
    return upper ? uint32_t(tb >> 32) : uint32_t(tb);
}

uint32_t read_decrementer() { return uint32_t(g_dec_deadline - timebase()); }
void write_decrementer(uint32_t v) {
    g_dec_deadline = timebase() + uint64_t(int64_t(int32_t(v)));
    g_dec_armed = true;
}

void poll(Context& c) {
    c.poll_budget = 20000;
    hw::tick();
    // The window belongs to whichever thread runs the game, which is this one.
    if (!video::pump()) {
        std::fprintf(stderr, "window closed\n");
        std::exit(0);
    }
    for (int round = 0; round < 8 && (c.msr & kMsrEE); ++round) {
        if (g_dec_armed && int64_t(timebase() - g_dec_deadline) >= 0) {
            g_dec_armed = false;  // the handler re-arms it
            deliver(c, 8);
        } else if (hw::pending_interrupts()) {
            deliver(c, 4);
        } else {
            break;
        }
    }
}

void idle(Context& c) {
    const bool due = (c.msr & kMsrEE) &&
                     (hw::pending_interrupts() || (g_dec_armed && int64_t(timebase() - g_dec_deadline) >= 0));
    if ((c.msr & kMsrEE) && !due) {
        uint64_t wait_us = 1000;
        if (g_dec_armed) {
            const int64_t ticks = int64_t(g_dec_deadline - timebase());
            wait_us = std::min<uint64_t>(wait_us, uint64_t(std::max<int64_t>(0, ticks)) * 1000000 / 60750000);
        }
        if (wait_us) hw::wait_for_event(wait_us);
    }
    poll(c);
}

// --- HLE: OSSaveContext / OSLoadContext ----------------------------------------------
bool hle_os_save_context(Context& c) {
    uint32_t context = c.gpr[3];
    store_context(c, context, c.lr);
    write32(c, context + 12, 1);  // resumed, it "returns 1"
    set_owner(c, context, g_cur);
    c.gpr[3] = 0;
    return true;
}

bool hle_os_load_context(Context& c) {
    uint32_t context = c.gpr[3];
    write16(c, context + kCtxState, uint16_t(read16(c, context + kCtxState) & ~kStateExc));
    GuestFiber* owner = owner_of(c, context);
    if (owner == g_cur) {
        // Back to an interrupted state on this fiber: unwind to where it was delivered.
        for (auto it = g_cur->deliveries.rbegin(); it != g_cur->deliveries.rend(); ++it)
            if ((*it)->context == context) std::longjmp((*it)->back, 1);
        return true;  // the running thread picked itself again: carry on
    }
    if (!owner) {
        owner = new GuestFiber;
        owner->start_context = context;
        owner->host = host_create(thread_main, owner);
        set_owner(c, context, owner);
    }
    switch_to(c, owner);
    return true;
}

}  // namespace ppc
