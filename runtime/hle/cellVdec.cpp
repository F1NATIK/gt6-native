// cellVdec (imported as libvdec): AVC decoding with Windows' H.264 decoder (Media Foundation, a
// synchronous transform used directly, no pipeline). Pictures come out in display order, later than
// their access units, as on the PS3. If Windows has no decoder (N editions) pictures stay black.
#define NOMINMAX
#include <windows.h>

#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mftransform.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "core/hle.h"
#include "core/memory.h"
#include "core/ppu_thread.h"

namespace {

const u32 ERR_ARG = 0x80610101, ERR_SEQ = 0x80610102, ERR_BUSY = 0x80610103, ERR_EMPTY = 0x80610104;
enum : u32 { MSG_AUDONE = 0, MSG_PICOUT = 1, MSG_SEQDONE = 2 };
const u32 FRAME_SLOTS = 8;

struct AuIn {
    std::vector<u8> data;
    u64 pts, dts, user;
};
struct Pic {
    u64 pts, dts, user;
    u32 w, h;
    u32 slot;
};

// Bit reader over an RBSP (emulation prevention bytes removed).
struct Bits {
    std::vector<u8> b;
    size_t pos = 0;
    u32 bit() {
        if (pos >= b.size() * 8) return 0;
        u32 v = (b[pos >> 3] >> (7 - (pos & 7))) & 1;
        pos++;
        return v;
    }
    u32 bits(int n) {
        u32 v = 0;
        while (n--) v = v << 1 | bit();
        return v;
    }
    u32 ue() {
        int z = 0;
        while (!bit() && z < 32) z++;
        return z ? ((1u << z) - 1 + bits(z)) : 0;
    }
    s32 se() {
        u32 k = ue();
        return k & 1 ? (s32)((k + 1) / 2) : -(s32)(k / 2);
    }
};

// Coded picture size from a sequence parameter set NAL (without the header byte).
bool parse_sps(const u8* p, size_t n, u32* w, u32* h, bool* frame_mbs_only, double* fps) {
    Bits r;
    for (size_t i = 0; i < n; i++) {
        if (i >= 2 && p[i] == 3 && p[i - 1] == 0 && p[i - 2] == 0) continue;
        r.b.push_back(p[i]);
    }
    u32 profile = r.bits(8);
    r.bits(16);  // constraint flags, level
    r.ue();      // id
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 ||
        profile == 86 || profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134) {
        u32 chroma = r.ue();
        if (chroma == 3) r.bit();
        r.ue();
        r.ue();
        r.bit();
        if (r.bit()) {
            for (int i = 0; i < (chroma == 3 ? 12 : 8); i++)
                if (r.bit()) {
                    int size = i < 6 ? 16 : 64, last = 8, next = 8;
                    for (int j = 0; j < size; j++) {
                        if (next) next = (last + r.se() + 256) % 256;
                        last = next ? next : last;
                    }
                }
        }
    }
    r.ue();  // log2_max_frame_num_minus4
    u32 poc = r.ue();
    if (poc == 0) r.ue();
    else if (poc == 1) {
        r.bit();
        r.se();
        r.se();
        u32 cyc = r.ue();
        for (u32 i = 0; i < cyc && i < 256; i++) r.se();
    }
    r.ue();
    r.bit();
    u32 wmbs = r.ue() + 1, hmaps = r.ue() + 1;
    *frame_mbs_only = r.bit();
    *w = wmbs * 16;
    *h = hmaps * 16 * (*frame_mbs_only ? 1 : 2);
    *fps = 0;
    if (!*frame_mbs_only) r.bit();
    r.bit();
    if (r.bit()) r.ue(), r.ue(), r.ue(), r.ue();  // cropping
    if (r.bit()) {                                // VUI: as far as its timing info
        if (r.bit() && r.bits(8) == 255) r.bits(32);
        if (r.bit()) r.bit();
        if (r.bit()) {
            r.bits(4);
            if (r.bit()) r.bits(24);
        }
        if (r.bit()) r.ue(), r.ue();
        if (r.bit()) {
            u32 tick = r.bits(32), scale = r.bits(32);
            if (tick) *fps = scale / 2.0 / tick;
        }
    }
    return *w >= 16 && *w <= 4096 && *h >= 16 && *h <= 4096;
}

