"""Lets the 60 fps replays option keep replays and TV camera shots at 60 fps, in the translated ppu_f004.

GT6 draws every second vblank in these scenes (frame interval 2), while the race itself always updates 60 times a second.
With g_replay60 on, the "heavy scene" case in f_001f90fc stays at interval 1. The game's own force30fps_mode (in c.r[31])
still gets 2. Two load meters also read the interval, as their frame budget (f_001fb828, f_0021927c): those keep reading 2
in the scenes held at 60, or they call the scene overloaded, and the first also switches on a camera jitter. So they work
as they do at 30.

With it off (the default) the code does the same as before. g_replay60 is defined here, so a tree that has the runtime
change but not this edit fails to link instead of the option silently doing nothing. generated/ppu/ppu_f004.cpp needs this
once when the runtime change is merged (see patches/replay_60fps/README.md).

usage: patch_replay60.py <generated ppu_f004.cpp> <output file>   (the two may be the same file)
"""
import sys

EDITS = [
    ("L_001f9464:;\ncmps(c,7,(s64)(s32)c.r[31],(s64)0);\nc.r[0]=0x1ULL;\n",
     "L_001f9464:;\ng_replay60_held=false;\ncmps(c,7,(s64)(s32)c.r[31],(s64)0);\nc.r[0]=0x1ULL;\n"),
    ("L_001f9470:;\nc.r[0]=0x2ULL;\nL_001f9474:;\n",
     "L_001f9470:;\ng_replay60_held=g_replay60&&c.r[31]==0;\nc.r[0]=g_replay60_held?0x1ULL:0x2ULL;\nL_001f9474:;\n"),
    ("void f_001f84f0(PPUContext&c,u8*m){PPU_ENTER(c,0x1f84f0);\n",  # (race teardown: back to interval 1)
     "void f_001f84f0(PPUContext&c,u8*m){PPU_ENTER(c,0x1f84f0);\ng_replay60_held=false;\n"),
    ("c.r[31]=ld32(m,(u32)(c.r[29]+28));\nc.lr=0x1fb8b8;f_008a7604(c,m);\n",
     "c.r[31]=g_replay60_held?2ULL:ld32(m,(u32)(c.r[29]+28));\nc.lr=0x1fb8b8;f_008a7604(c,m);\n"),
    ("c.r[26]=ld32(m,(u32)(c.r[29]+28));\nc.lr=0x2193e4;f_008a7604(c,m);\n",
     "c.r[26]=g_replay60_held?2ULL:ld32(m,(u32)(c.r[29]+28));\nc.lr=0x2193e4;f_008a7604(c,m);\n"),
]

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read().decode("utf-8")
crlf = "\r\n" in data
text = data.replace("\r\n", "\n")
if "g_replay60" in text:
    sys.exit("already patched")
for old, new in EDITS:
    if text.count(old) != 1:
        sys.exit("expected this code once, found %d: %s" % (text.count(old), old[:50]))
    text = text.replace(old, new)
text = "bool g_replay60 = false;  // see core/settings.h\nstatic bool g_replay60_held = false;  // this scene is at 60 only because of it\n" + text
if crlf:
    text = text.replace("\n", "\r\n")
open(dst, "wb").write(text.encode("utf-8"))
print("patched", dst)
