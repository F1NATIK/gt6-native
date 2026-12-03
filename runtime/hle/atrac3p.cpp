// ATRAC3plus decoding for cellAdec: FFmpeg's bitstream parser, DSP and tables (third_party/atrac3plus,
// LGPL 2.1+), compiled here with a small shim; this file gives them their transforms and the frame loop.
#include "hle/atrac3p.h"

#include <malloc.h>
#include <mutex>

#include "../third_party/atrac3plus/ffmpeg_shim.h"

#pragma clang diagnostic ignored "-Wc++11-narrowing"  // (FFmpeg's tables are C)
#pragma clang diagnostic ignored "-Wreserved-user-defined-literal"

struct AVTXContext {
    float scale;
};
float ff_sine_64[64], ff_sine_128[128];
void ff_init_ff_sine_windows(int bits) {
    const int n = 1 << bits;
    float* w = bits == 6 ? ff_sine_64 : ff_sine_128;
    for (int i = 0; i < n; i++) w[i] = (float)sin((i + 0.5) * (M_PI / (2.0 * n)));
}

#include "../third_party/atrac3plus/atrac.c"
#include "../third_party/atrac3plus/atrac3plus.c"
#include "../third_party/atrac3plus/atrac3plusdsp.c"

namespace {

void fmul(float* d, const float* a, const float* b, int n) { for (int i = 0; i < n; i++) d[i] = a[i] * b[i]; }
void fmul_scalar(float* d, const float* s, float m, int n) { for (int i = 0; i < n; i++) d[i] = s[i] * m; }
void fmac_scalar(float* d, const float* s, float m, int n) { for (int i = 0; i < n; i++) d[i] += s[i] * m; }
void fmul_reverse(float* d, const float* a, const float* b, int n) { for (int i = 0; i < n; i++) d[i] = a[i] * b[n - 1 - i]; }

// The inverse MDCT's half output: y[i] = -scale * sum X[k] cos(pi/(4N) (2k+1)(2N+2i+1)), i and k < N. A plain
// matrix: N is 128 and 16 here, so this is a small cost at 23 frames a second.
float g_cos128[128][128], g_cos16[16][16];
void tx_ipqf(AVTXContext* s, void* out_, void* in_, ptrdiff_t) {
    const float* in = (const float*)in_;
    float* out = (float*)out_;
    for (int i = 0; i < 16; i++) {
        float sum = 0;
        for (int k = 0; k < 16; k++) sum += in[k] * g_cos16[i][k];
        out[i] = -s->scale * sum;
    }
}
void tx_mdct_full(AVTXContext* s, void* out_, void* in_, ptrdiff_t) {
    const float* in = (const float*)in_;
    float* out = (float*)out_;
    for (int i = 0; i < 128; i++) {
        float sum = 0;
        for (int k = 0; k < 128; k++) sum += in[k] * g_cos128[i][k];
        out[64 + i] = -s->scale * sum;
    }
    for (int i = 0; i < 64; i++) {
        out[i] = -out[128 - i - 1];
        out[256 - i - 1] = out[128 + i];
    }
}

std::once_flag g_once;
void init_static() {
    for (int i = 0; i < 128; i++)
        for (int k = 0; k < 128; k++) g_cos128[i][k] = (float)cos(M_PI / (4.0 * 128) * (2 * k + 1) * (2 * 128 + 2 * i + 1));
    for (int i = 0; i < 16; i++)
        for (int k = 0; k < 16; k++) g_cos16[i][k] = (float)cos(M_PI / (4.0 * 16) * (2 * k + 1) * (2 * 16 + 2 * i + 1));
    ff_atrac3p_init_vlcs();
    ff_atrac3p_init_dsp_static();
}

struct ATRAC3PContext {
    GetBitContext gb;
    AVFloatDSPContext* fdsp;
    DECLARE_ALIGNED(32, float, samples)[2][ATRAC3P_FRAME_SAMPLES];
    DECLARE_ALIGNED(32, float, mdct_buf)[2][ATRAC3P_FRAME_SAMPLES];
    DECLARE_ALIGNED(32, float, time_buf)[2][ATRAC3P_FRAME_SAMPLES];
    DECLARE_ALIGNED(32, float, outp_buf)[2][ATRAC3P_FRAME_SAMPLES];
    AtracGCContext gainc_ctx;
    AVTXContext* mdct_ctx;
    av_tx_fn mdct_fn;
    AVTXContext* ipqf_dct_ctx;
    av_tx_fn ipqf_dct_fn;
    Atrac3pChanUnitCtx* ch_units;
    int num_channel_blocks;
    uint8_t channel_blocks[5];
    const uint8_t* channel_map;
};

#include "../third_party/atrac3plus/atrac3plus_recon.inc"

const uint8_t k_map[8][8] = {{0}, {0, 1}, {0, 1, 2}, {0, 1, 2, 3}, {0}, {0, 1, 2, 4, 5, 3}, {0, 1, 2, 4, 5, 6, 3}, {0, 1, 2, 4, 5, 6, 7, 3}};

}  // namespace

