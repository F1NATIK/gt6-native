// RSX (NV40-class) vertex program -> GLSL.
// Each 128-bit instruction carries a vector op and a scalar op that issue together.
#include <set>
#include <sstream>

#include "rsx/gl/gl_renderer.h"
#include "core/camera_view.h"
#include "core/triple.h"

namespace glr {

namespace {

struct VpInst {
    u32 d0, d1, d2, d3;
    u32 bits(u32 w, int lo, int n) const { return (w >> lo) & ((1u << n) - 1); }
    // D0
    u32 addr_swz() const { return bits(d0, 0, 2); }
    u32 cond_swz(int c) const { return bits(d0, 8 - 2 * c, 2); }  // x at bits 8-9 ... w at 2-3
    u32 cond() const { return bits(d0, 10, 3); }
    bool cond_test() const { return bits(d0, 13, 1); }
    bool cond_update0() const { return bits(d0, 14, 1); }
    u32 dst_tmp() const { return bits(d0, 15, 6); }
    bool src_abs(int n) const { return bits(d0, 21 + n, 1); }
    u32 addr_reg_sel() const { return bits(d0, 24, 1); }
    u32 cond_reg_sel() const { return bits(d0, 25, 1); }
    bool saturate() const { return bits(d0, 26, 1); }
    bool index_input() const { return bits(d0, 27, 1); }
    bool cond_update1() const { return bits(d0, 29, 1); }
    bool vec_result() const { return bits(d0, 30, 1); }
    u32 iaddrh2() const { return bits(d0, 23, 1); }
    // D1
    u32 input_src() const { return bits(d1, 8, 4); }
    u32 const_src() const { return bits(d1, 12, 10); }
    u32 vec_op() const { return bits(d1, 22, 5); }
    u32 sca_op() const { return bits(d1, 27, 5); }
    // D3
    bool end() const { return bits(d3, 0, 1); }
    bool index_const() const { return bits(d3, 1, 1); }
    u32 dst() const { return bits(d3, 2, 5); }
    u32 sca_dst_tmp() const { return bits(d3, 7, 6); }
    u32 vec_mask() const {  // x y z w bits 16,15,14,13
        return (bits(d3, 16, 1) << 0) | (bits(d3, 15, 1) << 1) | (bits(d3, 14, 1) << 2) | (bits(d3, 13, 1) << 3);
    }
    u32 sca_mask() const {
        return (bits(d3, 20, 1) << 0) | (bits(d3, 19, 1) << 1) | (bits(d3, 18, 1) << 2) | (bits(d3, 17, 1) << 3);
    }
    u32 branch_index() const { return bits(d3, 23, 5); }
    bool brb_cond_true() const { return bits(d3, 28, 1); }
    u32 target() const { return (iaddrh2() << 9) | (bits(d2, 0, 6) << 3) | bits(d3, 29, 3); }
    u32 tex_num() const { return bits(d2, 8, 2); }
    u32 src(int n) const {
        if (n == 0) return bits(d2, 23, 9) | (bits(d1, 0, 8) << 9);
        if (n == 1) return bits(d2, 6, 17);
        return bits(d3, 21, 11) | (bits(d2, 0, 6) << 11);
    }
};

const char* comp = "xyzw";

std::string src_expr(const VpInst& in, int n) {
    u32 s = in.src(n);
    u32 type = s & 3, tmp = (s >> 2) & 0x3F, neg = (s >> 16) & 1;
    std::string base;
    switch (type) {
    case 1: base = "r[" + std::to_string(tmp) + "]"; break;
    case 2: base = "in" + std::to_string(in.input_src()); break;
    case 3:
        if (in.index_const())
            base = "c[clamp(" + std::to_string(in.const_src()) + " + a[" + std::to_string(in.addr_reg_sel()) + "]." +
                   comp[in.addr_swz()] + ", 0, 467)]";
        else
            base = "c[" + std::to_string(in.const_src()) + "]";
        break;
    default: base = "vec4(0.0)"; break;
    }
    std::string sw = ".";
    for (int k = 0; k < 4; k++) sw += comp[(s >> (14 - 2 * k)) & 3];  // x at bits 14-15 ... w at 8-9
    std::string e = base + (sw == ".xyzw" ? "" : sw);
    if (in.src_abs(n)) e = "abs(" + e + ")";
    if (neg) e = "-(" + e + ")";
    return e;
}

// Condition code component v against cond (bits: less, equal, greater). "Not equal" also holds for NaN.
std::string cond_compare(const std::string& v, u32 cond) {
    if (cond == 5) return v + " != 0.0";
    std::string t;
    auto add = [&](const std::string& s) { t += (t.empty() ? "" : " || ") + s; };
    if (cond & 1) add(v + " < 0.0");
    if (cond & 2) add(v + " == 0.0");
    if (cond & 4) add(v + " > 0.0");
    return t;
}

std::string cond_test_expr(const VpInst& in, int c) {
    if (!in.cond_test()) return "";
    u32 cond = in.cond();
    if (cond == 7) return "";
    if (cond == 0) return "false";
    return cond_compare("cc[" + std::to_string(in.cond_reg_sel()) + "]." + comp[in.cond_swz(c)], cond);
}

// A branch tests its condition whatever the test bit says (a program's conditional jump over its else part
// has the bit off), on any component of the swizzled condition code.
std::string branch_cond_expr(const VpInst& in) {
    u32 cond = in.cond();
    if (cond == 7) return "true";
    if (cond == 0) return "false";
    std::string t;
    u32 done = 0;
    for (int c = 0; c < 4; c++) {
        u32 sel = in.cond_swz(c);
        if (done >> sel & 1) continue;
        done |= 1u << sel;
        t += (t.empty() ? "(" : " || (") + cond_compare("cc[" + std::to_string(in.cond_reg_sel()) + "]." + comp[sel], cond) + ")";
    }
    return t;
}

// destination writes for value `val` (vec4 expression in a temp variable)
void emit_writes(std::ostringstream& o, const VpInst& in, const std::string& val, bool sca) {
    u32 mask = sca ? in.sca_mask() : in.vec_mask();
    if (!mask) return;
    u32 tmp = sca ? in.sca_dst_tmp() : in.dst_tmp();
    std::vector<std::string> dsts;
    if (!sca && in.vec_op() == 13) {  // ARL
        for (int c = 0; c < 4; c++)
            if (mask & (1 << c)) o << "a[" << in.addr_reg_sel() << "]." << comp[c] << " = int(floor(" << val << "." << comp[c] << "));";
        return;
    }
    // the scalar result goes to a temporary or else the output; the vector result can go to both at once
    // (GT6's rounded UI panels keep their position in a temporary this way)
    if ((sca ? tmp == 0x3F : in.vec_result()) && in.dst() != 0x1F) dsts.push_back("o[" + std::to_string(in.dst()) + "]");
    if (tmp != 0x3F) dsts.push_back("r[" + std::to_string(tmp) + "]");
    bool upd = in.cond_update0() || in.cond_update1();
    for (int c = 0; c < 4; c++) {
        if (!(mask & (1 << c))) continue;
        std::string cnd = cond_test_expr(in, c);
        std::string v = val + "." + comp[c];
        if (in.saturate()) v = "clamp(" + v + ", 0.0, 1.0)";
        std::string stmt;
        for (auto& d : dsts) stmt += d + "." + comp[c] + " = " + v + ";";
        if (upd) stmt += "cc[" + std::to_string(in.cond_reg_sel()) + "]." + comp[c] + " = " + v + ";";
        if (stmt.empty()) continue;
        if (cnd.empty()) o << stmt;
        else o << "if (" << cnd << ") {" << stmt << "}";
    }
}

std::string vec_expr(const VpInst& in, u32 op) {
    std::string s0 = src_expr(in, 0), s1 = src_expr(in, 1), s2 = src_expr(in, 2);
    switch (op) {
    case 1: return s0;
    case 2: return "(" + s0 + " * " + s1 + ")";
    case 3: return "(" + s0 + " + " + s2 + ")";
    case 4: return "fma(" + s0 + ", " + s1 + ", " + s2 + ")";
    case 5: return "vec4(dot((" + s0 + ").xyz, (" + s1 + ").xyz))";
    case 6: return "vec4(dot(vec4((" + s0 + ").xyz, 1.0), " + s1 + "))";
    case 7: return "vec4(dot(" + s0 + ", " + s1 + "))";
    case 8: return "vec4(1.0, (" + s0 + ").y * (" + s1 + ").y, (" + s0 + ").z, (" + s1 + ").w)";
    case 9: return "min(" + s0 + ", " + s1 + ")";
    case 10: return "max(" + s0 + ", " + s1 + ")";
    case 11: return "vec4(lessThan(" + s0 + ", " + s1 + "))";
    case 12: return "vec4(greaterThanEqual(" + s0 + ", " + s1 + "))";
    case 13: return s0;  // ARL
    case 14: return "fract(" + s0 + ")";
    case 15: return "floor(" + s0 + ")";
    case 16: return "vec4(equal(" + s0 + ", " + s1 + "))";
    case 17: return "vec4(0.0)";
    case 18: return "vec4(greaterThan(" + s0 + ", " + s1 + "))";
    case 19: return "vec4(lessThanEqual(" + s0 + ", " + s1 + "))";
    case 20: return "vec4(notEqual(" + s0 + ", " + s1 + "))";
    case 21: return "vec4(1.0)";
    case 22: return "sign(" + s0 + ")";
    case 25: return "vec4(0.0)";  // TXL (vertex texture fetch) - not supported yet
    default: return "";
    }
}

std::string sca_expr(const VpInst& in, u32 op) {
    // scalar ops read the first swizzled component of source 2
    std::string s = "(" + src_expr(in, 2) + ").x";
    switch (op) {
    case 1: return "vec4(" + s + ")";
    case 2: return "vec4(1.0 / " + s + ")";
    case 3: return "vec4(clamp(1.0 / " + s + ", 5.42101e-20, 1.884467e19))";
    case 4: return "vec4(inversesqrt(abs(" + s + ")))";
    case 5: return "vexp(" + s + ")";
    case 6: return "vlog(" + s + ")";
    case 7: return "vlit(" + src_expr(in, 2) + ")";
    case 13: return "vec4(log2(abs(" + s + ")))";
    case 14: return "vec4(exp2(" + s + "))";
    case 15: return "vec4(sin(" + s + "))";
    case 16: return "vec4(cos(" + s + "))";
    default: return "";
    }
}

}  // namespace

std::string vp_to_glsl(const u32* ucode, u32 start, VpInfo* info) {
    std::vector<VpInst> prog;
    bool branches = false;
    for (u32 i = start; i < 512; i++) {
        VpInst in{ucode[i * 4], ucode[i * 4 + 1], ucode[i * 4 + 2], ucode[i * 4 + 3]};
        prog.push_back(in);
        u32 so = in.sca_op();
        if (so == 8 || so == 9 || so == 10 || so == 11 || so == 12 || so == 17 || so == 18) branches = true;
        for (int n = 0; n < 3; n++)
            if ((in.src(n) & 3) == 2 && info) info->inputs_read |= in.index_input() ? 0xFFFFu : 1u << in.input_src();
        if (in.end()) break;
    }
    for (const VpInst& in : prog)
        if (in.vec_op() == 25) {
            static int logged;
            if (logged++ < 10) LOGW("RSX: vertex program at %u fetches a texture (TXL), not supported", start);
            break;
        }
    std::ostringstream o;
    o << "#version 450\n";
    for (int i = 0; i < 16; i++) o << "layout(location=" << i << ") in vec4 in" << i << ";\n";
    o << "layout(std140, binding=0) uniform VPConst { vec4 c[468]; };\n"
         "layout(std140, binding=1) uniform VPState { vec4 vp_scale; vec4 vp_offset; vec4 surf; uvec4 bools; vec4 misc; };\n"
         "out vec4 v_col0; out vec4 v_col1; out vec4 v_bfc0; out vec4 v_bfc1; out vec4 v_fog; out vec4 v_tc[10];\n"
         "vec4 vexp(float x) { float f = floor(x); return vec4(exp2(f), x - f, exp2(x), 1.0); }\n"
         "vec4 vlog(float x) { float a = abs(x); float e = floor(log2(a)); return vec4(e, a / exp2(e), log2(a), 1.0); }\n"
         "vec4 vlit(vec4 s) { float d = max(s.x, 0.0); float p = clamp(s.w, -127.9961, 127.9961);\n"
         "  return vec4(1.0, d, s.x > 0.0 ? exp2(p * log2(max(s.y, 1.0e-30))) : 0.0, 1.0); }\n";
    if (g_settings.hud_edges)  // (see wide_hud_edges_x in res_passes.h)
        o << "float hud_edges_x(float x, float y, float k) {\n"
             "  float l = x * k, c = 640.0 + (x - 640.0) * k, r = 1280.0 - (1280.0 - x) * k;\n"
             "  float z0 = y < 360.0 ? 380.0 : 210.0, z1 = z0 + 15.0;\n"
             "  if (x <= z0) return l;\n"
             "  if (x < z1) return z0 * k + ((640.0 + (z1 - 640.0) * k) - z0 * k) * (x - z0) / 15.0;\n"
             "  if (x <= 905.0) return c;\n"
             "  if (x < 925.0) return (640.0 + 265.0 * k) + ((1280.0 - 355.0 * k) - (640.0 + 265.0 * k)) * (x - 905.0) / 20.0;\n"
             "  return r;\n"
             "}\n";
    // True triple screens (core/triple.cpp; Vulkan only, so only its GLSL has this): the race's 3D view is drawn three
    // times (instances 0 centre, 1 left, 2 right) into a target three times as wide, each with its own push constants'
    // view. See the transform below.
    if (triple_true())
        o << "layout(push_constant) uniform TP { vec4 tp0; vec4 tp1; };\n"
             "out float gl_ClipDistance[2];\n";
    o << "void main() {\n"
         "//REGS\n"
         "  vec4 o[17]; for (int i = 0; i < 17; i++) o[i] = vec4(0.0, 0.0, 0.0, 1.0);\n"
         "  o[1] = vec4(1.0); o[2] = vec4(0.0);\n"
         "  ivec4 a[2] = ivec4[2](ivec4(0), ivec4(0));\n"
         "  vec4 cc[2] = vec4[2](vec4(0.0), vec4(0.0));\n";
    if (branches) o << "  int pc = 0; int stk[8]; int sp = 0;\n  for (int guard = 0; guard < 65536; guard++) { switch (pc) {\n";
    for (size_t i = 0; i < prog.size(); i++) {
        const VpInst& in = prog[i];
        if (branches) o << "  case " << i << ":\n";
        u32 vo = in.vec_op(), so = in.sca_op();
        std::string ve = vo ? vec_expr(in, vo) : "", se = so ? sca_expr(in, so) : "";
        o << "  {";
        if (!ve.empty()) o << "vec4 tv = " << ve << ";";
        if (!se.empty()) o << "vec4 ts = " << se << ";";
        if (!ve.empty()) emit_writes(o, in, "tv", false);
        if (!se.empty()) emit_writes(o, in, "ts", true);
        if (branches) {
            u32 t = in.target() - start;
            std::string cnd = branch_cond_expr(in);
            switch (so) {
            case 8: case 9: o << "if (" << cnd << ") { pc = " << t << "; continue; }"; break;  // BRA / BRI
            case 10: case 11: o << "if (" << cnd << ") { stk[sp++] = " << i + 1 << "; pc = " << t << "; continue; }"; break;
            case 12: o << "if (" << cnd << ") { if (sp == 0) break; pc = stk[--sp]; continue; }"; break;  // RET
            case 17: case 18: {  // BRB / CLB: branch on boolean constant
                std::string b = "((bools.x >> " + std::to_string(in.branch_index()) + ") & 1u) " +
                                (in.brb_cond_true() ? "!= 0u" : "== 0u");
                if (so == 17) o << "if (" << b << ") { pc = " << t << "; continue; }";
                else o << "if (" << b << ") { stk[sp++] = " << i + 1 << "; pc = " << t << "; continue; }";
                break;
            }
            }
        }
        o << "}\n";
        if (info) {
            if ((vo && in.vec_result() && in.dst() != 0x1F) || (so && in.sca_dst_tmp() == 0x3F && in.dst() != 0x1F))
                info->outputs_written |= 1u << in.dst();
        }
    }
    if (branches) o << "  default: break; } break; }\n";
    // The viewport transform in homogeneous form. The window z range is SET_CLIP_MIN/MAX, set as GL's depth
    // range with GL 0..1 clip z (surf.zw map to it), so depth clamping and near/far clipping act per
    // fragment on window z as on the RSX. (Clamping here per vertex bent the depth of every shadow caster
    // crossing the range: bands and hard edges in the road's shadows.)
    o << "  vec4 pos = o[0];\n";
    // True triple: misc.z 2 marks a draw of the race's 3D view (3: one that may repeat a flat full-screen layer on the
    // side screens, as it samples nothing). The game's clip position gives the view-space point back (x = clip x *
    // tp0.x, depth = clip w); each screen turns it (side screens by the angle, sign s) and projects it with its own
    // frustum (an off-centre one for the sides). Depth: z' = z + (w' - w), the game's own depth curve along the new
    // view's axis, so the far plane stays the far plane. Flat (w = 1) layers that sample something stay on the centre.
    if (triple_true())
        o << "  float t_d0 = pos.w; int t_slot = gl_InstanceIndex; bool t_on = misc.z >= 2.0, t_kill = false;\n"
             "  if (t_on && abs(pos.w - 1.0) > 1.0e-5) {\n"
             "    if (t_slot == 0) { pos.x *= tp0.y; pos.y *= tp0.z; }\n"
             "    else {\n"
             "      float s = t_slot == 1 ? -1.0 : 1.0, X = pos.x * tp0.x, D = pos.w;\n"
             "      float X2 = X * tp0.w - s * D * tp1.x, D2 = D * tp0.w + s * X * tp1.x;\n"
             "      pos.x = tp1.y * X2 + s * tp1.z * D2; pos.y *= tp1.w; pos.w = D2;\n"
             "    }\n"
             "  } else if (t_on && t_slot != 0 && misc.z < 3.0) t_kill = true;\n";
    o << "  vec2 xy = pos.xy * vp_scale.xy + pos.w * vp_offset.xy;\n";
    // Wide screens (core/camera_view.cpp): the race's 3D view is squeezed across the 16:9 target around column misc.w
    // by misc.z, so that the camera sees more at the sides; the present pass stretches it back. Only perspective
    // vertices: the full-screen passes over the view (w = 1) cover it as they are. Emitted only on a wide screen, so
    // 16:9 keeps its shader caches.
    // With wide culling (camera_view_wide_cull) the game already projects the wide picture's width, with a taller view
    // than wanted: its rows are stretched back by 1 / misc.z around the middle row instead.
    // (misc.z is negative then: the draw code sends -k)
    if (camera_view_wide_aspect() > 16.0f / 9.0f + 1e-3f)
        o << "  if (misc.z > 0.0 && abs(pos.w - 1.0) > 1.0e-5) xy.x = xy.x * misc.z + pos.w * misc.w * (1.0 - misc.z);\n"
             "  if (misc.z < 0.0 && abs(pos.w - 1.0) > 1.0e-5) xy.y = xy.y / -misc.z + pos.w * surf.y * 0.5 * (1.0 + 1.0 / misc.z);\n";
    // HUD at the screen edges (res_passes.h): each corner moved by the zone it sits in (misc.w = -k on those draws only)
    if (g_settings.hud_edges)
        o << "  if (misc.w < 0.0 && pos.w != 0.0) xy.x = hud_edges_x(xy.x / pos.w, xy.y / pos.w, -misc.w) * pos.w;\n";
    o << "  gl_Position = vec4(xy / surf.xy * 2.0 - pos.w,\n"
         "                     pos.z * surf.z + pos.w * surf.w, pos.w);\n";
    // True triple: each view kept inside its own third of the target by two clip planes, then moved into it
    if (triple_true())
        o << "  if (t_on) {\n"
             "    float t_lx = gl_Position.x;\n"
             "    gl_ClipDistance[0] = t_kill ? -1.0 : t_lx + gl_Position.w;\n"
             "    gl_ClipDistance[1] = t_kill ? -1.0 : gl_Position.w - t_lx;\n"
             "    gl_Position.z += (pos.w - t_d0) * (1.0 - surf.w);\n"
             "    gl_Position.x = (t_lx + gl_Position.w * (1.0 + 2.0 * float(t_slot))) / 3.0 - gl_Position.w;\n"
             "  } else { gl_ClipDistance[0] = 1.0; gl_ClipDistance[1] = 1.0; }\n";
    o << ""
         // the point size: the program's when it routes it to the rasterizer, else SET_POINT_SIZE (misc.x)
         << (g_settings.res_custom ? "  gl_PointSize = min(bools.z != 0u ? o[6].x : misc.x, 63.375) * misc.y;\n"
                                          : "  gl_PointSize = min(bools.z != 0u ? o[6].x : misc.x, 63.375);\n") <<
         "  v_col0 = o[1]; v_col1 = o[2]; v_bfc0 = o[3]; v_bfc1 = o[4]; v_fog = o[5];\n"
         "  for (int i = 0; i < 8; i++) v_tc[i] = o[7 + i];\n"
         // RSX output 6 (the NV40 point-size slot) is texture coordinate 9; GT6 passes its
         // atmospheric extinction there
         "  v_tc[8] = o[15]; v_tc[9] = o[6];\n"
         "}\n";
    return scalarize_regs(o.str(), "//REGS\n", "r");
}

}  // namespace glr
