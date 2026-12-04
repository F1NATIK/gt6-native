"""Calls rail_open_loaded() (runtime/core/rail_open.cpp) just after the course maker finishes loading a road model file.

The call goes in f_0053ae70, just after f_00c8cd90 ties the loaded crs/rNNN.rmdl and crs/rNNN.rdef together: both are in memory and ready, and nothing has used them yet.

usage: patch_rail_open.py <generated ppu_f013.cpp> <output file>   (the two may be the same file)
"""
import sys

OLD = "c.lr=0x53bd10;f_00c8cd90(c,m);\n"
NEW = OLD + "{void rail_open_loaded(); rail_open_loaded();}\n"

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read().decode("utf-8")
crlf = "\r\n" in data
if crlf:
    data = data.replace("\r\n", "\n")
if NEW in data:
    print("already patched")
elif data.count(OLD) != 1:
    raise SystemExit("pattern not found: this isn't the translated code this patch is for")
else:
    data = data.replace(OLD, NEW)
if crlf:
    data = data.replace("\n", "\r\n")
open(dst, "wb").write(data.encode("utf-8"))
