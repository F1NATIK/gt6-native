// cellAudio: ports of 256-sample blocks (float, 2 or 8 channels) consumed at 48 kHz.
// A mixer thread advances each running port's read index once per block period, signals
// the notify event queues, and plays the mix through waveOut (downmixed to stereo).
#include <algorithm>
#include <thread>
#include <windows.h>
#include <mmsystem.h>

#include "core/hle.h"
#include "core/memory.h"
#include "core/settings.h"
#include "lv2/lv2.h"

namespace {

constexpr u32 BLOCK_SAMPLES = 256;
constexpr u32 MAX_PORTS = 8;
constexpr double BLOCK_US = 1e6 * BLOCK_SAMPLES / 48000.0;

struct Port {
    bool open = false, running = false;
    u32 channels = 2, blocks = 8, attr = 0;
    u32 addr = 0, size = 0;
    float level = 1.0f;
    u64 tag = 0;
};

std::mutex g_mtx;
Port g_ports[MAX_PORTS];
u32 g_index_area;        // u64 read index per port
std::vector<u64> g_keys;  // notify event queue keys
bool g_init, g_thread_started;
std::atomic<u64> g_block_count{0};

// ---- waveOut output ---------------------------------------------------------------------
HWAVEOUT g_wo;
constexpr int NBUF = 8;
WAVEHDR g_hdr[NBUF];
std::vector<s16> g_buf[NBUF];
int g_next_buf;

void out_init() {
    WAVEFORMATEX wf{};
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = 2;
    wf.nSamplesPerSec = 48000;
    wf.wBitsPerSample = 16;
    wf.nBlockAlign = 4;
    wf.nAvgBytesPerSec = 48000 * 4;
    if (waveOutOpen(&g_wo, WAVE_MAPPER, &wf, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
        LOGW("cellAudio: no audio output device");
        g_wo = nullptr;
        return;
    }
    for (int i = 0; i < NBUF; i++) {
        g_buf[i].assign(BLOCK_SAMPLES * 2 * 4, 0);  // 4 blocks per buffer
        g_hdr[i] = {};
        g_hdr[i].dwFlags = WHDR_DONE;
    }
}

std::vector<s16> g_pending;
void out_push(const float* stereo) {
    if (!g_wo) return;
    const float volume = g_settings.volume / 100.0f;  // launcher setting
    for (u32 i = 0; i < BLOCK_SAMPLES * 2; i++) {
        float v = stereo[i] * volume;
        v = v > 1.0f ? 1.0f : v < -1.0f ? -1.0f : v;
        g_pending.push_back((s16)(v * 32767.0f));
    }
    if (g_pending.size() < BLOCK_SAMPLES * 2 * 4) return;
    WAVEHDR& h = g_hdr[g_next_buf];
    if (!(h.dwFlags & WHDR_DONE)) {  // output is behind: drop
        g_pending.clear();
        return;
    }
    if (h.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(g_wo, &h, sizeof(h));
    g_buf[g_next_buf].swap(g_pending);
    g_pending.clear();
    h = {};
    h.lpData = (LPSTR)g_buf[g_next_buf].data();
    h.dwBufferLength = (DWORD)(g_buf[g_next_buf].size() * 2);
    waveOutPrepareHeader(g_wo, &h, sizeof(h));
    waveOutWrite(g_wo, &h, sizeof(h));
    g_next_buf = (g_next_buf + 1) % NBUF;
}

float be_float(const u8* p) {
    u32 v = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
    float f;
    memcpy(&f, &v, 4);
    return f;
}

void mixer_thread() {
    out_init();
    double next = (double)host_time_us();
    std::vector<float> mix(BLOCK_SAMPLES * 2);
    for (;;) {
        next += BLOCK_US;
        double now = (double)host_time_us();
        if (next > now) {
            u64 wait = (u64)(next - now);
            if (wait > 1500) Sleep((DWORD)(wait / 1000 - 1));
            while ((double)host_time_us() < next) SwitchToThread();
        } else if (now - next > 100000) {
            next = now;  // fell far behind (debugger, load): resync
        }
        std::fill(mix.begin(), mix.end(), 0.0f);
        std::vector<u64> keys;
        {
            std::lock_guard<std::mutex> lk(g_mtx);
            for (u32 p = 0; p < MAX_PORTS; p++) {
                Port& pt = g_ports[p];
                if (!pt.open || !pt.running) continue;
                u64 idx = vm_r64(g_index_area + p * 8);
                const u8* blk = vm_ptr(pt.addr + (u32)(idx % pt.blocks) * pt.channels * BLOCK_SAMPLES * 4);
                for (u32 s = 0; s < BLOCK_SAMPLES; s++) {
                    const u8* f = blk + s * pt.channels * 4;
                    float l = be_float(f), r = be_float(f + 4);
                    if (pt.channels >= 6) {  // L R C LFE Ls Rs (Lb Rb)
                        float c = be_float(f + 8), ls = be_float(f + 16), rs = be_float(f + 20);
                        l += 0.707f * c + 0.707f * ls;
                        r += 0.707f * c + 0.707f * rs;
                    }
                    mix[2 * s] += l * pt.level;
                    mix[2 * s + 1] += r * pt.level;
                }
                // the block just played is consumed: advance the read index and clear it
                memset((void*)blk, 0, pt.channels * BLOCK_SAMPLES * 4);
                vm_w64(g_index_area + p * 8, (idx + 1) % pt.blocks);
                pt.tag++;
            }
            keys = g_keys;
        }
        g_block_count++;
        out_push(mix.data());
        for (u64 k : keys) {
            u32 q = lv2::equeue_find_by_key(k);
            if (q) lv2::equeue_push(q, lv2::Event{0, 0, 0, 0});
        }
    }
}

}  // namespace

HLE(cellAudio, cellAudioInit) {
    std::lock_guard<std::mutex> lk(g_mtx);
    if (g_init) RET(0x80310701);  // CELL_AUDIO_ERROR_ALREADY_INIT
    g_init = true;
    if (!g_index_area) g_index_area = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    memset(vm_ptr(g_index_area), 0, MAX_PORTS * 8);
    if (!g_thread_started) {
        g_thread_started = true;
        std::thread(mixer_thread).detach();
    }
    RET(0);
}
HLE(cellAudio, cellAudioQuit) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_init = false;
    RET(0);
}
HLE(cellAudio, cellAudioPortOpen) {
    u32 param = ARG32(0);
    u64 nch = vm_r64(param), nblk = vm_r64(param + 8), attr = vm_r64(param + 16);
    u32 lv = vm_r32(param + 24);
    float level;
    memcpy(&level, &lv, 4);
    if ((nch != 2 && nch != 8) || (nblk != 2 && nblk != 4 && nblk != 8 && nblk != 16 && nblk != 32))
        RET(0x80310703);  // CELL_AUDIO_ERROR_PARAM
    std::lock_guard<std::mutex> lk(g_mtx);
    for (u32 p = 0; p < MAX_PORTS; p++) {
        Port& pt = g_ports[p];
        if (pt.open) continue;
        pt = Port();
        pt.open = true;
        pt.channels = (u32)nch;
        pt.blocks = (u32)nblk;
        pt.attr = (u32)attr;
        pt.level = (attr & 0x1000) ? level : 1.0f;  // CELL_AUDIO_PORTATTR_INITLEVEL
        pt.size = pt.channels * pt.blocks * BLOCK_SAMPLES * 4;
        pt.addr = vm::alloc(vm::MAIN, pt.size, 0x10000);
        memset(vm_ptr(pt.addr), 0, pt.size);
        vm_w64(g_index_area + p * 8, 0);
        vm_w32(ARG32(1), p);
        LOGI("cellAudioPortOpen: port %u, %u channels x %u blocks at %08x", p, pt.channels, pt.blocks, pt.addr);
        RET(0);
    }
    RET(0x80310705);  // PORT_FULL
}
HLE(cellAudio, cellAudioGetPortConfig) {
    u32 p = ARG32(0), cfg = ARG32(1);
    if (p >= MAX_PORTS || !g_ports[p].open) RET(0x80310703);
    Port& pt = g_ports[p];
    vm_w32(cfg + 0, g_index_area + p * 8);    // readIndexAddr
    vm_w32(cfg + 4, pt.running ? 2 : 1);      // status: RUN / READY
    vm_w64(cfg + 8, pt.channels);
    vm_w64(cfg + 16, pt.blocks);
    vm_w32(cfg + 24, pt.size);
    vm_w32(cfg + 28, pt.addr);
    RET(0);
}
HLE(cellAudio, cellAudioPortStart) {
    u32 p = ARG32(0);
    if (p >= MAX_PORTS || !g_ports[p].open) RET(0x80310703);
    std::lock_guard<std::mutex> lk(g_mtx);
    g_ports[p].running = true;
    RET(0);
}
HLE(cellAudio, cellAudioPortStop) {
    u32 p = ARG32(0);
    if (p >= MAX_PORTS || !g_ports[p].open) RET(0x80310703);
    std::lock_guard<std::mutex> lk(g_mtx);
    g_ports[p].running = false;
    RET(0);
}
HLE(cellAudio, cellAudioPortClose) {
    u32 p = ARG32(0);
    if (p >= MAX_PORTS || !g_ports[p].open) RET(0x80310703);
    std::lock_guard<std::mutex> lk(g_mtx);
    g_ports[p].open = g_ports[p].running = false;
    RET(0);
}
HLE(cellAudio, cellAudioSetPortLevel) {
    u32 p = ARG32(0);
    if (p >= MAX_PORTS) RET(0x80310703);
    float f = (float)c.f[1].d;
    g_ports[p].level = f;
    RET(0);
}
HLE(cellAudio, cellAudioGetPortTimestamp) {
    // (port, tag, u64* stamp): time at which the block with `tag` played
    vm_w64(ARG32(2), host_time_us());
    RET(0);
}
HLE(cellAudio, cellAudioGetPortBlockTag) {
    u32 p = ARG32(0);
    if (p >= MAX_PORTS || !g_ports[p].open) RET(0x80310703);
    vm_w64(ARG32(2), g_ports[p].tag + ARG32(1));
    RET(0);
}
HLE(cellAudio, cellAudioSetNotifyEventQueue) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_keys.push_back(ARG(0));
    RET(0);
}
HLE(cellAudio, cellAudioSetNotifyEventQueueEx) {
    std::lock_guard<std::mutex> lk(g_mtx);
    g_keys.push_back(ARG(0));
    RET(0);
}
HLE(cellAudio, cellAudioRemoveNotifyEventQueue) {
    std::lock_guard<std::mutex> lk(g_mtx);
    for (size_t i = 0; i < g_keys.size(); i++)
        if (g_keys[i] == ARG(0)) {
            g_keys.erase(g_keys.begin() + i);
            break;
        }
    RET(0);
}
HLE(cellAudio, cellAudioCreateNotifyEventQueue) {
    u64 key = 0x80004d494f323221ull + g_keys.size();
    u32 id;
    s32 r = lv2::equeue_create(&id, 1, key, 32, 0);
    if (r) RET(r);
    vm_w32(ARG32(0), id);
    vm_w64(ARG32(1), key);
    RET(0);
}
HLE(cellAudio, cellAudioCreateNotifyEventQueueEx) {
    u64 key = 0x80004d494f323221ull + g_keys.size();
    u32 id;
    s32 r = lv2::equeue_create(&id, 1, key, 32, 0);
    if (r) RET(r);
    vm_w32(ARG32(0), id);
    vm_w64(ARG32(1), key);
    RET(0);
}
HLE_STUB(cellAudio, cellAudioMiscSetAccessoryVolume)
HLE_STUB(cellAudio, cellAudioSendAck)
HLE_STUB(cellAudio, cellAudioSetPersonalDevice)
HLE_STUB(cellAudio, cellAudioUnsetPersonalDevice)
