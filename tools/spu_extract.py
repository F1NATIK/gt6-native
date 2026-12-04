"""The compiled SPU blocks without shipping SPU code: every block the game runs is, word for word, inside the
decrypted game program (EMAIN-1.22.elf) or the libsre firmware module, which a player makes from their own files.

  spu_extract.py index  <elf> <libsre.prx> <blocks list> <out index>
      (here, from a recording) for each block of a run\\spu_blocks_all.txt: which file holds it and where.
      The index has the block's start address, fingerprint, length and that place: no code.
  spu_extract.py blocks <elf> <libsre.prx> <index> <out blocks list>
      (in the build) reads each block back from the player's files and checks it against its fingerprint,
      then adds them to a list tools\\spu_gen.py compiles (the same lines a recording gives: run\\spu_blocks.txt).

Blocks the files don't hold (the SPU running through empty memory, code the firmware writes as it runs) are left
to the interpreter, as they were.
"""
import hashlib
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MASK = (1 << 64) - 1


def fingerprint(pc, code):
    """The runtime's block hash (block_hash in runtime\\spu\\spu_interp.cpp): FNV-1a over the words as they sit in LS."""
    h = 0xCBF29CE484222325 ^ pc
    for i in range(0, len(code), 4):
        h = ((h ^ int.from_bytes(code[i : i + 4], "little")) * 0x100000001B3) & MASK
    return h


def decoder():
    """The interpreter's table from an instruction's top 11 bits to its Op (DecInit in spu_interp.cpp)."""
    src = open(os.path.join(ROOT, "runtime", "spu", "spu_interp.cpp")).read()
    hdr = open(os.path.join(ROOT, "runtime", "spu", "spu_exec.h")).read()
    body = hdr[hdr.index("enum Op : u8 {") :]
    body = body[body.index("{") + 1 : body.index("};")]
    ops = {n.strip(): i for i, n in enumerate(n for n in body.replace("\n", " ").split(",") if n.strip())}
    init = src[src.index("static struct DecInit") : src.index("} g_dec_init;")]
    table = [0] * 2048
    arrays = {m.group(1): m.group(2) for m in re.finditer(r"std::pair<u32, Op> (\w+)\[\] = \{(.*?)\};", init, re.S)}

    def fill(bits, code, op):
        span = 1 << (11 - bits)
        for i in range(span):
            table[(code << (11 - bits)) | i] = ops[op]

    # in source order: the direct fills and the loops over the arrays
    for m in re.finditer(r"for \(auto& p : (\w+)\) fill\((\d+), p\.first, p\.second\)|(?<![\w.])fill\((\d+), (0x[0-9A-Fa-f]+), (O_\w+)\)", init):
        if m.group(1):
            for code, op in re.findall(r"\{(0x[0-9A-Fa-f]+), (O_\w+)\}", arrays[m.group(1)]):
                fill(int(m.group(2)), int(code, 16), op)
        else:
            fill(int(m.group(3)), int(m.group(4), 16), m.group(5))
    return table


def sha(data):
    return hashlib.sha256(data).hexdigest()


def read_blocks(path):
    blocks = {}
    for line in open(path):
        p = line.split()
        if len(p) < 4:
            continue
        pc, h, n = int(p[0], 16), int(p[1], 16), int(p[2])
        words = [int(x.split(":")[0], 16) for x in p[3:]]
        if len(words) == n:
            blocks[h] = (pc, b"".join(w.to_bytes(4, "big") for w in words))
    return blocks


def index(elf_path, sre_path, blocks_path, out_path):
    files = {"e": open(elf_path, "rb").read(), "s": open(sre_path, "rb").read()}
    blocks = read_blocks(blocks_path)
    lines, missing = [], 0
    for h, (pc, code) in sorted(blocks.items()):
        for k, data in files.items():
            at = data.find(code)
            if at >= 0:
                lines.append("%016x %05x %d %s %x" % (h, pc, len(code) // 4, k, at))
                break
        else:
            missing += 1
    with open(out_path, "w", newline="\n") as f:
        f.write("# SPU blocks: fingerprint, LS address, words, file (e = EMAIN-1.22.elf, s = libsre.prx), offset in it. No code.\n")
        f.write("# e %s\n# s %s\n" % (sha(files["e"]), sha(files["s"])))
        f.write("\n".join(lines) + "\n")
    print("indexed %d of %d blocks (%d not in the files: left to the interpreter)" % (len(lines), len(blocks), missing))


def blocks(elf_path, sre_path, index_path, out_path):
    files = {"e": open(elf_path, "rb").read(), "s": open(sre_path, "rb").read()}
    dec = decoder()
    good, bad, out = 0, 0, []
    for line in open(index_path):
        if line.startswith("#") or not line.strip():
            continue
        h, pc, n, k, at = line.split()
        h, pc, n, at = int(h, 16), int(pc, 16), int(n), int(at, 16)
        code = files[k][at : at + 4 * n]
        if len(code) != 4 * n or fingerprint(pc, code) != h:
            bad += 1
            continue
        words = [int.from_bytes(code[i : i + 4], "big") for i in range(0, len(code), 4)]
        out.append("%05x %016x %d %s" % (pc, h, n, " ".join("%08x:%d" % (w, dec[w >> 21]) for w in words)))
        good += 1
    with open(out_path, "a", newline="\n") as f:  # (added to what's there: spu_gen.py merges it)
        f.write("\n".join(out) + ("\n" if out else ""))
    print("%d SPU blocks from your files%s" % (good, " (%d didn't match: other versions of the files)" % bad if bad else ""))
    return good, bad


if __name__ == "__main__":
    if len(sys.argv) == 6 and sys.argv[1] == "index":
        index(*sys.argv[2:])
    elif len(sys.argv) == 6 and sys.argv[1] == "blocks":
        good, bad = blocks(*sys.argv[2:])
        sys.exit(0 if good else 1)
    else:
        print(__doc__)
        sys.exit(2)
