// sys_fs library (cellFs*): file access through the VFS, plus asynchronous reads.
#include <deque>
#include <thread>

#include "core/hle.h"
#include "core/ppu_thread.h"
#include "core/settings.h"
#include "lv2/syscalls.h"
#include "lv2/vfs.h"
#include "lv2/npdrm.h"

static void put64(u32 a, u64 v) {
    if (a) vm_w64(a, v);
}

HLE(sys_fs, cellFsOpen) {
    std::string p = vm_str(ARG32(0));
    u32 fd = 0;
    s32 r = vfs::open(p, ARG32(1), &fd);
    std::string bt;
    if (ARG32(1) & vfs::O_CREAT) {  // where writes come from (guest back chain)
        u32 sp = (u32)c.r[1];
        for (int i = 0; i < 6 && sp >= 0xD0000000 && sp < 0xE0000000; i++) {
            u32 next = (u32)vm_r64(sp);
            if (next <= sp || next >= 0xE0000000) break;
            char b[16];
            snprintf(b, sizeof(b), " %08x", (u32)vm_r64(next + 16));
            bt += b;
            sp = next;
        }
    }
    LOGI("cellFsOpen(%s, 0x%x) -> %d (%x) lr=%08x%s", p.c_str(), ARG32(1), fd, r, (u32)c.lr, bt.c_str());
    // DLC data: arg = {u64 2}, size 8 asks for EDATA, {0x180, 0x10} for SDATA. Serve the decrypted contents;
    // a plain (already decrypted) file is served as it is.
    if (!r && ARG32(3) && ARG(4) == 8) {
        u64 kind = vm_r64(ARG32(3));
        if (kind == 2 || kind == 0x18000000010ull) {
            vfs::Stat st;
            vfs::fstat(fd, &st);
            std::vector<u8> raw(st.size), plain;
            u64 got = 0;
            if (st.size) vfs::pread(fd, raw.data(), st.size, 0, &got);
            raw.resize(got);
            npdrm::Info info = npdrm::inspect(raw);
            if (info.npd) {
                std::string err;
                if (npdrm::decrypt(raw, plain, &err)) {
                    LOGI("cellFsOpen(%s): DLC %s, %zu bytes decrypted", p.c_str(), info.content_id.c_str(), plain.size());
                    vfs::set_contents(fd, std::move(plain));
                } else {
                    LOGW("DLC %s (%s) can't be read: %s", info.content_id.c_str(), p.c_str(), err.c_str());
                    vfs::close(fd);
                    RET(npdrm::CELL_EFSSPECIFIC);
                }
            }
        }
    }
    if (!r) vm_w32(ARG32(2), fd);
    RET(r);
}
HLE(sys_fs, cellFsRead) {
    u64 n = 0;
    s32 r = vfs::read(ARG32(0), vm_ptr(ARG32(1)), ARG(2), &n);
    put64(ARG32(3), n);
    RET(r);
}
HLE(sys_fs, cellFsWrite) {
    u64 n = 0;
    s32 r = vfs::write(ARG32(0), vm_ptr(ARG32(1)), ARG(2), &n);
    put64(ARG32(3), n);
    RET(r);
}
HLE(sys_fs, cellFsClose) { RET(vfs::close(ARG32(0))); }
HLE(sys_fs, cellFsLseek) {
    u64 pos = 0;
    s32 r = vfs::lseek(ARG32(0), (s64)ARG(1), ARG32(2), &pos);
    put64(ARG32(3), pos);
    RET(r);
}
HLE(sys_fs, cellFsReadWithOffset) {
    u64 n = 0;
    s32 r = vfs::pread(ARG32(0), vm_ptr(ARG32(2)), ARG(3), ARG(1), &n);
    put64(ARG32(4), n);
    RET(r);
}
HLE(sys_fs, cellFsWriteWithOffset) {
    u64 pos = 0, n = 0;
    s32 r = vfs::lseek(ARG32(0), (s64)ARG(1), 0, &pos);
    if (!r) r = vfs::write(ARG32(0), vm_ptr(ARG32(2)), ARG(3), &n);
    put64(ARG32(4), n);
    RET(r);
}
HLE(sys_fs, cellFsFstat) {
    vfs::Stat st;
    s32 r = vfs::fstat(ARG32(0), &st);
    if (!r) write_fs_stat(ARG32(1), st);
    RET(r);
}
HLE(sys_fs, cellFsStat) {
    std::string p = vm_str(ARG32(0));
    vfs::Stat st;
    s32 r = vfs::stat(p, &st);
    LOGT("cellFsStat(%s) -> %x", p.c_str(), r);
    if (!r) write_fs_stat(ARG32(1), st);
    RET(r);
}
HLE(sys_fs, cellFsOpendir) {
    u32 fd = 0;
    s32 r = vfs::opendir(vm_str(ARG32(0)), &fd);
    if (!r) vm_w32(ARG32(1), fd);
    RET(r);
}
HLE(sys_fs, cellFsReaddir) {
    std::string name;
    bool dir = false, end = false;
    s32 r = vfs::readdir(ARG32(0), &name, &dir, &end);
    u32 de = ARG32(1);
    if (!r && !end) {
        vm_w8(de, dir ? 1 : 2);
        vm_w8(de + 1, (u8)std::min<size_t>(name.size(), 255));
        vm_wstr(de + 2, name, 256);
        put64(ARG32(2), 258);
    } else {
        put64(ARG32(2), 0);
    }
    RET(r);
}
HLE(sys_fs, cellFsClosedir) { RET(vfs::closedir(ARG32(0))); }
HLE(sys_fs, cellFsGetDirectoryEntries) {
    // (fd, CellFsDirectoryEntry* entries, u32 size, u32* count): entry = CellFsStat (52) + pad + dirent (258)
    u32 fd = ARG32(0), out = ARG32(1), size = ARG32(2);
    const u32 ent = 312;  // CellFsStat (52) + CellFsDirent (258), padded to 4
    u32 n = 0;
    while ((n + 1) * ent <= size) {
        std::string name;
        bool dir = false, end = false;
        if (vfs::readdir(fd, &name, &dir, &end) || end) break;
        u32 e = out + n * ent;
        vfs::Stat st;
        st.is_dir = dir;
        write_fs_stat(e, st);
        u32 de = e + 52;
        vm_w8(de, dir ? 1 : 2);
        vm_w8(de + 1, (u8)std::min<size_t>(name.size(), 255));
        vm_wstr(de + 2, name, 256);
        n++;
    }
    vm_w32(ARG32(3), n);
    RET(0);
}
HLE(sys_fs, cellFsMkdir) { RET(vfs::mkdir(vm_str(ARG32(0)))); }
HLE(sys_fs, cellFsRename) { RET(vfs::rename(vm_str(ARG32(0)), vm_str(ARG32(1)))); }
HLE(sys_fs, cellFsRmdir) { RET(vfs::rmdir(vm_str(ARG32(0)))); }
HLE(sys_fs, cellFsUnlink) {
    std::string p = vm_str(ARG32(0));
    s32 r = vfs::unlink(p);
    LOGT("cellFsUnlink(%s) -> %x", p.c_str(), r);
    RET(r);
}
HLE(sys_fs, cellFsFtruncate) { RET(vfs::ftruncate(ARG32(0), ARG(1))); }
HLE(sys_fs, cellFsTruncate) { RET(vfs::truncate(vm_str(ARG32(0)), ARG(1))); }
HLE(sys_fs, cellFsFsync) { RET(0); }
HLE(sys_fs, cellFsChmod) { RET(0); }
HLE(sys_fs, cellFsUtime) { RET(0); }
HLE(sys_fs, cellFsGetFreeSize) {
    vm_w32(ARG32(1), 4096);
    vm_w64(ARG32(2), (40ull << 30) / 4096);
    RET(0);
}
HLE(sys_fs, cellFsFGetBlockSize) {
    put64(ARG32(1), 4096);
    put64(ARG32(2), 4096);
    RET(0);
}
HLE(sys_fs, cellFsGetBlockSize) {
    put64(ARG32(1), 4096);
    put64(ARG32(2), 4096);
    RET(0);
}
HLE(sys_fs, cellFsAllocateFileAreaWithoutZeroFill) { RET(vfs::truncate(vm_str(ARG32(0)), ARG(1))); }
HLE(sys_fs, cellFsChangeFileSizeWithoutAllocation) { RET(vfs::truncate(vm_str(ARG32(0)), ARG(1))); }
HLE(sys_fs, cellFsSetIoBuffer) { RET(0); }
HLE(sys_fs, cellFsSetIoBufferFromDefaultContainer) { RET(0); }
HLE(sys_fs, cellFsSetDefaultContainer) { RET(0); }
HLE(sys_fs, cellFsSetDiscReadRetrySetting) { RET(0); }
HLE(sys_fs, cellFsSdataOpen) {
    std::string p = vm_str(ARG32(0));
    u32 fd = 0;
    s32 r = vfs::open(p, ARG32(1), &fd);
    LOGW("cellFsSdataOpen(%s) -> %x (SDATA decryption not supported)", p.c_str(), r);
    if (!r) vm_w32(ARG32(2), fd);
    RET(r);
}