struct Vdec {
    u32 handle = 0;
    u32 cb = 0, cb_arg = 0;
    CallbackThread* cbt = nullptr;
    std::mutex mtx;
    std::condition_variable cv;
    std::deque<AuIn> in;
    std::deque<Pic> out;
    bool quit = false, end_seq = false, flush = false;
    u32 w = 1920, h = 1088;
    bool frame_mbs_only = true;
    u32 frames = 0;      // guest memory for decoded frames (YUV 4:2:0, FRAME_SLOTS of them)
    u32 frame_size = 0;  // bytes per slot
    u32 next_slot = 0;
    u32 items = 0;  // guest memory: picture items + AVC info
    std::thread worker;
    // the decoder (touched by the worker only)
    IMFTransform* mft = nullptr;
    DWORD out_size = 0, out_align = 0;  // what its output buffers must be
    u32 coded_w = 0, coded_h = 0, crop_x = 0, crop_y = 0;
    bool mft_failed = false;
    struct AuTimes {
        u64 pts, dts, user;
    };
    std::map<s64, AuTimes> au_times;  // of the access units not out yet, by a running number
    s64 au_counter = 0;
    u8 frame_rate_code = 0x86;
    double next_pts = 0;
};

std::mutex g_mtx;
std::map<u32, Vdec*> g_vdecs;
u32 g_next = 0x200;

Vdec* get(u32 h) {
    std::lock_guard<std::mutex> lk(g_mtx);
    auto it = g_vdecs.find(h);
    return it == g_vdecs.end() ? nullptr : it->second;
}

const GUID CLSID_H264Decoder = {0x62CE7E72, 0x4C71, 0x4D20, {0xB1, 0x5D, 0x45, 0x28, 0x31, 0xA8, 0x7D, 0x9D}};

// The output side: NV12, and the frame size it comes with.
bool mft_set_output(Vdec* v) {
    for (DWORD i = 0;; i++) {
        IMFMediaType* t = nullptr;
        if (FAILED(v->mft->GetOutputAvailableType(0, i, &t))) return false;
        GUID sub{};
        t->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub != MFVideoFormat_NV12) {
            t->Release();
            continue;
        }
        HRESULT hr = v->mft->SetOutputType(0, t, 0);
        t->Release();
        if (FAILED(hr)) return false;
        break;
    }
    IMFMediaType* t = nullptr;
    if (FAILED(v->mft->GetOutputCurrentType(0, &t))) return false;
    UINT32 fw = 0, fh = 0;
    MFGetAttributeSize(t, MF_MT_FRAME_SIZE, &fw, &fh);
    v->coded_w = fw;
    v->coded_h = fh;
    v->crop_x = v->crop_y = 0;
    v->w = fw;
    v->h = fh;
    MFVideoArea area{};
    if (SUCCEEDED(t->GetBlob(MF_MT_MINIMUM_DISPLAY_APERTURE, (UINT8*)&area, sizeof(area), nullptr)) && area.Area.cx > 0) {
        v->crop_x = area.OffsetX.value;
        v->crop_y = area.OffsetY.value;
        v->w = area.Area.cx;
        v->h = area.Area.cy;
    }
    t->Release();
    MFT_OUTPUT_STREAM_INFO info{};
    v->mft->GetOutputStreamInfo(0, &info);
    v->out_size = info.cbSize ? info.cbSize : fw * fh * 2;
    v->out_align = info.cbAlignment > 1 ? std::max<DWORD>(info.cbAlignment - 1, MF_64_BYTE_ALIGNMENT) : MF_64_BYTE_ALIGNMENT;
    LOGI("cellVdec: decoding %ux%u, picture %ux%u", fw, fh, v->w, v->h);
    return true;
}

