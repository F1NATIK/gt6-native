// sys_net sockets, emulated in-process as a PS3 with its network cable unplugged: sockets can
// be created, bound and configured, datagrams to 127.0.0.1 reach the bound socket (games use
// loopback for internal wake-ups), and everything else fails like an unreachable network.
// Nothing touches the host network stack, unless the local_server setting is on: then TCP sockets
// become real ones, and connect only ever reaches 127.0.0.1 (see core/settings.h).
#include <winsock2.h>
#include <windows.h>

#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/settings.h"

namespace {

enum : s32 {
    E_BADF = 9, E_INVAL = 22, E_PIPE = 32, E_WOULDBLOCK = 35, E_INPROGRESS = 36, E_ALREADY = 37, E_NOTSOCK = 38,
    E_AFNOSUPPORT = 47, E_ADDRINUSE = 48, E_NETUNREACH = 51, E_CONNABORTED = 53, E_CONNRESET = 54, E_ISCONN = 56,
    E_NOTCONN = 57, E_SHUTDOWN = 58, E_TIMEDOUT = 60, E_CONNREFUSED = 61, E_HOSTUNREACH = 65,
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
    SOCKET host = INVALID_SOCKET;  // local_server only: the real socket behind a TCP socket, always non-blocking
    s64 rcv_us = 0, snd_us = 0;    // SO_RCVTIMEO, SO_SNDTIMEO
    s32 so_error = 0;              // a failed connect, for SO_ERROR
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

// ---- local_server: real TCP, to 127.0.0.1 only --------------------------------------------------
s32 ps3_errno(int wsa) {
    switch (wsa) {
        case WSAEWOULDBLOCK: return E_WOULDBLOCK;
        case WSAEINPROGRESS: return E_INPROGRESS;
        case WSAEALREADY: return E_ALREADY;
        case WSAEISCONN: return E_ISCONN;
        case WSAENOTCONN: return E_NOTCONN;
        case WSAECONNREFUSED: return E_CONNREFUSED;
        case WSAECONNRESET: return E_CONNRESET;
        case WSAECONNABORTED: return E_CONNABORTED;
        case WSAETIMEDOUT: return E_TIMEDOUT;
        case WSAESHUTDOWN: return E_PIPE;
        case WSAENETUNREACH: return E_NETUNREACH;
        case WSAEHOSTUNREACH: return E_HOSTUNREACH;
        case WSAEADDRINUSE: return E_ADDRINUSE;
        case WSAENOTSOCK: return E_BADF;
        default: return E_INVAL;
    }
}

// Is the real socket ready? (A failed connect shows up in Winsock's except set, on a PS3 as writable.)
bool host_ready(Socket* k, bool write, DWORD ms) {
    fd_set set, ex;
    FD_ZERO(&set);
    FD_ZERO(&ex);
    FD_SET(k->host, &set);
    FD_SET(k->host, &ex);
    timeval tv{(long)(ms / 1000), (long)(ms % 1000) * 1000};
    int r = select(0, write ? nullptr : &set, write ? &set : nullptr, &ex, &tv);
    if (r < 0) return true;  // closed under us: let the call itself report it
    if (FD_ISSET(k->host, &ex)) {
        int e = 0, n = sizeof(e);
        getsockopt(k->host, SOL_SOCKET, SO_ERROR, (char*)&e, &n);
        k->so_error = ps3_errno(e);
        return true;
    }
    return r > 0;
}

s64 stream_connect(Socket* k, u32 addr, u16 port) {
    LOGI("local server: connect to %u.%u.%u.%u:%u%s", addr >> 24, (addr >> 16) & 255, (addr >> 8) & 255, addr & 255, port,
         addr == LOOPBACK ? "" : " refused, only 127.0.0.1 is allowed");
    if (addr != LOOPBACK) return -E_NETUNREACH;
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (::connect(k->host, (sockaddr*)&to, sizeof(to)) == 0) return 0;
    int e = WSAGetLastError();
    if (e != WSAEWOULDBLOCK) return -ps3_errno(e);
    if (k->nbio) return -E_INPROGRESS;
    WaitMark wm("socket connect ", 0);
    for (int i = 0; i < 500 && !k->aborted; i++)
        if (host_ready(k, true, 10)) {
            if (k->so_error) {
                s32 r = k->so_error;
                k->so_error = 0;
                return -r;
            }
            return 0;
        }
    return k->aborted ? -E_CONNABORTED : -E_TIMEDOUT;
}

s64 stream_receive(Socket* k, u32 buf, u32 len, u32 flags) {
    bool dontwait = k->nbio || (flags & 0x80), waitall = (flags & 0x40) && !dontwait;
    int host_flags = flags & 0x02 ? MSG_PEEK : 0;
    u64 start = host_time_us();
    u32 got = 0;
    for (;;) {
        if (k->aborted) return -E_CONNABORTED;
        int n = ::recv(k->host, (char*)vm_ptr(buf) + got, (int)(len - got), host_flags);
        if (n == 0) return got;
        if (n > 0) {
            got += n;
            if (!waitall || got == len) return got;
            continue;
        }
        int e = WSAGetLastError();
        if (e != WSAEWOULDBLOCK) return got ? (s64)got : -ps3_errno(e);
        if (dontwait) return -E_WOULDBLOCK;
        if (k->rcv_us && (s64)(host_time_us() - start) >= k->rcv_us) return got ? (s64)got : -E_WOULDBLOCK;
        WaitMark wm("socket recv ", 0);
        host_ready(k, false, 5);
    }
}

s64 stream_send(Socket* k, u32 buf, u32 len, u32 flags) {
    bool dontwait = k->nbio || (flags & 0x80);
    u64 start = host_time_us();
    u32 sent = 0;
    for (;;) {
        if (k->aborted) return -E_CONNABORTED;
        int n = ::send(k->host, (const char*)vm_ptr(buf) + sent, (int)(len - sent), 0);
        if (n >= 0) {
            sent += n;
            if (sent == len || dontwait) return sent;
            continue;
        }
        int e = WSAGetLastError();
        if (e != WSAEWOULDBLOCK) return sent ? (s64)sent : -ps3_errno(e);
        if (dontwait) return sent ? (s64)sent : -E_WOULDBLOCK;
        if (k->snd_us && (s64)(host_time_us() - start) >= k->snd_us) return sent ? (s64)sent : -E_WOULDBLOCK;
        WaitMark wm("socket send ", 0);
        host_ready(k, true, 5);
    }
}

// recvfrom/recv core: returns bytes or -errno.
s64 receive(s32 s, u32 buf, u32 len, u32 flags, u32 from, u32 fromlen) {
    std::unique_lock<std::mutex> lk(g_mtx);
    Socket* k = sock(s);
    if (!k) return -E_BADF;
    if (k->host != INVALID_SOCKET) {
        lk.unlock();  // (a socket is never freed: see socketclose)
        return stream_receive(k, buf, len, flags);
    }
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
s64 transmit(s32 s, u32 buf, u32 len, u32 to, u32 flags) {
    std::unique_lock<std::mutex> lk(g_mtx);
    Socket* k = sock(s);
    if (!k) return -E_BADF;
    if (k->host != INVALID_SOCKET) {
        lk.unlock();
        return stream_send(k, buf, len, flags);
    }
    if (!to) return k->type == 1 ? -E_NOTCONN : -E_INVAL;
    u32 addr;
    u16 port;
    read_addr(to, &addr, &port);
    // The game's network thread is woken by a datagram to its own socket, bound to 0.0.0.0, which means this
    // machine. Datagrams are only ever handled here, in process.
    if (g_settings.local_server && addr == 0) addr = LOOPBACK;
    if (g_settings.local_server && addr != LOOPBACK)
        LOGI("local server: datagram to %u.%u.%u.%u:%u refused, only 127.0.0.1 is allowed", addr >> 24, (addr >> 16) & 255, (addr >> 8) & 255, addr & 255, port);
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
    if (g_settings.local_server && type == 1) {
        static bool started = [] {
            WSADATA w;
            return WSAStartup(MAKEWORD(2, 2), &w) == 0;
        }();
        k->host = started ? ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) : INVALID_SOCKET;
        u_long on = 1;
        if (k->host != INVALID_SOCKET) ioctlsocket(k->host, FIONBIO, &on);
    }
    s32 s = g_next_sock++;
    g_socks[s] = k;
    LOGI("socket(%d, %d) -> %d (%s)", family, type, s, k->host != INVALID_SOCKET ? "local server" : "offline");
    RET(s);
}
HLE(sys_net, socketclose) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    k->aborted = true;
    k->cv.notify_all();
    if (k->host != INVALID_SOCKET) closesocket(k->host);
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
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    if (k->host != INVALID_SOCKET && ::shutdown(k->host, (int)ARG32(1)) != 0) return fail(c, ps3_errno(WSAGetLastError()));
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
    if (k->host != INVALID_SOCKET) {
        sockaddr_in me{};
        int n = sizeof(me);
        if (::getsockname(k->host, (sockaddr*)&me, &n) == 0 && me.sin_port) {
            write_addr(ARG32(1), ARG32(2), LOOPBACK, ntohs(me.sin_port));
            RET(0);
        }
    }
    write_addr(ARG32(1), ARG32(2), k->addr, k->port);
    RET(0);
}
HLE(sys_net, getpeername) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (k && k->host != INVALID_SOCKET) {
        sockaddr_in to{};
        int n = sizeof(to);
        if (::getpeername(k->host, (sockaddr*)&to, &n) == 0) {
            write_addr(ARG32(1), ARG32(2), LOOPBACK, ntohs(to.sin_port));
            RET(0);
        }
    }
    fail(c, E_NOTCONN);
}
HLE(sys_net, setsockopt) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    if (ARG32(1) == 0xFFFF && ARG32(2) == 0x1100 && ARG32(3)) k->nbio = vm_r32(ARG32(3)) != 0;  // SO_NBIO
    if (k->host != INVALID_SOCKET && ARG32(3)) {
        if (ARG32(1) == 0xFFFF && (ARG32(2) == 0x1005 || ARG32(2) == 0x1006)) {  // SO_SNDTIMEO, SO_RCVTIMEO: {s64 sec, s64 usec}
            s64 us = (s64)vm_r64(ARG32(3)) * 1000000 + (s64)vm_r64(ARG32(3) + 8);
            (ARG32(2) == 0x1005 ? k->snd_us : k->rcv_us) = us;
        } else if (ARG32(1) == 6 && ARG32(2) == 1) {  // TCP_NODELAY
            BOOL v = vm_r32(ARG32(3)) != 0;
            ::setsockopt(k->host, IPPROTO_TCP, TCP_NODELAY, (const char*)&v, sizeof(v));
        }
    }
    RET(0);
}
HLE(sys_net, getsockopt) {
    std::lock_guard<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    if (k->host != INVALID_SOCKET && ARG32(1) == 0xFFFF && ARG32(2) == 0x1007 && ARG32(3)) {  // SO_ERROR
        vm_w32(ARG32(3), (u32)k->so_error);
        k->so_error = 0;
        if (ARG32(4)) vm_w32(ARG32(4), 4);
        RET(0);
    }
    if (ARG32(3)) vm_w32(ARG32(3), ARG32(2) == 0x1100 ? (u32)k->nbio : 0);
    if (ARG32(4)) vm_w32(ARG32(4), 4);
    RET(0);
}
HLE(sys_net, connect) {
    std::unique_lock<std::mutex> lk(g_mtx);
    Socket* k = sock((s32)ARG32(0));
    if (!k) return fail(c, E_BADF);
    if (k->host != INVALID_SOCKET) {
        lk.unlock();
        u32 addr;
        u16 port;
        read_addr(ARG32(1), &addr, &port);
        s64 r = stream_connect(k, addr, port);
        if (r < 0) return fail(c, (s32)-r);
        RET(0);
    }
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
    s64 r = transmit((s32)ARG32(0), ARG32(1), ARG32(2), ARG32(4), ARG32(3));
    if (r < 0) return fail(c, (s32)-r);
    RET((u32)r);
}
HLE(sys_net, send) {
    s64 r = transmit((s32)ARG32(0), ARG32(1), ARG32(2), 0, ARG32(3));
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
    const bool local = g_settings.local_server;  // (offline, the sets stay cleared between tries, as they always did)
    const u32 words = (u32)std::min(nfds + 31, 1024) / 32;
    std::vector<u32> rd0, wr0;
    if (local)
        for (u32 i = 0; i < words; i++) {
            rd0.push_back(rd ? vm_r32(rd + i * 4) : 0);
            wr0.push_back(wr ? vm_r32(wr + i * 4) : 0);
        }
    for (;;) {
        s32 ready = 0;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            if (local)
                for (u32 i = 0; i < words; i++) {
                    if (rd) vm_w32(rd + i * 4, rd0[i]);
                    if (wr) vm_w32(wr + i * 4, wr0[i]);
                }
            for (s32 fd = 0; fd < nfds && fd < 1024; fd++) {
                u32 word = 4 * (fd >> 5), bit = 1u << (fd & 31);
                Socket* k = sock(fd);
                const bool real = k && k->host != INVALID_SOCKET;
                if (rd && (vm_r32(rd + word) & bit)) {
                    if (k && (real ? host_ready(k, false, 0) : !k->rx.empty())) ready++;
                    else vm_w32(rd + word, vm_r32(rd + word) & ~bit);
                }
                if (wr && (vm_r32(wr + word) & bit)) {
                    if (k && (!real || host_ready(k, true, 0))) ready++;
                    else vm_w32(wr + word, vm_r32(wr + word) & ~bit);
                }
                if (ex && (vm_r32(ex + word) & bit)) vm_w32(ex + word, vm_r32(ex + word) & ~bit);
            }
        }
        if (ready || timeout_ms == 0) RET(ready);
        s64 step = local ? 1 : timeout_ms < 0 ? 10 : std::min<s64>(timeout_ms, 10);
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
                else if (k->host != INVALID_SOCKET) {
                    if ((ev & 0x0001) && host_ready(k, false, 0)) rev |= 0x0001;
                    if ((ev & 0x0004) && host_ready(k, true, 0)) rev |= 0x0004;
                } else {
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
    if (g_settings.local_server) {
        std::string name = vm_str(ARG32(0), 256);
        LOGI("local server: gethostbyname(%s)", name.c_str());
        if (name == "localhost" || name == "127.0.0.1") {
            // hostent {u32 name, u32 aliases, s32 addrtype, s32 length, u32 addr_list}, then the list and the name
            static u32 he = vm::alloc(vm::MAIN, 0x10000, 0x10000);
            vm_w32(he, he + 0x30);
            vm_w32(he + 4, he + 0x28);
            vm_w32(he + 8, 2);
            vm_w32(he + 12, 4);
            vm_w32(he + 16, he + 0x20);
            vm_w32(he + 0x20, he + 0x2C);
            vm_w32(he + 0x24, 0);
            vm_w32(he + 0x28, 0);
            vm_w32(he + 0x2C, LOOPBACK);
            vm_wstr(he + 0x30, name.c_str(), 64);
            RET(he);
        }
    }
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
