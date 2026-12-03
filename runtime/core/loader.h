#pragma once
#include "core/common.h"

struct ProcessInfo {
    u32 entry_opd = 0;
    u32 tls_addr = 0, tls_filesz = 0, tls_memsz = 0;
    u32 sdk_version = 0, primary_prio = 0, primary_stacksize = 0x10000, malloc_pagesize = 0x100000;
};
extern ProcessInfo g_process;

bool load_elf(const std::string& path);
bool load_modules(const std::string& dir);
void start_main_thread(const std::string& self_path);
