// Hardware register model for Flipper/Hollywood MMIO (0xCC000000 / 0xCD000000).
//
// Registers default to plain storage. A few registers that the game's startup
// code polls get just enough behaviour to let it continue: reset/busy bits clear
// themselves, the DSP answers with mail, and position/sample counters advance.
// Every register's read and write counts are kept for the watchdog report.
#include "mmio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <unordered_map>
#include <condition_variable>
#include <mutex>
#include <thread>

#include "fifo.h"
#include "ios.h"
#include "window.h"

namespace hw {
namespace {

std::unordered_map<uint32_t, uint32_t> g_regs;         // keyed by 4-byte-aligned physical address
std::unordered_map<uint32_t, MmioStats> g_stats;       // keyed by exact physical address
std::recursive_mutex g_mutex;  // recursive: the GPU thread's callbacks also run inside writes (no GPU thread)
bool g_dsp_mail_valid = false;               // DSP->CPU mailbox has unread mail
uint32_t g_dsp_mail = 0x8071FEED;            // what the DSP's boot code sends
std::deque<uint32_t> g_dsp_outbox;           // further DSP->CPU mail, each with an interrupt
uint16_t g_cpu_mail_hi = 0;                  // CPU->DSP mail, high half written first
bool g_dsp_expect_init_vector = false;
bool g_dsp_expect_cmdlist = false;
uint64_t g_next_ai_dma_us = 0;
// What the DSP answers after an AX command list. 0xDCD10002 (yield) by default;
// NSMBW_AX_REPLY=<hex> overrides it for experiments.
uint32_t ax_reply() {
    static uint32_t r = [] {
        const char* e = std::getenv("NSMBW_AX_REPLY");
        return e ? uint32_t(std::strtoul(e, nullptr, 16)) : 0xDCD10002u;
    }();
    return r;
}
const auto g_start = std::chrono::steady_clock::now();

// IPC with IOS (Hollywood registers 0x0D000000..0x0D00000B, PPC side).
struct Ipc {
    uint32_t ppcmsg = 0, armmsg = 0;
    bool y1 = false, y2 = false, iy1 = false, iy2 = false;
    std::deque<uint32_t> replies;  // requests answered but not yet handed back
} g_ipc;
// GPU: command stream parser and the pixel engine's interrupt register.
gx::Fifo& g_fifo = *new gx::Fifo;  // never destroyed: the GPU thread may still be drawing at exit

// The GPU runs beside the CPU, as on the real console: gather-pipe bytes queue up
// here and a thread of its own parses and draws them. "Draw done" and token
// interrupts are raised when that thread reaches them, so the game waits for the
// GPU exactly where it would on hardware. Without start_gpu_thread() (tests) the
// bytes are handled at once.
struct GpuQueue {
    std::mutex m;
    std::condition_variable work, idle;
    std::vector<uint8_t> bytes;
    bool busy = false, running = false;
};
GpuQueue& g_gpu_queue = *new GpuQueue;
// Wakes the game's idle loop when another thread raises an interrupt.
std::mutex& g_event_mutex = *new std::mutex;
std::condition_variable& g_event = *new std::condition_variable;
bool g_event_flag = false;
void signal_event() {
    {
        std::lock_guard<std::mutex> lock(g_event_mutex);
        g_event_flag = true;
    }
    g_event.notify_one();
}  // never destroyed: its thread waits on it until exit
uint8_t* g_mem1 = nullptr;
uint8_t* g_mem2 = nullptr;
constexpr uint32_t kPeIrq = 0x0C00100A, kPeToken = 0x0C00100E;

// The frame buffer the game last copied the rendered image to, and its shape.
struct Xfb {
    uint32_t address = 0, stride = 0;
    uint32_t width = 0, height = 0;
} g_xfb;
uint64_t g_frames = 0;  // copies out to a frame buffer
constexpr uint16_t kPeTokenEnable = 0x01, kPeFinishEnable = 0x02, kPeToken_ = 0x04, kPeFinish = 0x08;
uint32_t g_hollywood_irq = 0;  // latched Hollywood interrupt flags other than IPC
uint64_t g_next_vi_us = 0;
// NSMBW_FRAME_LOG: one line per copied frame with its timing, to see what paces it.
const bool g_frame_log = std::getenv("NSMBW_FRAME_LOG") != nullptr;
uint64_t g_vi_count = 0, g_last_vi_us = 0, g_last_copy_us = 0, g_last_copy_vi = 0, g_last_finish_us = 0;
std::atomic<uint64_t> g_gpu_busy_us{0};
uint64_t g_busy_at_copy = 0;
constexpr uint64_t kFrameUs = 16683;  // NTSC 59.94 Hz

uint64_t micros() {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - g_start).count());
}

