# Engine / fuel map (core/fuelmap.cpp): usage  python -I patch_fuelmap.py <ppu_f014.cpp in> <ppu_f014.cpp out>
# In f_005b8810 (the car's engine update) the full-load torque at the current rpm, from the torque curve lookup
# f_005c6400, is stored at [car+12]+1900. The patch multiplies that one store by fuelmap_torque_scale(state), which is
# the fuel map's power factor for the local player's car in a race and 1 for every other car. Running it twice is fine.
import sys
src, dst = sys.argv[1], sys.argv[2]
OLD = ("c.lr=0x5b8998;f_005c6400(c,m);\n"
       "c.r[3]=c.r[25]|c.r[25];\n"
       "{u32 e=(u32)(c.r[31]+1900);stf32(m,e,(f32)c.f[1].d);}\n")
NEW = ("c.lr=0x5b8998;f_005c6400(c,m);\n"
       "c.r[3]=c.r[25]|c.r[25];\n"
       "{u32 e=(u32)(c.r[31]+1900);stf32(m,e,(f32)(c.f[1].d*(f64)fuelmap_torque_scale((u32)c.r[31])));}  // fuel map\n")
DECL = "float fuelmap_torque_scale(u32 s);  // core/fuelmap.cpp"
t = open(src, encoding="latin1", newline="").read()
nl = "\r\n" if "\r\n" in t[:2000] else "\n"
old, new = OLD.replace("\n", nl), NEW.replace("\n", nl)
if t.count(new) == 1 and DECL in t:
    print("patch_fuelmap: already applied")
else:
    if t.count(old) != 1:
        sys.exit("patch_fuelmap: expected 1 match, found %d" % t.count(old))
    t = t.replace(old, new)
    head = '#include "ppu_rt.h"' + nl
    if not t.startswith(head):
        sys.exit("patch_fuelmap: unexpected file start")
    t = head + DECL + nl + t[len(head):]
    print("patch_fuelmap: applied")
open(dst, "w", encoding="latin1", newline="").write(t)