struct Atrac3pDecoder {
    ATRAC3PContext c;
    AVFloatDSPContext dsp;
    AVTXContext mdct, ipqf;
    AVCodecContext avctx;
    Atrac3pChanUnitCtx units[5];
};

Atrac3pDecoder* atrac3p_open(int channels) {
    // the channel blocks of each channel count (from the ATRAC3plus channel configurations)
    static const uint8_t blocks[9][5] = {{0}, {CH_UNIT_MONO}, {CH_UNIT_STEREO}, {CH_UNIT_STEREO, CH_UNIT_MONO}, {CH_UNIT_STEREO, CH_UNIT_MONO, CH_UNIT_MONO}, {0},
                                         {CH_UNIT_STEREO, CH_UNIT_MONO, CH_UNIT_STEREO, CH_UNIT_MONO},
                                         {CH_UNIT_STEREO, CH_UNIT_MONO, CH_UNIT_STEREO, CH_UNIT_MONO, CH_UNIT_MONO},
                                         {CH_UNIT_STEREO, CH_UNIT_MONO, CH_UNIT_STEREO, CH_UNIT_STEREO, CH_UNIT_MONO}};
    static const uint8_t block_count[9] = {0, 1, 1, 2, 3, 0, 4, 5, 5};
    if (channels < 1 || channels > 8 || !block_count[channels]) return nullptr;
    std::call_once(g_once, init_static);
    Atrac3pDecoder* d = (Atrac3pDecoder*)_aligned_malloc(sizeof(Atrac3pDecoder), 64);
    memset((void*)d, 0, sizeof(*d));
    ATRAC3PContext& c = d->c;
    d->dsp = {fmul, fmul_scalar, fmac_scalar, fmul_reverse};
    c.fdsp = &d->dsp;
    d->mdct.scale = -1.0f;
    d->ipqf.scale = 32.0f / 32768.0f;
    c.mdct_ctx = &d->mdct;
    c.mdct_fn = tx_mdct_full;
    c.ipqf_dct_ctx = &d->ipqf;
    c.ipqf_dct_fn = tx_ipqf;
    ff_atrac_init_gain_compensation(&c.gainc_ctx, 6, 2);
    c.num_channel_blocks = block_count[channels];
    memcpy(c.channel_blocks, blocks[channels], 5);
    c.channel_map = k_map[channels - 1];
    c.ch_units = d->units;
    for (int i = 0; i < c.num_channel_blocks; i++) {
        for (int ch = 0; ch < 2; ch++) {
            Atrac3pChanParams& p = c.ch_units[i].channels[ch];
            p.ch_num = ch;
            p.wnd_shape = &p.wnd_shape_hist[0][0];
            p.wnd_shape_prev = &p.wnd_shape_hist[1][0];
            p.gain_data = &p.gain_data_hist[0][0];
            p.gain_data_prev = &p.gain_data_hist[1][0];
            p.tones_info = &p.tones_info_hist[0][0];
            p.tones_info_prev = &p.tones_info_hist[1][0];
        }
        c.ch_units[i].waves_info = &c.ch_units[i].wave_synth_hist[0];
        c.ch_units[i].waves_info_prev = &c.ch_units[i].wave_synth_hist[1];
    }
    return d;
}

void atrac3p_close(Atrac3pDecoder* d) {
    if (d) _aligned_free(d);
}

bool atrac3p_decode(Atrac3pDecoder* d, const u8* data, int size, float (*out)[2048]) {
    ATRAC3PContext* ctx = &d->c;
    ctx->gb = {data, 0, size * 8};
    if (get_bits1(&ctx->gb)) return false;
    int ch_block = 0, out_index = 0, id;
    while (get_bits_left(&ctx->gb) >= 2 && (id = get_bits(&ctx->gb, 2)) != CH_UNIT_TERMINATOR) {
        if (id == CH_UNIT_EXTENSION || ch_block >= ctx->num_channel_blocks || ctx->channel_blocks[ch_block] != id) return false;
        ctx->ch_units[ch_block].unit_type = id;
        const int n = id + 1;
        if (ff_atrac3p_decode_channel_unit(&ctx->gb, &ctx->ch_units[ch_block], n, &d->avctx) < 0) return false;
        decode_residual_spectrum(ctx, &ctx->ch_units[ch_block], ctx->samples, n, &d->avctx);
        reconstruct_frame(ctx, &ctx->ch_units[ch_block], n, &d->avctx);
        for (int i = 0; i < n; i++) memcpy(out[ctx->channel_map[out_index + i]], ctx->outp_buf[i], sizeof(float) * 2048);
        ch_block++;
        out_index += n;
    }
    return true;
}
