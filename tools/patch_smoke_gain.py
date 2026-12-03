"""Smoke amount (launcher option smoke_amount) in the translated wheel effects code (f_004cd810).

GT6 works out a wheel's smoke strength as (value - threshold) / 20, where the threshold (rodata 0x1145c60) is what the
"Smoke start" option moves. This multiplies that strength by g_smoke_gain, in both places the function computes it,
so a smoking tyre makes more or less smoke while the temperature it starts at stays the same. The tyre marks are
worked out from the same number later on (tools/patch_gen.py): there the factor is taken out again, so they don't
change. g_smoke_gain is 1 by default, and the result is then the same as before, bit for bit.

Run after patch_gen.py (it expects the marks code as patch_gen.py leaves it).
usage: patch_smoke_gain.py <generated ppu_f012.cpp> <output file>   (the two may be the same file)
"""
import sys

FN = "void f_004cd810(PPUContext&c,u8*m){"
EDITS = [
    # the strength from wheel field +52, before it decides on smoke and marks
    ("c.f[31].d=(f64)(f32)(c.f[0].d/c.f[22].d);\nif(c.cr[14]){goto L_004ce200;}\n",
     "c.f[31].d=(f64)(f32)(c.f[0].d/c.f[22].d);\nif(g_smoke_gain!=1.0f)c.f[31].d=(f64)(f32)(c.f[31].d*(f64)g_smoke_gain);\nif(c.cr[14]){goto L_004ce200;}\n"),
    # the marks: the factor taken out again
    ("c.f[1].d=(f64)(f32)((g_skid_delta==0.0f?c.f[31].d:c.f[31].d+",
     "c.f[1].d=(f64)(f32)((g_skid_delta==0.0f?(g_smoke_gain==1.0f?c.f[31].d:c.f[31].d/(f64)g_smoke_gain):(g_smoke_gain==1.0f?c.f[31].d:c.f[31].d/(f64)g_smoke_gain)+"),
    # the second smoke test, from wheel field +48
    ("c.f[0].d=(f64)(f32)(c.f[0].d/c.f[22].d);\nc.f[3].d=(f64)(f32)(c.f[0].d*c.f[16].d);\n",
     "c.f[0].d=(f64)(f32)(c.f[0].d/c.f[22].d);\nif(g_smoke_gain!=1.0f)c.f[0].d=(f64)(f32)(c.f[0].d*(f64)g_smoke_gain);\nc.f[3].d=(f64)(f32)(c.f[0].d*c.f[16].d);\n"),
]

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read().decode("utf-8")
crlf = "\r\n" in data
text = data.replace("\r\n", "\n")
if "g_smoke_gain" in text:
    sys.exit("already patched")
if "g_skid_delta" not in text:
    sys.exit("run tools/patch_gen.py first")
start = text.index(FN)
end = text.index("\nvoid f_", start + len(FN))
body = text[start:end]
for old, new in EDITS:
    if body.count(old) != 1:
        sys.exit("expected this once in f_004cd810, found %d: %r" % (body.count(old), old[:60]))
    body = body.replace(old, new)
text = text[:start] + "extern float g_smoke_gain;  // see core/settings.h\n" + body + text[end:]
if crlf:
    text = text.replace("\n", "\r\n")
open(dst, "wb").write(text.encode("utf-8"))
print("patched", dst)
