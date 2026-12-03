"""Lets the shadow distance option scale how far the sun's shadow reaches, in the translated setter f_008bd2b4.

It is the one place the game sets the shadow map's far distance. With g_shadow_far_scale at 1 (the default) the same value
is stored as before. The variable is defined here, so a tree that has the runtime change but not this edit fails to link
instead of the option silently doing nothing. generated/ppu/ppu_f022.cpp needs this once when the runtime change is merged
(see patches/shadow_distance/README.md).

usage: patch_shadow_far.py <generated ppu_f022.cpp> <output file> (the two may be the same file)
"""
import sys

OLD = (
    "void f_008bd2b4(PPUContext&c,u8*m){PPU_ENTER(c,0x8bd2b4);\n"
    "c.r[9]=ld32(m,(u32)c.r[3]);\n"
    "{u32 e=(u32)(c.r[9]+56);stf32(m,e,(f32)c.f[1].d);}\n"
)
NEW = (
    "float g_shadow_far_scale = 1.0f;  // see core/settings.h\n"
    "void f_008bd2b4(PPUContext&c,u8*m){PPU_ENTER(c,0x8bd2b4);\n"
    "c.r[9]=ld32(m,(u32)c.r[3]);\n"
    "{u32 e=(u32)(c.r[9]+56);stf32(m,e,(f32)(c.f[1].d*g_shadow_far_scale));}\n"
)

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read().decode("utf-8")
crlf = "\r\n" in data
text = data.replace("\r\n", "\n")
if "g_shadow_far_scale" in text:
    sys.exit("already patched")
if text.count(OLD) != 1:
    sys.exit("expected the shadow far setter once, found %d" % text.count(OLD))
text = text.replace(OLD, NEW)
if crlf:
    text = text.replace("\n", "\r\n")
open(dst, "wb").write(text.encode("utf-8"))
print("patched", dst)
