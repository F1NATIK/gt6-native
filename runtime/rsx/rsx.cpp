#include "rsx/rsx.h"

#include <algorithm>
#include <map>
#include <thread>
#include <windows.h>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "rsx/renderer.h"
#include "spu/spu.h"
#include "spu/spu_channels.h"

void camera_view_fifo_at(u32 get);  // core/camera_view.cpp (true triple: a TV camera's view on its own frame)

namespace rsx {

Gcm g_gcm;
static CallbackThread* g_intr;
static std::atomic<int> g_pending_flip{-1};
static u32 g_sem_offset_406e, g_sem_offset_4097;
static u32 g_report_dma = 0x66626660;
static std::mutex g_stat_mtx;
static std::map<u32, u64> g_acquire_us;  // semaphore offset -> time the FIFO waited on it
// Bumped by SPU DMA writes into the label area, so a semaphore acquire can sleep on it instead of
// spinning (PPU stores are not seen: the sleep is at most a timer tick).
static std::atomic<u32> g_label_epoch{0};
void label_written() {
    g_label_epoch.fetch_add(1, std::memory_order_release);
    WakeByAddressAll(&g_label_epoch);
}
static u64 g_acq_from_rb[3];             // waits after a readback: start, end (us after it), count
static u64 g_rb_signalled, g_rb_signal_us;  // readback last followed by a signal; total delay to it
static std::map<u32, u32> g_rb_signal;      // method of that first signal -> count
static std::map<u32, u32> g_spu_samples;    // SPU states seen while the FIFO waits (GT6_SPU_SAMPLE)
static std::map<u32, u64> g_unknown_methods;
u32 g_regs[0x10000 / 4];

u64 timestamp_ns() { return host_time_us() * 1000; }

// ---- IO mapping -----------------------------------------------------------------
static void write_offset_tables() {
    for (int i = 0; i < 4096; i++) {
        vm_w16(OFFSET_TABLE_ADDR + i * 2, g_gcm.ea_to_io[i]);           // ioAddress table: ea MB -> io MB
        vm_w16(OFFSET_TABLE_ADDR + 0x2000 + i * 2, g_gcm.io_to_ea[i]);  // eaAddress table: io MB -> ea MB
    }
}

// Size (MB) of each mapping, by its first EA MB: an unmap releases exactly what one map call
// mapped (GT6 maps neighbouring 1 MB blocks one call each and unmaps them one by one).
static std::map<u32, u32> g_io_maps;
static std::mutex g_io_mtx;

bool map_io(u32 ea, u32 io, u32 size) {
    if ((ea | io | size) & 0xFFFFF) return false;
    std::lock_guard<std::mutex> lk(g_io_mtx);
    for (u32 i = 0; i < size >> 20; i++) {
        g_gcm.io_to_ea[(io >> 20) + i] = (u16)((ea >> 20) + i);
        g_gcm.ea_to_io[(ea >> 20) + i] = (u16)((io >> 20) + i);
    }
    g_io_maps[ea >> 20] = size >> 20;
    write_offset_tables();
    return true;
}
bool unmap_io_by_ea(u32 ea) {
    std::lock_guard<std::mutex> lk(g_io_mtx);
    auto it = g_io_maps.find(ea >> 20);
    if (it == g_io_maps.end() || g_gcm.ea_to_io[ea >> 20] == 0xFFFF) return false;
    for (u32 e = ea >> 20; e < (ea >> 20) + it->second && e < 4096; e++) {
        u16 io = g_gcm.ea_to_io[e];
        if (io != 0xFFFF && g_gcm.io_to_ea[io] == e) g_gcm.io_to_ea[io] = 0xFFFF;
        g_gcm.ea_to_io[e] = 0xFFFF;
    }
    g_io_maps.erase(it);
    write_offset_tables();
    return true;
}
bool unmap_io_by_offset(u32 io) {
    u16 ea = g_gcm.io_to_ea[io >> 20];
    if (ea == 0xFFFF) return false;
    return unmap_io_by_ea((u32)ea << 20);
}
u32 io_to_ea(u32 io) {
    u16 e = g_gcm.io_to_ea[(io >> 20) & 0xFFF];
    if (e == 0xFFFF) return 0;
    return ((u32)e << 20) | (io & 0xFFFFF);
}
s32 address_to_offset(u32 ea, u32* offset) {
    if (ea >= LOCAL_BASE && ea < LOCAL_BASE + LOCAL_SIZE) {
        *offset = ea - LOCAL_BASE;
        return 0;
    }
    u16 io = g_gcm.ea_to_io[ea >> 20];
    if (io == 0xFFFF) return (s32)0x802100FF;  // CELL_GCM_ERROR_FAILURE
    *offset = ((u32)io << 20) | (ea & 0xFFFFF);
    return 0;
}
u32 offset_to_ea(u32 offset, u32 location) {
    if (location == LOCATION_LOCAL) return LOCAL_BASE + offset;
    return io_to_ea(offset);
}

// ---- FIFO -------------------------------------------------------------------------
static void dump_trace();

static u32 fifo_read(u32 io_off) {
    u32 ea = io_to_ea(io_off);
    if (!ea) {
        static std::atomic<int> logged{0};
        int n = logged++;
        if (n < 4) LOGE("RSX: FIFO read from unmapped io offset %08x", io_off);
        if (n == 0) dump_trace();
        return 0;
    }
    return vm_r32(ea);
}

// Flips are presented on the FIFO thread, which owns the renderer's GL context. Other threads
// (vblank, cellGcmSetFlipImmediate) hand the buffer over through g_flip_request.
static std::atomic<int> g_flip_request{-1};

static void dump_trace();

static u32 g_flip_gaps[4];  // diagnostics: flips 1, 2, 3, 4+ vblanks after the previous one
// Diagnostics: GT6_FLIPTRACE=<start s>:<seconds> writes fliptrace.txt in the run folder, one line per frame-pacing
// event (microseconds from the start, a letter, a value): V vblank, R frame ready (prepare flip), I flip asked for,
// F / P present begins / ends, a / c before / after the frame rate limit's wait, i / q FIFO idle / semaphore wait
// since the last flip, and from the Vulkan renderer d draws, m draw path, h / u texture KB hashed / uploaded,
// v vertex cache misses, g GPU wait, 0-7 the draw path's stages. tools\fliptrace_report.py and ft_seq.py read it.
struct FtEvent { u64 us; u32 type, v; };
static FtEvent* g_ft;
static std::atomic<u32> g_ft_n{0};
static u64 g_ft_from = ~0ull, g_ft_to;
static const u32 FT_MAX = 400000;
static u64 g_ft_idle_us, g_ft_sem_us;  // FIFO thread: time with nothing to run, time waiting on semaphores (since the last flip)
void flip_trace(char type, u32 v) {
    if (!g_ft) return;  // (off)
    const u64 now = host_time_us();
    if (now < g_ft_from) return;
    if (now > g_ft_to) {
        static std::atomic<bool> done{false};
        if (!done.exchange(true)) {
            if (FILE* f = fopen("fliptrace.txt", "w")) {
                const u32 n = std::min(g_ft_n.load(), FT_MAX);
                for (u32 i = 0; i < n; i++) fprintf(f, "%llu %c %u\n", (unsigned long long)(g_ft[i].us - g_ft_from), (char)g_ft[i].type, g_ft[i].v);
                fclose(f);
            }
        }
        return;
    }
    const u32 i = g_ft_n.fetch_add(1);
    if (i < FT_MAX) g_ft[i] = {now, (u32)type, v};
}
static const bool g_ft_init = [] {
    if (const char* e = getenv("GT6_FLIPTRACE")) {
        double a = 0, b = 0;
        if (sscanf(e, "%lf:%lf", &a, &b) == 2) {
            g_ft = new FtEvent[FT_MAX];
            g_ft_to = host_time_us() + (u64)((a + b) * 1e6);
            g_ft_from = host_time_us() + (u64)(a * 1e6);
        }
    }
    return true;
}();
bool flip_trace_on() { return g_ft != nullptr; }
static void note_frame_ready() { flip_trace('R', 0); }

static void do_flip(u32 buffer) {
    if (++g_gcm.flips == 300) dump_trace();  // a steady-state frame, for diagnostics
    {
        static u64 last_vblank;
        u64 vb = g_gcm.vblank_count.load();
        if (last_vblank && vb > last_vblank) g_flip_gaps[std::min<u64>(vb - last_vblank, 4) - 1]++;
        last_vblank = vb;
    }
    g_gcm.current_buffer = buffer;
    g_gcm.last_flip_time = timestamp_ns();
    flip_trace('i', (u32)g_ft_idle_us);
    flip_trace('q', (u32)g_ft_sem_us);
    g_ft_idle_us = g_ft_sem_us = 0;
    flip_trace('F', buffer);
    renderer_flip(buffer);
    flip_trace('P', buffer);
    g_gcm.flip_status = 0;  // CELL_GCM_DISPLAY_FLIP_STATUS_DONE
    vm_w32(LABEL_ADDR + 0x10, 0);  // label 1: cellGcmSetWaitFlip waits for it to clear
    if (g_gcm.flip_handler) callback_thread_post(g_intr, g_gcm.flip_handler, {1});
}

// Present a requested flip, if any (FIFO thread only).
static void service_flips() {
    if (g_flip_request.load(std::memory_order_relaxed) < 0) return;
    int f = g_flip_request.exchange(-1);
    if (f >= 0) do_flip((u32)f);
}

// Flip command reached by the RSX: tell the game it was queued, then flip now (HSYNC mode) or at
// the next vblank. Only one flip can be pending; the RSX keeps running in the meantime.
static void queue_flip(u32 buffer) {
    note_frame_ready();
    if (g_gcm.queue_handler) callback_thread_post(g_intr, g_gcm.queue_handler, {1});
    if (g_gcm.flip_mode == 1) {  // CELL_GCM_DISPLAY_HSYNC: immediate
        do_flip(buffer);
        return;
    }
    while (g_pending_flip.load() >= 0 || g_flip_request.load() >= 0) {  // previous flip not shown yet
        service_flips();
        Sleep(0);
    }
    g_pending_flip = (int)buffer;
}

// cellGcmSetPrepareFlip: the buffer is complete; the game flips it later with cellGcmSetFlipImmediate.
static void prepare_flip(u32 buffer) {
    (void)buffer;
    note_frame_ready();
    if (g_gcm.queue_handler) callback_thread_post(g_intr, g_gcm.queue_handler, {1});
}

void flip_immediate(u32 buffer) {
    flip_trace('I', GetCurrentThreadId());
    for (int i = 0; i < 200 && g_flip_request.load() >= 0; i++) Sleep(1);  // let the last one go out
    g_flip_request = (int)buffer;
}

// Effective address of a report for the current NV4097_SET_CONTEXT_DMA_REPORT handle.
static u32 report_address(u32 offset) {
    switch (g_report_dma) {
    case 0xFEED0000: return LOCAL_BASE + offset;            // CONTEXT_DMA_MEMORY_FRAME_BUFFER
    case 0xFEED0001: return io_to_ea(offset);               // CONTEXT_DMA_MEMORY_HOST_BUFFER
    case 0xBAD68000: return io_to_ea(0x0E000000 + offset);  // CONTEXT_DMA_REPORT_LOCATION_MAIN
    default: return REPORT_LOCAL + offset;                  // CONTEXT_DMA_REPORT_LOCATION_LOCAL
    }
}

// A report's 16 bytes, seen whole by SPU atomics on the line; SPUs waiting on the line wake at once. (GT6
// follows each object's report with one into the SPURS workload flag, CellSpurs+0x60: the RSX's doorbell
// for its GPU sync work, whose kernels wait on that line.)
void land_report(u32 ea, u64 ts, u32 value) {
    if (!vm::is_committed(ea, 16)) return;  // a fault on the FIFO thread would be fatal
    const u32 line = ea & ~127u;
    std::mutex& m = spu::line_lock(line);
    // a holder can sit in a guest page fault, and the FIFO must not wait on that
    const u64 t0 = host_time_us();
    bool locked = m.try_lock();
    while (!locked && host_time_us() - t0 < 200) {
        SwitchToThread();
        locked = m.try_lock();
    }
    vm_w64(ea, ts);
    vm_w32(ea + 8, value);
    vm_w32(ea + 12, 0);
    if (locked) m.unlock();
    spu::notify_line_written(line);
}

static void write_report(u32 offset, u32 type) {
    u32 ea = report_address(offset);
    if (!ea) {
        LOGW("RSX: report to unmapped offset %06x (dma %08x)", offset, g_report_dma);
        return;
    }
    if (type == 1) {  // ZPASS_PIXEL_CNT: samples that passed while counting (written when the GPU has it)
        renderer_zpass_report(ea, timestamp_ns());
        return;
    }
    u32 value = 0;
    if (type == 2) value = 0xFFFF;  // zcull statistics: report "visible"
    {  // debug: GT6_REPORT_LOG=<flip>: the first reports of each type from that flip on
        static const char* rl = getenv("GT6_REPORT_LOG");
        static const u64 rl_from = rl ? strtoull(rl, nullptr, 10) : 0;
        static std::atomic<int> seen[8];
        if (rl && type < 8 && g_gcm.flips >= rl_from && seen[type]++ < 12)
            LOGI("RSX: GET_REPORT type %u offset %06x -> %u (flip %llu)", type, offset, value, (unsigned long long)g_gcm.flips);
    }
    renderer_fixed_report(ea, timestamp_ns(), value);
}

// ---- 2D engines: NV3062 (context surfaces, subchannel 3) + NV308A (image from CPU, subchannel 5).
// Games stream small images (and patches to fragment program constants, which live in the
// program ucode) through the FIFO this way: POINT/SIZE set the window, each COLOR word is a pixel.
static u32 g_2d_dma_dst = 0xFEED0000, g_2d_fmt = 0x0B, g_2d_pitch_dst = 0, g_2d_off_dst = 0;
static u32 g_sifc_point = 0, g_sifc_size_in = 0, g_sifc_fmt = 0;

static u32 surface2d_bpp() { return g_2d_fmt == 0x04 ? 2 : g_2d_fmt == 0x01 ? 1 : 4; }  // R5G6B5 / Y8 / 32-bit

static void sifc_pixel(u32 index, u32 word) {
    u32 in_w = g_sifc_size_in & 0xFFFF;
    if (!in_w) return;
    u32 bpp = surface2d_bpp();
    u32 per_word = 4 / bpp;  // 16-bit formats pack two pixels per word
    u32 base = g_2d_dma_dst == 0xFEED0001 ? 0 : LOCAL_BASE;
    for (u32 k = 0; k < per_word; k++) {
        u32 i = index * per_word + k;
        u32 x = (g_sifc_point & 0xFFFF) + i % in_w, y = (g_sifc_point >> 16) + i / in_w;
        u32 off = g_2d_off_dst + y * g_2d_pitch_dst + x * bpp;
        u32 ea = base ? base + off : io_to_ea(off);
        if (!ea) return;
        if (bpp == 4) vm_w32(ea, word);
        else if (bpp == 2) vm_w16(ea, (u16)(per_word == 2 ? (k == 0 ? word >> 16 : word) : word));
        else vm_w8(ea, (u8)(word >> (24 - 8 * k)));
        renderer_invalidate(ea, bpp);
    }
}

static bool method_2d(u32 reg, u32 arg) {
    switch (reg) {
    case 0x6188: g_2d_dma_dst = arg; return true;                 // NV3062 SET_CONTEXT_DMA_IMAGE_DESTIN
    case 0x6184: return true;                                     // SET_CONTEXT_DMA_IMAGE_SOURCE
    case 0x6300: g_2d_fmt = arg; return true;                     // SET_COLOR_FORMAT
    case 0x6304: g_2d_pitch_dst = arg >> 16; return true;         // SET_PITCH (src | dst << 16)
    case 0x6308: return true;                                     // SET_OFFSET_SOURCE
    case 0x630C: g_2d_off_dst = arg; return true;                 // SET_OFFSET_DESTIN
    case 0xA2FC: return true;                                     // NV308A SET_OPERATION
    case 0xA300: g_sifc_fmt = arg; return true;                   // SET_COLOR_FORMAT
    case 0xA304: g_sifc_point = arg; return true;                 // POINT (x | y << 16)
    case 0xA308: return true;                                     // SIZE_OUT
    case 0xA30C: g_sifc_size_in = arg; return true;               // SIZE_IN
    default: break;
    }
    if (reg >= 0xA400 && reg < 0xBC00) {  // NV308A COLOR[]
        sifc_pixel((reg - 0xA400) / 4, arg);
        return true;
    }
    if (reg == 0xC40C) {  // NV3089 (scaled image, subchannel 6) IMAGE_IN_POINT: run the copy
        renderer_scaled_image();
        return true;
    }
    if ((reg >= 0x6000 && reg < 0x8000) || (reg >= 0xA000 && reg < 0xE000)) return true;  // other 2D state
    return false;
}

// recent method writes (diagnostics for stalls)
static u32 g_trace[256][3];
static u32 g_trace_pos;
static u32 g_cur_get;
static u32 g_cur_arg;  // FIFO offset of the argument being run (debug)
u32 debug_method_ea() { return io_to_ea(g_cur_arg); }

static void dump_trace() {
    LOGI("RSX: last methods before stall (get %08x):", g_cur_get);
    for (int i = 96; i >= 1; i--) {
        const u32* e = g_trace[(g_trace_pos - i) & 255];
        static const char* const flow[] = {"?", "jump", "call", "return"};
        if (e[1] >= 0x10000) LOGI("  [%08x] %s -> %08x", e[0], flow[e[1] & 3], e[2]);
        else LOGI("  [%08x] %04x = %08x", e[0], e[1], e[2]);
    }
}

void debug_dump_trace() { dump_trace(); }

void debug_acquire_stats() {
    std::lock_guard<std::mutex> lk(g_stat_mtx);
    std::string s;
    for (auto& kv : g_acquire_us) {
        char b[48];
        snprintf(b, sizeof(b), " %x:%llums", kv.first, (unsigned long long)(kv.second / 1000));
        s += b;
    }
    if (!s.empty())
        LOGI("RSX semaphore acquire waits:%s; after a readback: %llu waits, from %.2f to %.2f ms after it", s.c_str(),
             (unsigned long long)g_acq_from_rb[2], g_acq_from_rb[2] ? g_acq_from_rb[0] / 1000.0 / g_acq_from_rb[2] : 0.0,
             g_acq_from_rb[2] ? g_acq_from_rb[1] / 1000.0 / g_acq_from_rb[2] : 0.0);
    g_acquire_us.clear();
    memset(g_acq_from_rb, 0, sizeof(g_acq_from_rb));
    u32 n = 0;
    s.clear();
    for (auto& kv : g_rb_signal) {
        char b[32];
        snprintf(b, sizeof(b), " %04x:%u", kv.first, kv.second);
        s += b;
        n += kv.second;
    }
    if (n) LOGI("RSX first signal after a readback:%s, %.2f ms after it on average", s.c_str(), g_rb_signal_us / 1000.0 / n);
    g_rb_signal.clear();
    g_rb_signal_us = 0;
    if (!g_spu_samples.empty()) {
        // per SPU: blocked share and the most common pcs
        std::vector<std::pair<u32, u32>> v(g_spu_samples.begin(), g_spu_samples.end());
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return a.second > b.second; });
        u32 total = 0, blocked = 0;
        for (auto& e : v) {
            total += e.second;
            if (e.first >> 31) blocked += e.second;
        }
        s.clear();
        for (size_t i = 0; i < v.size() && i < 16; i++) {
            char b[40];
            snprintf(b, sizeof(b), " %s%u:%05x=%u", v[i].first >> 31 ? "W" : "", (v[i].first >> 24) & 7,
                     v[i].first & 0x3FFFF, v[i].second);
            s += b;
        }
        LOGI("SPU states while the FIFO waits: %u samples, %u%% blocked;%s", total, total ? blocked * 100 / total : 0,
             s.c_str());
        g_spu_samples.clear();
    }
    debug_flip_gaps();
}

