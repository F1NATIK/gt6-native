// cellAdec: audio decoding for movies. ATRAC3plus frames (each with an 8-byte header in PAMF streams)
// decode through atrac3p.cpp into 2048 samples per channel; a damaged frame yields silence of the same
// length, so the movie's audio clock still runs.
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"
#include "hle/atrac3p.h"

namespace {

const u32 ERR_SEQ = 0x80610002, ERR_ARG = 0x80610003, ERR_BUSY = 0x80610004, ERR_EMPTY = 0x80610005;
enum : u32 { MSG_AUDONE = 0, MSG_PCMOUT = 1, MSG_SEQDONE = 3 };
const u32 PCM_SLOTS = 16, SLOT_SIZE = 0x20000;  // 2048 samples x 8 channels x 4 bytes x 2 frames

struct Pcm {
    u32 slot, size;
    u32 au_addr, au_size;
    u64 pts, user;
};

struct Adec {
    u32 handle = 0;
    u32 type = 0;
    u32 cb = 0, cb_arg = 0;
    CallbackThread* cbt = nullptr;
    u32 channels = 2, sample_bytes = 4, frame_bytes = 0;
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<Pcm> in, out;
    bool quit = false, end_seq = false;
    u32 pcm = 0, items = 0, next_slot = 0;
    Atrac3pDecoder* dec = nullptr;  // worker only
    int dec_channels = 0;
    u64 next_pts = 0;
    bool restart = false;
    std::thread worker;
};

std::mutex g_mtx;
std::map<u32, Adec*> g_adecs;
u32 g_next = 0x300;

Adec* get(u32 h) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_adecs.find(h);
    return it == g_adecs.end() ? nullptr : it->second;
}

// Number of ATRAC3plus frames in an AU: each frame carries an 8-byte header starting 0x0F 0xD0
// whose low 10 bits of bytes 2-3 give (frame size / 8) - 1.
u32 count_frames(const Adec* a, const u8* p, u32 n) {
    u32 frames = 0, i = 0;
    while (i + 8 <= n && p[i] == 0x0F && p[i + 1] == 0xD0) {
        u32 size = ((((u32)p[i + 2] << 8) | p[i + 3]) & 0x3FF) * 8 + 8;
        frames++;
        i += 8 + size;
    }
    if (!frames && a->frame_bytes) frames = n / a->frame_bytes;
    return frames ? frames : 1;
}

// The frames of an access unit, as big-endian interleaved samples in its PCM slot.
void decode_au(Adec* a, const Pcm& p, u32 frames, u32 out_ch, u32 bytes) {
    static const u8 cfg_channels[8] = {0, 1, 2, 3, 4, 6, 7, 8};
    u8* dst = vm_ptr(a->pcm + p.slot * SLOT_SIZE);
    memset(dst, 0, p.size);
    const u8* d = vm_ptr(p.au_addr);
    u32 at = 0;
    static thread_local float buf[8][2048];
    const u32 per_frame = 2048 * out_ch * bytes;
    for (u32 f = 0; f < frames && (f + 1) * per_frame <= p.size && at + 8 <= p.au_size; f++) {
        if (d[at] != 0x0F || d[at + 1] != 0xD0) return;
        const u32 h = (u32)d[at + 2] << 8 | d[at + 3], size = ((h & 0x3FF) + 1) * 8, ch = cfg_channels[(h >> 10) & 7];
        if (at + 8 + size > p.au_size) return;
        if (!a->dec || a->dec_channels != (int)ch) {
            if (a->dec) atrac3p_close(a->dec);
            a->dec = atrac3p_open(ch);
            a->dec_channels = ch;
        }
        static int warned;
        if (a->dec && atrac3p_decode(a->dec, d + at + 8, size, buf)) {
            // debug: GT6_ADEC_DUMP=<file>: everything decoded, 32-bit float little-endian, one channel after another per frame
            static FILE* dump = getenv("GT6_ADEC_DUMP") ? fopen(getenv("GT6_ADEC_DUMP"), "wb") : nullptr;
            if (dump) {
                fwrite(buf, sizeof(float) * 2048, ch, dump);
                fflush(dump);
            }
            u8* o = dst + f * per_frame;
            for (u32 i = 0; i < 2048; i++)
                for (u32 c = 0; c < out_ch; c++, o += bytes) {
                    const float v = c < ch ? buf[c][i] : 0.0f;
                    if (bytes == 4) {
                        u32 w;
                        memcpy(&w, &v, 4);
                        w = __builtin_bswap32(w);
                        memcpy(o, &w, 4);
                    } else {
                        const float m = bytes == 2 ? 32767.0f : 8388607.0f;
                        const int s = (int)(std::max(-1.0f, std::min(1.0f, v)) * m);
                        for (u32 k = 0; k < bytes; k++) o[k] = (u8)(s >> (8 * (bytes - 1 - k)));
                    }
                }
        } else if (warned++ < 8) {
            LOGW("cellAdec: an ATRAC3plus frame did not decode (%u bytes, %u channels)", size, ch);
        }
        at += 8 + size;
    }
}

