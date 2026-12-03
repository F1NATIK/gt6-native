#include "lv2/vfs.h"

void lv2_prefault(u32 addr, u64 size);  // lv2/syscalls.cpp

#include <algorithm>
#include <map>
#include <set>
#include <windows.h>

namespace vfs {

static Config g_cfg;
static std::mutex g_fs_mtx;

static std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::string narrow(const wchar_t* w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, 0);
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

// ---- ISO 9660 disc image -----------------------------------------------------------
struct IsoNode {
    bool dir = false;
    std::vector<std::pair<u32, u32>> extents;  // (lba, bytes)
    u64 size = 0;
    std::map<std::string, std::string> children;  // upper-case name -> display name
    HANDLE host = INVALID_HANDLE_VALUE;  // a file in an extracted game folder, used instead of extents
};
static HANDLE g_iso = INVALID_HANDLE_VALUE;
static std::map<std::string, IsoNode> g_iso_tree;  // key: upper-case path without trailing slash ("" = root)

static std::string upper(std::string s) {
    for (auto& ch : s) ch = (char)toupper((unsigned char)ch);
    return s;
}

static u64 handle_read(HANDLE h, u64 off, void* buf, u64 n) {
    u64 done = 0;
    while (done < n) {
        OVERLAPPED ov{};
        u64 o = off + done;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD chunk = (DWORD)std::min<u64>(n - done, 64u << 20), got = 0;
        if (!ReadFile(h, (u8*)buf + done, chunk, &got, &ov) || !got) break;
        done += got;
    }
    return done;
}

u64 disc_read(u64 off, void* buf, u64 n) { return handle_read(g_iso, off, buf, n); }

static void iso_scan(const std::string& path, u32 lba, u32 size) {
    std::vector<u8> d(size);
    disc_read((u64)lba * 2048, d.data(), size);
    IsoNode& dn = g_iso_tree[upper(path)];
    dn.dir = true;
    for (u32 i = 0; i < size;) {
        u8 len = d[i];
        if (!len) {
            i = (i / 2048 + 1) * 2048;
            continue;
        }
        u32 ext = d[i + 2] | d[i + 3] << 8 | d[i + 4] << 16 | (u32)d[i + 5] << 24;
        u32 sz = d[i + 10] | d[i + 11] << 8 | d[i + 12] << 16 | (u32)d[i + 13] << 24;
        u8 flags = d[i + 25];
        u8 nl = d[i + 32];
        std::string name((const char*)&d[i + 33], nl);
        i += len;
        if (nl == 1 && (name[0] == 0 || name[0] == 1)) continue;
        auto semi = name.find(';');
        if (semi != std::string::npos) name.resize(semi);
        if (!name.empty() && name.back() == '.') name.pop_back();
        std::string child = path + "/" + name;
        dn.children[upper(name)] = name;
        if (flags & 2) {
            iso_scan(child, ext, sz);
        } else {
            IsoNode& f = g_iso_tree[upper(child)];
            f.extents.push_back({ext, sz});
            f.size += sz;
        }
    }
}

// The disc's files extracted to a folder (PS3_GAME, ...): same tree, each file read from its own handle.
static bool folder_scan(const std::string& path, const std::wstring& dir) {
    IsoNode& dn = g_iso_tree[upper(path)];
    dn.dir = true;
    WIN32_FIND_DATAW fd;
    HANDLE find = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return false;
    bool ok = true;
    do {
        if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
        std::string name = narrow(fd.cFileName), child = path + "/" + name;
        std::wstring host = dir + L"\\" + fd.cFileName;
        g_iso_tree[upper(path)].children[upper(name)] = name;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            ok = folder_scan(child, host) && ok;
        } else {
            IsoNode& f = g_iso_tree[upper(child)];
            f.size = (u64)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
            f.host = CreateFileW(host.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            ok = f.host != INVALID_HANDLE_VALUE && ok;
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
    return ok;
}

static bool iso_init(const std::string& path) {
    const DWORD attr = GetFileAttributesW(widen(path).c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
        if (!folder_scan("", widen(path)) || !g_iso_tree.count("/PS3_GAME/USRDIR/EMAIN.SELF")) return false;
        LOGI("VFS: game folder %s: %zu entries", path.c_str(), g_iso_tree.size());
        return true;
    }
    g_iso = CreateFileW(widen(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_iso == INVALID_HANDLE_VALUE) return false;
    u8 pvd[2048];
    disc_read(16 * 2048, pvd, 2048);
    if (memcmp(pvd + 1, "CD001", 5)) return false;
    u32 rl = pvd[156 + 2] | pvd[156 + 3] << 8 | pvd[156 + 4] << 16 | (u32)pvd[156 + 5] << 24;
    u32 rs = pvd[156 + 10] | pvd[156 + 11] << 8 | pvd[156 + 12] << 16 | (u32)pvd[156 + 13] << 24;
    iso_scan("", rl, rs);
    LOGI("VFS: disc image %s: %zu entries", path.c_str(), g_iso_tree.size());
    return true;
}

// ---- path mapping -------------------------------------------------------------------
enum Backend { B_NONE, B_ISO, B_HOST };
struct Resolved {
    Backend b = B_NONE;
    std::string iso_key;     // B_ISO
    std::string host_w;      // B_HOST writable path
    std::string host_r;      // B_HOST read fallback (may be empty)
    std::string hdd0_rest;   // /dev_hdd0: the path under it, when host_r is set
    bool readonly = false;
};

static std::string normalize(const std::string& p) {
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= p.size()) {
        size_t j = p.find('/', i);
        if (j == std::string::npos) j = p.size();
        std::string s = p.substr(i, j - i);
        if (s == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!s.empty() && s != ".") {
            parts.push_back(s);
        }
        i = j + 1;
    }
    std::string out;
    for (auto& s : parts) out += "/" + s;
    return out.empty() ? "/" : out;
}

static std::string host_join(const std::string& root, const std::string& rest) {
    std::string r = root;
    for (char ch : rest) r += ch == '/' ? '\\' : ch;
    return r;
}

// ---- deletions from the read-only tree ----------------------------------------------
// That tree is never changed, so what the game deletes from it is listed here (paths under /dev_hdd0, upper case,
// one per line, kept in our tree so they go when it goes). A listed path, and everything under it, no longer comes
// from the read-only tree; files the game makes there later are in our tree and are not affected.
static const char kDeletedName[] = ".gt6_deleted.txt";
static std::mutex g_deleted_mtx;
static std::set<std::string> g_deleted;

static void deleted_load() {
    FILE* f = _wfopen(widen(g_cfg.hdd0_write + "\\" + kDeletedName).c_str(), L"rb");
    if (!f) return;
    char line[2048];
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
        if (!s.empty()) g_deleted.insert(s);
    }
    fclose(f);
    LOGI("VFS: %zu paths deleted from the read-only tree", g_deleted.size());
}

static bool is_deleted(const std::string& rest) {
    std::lock_guard<std::mutex> lk(g_deleted_mtx);
    if (g_deleted.empty()) return false;
    std::string key = upper(rest);
    for (size_t n = key.size(); n && n != std::string::npos; n = key.rfind('/', n - 1))
        if (g_deleted.count(key.substr(0, n))) return true;
    return false;
}

static void mark_deleted(const std::string& rest) {
    std::lock_guard<std::mutex> lk(g_deleted_mtx);
    std::string key = upper(rest);
    if (!g_deleted.insert(key).second) return;
    FILE* f = _wfopen(widen(g_cfg.hdd0_write + "\\" + kDeletedName).c_str(), L"ab");
    if (!f) {
        LOGE("VFS: cannot record that %s was deleted", rest.c_str());
        return;
    }
    fprintf(f, "%s\n", key.c_str());
    fclose(f);
}

static Resolved resolve(const std::string& raw) {
    std::string p = normalize(raw);
    Resolved r;
    auto under = [&](const char* mnt, std::string* rest) {
        size_t n = strlen(mnt);
        if (p.compare(0, n, mnt) == 0 && (p.size() == n || p[n] == '/')) {
            *rest = p.substr(n);
            return true;
        }
        return false;
    };
    std::string rest;
    if (under("/dev_bdvd", &rest) || under("/host_root/dev_bdvd", &rest)) {
        r.b = B_ISO;
        r.iso_key = upper(rest);
        r.readonly = true;
    } else if (under("/app_home", &rest)) {
        r.b = B_ISO;
        r.iso_key = upper("/PS3_GAME" + rest);
        r.readonly = true;
    } else if (under("/dev_hdd0", &rest)) {
        r.b = B_HOST;
        r.host_w = host_join(g_cfg.hdd0_write, rest);
        // debug: GT6_VFS_NO_FALLBACK=<text>: paths holding it are not read from the read-only tree
        static const char* nofb = getenv("GT6_VFS_NO_FALLBACK");
        if (!g_cfg.hdd0_read.empty() && !(nofb && rest.find(nofb) != std::string::npos) && !is_deleted(rest)) {
            r.host_r = host_join(g_cfg.hdd0_read, rest);
            r.hdd0_rest = rest;
        }
    } else if (under("/dev_hdd1", &rest)) {
        r.b = B_HOST;
        r.host_w = host_join(g_cfg.hdd1, rest);
    } else if (under("/dev_flash", &rest)) {
        r.b = B_HOST;
        r.host_w = host_join(g_cfg.flash, rest);
        r.readonly = true;
    } else if (under("/dev_usb000", &rest)) {
        r.b = B_HOST;
        r.host_w = host_join(g_cfg.usb, rest);
    }
    return r;
}

static DWORD host_attr(const std::string& p) {
    if (p.empty()) return INVALID_FILE_ATTRIBUTES;
    return GetFileAttributesW(widen(p).c_str());
}
static bool host_exists(const std::string& p) { return host_attr(p) != INVALID_FILE_ATTRIBUTES; }
static bool host_is_dir(const std::string& p) {
    DWORD a = host_attr(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static void host_mkdirs(const std::string& p) {
    for (size_t i = 3; i < p.size(); i++)
        if (p[i] == '\\') CreateDirectoryW(widen(p.substr(0, i)).c_str(), nullptr);
    CreateDirectoryW(widen(p).c_str(), nullptr);
}
static std::string parent_of(const std::string& p) {
    size_t k = p.find_last_of('\\');
    return k == std::string::npos ? p : p.substr(0, k);
}
static u64 ft_to_unix(const FILETIME& ft) {
    u64 t = (u64)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
    return t / 10000000ULL - 11644473600ULL;
}

// ---- descriptors ----------------------------------------------------------------------
struct FileDesc {
    std::string path;
    bool dir = false;
    Backend b = B_NONE;
    // file
    const IsoNode* iso = nullptr;
    HANDLE h = INVALID_HANDLE_VALUE;
    u64 pos = 0;
    u32 flags = 0;
    // contents held in memory (set_contents), used instead of h / iso for reads and size
    bool in_mem = false;
    std::vector<u8> mem;
    // directory listing
    std::vector<std::pair<std::string, bool>> entries;
    size_t next = 0;
};
static std::map<u32, FileDesc*> g_fds;
static u32 g_next_fd = 3;

static FileDesc* fd_get(u32 fd) {
    auto it = g_fds.find(fd);
    return it == g_fds.end() ? nullptr : it->second;
}

bool init(const Config& cfg) {
    g_cfg = cfg;
    host_mkdirs(cfg.hdd0_write);
    host_mkdirs(cfg.hdd1);
    host_mkdirs(cfg.usb);
    deleted_load();
    if (!cfg.iso.empty() && !iso_init(cfg.iso)) {
        LOGE("VFS: cannot read disc image %s", cfg.iso.c_str());
        return false;
    }
    return true;
}

static u64 iso_read_at(const IsoNode* n, u64 off, void* buf, u64 len) {
    if (off >= n->size) return 0;
    len = std::min(len, n->size - off);
    if (n->host != INVALID_HANDLE_VALUE) return handle_read(n->host, off, buf, len);
    u64 done = 0, ext_start = 0;
    for (auto& e : n->extents) {
        u64 ext_end = ext_start + e.second;
        if (off + done < ext_end && done < len) {
            u64 in = off + done - ext_start;
            u64 take = std::min<u64>(len - done, e.second - in);
            u64 got = disc_read((u64)e.first * 2048 + in, (u8*)buf + done, take);
            done += got;
            if (got != take) break;
        }
        ext_start = ext_end;
    }
    return done;
}

s32 open(const std::string& path, u32 flags, u32* fd) {
    Resolved r = resolve(path);
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = new FileDesc();
    f->path = path;
    f->flags = flags;
    f->b = r.b;
    u32 acc = flags & O_ACCMODE;
    if (r.b == B_ISO) {
        if (acc != O_RDONLY || (flags & (O_CREAT | O_TRUNC))) {
            delete f;
            return (s32)CELL_EROFS;
        }
        auto it = g_iso_tree.find(r.iso_key);
        if (it == g_iso_tree.end()) {
            delete f;
            return (s32)CELL_ENOENT;
        }
        if (it->second.dir) {
            delete f;
            return (s32)CELL_EISDIR;
        }
        f->iso = &it->second;
    } else if (r.b == B_HOST) {
        std::string target = r.host_w;
        bool want_write = acc != O_RDONLY || (flags & (O_CREAT | O_TRUNC));
        if (!host_exists(target) && !r.host_r.empty() && host_exists(r.host_r)) {
            if (want_write) {
                host_mkdirs(parent_of(target));
                CopyFileW(widen(r.host_r).c_str(), widen(target).c_str(), TRUE);
            } else {
                target = r.host_r;
            }
        }
        if (r.readonly && want_write) {
            delete f;
            return (s32)CELL_EROFS;
        }
        if (host_is_dir(target)) {
            delete f;
            return (s32)CELL_EISDIR;
        }
        DWORD disp;
        if ((flags & O_CREAT) && (flags & O_EXCL)) disp = CREATE_NEW;
        else if ((flags & O_CREAT) && (flags & O_TRUNC)) disp = CREATE_ALWAYS;
        else if (flags & O_CREAT) disp = OPEN_ALWAYS;
        else if (flags & O_TRUNC) disp = TRUNCATE_EXISTING;
        else disp = OPEN_EXISTING;
        if (flags & O_CREAT) host_mkdirs(parent_of(target));
        DWORD access = acc == O_RDONLY ? GENERIC_READ : acc == O_WRONLY ? GENERIC_WRITE : GENERIC_READ | GENERIC_WRITE;
        f->h = CreateFileW(widen(target).c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           disp, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f->h == INVALID_HANDLE_VALUE) {
            DWORD e = GetLastError();
            delete f;
            if (e == ERROR_FILE_EXISTS) return (s32)CELL_EEXIST;
            return (s32)CELL_ENOENT;
        }
        if (flags & O_APPEND) {
            LARGE_INTEGER sz;
            GetFileSizeEx(f->h, &sz);
            f->pos = sz.QuadPart;
        }
    } else {
        delete f;
        return (s32)CELL_ENOENT;
    }
    *fd = g_next_fd++;
    g_fds[*fd] = f;
    return 0;
}

s32 set_contents(u32 fd, std::vector<u8> data) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f || f->dir) return (s32)CELL_EBADF;
    f->mem = std::move(data);
    f->in_mem = true;
    f->pos = 0;
    return 0;
}

s32 close(u32 fd) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f || f->dir) return (s32)CELL_EBADF;
    if (f->h != INVALID_HANDLE_VALUE) CloseHandle(f->h);
    delete f;
    g_fds.erase(fd);
    return 0;
}