void debug_flip_gaps() {
    LOGI("RSX flips 1/2/3/4+ vblanks apart: %u %u %u %u", g_flip_gaps[0], g_flip_gaps[1], g_flip_gaps[2], g_flip_gaps[3]);
    memset(g_flip_gaps, 0, sizeof(g_flip_gaps));

}

static void trace_flow(u32 from, u32 kind, u32 to) {
    u32* tr = g_trace[g_trace_pos++ & 255];
    tr[0] = from;
    tr[1] = 0x10000 | kind;
    tr[2] = to;
}

// debug (GT6_COMPOSITE_TIMING): the first label/semaphore the FIFO writes after each readback
static u64 g_label_after_rb_us, g_usercmd_after_rb_us;
static u32 g_label_after_rb_off;
static void note_label(u32 off) {
    spu::notify_line_written((LABEL_ADDR + off) & ~127u);
    static const bool ft = getenv("GT6_SPU_FRAMETRACE") != nullptr;
    if (ft) spu::frametrace_mark("rsx label", 4, off, 0);
    if (g_gcm.readback_us && g_label_after_rb_us < g_gcm.readback_us) {
        g_label_after_rb_us = host_time_us();
        g_label_after_rb_off = off;
    }
}

// debug: GT6_METHOD_STATS=<seconds> writes method_stats.txt after that much run time: every method
// used since boot, how often, and its first values (for finding state the renderer does not handle)
static const char* g_method_stats = getenv("GT6_METHOD_STATS");
static void method_stats(u32 reg, u32 arg) {
    struct Stat {
        u64 n = 0;
        u32 nv = 0, vals[12];
    };
    static std::map<u32, Stat> stats;
    static const u64 when = host_time_us() + (u64)(atof(g_method_stats) * 1e6);
    static bool done;
    Stat& s = stats[reg];
    s.n++;
    if (s.nv < 12 && std::find(s.vals, s.vals + s.nv, arg) == s.vals + s.nv) s.vals[s.nv++] = arg;
    if (done || (s.n & 0xFF) != 1 || host_time_us() < when) return;
    done = true;
    if (FILE* f = fopen("method_stats.txt", "w")) {
        for (auto& e : stats) {
            fprintf(f, "%04x %10llu ", e.first, (unsigned long long)e.second.n);
            for (u32 i = 0; i < e.second.nv; i++) fprintf(f, " %08x", e.second.vals[i]);
            fprintf(f, "\n");
        }
        fclose(f);
    }
}

