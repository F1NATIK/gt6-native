// Save data utility (cellSaveData*2): the game drives every operation through callbacks.
// The "system dialogs" are skipped: list/fixed selections take the game's preferred entry.
// Save directories live under /dev_hdd0/home/00000001/savedata/<dir>; secure files are kept
// unencrypted.
#include <algorithm>
#include <mutex>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "core/sfo.h"
#include "lv2/vfs.h"

namespace {

const char* const SAVE_ROOT = "/dev_hdd0/home/00000001/savedata/";

enum : s32 { CB_OK_LAST_NOCONFIRM = 2, CB_OK_LAST = 1, CB_OK_NEXT = 0 };
enum : u32 { OP_READ = 0, OP_WRITE = 1, OP_DELETE = 2, OP_WRITE_NOTRUNC = 3 };
enum : u32 {
    ERR_CBRESULT = 0x8002B401, ERR_ACCESS = 0x8002B402, ERR_PARAM = 0x8002B404, ERR_BROKEN = 0x8002B406,
    ERR_FAILURE = 0x8002B407, ERR_BUSY = 0x8002B408, ERR_NODATA = 0x8002B40B,
};
const u32 HDD_FREE_KB = 40u << 20;

// Guest scratch area for the structures handed to the callbacks.
enum : u32 {
    S_RESULT = 0x0000,     // CellSaveDataCBResult (20)
    S_LISTGET = 0x0040,    // CellSaveDataListGet (76)
    S_LISTSET = 0x00A0,    // CellSaveDataListSet (24) / CellSaveDataFixedSet (12)
    S_STATGET = 0x0100,    // CellSaveDataStatGet (0x6A8)
    S_STATSET = 0x0800,    // CellSaveDataStatSet (12)
    S_FILEGET = 0x0840,    // CellSaveDataFileGet (68)
    S_FILESET = 0x08A0,    // CellSaveDataFileSet (48)
    S_SIZE = 0x1000,
};
u32 g_scratch;
std::mutex g_busy;

struct Request {
    bool save = false;
    u32 set_buf = 0;  // CellSaveDataSetBuf
    u32 func_list = 0, func_fixed = 0, func_stat = 0, func_file = 0;
    u32 userdata = 0;
    u32 set_list = 0;  // CellSaveDataSetList
};

struct DirInfo {
    std::string name;
    sfo::Table sfo;
    u64 mtime = 0;
};

std::string read_file(const std::string& path) {
    u32 fd;
    std::string out;
    if (vfs::open(path, vfs::O_RDONLY, &fd)) return out;
    vfs::Stat st;
    if (!vfs::fstat(fd, &st)) {
        out.resize((size_t)st.size);
        u64 n = 0;
        vfs::read(fd, out.data(), st.size, &n);
        out.resize((size_t)n);
    }
    vfs::close(fd);
    return out;
}

bool write_file(const std::string& path, const void* data, u64 size) {
    u32 fd;
    if (vfs::open(path, vfs::O_WRONLY | vfs::O_CREAT | vfs::O_TRUNC, &fd)) return false;
    u64 n = 0;
    vfs::write(fd, data, size, &n);
    vfs::close(fd);
    return n == size;
}

std::string sfo_str(const sfo::Table& t, const char* key) {
    auto it = t.find(key);
    return it == t.end() ? std::string() : it->second.str;
}

bool load_dir(const std::string& name, DirInfo* d) {
    vfs::Stat st;
    if (vfs::stat(SAVE_ROOT + name, &st) || !st.is_dir) return false;
    d->name = name;
    d->mtime = st.mtime;
    std::string raw = read_file(SAVE_ROOT + name + "/PARAM.SFO");
    sfo::parse(std::vector<u8>(raw.begin(), raw.end()), &d->sfo);
    return true;
}

// Save directories whose names start with one of the '|'-separated prefixes.
std::vector<DirInfo> list_dirs(const std::string& prefixes) {
    std::vector<std::string> pre;
    size_t p = 0;
    while (p <= prefixes.size()) {
        size_t q = prefixes.find('|', p);
        if (q == std::string::npos) q = prefixes.size();
        if (q > p) pre.push_back(prefixes.substr(p, q - p));
        p = q + 1;
    }
    std::vector<DirInfo> out;
    u32 dfd;
    if (vfs::opendir(SAVE_ROOT, &dfd)) return out;
    for (;;) {
        std::string name;
        bool is_dir = false, end = false;
        if (vfs::readdir(dfd, &name, &is_dir, &end) || end) break;
        if (!is_dir || name == "." || name == "..") continue;
        bool match = pre.empty();
        for (auto& x : pre)
            if (name.compare(0, x.size(), x) == 0) match = true;
        DirInfo d;
        if (match && load_dir(name, &d)) out.push_back(d);
    }
    vfs::closedir(dfd);
    return out;
}

void put_dir_list(u32 list_get, const std::vector<DirInfo>& dirs, u32 set_buf) {
    u32 max = vm_r32(set_buf + 0), buf = vm_r32(set_buf + 0x24), buf_size = vm_r32(set_buf + 0x20);
    u32 n = std::min<u32>({(u32)dirs.size(), max, buf_size / 48});
    vm_w32(list_get + 0, (u32)dirs.size());
    vm_w32(list_get + 4, n);
    vm_w32(list_get + 8, buf);
    for (u32 i = 0; i < n; i++) {
        u32 e = buf + i * 48;
        memset(vm_ptr(e), 0, 48);
        vm_wstr(e, dirs[i].name, 32);
        vm_wstr(e + 0x20, sfo_str(dirs[i].sfo, "SAVEDATA_LIST_PARAM"), 8);
    }
}

s32 call(PPUContext& c, u32 func, std::initializer_list<u64> args) {
    vm_w32(g_scratch + S_RESULT + 0, 0);
    vm_w32(g_scratch + S_RESULT + 4, 0);
    vm_w32(g_scratch + S_RESULT + 8, 0);
    vm_w32(g_scratch + S_RESULT + 12, 0);
    ppu_call_opd(c, func, args);
    return (s32)vm_r32(g_scratch + S_RESULT);
}

const char* content_file_name(u32 type) {
    switch (type) {
    case 2: return "ICON0.PNG";
    case 3: return "ICON1.PAM";
    case 4: return "PIC1.PNG";
    case 5: return "SND0.AT3";
    default: return nullptr;
    }
}

// Fill CellSaveDataStatGet for `dir` (which may not exist yet).
void put_stat(const Request& rq, const std::string& dir, const DirInfo* info) {
    u32 g = g_scratch + S_STATGET;
    memset(vm_ptr(g), 0, 0x6A8);
    vm_w32(g + 0x000, HDD_FREE_KB);
    vm_w32(g + 0x004, info ? 0 : 1);  // isNewData
    if (info) {
        vm_w64(g + 0x008, info->mtime);
        vm_w64(g + 0x010, info->mtime);
        vm_w64(g + 0x018, info->mtime);
    }
    vm_wstr(g + 0x020, dir, 32);
    if (info) {
        u32 p = g + 0x040;  // CellSaveDataSystemFileParam
        vm_wstr(p + 0x000, sfo_str(info->sfo, "TITLE"), 128);
        vm_wstr(p + 0x080, sfo_str(info->sfo, "SUB_TITLE"), 128);
        vm_wstr(p + 0x100, sfo_str(info->sfo, "DETAIL"), 1024);
        auto a = info->sfo.find("ATTRIBUTE");
        vm_w32(p + 0x500, a == info->sfo.end() ? 0 : a->second.integer);
        auto pl = info->sfo.find("PARENTAL_LEVEL");
        vm_w32(p + 0x504, pl == info->sfo.end() ? 0 : pl->second.integer);
        vm_wstr(p + 0x508, sfo_str(info->sfo, "SAVEDATA_LIST_PARAM"), 8);
    }
    // files
    u32 file_max = vm_r32(rq.set_buf + 4), buf = vm_r32(rq.set_buf + 0x24), buf_size = vm_r32(rq.set_buf + 0x20);
    u32 count = 0, listed = 0;
    u64 total = 0;
    u32 dfd;
    if (info && !vfs::opendir(SAVE_ROOT + dir, &dfd)) {
        for (;;) {
            std::string name;
            bool is_dir = false, end = false;
            if (vfs::readdir(dfd, &name, &is_dir, &end) || end) break;
            if (is_dir || name == "PARAM.SFO" || name == "PARAM.PFD") continue;
            vfs::Stat st;
            vfs::stat(SAVE_ROOT + dir + "/" + name, &st);
            total += st.size;
            u32 type = name == "ICON0.PNG" ? 2 : name == "ICON1.PAM" ? 3 : name == "PIC1.PNG" ? 4 : name == "SND0.AT3" ? 5 : 0;
            if (listed < file_max && (listed + 1) * 0x38 <= buf_size) {
                u32 e = buf + listed * 0x38;
                memset(vm_ptr(e), 0, 0x38);
                vm_w32(e + 0x00, type);
                vm_w64(e + 0x08, st.size);
                vm_w64(e + 0x10, st.atime);
                vm_w64(e + 0x18, st.mtime);
                vm_w64(e + 0x20, st.ctime);
                vm_wstr(e + 0x28, name, 13);
                listed++;
            }
            count++;
        }
        vfs::closedir(dfd);
    }
    vm_w32(g + 0x650, 0);                              // bind
    vm_w32(g + 0x654, (u32)((total + 1023) / 1024));   // sizeKB
    vm_w32(g + 0x658, 35);                             // sysSizeKB
    vm_w32(g + 0x65C, count);                          // fileNum
    vm_w32(g + 0x660, listed);                         // fileListNum
    vm_w32(g + 0x664, buf);                            // fileList
}

void write_param_sfo(const std::string& dir, u32 param) {
    sfo::Table t;
    std::string raw = read_file(SAVE_ROOT + dir + "/PARAM.SFO");
    sfo::parse(std::vector<u8>(raw.begin(), raw.end()), &t);
    t["ACCOUNT_ID"] = sfo::binary(std::string(16, '\0'), 16);
    t["ATTRIBUTE"] = sfo::integer(vm_r32(param + 0x500));
    t["CATEGORY"] = sfo::string("SD", 4);
    t["DETAIL"] = sfo::string(vm_str(param + 0x100, 1024), 1024);
    if (!t.count("PARAMS")) t["PARAMS"] = sfo::binary(std::string(1024, '\0'), 1024);
    if (!t.count("PARAMS2")) t["PARAMS2"] = sfo::binary(std::string(12, '\0'), 12);
    t["PARENTAL_LEVEL"] = sfo::integer(vm_r32(param + 0x504));
    t["SAVEDATA_DIRECTORY"] = sfo::string(dir, 64);
    t["SAVEDATA_LIST_PARAM"] = sfo::string(vm_str(param + 0x508, 8), 8);
    t["SUB_TITLE"] = sfo::string(vm_str(param + 0x080, 128), 128);
    t["TITLE"] = sfo::string(vm_str(param + 0x000, 128), 128);
    std::vector<u8> out = sfo::build(t);
    write_file(SAVE_ROOT + dir + "/PARAM.SFO", out.data(), out.size());
}

void delete_dir_files(const std::string& dir) {
    u32 dfd;
    if (vfs::opendir(SAVE_ROOT + dir, &dfd)) return;
    std::vector<std::string> names;
    for (;;) {
        std::string name;
        bool is_dir = false, end = false;
        if (vfs::readdir(dfd, &name, &is_dir, &end) || end) break;
        if (!is_dir) names.push_back(name);
    }
    vfs::closedir(dfd);
    for (auto& n : names) vfs::unlink(SAVE_ROOT + dir + "/" + n);
}

// Stat and file callbacks for one directory.
s32 run_dir(PPUContext& c, const Request& rq, const std::string& dir) {
    DirInfo info;
    bool exists = load_dir(dir, &info);
    LOGI("savedata %s '%s'%s", rq.save ? "save" : "load", dir.c_str(), exists ? "" : " (new)");
    put_stat(rq, dir, exists ? &info : nullptr);
    u32 set = g_scratch + S_STATSET;
    memset(vm_ptr(set), 0, 12);
    s32 r = call(c, rq.func_stat, {g_scratch + S_RESULT, g_scratch + S_STATGET, set});
    if (r < 0) {
        LOGI("savedata '%s': stat callback result %d", dir.c_str(), r);
        return (s32)ERR_CBRESULT;
    }
    u32 param = vm_r32(set + 0);
    if (param) {
        u32 recreate = vm_r32(set + 4) & 0xFFFF;
        if (recreate == 2 /*DELETE*/) delete_dir_files(dir);
        vfs::mkdir("/dev_hdd0/home/00000001");
        vfs::mkdir("/dev_hdd0/home/00000001/savedata");
        vfs::mkdir(SAVE_ROOT + dir);
        write_param_sfo(dir, param);
        exists = true;
    }
    if (r == CB_OK_LAST || r == CB_OK_LAST_NOCONFIRM) return 0;

    u32 fget = g_scratch + S_FILEGET, fset = g_scratch + S_FILESET;
    memset(vm_ptr(fget), 0, 68);
    for (int guard = 0; guard < 100000; guard++) {
        memset(vm_ptr(fset), 0, 48);
        r = call(c, rq.func_file, {g_scratch + S_RESULT, fget, fset});
        if (r < 0) {
            LOGI("savedata '%s': file callback result %d", dir.c_str(), r);
            return (s32)ERR_CBRESULT;
        }
        if (r == CB_OK_LAST || r == CB_OK_LAST_NOCONFIRM) return 0;
        u32 op = vm_r32(fset + 0x00), type = vm_r32(fset + 0x08);
        const char* fixed = content_file_name(type);
        std::string name = fixed ? fixed : vm_str(vm_r32(fset + 0x1C), 64);
        u32 off = vm_r32(fset + 0x20), size = vm_r32(fset + 0x24), buf = vm_r32(fset + 0x2C);
        std::string path = SAVE_ROOT + dir + "/" + name;
        u64 done = 0;
        switch (op) {
        case OP_READ: {
            u32 fd;
            if (vfs::open(path, vfs::O_RDONLY, &fd)) {
                LOGI("savedata '%s': read %s: no such file", dir.c_str(), name.c_str());
                return (s32)ERR_FAILURE;
            }
            vfs::Stat st;
            vfs::fstat(fd, &st);
            u64 avail = st.size > off ? st.size - off : 0;  // the request may be just the buffer size
            vfs::pread(fd, vm_ptr(buf), std::min<u64>(size, avail), off, &done);
            vfs::close(fd);
            break;
        }
        case OP_WRITE:
        case OP_WRITE_NOTRUNC: {
            u32 fd;
            u32 flags = vfs::O_WRONLY | vfs::O_CREAT | (op == OP_WRITE ? vfs::O_TRUNC : 0);
            if (vfs::open(path, flags, &fd)) return (s32)ERR_ACCESS;
            u64 pos;
            vfs::lseek(fd, off, 0, &pos);
            vfs::write(fd, vm_ptr(buf), size, &done);
            vfs::close(fd);
            break;
        }
        case OP_DELETE:
            vfs::unlink(path);
            break;
        default:
            return (s32)ERR_PARAM;
        }
        LOGI("savedata '%s': file op %u %s off %x size %x -> %llx", dir.c_str(), op, name.c_str(), off, size,
             (unsigned long long)done);
        vm_w32(fget + 0, (u32)done);  // excSize
    }
    return (s32)ERR_FAILURE;
}

bool begin(PPUContext& c, Request& rq, u32 userdata) {
    if (!g_busy.try_lock()) return false;
    if (!g_scratch) g_scratch = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    memset(vm_ptr(g_scratch), 0, S_SIZE);
    vm_w32(g_scratch + S_RESULT + 0x10, userdata);
    rq.userdata = userdata;
    (void)c;
    return true;
}

// Auto: one fixed directory name.
void auto_op(PPUContext& c, bool save) {
    // (version, dirName, errDialog, setBuf, funcStat, funcFile, container, userdata)
    Request rq;
    rq.save = save;
    rq.set_buf = ARG32(3);
    rq.func_stat = ARG32(4);
    rq.func_file = ARG32(5);
    if (!begin(c, rq, ARG32(7))) RET(ERR_BUSY);
    s32 r = run_dir(c, rq, vm_str(ARG32(1), 64));
    g_busy.unlock();
    RET(r);
}

// List/Fixed: the game picks the directory from the list of existing ones.
void select_op(PPUContext& c, bool save, bool fixed) {
    // (version, setList, setBuf, funcList|funcFixed, funcStat, funcFile, container, userdata)
    Request rq;
    rq.save = save;
    rq.set_list = ARG32(1);
    rq.set_buf = ARG32(2);
    rq.func_stat = ARG32(4);
    rq.func_file = ARG32(5);
    if (!begin(c, rq, ARG32(7))) RET(ERR_BUSY);
    std::vector<DirInfo> dirs = list_dirs(vm_str(vm_r32(rq.set_list + 8), 256));
    u32 lget = g_scratch + S_LISTGET, lset = g_scratch + S_LISTSET;
    put_dir_list(lget, dirs, rq.set_buf);
    memset(vm_ptr(lset), 0, 24);
    s32 r = call(c, ARG32(3), {g_scratch + S_RESULT, lget, lset});
    std::string dir;
    if (r >= 0 && r != CB_OK_LAST && r != CB_OK_LAST_NOCONFIRM) {
        if (fixed) {
            dir = vm_str(vm_r32(lset + 0), 64);  // CellSaveDataFixedSet.dirName
        } else {
            // CellSaveDataListSet: a new entry for saves, else the focused or first listed one
            u32 nd = vm_r32(lset + 0x10), fixed_n = vm_r32(lset + 8), list = vm_r32(lset + 0xC);
            if (save && nd && vm_r32(nd + 4)) dir = vm_str(vm_r32(nd + 4), 64);
            else if (vm_r32(lset + 4)) dir = vm_str(vm_r32(lset + 4), 64);
            else if (fixed_n && list) dir = vm_str(list, 32);
        }
    }
    if (r < 0) r = (s32)ERR_CBRESULT;
    else if (r == CB_OK_LAST || r == CB_OK_LAST_NOCONFIRM) r = 0;
    else if (dir.empty()) r = 1;  // CELL_SAVEDATA_RET_CANCEL: nothing to choose
    else r = run_dir(c, rq, dir);
    g_busy.unlock();
    RET(r);
}

}  // namespace

