// Loads the decrypted EMAIN ELF into guest memory, wires the import table to the
// translated stubs, and prepares the main thread exactly as the PS3 loader would.
#include "core/loader.h"

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"

static u16 be16(const u8* p) { return (u16)(p[0] << 8 | p[1]); }
static u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u64 be64(const u8* p) { return (u64)be32(p) << 32 | be32(p + 4); }

ProcessInfo g_process;

bool load_elf(const std::string& path) {
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        LOGE("cannot open %s", path.c_str());
        return false;
    }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<u8> d(sz);
    fread(d.data(), 1, sz, f);
    fclose(f);
    if (sz < 64 || memcmp(d.data(), "\x7f" "ELF", 4) || d[4] != 2 || d[5] != 2) {
        LOGE("%s is not a big-endian ELF64 (still encrypted?)", path.c_str());
        return false;
    }
    g_process.entry_opd = (u32)be64(&d[0x18]);
    u64 phoff = be64(&d[0x20]);
    u16 phnum = be16(&d[0x38]);
    for (u16 i = 0; i < phnum; i++) {
        const u8* ph = &d[phoff + i * 56];
        u32 type = be32(ph), flags = be32(ph + 4);
        u64 off = be64(ph + 8), va = be64(ph + 16), fsz = be64(ph + 32), msz = be64(ph + 40);
        (void)flags;
        if (type == 1 && msz) {
            u32 lo = (u32)va & ~0xFFFFu;
            u32 hi = (u32)((va + msz + 0xFFFF) & ~0xFFFFull);
            if (!vm::alloc_fixed(vm::MAIN, lo, hi - lo)) {
                LOGE("cannot map segment %08x..%08x", lo, hi);
                return false;
            }
            memcpy(vm_ptr((u32)va), &d[off], fsz);
            memset(vm_ptr((u32)(va + fsz)), 0, msz - fsz);
            LOGI("ELF: segment %08x size %llx (file %llx)", (u32)va, (unsigned long long)msz, (unsigned long long)fsz);
        } else if (type == 7) {
            g_process.tls_addr = (u32)va;
            g_process.tls_filesz = (u32)fsz;
            g_process.tls_memsz = (u32)msz;
        } else if (type == 0x60000001 && fsz >= 32) {
            const u8* pp = &d[off];
            g_process.sdk_version = be32(pp + 12);
            g_process.primary_prio = be32(pp + 16);
            g_process.primary_stacksize = be32(pp + 20);
            g_process.malloc_pagesize = be32(pp + 24);
        }
    }
    LOGI("ELF: entry opd %08x, TLS %08x (%u/%u), SDK %08x, stack %x, malloc page %x", g_process.entry_opd,
         g_process.tls_addr, g_process.tls_filesz, g_process.tls_memsz, g_process.sdk_version,
         g_process.primary_stacksize, g_process.malloc_pagesize);

    // Import table: each stub loads its target descriptor from a slot; point every slot at
    // a descriptor whose code address is the stub itself, which the translator turned into an HLE call.
    u32 opds = vm::alloc(vm::MAIN, g_ppu_import_count * 8, 0x10000);
    for (u32 i = 0; i < g_ppu_import_count; i++) {
        u32 stub = g_ppu_imports[i].stub;
        u32 w1 = vm_r32(stub + 4), w2 = vm_r32(stub + 8);
        if ((w1 >> 16) != 0x658c || (w2 >> 16) != 0x818c) {
            LOGW("import %u (%s nid %08x): unexpected stub layout at %08x", i, g_ppu_imports[i].lib,
                 g_ppu_imports[i].nid, stub);
            continue;
        }
        u32 slot = ((w1 & 0xFFFF) << 16) + (u32)(s32)(s16)(w2 & 0xFFFF);
        vm_w32(opds + i * 8, stub);
        vm_w32(opds + i * 8 + 4, g_ppu_toc);
        vm_w32(slot, opds + i * 8);
    }
    return true;
}

