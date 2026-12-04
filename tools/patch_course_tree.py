"""Stops GT6's course maker overrunning its collision tree builder (f_00ca5e60), for long or winding custom courses.

The builder keeps one 96-byte scratch record per tree level in an array made for 40 levels (0xF00 bytes, f_00ca66e8), and never
checks the level, so a deeper tree writes over the heap after it: the game then crashes while the course loads. With this, a branch
that reaches g_course_tree_limit stops splitting and becomes a leaf, as a branch not worth splitting does anyway. g_course_tree_limit
is 0 unless the long_courses setting is on, and at 0 the result is the same as before.

The same setting also makes the builder's list of triangles (f_00ca6108, 640 KB, with no check that it is full) 4 MB.

usage: patch_course_tree.py <generated ppu_f033.cpp> <output file>   (the two may be the same file)
"""
import sys

OLD = (
    "c.lr=0xca5ef0;f_00ca5844(c,m);\n"
    "c.r[3]=rotl32x(c.r[3],0)&0xffULL;\n"
)
NEW = OLD + "if(g_course_tree_limit&&(s32)c.r[31]>=g_course_tree_limit)c.r[3]=0;\n"
OLD_POOL = (
    "c.r[5]=0x10ULL;\n"
    "c.r[4]=0xa0000ULL;\n"
    "c.r[3]=rotl64(c.r[3],0)&0xffffffffULL;\n"
    "c.lr=0xca61ac;"
)
NEW_POOL = OLD_POOL.replace("c.r[4]=0xa0000ULL;", "c.r[4]=g_course_tree_limit?0x400000ULL:0xa0000ULL;")
DECL = "extern int g_course_tree_limit;  // see tools/patch_course_tree.py\n"

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read().decode("utf-8")
crlf = "\r\n" in data
if crlf:
    data = data.replace("\r\n", "\n")
if data.count(OLD) != 1:
    if NEW in data:
        print("already patched")
    else:
        raise SystemExit("pattern not found: this isn't the translated code this patch is for")
else:
    if data.count(OLD_POOL) != 1:
        raise SystemExit("pattern not found: this isn't the translated code this patch is for")
    data = DECL + data.replace(OLD, NEW).replace(OLD_POOL, NEW_POOL)
if crlf:
    data = data.replace("\n", "\r\n")
open(dst, "wb").write(data.encode("utf-8"))