void method(u32 reg, u32 arg) {
    g_gcm.methods.store(g_gcm.methods.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);  // (this thread alone writes it: no locked add for every method)
    u32* tr = g_trace[g_trace_pos++ & 255];
    tr[0] = g_cur_get;
    tr[1] = reg;
    tr[2] = arg;
    if (g_method_stats) method_stats(reg, arg);
    if (reg >= 0x1F00 && reg < 0x1F80) {  // vertex constants, a large share of all methods: none of the checks below is for them
        g_regs[reg >> 2] = arg;
        renderer_method(reg, arg);
        return;
    }
    if (reg >= 0xE000 && reg < 0x10000 && reg != 0xFEAC && reg != 0xE920) {
        static std::map<u32, int> seen;
        if (seen[reg]++ < 2) LOGI("RSX: driver method %04x = %08x", reg, arg);
    }
    if (reg < 0x10000) g_regs[reg >> 2] = arg;
    renderer_poll_reports();
    if (reg == 0x1E98 && arg) {  // SET_RENDER_ENABLE (conditional rendering on a report): not emulated yet
        static int logged;
        if (logged++ < 5) LOGW("RSX: conditional rendering requested (%08x), drawn unconditionally", arg);
    }
    {  // debug: GT6_AFTER_READBACK=<seconds> logs the methods that follow one readback after that time
        static const char* ar = getenv("GT6_AFTER_READBACK");
        static u64 seen_rb, from_us = ar ? host_time_us() + (u64)(atof(ar) * 1e6) : ~0ull;
        static int left = -1;
        if (ar && left == -1 && g_gcm.readback_us > from_us && g_gcm.readback_us != seen_rb) left = 400;
        if (left > 0) {
            left--;
            if (reg != 0x1808 || arg) LOGI("after readback +%lluus: %04x = %08x", (unsigned long long)(host_time_us() - g_gcm.readback_us), reg, arg);
            if (!left) left = -2;
        }
        seen_rb = g_gcm.readback_us;
    }
    switch (reg) {  // points where the CPU/SPUs may look at memory: copies being read back land first
    case 0x0050: case 0x0068: case 0x006C: case 0x1D70: case 0x1D74: case 0x1800:
    case 0xFEAC: case 0xE920: case 0xE944: case 0xEB00:
        renderer_complete_readbacks();
        if (reg != 0x1800) renderer_complete_reports();
        if (reg != 0x0068 && g_gcm.readback_us && g_gcm.readback_us != g_rb_signalled) {
            // diagnostics: the first signal to the CPU after a readback (what likely starts its users)
            g_rb_signalled = g_gcm.readback_us;
            std::lock_guard<std::mutex> lk(g_stat_mtx);
            g_rb_signal[reg]++;
            g_rb_signal_us += host_time_us() - g_gcm.readback_us;
        }
        break;
    default:
        break;
    }
    switch (reg) {
    // NV406E (FIFO channel)
    case 0x0050: vm_w32(CTRL_ADDR + 8, arg); return;  // SET_REFERENCE
    case 0x0060: return;                              // SET_CONTEXT_DMA_SEMAPHORE
    case 0x0064: g_sem_offset_406e = arg; return;     // SEMAPHORE_OFFSET
    case 0x0068: {                                    // SEMAPHORE_ACQUIRE
        u32 a = LABEL_ADDR + g_sem_offset_406e;
        u64 start = host_time_us();
        bool dumped = false;
        static const bool sample = getenv("GT6_SPU_SAMPLE") != nullptr;  // debug: what SPUs do meanwhile
        u64 next_sample = 0;
        u32 spins = 0;
        for (;;) {
            u32 epoch = g_label_epoch.load(std::memory_order_acquire);
            if (vm_r32(a) == arg) break;
            service_flips();
            if (sample && host_time_us() >= next_sample) {
                next_sample = host_time_us() + 200;
                u32 st[16];
                int n = spu::sample_states(st, 16);
                std::lock_guard<std::mutex> lk(g_stat_mtx);
                for (int i = 0; i < n; i++) g_spu_samples[st[i]]++;
            }
            if (host_time_us() - start > 5000000) {
                LOGW("RSX: semaphore acquire at %08x waiting for %08x (have %08x) > 5 s", a, arg, vm_r32(a));
                if (!dumped) dump_trace();
                dumped = true;
                start = host_time_us();
            }
            // a short spin, then sleep until an SPU writes a label (or 1 ms): spinning for the whole
            // wait took a core from the SPU threads
            if (++spins < 32) {
                SwitchToThread();
            } else {
                u32 seen = epoch;
                WaitOnAddress(&g_label_epoch, &seen, sizeof(seen), 1);
            }
        }
        // diagnostics: wait time per semaphore, reported with the status dump
        u64 now = host_time_us(), waited = now - start;
        g_ft_sem_us += waited;
        if (waited > 50) {
            std::lock_guard<std::mutex> lk(g_stat_mtx);
            g_acquire_us[g_sem_offset_406e] += waited;
            // how long after the last readback into main memory the wait began and ended
            if (g_gcm.readback_us && now - g_gcm.readback_us < 100000) {
                g_acq_from_rb[0] += start - g_gcm.readback_us;
                g_acq_from_rb[1] += now - g_gcm.readback_us;
                g_acq_from_rb[2]++;
            }
        }
        {  // debug: GT6_COMPOSITE_TIMING=<seconds>: from then on, 20 frames of the final-image timeline
            static const char* ct = getenv("GT6_COMPOSITE_TIMING");
            static const u64 ct_from = ct ? host_time_us() + (u64)(atof(ct) * 1e6) : ~0ull;
            static int left = 20;
            if (ct && now >= ct_from && left > 0 && waited > 50 && g_gcm.readback_us) {
                left--;
                u64 rb = g_gcm.readback_us, fg = g_gcm.comp_first_get.load(), lp = g_gcm.comp_last_put.load();
                auto rel = [&](u64 t) { return t == ~0ull || t == 0 ? -1.0 : ((double)t - (double)rb) / 1000.0; };
                u64 fn = g_gcm.comp_first_notify.load();
                LOGI("composite timing (ms after the 3D readback): first label %.2f (%x), user command %.2f, first SPU "
                     "wake %.2f, first 3D-row get %.2f, last display-row put %.2f, FIFO wait %.2f..%.2f (semaphore %x)",
                     rel(g_label_after_rb_us >= rb ? g_label_after_rb_us : 0), g_label_after_rb_off,
                     rel(g_usercmd_after_rb_us >= rb ? g_usercmd_after_rb_us : 0), rel(fn != ~0ull && fn >= rb ? fn : 0),
                     rel(fg), rel(lp), rel(start), rel(now), g_sem_offset_406e);
            }
            g_gcm.comp_first_get = ~0ull;
            g_gcm.comp_last_put = 0;
            g_gcm.comp_first_notify = ~0ull;
        }
        return;
    }
    case 0x006C:  // SEMAPHORE_RELEASE
        vm_w32(LABEL_ADDR + g_sem_offset_406e, arg);
        note_label(g_sem_offset_406e);
        return;
    // NV4097 synchronisation / reports
    case 0x01A8: g_report_dma = arg; return;  // SET_CONTEXT_DMA_REPORT
    case 0x1D6C: g_sem_offset_4097 = arg; return;
    case 0x1D70:  // BACK_END_WRITE_SEMAPHORE_RELEASE (byte-swizzled)
        vm_w32(LABEL_ADDR + g_sem_offset_4097, (arg & 0xFF00FF00) | ((arg & 0xFF) << 16) | ((arg >> 16) & 0xFF));
        renderer_sync();
        note_label(g_sem_offset_4097);
        return;
    case 0x1D74:  // TEXTURE_READ_SEMAPHORE_RELEASE
        vm_w32(LABEL_ADDR + g_sem_offset_4097, arg);
        note_label(g_sem_offset_4097);
        return;
    case 0x1800: write_report(arg & 0xFFFFFF, arg >> 24); return;      // GET_REPORT
    // SET_ZPASS_PIXEL_COUNT_ENABLE is 0x17CC (GT6 keeps it at 1 while drawing); 0x1D84, read as it
    // until 2026-11-01, is never written by GT6, so every occlusion count came back 0.
    // Debug: GT6_ZPASS_1D84=1 restores that.
    case 0x17CC:
    case 0x1D84: {
        static const bool old = getenv("GT6_ZPASS_1D84") != nullptr;
        if ((reg == 0x1D84) == old) renderer_zpass_enable(arg != 0);
        break;
    }
    case 0x17C8: if (arg & 1) renderer_zpass_clear(); return;          // CLEAR_REPORT_VALUE (bit 0: ZPASS)
    // GCM driver methods
    case 0xFEAC: queue_flip(arg & 7); return;    // GCM_FLIP_COMMAND
    case 0xE920: queue_flip(arg & 7); return;    // GCM_FLIP_HEAD
    case 0xE944: prepare_flip(arg & 7); return;  // flip queue entry (cellGcmSetPrepareFlip)
    case 0xEB00:                               // GCM_SET_USER_COMMAND
        if (g_gcm.readback_us && g_usercmd_after_rb_us < g_gcm.readback_us) g_usercmd_after_rb_us = host_time_us();
        {
            static const bool ft = getenv("GT6_SPU_FRAMETRACE") != nullptr;
            if (ft) spu::frametrace_mark("rsx user command", 5, arg, 0);
        }
        if (g_gcm.user_handler) callback_thread_post(g_intr, g_gcm.user_handler, {arg});
        return;
    default:
        break;
    }
    if (method_2d(reg, arg)) return;
    if (!renderer_method(reg, arg)) {
        static bool seen[0x10000 / 4];  // only this thread writes it
        if (reg < 0x10000 && !seen[reg >> 2]) {
            seen[reg >> 2] = true;
            std::lock_guard<std::mutex> lk(g_stat_mtx);
            g_unknown_methods[reg]++;
            LOGI("RSX: unhandled method %04x = %08x", reg, arg);
        }
    }
}

