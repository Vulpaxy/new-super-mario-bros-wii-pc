#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace hw {

struct MmioStats {
    uint64_t reads = 0, writes = 0;
    uint32_t last_value = 0;
};

uint32_t read(uint32_t ea, int size);
void write(uint32_t ea, uint32_t value, int size);
std::vector<std::pair<uint32_t, MmioStats>> stats();

// Guest memory, for devices that read it (GPU display lists).
void set_memory(uint8_t* mem1, uint8_t* mem2);
// Runs the GPU on a thread of its own (the game). Without it, commands are handled
// as they are written (tests). gpu_sync() waits until the GPU has caught up.
void start_gpu_thread();
void gpu_sync();
// Sleeps up to `max_us` microseconds, or less if the next timed event (VI) is
// sooner or another thread raises an interrupt (the GPU's draw-done). For the
// game's idle loop.
void wait_for_event(uint64_t max_us);
// One-line summaries for the watchdog report.
std::string summary();

// Interrupt causes (PI INTSR bits) that are raised and not masked by INTMR.
uint32_t pending_interrupts();
// Advance timed hardware events (the 60 Hz video interrupt). Called often.
void tick();

}  // namespace hw
