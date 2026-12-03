"""Turn the SPU blocks the runtime recorded (run/spu_blocks.txt) into compiled code (generated/spu).

Each block becomes a function that runs its instructions as exec<OP>(..., word, pc, npc) calls with
constant words, so the compiler folds the decoding away; spu_index.cpp lists them for the runtime.
Blocks recorded before stay (they are merged into run/spu_blocks_all.txt).

usage: spu_gen.py [blocks per file]
"""
import glob
import os
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))  # the project folder (copies keep to their own)
RUN = os.path.join(ROOT, "run")
OUT = os.path.join(ROOT, "generated", "spu")
PER_FILE = int(sys.argv[1]) if len(sys.argv) > 1 else 400


def read(path):
    blocks = {}
    if not os.path.exists(path):
        return blocks
    for line in open(path):
        p = line.split()
        if len(p) < 4:
            continue
        pc, h, n = int(p[0], 16), int(p[1], 16), int(p[2])
        ins = [(int(x.split(":")[0], 16), int(x.split(":")[1])) for x in p[3:]]
        if len(ins) != n:
            continue  # cut short (the run was stopped while writing)
        blocks[h] = (pc, n, ins)
    return blocks


def bswap(w):
    return int.from_bytes(w.to_bytes(4, "big"), "little")


def op_ids():
    """Instruction ids by name, from enum Op in runtime/spu/spu_exec.h."""
    src = open(os.path.join(ROOT, "runtime", "spu", "spu_exec.h")).read()
    body = src[src.index("enum Op : u8 {"):]
    body = body[body.index("{") + 1 : body.index("};")]
    names = [n.strip() for n in body.replace("\n", " ").split(",") if n.strip()]
    return {n: i for i, n in enumerate(names)}


OPS = op_ids()
# instructions that call out of the block with the thread
CALLS_OUT = {OPS[n] for n in ("O_UNK", "O_STOP", "O_RDCH", "O_RCHCNT", "O_WRCH", "O_STOPD")}
# pc-relative branches without link (a block ending in one back to its start is a loop)
REL_BRANCHES = {OPS[n] for n in ("O_BR", "O_BRZ", "O_BRNZ", "O_BRHZ", "O_BRHNZ")}
LOCAL_REGS = True  # loops and longer blocks keep their registers in locals (see the block writer)
LOCAL_MIN = 12     # instructions a non-loop block needs for that
# Blocks whose float values provably stay inside the IEEE range, so their float ops skip the
# extended-range check (exact all the same; see exec<OP, NOXF> in spu_exec.h):
# 444f42ea311ea887 = 0x076a8, the loop of GT6's final-image overlay kernel 0x07520 (PDI composite):
# its inputs are bytes over 256 or 32768 and fixed constants, the reciprocal is of a polynomial >= 1
# (work\analysis\overlay\native_composite_plan.md).
NOXF_BLOCKS = {0x444f42ea311ea887}
# Registers that hold the same value at every entry of a hot block (tools\spu_hints.txt, from a
# GT6_SPU_CONSTPROF run): these blocks get a second version compiled for those values, behind a check
# that they are in the registers, so shuffle controls and float constants fold away. A register the
# block may write never counts. Anything else at run time takes the normal version.
HINTS = {}
_hints_path = os.path.join(ROOT, "tools", "spu_hints.txt")
if os.path.exists(_hints_path):
    for line in open(_hints_path):
        p = line.split()
        if len(p) == 6:
            HINTS.setdefault(int(p[0], 16), {})[int(p[1])] = [int(x, 16) for x in p[2:]]
# four-operand forms, whose destination is the field at bits 21-27
RRR_OPS = {OPS[n] for n in ("O_SELB", "O_SHUFB", "O_MPYA", "O_FNMS", "O_FMA", "O_FMS")}


def rel_target(pc, w):
    i16 = (w >> 7) & 0xFFFF
    if i16 & 0x8000:
        i16 -= 0x10000
    return (pc + (i16 << 2)) & 0x3FFFC