// Physical address with the cached/uncached mirror folded (0xCDxxxxxx -> 0x0Dxxxxxx).
uint32_t phys(uint32_t ea) {
    uint32_t a = ea & 0x0FFFFFFF;
    if ((a & 0xFFFF0000) == 0x0D800000) a &= ~0x00800000u;  // full Hollywood view of the PPC registers
    return a;
}

constexpr uint32_t kDspCsr = 0x0C00500A;   // 16-bit
constexpr uint16_t kCsrRes = 0x0001, kCsrHalt = 0x0004, kCsrAidInt = 0x0008, kCsrArInt = 0x0020,
                   kCsrDspInt = 0x0080, kCsrDma = 0x0200, kCsrInit = 0x0800;

uint32_t get_word(uint32_t a) {
    auto it = g_regs.find(a & ~3u);
    return it == g_regs.end() ? 0 : it->second;
}
void set_word(uint32_t a, uint32_t v) { g_regs[a & ~3u] = v; }

uint32_t extract(uint32_t word, uint32_t a, int size) {
    int shift = (4 - size - int(a & 3)) * 8;
    uint32_t mask = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1);
    return (word >> shift) & mask;
}
uint32_t insert(uint32_t word, uint32_t a, int size, uint32_t v) {
    int shift = (4 - size - int(a & 3)) * 8;
    uint32_t mask = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1);
    return (word & ~(mask << shift)) | ((v & mask) << shift);
}

uint16_t read16_raw(uint32_t a) { return uint16_t(extract(get_word(a), a, 2)); }
void write16_raw(uint32_t a, uint16_t v) { set_word(a, insert(get_word(a), a, 2, v)); }

uint32_t ipc_ctrl() {
    return (g_ipc.y2 ? 0x02 : 0) | (g_ipc.y1 ? 0x04 : 0) | (g_ipc.iy1 ? 0x10 : 0) | (g_ipc.iy2 ? 0x20 : 0);
}
// Hollywood interrupt flags seen by the PPC. The IPC bit is level-triggered: it stays
// set while a reply or acknowledgement is waiting and its interrupt is enabled.
uint32_t hollywood_flags() {
    bool ipc = (g_ipc.y1 && g_ipc.iy1) || (g_ipc.y2 && g_ipc.iy2);
    return g_hollywood_irq | (ipc ? 0x40000000u : 0);
}
// Hand the next finished request back once the PPC has cleared the previous one.
void ipc_update() {
    std::vector<uint32_t> done;
    ios::take_completed(done);
    g_ipc.replies.insert(g_ipc.replies.end(), done.begin(), done.end());
    if (!g_ipc.y1 && !g_ipc.y2 && !g_ipc.replies.empty()) {
        g_ipc.armmsg = g_ipc.replies.front();
        g_ipc.replies.pop_front();
        g_ipc.y1 = true;
    }
}
void ipc_ctrl_write(uint32_t v) {
    g_ipc.iy1 = v & 0x10;
    g_ipc.iy2 = v & 0x20;
    if (v & 0x02) g_ipc.y2 = false;  // acknowledgement taken
    if (v & 0x04) g_ipc.y1 = false;  // reply taken
    if (v & 0x01) {                  // execute the request at PPCMSG
        bool now = ios::execute(g_ipc.ppcmsg);
        std::vector<uint32_t> done;  // earlier requests this one completed (e.g. events it produced)
        ios::take_completed(done);
        if (now) g_ipc.replies.push_back(g_ipc.ppcmsg);
        g_ipc.replies.insert(g_ipc.replies.end(), done.begin(), done.end());
        g_ipc.y2 = true;
        return;  // the reply follows once the acknowledgement is cleared
    }
    ipc_update();
}