void worker(Adec* a) {
    std::unique_lock<std::mutex> lk(a->mtx);
    for (;;) {
        a->cv.wait(lk, [&] { return a->quit || !a->in.empty() || a->end_seq; });
        if (a->quit) return;
        if (a->in.empty() && a->end_seq) {
            a->end_seq = false;
            callback_thread_post(a->cbt, a->cb, {a->handle, MSG_SEQDONE, 0, a->cb_arg});
            continue;
        }
        a->cv.wait(lk, [&] { return a->quit || a->out.size() < PCM_SLOTS - 1; });
        if (a->quit) return;
        Pcm p = a->in.front();
        a->in.pop_front();
        u32 frames = count_frames(a, vm_ptr(p.au_addr), p.au_size);
        p.size = std::min<u32>(frames * 2048 * a->channels * a->sample_bytes, SLOT_SIZE);
        p.slot = a->next_slot++ % PCM_SLOTS;
        // Only some frames carry a time stamp; PCM always reports one, counted on from the last.
        if (p.pts >> 32 != 0xFFFFFFFF) a->next_pts = p.pts;
        p.pts = a->next_pts;
        a->next_pts += frames * 2048 * 90000 / 48000;
        if (a->restart && a->dec) {
            atrac3p_close(a->dec);
            a->dec = nullptr;
        }
        a->restart = false;
        const u32 out_ch = a->channels, bytes = a->sample_bytes;
        lk.unlock();
        decode_au(a, p, frames, out_ch, bytes);
        lk.lock();
        if (a->quit) return;
        a->out.push_back(p);
        callback_thread_post(a->cbt, a->cb, {a->handle, MSG_AUDONE, 0, a->cb_arg});
        callback_thread_post(a->cbt, a->cb, {a->handle, MSG_PCMOUT, 0, a->cb_arg});
    }
}

}  // namespace

