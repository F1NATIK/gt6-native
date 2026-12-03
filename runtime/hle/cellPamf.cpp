// cellPamf: PAMF movie container headers (header, stream table, entry point tables).
// Header layout (big-endian): "PAMF" "0041", data offset/size in 2048-byte units at 0x08/0x0C,
// presentation start/end PTS at 0x56/0x5C (16-bit high + 32-bit low), mux rate bound at 0x62,
// stream count at 0x6D, 48-byte stream entries from 0x88 (type, fid major/minor, EP table offset
// and count, 32 bytes of codec info); EP entries are 12 bytes.
#include "core/hle.h"

namespace {

const u32 ERR_STREAM_NOT_FOUND = 0x80610501, ERR_INVALID_PAMF = 0x80610502, ERR_INVALID_ARG = 0x80610503,
          ERR_UNKNOWN_TYPE = 0x80610504, ERR_EP_NOT_FOUND = 0x80610507;
const u32 MAGIC = 0x50414D46;

// CELL_PAMF_STREAM_TYPE_*: AVC 0, M2V 1, ATRAC3PLUS 2, PAMF_LPCM 3, AC3 4, USER_DATA 5, VIDEO 20, AUDIO 21
int stream_type(u8 code) {
    switch (code) {
    case 0x1B: return 0;
    case 0x02: return 1;
    case 0xDC: return 2;
    case 0x80: return 3;
    case 0x81: return 4;
    case 0xDD: return 5;
    default: return -1;
    }
}
bool type_matches(int t, u32 want) {
    if (t < 0) return false;
    if (want == 20) return t == 0 || t == 1;
    if (want == 21) return t == 2 || t == 3 || t == 4;
    return (u32)t == want;
}

// CellPamfReader (opaque to the game): we keep {pamf address, file size, attribute, stream index}.
u32 hdr(u32 self) { return vm_r32(self); }
u32 count(u32 self) { return vm_r8(hdr(self) + 0x6D); }
u32 entry(u32 self, u32 i) { return hdr(self) + 0x88 + i * 0x30; }
u32 cur(u32 self) { return vm_r32(self + 12); }

}  // namespace

// (pamf, file size, attribute, u64* header size)
HLE(cellPamf, cellPamfGetHeaderSize2) {
    if (vm_r32(ARG32(0)) != MAGIC) RET(ERR_INVALID_PAMF);
    if (ARG32(3)) vm_w64(ARG32(3), (u64)vm_r32(ARG32(0) + 8) << 11);
    RET(0);
}
HLE(cellPamf, cellPamfGetHeaderSize) {
    if (vm_r32(ARG32(0)) != MAGIC) RET(ERR_INVALID_PAMF);
    if (ARG32(2)) vm_w64(ARG32(2), (u64)vm_r32(ARG32(0) + 8) << 11);
    RET(0);
}
// (pamf, file size, u64* offset, u64* size)
HLE(cellPamf, cellPamfGetStreamOffsetAndSize) {
    if (vm_r32(ARG32(0)) != MAGIC) RET(ERR_INVALID_PAMF);
    if (ARG32(2)) vm_w64(ARG32(2), (u64)vm_r32(ARG32(0) + 8) << 11);
    if (ARG32(3)) vm_w64(ARG32(3), (u64)vm_r32(ARG32(0) + 12) << 11);
    RET(0);
}
HLE(cellPamf, cellPamfVerify) { RET(vm_r32(ARG32(0)) == MAGIC ? 0 : ERR_INVALID_PAMF); }

