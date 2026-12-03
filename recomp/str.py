"""Print NUL-terminated strings at EMAIN addresses."""
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
for arg in sys.argv[1:]:
    a = int(arg, 16)
    s = bytearray()
    while len(s) < 200:
        b = img.r8(a + len(s)) if hasattr(img, "r8") else (img.r32((a + len(s)) & ~3) >> (8 * (3 - ((a + len(s)) & 3)))) & 0xFF
        if b == 0:
            break
        s.append(b)
    print("%08x: %s" % (a, s.decode("latin-1")))
