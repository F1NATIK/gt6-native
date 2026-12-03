#include "hle/guest_printf.h"

std::string guest_format(const char* fmt, GuestArgs& args) {
    std::string out;
    for (const char* p = fmt; *p; p++) {
        if (*p != '%') {
            out += *p;
            continue;
        }
        const char* start = p++;
        if (*p == '%') {
            out += '%';
            continue;
        }
        std::string spec = "%";
        while (*p && strchr("-+ #0", *p)) spec += *p++;
        if (*p == '*') {
            spec += std::to_string((s32)args.next());
            p++;
        } else {
            while (*p >= '0' && *p <= '9') spec += *p++;
        }
        if (*p == '.') {
            spec += *p++;
            if (*p == '*') {
                spec += std::to_string((s32)args.next());
                p++;
            } else {
                while (*p >= '0' && *p <= '9') spec += *p++;
            }
        }
        int lng = 0;
        bool half = false, chr = false;
        while (*p && strchr("hlLqjzt", *p)) {
            if (*p == 'l' || *p == 'q' || *p == 'j' || *p == 'L') lng++;
            if (*p == 'z' || *p == 't') lng = 1;
            if (*p == 'h') {
                if (half) chr = true;
                half = true;
            }
            p++;
        }
        char conv = *p;
        if (!conv) {
            out += start;
            break;
        }
        char buf[512];
        switch (conv) {
        case 'd': case 'i': {
            s64 v = (s64)args.next();
            if (!lng) v = (s32)v;
            if (half) v = chr ? (s8)v : (s16)v;
            snprintf(buf, sizeof(buf), (spec + "lld").c_str(), (long long)v);
            out += buf;
            break;
        }
        case 'u': case 'x': case 'X': case 'o': {
            u64 v = args.next();
            if (!lng) v = (u32)v;
            if (half) v = chr ? (u8)v : (u16)v;
            snprintf(buf, sizeof(buf), (spec + "ll" + conv).c_str(), (unsigned long long)v);
            out += buf;
            break;
        }
        case 'p': {
            snprintf(buf, sizeof(buf), "0x%08x", (u32)args.next());
            out += buf;
            break;
        }
        case 'c': {
            snprintf(buf, sizeof(buf), (spec + "c").c_str(), (int)(u8)args.next());
            out += buf;
            break;
        }
        case 's': {
            u32 a = (u32)args.next();
            std::string s = a ? vm_str(a) : "(null)";
            snprintf(buf, sizeof(buf), (spec + "s").c_str(), s.c_str());
            out += buf;
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            u64 bits = args.next();
            double d;
            memcpy(&d, &bits, 8);
            snprintf(buf, sizeof(buf), (spec + conv).c_str(), d);
            out += buf;
            break;
        }
        case 'n':
            args.next();
            break;
        default:
            out.append(start, p + 1);
        }
    }
    return out;
}
