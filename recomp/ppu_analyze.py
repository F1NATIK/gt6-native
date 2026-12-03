"""Function discovery for the GT6 EMAIN PPU image.

Starts from the .opd function descriptors, the import stubs and the entry point,
then walks every function's reachable code. Call targets and branches that leave
a function become new function starts; switch tables found in front of `bctr`
become labels. Repeats until nothing new turns up.

usage: ppu_analyze.py <elf> <phase1 dir> <out.json> [extra-starts.txt]
"""
import bisect
import json
import struct
import sys
import time

import ppc

TOC = 0x1644F38


class Analyzer:
    def __init__(self, img, code_ranges, starts, stubs, toc=TOC):
        self.img = img
        self.code = sorted(code_ranges)
        self.words = {}
        for lo, hi in self.code:
            self.words[lo] = (hi, img.words(lo, hi))
        self.starts = sorted(set(starts))
        self.stubs = stubs
        self.results = {}
        self.dirty = set(self.starts)
        self.jt_unresolved = []
        self.toc = toc

    def word(self, a):
        for lo, (hi, ws) in self.words.items():
            if lo <= a < hi:
                return ws[(a - lo) >> 2]
        return None

    def in_code(self, a):
        if a & 3:
            return False
        for lo, hi in self.code:
            if lo <= a < hi:
                return True
        return False

    def code_end(self, a):
        for lo, hi in self.code:
            if lo <= a < hi:
                return hi
        return a

    def func_range(self, s):
        i = bisect.bisect_right(self.starts, s)
        end = self.starts[i] if i < len(self.starts) else 1 << 32
        return s, min(end, self.code_end(s))

    def add_start(self, a):
        if not self.in_code(a):
            return
        i = bisect.bisect_left(self.starts, a)
        if i < len(self.starts) and self.starts[i] == a:
            return
        self.starts.insert(i, a)
        self.dirty.add(a)
        if i > 0:
            self.dirty.add(self.starts[i - 1])

    # ---- switch tables -------------------------------------------------
    def resolve_jump_table(self, s, a):
        """Forward-evaluate a short window before the bctr at `a`."""
        lo = max(s, a - 4 * 40)
        regs = {2: ("c", self.toc)}
        ctr = None
        bound = None
        for pc in range(lo, a, 4):
            regs[2] = ("c", self.toc)  # one TOC per module: r2 is constant
            w = self.word(pc)
            o = ppc.opcd(w)
            d, ra, rb = ppc.rD(w), ppc.rA(w), ppc.rB(w)
            val = None
            if o == 15:  # addis / lis
                base = 0 if ra == 0 else (regs.get(ra, (None, None))[1] if regs.get(ra, ("",))[0] == "c" else None)
                if base is not None:
                    val = ("c", (base + (ppc.simm(w) << 16)) & 0xFFFFFFFF)
            elif o == 14:  # addi / li
                base = 0 if ra == 0 else (regs.get(ra, (None, None))[1] if regs.get(ra, ("",))[0] == "c" else None)
                if base is not None:
                    val = ("c", (base + ppc.simm(w)) & 0xFFFFFFFF)
            elif o == 24:  # ori
                src = regs.get(d)
                if src and src[0] == "c":
                    regs[ra] = ("c", src[1] | ppc.uimm(w))
                else:
                    regs.pop(ra, None)
                continue
            elif o in (32, 58):  # lwz / ld
                src = regs.get(ra)
                if src and src[0] == "c":
                    ea = (src[1] + (ppc.simm(w) if o == 32 else ppc.ds(w))) & 0xFFFFFFFF
                    if o == 58 and (w & 3) == 0:
                        hi_, lo_ = self.img.r32(ea), self.img.r32(ea + 4)
                        if hi_ is not None and lo_ is not None:
                            val = ("c", lo_)
                    elif o == 32:
                        v = self.img.r32(ea)
                        if v is not None:
                            val = ("c", v)
            elif o == 10 and ppc.rD(w) & 1 == 0:  # cmplwi
                bound = (ppc.crfD(w), ra, ppc.uimm(w))
                continue
            elif o == 31:
                x = ppc.xo10(w)
                if x in (23, 341):  # lwzx / lwax
                    A, B = regs.get(ra), regs.get(rb)
                    if A and A[0] == "c":
                        val = ("tab", A[1])
                    elif B and B[0] == "c":
                        val = ("tab", B[1])
                elif x == 266:  # add
                    A, B = regs.get(ra), regs.get(rb)
                    for t, c in ((A, B), (B, A)):
                        if t and t[0] == "tab" and c and c[0] == "c" and c[1] == t[1]:
                            val = ("rel", t[1])
                elif x == 444 and ppc.rD(w) == ppc.rB(w):  # mr
                    src = regs.get(d)
                    if src:
                        regs[ra] = src
                    else:
                        regs.pop(ra, None)
                    continue
                elif x == 986:  # extsw keeps a table load (GCC relative tables)
                    src = regs.get(d)
                    if src and src[0] == "tab":
                        regs[ra] = src
                    else:
                        regs.pop(ra, None)
                    continue
                elif x == 467 and ppc.spr(w) == 9:  # mtctr
                    ctr = regs.get(d)
                    continue
                elif x in (24, 536, 792, 824, 444, 28, 60, 316, 476, 124, 284, 412, 26, 58, 922, 954, 986):
                    regs.pop(ra, None)  # logical ops write rA
                    continue
            # default: destination register written in rD for most other forms
            if val is not None:
                regs[d if o not in (24, 25, 26, 27, 28, 29) else ra] = val
            else:
                if o in (20, 21, 23, 24, 25, 26, 27, 28, 29, 30):
                    regs.pop(ra, None)
                elif o not in (36, 37, 38, 39, 44, 45, 47, 52, 53, 54, 55, 62, 16, 18, 19, 10, 11, 4):
                    regs.pop(d, None)
        if not ctr or ctr[0] not in ("tab", "rel"):
            return None
        base = ctr[1]
        count = bound[2] + 1 if bound else None
        targets = []
        f_lo, f_hi = self.func_range(s)
        for i in range(count or 2048):
            v = self.img.r32(base + 4 * i)
            if v is None:
                break
            t = v if ctr[0] == "tab" else (base + ppc.sx(v, 32)) & 0xFFFFFFFF
            if not self.in_code(t):
                if count:
                    return None
                break
            if count is None and not (f_lo <= t < f_hi):
                break
            targets.append(t)
        return targets or None

    # ---- per-function walk ---------------------------------------------
    def walk(self, s):
        lo, hi = self.func_range(s)
        seen = set()
        labels = set()
        jts = {}
        indirect = []
        work = [s]
        expanding = False
        while True:
          while work:
            a = work.pop()
            while lo <= a < hi and a not in seen:
                seen.add(a)
                w = self.word(a)
                b = ppc.classify(a, w)
                nxt = a + 4
                if b.kind in ("b", "bc"):
                    t = b.target
                    if b.link:
                        if t != nxt and not expanding:
                            self.add_start(t)
                    elif lo <= t < hi:
                        labels.add(t)
                        work.append(t)
                    elif not expanding:
                        self.add_start(t)
                elif b.kind == "ctr" and not b.link:
                    tg = self.resolve_jump_table(lo, a)
                    if tg:
                        jts[a] = tg
                        for t in tg:
                            if lo <= t < hi:
                                labels.add(t)
                                work.append(t)
                            else:
                                self.add_start(t)
                    else:
                        indirect.append(a)
                if ppc.ends_flow(a, w):
                    break
                a = nxt
          # A computed jump we could not resolve (e.g. memset's unrolled store ladder) may land
          # on any instruction of this function: make every address a label and translate it all.
          if indirect and not expanding:
              expanding = True
              for x in range(lo, hi, 4):
                  labels.add(x)
                  if x not in seen:
                      work.append(x)
              continue
          break
        return dict(start=lo, end=hi, seen=seen, labels=labels, jts=jts, indirect=indirect,
                    computed=expanding)

    def run(self):
        it = 0
        while self.dirty:
            it += 1
            batch = sorted(self.dirty)
            self.dirty = set()
            t0 = time.time()
            for s in batch:
                i = bisect.bisect_left(self.starts, s)
                if i < len(self.starts) and self.starts[i] == s:
                    if s in self.stubs:
                        lo, hi = self.func_range(s)
                        self.results[s] = dict(start=lo, end=hi, seen=set(), labels=set(), jts={}, indirect=[])
                    else:
                        self.results[s] = self.walk(s)
            print("pass %d: walked %d functions, %d starts, %.1fs" % (it, len(batch), len(self.starts), time.time() - t0),
                  flush=True)
        # drop results for starts that no longer exist (never happens: starts only grow)
        return self.results