// (self, pamf, file size, attribute)
HLE(cellPamf, cellPamfReaderInitialize) {
    u32 self = ARG32(0), p = ARG32(1);
    if (vm_r32(p) != MAGIC) RET(ERR_INVALID_PAMF);
    vm_w32(self + 0, p);
    vm_w32(self + 4, ARG32(2));
    vm_w32(self + 8, ARG32(3));
    vm_w32(self + 12, 0);
    LOGI("PAMF %08x: %u streams, %u data sectors", p, vm_r8(p + 0x6D), vm_r32(p + 12));
    RET(0);
}
// CellCodecTimeStamp {u32 upper, u32 lower}
HLE(cellPamf, cellPamfReaderGetPresentationStartTime) {
    vm_w32(ARG32(1), vm_r16(hdr(ARG32(0)) + 0x56));
    vm_w32(ARG32(1) + 4, vm_r32(hdr(ARG32(0)) + 0x58));
    RET(0);
}
HLE(cellPamf, cellPamfReaderGetPresentationEndTime) {
    vm_w32(ARG32(1), vm_r16(hdr(ARG32(0)) + 0x5C));
    vm_w32(ARG32(1) + 4, vm_r32(hdr(ARG32(0)) + 0x5E));
    RET(0);
}
HLE(cellPamf, cellPamfReaderGetMuxRateBound) { RET(vm_r32(hdr(ARG32(0)) + 0x62)); }
HLE(cellPamf, cellPamfReaderGetNumberOfStreams) { RET(count(ARG32(0))); }
HLE(cellPamf, cellPamfReaderGetNumberOfSpecificStreams) {
    u32 self = ARG32(0), n = 0;
    for (u32 i = 0; i < count(self); i++)
        if (type_matches(stream_type(vm_r8(entry(self, i))), ARG32(1))) n++;
    RET(n);
}
HLE(cellPamf, cellPamfReaderSetStreamWithIndex) {
    if (ARG32(1) >= count(ARG32(0))) RET(ERR_INVALID_ARG);
    vm_w32(ARG32(0) + 12, ARG32(1));
    RET(0);
}
// (self, type, index among that type) -> stream index
HLE(cellPamf, cellPamfReaderSetStreamWithTypeAndIndex) {
    u32 self = ARG32(0), k = 0;
    for (u32 i = 0; i < count(self); i++)
        if (type_matches(stream_type(vm_r8(entry(self, i))), ARG32(1)) && k++ == ARG32(2)) {
            vm_w32(self + 12, i);
            RET(i);
        }
    RET(ERR_STREAM_NOT_FOUND);
}
// (self, type, channel): the channel is the filter id minor of the stream
HLE(cellPamf, cellPamfReaderSetStreamWithTypeAndChannel) {
    u32 self = ARG32(0);
    for (u32 i = 0; i < count(self); i++) {
        u32 e = entry(self, i);
        if (type_matches(stream_type(vm_r8(e)), ARG32(1)) && (vm_r8(e + 5) & 0xF) == ARG32(2)) {
            vm_w32(self + 12, i);
            RET(i);
        }
    }
    RET(ERR_STREAM_NOT_FOUND);
}
HLE(cellPamf, cellPamfReaderGetStreamIndex) { RET(cur(ARG32(0))); }
HLE(cellPamf, cellPamfReaderGetStreamTypeAndChannel) {
    u32 e = entry(ARG32(0), cur(ARG32(0)));
    int t = stream_type(vm_r8(e));
    if (t < 0) RET(ERR_UNKNOWN_TYPE);
    if (ARG32(1)) vm_w8(ARG32(1), (u8)t);
    if (ARG32(2)) vm_w8(ARG32(2), vm_r8(e + 5) & 0xF);
    RET(0);
}
// CellCodecEsFilterId {major, minor, supplemental1, supplemental2}
static void es_filter(u32 out, u32 e) {
    int t = stream_type(vm_r8(e));
    vm_w32(out + 0, vm_r8(e + 4));
    vm_w32(out + 4, vm_r8(e + 5));
    vm_w32(out + 8, t == 0 ? 1 : 0);
    vm_w32(out + 12, 0);
}
HLE(cellPamf, cellPamfReaderGetEsFilterId) {
    es_filter(ARG32(1), entry(ARG32(0), cur(ARG32(0))));
    RET(0);
}
// (type, channel, CellCodecEsFilterId*)
HLE(cellPamf, cellPamfStreamTypeToEsFilterId) {
    u32 out = ARG32(2), t = ARG32(0), ch = ARG32(1);
    u32 major = t == 0 || t == 1 || t == 20 ? 0xE0 : 0xBD;
    u32 minor = major == 0xE0 ? ch : (t == 2 || t == 21 ? 0 : t == 3 ? 0x40 : t == 4 ? 0x30 : 0x20) + ch;
    vm_w32(out + 0, major);
    vm_w32(out + 4, minor);
    vm_w32(out + 8, t == 0 ? 1 : 0);
    vm_w32(out + 12, 0);
    RET(0);
}
// (self, info*, size): CellPamfAvcInfo / CellPamfAtrac3plusInfo / ...
HLE(cellPamf, cellPamfReaderGetStreamInfo) {
    u32 e = entry(ARG32(0), cur(ARG32(0))), out = ARG32(1), size = ARG32(2);
    int t = stream_type(vm_r8(e));
    memset(vm_ptr(out), 0, size);
    u32 ci = e + 0x10;  // codec info
    if (t == 0) {
        // {profile, level, frameMbsOnly, videoSignalInfo, frameRate, aspectRatioIdc, u16 sarW, u16 sarH,
        //  u16 width, u16 height, u16 crop l/r/t/b, videoFormat, fullRange, colourDesc, primaries,
        //  transfer, matrix, entropyCoding, deblocking, minSlices, nfw, maxMeanBitrate}
        u8 x2 = vm_r8(ci + 2);
        vm_w8(out + 0, vm_r8(ci + 0));
        vm_w8(out + 1, vm_r8(ci + 1));
        vm_w8(out + 2, (x2 >> 7) & 1);
        vm_w8(out + 3, (x2 >> 6) & 1);
        vm_w8(out + 4, x2 & 0xF);
        vm_w8(out + 5, vm_r8(ci + 3));
        vm_w16(out + 6, 1);
        vm_w16(out + 8, 1);
        vm_w16(out + 10, vm_r16(ci + 8) * 16);
        vm_w16(out + 12, vm_r16(ci + 10) * 16);
        for (int k = 0; k < 4; k++) vm_w16(out + 14 + 2 * k, vm_r16(ci + 12 + 2 * k));
        u8 v = vm_r8(ci + 20);
        vm_w8(out + 22, v >> 5);
        vm_w8(out + 23, (v >> 4) & 1);
        vm_w8(out + 24, (v >> 3) & 1);
        vm_w8(out + 25, vm_r8(ci + 21));
        vm_w8(out + 26, vm_r8(ci + 22));
        vm_w8(out + 27, vm_r8(ci + 23));
        u8 w = vm_r8(ci + 24);
        vm_w8(out + 28, w >> 7);
        vm_w8(out + 29, (w >> 6) & 1);
        vm_w8(out + 30, (w >> 4) & 3);
        vm_w8(out + 31, w & 0xF);
        if (size > 32) vm_w8(out + 32, vm_r8(ci + 25));
    } else if (t == 2) {
        vm_w32(out + 0, 48000);           // samplingFrequency
        vm_w8(out + 4, vm_r8(ci + 2));    // numberOfChannels
    } else if (t == 3) {
        vm_w32(out + 0, 48000);
        vm_w8(out + 4, vm_r8(ci + 2));
        vm_w16(out + 6, vm_r8(ci + 4) == 0x40 ? 24 : 16);  // bitsPerSample
    } else if (t == 4) {
        vm_w32(out + 0, 48000);
        vm_w8(out + 4, vm_r8(ci + 2));
    }
    RET(0);
}

