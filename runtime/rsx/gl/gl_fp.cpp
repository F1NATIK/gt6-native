// RSX (NV40-class) fragment program -> GLSL.
// Instructions are 4 x 32-bit words with their 16-bit halves swapped in memory; any source that
// reads a constant takes it from the 16 bytes right after the instruction.
#include <cctype>
#include <set>
#include <sstream>

#include "rsx/gl/gl_renderer.h"

namespace glr {

namespace {

u32 fp_word(const u8* p) {
    u32 v = (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3];
    return (v << 16) | (v >> 16);
}
u32 bits(u32 w, int lo, int n) { return (w >> lo) & ((1u << n) - 1); }
const char* comp = "xyzw";

struct FpInst {
    u32 dst, s0, s1, s2;
    bool has_const = false;
    int cidx = -1;  // its inline constant: fpc[cidx] (games patch the values in place, so they are uniforms)
    u32 slot = 0;  // position in 16-byte units
    u32 opcode() const { return bits(dst, 24, 6) | (bits(s1, 31, 1) << 6); }
};

const char* input_name(u32 a) {
    static const char* names[] = {"wpos", "col0", "col1", "fogc", "v_tc[0]", "v_tc[1]", "v_tc[2]", "v_tc[3]",
                                  "v_tc[4]", "v_tc[5]", "v_tc[6]", "v_tc[7]", "v_tc[8]", "v_tc[9]", "ssa", "zero"};
    return names[a & 15];
}

std::string src(const FpInst& in, int n, u32 sprite) {
    u32 s = n == 0 ? in.s0 : n == 1 ? in.s1 : in.s2;
    u32 type = bits(s, 0, 2), idx = bits(s, 2, 6), fp16 = bits(s, 8, 1);
    std::string base;
    switch (type) {
    case 0: base = std::string(fp16 ? "h[" : "r[") + std::to_string(idx) + "]"; break;
    case 1: {  // an input; on point sprites, the texture coordinates the control says are the point's own
        u32 a = bits(in.dst, 13, 4);
        base = a >= 4 && a <= 13 && (sprite >> (8 + a - 4) & 1) ? "sprite_tc" : input_name(a);
        break;
    }
    case 2: base = "fpc[" + std::to_string(in.cidx) + "]"; break;
    default: base = "vec4(0.0)";
    }
    std::string sw = ".";
    for (int k = 0; k < 4; k++) sw += comp[bits(s, 9 + 2 * k, 2)];
    std::string e = base + (sw == ".xyzw" ? "" : sw);
    bool abs_ = n == 0 ? bits(s, 29, 1) : bits(s, 18, 1);
    if (abs_) e = "abs(" + e + ")";
    // the operand's precision modifier (SRC1 bits 19-21, 22-24, 25-27), applied between abs and negate:
    // 4 is saturate, which is how compiled shaders write saturate(NdotL) (GT6's guard rails: left out,
    // the negative NdotL of faces turned from the sun took away all their light), 2 and 3 are the X and
    // C ranges. 1 (fp16) only matters beyond that format's range; 5 (emitted on NRM) changes nothing.
    switch (bits(in.s1, 19 + 3 * n, 3)) {
    case 2: e = "clamp(" + e + ", -2.0, 2.0)"; break;
    case 3: e = "clamp(" + e + ", -1.0, 1.0)"; break;
    case 4: e = "clamp(" + e + ", 0.0, 1.0)"; break;
    default: break;
    }
    if (bits(s, 17, 1)) e = "-(" + e + ")";
    return e;
}

std::string exec_cond(const FpInst& in, int c) {
    bool lt = bits(in.s0, 18, 1), eq = bits(in.s0, 19, 1), gt = bits(in.s0, 20, 1);
    if (lt && eq && gt) return "";
    if (!lt && !eq && !gt) return "false";
    std::string v = "cc[" + std::to_string(bits(in.s0, 31, 1)) + "]." + comp[bits(in.s0, 21 + 2 * c, 2)];
    if (lt && gt) return v + " != 0.0";  // (also holds for NaN)
    std::string t;
    auto add = [&](const std::string& s) { t += (t.empty() ? "" : " || ") + s; };
    if (lt) add(v + " < 0.0");
    if (eq) add(v + " == 0.0");
    if (gt) add(v + " > 0.0");
    return t;
}

// A flow instruction's condition: true when any component of the swizzled condition code passes.
std::string exec_cond_any(const FpInst& in) {
    std::string first = exec_cond(in, 0);
    if (first.empty() || first == "false") return first;
    std::string t = first;
    u32 done = 1u << bits(in.s0, 21, 2);
    for (int c = 1; c < 4; c++) {
        u32 sel = bits(in.s0, 21 + 2 * c, 2);
        if (done >> sel & 1) continue;
        done |= 1u << sel;
        t += " || " + exec_cond(in, c);
    }
    return t;
}

std::string tex_call(const FpKey& key, u32 unit, const std::string& coord, const char* kind, const std::string& extra) {
    u32 dim = (key.tex_dims >> (unit * 2)) & 3;
    bool shadow = (key.tex_shadow >> unit) & 1;
    std::string t = "tex" + std::to_string(unit);
    std::string cc;
    // 2D coordinates: unnormalized (texel) ones are scaled to GL's 0..1 range; normalized ones onto
    // the part of a bigger render-target texture the guest texture covers
    bool unnorm = dim == 0 && !shadow && ((key.tex_unnorm >> unit) & 1);
    std::string scale = dim != 0 ? ""
                        : unnorm ? (g_settings.res_custom
                                        ? " / (vec2(textureSize(" + t + ", 0)) / tex_scale[" + std::to_string(unit) + "].w)"
                                        : " / vec2(textureSize(" + t + ", 0))")
                                 : " * tex_scale[" + std::to_string(unit) + "].xy";
    // and kept inside that part when the guest texture clamps (tex_clamp: no limits otherwise)
    std::string u_s = std::to_string(unit);
    auto clamp2 = [&](const std::string& xy) {
        return "clamp(" + xy + ", tex_clamp[" + u_s + "].xy, tex_clamp[" + u_s + "].zw)";
    };
    if (shadow) cc = "vec3(" + clamp2("(" + coord + ").xy" + scale) + ", (" + coord + ").z)";
    else if (dim == 1 || dim == 2) cc = "(" + coord + ").xyz";
    else if (dim == 3) cc = "(" + coord + ").x";
    else cc = clamp2("(" + coord + ").xy" + scale);
    std::string call;
    if (!strcmp(kind, "proj")) {
        if (dim == 0 && !shadow)
            call = "texture(" + t + ", " + clamp2("(" + coord + ").xy / (" + coord + ").w" + scale) + ")";
        else call = "texture(" + t + ", " + cc + " / (" + coord + ").w)";
    } else if (!strcmp(kind, "lod")) {
        call = "textureLod(" + t + ", " + cc + ", " + extra + ")";
    } else if (!strcmp(kind, "bias")) {
        call = "texture(" + t + ", " + cc + ", " + extra + ")";
    } else if (!strcmp(kind, "grad")) {
        call = "textureGrad(" + t + ", " + cc + ", " + extra + ")";
    } else {
        call = "texture(" + t + ", " + cc + ")";
    }
    if (shadow) call = "vec4(" + call + ")";
    // RSX texture gamma: channels flagged in the address register are sRGB-decoded on read (the mask
    // is a uniform: tex_scale[unit].z)
    else call = "degamma(" + call + ", tex_scale[" + std::to_string(unit) + "].z)";
    return call;
}

}  // namespace

// Register arrays (r[N], h[N]) become separate variables, declared where `marker` is: large arrays
// cleared in a loop make some drivers' shader compilers many times slower.
std::string scalarize_regs(const std::string& s, const std::string& marker, const char* names) {
    std::string out;
    out.reserve(s.size());
    std::set<std::pair<char, int>> used;
    for (size_t i = 0; i < s.size(); i++) {
        char ch = s[i];
        bool start = i == 0 || !(isalnum((unsigned char)s[i - 1]) || s[i - 1] == '_');
        if (ch && strchr(names, ch) && start && i + 1 < s.size() && s[i + 1] == '[') {
            size_t j = i + 2;
            int n = 0;
            while (j < s.size() && isdigit((unsigned char)s[j])) n = n * 10 + (s[j++] - '0');
            if (j > i + 2 && j < s.size() && s[j] == ']') {
                out += ch;
                out += '_';
                out += std::to_string(n);
                used.insert({ch, n});
                i = j;
                continue;
            }
        }
        out += ch;
    }
    std::string decl;
    for (auto& u : used) decl += std::string("  vec4 ") + u.first + "_" + std::to_string(u.second) + " = vec4(0.0);\n";
    size_t m = out.find(marker);
    if (m != std::string::npos) out.replace(m, marker.size(), decl);
    return out;
}

// Hash of the program's instructions; the inline constant values are left out (they are uniforms).
// units_out: the texture units it samples.
u64 fp_ucode_hash(const u8* ucode, u64 h, u32* size_out, u32* units_out) {
    u32 off = 0, units = 0;
    for (int guard = 0; guard < 4096; guard++) {
        u32 dst = fp_word(ucode + off), s0 = fp_word(ucode + off + 4), s1 = fp_word(ucode + off + 8),
            s2 = fp_word(ucode + off + 12);
        for (u32 w : {dst, s0, s1, s2}) h = (h ^ w) * 0x100000001b3ull;
        u32 op = bits(dst, 24, 6) | (bits(s1, 31, 1) << 6);
        if (op == 0x17 || op == 0x18 || op == 0x19 || op == 0x2F || op == 0x31) units |= 1u << bits(dst, 17, 4);
        off += 16;
        if (bits(s0, 0, 2) == 2 || bits(s1, 0, 2) == 2 || bits(s2, 0, 2) == 2) off += 16;  // inline constant
        if (bits(dst, 0, 1)) break;
    }
    if (size_out) *size_out = off;
    if (units_out) *units_out = units;
    return h;
}

u32 fp_constants(const u8* ucode, float (*out)[4], u32 max) {
    u32 off = 0, n = 0;
    for (int guard = 0; guard < 4096; guard++) {
        u32 dst = fp_word(ucode + off), s0 = fp_word(ucode + off + 4), s1 = fp_word(ucode + off + 8),
            s2 = fp_word(ucode + off + 12);
        off += 16;
        if (bits(s0, 0, 2) == 2 || bits(s1, 0, 2) == 2 || bits(s2, 0, 2) == 2) {
            if (n < max)
                for (int k = 0; k < 4; k++) {
                    u32 w = fp_word(ucode + off + 4 * k);
                    memcpy(&out[n][k], &w, 4);
                }
            n++;
            off += 16;
        }
        if (bits(dst, 0, 1)) break;
    }
    n = std::min(n, max);
    // Wheel blur off: GT6's rim shaders blur by a constant it writes into the program for each wheel, twice in a row
    // (x, y, z with the wheel's speed, then w), just before their own 1/256 and 15/16. It gets the value of a stopped wheel.
    if (!g_settings.wheel_blur)
        for (u32 k = 0; k + 3 < n; k++)
            if (!memcmp(out[k], out[k + 1], 16) && out[k + 2][0] == 0.00390625f && out[k + 2][1] == 0.0f && out[k + 3][0] == 0.9375f &&
                out[k + 3][1] == 0.0f) {
                static u32 logged;
                if (logged++ < 24) LOGI("wheel blur off: program at %08x, constant %u", (u32)(ucode - g_mem), k);
                for (int j : {0, 1}) out[k + j][0] = out[k + j][1] = out[k + j][2] = 0.0f, out[k + j][3] = 0.0243882f;
            }
    return n;
}

// The opcodes fp_to_glsl below has a translation for.
static bool fp_op_translated(u32 op) {
    return op <= 0x2A || (op >= 0x2C && op <= 0x2F) || op == 0x31 || op == 0x36 || (op >= 0x38 && op <= 0x3E) || op == 0x40 ||
           (op >= 0x42 && op <= 0x44);
}

// True for a recorded fragment program that is not one: the program address of a draw held other data (pixels,
// ff000000 over and over, in caches some test builds wrote), so the "program" has opcodes with no translation or a
// BRK outside any loop, which glslang refuses ("break statement only allowed in switch and loops"). The shader caches
// leave these out, so a start doesn't build them again. Drawing is unchanged: a draw still translates what it finds.
bool fp_is_junk(const u8* ucode, u32 size) {
    std::vector<u32> loop_ends;  // slots where the open LOOP/REP blocks close (as `pending` in fp_to_glsl)
    u32 off = 0, slot = 0;
    while (off + 16 <= size) {
        const u32 dst = fp_word(ucode + off), s0 = fp_word(ucode + off + 4), s1 = fp_word(ucode + off + 8),
                  s2 = fp_word(ucode + off + 12);
        const u32 op = bits(dst, 24, 6) | (bits(s1, 31, 1) << 6);
        while (!loop_ends.empty() && loop_ends.back() <= slot) loop_ends.pop_back();
        if (!fp_op_translated(op)) return true;
        if (op == 0x40 && loop_ends.empty()) return true;
        if (op == 0x43 || op == 0x44) loop_ends.push_back(bits(s2, 0, 31) / 4);
        off += 16;
        slot++;
        if (bits(s0, 0, 2) == 2 || bits(s1, 0, 2) == 2 || bits(s2, 0, 2) == 2) {
            off += 16;
            slot++;
        }
        if (bits(dst, 0, 1)) return false;
    }
    return true;  // no end bit inside the record
}

std::string fp_to_glsl(const u8* ucode, const FpKey& key, u32* size_out) {
    std::vector<FpInst> prog;
    u32 off = 0, slot = 0;
    int nconst = 0;
    for (int guard = 0; guard < 4096; guard++) {
        FpInst in;
        in.dst = fp_word(ucode + off);
        in.s0 = fp_word(ucode + off + 4);
        in.s1 = fp_word(ucode + off + 8);
        in.s2 = fp_word(ucode + off + 12);
        in.slot = slot;
        off += 16;
        slot++;
        if (bits(in.s0, 0, 2) == 2 || bits(in.s1, 0, 2) == 2 || bits(in.s2, 0, 2) == 2) {
            in.has_const = true;
            in.cidx = nconst++;
            off += 16;
            slot++;
        }
        prog.push_back(in);
        if (bits(in.dst, 0, 1)) break;
    }
    if (size_out) *size_out = off;

    std::ostringstream o;
    o << "#version 450\n"
         "in vec4 v_col0; in vec4 v_col1; in vec4 v_bfc0; in vec4 v_bfc1; in vec4 v_fog; in vec4 v_tc[10];\n"
         "layout(location=0) out vec4 out0; layout(location=1) out vec4 out1; layout(location=2) out vec4 out2;"
         " layout(location=3) out vec4 out3;\n";
    if (key.probe) o << "layout(location=4) out vec4 probe_out;\n";  // debug (GT6_FP_PROBE)
    o << "layout(std140, binding=2) uniform FPState { vec4 alpha_ref; uvec4 flags; vec4 wpos_xf; };\n"
         "layout(std140, binding=3) uniform TexScale { vec4 tex_scale[16]; vec4 tex_clamp[16]; };\n"
         "layout(std140, binding=4) uniform FPConst { vec4 fpc["
      << std::max(1, nconst) << "]; };\n";
    for (int u = 0; u < 16; u++) {
        u32 dim = (key.tex_dims >> (u * 2)) & 3;
        bool shadow = (key.tex_shadow >> u) & 1;
        const char* type = shadow ? (dim == 1 ? "samplerCubeShadow" : "sampler2DShadow")
                                  : dim == 1 ? "samplerCube" : dim == 2 ? "sampler3D" : dim == 3 ? "sampler1D" : "sampler2D";
        o << "layout(binding=" << u << ") uniform " << type << " tex" << u << ";\n";
    }
    // gamma mask bits 0-3: R, G, B, A
    o << "vec4 degamma(vec4 c, float m) {\n"
         "  if (m == 0.0) return c;\n"
         "  uint b = uint(m);\n"
         "  vec4 x = max(c, vec4(0.0));\n"
         "  vec4 l = mix(x / 12.92, pow((x + 0.055) / 1.055, vec4(2.4)), step(vec4(0.04045), x));\n"
         "  return vec4((b & 1u) != 0u ? l.x : c.x, (b & 2u) != 0u ? l.y : c.y, (b & 4u) != 0u ? l.z : c.z,\n"
         "              (b & 8u) != 0u ? l.w : c.w);\n"
         "}\n"
         // sRGB output packing (SET_SHADER_PACKER): colour channels are encoded, alpha is kept
         "vec4 srgb_pack(vec4 c) {\n"
         "  vec3 e = mix(1.055 * pow(c.rgb, vec3(1.0 / 2.4)) - 0.055, c.rgb * 12.92, lessThan(c.rgb, vec3(0.0031308)));\n"
         "  return vec4(clamp(e, 0.0, 1.0), c.a);\n"
         "}\n";
    o << "void main() {\n"
         "//REGS\n"
         "  vec4 cc[2] = vec4[2](vec4(0.0), vec4(0.0));\n";
    // rows are kept top-first; SET_SHADER_WINDOW can put WPOS's origin at the bottom (wpos_xf.xy)
    // and its pixel centres on integers (wpos_xf.z); with the internal resolution on, wpos_xf.w takes it to guest pixels
    if (g_settings.res_custom)
        o << "  vec4 wpos = vec4(gl_FragCoord.x * wpos_xf.w + wpos_xf.z,\n"
             "                   gl_FragCoord.y * wpos_xf.w * wpos_xf.x + wpos_xf.y + wpos_xf.z,\n"
             "                   gl_FragCoord.z, 1.0 / gl_FragCoord.w);\n";
    else
        o << "  vec4 wpos = vec4(gl_FragCoord.x + wpos_xf.z, gl_FragCoord.y * wpos_xf.x + wpos_xf.y + wpos_xf.z,\n"
             "                   gl_FragCoord.z, 1.0 / gl_FragCoord.w);\n";
    o <<
         // back-face colors only exist when the vertex program writes them (flags.z)
         "  bool back = flags.z != 0u && !gl_FrontFacing;\n"
         // (the colour inputs are saturated on the RSX; texture coordinates are not)
         "  vec4 col0 = clamp(back ? v_bfc0 : v_col0, 0.0, 1.0); vec4 col1 = clamp(back ? v_bfc1 : v_col1, 0.0, 1.0);\n"
         "  vec4 fogc = v_fog; vec4 ssa = vec4(gl_FrontFacing ? 1.0 : -1.0); vec4 zero = vec4(0.0);\n";
    // point sprites: the position across the sprite; GL's origin is the row-0 side only with this flip, as
    // GL's y here is the RSX's row
    if (key.sprite) o << "  vec4 sprite_tc = vec4(gl_PointCoord.x, 1.0 - gl_PointCoord.y, 0.0, 1.0);\n";

    // structured control flow: positions (in slots) where blocks close or switch to else
    std::vector<std::pair<u32, std::string>> pending;  // (slot, text to emit before that slot)
    for (size_t i = 0; i < prog.size(); i++) {
        const FpInst& in = prog[i];
        // blocks ending here close before an enclosing block's else starts here
        for (int pass = 0; pass < 2; pass++)
            for (auto it = pending.begin(); it != pending.end();) {
                if (it->first == in.slot && (it->second == "  }\n") == (pass == 0)) {
                    o << it->second;
                    it = pending.erase(it);
                } else {
                    ++it;
                }
            }
        u32 op = in.opcode();
        std::string s0 = src(in, 0, key.sprite), s1 = src(in, 1, key.sprite), s2 = src(in, 2, key.sprite);
        u32 unit = bits(in.dst, 17, 4);
        std::string e;
        switch (op) {
        case 0x00: break;
        case 0x01: e = s0; break;
        case 0x02: e = "(" + s0 + " * " + s1 + ")"; break;
        case 0x03: e = "(" + s0 + " + " + s1 + ")"; break;
        case 0x04: e = "fma(" + s0 + ", " + s1 + ", " + s2 + ")"; break;
        case 0x05: e = "vec4(dot((" + s0 + ").xyz, (" + s1 + ").xyz))"; break;
        case 0x06: e = "vec4(dot(" + s0 + ", " + s1 + "))"; break;
        case 0x07: e = "vec4(1.0, (" + s0 + ").y * (" + s1 + ").y, (" + s0 + ").z, (" + s1 + ").w)"; break;
        case 0x08: e = "min(" + s0 + ", " + s1 + ")"; break;
        case 0x09: e = "max(" + s0 + ", " + s1 + ")"; break;
        case 0x0A: e = "vec4(lessThan(" + s0 + ", " + s1 + "))"; break;
        case 0x0B: e = "vec4(greaterThanEqual(" + s0 + ", " + s1 + "))"; break;
        case 0x0C: e = "vec4(lessThanEqual(" + s0 + ", " + s1 + "))"; break;
        case 0x0D: e = "vec4(greaterThan(" + s0 + ", " + s1 + "))"; break;
        case 0x0E: e = "vec4(notEqual(" + s0 + ", " + s1 + "))"; break;
        case 0x0F: e = "vec4(equal(" + s0 + ", " + s1 + "))"; break;
        case 0x10: e = "fract(" + s0 + ")"; break;
        case 0x11: e = "floor(" + s0 + ")"; break;
        case 0x12: {  // KIL
            std::string c = exec_cond_any(in);
            o << "  " << (c.empty() ? "discard;" : "if (" + c + ") discard;") << "\n";
            continue;
        }
        case 0x13: e = "vec4(uintBitsToFloat(packSnorm4x8(" + s0 + ")))"; break;
        case 0x14: e = "unpackSnorm4x8(floatBitsToUint((" + s0 + ").x))"; break;
        case 0x15: e = "dFdx(" + s0 + ")"; break;
        case 0x16: e = "dFdy(" + s0 + ")"; break;
        case 0x17: e = tex_call(key, unit, s0, "tex", ""); break;
        case 0x18: e = tex_call(key, unit, s0, "proj", ""); break;
        case 0x19: {
            u32 dim = (key.tex_dims >> (unit * 2)) & 3;
            std::string sw = dim == 0 ? ".xy" : dim == 3 ? ".x" : ".xyz";
            e = tex_call(key, unit, s0, "grad", "(" + s1 + ")" + sw + ", (" + s2 + ")" + sw);
            break;
        }
        case 0x1A: e = "vec4(1.0 / (" + s0 + ").x)"; break;
        // RSQ, DIVSQ, NRM of 0 stay finite, so 0 * rsq(0) is 0 as on the RSX (GT6's menu draws its icons
        // with a rounded-corner mask DIVSQ(len2, len2) that is 0/0 inside the icon; GL made it NaN)
        case 0x1B: e = "vec4(inversesqrt(max(abs((" + s0 + ").x), 1.0e-37)))"; break;
        case 0x1C: e = "vec4(exp2((" + s0 + ").x))"; break;
        case 0x1D: e = "vec4(log2((" + s0 + ").x))"; break;
        case 0x1E:
            e = "vec4(1.0, max((" + s0 + ").x, 0.0), (" + s0 + ").x > 0.0 ? exp2(clamp((" + s0 +
                ").w, -127.9961, 127.9961) * log2(max((" + s0 + ").y, 1.0e-30))) : 0.0, 1.0)";
            break;
        case 0x1F: e = "mix(" + s2 + ", " + s1 + ", " + s0 + ")"; break;
        case 0x20: e = "vec4(1.0)"; break;
        case 0x21: e = "vec4(0.0)"; break;
        case 0x22: e = "vec4(cos((" + s0 + ").x))"; break;
        case 0x23: e = "vec4(sin((" + s0 + ").x))"; break;
        case 0x24: e = "vec4(uintBitsToFloat(packHalf2x16((" + s0 + ").xy)))"; break;
        case 0x25: e = "unpackHalf2x16(floatBitsToUint((" + s0 + ").x)).xyxy"; break;
        case 0x26: e = "vec4(pow((" + s0 + ").x, (" + s1 + ").x))"; break;
        case 0x27: e = "vec4(uintBitsToFloat(packUnorm4x8(" + s0 + ")))"; break;
        case 0x28: e = "unpackUnorm4x8(floatBitsToUint((" + s0 + ").x))"; break;
        case 0x29: e = "vec4(uintBitsToFloat(packUnorm2x16((" + s0 + ").xy)))"; break;
        case 0x2A: e = "unpackUnorm2x16(floatBitsToUint((" + s0 + ").x)).xyxy"; break;
        case 0x2C: e = "vec4(uintBitsToFloat(packUnorm4x8(pow(clamp(" + s0 + ", 0.0, 1.0), vec4(1.0 / 2.2)))))"; break;
        case 0x2D: e = "pow(unpackUnorm4x8(floatBitsToUint((" + s0 + ").x)), vec4(2.2))"; break;
        case 0x2E: e = "vec4(dot((" + s0 + ").xy, (" + s1 + ").xy) + (" + s2 + ").x)"; break;
        case 0x2F: e = tex_call(key, unit, s0, "lod", "(" + s1 + ").x"); break;
        case 0x31: e = tex_call(key, unit, s0, "bias", "(" + s1 + ").x"); break;
        case 0x36: e = "vec4(reflect((" + s0 + ").xyz, (" + s1 + ").xyz), 0.0)"; break;
        case 0x38: e = "vec4(dot((" + s0 + ").xy, (" + s1 + ").xy))"; break;
        case 0x39:
            e = "vec4((" + s0 + ").xyz * inversesqrt(max(dot((" + s0 + ").xyz, (" + s0 + ").xyz), 1.0e-37)), 0.0)";
            break;
        case 0x3A: e = "(" + s0 + " / (" + s1 + ").x)"; break;
        case 0x3B: e = "(" + s0 + " * inversesqrt(max(abs((" + s1 + ").x), 1.0e-37)))"; break;
        case 0x3C: e = "vec4(1.0, (" + s0 + ").y, (" + s0 + ").y > 0.0 ? exp2((" + s0 + ").w) : 0.0, 1.0)"; break;
        case 0x3D: case 0x3E: break;
        // ---- flow control
        case 0x40:  // BRK
            o << "  " << (exec_cond_any(in).empty() ? "break;" : "if (" + exec_cond_any(in) + ") break;") << "\n";
            continue;
        case 0x42: {  // IFE (branch targets count 32-bit words, four to a slot)
            std::string c = exec_cond_any(in);
            u32 else_slot = bits(in.s1, 0, 31) / 4, end_slot = bits(in.s2, 0, 31) / 4;
            o << "  if (" << (c.empty() ? "true" : c) << ") {\n";
            if (else_slot != end_slot) pending.push_back({else_slot, "  } else {\n"});
            pending.push_back({end_slot, "  }\n"});
            continue;
        }
        case 0x43:    // LOOP
        case 0x44: {  // REP
            u32 init = bits(in.s1, 10, 8), endc = bits(in.s1, 2, 8), inc = bits(in.s1, 19, 8);
            u32 end_slot = bits(in.s2, 0, 31) / 4;
            if (!inc) inc = 1;
            o << "  for (int lc" << i << " = " << init << "; lc" << i << " < " << endc << "; lc" << i << " += " << inc
              << ") {\n";
            pending.push_back({end_slot, "  }\n"});
            continue;
        }
        default:
            o << "  // unsupported opcode 0x" << std::hex << op << std::dec << "\n";
            continue;
        }
        if (e.empty()) continue;
        // texture fetches with the expand bit (DST bit 21, "_bx2") map the texels from 0..1 to -1..1
        // (GT6's road normal maps; read unexpanded, their normals lean over and road tiles laid in
        // opposite directions came out lit and unlit in turn: the checkered road)
        bool tex_op = op == 0x17 || op == 0x18 || op == 0x19 || op == 0x2F || op == 0x31;
        if (tex_op && bits(in.dst, 21, 1)) e = "(" + e + " * 2.0 - 1.0)";
        // scale (SRC1 bits 28-30) and saturate
        u32 scale = bits(in.s1, 28, 3);
        if (!(op & 0x40) && scale) {
            static const char* sc[] = {"", " * 2.0", " * 4.0", " * 8.0", "", " / 2.0", " / 4.0", " / 8.0"};
            e = "(" + e + sc[scale] + ")";
        }
        // the result's saturate, or else its precision: X (2) and C (3) hold -2..2 and -1..1
        if (bits(in.dst, 31, 1)) e = "clamp(" + e + ", 0.0, 1.0)";
        else if (bits(in.dst, 22, 2) == 2) e = "clamp(" + e + ", -2.0, 2.0)";
        else if (bits(in.dst, 22, 2) == 3) e = "clamp(" + e + ", -1.0, 1.0)";
        u32 mask = bits(in.dst, 9, 4);
        bool no_dest = bits(in.dst, 30, 1);
        std::string d = std::string(bits(in.dst, 7, 1) ? "h[" : "r[") + std::to_string(bits(in.dst, 1, 6)) + "]";
        bool setcc = bits(in.dst, 8, 1);
        std::string ccd = "cc[" + std::to_string(bits(in.s0, 30, 1)) + "]";
        o << "  { vec4 t = " << e << ";";
        for (int c = 0; c < 4; c++) {
            if (!(mask & (1 << c))) continue;
            std::string stmt;
            if (!no_dest) stmt += d + "." + comp[c] + " = t." + comp[c] + ";";
            if (setcc) stmt += ccd + "." + comp[c] + " = t." + comp[c] + ";";
            if (stmt.empty()) continue;
            std::string cnd = exec_cond(in, c);
            if (cnd.empty()) o << stmt;
            else o << "if (" << cnd << ") {" << stmt << "}";
        }
        o << "}\n";
    }
    for (auto& p : pending) o << p.second;
    bool r32 = (key.control & 0x40) != 0;
    if (r32) o << "  out0 = r[0]; out1 = r[2]; out2 = r[3]; out3 = r[4];\n";
    else o << "  out0 = h[0]; out1 = h[4]; out2 = h[6]; out3 = h[8];\n";
    if ((key.control & 0xE) == 0xE) o << "  gl_FragDepth = " << (r32 ? "r[1].z" : "h[2].z") << ";\n";
    // the packer writes linear colours sRGB-encoded (flags.w bit 2; GT6 renders in linear light and
    // turns this on for its 8-bit targets)
    // debug (GT6_FP_PROBE): the probe goes to an attachment of its own; out0 stays as the game drew it
    if (key.probe) o << "  probe_out = " << key.probe << ";\n";
    o << "  if ((flags.w & 4u) != 0u) { out0 = srgb_pack(out0); out1 = srgb_pack(out1); out2 = srgb_pack(out2);"
         " out3 = srgb_pack(out3); }\n";
    // alpha test (flags.x: enabled, flags.y: func)
    o << "  if (flags.x != 0u) { float a = out0.a, ref = alpha_ref.x; bool pass = true;\n"
         "    switch (flags.y) { case 0x200u: pass = false; break; case 0x201u: pass = a < ref; break;\n"
         "      case 0x202u: pass = a == ref; break; case 0x203u: pass = a <= ref; break; case 0x204u: pass = a > ref; break;\n"
         "      case 0x205u: pass = a != ref; break; case 0x206u: pass = a >= ref; break; default: break; }\n"
         "    if (!pass) discard; }\n";
    // alpha to coverage on single-sample targets keeps the fragments with alpha >= 0.5 (flags.w bit 0);
    // alpha to one (bit 1)
    o << "  if ((flags.w & 1u) != 0u && out0.a < 0.5) discard;\n"
         "  if ((flags.w & 2u) != 0u) out0.a = 1.0;\n";
    o << "}\n";
    return scalarize_regs(o.str(), "//REGS\n", "rh");
}

}  // namespace glr