static u64 file_size(FileDesc* f);

static s32 read_at(FileDesc* f, void* buf, u64 n, u64 off, u64* nread) {
    // only the bytes that exist are written, and those pages must be mapped in the guest first
    u64 size = file_size(f);
    n = off < size ? std::min(n, size - off) : 0;
    u8* p = (u8*)buf;
    if (p >= g_mem && p < g_mem + 0x100000000ull) lv2_prefault((u32)(p - g_mem), n);
    if (f->in_mem) {
        if (n) memcpy(buf, f->mem.data() + off, n);
        *nread = n;
        return 0;
    }
    if (f->iso) {
        *nread = iso_read_at(f->iso, off, buf, n);
        return 0;
    }
    u64 done = 0;
    while (done < n) {
        OVERLAPPED ov{};
        u64 o = off + done;
        ov.Offset = (DWORD)o;
        ov.OffsetHigh = (DWORD)(o >> 32);
        DWORD chunk = (DWORD)std::min<u64>(n - done, 64u << 20), got = 0;
        if (!ReadFile(f->h, (u8*)buf + done, chunk, &got, &ov) || !got) break;
        done += got;
    }
    *nread = done;
    return 0;
}

s32 read(u32 fd, void* buf, u64 n, u64* nread) {
    FileDesc* f;
    u64 pos;
    {
        std::lock_guard<std::mutex> lk(g_fs_mtx);
        f = fd_get(fd);
        if (!f || f->dir) return (s32)CELL_EBADF;
        pos = f->pos;
    }
    s32 r = read_at(f, buf, n, pos, nread);
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    f->pos = pos + *nread;
    return r;
}

