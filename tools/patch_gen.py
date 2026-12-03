"""Separates tyre marks from tyre smoke in the translated wheel effects code (f_004cd810).

GT6 works out one number from a threshold (rodata 0x1145c60): smoke is emitted from it, then the mark strength is
calculated from it. This adds g_skid_delta to that number for the marks only, so the threshold can stand for smoke
alone. g_skid_delta is 0 at the default settings, and the result is the same as before.

usage: patch_gen.py <generated ppu_f012.cpp> <output file>   (the two may be the same file)
"""
import sys

OLD = (
    "{u32 e=(u32)(c.r[9]+23628);c.f[0].d=(f64)ldf32(m,e);}\n"
    "c.f[1].d=(f64)(f32)(c.f[31].d*c.f[1].d);\n"
    "c.f[1].d=(f64)(f32)(c.f[1].d*c.f[24].d);\n"
)
NEW = (
    "{u32 e=(u32)(c.r[9]+23628);c.f[0].d=(f64)ldf32(m,e);}\n"
    "c.f[1].d=(f64)(f32)((g_skid_delta==0.0f?c.f[31].d:c.f[31].d+(c.cr[14]?(f64)g_skid_delta:(f64)g_skid_delta*c.f[24].d*c.f[15].d))*c.f[1].d);\n"
    "c.f[1].d=(f64)(f32)(c.f[1].d*c.f[24].d);\n"
)
FN = "void f_004cd810(PPUContext&c,u8*m){"

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read().decode("utf-8")
crlf = "\r\n" in data
text = data.replace("\r\n", "\n")
if "g_skid_delta" in text:
    sys.exit("already patched")
start = text.index(FN)
end = text.index("\nvoid f_", start + len(FN))
body = text[start:end]
if body.count(OLD) != 1:
    sys.exit("expected the mark strength code once in f_004cd810, found %d" % body.count(OLD))
text = text[:start] + "extern float g_skid_delta;  // see core/settings.h\n" + body.replace(OLD, NEW) + text[end:]
if crlf:
    text = text.replace("\n", "\r\n")
open(dst, "wb").write(text.encode("utf-8"))
print("patched", dst)
