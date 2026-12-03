"""Print the code address and TOC of function descriptors (OPDs) in EMAIN."""
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
for arg in sys.argv[1:]:
    a = int(arg, 16)
    print("%08x -> code %08x toc %08x" % (a, img.r32(a), img.r32(a + 4)))