s32 pread(u32 fd, void* buf, u64 n, u64 offset, u64* nread) {
    FileDesc* f;
    {
        std::lock_guard<std::mutex> lk(g_fs_mtx);
        f = fd_get(fd);
        if (!f || f->dir) return (s32)CELL_EBADF;
    }
    return read_at(f, buf, n, offset, nread);
}

s32 write(u32 fd, const void* buf, u64 n, u64* nwritten) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f || f->dir) return (s32)CELL_EBADF;
    if (f->iso || (f->flags & O_ACCMODE) == O_RDONLY) return (s32)CELL_EBADF;
    if (f->in_mem) return (s32)CELL_EBADF;
    OVERLAPPED ov{};
    ov.Offset = (DWORD)f->pos;
    ov.OffsetHigh = (DWORD)(f->pos >> 32);
    DWORD put = 0;
    WriteFile(f->h, buf, (DWORD)n, &put, &ov);
    f->pos += put;
    *nwritten = put;
    return 0;
}

static u64 file_size(FileDesc* f) {
    if (f->in_mem) return f->mem.size();
    if (f->iso) return f->iso->size;
    LARGE_INTEGER sz;
    GetFileSizeEx(f->h, &sz);
    return sz.QuadPart;
}

s32 lseek(u32 fd, s64 off, u32 whence, u64* pos) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f || f->dir) return (s32)CELL_EBADF;
    s64 base = whence == 0 ? 0 : whence == 1 ? (s64)f->pos : (s64)file_size(f);
    if (whence > 2) return (s32)CELL_EINVAL;
    s64 np = base + off;
    if (np < 0) return (s32)CELL_EINVAL;
    f->pos = np;
    *pos = np;
    return 0;
}

