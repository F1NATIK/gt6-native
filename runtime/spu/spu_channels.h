#pragma once
#include "spu/spu.h"

namespace spu {

u32 read_channel(Thread& t, u32 ch);
void write_channel(Thread& t, u32 ch, u32 v);
u32 channel_count(Thread& t, u32 ch);
// Returns false if the thread should stop executing.
bool stop_and_signal(Thread& t, u32 code);

// 128-byte lock line protocol shared with PPU lwarx/stwcx (line-granular locks).
std::mutex& line_lock(u32 ea);
// An atomic write changed this 128-byte line: wake SPU threads waiting for its reservation to be lost.
void notify_line_written(u32 line);
// Debug (GT6_SPU_FRAMETRACE): an event from outside the SPUs in the frame trace; `who` must stay valid.
void frametrace_mark(const char* who, u32 what, u32 a, u32 b);

// Refresh event status bits (mailbox, signals, lock-line loss, decrementer); caller holds t.mtx.
void update_events(Thread& t);

// Branch-indirect E/D flags: bit 18 enables, bit 19 disables SPU interrupts.
inline void irq_flags(Thread& t, u32 w) {
    if ((w >> 18) & 1) {
        t.ie = true;
        t.irq_poll = 63;  // check pending events right away
    }
    if ((w >> 19) & 1) t.ie = false;
}

}  // namespace spu