static void fifo_thread() {
    profile_register_thread("RSX FIFO");
    u32 call_stack[16];
    int sp = 0;
    // (the clock is read when the FIFO runs dry, not for every command: that was 3% of a core in a race)
    u64 idle_since = host_time_us();
    bool busy = false;
    // (the debug features that look at every method take them one by one; GT6_NO_METHOD_RUNS=1 does too)
    const bool runs_ok = !g_method_stats && !getenv("GT6_AFTER_READBACK") && !getenv("GT6_NO_METHOD_RUNS");
    for (;;) {
        service_flips();
        u32 put = vm_r32(CTRL_ADDR), get = vm_r32(CTRL_ADDR + 4);
        if (get == put) {
            renderer_complete_readbacks();  // nothing more to overlap them with
            renderer_complete_reports();
            // (yield-spinning longer than 2 ms before sleeping gained nothing: it takes CPU from the
            // SPU threads)
            const u64 i0 = host_time_us();
            if (busy) busy = false, idle_since = i0;
            if (i0 - idle_since > 2000) Sleep(1);
            else SwitchToThread();
            g_ft_idle_us += host_time_us() - i0;
            continue;
        }
        g_cur_get = get;
        camera_view_fifo_at(get);
        u32 cmd = fifo_read(get);
        // A jump to itself parks the FIFO until the CPU rewrites it: the GPU's back end finishes its
        // work meanwhile, so copies and occlusion reports still pending land now (the CPU may be
        // waiting for one of them before it moves the jump on).
        u32 jump = (cmd & 0xE0000003) == 0x20000000 ? (cmd & 0x1FFFFFFC) : (cmd & 3) == 1 ? (cmd & 0xFFFFFFFC) : ~0u;
        if (jump == get) {
            renderer_complete_readbacks();
            renderer_complete_reports();
            const u64 i0 = host_time_us();
            if (busy) busy = false, idle_since = i0;
            if (i0 - idle_since > 2000) Sleep(1);
            else SwitchToThread();
            g_ft_idle_us += host_time_us() - i0;
            continue;
        }
        busy = true;
        if ((cmd & 0xE0000003) == 0x20000000) {  // old jump
            trace_flow(get, 1, cmd & 0x1FFFFFFC);
            get = cmd & 0x1FFFFFFC;
        } else if ((cmd & 3) == 1) {  // new jump
            trace_flow(get, 1, cmd & 0xFFFFFFFC);
            get = cmd & 0xFFFFFFFC;
        } else if ((cmd & 3) == 2) {  // call
            trace_flow(get, 2, cmd & 0xFFFFFFFC);
            if (sp < 16) call_stack[sp++] = get + 4;
            get = cmd & 0xFFFFFFFC;
        } else if ((cmd & 0xFFFF0003) == 0x00020000) {  // return
            trace_flow(get, 3, sp ? call_stack[sp - 1] : get + 4);
            get = sp ? call_stack[--sp] : get + 4;
        } else if (cmd == 0) {
            get += 4;
        } else {
            u32 count = (cmd >> 18) & 0x7FF;
            u32 reg = cmd & 0xFFFC;
            bool noninc = (cmd & 0x40000000) != 0;
            for (u32 i = 0; i < count;) {
                const u32 r = noninc ? reg : reg + 4 * i;
                g_cur_arg = get + 4 + 4 * i;
                // Transform program words and vertex constants, the bulk of GT6's commands: a run of them goes to
                // the renderer in one piece (what method() does for each word, done once for the run).
                const bool consts = r >= 0x1F00 && r < 0x1F80, ucode = r >= 0x0B80 && r < 0x0C00;
                if ((consts || ucode) && !noninc && runs_ok && renderer_method_runs()) {
                    const u32 n = std::min(count - i, ((consts ? 0x1F80u : 0x0C00u) - r) / 4);
                    const u32 ea = io_to_ea(g_cur_arg);
                    if (ea && g_cur_arg >> 20 == (g_cur_arg + 4 * n - 1) >> 20) {  // (one mapped MB: contiguous in memory)
                        const u8* words = vm_ptr(ea);
                        g_gcm.methods.store(g_gcm.methods.load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
                        u32* tr = g_trace[g_trace_pos++ & 255];  // (the run's first word stands for it)
                        tr[0] = g_cur_get;
                        tr[1] = r;
                        tr[2] = vm_r32(ea);
                        for (u32 k = 0; k < n; k++) g_regs[(r >> 2) + k] = vm_r32(ea + 4 * k);
                        if (ucode) renderer_poll_reports_n(n);
                        renderer_method_run(r, words, n);
                        i += n;
                        continue;
                    }
                }
                method(r, fifo_read(g_cur_arg));
                i++;
            }
            get += 4 + 4 * count;
        }
        vm_w32(CTRL_ADDR + 4, get);
    }
}

static void vblank_thread() {
    profile_register_thread("RSX vblank");
    const double period_us = 1000000.0 / 59.94;
    double next = (double)host_time_us() + period_us;
    for (;;) {
        u64 now = host_time_us();
        if ((double)now < next) {
            u64 wait = (u64)(next - (double)now);
            if (wait > 1500) Sleep((DWORD)(wait / 1000 - 1));
            else SwitchToThread();
            continue;
        }
        next += period_us;
        g_gcm.vblank_count++;
        flip_trace('V', (u32)g_gcm.vblank_count.load());
        int pf = g_pending_flip.load();
        if (pf >= 0 && g_flip_request.load() < 0) {  // the FIFO thread presents it
            g_flip_request = pf;
            g_pending_flip = -1;
        }
        if (g_gcm.vblank_handler) callback_thread_post(g_intr, g_gcm.vblank_handler, {1});
    }
}

void init(u32 cmd_size, u32 io_size, u32 io_addr) {
    if (g_gcm.inited) return;
    g_gcm.inited = true;
    g_gcm.io_addr = io_addr;
    g_gcm.io_size = io_size;
    memset(g_gcm.io_to_ea, 0xFF, sizeof(g_gcm.io_to_ea));
    memset(g_gcm.ea_to_io, 0xFF, sizeof(g_gcm.ea_to_io));
    vm::alloc_fixed(vm::RSXCTX, CTX_BASE, 0x00500000);
    vm::alloc_fixed(vm::VIDEO, LOCAL_BASE, LOCAL_SIZE);
    map_io(io_addr, 0, io_size);
    // context data at the start of the RSX context area: {begin, end, current, callback}
    g_gcm.context_addr = CTX_BASE + 0x1000;
    vm_w32(CTRL_ADDR, 0);
    vm_w32(CTRL_ADDR + 4, 0);
    vm_w32(CTRL_ADDR + 8, 0xFFFFFFFF);
    (void)cmd_size;
    g_intr = callback_thread_create("_gcm_intr_thread", 1);
    renderer_init();
    std::thread(fifo_thread).detach();
    std::thread(vblank_thread).detach();
    LOGI("RSX: io %08x (+%x) mapped at offset 0, local memory %08x", io_addr, io_size, LOCAL_BASE);
}

}  // namespace rsx