bool mft_open(Vdec* v) {
    if (v->mft) return true;
    if (v->mft_failed) return false;
    v->mft_failed = true;
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(CoCreateInstance(CLSID_H264Decoder, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&v->mft)))) {
        LOGW("cellVdec: Windows has no H.264 decoder, movies stay black");
        return false;
    }
    IMFMediaType* t = nullptr;
    MFCreateMediaType(&t);
    t->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    t->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
    HRESULT hr = v->mft->SetInputType(0, t, 0);
    t->Release();
    if (FAILED(hr) || !mft_set_output(v)) {
        LOGW("cellVdec: the H.264 decoder refused the formats (%08x)", (u32)hr);
        v->mft->Release();
        v->mft = nullptr;
        return false;
    }
    v->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    v->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    v->mft_failed = false;
    return true;
}

// One decoded frame into the next free slot, cropped, as planar 4:2:0, and reported. Called and returns
// with the lock held; false when closing.
bool emit_picture(Vdec* v, std::unique_lock<std::mutex>& lk, const u8* y, const u8* uv, u32 pitch, s64 time) {
    v->cv.wait(lk, [&] { return v->quit || v->flush || v->out.size() < FRAME_SLOTS - 1; });
    if (v->quit) return false;
    if (v->flush) return true;
    u32 need = v->w * v->h * 3 / 2;
    if (need > v->frame_size) {
        v->frame_size = (need + 0xFFFF) & ~0xFFFFu;
        v->frames = vm::alloc(vm::MAIN, v->frame_size * FRAME_SLOTS, 0x10000);
    }
    Pic p{~0ull, ~0ull, 0, v->w, v->h, v->next_slot++ % FRAME_SLOTS};
    auto t = v->au_times.find(time);
    if (t != v->au_times.end()) {
        p.pts = t->second.pts;
        p.dts = t->second.dts;
        p.user = t->second.user;
        v->au_times.erase(t);
    }
    // Only some access units carry a time stamp; a picture always reports one, counted on from the last.
    static const double rates[8] = {24000 / 1001.0, 24, 25, 30000 / 1001.0, 30, 50, 60000 / 1001.0, 60};
    if (p.pts >> 32 != 0xFFFFFFFF) v->next_pts = (double)p.pts;
    p.pts = (u64)v->next_pts;
    v->next_pts += 90000.0 / rates[v->frame_rate_code & 7];
    u8* f = vm_ptr(v->frames + p.slot * v->frame_size);
    const u32 cw = v->w / 2, ch = v->h / 2;
    for (u32 r = 0; r < v->h; r++) memcpy(f + r * v->w, y + (r + v->crop_y) * pitch + v->crop_x, v->w);
    u8* fu = f + v->w * v->h;
    u8* fv = fu + cw * ch;
    for (u32 r = 0; r < ch; r++) {
        const u8* c = uv + (r + v->crop_y / 2) * pitch + (v->crop_x & ~1u);
        for (u32 i = 0; i < cw; i++) {
            fu[r * cw + i] = c[i * 2];
            fv[r * cw + i] = c[i * 2 + 1];
        }
    }
    v->out.push_back(p);
    callback_thread_post(v->cbt, v->cb, {v->handle, MSG_PICOUT, 0, v->cb_arg});
    static u32 pictures;
    if (!(pictures++ % 512)) LOGI("cellVdec: picture %u, pts %llx, frame rate code %x", pictures, (unsigned long long)p.pts, v->frame_rate_code);
    return true;
}