// ---- asynchronous I/O: CellFsAio {u32 fd; pad; u64 offset; u32 buf; pad; u64 size; u64 user_data} --------------
namespace {
struct AioReq {
    u32 aio, func, id;
    bool write;
};
std::mutex g_aio_mtx;
std::condition_variable g_aio_cv;
std::deque<AioReq> g_aio_q;
std::atomic<u32> g_aio_id{1};
CallbackThread* g_aio_cb;
bool g_aio_started;

void aio_worker() {
    for (;;) {
        AioReq r;
        {
            std::unique_lock<std::mutex> lk(g_aio_mtx);
            g_aio_cv.wait(lk, [] { return !g_aio_q.empty(); });
            r = g_aio_q.front();
            g_aio_q.pop_front();
        }
        u32 fd = vm_r32(r.aio), buf = vm_r32(r.aio + 16);
        u64 off = vm_r64(r.aio + 8), size = vm_r64(r.aio + 24), done = 0;
        s32 err;
        if (r.write) {
            u64 pos;
            err = vfs::lseek(fd, (s64)off, 0, &pos);
            if (!err) err = vfs::write(fd, vm_ptr(buf), size, &done);
        } else {
            err = vfs::pread(fd, vm_ptr(buf), size, off, &done);
        }
        if (r.func) callback_thread_post(g_aio_cb, r.func, {r.aio, (u64)(s64)err, r.id, done});
    }
}
s32 aio_submit(u32 aio, u32 idp, u32 func, bool write) {
    {
        std::lock_guard<std::mutex> lk(g_aio_mtx);
        if (!g_aio_started) {
            g_aio_started = true;
            g_aio_cb = callback_thread_create("_fs_aio_callback", 1000);
            std::thread(aio_worker).detach();
        }
        u32 id = g_aio_id++;
        vm_w32(idp, id);
        g_aio_q.push_back({aio, func, id, write});
    }
    g_aio_cv.notify_one();
    return 0;
}
}  // namespace

