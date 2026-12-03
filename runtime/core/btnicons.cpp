// Launcher: button_style, button_layout. GT6 draws its prompts from separate small images
// (/image/component/gt6/ps_cross_bk.dds and so on, DXT5, no mipmaps), so for another controller each one is
// overwritten in guest memory just before the renderer reads it, whichever renderer that is. An icon is known by its
// size and the hash of its bytes, so nothing else is touched and a game with other data simply keeps its own icons.
#include "core/btnicons.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>

#include "core/memory.h"
#include "core/settings.h"

namespace {

// Sets of art, each a column of the table in btnicons_art.inc; a null entry keeps the game's icon.
enum { SET_PS4, SET_PS5, SET_XBOX, SET_PLAIN_XBOX, SET_PLAIN_NINTENDO, SET_COUNT };

struct Icon {
    u32 w, h;
    u64 hash;
    u32 size;
    const u8* art[SET_COUNT];
};

#include "core/btnicons_art.inc"

// The pad diagram on Configure Controls: one big image whose labels and symbols are drawn in, so only the blocks that
// change are kept.
struct DiagramBlock {
    u32 index;
    u8 bytes[16];
};
struct DiagramSet {
    const DiagramBlock* blocks;
    u32 count;
};

#include "core/btnicons_diagram.inc"

// -1: the game's own icons
int icon_set() {
    switch (g_settings.button_style) {
    case BUTTON_STYLE_PS4: return SET_PS4;
    case BUTTON_STYLE_PS5: return SET_PS5;
    case BUTTON_STYLE_XBOX_SERIES:
    case BUTTON_STYLE_XBOX_ONE: return SET_XBOX;
    case BUTTON_STYLE_8BITDO_ULTIMATE:
    case BUTTON_STYLE_8BITDO_ULTIMATE_2:
    case BUTTON_STYLE_GULIKIT_KK3_MAX: return button_family() == BUTTON_FAMILY_NINTENDO ? SET_PLAIN_NINTENDO : SET_PLAIN_XBOX;
    default: return -1;
    }
}

const u32 FMT_ARGB = 0x85, FMT_DXT5 = 0x88;

// Coloured PlayStation symbols: the game's own icons, tinted. The white discs the game tints itself (as on Close) are
// left alone, as its tint would multiply with this one.
const struct {
    u64 hash;
    u8 r, g, b;
} PS_COLOURS[] = {
    {0x58d08129ea12c72bull, 90, 150, 240},   // Cross
    {0x72c92f570692f917ull, 226, 88, 88},    // Circle
    {0x937e32c0abfefedeull, 225, 130, 190},  // Square
    {0xea87546e3a67a158ull, 90, 190, 140},   // Triangle
};

// A DXT5 block's colours are a mix of its two ends, so tinting the ends tints the symbol and its soft edge. Light ends
// (the white symbol) move to the colour; dark ones (the button) stay.
u16 tint_565(u16 c, int r, int g, int b) {
    int sr = (c >> 11) * 255 / 31, sg = ((c >> 5) & 63) * 255 / 63, sb = (c & 31) * 255 / 31;
    int t = std::clamp(((sr + sg + sb) / 3 - 70) * 255 / 130, 0, 255);
    sr += (r - sr) * t / 255;
    sg += (g - sg) * t / 255;
    sb += (b - sb) * t / 255;
    return (u16)((sr * 31 / 255) << 11 | (sg * 63 / 255) << 5 | (sb * 31 / 255));
}

void tint_dxt5(u8* image, u32 size, int r, int g, int b) {
    for (u32 o = 0; o + 16 <= size; o += 16) {
        for (u32 e = 8; e <= 10; e += 2) {
            u16 c = (u16)(image[o + e] | image[o + e + 1] << 8);
            c = tint_565(c, r, g, b);
            image[o + e] = (u8)c;
            image[o + e + 1] = (u8)(c >> 8);
        }
    }
}

// The Start ribbon: paints over its word and arrow with the same row's clean pixels, then draws the new ones.
void ribbon_swap(u8* image, const u8* word, const u8* badge) {
    for (int y = 0; y < RIBBON_H; y++) {
        u8* row = image + (RIBBON_Y + y) * 80 * 4;
        for (int x = 0; x < RIBBON_W; x++) {
            u8* p = row + (RIBBON_X + x) * 4;
            const u8* clean = row + (2 + x % 6) * 4;
            const int c = word[y * RIBBON_W + x];
            for (int i = 0; i < 3; i++) p[i] = (u8)((clean[i] * (255 - c) + RIBBON_INK[i] * c) / 255);
        }
    }
    for (int y = 0; y < BADGE_H; y++) {
        u8* row = image + (BADGE_Y + y) * 80 * 4;
        for (int x = 0; x < BADGE_W; x++) {
            u8* p = row + (BADGE_X + x) * 4;
            const u8* clean = row + (2 + x % 6) * 4;
            const u8* b = badge + (y * BADGE_W + x) * 4;
            for (int i = 0; i < 3; i++) p[i] = (u8)((clean[i] * (255 - b[3]) + b[i] * b[3]) / 255);
        }
    }
    LOGI("button icons: Start ribbon swapped");
}

u64 fnv64(const u8* p, u32 n) {
    u64 h = 0xcbf29ce484222325ull;
    for (u32 i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// Debug: GT6_BTN_DUMP=<folder>: small textures to files named by that hash, each once, to find icons.
void dump(u32 ea, u32 w, u32 h, u32 fmt, u32 mips, u32 pitch, u32 total) {
    static const char* dir = getenv("GT6_BTN_DUMP");
    if (!dir || w > 1024 || h > 1024 || total > 4096 * 1024) return;
    static std::set<u64> seen;
    u64 hash = fnv64(vm_ptr(ea), total);
    if (!seen.insert(hash).second) return;
    char name[260];
    snprintf(name, sizeof(name), "%s\\%016llx_%ux%u_f%02x_m%u_p%u.bin", dir, (unsigned long long)hash, w, h, fmt, mips, pitch);
    if (FILE* f = fopen(name, "wb")) {
        fwrite(vm_ptr(ea), 1, total, f);
        fclose(f);
    }
}

}  // namespace

void btnicons_prepare(u32 ea, u32 w, u32 h, u32 fmt, u32 mips, u32 pitch, u32 total) {
    dump(ea, w, h, fmt, mips, pitch, total);
    static const int set = icon_set();
    static const bool ps_colours = button_ps_coloured();
    if (mips != 1) return;
    if (ps_colours && fmt == FMT_DXT5 && w == 36 && h == 36 && total == 36 * 36) {
        const u64 hash = fnv64(vm_ptr(ea), total);
        for (const auto& c : PS_COLOURS)
            if (hash == c.hash) {
                tint_dxt5(vm_ptr(ea), total, c.r, c.g, c.b);
                return;
            }
    }
    if (set < 0) return;
    if (fmt == FMT_ARGB && w == 80 && h == 92 && pitch == 320 && total == 80 * 92 * 4) {
        if (fnv64(vm_ptr(ea), total) == RIBBON_HASH) ribbon_swap(vm_ptr(ea), RIBBON_WORDS[set], RIBBON_BADGES[set]);
        return;
    }
    if (fmt != FMT_DXT5) return;
    if (w == 460 && h == 720 && total == 115 * 180 * 16) {
        if (fnv64(vm_ptr(ea), total) == DIAGRAM_HASH) {
            for (u32 i = 0; i < DIAGRAM_SETS[set].count; i++)
                memcpy(vm_ptr(ea) + DIAGRAM_SETS[set].blocks[i].index * 16, DIAGRAM_SETS[set].blocks[i].bytes, 16);
            LOGI("button icons: controller diagram swapped");
        }
        return;
    }
    u64 hash = 0;
    for (const Icon& icon : ICONS) {
        if (icon.w != w || icon.h != h || icon.size != total || !icon.hash || !icon.art[set]) continue;
        if (!hash) hash = fnv64(vm_ptr(ea), total);
        if (hash != icon.hash) continue;
        memcpy(vm_ptr(ea), icon.art[set], icon.size);
        static int logged;
        if (logged++ < 20) LOGI("button icons: %ux%u icon at %08x swapped", w, h, ea);
        return;
    }
}