// PI interrupt cause register, computed from the devices.
uint32_t pi_cause() {
    uint32_t c = 0x10000;  // reset button not pressed
    uint32_t mask = get_word(0x0D000034);
    if (hollywood_flags() & mask) c |= 0x4000;
    for (uint32_t r = 0x0C002030; r <= 0x0C00203C; r += 4) {  // VI display interrupts 0-3
        uint32_t w = get_word(r);
        if ((w & 0x80000000u) && (w & 0x10000000u)) c |= 0x100;
    }
    uint16_t pe = read16_raw(kPeIrq);  // pixel engine: token / finish, each with its enable bit
    if ((pe & kPeToken_) && (pe & kPeTokenEnable)) c |= 0x200;
    if ((pe & kPeFinish) && (pe & kPeFinishEnable)) c |= 0x400;
    uint16_t csr = read16_raw(kDspCsr);  // DSP, ARAM and AI DMA interrupts; each mask bit sits one above
    if (csr & (csr >> 1) & (kCsrAidInt | kCsrArInt | kCsrDspInt)) c |= 0x40;
    return c;
}

// DSP: no DSP code runs. The SDK's task manager boots a task by mailing the DSP
// (0x80F3A001 iram address, ..., 0x80F3D001 init vector); a booted task answers
// DSP_INIT (0xDCD10000) with an interrupt, and the SDK then calls the task's init
// callback. That is all that is answered for now: audio frames are not processed.
void dsp_next_mail() {
    if (g_dsp_mail_valid || g_dsp_outbox.empty()) return;
    g_dsp_mail = g_dsp_outbox.front();
    g_dsp_outbox.pop_front();
    g_dsp_mail_valid = true;
    write16_raw(kDspCsr, uint16_t(read16_raw(kDspCsr) | kCsrDspInt));
}
void dsp_send(uint32_t mail) {
    g_dsp_outbox.push_back(mail);
    dsp_next_mail();
}
void dsp_receive(uint32_t mail) {
    static int logged = 0;
    if (logged++ < 64) std::fprintf(stderr, "[dsp] mail from CPU %08X\n", mail);
    if (g_dsp_expect_init_vector) {  // task booted
        g_dsp_expect_init_vector = false;
        dsp_send(0xDCD10000);
        return;
    }
    if (mail == 0x80F3D001) g_dsp_expect_init_vector = true;
    // AX: 0xBABExxxx announces a command list, whose address comes next. The list is
    // not run yet (silence); the DSP just reports the frame as finished.
    if (g_dsp_expect_cmdlist) {
        g_dsp_expect_cmdlist = false;
        dsp_send(ax_reply());
        return;
    }
    if ((mail >> 16) == 0xBABE) g_dsp_expect_cmdlist = true;
}