s32 fstat(u32 fd, Stat* st) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f) return (s32)CELL_EBADF;
    *st = Stat();
    st->is_dir = f->dir;
    if (!f->dir) st->size = file_size(f);
    if (f->h != INVALID_HANDLE_VALUE) {
        FILETIME a, w, c2;
        if (GetFileTime(f->h, &c2, &a, &w)) {
            st->atime = ft_to_unix(a);
            st->mtime = ft_to_unix(w);
            st->ctime = ft_to_unix(c2);
        }
    }
    return 0;
}

s32 stat(const std::string& path, Stat* st) {
    Resolved r = resolve(path);
    *st = Stat();
    if (r.b == B_ISO) {
        auto it = g_iso_tree.find(r.iso_key);
        if (it == g_iso_tree.end()) return (s32)CELL_ENOENT;
        st->is_dir = it->second.dir;
        st->size = it->second.size;
        return 0;
    }
    if (r.b == B_HOST) {
        std::string t = host_exists(r.host_w) ? r.host_w : r.host_r;
        WIN32_FILE_ATTRIBUTE_DATA ad;
        if (t.empty() || !GetFileAttributesExW(widen(t).c_str(), GetFileExInfoStandard, &ad)) return (s32)CELL_ENOENT;
        st->is_dir = (ad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        st->size = st->is_dir ? 0 : ((u64)ad.nFileSizeHigh << 32 | ad.nFileSizeLow);
        st->atime = ft_to_unix(ad.ftLastAccessTime);
        st->mtime = ft_to_unix(ad.ftLastWriteTime);
        st->ctime = ft_to_unix(ad.ftCreationTime);
        return 0;
    }
    return (s32)CELL_ENOENT;
}

s32 ftruncate(u32 fd, u64 size) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f || f->dir || f->iso) return (s32)CELL_EBADF;
    LARGE_INTEGER li;
    li.QuadPart = size;
    SetFilePointerEx(f->h, li, nullptr, FILE_BEGIN);
    SetEndOfFile(f->h);
    return 0;
}