HLE(cellSysutil, cellSaveDataAutoLoad2) { auto_op(c, false); }
HLE(cellSysutil, cellSaveDataAutoSave2) { auto_op(c, true); }
HLE(cellSysutil, cellSaveDataListLoad2) { select_op(c, false, false); }
HLE(cellSysutil, cellSaveDataListSave2) { select_op(c, true, false); }
HLE(cellSysutil, cellSaveDataFixedLoad2) { select_op(c, false, true); }
HLE(cellSysutil, cellSaveDataFixedSave2) { select_op(c, true, true); }
HLE(cellSysutil, cellSaveDataDelete2) { RET(1); }       // user cancelled the delete dialog
HLE(cellSysutil, cellSaveDataFixedDelete) { RET(1); }

// ---- user accounts and PSN (offline) ---------------------------------------------------
HLE(cellUserInfo, cellUserInfoGetList) {
    // (u32* listNum, CellUserInfoUserList* list, u32* currentUserId)
    if (ARG32(0)) vm_w32(ARG32(0), 1);
    if (ARG32(1)) {
        memset(vm_ptr(ARG32(1)), 0, 16 * 4);
        vm_w32(ARG32(1), 1);
    }
    if (ARG32(2)) vm_w32(ARG32(2), 1);
    RET(0);
}
HLE(cellUserInfo, cellUserInfoGetStat) {
    // (u32 id, CellUserInfoUserStat* stat): {u32 id, char name[64]}
    u32 id = ARG32(0) ? ARG32(0) : 1;
    if (id != 1) RET(0x8002C302);  // CELL_USERINFO_ERROR_NOUSER
    if (ARG32(1)) {
        memset(vm_ptr(ARG32(1)), 0, 4 + 64);
        vm_w32(ARG32(1), id);
        vm_wstr(ARG32(1) + 4, "User", 64);
    }
    RET(0);
}

HLE(sceNp, sceNpInit) { RET(0); }
HLE(sceNp, sceNpTerm) { RET(0); }
HLE(sceNp2, sceNp2Init) { RET(0); }
HLE(sceNp2, sceNp2Term) { RET(0); }
HLE(sceNp, sceNpManagerGetStatus) {
    if (ARG32(0)) vm_w32(ARG32(0), (u32)-1);  // SCE_NP_MANAGER_STATUS_OFFLINE
    RET(0);
}
HLE(sceNp, sceNpManagerRegisterCallback) { RET(0); }
HLE(sceNp, sceNpManagerUnregisterCallback) { RET(0); }
HLE(sceNp, sceNpManagerGetEntitlementById) { RET(0x8002AA06); }  // SCE_NP_ERROR_ID_NOT_FOUND: no DLC