// Special read behaviour. Returns true if it produced the value.
bool special_read(uint32_t a, int size, uint32_t& out) {
    uint32_t word;
    switch (a & ~3u) {
    case 0x0C003000: word = pi_cause(); break;
    case 0x0D000000: word = g_ipc.ppcmsg; break;
    case 0x0D000004: word = ipc_ctrl(); break;
    case 0x0D000008: word = g_ipc.armmsg; break;
    case 0x0D000030: word = hollywood_flags(); break;
    default: goto halves;
    }
    out = extract(word, a, size);
    return true;
halves:
    switch (a & ~1u) {
    case 0x0C003024: out = 0x00000003; break;  // PI reset code: running
    case 0x0C000000: out = 0x000C; break;      // CP status: idle for reading and for commands
    case 0x0C00302C: out = 0x246500B1; break;  // PI: Hollywood revision
    case 0x0C005004: out = (g_dsp_mail >> 16) & (g_dsp_mail_valid ? 0xFFFF : 0x7FFF); break;  // bit 15: mail valid
    case 0x0C005006: out = g_dsp_mail & 0xFFFF; g_dsp_mail_valid = false; dsp_next_mail(); break;  // reading low half acks
    case 0x0C005000: out = 0x0000; break;      // CPU->DSP mail high: DSP has read it
    case 0x0C00502A: out = 0x0000; break;      // ARAM DMA count: done
    case 0x0C00202C: case 0x0C00202E: {         // VI current position (line / pixel)
        uint64_t line = (micros() * 15734 / 1000000) % 525 + 1;  // NTSC: ~15.7 kHz line rate
        out = (a & ~1u) == 0x0C00202C ? uint32_t(line) : 1;
        break;
    }
    case 0x0D006C08: case 0x0D006C0A: {         // AI sample counter (48 kHz)
        uint32_t samples = uint32_t(micros() * 48 / 1000);
        out = (a & ~1u) == 0x0D006C08 ? (samples >> 16) : (samples & 0xFFFF);
        break;
    }
    default: return false;
    }
    if (size == 4) {
        uint32_t lo;
        if (!special_read(a + 2, 2, lo)) lo = read16_raw(a + 2);
        out = (out << 16) | (lo & 0xFFFF);
    } else if (size == 1) {
        out = (a & 1) ? (out & 0xFF) : (out >> 8);
    }
    return true;
}

// The gather pipe writes into the CPU FIFO in memory (PI base/end/write pointer at
// 0x0C00300C/10/14, wrapping in 32-byte bursts). The GPU only sees those bytes when
// its FIFO is the same buffer and linked (CP control bit 4); while the game records
// a display list the CPU FIFO points at the list's buffer and nothing is parsed.
void gather_pipe_write(uint32_t v, int size) {
    uint32_t wp = get_word(0x0C003014), wrap = wp & 0x04000000u, at = wp & 0x03FFFFFFu;
    uint32_t base = get_word(0x0C00300C) & 0x03FFFFE0u, end = get_word(0x0C003010) & 0x03FFFFE0u;
    for (int i = size - 1; i >= 0; --i) {
        uint8_t b = uint8_t(v >> (8 * i));
        if (at < (24u << 20)) {
            if (g_mem1) g_mem1[at] = b;
        } else if (at >= 0x10000000u && at < 0x14000000u) {
            if (g_mem2) g_mem2[at - 0x10000000u] = b;
        }
        ++at;
        if ((at & 31) == 0 && end > base && at >= end) at = base, wrap ^= 0x04000000u;
    }
    set_word(0x0C003014, at | wrap);
    uint32_t cp_base = uint32_t(read16_raw(0x0C000022)) << 16 | read16_raw(0x0C000020);
    bool linked = (read16_raw(0x0C000002) & 0x10) && (cp_base & 0x03FFFFE0u) == base;
    if (linked) {
        if (g_gpu_queue.running) {
            bool was_empty;
            {
                std::lock_guard<std::mutex> q(g_gpu_queue.m);
                was_empty = g_gpu_queue.bytes.empty();
                for (int i = size - 1; i >= 0; --i) g_gpu_queue.bytes.push_back(uint8_t(v >> (8 * i)));
            }
            if (was_empty) g_gpu_queue.work.notify_one();  // the GPU thread only sleeps on an empty queue
        } else {
            g_fifo.write(v, size);
        }
        // The GPU keeps up: read and write pointers meet, nothing is outstanding.
        for (uint32_t r : {0x0C000034u, 0x0C000038u}) write16_raw(r, uint16_t(at)), write16_raw(r + 2, uint16_t(at >> 16));
        write16_raw(0x0C000030, 0), write16_raw(0x0C000032, 0);
    }
}

uint8_t* mem_ptr(uint32_t addr, uint32_t len) {
    uint32_t p = addr & 0x3FFFFFFF;
    if (g_mem1 && p + uint64_t(len) <= (24u << 20)) return g_mem1 + p;
    if (g_mem2 && p >= 0x10000000 && p - 0x10000000 + uint64_t(len) <= (64u << 20)) return g_mem2 + (p - 0x10000000);
    return nullptr;
}