s32 truncate(const std::string& path, u64 size) {
    u32 fd;
    s32 r = open(path, O_RDWR, &fd);
    if (r) return r;
    r = ftruncate(fd, size);
    close(fd);
    return r;
}

static void list_host(const std::string& dir, std::map<std::string, bool>& out) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(widen(dir + "\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        std::string n = narrow(fd.cFileName);
        if (n == "." || n == "..") continue;
        out[n] = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// What a /dev_hdd0 or other host directory holds: both trees, without what was deleted or our own list.
static void list_merged(const Resolved& r, std::map<std::string, bool>& names) {
    if (host_is_dir(r.host_r)) {
        std::map<std::string, bool> ro;
        list_host(r.host_r, ro);
        for (auto& kv : ro)
            if (!is_deleted(r.hdd0_rest + "/" + kv.first)) names.insert(kv);
    }
    if (host_is_dir(r.host_w)) list_host(r.host_w, names);
    if (r.host_w == g_cfg.hdd0_write) names.erase(kDeletedName);
}

s32 opendir(const std::string& path, u32* fdo) {
    Resolved r = resolve(path);
    FileDesc* f = new FileDesc();
    f->dir = true;
    f->path = path;
    f->entries.push_back({".", true});
    f->entries.push_back({"..", true});
    if (r.b == B_ISO) {
        auto it = g_iso_tree.find(r.iso_key);
        if (it == g_iso_tree.end() || !it->second.dir) {
            delete f;
            return it == g_iso_tree.end() ? (s32)CELL_ENOENT : (s32)CELL_ENOTDIR;
        }
        for (auto& ch : it->second.children) {
            auto c2 = g_iso_tree.find(r.iso_key + "/" + ch.first);
            f->entries.push_back({ch.second, c2 != g_iso_tree.end() && c2->second.dir});
        }
    } else if (r.b == B_HOST) {
        if (!host_is_dir(r.host_r) && !host_is_dir(r.host_w)) {
            delete f;
            return (s32)CELL_ENOENT;
        }
        std::map<std::string, bool> names;
        list_merged(r, names);
        for (auto& kv : names) f->entries.push_back(kv);
    } else {
        delete f;
        return (s32)CELL_ENOENT;
    }
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    *fdo = g_next_fd++;
    g_fds[*fdo] = f;
    return 0;
}

s32 readdir(u32 fd, std::string* name, bool* is_dir, bool* end) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f || !f->dir) return (s32)CELL_EBADF;
    if (f->next >= f->entries.size()) {
        *end = true;
        return 0;
    }
    *end = false;
    *name = f->entries[f->next].first;
    *is_dir = f->entries[f->next].second;
    f->next++;
    return 0;
}

