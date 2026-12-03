// printf-style formatting of guest arguments (PPU varargs live in GPRs, then in the
// caller's parameter save area at 48(r1) + 8*n).
#pragma once
#include "core/common.h"

struct GuestArgs {
    PPUContext* c = nullptr;
    int next_gpr = 0;   // next GPR index (3..10) for register args
    u32 mem = 0;        // va_list pointer, or stack parameter area once registers run out
    bool from_list = false;

    u64 next() {
        if (from_list) {
            u64 v = vm_r64(mem);
            mem += 8;
            return v;
        }
        if (next_gpr <= 10) return c->r[next_gpr++];
        u64 v = vm_r64(mem);
        mem += 8;
        return v;
    }
    // Arguments start at register `first_gpr`; overflow lives at 48 + 8*(index) above r1.
    static GuestArgs regs(PPUContext& c, int first_gpr) {
        GuestArgs a;
        a.c = &c;
        a.next_gpr = first_gpr;
        a.mem = (u32)c.r[1] + 48 + 8 * 8;
        return a;
    }
    static GuestArgs va(u32 va_list_ptr) {
        GuestArgs a;
        a.from_list = true;
        a.mem = va_list_ptr;
        return a;
    }
};

std::string guest_format(const char* fmt, GuestArgs& args);
