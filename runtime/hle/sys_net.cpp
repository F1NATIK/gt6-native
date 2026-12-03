// sys_net sockets, emulated in-process as a PS3 with its network cable unplugged: sockets can
// be created, bound and configured, datagrams to 127.0.0.1 reach the bound socket (games use
// loopback for internal wake-ups), and everything else fails like an unreachable network.
// Nothing touches the host network stack.
#include <windows.h>

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"

namespace {

enum : s32 {
    E_BADF = 9, E_INVAL = 22, E_WOULDBLOCK = 35, E_NOTSOCK = 38, E_AFNOSUPPORT = 47, E_ADDRINUSE = 48,
    E_NETUNREACH = 51, E_CONNABORTED = 53, E_NOTCONN = 57, E_TIMEDOUT = 60, E_HOSTUNREACH = 65,
};
const u32 LOOPBACK = 0x7F000001;

struct Datagram {
    u32 addr;
    u16 port;
    std::vector<u8> data;
};
struct Socket {
    s32 type = 2;  // SOCK_STREAM 1, SOCK_DGRAM 2
    u32 addr = 0;
    u16 port = 0;  // bound port (0 = unbound)
    bool nbio = false, aborted = false;
    std::deque<Datagram> rx;
    std::condition_variable cv;
};

std::mutex g_mtx;
std::map<s32, Socket*> g_socks;
s32 g_next_sock = 0;
u16 g_next_port = 49152;
std::map<u32, u32> g_errno_slot;  // guest thread -> errno word (h_errno follows it)
u32 g_errno_pool, g_errno_used;

u32 errno_addr() {
    std::lock_guard<std::mutex> lk(g_mtx);
    u32 tid = ppu_current() ? ppu_current()->id : 0;
    auto it = g_errno_slot.find(tid);
    if (it != g_errno_slot.end()) return it->second;
    if (!g_errno_pool) g_errno_pool = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    u32 a = g_errno_pool + g_errno_used;
    g_errno_used = (g_errno_used + 8) % 0x10000;
    vm_w64(a, 0);
    g_errno_slot[tid] = a;
    return a;
}

// Fail with errno set, the way the BSD-style calls report errors.
void fail(PPUContext& c, s32 err) {
    vm_w32(errno_addr(), (u32)err);
    c.r[3] = (u64)(s64)-1;
}

Socket* sock(s32 s) {
    auto it = g_socks.find(s);
    return it == g_socks.end() ? nullptr : it->second;
}

// sockaddr_in: {u8 len, u8 family, u16 port, u32 addr, zero[8]}
void read_addr(u32 p, u32* addr, u16* port) {
    *port = vm_r16(p + 2);
    *addr = vm_r32(p + 4);
}
void write_addr(u32 p, u32 len_ptr, u32 addr, u16 port) {
    if (!p) return;
    memset(vm_ptr(p), 0, 16);
    vm_w8(p, 16);
    vm_w8(p + 1, 2);  // AF_INET
    vm_w16(p + 2, port);
    vm_w32(p + 4, addr);
    if (len_ptr) vm_w32(len_ptr, 16);
}

void sleep_ms(s64 ms) {
    WaitMark wm("network wait ", 0);
    if (ms < 0) {
        for (;;) Sleep(1000);  // nothing will ever arrive
    }
    Sleep((DWORD)ms);
}

bool parse_ipv4(const std::string& s, u32* out) {
    u32 parts[4], n = 0;
    size_t i = 0;
    while (n < 4) {
        if (i >= s.size() || s[i] < '0' || s[i] > '9') return false;
        u32 v = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') v = v * 10 + (s[i++] - '0');
        if (v > 255) return false;
        parts[n++] = v;
        if (n < 4) {
            if (i >= s.size() || s[i] != '.') return false;
            i++;
        }
    }
    if (i != s.size()) return false;
    *out = parts[0] << 24 | parts[1] << 16 | parts[2] << 8 | parts[3];
    return true;
}

// recvfrom/recv core: returns bytes or -errno.
s64 receive(s32 s, u32 buf, u32 len, u32 flags, u32 from, u32 fromlen) {
    std::unique_lock<std::mutex> lk(g_mtx);
    Socket* k = sock(s);
    if (!k) return -E_BADF;
    bool dontwait = (flags & 0x80) != 0;  // MSG_DONTWAIT
    if (k->rx.empty()) {
        if (k->nbio || dontwait) return -E_WOULDBLOCK;
        WaitMark wm("socket recv ", (u32)s);
        k->cv.wait(lk, [&] { return !k->rx.empty() || k->aborted || !sock(s); });
        if (!sock(s) || k->aborted) return -E_CONNABORTED;
    }
    Datagram d = k->rx.front();
    k->rx.pop_front();
    u32 n = std::min<u32>(len, (u32)d.data.size());
    if (n) memcpy(vm_ptr(buf), d.data.data(), n);
    write_addr(from, fromlen, d.addr, d.port);
    return n;
}

// sendto core: returns bytes or -errno.
s64 transmit(s32 s, u32 buf, u32 len, u32 to) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock(s);
    if (!k) return -E_BADF;
    if (!to) return k->type == 1 ? -E_NOTCONN : -E_INVAL;
    u32 addr;
    u16 port;
    read_addr(to, &addr, &port);
    if (addr != LOOPBACK) return -E_NETUNREACH;
    if (!k->port) {
        k->port = g_next_port++;
        k->addr = LOOPBACK;
    }
    for (auto& kv : g_socks)
        if (kv.second->port == port && kv.second->type == 2) {
            Datagram d{LOOPBACK, k->port, std::vector<u8>(vm_ptr(buf), vm_ptr(buf) + len)};
            kv.second->rx.push_back(std::move(d));
            kv.second->cv.notify_all();
            return len;
        }
    return len;  // nobody listening: the datagram is lost, as UDP allows
}

}  // namespace