s32 closedir(u32 fd) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    if (!f || !f->dir) return (s32)CELL_EBADF;
    delete f;
    g_fds.erase(fd);
    return 0;
}

s32 mkdir(const std::string& path) {
    Resolved r = resolve(path);
    if (r.b != B_HOST || r.readonly) return (s32)CELL_EROFS;
    if (host_exists(r.host_w) || host_exists(r.host_r)) return (s32)CELL_EEXIST;
    Resolved up = resolve(path + "/..");
    if (!host_is_dir(up.host_w) && !host_is_dir(up.host_r)) return (s32)CELL_ENOENT;
    host_mkdirs(r.host_w);
    return 0;
}

s32 rmdir(const std::string& path) {
    Resolved r = resolve(path);
    if (r.b != B_HOST || r.readonly) return (s32)CELL_EROFS;
    const bool w = host_is_dir(r.host_w), ro = host_is_dir(r.host_r);
    if (!w && !ro) return (s32)(host_exists(r.host_w) || host_exists(r.host_r) ? CELL_ENOTDIR : CELL_ENOENT);
    std::map<std::string, bool> names;
    list_merged(r, names);
    if (!names.empty()) return (s32)CELL_ENOTEMPTY;
    if (w && !RemoveDirectoryW(widen(r.host_w).c_str())) return (s32)CELL_EBUSY;
    if (ro) mark_deleted(r.hdd0_rest);
    return 0;
}