// Takes every frame the decoder has ready. Lock held on entry and exit, released while decoding.
bool drain_output(Vdec* v, std::unique_lock<std::mutex>& lk) {
    for (;;) {
        lk.unlock();
        // a sample of its own each time: the decoder holds on to what it was given, and fails on seeing it again
        IMFMediaBuffer* out = nullptr;
        IMFSample* out_sample = nullptr;
        MFCreateAlignedMemoryBuffer(v->out_size, v->out_align, &out);
        MFCreateSample(&out_sample);
        out_sample->AddBuffer(out);
        out->Release();
        MFT_OUTPUT_DATA_BUFFER od{};
        od.pSample = out_sample;
        DWORD status = 0;
        HRESULT hr = v->mft->ProcessOutput(0, 1, &od, &status);
        if (od.pEvents) od.pEvents->Release();
        if (FAILED(hr)) out_sample->Release();
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            bool ok = mft_set_output(v);
            lk.lock();
            if (!ok) return false;
            continue;
        }
        if (FAILED(hr)) {  // MF_E_TRANSFORM_NEED_MORE_INPUT, or a damaged stream
            static int warned;
            if (hr != MF_E_TRANSFORM_NEED_MORE_INPUT && (warned++ % 256) < 2) LOGW("cellVdec: decoder output failed (%08x), %d times", (u32)hr, warned);
            lk.lock();
            return true;
        }
        LONGLONG time = 0;
        od.pSample->GetSampleTime(&time);
        IMFMediaBuffer* buf = nullptr;
        od.pSample->ConvertToContiguousBuffer(&buf);
        BYTE* data = nullptr;
        DWORD len = 0;
        const bool have = buf && SUCCEEDED(buf->Lock(&data, nullptr, &len));
        lk.lock();
        bool ok = true;
        if (have) {
            ok = emit_picture(v, lk, data, data + (size_t)v->coded_w * v->coded_h, v->coded_w, time);
            buf->Unlock();
        }
        if (buf) buf->Release();
        out_sample->Release();
        if (!ok) return false;
    }
}

void worker(Vdec* v) {
    std::unique_lock<std::mutex> lk(v->mtx);
    for (;;) {
        v->cv.wait(lk, [&] { return v->quit || !v->in.empty() || v->end_seq || v->flush; });
        if (v->quit) break;
        if (v->flush) {  // a new sequence: what the decoder still holds goes
            v->flush = false;
            if (v->mft) {
                lk.unlock();
                v->mft->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);
                v->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
                lk.lock();
            }
            v->au_times.clear();
            continue;
        }
        if (v->in.empty() && v->end_seq) {
            v->end_seq = false;
            if (v->mft) {
                lk.unlock();
                v->mft->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
                lk.lock();
                if (!drain_output(v, lk)) break;
                lk.unlock();
                v->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
                lk.lock();
            }
            callback_thread_post(v->cbt, v->cb, {v->handle, MSG_SEQDONE, 0, v->cb_arg});
            continue;
        }
        AuIn au = std::move(v->in.front());
        v->in.pop_front();
        // the SPS tells the scan type (a picture item field)
        for (size_t i = 0; i + 4 < au.data.size(); i++)
            if (au.data[i] == 0 && au.data[i + 1] == 0 && au.data[i + 2] == 1 && (au.data[i + 3] & 0x1F) == 7) {
                u32 w, h;
                bool fmo;
                double fps;
                if (parse_sps(au.data.data() + i + 4, au.data.size() - i - 4, &w, &h, &fmo, &fps)) {
                    v->frame_mbs_only = fmo;
                    if (!v->mft) v->w = w, v->h = h;
                    // CELL_VDEC_AVC_FRC_*: 24000/1001, 24, 25, 30000/1001, 30, 50, 60000/1001, 60
                    static const double rates[8] = {23.976, 24, 25, 29.97, 30, 50, 59.94, 60};
                    for (int k = 0; k < 8; k++)
                        if (fps > 0 && std::abs(fps - rates[k]) < 0.02) v->frame_rate_code = (u8)(0x80 + k);
                }
                break;
            }
        lk.unlock();
        bool decoding = mft_open(v);
        lk.lock();
        if (!decoding) {  // no decoder: a black picture per access unit
            std::vector<u8> y(v->w * v->h, 16), uv(v->w * v->h / 2, 128);
            v->coded_w = v->w;
            v->coded_h = v->h;
            const s64 id = ++v->au_counter;
            v->au_times[id] = {au.pts, au.dts, au.user};
            if (!emit_picture(v, lk, y.data(), uv.data(), v->w, id)) break;
            callback_thread_post(v->cbt, v->cb, {v->handle, MSG_AUDONE, 0, v->cb_arg});
            continue;
        }
        const s64 id = ++v->au_counter;
        v->au_times[id] = {au.pts, au.dts, au.user};
        if (v->au_times.size() > 256) v->au_times.erase(v->au_times.begin());  // never came out
        lk.unlock();
        IMFMediaBuffer* buf = nullptr;
        IMFSample* sample = nullptr;
        MFCreateMemoryBuffer((DWORD)au.data.size(), &buf);
        BYTE* dst = nullptr;
        buf->Lock(&dst, nullptr, nullptr);
        memcpy(dst, au.data.data(), au.data.size());
        buf->Unlock();
        buf->SetCurrentLength((DWORD)au.data.size());
        MFCreateSample(&sample);
        sample->AddBuffer(buf);
        buf->Release();
        sample->SetSampleTime(id);  // the decoder hands it back with the picture
        HRESULT hr = v->mft->ProcessInput(0, sample, 0);
        lk.lock();
        bool ok = true;
        while (hr == MF_E_NOTACCEPTING && ok) {
            ok = drain_output(v, lk);
            lk.unlock();
            hr = v->mft->ProcessInput(0, sample, 0);
            lk.lock();
        }
        sample->Release();
        if (ok) ok = drain_output(v, lk);
        if (!ok) break;
        if (FAILED(hr)) LOGW("cellVdec: decoder refused an access unit (%08x)", (u32)hr);
        callback_thread_post(v->cbt, v->cb, {v->handle, MSG_AUDONE, 0, v->cb_arg});
    }
    lk.unlock();
    if (v->mft) {
        v->mft->ProcessMessage(MFT_MESSAGE_NOTIFY_END_STREAMING, 0);
        v->mft->Release();
    }
}

}  // namespace