void on_bp(uint32_t cmd) {
    uint32_t reg = cmd >> 24, value = cmd & 0xFFFFFF;
    if (reg != 0x45 && reg != 0x47 && reg != 0x48) return;
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    uint16_t pe = read16_raw(kPeIrq);
    if (reg == 0x45) pe |= kPeFinish, g_last_finish_us = micros();  // PE_DONE: drawing finished
    if (reg == 0x47 || reg == 0x48) write16_raw(kPeToken, uint16_t(value));  // PE_TOKEN(_INT)
    if (reg == 0x48) pe |= kPeToken_;
    write16_raw(kPeIrq, pe);
    signal_event();
}

void special_write(uint32_t a, int size, uint32_t v) {
    if ((a & ~0xFFFu) == 0x0C008000) {  // gather pipe: any write is the next bytes of the stream
        gather_pipe_write(v, size);
        return;
    }
    if ((a & ~1u) == kPeIrq && size == 2) {  // enable bits stored; status bits are write-1-to-clear
        uint16_t old = read16_raw(kPeIrq);
        uint16_t status = old & (kPeToken_ | kPeFinish) & ~(v & (kPeToken_ | kPeFinish));
        write16_raw(kPeIrq, uint16_t((v & (kPeTokenEnable | kPeFinishEnable)) | status));
        return;
    }
    switch (a) {  // Hollywood registers the SDK only writes as whole words
    case 0x0D000000: if (size == 4) { g_ipc.ppcmsg = v; return; } break;
    case 0x0D000004: if (size == 4) { ipc_ctrl_write(v); return; } break;
    case 0x0D000030: if (size == 4) { g_hollywood_irq &= ~v; return; } break;  // write 1 to clear
    case 0x0C003000: if (size == 4) return; break;  // causes clear at their source
    default: break;
    }
    // VI display interrupt status (bit 31 of 0x0C002030..3C) is cleared by writing 0.
    if (size == 4) {
        special_write(a, 2, v >> 16);
        special_write(a + 2, 2, v & 0xFFFF);
        return;
    }
    // EXI channel control (0x0D00680C + 0x14 * ch): transfers finish instantly, so TSTART clears.
    if (a >= 0x0D006800 && a < 0x0D006840 && ((a - 0x0D006800) % 0x14) / 4 == 3) {
        uint32_t reg = a & ~3u;
        uint32_t w = insert(get_word(reg), a, size, v) & ~1u;
        set_word(reg, w);
        return;
    }
    if ((a & ~1u) == kDspCsr && size == 2) {
        uint16_t old = read16_raw(kDspCsr), nv = uint16_t(v);
        // Interrupt bits are write-1-to-clear; reset and busy bits finish instantly.
        uint16_t irq = kCsrAidInt | kCsrArInt | kCsrDspInt;
        uint16_t kept_irq = old & irq & ~(nv & irq);
        nv = uint16_t((nv & ~irq) | kept_irq);
        nv &= ~(kCsrRes | kCsrDma | kCsrInit | 0x0400);
        if ((old & kCsrHalt) && !(nv & kCsrHalt)) {  // DSP starts: its boot ROM sends this mail
            g_dsp_mail = 0x8071FEED;
            g_dsp_mail_valid = true;
            g_dsp_outbox.clear();
        }
        write16_raw(kDspCsr, nv);
        return;
    }
    if ((a & ~1u) == 0x0C005000 && size == 2) {  // CPU->DSP mail, high half
        g_cpu_mail_hi = uint16_t(v);
        return;
    }
    if ((a & ~1u) == 0x0C005002 && size == 2) {  // low half completes the mail
        dsp_receive(uint32_t(g_cpu_mail_hi) << 16 | (v & 0xFFFF));
        return;
    }
    if ((a & ~1u) == 0x0C00502A) {  // ARAM DMA count low half: start (and instantly finish) the transfer
        write16_raw(0x0C00502A, 0);
        write16_raw(kDspCsr, read16_raw(kDspCsr) | kCsrArInt);
        return;
    }
    if (size == 2) write16_raw(a, uint16_t(v));
    else set_word(a, insert(get_word(a), a, 1, v));
}

}  // namespace