// (CellAdecType*, CellAdecAttr*): {workMemSize, adecVerUpper, adecVerLower}
HLE(cellAdec, cellAdecQueryAttr) {
    vm_w32(ARG32(1) + 0, 0x100000);
    vm_w32(ARG32(1) + 4, 0x0007);
    vm_w32(ARG32(1) + 8, 0);
    RET(0);
}
// (CellAdecType*, CellAdecResourceEx*, CellAdecCb* {func, arg}, handle*)
HLE(cellAdec, cellAdecOpenEx) {
    Adec* a = new Adec();
    a->type = vm_r32(ARG32(0));
    a->cb = vm_r32(ARG32(2));
    a->cb_arg = vm_r32(ARG32(2) + 4);
    a->cbt = callback_thread_create("_adec_cb", 1000);
    a->pcm = vm::alloc(vm::MAIN, PCM_SLOTS * SLOT_SIZE, 0x10000);
    a->items = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        a->handle = g_next++;
        g_adecs[a->handle] = a;
    }
    a->worker = std::thread(worker, a);
    vm_w32(ARG32(3), a->handle);
    LOGI("cellAdecOpenEx(type %u) -> %x", a->type, a->handle);
    RET(0);
}
HLE(cellAdec, cellAdecClose) {
    Adec* a = get(ARG32(0));
    if (!a) RET(ERR_ARG);
    {
        std::lock_guard<std::mutex> lk(a->mtx);
        a->quit = true;
        a->cv.notify_all();
    }
    a->worker.join();
    std::lock_guard<std::mutex> lk(g_mtx);
    g_adecs.erase(ARG32(0));
    RET(0);
}
// (handle, param*): ATRAC3plus CellAdecParamAtracX {sampling_freq, ch_config_idx, nch_out, nbytes,
//  extra_config_data[4], bw_pcm, downmix_flag, ATS_header_flag}
HLE(cellAdec, cellAdecStartSeq) {
    Adec* a = get(ARG32(0));
    if (!a) RET(ERR_ARG);
    u32 p = ARG32(1);
    std::lock_guard<std::mutex> lk(a->mtx);
    if (p) {
        u32 nch = vm_r32(p + 8), bw = vm_r32(p + 20);
        if (nch >= 1 && nch <= 8) a->channels = nch;
        a->sample_bytes = (bw & 0x7F) == 2 ? 2 : (bw & 0x7F) == 3 ? 3 : 4;
        a->frame_bytes = vm_r32(p + 12);
    }
    a->in.clear();
    a->out.clear();
    a->restart = true;
    LOGI("cellAdecStartSeq(%x): %u channels, %u-byte samples, %u-byte frames", a->handle, a->channels,
         a->sample_bytes, a->frame_bytes);
    RET(0);
}
HLE(cellAdec, cellAdecEndSeq) {
    Adec* a = get(ARG32(0));
    if (!a) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(a->mtx);
    a->end_seq = true;
    a->cv.notify_all();
    RET(0);
}
// (handle, CellAdecAuInfo* {startAddr, size, pts{upper, lower}, u64 userData})
HLE(cellAdec, cellAdecDecodeAu) {
    Adec* a = get(ARG32(0));
    if (!a) RET(ERR_ARG);
    u32 au = ARG32(1);
    Pcm p{};
    p.au_addr = vm_r32(au);
    p.au_size = vm_r32(au + 4);
    p.pts = (u64)vm_r32(au + 8) << 32 | vm_r32(au + 12);
    p.user = vm_r64(au + 16);
    std::lock_guard<std::mutex> lk(a->mtx);
    if (a->in.size() >= 32) RET(ERR_BUSY);
    a->in.push_back(p);
    a->cv.notify_all();
    RET(0);
}
// (handle, const CellAdecPcmItem** item)
HLE(cellAdec, cellAdecGetPcmItem) {
    Adec* a = get(ARG32(0));
    if (!a) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(a->mtx);
    if (a->out.empty()) RET(ERR_EMPTY);
    const Pcm& p = a->out.front();
    // CellAdecPcmItem {pcmHandle, status, startAddr, size, CellAdecAuInfo auInfo, pcmAttr*}
    u32 it = a->items + (p.slot % PCM_SLOTS) * 0x100, attr = it + 0x80;
    memset(vm_ptr(it), 0, 0x100);
    vm_w32(it + 0, p.slot);
    vm_w32(it + 8, a->pcm + p.slot * SLOT_SIZE);
    vm_w32(it + 12, p.size);
    vm_w32(it + 16, p.au_addr);
    vm_w32(it + 20, p.au_size);
    vm_w32(it + 24, (u32)(p.pts >> 32));
    vm_w32(it + 28, (u32)p.pts);
    vm_w64(it + 32, p.user);
    vm_w32(it + 40, attr);
    // CellAdecAtracXInfo {samplingFreq, channelConfigIndex, nbytes}
    vm_w32(attr + 0, 48000);
    vm_w32(attr + 4, a->channels == 6 ? 6 : a->channels == 8 ? 7 : a->channels);
    vm_w32(attr + 8, a->frame_bytes);
    if (ARG32(1)) vm_w32(ARG32(1), it);
    RET(0);
}
// (handle, out buffer): copies the oldest PCM block and releases it
HLE(cellAdec, cellAdecGetPcm) {
    Adec* a = get(ARG32(0));
    if (!a) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(a->mtx);
    if (a->out.empty()) RET(ERR_EMPTY);
    Pcm p = a->out.front();
    a->out.pop_front();
    a->cv.notify_all();
    if (ARG32(1)) memcpy(vm_ptr(ARG32(1)), vm_ptr(a->pcm + p.slot * SLOT_SIZE), p.size);
    RET(0);
}