s32 unlink(const std::string& path) {
    Resolved r = resolve(path);
    if (r.b != B_HOST || r.readonly) return (s32)CELL_EROFS;
    const bool w = host_exists(r.host_w), ro = host_exists(r.host_r);
    if (!w && !ro) return (s32)CELL_ENOENT;
    if (w && !DeleteFileW(widen(r.host_w).c_str())) return (s32)CELL_EBUSY;
    if (ro) mark_deleted(r.hdd0_rest);
    return 0;
}

// Copies into our tree what a directory has only in the read-only tree, so the whole of it can move.
static bool copy_up(const Resolved& r) {
    host_mkdirs(r.host_w);
    std::map<std::string, bool> ro;
    list_host(r.host_r, ro);
    for (auto& kv : ro) {
        if (is_deleted(r.hdd0_rest + "/" + kv.first)) continue;
        Resolved c = r;
        c.host_w += "\\" + kv.first;
        c.host_r += "\\" + kv.first;
        c.hdd0_rest += "/" + kv.first;
        if (kv.second) {
            if (!copy_up(c)) return false;
        } else if (!host_exists(c.host_w) && !CopyFileW(widen(c.host_r).c_str(), widen(c.host_w).c_str(), TRUE)) {
            return false;
        }
    }
    return true;
}

s32 rename(const std::string& from, const std::string& to) {
    Resolved a = resolve(from), b = resolve(to);
    if (a.b != B_HOST || b.b != B_HOST || a.readonly || b.readonly) return (s32)CELL_EROFS;
    const bool w = host_exists(a.host_w), ro = host_exists(a.host_r);
    if (!w && !ro) return (s32)CELL_ENOENT;
    if (host_is_dir(a.host_r)) {
        if (!copy_up(a)) return (s32)CELL_EIO;
    } else if (!w) {
        host_mkdirs(parent_of(a.host_w));
        if (!CopyFileW(widen(a.host_r).c_str(), widen(a.host_w).c_str(), TRUE)) return (s32)CELL_EIO;
    }
    host_mkdirs(parent_of(b.host_w));
    if (!MoveFileExW(widen(a.host_w).c_str(), widen(b.host_w).c_str(), MOVEFILE_REPLACE_EXISTING)) return (s32)CELL_EIO;
    if (ro) mark_deleted(a.hdd0_rest);
    if (host_exists(b.host_r)) mark_deleted(b.hdd0_rest);  // replaced: what it held there must not show through
    return 0;
}

std::string fd_path(u32 fd) {
    std::lock_guard<std::mutex> lk(g_fs_mtx);
    FileDesc* f = fd_get(fd);
    return f ? f->path : std::string();
}

}  // namespace vfs