HLE(sys_fs, cellFsAioInit) { RET(0); }
HLE(sys_fs, cellFsAioFinish) { RET(0); }
HLE(sys_fs, cellFsAioRead) { RET(aio_submit(ARG32(0), ARG32(1), ARG32(2), false)); }
HLE(sys_fs, cellFsAioWrite) { RET(aio_submit(ARG32(0), ARG32(1), ARG32(2), true)); }
HLE(sys_fs, cellFsAioCancel) { RET(0x8001002B); }

// ---- networking: the console is offline -----------------------------------------------------------
HLE_STUB(sys_net, sys_net_initialize_network_ex)
HLE_STUB(sys_net, sys_net_finalize_network)
HLE_STUB(cellNetCtl, cellNetCtlInit)
HLE_STUB(cellNetCtl, cellNetCtlTerm)
HLE(cellNetCtl, cellNetCtlAddHandler) {
    if (g_settings.local_server && ARG32(2)) vm_w32(ARG32(2), 1);  // handler id
    RET(0);
}
HLE_STUB(cellNetCtl, cellNetCtlDelHandler)
HLE(cellNetCtl, cellNetCtlGetState) {
    vm_w32(ARG32(0), g_settings.local_server ? 3 : 0);  // CELL_NET_CTL_STATE_IPObtained, CELL_NET_CTL_STATE_Disconnected
    RET(0);
}
// local_server: a wired connection whose only address is 127.0.0.1. CellNetCtlInfo is a union, so every value is at +0.
HLE(cellNetCtl, cellNetCtlGetInfo) {
    if (!g_settings.local_server) RET(0x80130106);  // CELL_NET_CTL_ERROR_NOT_CONNECTED
    const u32 out = ARG32(1);
    memset(vm_ptr(out), 0, 256);
    switch ((s32)ARG32(0)) {
        case 2: memcpy(vm_ptr(out), "\x02\x47\x54\x36\x00\x01", 6); break;  // ETHER_ADDR: a made-up, locally administered one
        case 3: vm_w32(out, 1500); break;                  // MTU
        case 4: vm_w32(out, 1); break;                     // LINK: connected
        case 5: vm_w32(out, 4); break;                     // LINK_TYPE: 100BASE-TX full duplex
        case 13: vm_w32(out, 2); break;                    // IP_CONFIG: static
        case 16: case 18: case 19: case 20: vm_wstr(out, "127.0.0.1", 16); break;  // IP_ADDRESS, DEFAULT_ROUTE, both DNS
        case 17: vm_wstr(out, "255.0.0.0", 16); break;     // NETMASK
        default: break;                                    // DEVICE 1 (wired), proxy 21, UPnP 24 and the rest: 0
    }
    RET(0);
}
HLE(cellNetCtl, cellNetCtlGetNatInfo) {
    if (!g_settings.local_server) RET(0x80130106);
    // CellNetCtlNatInfo {u32 size, s32 upnp_status, s32 stun_status, s32 nat_type, u32 mapped_addr}: no UPnP, STUN fine, NAT type 2
    const u32 out = ARG32(0);
    vm_w32(out + 4, 1);
    vm_w32(out + 8, 2);
    vm_w32(out + 12, 2);
    vm_w32(out + 16, 0x7F000001);
    RET(0);
}

// "Connect to the network" dialog: with no connection it closes at once, as if cancelled.
void sysutil_post_event(u64 status, u64 param);  // cellSysutil.cpp
HLE(cellNetCtl, cellNetCtlNetStartDialogLoadAsync) {
    sysutil_post_event(0x0801, 0);  // CELL_SYSUTIL_NET_CTL_NETSTART_LOADED
    sysutil_post_event(0x0802, 0);  // CELL_SYSUTIL_NET_CTL_NETSTART_FINISHED
    RET(0);
}
HLE(cellNetCtl, cellNetCtlNetStartDialogUnloadAsync) {
    // CellNetCtlNetStartDialogResult {u32 size, s32 result}
    if (ARG32(0)) vm_w32(ARG32(0) + 4, g_settings.local_server ? 0 : 0x80130190);  // CELL_NET_CTL_ERROR_DIALOG_CANCELED
    sysutil_post_event(0x0803, 0);                   // CELL_SYSUTIL_NET_CTL_NETSTART_UNLOADED
    RET(0);
}
HLE(cellNetCtl, cellNetCtlNetStartDialogAbortAsync) { RET(0); }