def ranges_of(seen):
    out = []
    for a in sorted(seen):
        if out and out[-1][1] == a:
            out[-1][1] = a + 4
        else:
            out.append([a, a + 4])
    return out


def main():
    elf, p1, out = sys.argv[1], sys.argv[2], sys.argv[3]
    extra = sys.argv[4] if len(sys.argv) > 4 else None
    img = ppc.Image(elf)
    survey = json.load(open(p1 + "/survey.json"))
    imports = json.load(open(p1 + "/imports.json"))
    code = [(lo, hi) for lo, hi in img.exec_sections() if hi - lo >= 4]
    # opd entries -> function starts
    opd = [int(l, 16) for l in open(p1 + "/opd_functions.txt")]
    stubs = {}
    for li, lib in enumerate(imports):
        for fi, f in enumerate(lib["funcs"]):
            stubs[int(f["stub"], 16)] = dict(lib=lib["name"], nid=f["nid"], index=len(stubs))
    entry_func = int(survey["entry_func"], 16)
    starts = set(a for a in opd if any(lo <= a < hi for lo, hi in code)) | set(stubs) | {entry_func}
    if extra:
        for l in open(extra):
            l = l.split("#")[0].strip()
            if l:
                starts.add(int(l, 16))
    data = analyze_module(img, code, starts, stubs, TOC, entry_func)
    json.dump(data, open(out, "w"))


def analyze_module(img, code, starts, stubs, toc, entry_func):
    print("code ranges:", [(hex(a), hex(b)) for a, b in code])
    print("initial starts:", len(starts))
    an = Analyzer(img, code, starts, stubs, toc)
    res = an.run()
    funcs = []
    n_ins = n_jt = n_ind = 0
    for s in sorted(res):
        r = res[s]
        n_ins += len(r["seen"])
        n_jt += len(r["jts"])
        n_ind += len(r["indirect"])
        f = dict(start=r["start"], end=r["end"], ranges=ranges_of(r["seen"]), labels=sorted(r["labels"]),
                 jts={str(k): v for k, v in r["jts"].items()})
        if r.get("computed"):
            f["computed"] = True
        if s in stubs:
            f["stub"] = stubs[s]
        funcs.append(f)
    print("functions %d (stubs %d), reachable instructions %d, switch tables %d, other indirect bctr %d"
          % (len(funcs), len(stubs), n_ins, n_jt, n_ind))
    return dict(toc=toc, entry=entry_func, functions=funcs)


if __name__ == "__main__":
    main()