uint32_t read(uint32_t ea, int size) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    uint32_t a = phys(ea);
    auto& st = g_stats[a];
    ++st.reads;
    uint32_t v;
    if (!special_read(a, size, v)) v = extract(get_word(a), a, size);
    st.last_value = v;
    return v;
}

void write(uint32_t ea, uint32_t value, int size) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    uint32_t a = phys(ea);
    auto& st = g_stats[a];
    ++st.writes;
    st.last_value = value;
    if ((a & ~0xFFFu) == 0x0C008000) special_write(a, size, value);  // stream: no storage
    else if (size == 4) set_word(a, value), special_write(a, 4, value);
    else special_write(a, size, value);
}

void set_memory(uint8_t* mem1, uint8_t* mem2) {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    g_mem1 = mem1, g_mem2 = mem2;
    g_fifo.memory = [](uint32_t addr, uint32_t len) -> const uint8_t* {
        uint32_t p = addr & 0x3FFFFFFF;
        if (g_mem1 && p + uint64_t(len) <= (24u << 20)) return g_mem1 + p;
        if (g_mem2 && p >= 0x10000000 && p - 0x10000000 + uint64_t(len) <= (64u << 20)) return g_mem2 + (p - 0x10000000);
        return nullptr;
    };
    g_fifo.on_bp = on_bp;
    g_fifo.gpu.memory = mem_ptr;
    // The renderer copied a finished picture out: remember where, for presentation.
    g_fifo.gpu.on_xfb_copy = [](uint32_t addr, uint32_t stride, uint32_t width, uint32_t height) {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        g_xfb = {addr, stride, width, height};
        ++g_frames;
        static const bool diag = std::getenv("NSMBW_GX_DIAG") != nullptr;
        if (diag && g_frames % 30 == 0)
            std::fprintf(stderr, "[gx %.1fs] frame %llu: %s\n", micros() / 1e6, (unsigned long long)g_frames,
                         g_fifo.gpu.summary().c_str());
        if (g_frame_log && g_frames <= 600) {
            const uint64_t now = micros(), busy = g_gpu_busy_us.load();
            std::fprintf(stderr, "[frame] %llu: +%.1f ms, %llu VI, %.1f ms after VI, GPU busy %.1f ms, last draw-done %.1f ms ago\n",
                         (unsigned long long)g_frames, (now - g_last_copy_us) / 1000.0,
                         (unsigned long long)(g_vi_count - g_last_copy_vi), (now - g_last_vi_us) / 1000.0,
                         (busy - g_busy_at_copy) / 1000.0, g_last_finish_us ? (now - g_last_finish_us) / 1000.0 : -1.0);
            g_last_copy_us = now, g_last_copy_vi = g_vi_count, g_busy_at_copy = busy;
        }
    };
}

void start_gpu_thread() {
    if (g_gpu_queue.running) return;
    g_gpu_queue.running = true;
    g_fifo.gpu.release_thread();  // the graphics chip's context moves to the new thread
    std::thread([] {
        std::vector<uint8_t> work;
        for (;;) {
            {
                std::unique_lock<std::mutex> q(g_gpu_queue.m);
                g_gpu_queue.work.wait(q, [] { return !g_gpu_queue.bytes.empty(); });
                work.swap(g_gpu_queue.bytes);
                g_gpu_queue.busy = true;
            }
            const uint64_t t0 = micros();
            g_fifo.write_bytes(work.data(), work.size());
            g_gpu_busy_us += micros() - t0;
            work.clear();
            {
                std::lock_guard<std::mutex> q(g_gpu_queue.m);
                g_gpu_queue.busy = false;
                if (g_gpu_queue.bytes.empty()) g_gpu_queue.idle.notify_all();
            }
        }
    }).detach();
}