// ---- translated firmware modules ---------------------------------------------------------
static void patch_stubs(const PPUImport* imports, u32 count, u32 toc) {
    if (!count) return;
    u32 opds = vm::alloc(vm::MAIN, count * 8, 0x10000);
    for (u32 i = 0; i < count; i++) {
        u32 stub = imports[i].stub;
        u32 w1 = vm_r32(stub + 4), w2 = vm_r32(stub + 8);
        if ((w1 >> 16) != 0x658c || (w2 >> 16) != 0x818c) {
            LOGW("import %s nid %08x: unexpected stub layout at %08x", imports[i].lib, imports[i].nid, stub);
            continue;
        }
        u32 slot = ((w1 & 0xFFFF) << 16) + (u32)(s32)(s16)(w2 & 0xFFFF);
        vm_w32(opds + i * 8, stub);
        vm_w32(opds + i * 8 + 4, toc);
        vm_w32(slot, opds + i * 8);
    }
}

bool load_modules(const std::string& dir) {
    for (const PPUModule* m : ppu_modules()) {
        const PPUModuleImage* im = m->image;
        std::string path = dir + "\\" + im->file;
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) {
            LOGE("module %s: cannot open %s", im->name, path.c_str());
            return false;
        }
        if (!vm::alloc_fixed(vm::MAIN, im->base, im->size)) {
            fclose(f);
            LOGE("module %s: address range %08x (+%x) unavailable", im->name, im->base, im->size);
            return false;
        }
        size_t got = fread(vm_ptr(im->base), 1, im->size, f);
        fclose(f);
        patch_stubs(m->imports, m->import_count, m->toc);
        LOGI("module %s loaded at %08x (%zu bytes, %u exports, %u imports)", im->name, im->base, got, m->export_count,
             m->import_count);
    }
    return true;
}

// The main thread first runs every module's module_start, then the game's crt0 with the
// register state the PS3 loader would have set up.
static u64 g_boot_regs[16];
static void boot_main(PPUContext& c, u8* m) {
    for (const PPUModule* mod : ppu_modules())
        for (u32 i = 0; i < mod->export_count; i++) {
            const PPUExport& e = mod->exports[i];
            if (!e.lib[0] && e.nid == 0xBC9A0086 && !e.is_var) {  // module_start
                LOGI("module %s: module_start", mod->image->name);
                u64 r = ppu_call_opd(c, e.addr, {0, 0});
                LOGI("module %s: module_start returned %llx", mod->image->name, (unsigned long long)r);
            }
        }
    for (int i = 3; i <= 12; i++) c.r[i] = g_boot_regs[i];
    c.r[7] = ppu_current()->id;
    c.r[2] = vm_r32(g_process.entry_opd + 4);
    c.lr = 0;
    ppu_call(c, m, vm_r32(g_process.entry_opd));
}

void start_main_thread(const std::string& self_path) {
    // argv / envp: arrays of 64-bit pointers (crt0 copies the low words)
    u32 area = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    u32 str = area + 0x100;
    vm_wstr(str, self_path);
    vm_w64(area, str);
    vm_w64(area + 8, 0);
    u32 envp = area + 0x80;
    vm_w64(envp, 0);
    u64 regs[16] = {};
    regs[3] = 1;  // argc
    regs[4] = area;
    regs[5] = envp;
    regs[6] = 0;  // envc
    regs[8] = g_process.tls_addr;
    regs[9] = g_process.tls_filesz;
    regs[10] = g_process.tls_memsz;
    regs[12] = g_process.malloc_pagesize;
    u32 stack = std::max<u32>(g_process.primary_stacksize, 0x100000);
    memcpy(g_boot_regs, regs, sizeof(regs));
    u32 boot = ppu_modules().empty() ? g_process.entry_opd : ppu_register_host_fn(boot_main);
    u32 tid = ppu_create_main_thread(boot, stack, regs);
    LOGI("starting main thread %08x at %08x", tid, vm_r32(g_process.entry_opd));
    ppu_thread_start(tid);
}
