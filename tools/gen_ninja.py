"""Writes build/build.ninja for GT6.exe (clang++ from llvm-mingw).

usage: gen_ninja.py [release|debug]
"""
import glob
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # the project folder (copies keep to their own)
TC = os.path.join(ROOT, "toolchain", "llvm-mingw", "bin")
mode = sys.argv[1] if len(sys.argv) > 1 else "release"


def esc(p):
    return p.replace("$", "$$").replace(" ", "$ ").replace(":", "$:")


gen = sorted(glob.glob(os.path.join(ROOT, "generated", "*", "*.cpp")))
rt = sorted(glob.glob(os.path.join(ROOT, "runtime", "**", "*.cpp"), recursive=True))
GLSLANG = os.path.join(ROOT, "third_party", "glslang")
inc = '-I"%s" -I"%s" -I"%s"' % (os.path.join(ROOT, "runtime"), os.path.join(ROOT, "runtime", "third_party"), GLSLANG)
# glslang, for the Vulkan back end's shaders (its generated headers are kept with it)
glslang_src = []
for d in ("glslang/GenericCodeGen", "glslang/MachineIndependent", "glslang/MachineIndependent/preprocessor", "glslang/OSDependent/Windows", "glslang/ResourceLimits", "SPIRV"):
    glslang_src += sorted(glob.glob(os.path.join(GLSLANG, *d.split("/"), "*.cpp")))
glslang_src = [s for s in glslang_src if os.path.basename(s) not in ("resource_limits_c.cpp", "stub.cpp")]
common = "-std=c++20 -march=" + os.environ.get("GT6_MARCH", "x86-64-v3") + " -fno-strict-aliasing -fwrapv -gcodeview -g1 " + inc
gen_flags = common + (" -O2 -w" if mode == "release" else " -O1 -w")
rt_flags = common + (" -O2" if mode == "release" else " -O0") + " -Wall -Wno-unused-function -Wno-unused-variable"

out = []
out.append("cxx = %s" % esc(os.path.join(TC, "clang++.exe")).replace("$ ", " ").replace("$:", ":"))
out.append('cxx = "%s"' % os.path.join(TC, "clang++.exe"))
out.append("rule cxx_gen\n  command = $cxx %s -MD -MF $out.d -c $in -o $out\n  depfile = $out.d\n  deps = gcc\n"
           "  description = gen $in" % gen_flags)
out.append("rule cxx_rt\n  command = $cxx %s -MD -MF $out.d -c $in -o $out\n  depfile = $out.d\n  deps = gcc\n"
           "  description = rt $in" % rt_flags)
out.append("rule link\n  command = $cxx -fuse-ld=lld -g1 -Wl,--pdb=GT6.pdb -o $out @$out.rsp -static -lws2_32 -lwinmm -lgdi32"
           " -luser32 -lopengl32 -lole32 -luuid -lmfplat -lmfuuid -ldbghelp -lsynchronization -ldinput8 -ldxguid -Wl,--stack,16777216"
           # Opponents (runtime/core/opponents.cpp): race length (0015619c, 004637a8, 00464ff8) and AI car loads (003d4234)
           " -Wl,--wrap=_Z10f_0015619cR10PPUContextPh -Wl,--wrap=_Z10f_004637a8R10PPUContextPh"
           " -Wl,--wrap=_Z10f_00464ff8R10PPUContextPh -Wl,--wrap=_Z10f_003d4234R10PPUContextPh"
           # race_limit_minute (00155e34, 004637b4, 00464fec) and the event's GameParameter (0034a454, 0034215c)
           " -Wl,--wrap=_Z10f_00155e34R10PPUContextPh -Wl,--wrap=_Z10f_004637b4R10PPUContextPh"
           " -Wl,--wrap=_Z10f_00464fecR10PPUContextPh -Wl,--wrap=_Z10f_0034a454R10PPUContextPh"
           " -Wl,--wrap=_Z10f_0034215cR10PPUContextPh"
           # Race rewind (runtime/core/rewind.cpp): all cars' physics step (0048b05c)
           " -Wl,--wrap=_Z10f_0048b05cR10PPUContextPh\n"
           "  rspfile = $out.rsp\n  rspfile_content = $in\n  description = link $out")
objs = []
out.append("rule cxx_tp\n  command = $cxx %s -O2 -w -MD -MF $out.d -c $in -o $out\n  depfile = $out.d\n  deps = gcc\n"
           "  description = glslang $in" % common)
for src in glslang_src:
    rel = os.path.relpath(src, GLSLANG).replace("\\", "/")
    o = "obj/glslang/" + rel[:-4].replace("/", "_") + ".o"
    out.append("build %s: cxx_tp %s" % (o, esc(src)))
    objs.append(o)
for src in gen:
    o = "obj/gen/" + os.path.basename(os.path.dirname(src)) + "_" + os.path.basename(src)[:-4] + ".o"
    out.append("build %s: cxx_gen %s" % (o, esc(src)))
    objs.append(o)
for src in rt:
    rel = os.path.relpath(src, os.path.join(ROOT, "runtime")).replace("\\", "/")
    o = "obj/rt/" + rel[:-4].replace("/", "_") + ".o"
    out.append("build %s: cxx_rt %s" % (o, esc(src)))
    objs.append(o)
out.append("build GT6.exe: link " + " ".join(objs))
out.append("build gen: phony " + " ".join(o for o in objs if o.startswith("obj/gen/")))
out.append("default GT6.exe")
os.makedirs(os.path.join(ROOT, "build"), exist_ok=True)
text = "\n".join(l for l in out if not l.startswith("cxx = C")) + "\n"
open(os.path.join(ROOT, "build", "build.ninja"), "w").write(text)
print("generated %d + runtime %d sources" % (len(gen), len(rt)))

