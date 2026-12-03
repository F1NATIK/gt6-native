// PS3 file system view: /dev_bdvd and /app_home come from the disc image (ISO 9660),
// /dev_hdd0 is an overlay (reads fall back to a read-only RPCS3-style tree, writes and deletions go to our own tree),
// /dev_flash is read-only, /dev_hdd1 and /dev_usb000 are local folders.
#pragma once
#include "core/common.h"

namespace vfs {

struct Config {
    std::string iso;             // disc image
    std::string hdd0_read;       // read-only fallback for /dev_hdd0 (e.g. RPCS3 dev_hdd0)
    std::string hdd0_write;      // our writable /dev_hdd0
    std::string hdd1, flash, usb;
};
bool init(const Config& cfg);

struct Stat {
    bool is_dir = false;
    u64 size = 0;
    u64 atime = 0, mtime = 0, ctime = 0;
};

enum : u32 { O_RDONLY = 0, O_WRONLY = 1, O_RDWR = 2, O_ACCMODE = 3, O_CREAT = 0x40, O_EXCL = 0x80, O_TRUNC = 0x200,
             O_APPEND = 0x400 };

s32 open(const std::string& path, u32 flags, u32* fd);
s32 close(u32 fd);
s32 read(u32 fd, void* buf, u64 n, u64* nread);
s32 pread(u32 fd, void* buf, u64 n, u64 offset, u64* nread);
s32 write(u32 fd, const void* buf, u64 n, u64* nwritten);
s32 lseek(u32 fd, s64 off, u32 whence, u64* pos);
s32 fstat(u32 fd, Stat* st);
s32 stat(const std::string& path, Stat* st);
s32 ftruncate(u32 fd, u64 size);
s32 truncate(const std::string& path, u64 size);
s32 opendir(const std::string& path, u32* fd);
s32 readdir(u32 fd, std::string* name, bool* is_dir, bool* end);
s32 closedir(u32 fd);
s32 mkdir(const std::string& path);
s32 rmdir(const std::string& path);
s32 unlink(const std::string& path);
s32 rename(const std::string& from, const std::string& to);
std::string fd_path(u32 fd);
// Serve an open file's reads from this buffer instead of the host file (decrypted DLC data, lv2/npdrm.h).
s32 set_contents(u32 fd, std::vector<u8> data);

// Raw access to the disc image (for sys_storage / cellFs-free readers).
u64 disc_read(u64 offset, void* buf, u64 n);

}  // namespace vfs