HLE(sys_net, _sys_net_errno_loc) { RET(errno_addr()); }
HLE(sys_net, _sys_net_h_errno_loc) { RET(errno_addr() + 4); }

HLE(sys_net, socket) {
    s32 family = (s32)ARG32(0), type = (s32)ARG32(1);
    if (family != 2) return fail(c, E_AFNOSUPPORT);
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = new Socket();
    k->type = type;
    s32 s = g_next_sock++;
    g_socks[s] = k;
    LOGI("socket(%d, %d) -> %d (offline)", family, type, s);
    RET(s);
}
HLE(sys_net, socketclose) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    k->aborted = true;
    k->cv.notify_all();
    g_socks.erase((s32)ARG32(0));  // (leaked on purpose: a blocked receiver may still hold it)
    RET(0);
}
HLE(sys_net, sys_net_abort_socket) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    k->aborted = true;
    k->cv.notify_all();
    RET(0);
}
HLE(sys_net, shutdown) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!sock((s32)ARG32(0))) return fail(c, E_BADF);
    RET(0);
}
HLE(sys_net, bind) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    u32 addr;
    u16 port;
    read_addr(ARG32(1), &addr, &port);
    if (port)
        for (auto& kv : g_socks)
            if (kv.second != k && kv.second->port == port && kv.second->type == k->type) return fail(c, E_ADDRINUSE);
    k->addr = addr;
    k->port = port ? port : g_next_port++;
    RET(0);
}
HLE(sys_net, getsockname) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    write_addr(ARG32(1), ARG32(2), k->addr, k->port);
    RET(0);
}
HLE(sys_net, getpeername) { fail(c, E_NOTCONN); }
HLE(sys_net, setsockopt) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    if (ARG32(1) == 0xFFFF && ARG32(2) == 0x1100 && ARG32(3)) k->nbio = vm_r32(ARG32(3)) != 0;  // SO_NBIO
    RET(0);
}
HLE(sys_net, getsockopt) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    if (ARG32(3)) vm_w32(ARG32(3), ARG32(2) == 0x1100 ? (u32)k->nbio : 0);
    if (ARG32(4)) vm_w32(ARG32(4), 4);
    RET(0);
}
HLE(sys_net, connect) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!sock((s32)ARG32(0))) return fail(c, E_BADF);
    fail(c, E_NETUNREACH);
}
HLE(sys_net, listen) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (!sock((s32)ARG32(0))) return fail(c, E_BADF);
    RET(0);
}
HLE(sys_net, accept) {
    s32 s = (s32)ARG32(0);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        Socket* k = sock(s);
        if (!k) return fail(c, E_BADF);
        if (k->nbio) return fail(c, E_WOULDBLOCK);
    }
    sleep_ms(-1);  // no peer can ever connect
}
HLE(sys_net, sendto) {
    s64 r = transmit((s32)ARG32(0), ARG32(1), ARG32(2), ARG32(4));
    if (r < 0) return fail(c, (s32)-r);
    RET((u32)r);
}
HLE(sys_net, send) {
    s64 r = transmit((s32)ARG32(0), ARG32(1), ARG32(2), 0);
    if (r < 0) return fail(c, (s32)-r);
    RET((u32)r);
}
HLE(sys_net, sendmsg) { fail(c, E_NETUNREACH); }
HLE(sys_net, recvfrom) {
    s64 r = receive((s32)ARG32(0), ARG32(1), ARG32(2), ARG32(3), ARG32(4), ARG32(5));
    if (r < 0) return fail(c, (s32)-r);
    RET((u32)r);
}
HLE(sys_net, recv) {
    s64 r = receive((s32)ARG32(0), ARG32(1), ARG32(2), ARG32(3), 0, 0);
    if (r < 0) return fail(c, (s32)-r);
    RET((u32)r);
}
HLE(sys_net, recvmsg) { fail(c, E_WOULDBLOCK); }

