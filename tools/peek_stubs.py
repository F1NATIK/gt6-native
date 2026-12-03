import json, struct, sys
d = open(r"C:\GT6 RECOMP\work\self\EMAIN-1.22.elf", "rb").read()
TEXT_OFF = 0x10000  # segment 0 vaddr 0x10000 at file offset? computed below
phoff = struct.unpack_from(">Q", d, 0x20)[0]
t, fl, off, va = struct.unpack_from(">IIQQ", d, phoff)
def r32(a): return struct.unpack_from(">I", d, off + a - va)[0]
imps = json.load(open(r"C:\GT6 RECOMP\analysis\phase1\imports.json"))
print("seg0 off", hex(off), "va", hex(va))
lib = imps[0]
print(lib["name"], lib["funcs"][:3])
# dump words around stub section start
for a in range(0x10b8178, 0x10b8178 + 0x80, 4):
    print(hex(a), "%08x" % r32(a))
# where does slot table live and what is in it
xp = None
