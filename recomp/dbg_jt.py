import json
import sys

sys.path.insert(0, r"C:\GT6 RECOMP\recomp")
import ppc
import ppu_analyze as pa

img = ppc.Image(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf")
code = [(lo, hi) for lo, hi in img.exec_sections() if hi - lo >= 4]
an = pa.Analyzer(img, code, [0x94183c, 0x941ecc], {})
a = int(sys.argv[1], 16)
s = int(sys.argv[2], 16)
toc = pa.TOC
v = img.r32(toc - 32372)
print("toc slot value", hex(v) if v is not None else None)
print("table words:", [hex(img.r32(v + 4 * i)) for i in range(4)] if v else None)
print(an.resolve_jump_table(s, a))