// (CellVdecTypeEx*, CellVdecAttr*): {memSize, cmdDepth, decoderVerUpper, decoderVerLower}
HLE(libvdec, cellVdecQueryAttrEx) {
    vm_w32(ARG32(1) + 0, 0x100000);
    vm_w32(ARG32(1) + 4, 4);
    vm_w32(ARG32(1) + 8, 0x00020000);
    vm_w32(ARG32(1) + 12, 0);
    RET(0);
}
// (CellVdecTypeEx*, CellVdecResourceEx*, CellVdecCb* {func, arg}, handle*)
HLE(libvdec, cellVdecOpenEx) {
    Vdec* v = new Vdec();
    v->cb = vm_r32(ARG32(2));
    v->cb_arg = vm_r32(ARG32(2) + 4);
    v->cbt = callback_thread_create("_vdec_cb", 1000);
    v->items = vm::alloc(vm::MAIN, 0x10000, 0x10000);
    {
        std::lock_guard<std::mutex> lk(g_mtx);
        v->handle = g_next++;
        g_vdecs[v->handle] = v;
    }
    v->worker = std::thread(worker, v);
    vm_w32(ARG32(3), v->handle);
    LOGI("cellVdecOpenEx(codec %u) -> %x", vm_r32(ARG32(0)), v->handle);
    RET(0);
}
HLE(libvdec, cellVdecClose) {
    Vdec* v = get(ARG32(0));
    if (!v) RET(ERR_ARG);
    {
        std::lock_guard<std::mutex> lk(v->mtx);
        v->quit = true;
        v->cv.notify_all();
    }
    v->worker.join();
    std::lock_guard<std::mutex> lk(g_mtx);
    g_vdecs.erase(ARG32(0));
    RET(0);
}
HLE(libvdec, cellVdecStartSeq) {
    Vdec* v = get(ARG32(0));
    if (!v) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(v->mtx);
    // GT6's movie player restarts the sequence when a movie is stopped early, then waits for an AU_DONE for every
    // access unit it fed (f_00fd6efc). Ones dropped here must still report, or it waits on the GT logo for ever.
    for (size_t i = 0; i < v->in.size(); i++) callback_thread_post(v->cbt, v->cb, {v->handle, MSG_AUDONE, 0, v->cb_arg});
    v->in.clear();
    v->out.clear();
    v->end_seq = false;
    v->flush = true;
    v->cv.notify_all();
    RET(0);
}
HLE(libvdec, cellVdecEndSeq) {
    Vdec* v = get(ARG32(0));
    if (!v) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(v->mtx);
    v->end_seq = true;
    v->cv.notify_all();
    RET(0);
}
// (handle, mode, CellVdecAuInfo* {startAddr, size, pts, dts, u64 userData, u64 codecSpecificData})
HLE(libvdec, cellVdecDecodeAu) {
    Vdec* v = get(ARG32(0));
    if (!v) RET(ERR_ARG);
    u32 a = ARG32(2);
    AuIn au;
    u32 addr = vm_r32(a), size = vm_r32(a + 4);
    au.data.assign(vm_ptr(addr), vm_ptr(addr) + size);
    au.pts = (u64)vm_r32(a + 8) << 32 | vm_r32(a + 12);
    au.dts = (u64)vm_r32(a + 16) << 32 | vm_r32(a + 20);
    au.user = vm_r64(a + 24);
    {  // debug: GT6_VDEC_LOG=<n>: the first n access units
        static const int log_n = getenv("GT6_VDEC_LOG") ? atoi(getenv("GT6_VDEC_LOG")) : 0;
        static int logged;
        if (logged < log_n) {
            logged++;
            std::string nals;
            for (u32 i = 0; i + 3 < size; i++) {
                const u8* d = vm_ptr(addr + i);
                if (d[0] || d[1] || d[2] != 1) continue;
                char b[32];
                snprintf(b, sizeof(b), " %d", d[3] & 0x1F);
                nals += b;
                if ((d[3] & 0x1F) == 9 && i + 4 < size) {
                    snprintf(b, sizeof(b), "(%x)", d[4] >> 5);
                    nals += b;
                }
                if (nals.size() > 120) break;
                i += 3;
            }
            LOGI("vdec au %d: mode %u, %u bytes, pts %08x%08x, queued %zu, nals:%s", logged, ARG32(1), size, vm_r32(a + 8), vm_r32(a + 12),
                 v->in.size(), nals.c_str());
        }
        static u32 mode_count[4], total;
        mode_count[ARG32(1) & 3]++;
        if (!(++total % 2048)) LOGI("vdec: %u access units, modes %u %u %u", total, mode_count[0], mode_count[1], mode_count[2]);
    }
    std::lock_guard<std::mutex> lk(v->mtx);
    if (v->in.size() >= 16) RET(ERR_BUSY);
    v->in.push_back(std::move(au));
    v->cv.notify_all();
    RET(0);
}
// (handle, const CellVdecPicItem** item)
HLE(libvdec, cellVdecGetPicItem) {
    Vdec* v = get(ARG32(0));
    if (!v) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(v->mtx);
    if (v->out.empty()) RET(ERR_EMPTY);
    const Pic& p = v->out.front();
    // CellVdecPicItem {codecType, startAddr, size, auNum, auPts[2], auDts[2], u64 auUserData[2], status, attr, picInfo}
    u32 it = v->items + (p.slot % FRAME_SLOTS) * 0x200, info = it + 0x80;
    memset(vm_ptr(it), 0, 0x200);
    vm_w32(it + 0, 1);  // CELL_VDEC_CODEC_TYPE_AVC
    vm_w32(it + 4, v->frames + p.slot * v->frame_size);
    vm_w32(it + 8, p.w * p.h * 3 / 2);
    vm_w8(it + 12, 1);
    vm_w32(it + 16, (u32)(p.pts >> 32));
    vm_w32(it + 20, (u32)p.pts);
    vm_w32(it + 24, 0xFFFFFFFF);
    vm_w32(it + 28, 0xFFFFFFFF);
    vm_w32(it + 32, (u32)(p.dts >> 32));
    vm_w32(it + 36, (u32)p.dts);
    vm_w32(it + 40, 0xFFFFFFFF);
    vm_w32(it + 44, 0xFFFFFFFF);
    vm_w64(it + 48, p.user);
    vm_w32(it + 72, info);
    // CellVdecAvcInfo {u16 width, u16 height, pictureType[2], idr, aspect_ratio_idc, u16 sar_h, u16 sar_w,
    //  pic_struct, pad, s16 poc[2], vui, frame_mbs_only, ..., frameRateCode @28, ...}
    vm_w16(info + 0, (u16)p.w);
    vm_w16(info + 2, (u16)p.h);
    vm_w8(info + 7, 1);
    vm_w16(info + 8, 1);
    vm_w16(info + 10, 1);
    vm_w8(info + 19, v->frame_mbs_only ? 1 : 0);
    vm_w8(info + 27, 1);     // timing info present
    vm_w8(info + 28, v->frame_rate_code);
    if (ARG32(1)) vm_w32(ARG32(1), it);
    RET(0);
}
// (handle, CellVdecPicFormat* {formatType, colorMatrixType, u8 alpha}, out buffer)
HLE(libvdec, cellVdecGetPicture) {
    Vdec* v = get(ARG32(0));
    if (!v) RET(ERR_ARG);
    std::lock_guard<std::mutex> lk(v->mtx);
    if (v->out.empty()) RET(ERR_EMPTY);
    Pic p = v->out.front();
    v->out.pop_front();
    v->cv.notify_all();
    u32 fmt = vm_r32(ARG32(1)), matrix = vm_r32(ARG32(1) + 4), out = ARG32(2);
    u8 alpha = vm_r8(ARG32(1) + 8);
    if (!out) RET(0);
    static bool logged;
    if (!logged) {
        logged = true;
        LOGI("cellVdecGetPicture: format %u, matrix %u, %ux%u", fmt, matrix, p.w, p.h);
    }
    const u8* y = vm_ptr(v->frames + p.slot * v->frame_size);
    const u32 cw = p.w / 2, ch = p.h / 2;
    const u8* cb = y + p.w * p.h;
    const u8* cr = cb + cw * ch;
    u8* d = vm_ptr(out);
    switch (fmt) {
    case 3:  // YUV420 planar
        memcpy(d, y, p.w * p.h * 3 / 2);
        break;
    case 2:  // UYVY 4:2:2
        for (u32 r = 0; r < p.h; r++)
            for (u32 x = 0; x < p.w / 2; x++) {
                const u32 c = (r / 2) * cw + x;
                *d++ = cb[c];
                *d++ = y[r * p.w + x * 2];
                *d++ = cr[c];
                *d++ = y[r * p.w + x * 2 + 1];
            }
        break;
    default: {  // ARGB32 (0) / RGBA32 (1), limited range to full (matrix 0 BT.601, 1 BT.709)
        const int rv = matrix ? 459 : 409, gu = matrix ? 55 : 100, gv = matrix ? 136 : 208, bu = matrix ? 541 : 516;
        const auto clamp8 = [](int c) { return (u8)(c < 0 ? 0 : c > 255 ? 255 : c); };
        for (u32 r = 0; r < p.h; r++)
            for (u32 x = 0; x < p.w; x++) {
                const u32 c = (r / 2) * cw + x / 2;
                const int yy = 298 * ((int)y[r * p.w + x] - 16) + 128, u = (int)cb[c] - 128, w = (int)cr[c] - 128;
                const u8 R = clamp8((yy + rv * w) >> 8), G = clamp8((yy - gu * u - gv * w) >> 8), B = clamp8((yy + bu * u) >> 8);
                if (fmt == 0) {
                    d[0] = alpha, d[1] = R, d[2] = G, d[3] = B;
                } else {
                    d[0] = R, d[1] = G, d[2] = B, d[3] = alpha;
                }
                d += 4;
            }
        break;
    }
    }
    RET(0);
}