// ---- entry points ---------------------------------------------------------------------------
// CellPamfEpIterator {b8 isPamf, u32 index, u32 num, u32 pCur}
HLE(cellPamf, cellPamfReaderGetNumberOfEp) { RET(vm_r32(entry(ARG32(0), cur(ARG32(0))) + 12)); }
static void ep_iter(u32 it, u32 self, u32 index) {
    u32 e = entry(self, cur(self));
    vm_w32(it + 0, 1);
    vm_w32(it + 4, index);
    vm_w32(it + 8, vm_r32(e + 12));
    vm_w32(it + 12, hdr(self) + vm_r32(e + 8) + index * 12);
}
HLE(cellPamf, cellPamfReaderGetEpIteratorWithIndex) {
    u32 self = ARG32(0), num = vm_r32(entry(self, cur(self)) + 12);
    if (ARG32(1) >= num) RET(ERR_INVALID_ARG);
    ep_iter(ARG32(2), self, ARG32(1));
    RET(0);
}
// (self, CellCodecTimeStamp*, iterator*): last entry point at or before the time stamp
HLE(cellPamf, cellPamfReaderGetEpIteratorWithTimeStamp) {
    u32 self = ARG32(0), e = entry(self, cur(self));
    u32 num = vm_r32(e + 12), table = hdr(self) + vm_r32(e + 8);
    if (!num) RET(ERR_EP_NOT_FOUND);
    u64 want = (u64)vm_r32(ARG32(1)) << 32 | vm_r32(ARG32(1) + 4);
    u32 best = 0;
    for (u32 i = 0; i < num; i++) {
        u64 pts = (u64)vm_r16(table + i * 12 + 2) << 32 | vm_r32(table + i * 12 + 4);
        if (pts > want) break;
        best = i;
    }
    ep_iter(ARG32(2), self, best);
    RET(0);
}
// CellPamfEp {u32 indexN, u32 nThRefPictureOffset, CellCodecTimeStamp pts, u64 rpnOffset}
static void put_ep(u32 out, u32 p) {
    u16 v = vm_r16(p);
    vm_w32(out + 0, (v >> 14) + 1);
    vm_w32(out + 4, (u32)(v & 0x3FFF) << 11);
    vm_w32(out + 8, vm_r16(p + 2));
    vm_w32(out + 12, vm_r32(p + 4));
    vm_w64(out + 16, (u64)vm_r32(p + 8) << 11);
}
HLE(cellPamf, cellPamfEpIteratorGetEp) {
    put_ep(ARG32(1), vm_r32(ARG32(0) + 12));
    RET(0);
}
// (iterator*, steps, CellPamfEp*) -> steps actually moved
HLE(cellPamf, cellPamfEpIteratorMove) {
    u32 it = ARG32(0);
    s32 steps = (s32)ARG32(1);
    s32 index = (s32)vm_r32(it + 4), num = (s32)vm_r32(it + 8);
    s32 target = std::max(0, std::min(num - 1, index + steps));
    vm_w32(it + 12, vm_r32(it + 12) + (target - index) * 12);
    vm_w32(it + 4, (u32)target);
    if (ARG32(2)) put_ep(ARG32(2), vm_r32(it + 12));
    RET((u32)(target - index));
}