void wait_for_event(uint64_t max_us) {
    uint64_t now = micros(), until = now + max_us;
    {
        std::lock_guard<std::recursive_mutex> lock(g_mutex);
        if (g_next_vi_us && g_next_vi_us < until) until = g_next_vi_us;
    }
    if (until <= now) return;
    std::unique_lock<std::mutex> lock(g_event_mutex);
    g_event.wait_for(lock, std::chrono::microseconds(until - now), [] { return g_event_flag; });
    g_event_flag = false;
}

void gpu_sync() {
    std::unique_lock<std::mutex> q(g_gpu_queue.m);
    g_gpu_queue.idle.wait(q, [] { return g_gpu_queue.bytes.empty() && !g_gpu_queue.busy; });
}

std::string summary() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    char b[128];
    std::snprintf(b, sizeof b, "video: frame buffer %ux%u at %08X, %llu frames copied\n", g_xfb.width, g_xfb.height,
                  g_xfb.address, (unsigned long long)g_frames);
    return g_fifo.summary() + "\n" + b;
}

uint32_t pending_interrupts() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    return pi_cause() & get_word(0x0C003004) & 0xFFFF;
}

void tick() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    uint64_t now = micros();
    if (now >= g_next_vi_us) {
        // Keep a steady 59.94 Hz: step from the scheduled time, not from when the tick ran.
        g_next_vi_us = (now - g_next_vi_us > kFrameUs) ? now + kFrameUs : g_next_vi_us + kFrameUs;
        ++g_vi_count, g_last_vi_us = now;
        // Vertical retrace is when the video encoder reads the frame buffer, so this
        // is when the window is updated. The address comes from the VI registers
        // (VISetNextFrameBuffer), and the shape from the last copy to it.
        uint32_t tfbl = get_word(0x0C00201C);
        uint32_t addr = tfbl & 0x00FFFFFF;
        if (tfbl & 0x10000000) addr <<= 5;
        if (!addr) addr = g_xfb.address;
        if (g_xfb.width && addr) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                std::fprintf(stderr, "[video] showing %ux%u from %08X (stride %u)\n", g_xfb.width, g_xfb.height, addr,
                             g_xfb.stride);
            }
            // Convert only when there is something new to show; the window keeps the last picture.
            static uint64_t shown_frames = ~0ull;
            static uint32_t shown_addr = 0;
            if (g_frames != shown_frames || addr != shown_addr) {
                shown_frames = g_frames, shown_addr = addr;
                if (const uint8_t* p = mem_ptr(addr, g_xfb.stride * g_xfb.height))
                    video::present(p, int(g_xfb.width), int(g_xfb.height), int(g_xfb.stride));
            }
        }
        // Vertical retrace: raise display interrupt 0 if the game enabled it.
        uint32_t w = get_word(0x0C002030);
        if (w & 0x10000000u) set_word(0x0C002030, w | 0x80000000u);
    }
    // AI DMA (0x0C005036: bit 15 enable, low bits length in 32-byte blocks): each block
    // "plays" for its length at 32 kHz stereo 16-bit, then AIDINT asks for the next.
    uint16_t ai = read16_raw(0x0C005036);
    if (!(ai & 0x8000)) {
        g_next_ai_dma_us = 0;
    } else if (!g_next_ai_dma_us) {
        g_next_ai_dma_us = now + std::max<uint64_t>(250 * (ai & 0x7FFF), 1000);
    } else if (now >= g_next_ai_dma_us) {
        g_next_ai_dma_us = now + std::max<uint64_t>(250 * (ai & 0x7FFF), 1000);
        write16_raw(kDspCsr, uint16_t(read16_raw(kDspCsr) | kCsrAidInt));
    }
}

std::vector<std::pair<uint32_t, MmioStats>> stats() {
    std::lock_guard<std::recursive_mutex> lock(g_mutex);
    std::vector<std::pair<uint32_t, MmioStats>> v(g_stats.begin(), g_stats.end());
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    return v;
}

}  // namespace hw