// socketselect(nfds, readfds, writefds, exceptfds, timeval*): sockets are writable, never readable
// unless a loopback datagram is queued.
HLE(sys_net, socketselect) {
    s32 nfds = (s32)ARG32(0);
    u32 rd = ARG32(1), wr = ARG32(2), ex = ARG32(3), tv = ARG32(4);
    s64 timeout_ms = tv ? (s64)vm_r64(tv) * 1000 + (s64)vm_r64(tv + 8) / 1000 : -1;
    for (;;) {
        s32 ready = 0;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            for (s32 fd = 0; fd < nfds && fd < 1024; fd++) {
                u32 word = 4 * (fd >> 5), bit = 1u << (fd & 31);
                Socket* k = sock(fd);
                if (rd && (vm_r32(rd + word) & bit)) {
                    if (k && !k->rx.empty()) ready++;
                    else vm_w32(rd + word, vm_r32(rd + word) & ~bit);
                }
                if (wr && (vm_r32(wr + word) & bit)) {
                    if (k) ready++;
                    else vm_w32(wr + word, vm_r32(wr + word) & ~bit);
                }
                if (ex && (vm_r32(ex + word) & bit)) vm_w32(ex + word, vm_r32(ex + word) & ~bit);
            }
        }
        if (ready || timeout_ms == 0) RET(ready);
        s64 step = timeout_ms < 0 ? 10 : std::min<s64>(timeout_ms, 10);
        Sleep((DWORD)step);
        if (timeout_ms > 0 && (timeout_ms -= step) <= 0) timeout_ms = 0;
    }
}
// socketpoll(pollfd*, nfds, timeout ms): pollfd {s32 fd, s16 events, s16 revents}
HLE(sys_net, socketpoll) {
    u32 fds = ARG32(0), n = ARG32(1);
    s64 timeout_ms = (s32)ARG32(2);
    for (;;) {
        s32 ready = 0;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            for (u32 i = 0; i < n; i++) {
                u32 p = fds + 8 * i;
                Socket* k = sock((s32)vm_r32(p));
                u16 ev = vm_r16(p + 4), rev = 0;
                if (!k) rev = 0x20;  // POLLNVAL
                else {
                    if ((ev & 0x0001) && !k->rx.empty()) rev |= 0x0001;  // POLLIN
                    if (ev & 0x0004) rev |= 0x0004;                      // POLLOUT
                }
                vm_w16(p + 6, rev);
                if (rev) ready++;
            }
        }
        if (ready || timeout_ms == 0) RET(ready);
        s64 step = timeout_ms < 0 ? 10 : std::min<s64>(timeout_ms, 10);
        Sleep((DWORD)step);
        if (timeout_ms > 0 && (timeout_ms -= step) <= 0) timeout_ms = 0;
    }
}

HLE(sys_net, gethostbyname) {
    vm_w32(errno_addr() + 4, 1);  // h_errno = HOST_NOT_FOUND
    RET(0);
}
HLE(sys_net, gethostbyaddr) {
    vm_w32(errno_addr() + 4, 1);
    RET(0);
}
HLE(sys_net, sys_net_free_thread_context) { RET(0); }

// ---- address conversions ---------------------------------------------------------------------
HLE(sys_net, inet_pton) {
    u32 v;
    if (ARG32(0) != 2) return fail(c, E_AFNOSUPPORT);
    if (!parse_ipv4(vm_str(ARG32(1), 64), &v)) RET(0);
    vm_w32(ARG32(2), v);
    RET(1);
}
HLE(sys_net, inet_aton) {
    u32 v;
    if (!parse_ipv4(vm_str(ARG32(0), 64), &v)) RET(0);
    if (ARG32(1)) vm_w32(ARG32(1), v);
    RET(1);
}
HLE(sys_net, inet_addr) {
    u32 v;
    RET(parse_ipv4(vm_str(ARG32(0), 64), &v) ? v : 0xFFFFFFFF);  // INADDR_NONE
}
HLE(sys_net, inet_network) {
    u32 v;
    RET(parse_ipv4(vm_str(ARG32(0), 64), &v) ? v : 0xFFFFFFFF);
}
static u32 g_ntoa_buf;
HLE(sys_net, inet_ntoa) {
    if (!g_ntoa_buf) g_ntoa_buf = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    u32 v = ARG32(0);
    char s[16];
    snprintf(s, sizeof(s), "%u.%u.%u.%u", v >> 24, (v >> 16) & 255, (v >> 8) & 255, v & 255);
    vm_wstr(g_ntoa_buf, s, 16);
    RET(g_ntoa_buf);
}
HLE(sys_net, inet_ntop) {
    if (ARG32(0) != 2) return fail(c, E_AFNOSUPPORT);
    u32 v = vm_r32(ARG32(1));
    char s[16];
    snprintf(s, sizeof(s), "%u.%u.%u.%u", v >> 24, (v >> 16) & 255, (v >> 8) & 255, v & 255);
    if (ARG32(3) < strlen(s) + 1) return fail(c, 28 /*ENOSPC*/);
    vm_wstr(ARG32(2), s, ARG32(3));
    RET(ARG32(2));
}
