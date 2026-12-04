"""Lets each road piece on a course have its own wall distance (runtime/core/rail_open.cpp, rail_wall_line).

f_00c92390 builds a course's walls piece by piece: for each placed piece it calls f_00c91558 once per side with the
piece's wall line from its road definition (RAIL +0x98 or +0xA0) in r4 and the placed piece in r6. Both calls go
through rail_wall_line instead, which can stand that one piece's wall further out before the line is read.

usage: patch_rail_walls.py <generated ppu_f033.cpp> <output file>   (the two may be the same file; run after patch_course_tree.py)
"""
import sys

CALLS = ["c.lr=0xc92700;f_00c91558(c,m);\n", "c.lr=0xc92714;f_00c91558(c,m);\n"]
DECL = "void rail_wall_line(PPUContext&c,u8*m);\n"

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read().decode("utf-8")
crlf = "\r\n" in data
if crlf:
    data = data.replace("\r\n", "\n")
done = [c.replace("f_00c91558", "rail_wall_line") for c in CALLS]
if all(d in data for d in done):
    print("already patched")
else:
    for c in CALLS:
        if data.count(c) != 1:
            raise SystemExit("pattern not found: this isn't the translated code this patch is for")
    for c, d in zip(CALLS, done):
        data = data.replace(c, d)
    first = data.index("void f_")
    data = data[:first] + DECL + data[first:]
if crlf:
    data = data.replace("\n", "\r\n")
open(dst, "wb").write(data.encode("utf-8"))