blocks = read(os.path.join(RUN, "spu_blocks_all.txt"))
new = read(os.path.join(RUN, "spu_blocks.txt"))
added = len(set(new) - set(blocks))
blocks.update(new)
with open(os.path.join(RUN, "spu_blocks_all.txt"), "w") as f:
    for h, (pc, n, ins) in sorted(blocks.items()):
        f.write("%05x %016x %d %s\n" % (pc, h, n, " ".join("%08x:%d" % i for i in ins)))
if os.path.exists(os.path.join(RUN, "spu_blocks.txt")):
    os.remove(os.path.join(RUN, "spu_blocks.txt"))

os.makedirs(OUT, exist_ok=True)
for old in glob.glob(os.path.join(OUT, "spu_b*.cpp")):
    os.remove(old)
items = sorted(blocks.items())
files = []
for fi in range(0, len(items), PER_FILE):
    chunk = items[fi : fi + PER_FILE]
    name = "spu_b%03d.cpp" % (fi // PER_FILE)
    lines = ['// Compiled SPU blocks (tools\\spu_gen.py).', '#include "spu/spu_exec.h"',
                 "#ifndef SPU_CHAIN  // (built against a runtime from before block chaining: back to the dispatcher after each block)",
                 "#define SPU_CHAIN(t, npc) ((void)0)", "#endif", "", "namespace spu {", ""]
    for h, (pc, n, ins) in chunk:
        lines.append("extern const u32 W_%016x[] = {%s};" % (h, ", ".join("0x%08xu" % bswap(w) for w, _ in ins)))
        # Blocks that never leave their own code (no channel or stop instructions) see the registers
        # through a restrict pointer: nothing else touches them meanwhile, so the compiler may keep
        # them in host registers across local-store accesses.
        own = not any(op in CALLS_OUT for _, op in ins)
        last_w, last_op = ins[-1]
        # A block that branches back to its own start runs its iterations here instead of returning
        # to the dispatcher each time; it leaves when the branch goes elsewhere, interrupts are
        # enabled, the thread is to stop, or its code pages were stored to.
        loop = own and last_op in REL_BRANCHES and rel_target(pc + 4 * (n - 1), last_w) == pc
        # Loops and longer blocks work on a local copy of the registers they name (copied in once,
        # the ones they may write copied back on the way out), which the compiler keeps in host
        # registers across instructions and iterations.
        local = LOCAL_REGS and own and (loop or n >= LOCAL_MIN)
        def emit(suffix, known):
            if local:
                regs = sorted({(w >> s) & 0x7F for w, _ in ins for s in (0, 7, 14, 21)})
                # written: the rt field, and the rt field of the four-operand forms (bits 21-27); other
                # fields named here are only read, and copying back an unchanged register is harmless
                wregs = sorted({w & 0x7F for w, _ in ins} | {(w >> 21) & 0x7F for w, op in ins if op in RRR_OPS})
                lines.append("static inline __attribute__((always_inline)) u32 R_%016x%s(Thread& t, v128* __restrict gp) {" % (h, suffix))
                lines.append("    v128 g[128];")
                lines.append("    " + " ".join(("g[%d].i = _mm_setr_epi32(%s);" % (r, ", ".join("(int)0x%08xu" % x for x in known[r]))) if r in known else ("g[%d].i = gp[%d].i;" % (r, r)) for r in regs))
                fail = "goto fail;"
            elif own:
                lines.append("static inline __attribute__((always_inline)) u32 R_%016x(Thread& t, v128* __restrict g) {" % h)
                fail = "return ~0u;"
            else:
                lines.append("SPU_BLOCK u32 B_%016x(Thread& t) {" % h)
                lines.append("    v128* g = t.gpr;")
                fail = "return ~0u;"
            lines.append("    u8* const ls = t.ls;")
            lines.append("    u32 npc;")
            ind = "    "
            if loop:
                p0, p1 = pc >> 12, (pc + 4 * n - 1) >> 12
                lines.append("    const auto gen0 = t.ls_gen[%d], gen1 = t.ls_gen[%d];" % (p0, p1))
                lines.append("    for (;;) {")
                ind = "        "
            noxf = ", true" if h in NOXF_BLOCKS else ""
            for k, (w, op) in enumerate(ins):
                a = pc + 4 * k
                lines.append("%snpc = 0x%05xu; if (!exec<%d%s>(t, ls, g, 0x%08xu, 0x%05xu, npc)) %s" % (ind, a + 4, op, noxf, w, a, fail))
            back = "    " + " ".join("gp[%d].i = g[%d].i;" % (r, r) for r in wregs) if local else ""
            if local and not loop:
                lines.append(back)
                lines.append("    return npc;")
                lines.append("fail:")
                lines.append(back)
                lines.append("    return ~0u;")
            elif local:
                lines.append("        if (npc != 0x%05xu || t.stop_requested.load(std::memory_order_relaxed) ||" % pc)
                lines.append("            t.ls_gen[%d] != gen0 || t.ls_gen[%d] != gen1 || (t.ie && (++t.irq_poll & 63) == 0))" % (p0, p1))
                lines.append("            break;")
                lines.append("        t.insts += %d;" % n)
                lines.append("    }")
                lines.append(back)
                lines.append("    return npc;")
                lines.append("fail:")
                lines.append(back)
                lines.append("    return ~0u;")
            elif loop:
                # (with interrupts enabled it returns every 16 iterations, so the dispatcher can check them)
                lines.append("        if (npc != 0x%05xu || t.stop_requested.load(std::memory_order_relaxed) ||" % pc)
                lines.append("            t.ls_gen[%d] != gen0 || t.ls_gen[%d] != gen1 || (t.ie && (++t.irq_poll & 63) == 0))" % (p0, p1))
                lines.append("            return npc;")
                lines.append("        t.insts += %d;" % n)
                lines.append("    }")
            elif own:
                lines.append("    return npc;")
            else:
                lines.append("    SPU_CHAIN(t, npc);")
                lines.append("    return npc;")
            lines.append("}")

        known = {}
        if local and h in HINTS:
            wr = {w & 0x7F for w, _ in ins} | {(w >> 21) & 0x7F for w, op in ins if op in RRR_OPS}
            rd = {(w >> s) & 0x7F for w, _ in ins for s in (0, 7, 14, 21)}
            known = {r: v for r, v in HINTS[h].items() if r in rd and r not in wr}
        if known:
            emit("_K", known)
        emit("", {})
        if known:
            lines.append("SPU_BLOCK u32 B_%016x(Thread& t) {" % h)
            lines.append("    const v128* g = t.gpr;")
            lines.append("    const __m128i same = " + " & ".join("_mm_cmpeq_epi32(g[%d].i, _mm_setr_epi32(%s))" % (r, ", ".join("(int)0x%08xu" % x for x in known[r])) for r in sorted(known)) + ";")
            lines.append("    const u32 npc = _mm_movemask_epi8(same) == 0xFFFF ? R_%016x_K(t, t.gpr) : R_%016x(t, t.gpr);" % (h, h))
            lines.append("    SPU_CHAIN(t, npc);")
            lines.append("    return npc;")
            lines.append("}")
        elif own:
            lines.append("SPU_BLOCK u32 B_%016x(Thread& t) { const u32 npc = R_%016x(t, t.gpr); SPU_CHAIN(t, npc); return npc; }" % (h, h))
    lines.append("")
    lines.append("}  // namespace spu")
    open(os.path.join(OUT, name), "w").write("\n".join(lines) + "\n")
    files.append(name)

idx = ['// Compiled SPU blocks (written by tools\\spu_gen.py).', '#include "spu/spu_exec.h"', "", "namespace spu {"]
for h, _ in items:
    idx.append("extern const u32 W_%016x[]; SPU_BLOCK u32 B_%016x(Thread& t);" % (h, h))
idx.append("const BlockInfo g_spu_blocks[%d] = {" % max(1, len(items)))
for h, (pc, n, ins) in items:
    idx.append("    {0x%016xull, 0x%05xu, %du, W_%016x, B_%016x}," % (h, pc, n, h, h))
idx.append("};")
idx.append("const u32 g_spu_block_count = %d;" % len(items))
idx.append("}  // namespace spu")
open(os.path.join(OUT, "spu_index.cpp"), "w").write("\n".join(idx) + "\n")
print("%d blocks (%d new), %d instructions, %d files" % (len(items), added, sum(b[1] for b in blocks.values()), len(files)))
