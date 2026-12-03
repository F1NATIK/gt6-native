"""PowerPC (Cell PPU) to C++ translator for GT6 EMAIN.

Reads the image and functions.json from ppu_analyze.py, writes C++ sources:
  out/ppu_fXX.cpp    translated functions (one C++ function per guest function)
  out/ppu_table.cpp  address -> host function table and import stub list

Every guest function becomes `void f_ADDR(PPUContext& c, u8* m)`; branches inside
it are gotos, calls are C++ calls, and every branch that leaves the function is a
[[clang::musttail]] tail call. Runtime helpers live in runtime/ppu_*.h.

usage: ppu_gen.py <elf> <functions.json> <out dir> [functions per file]
"""
import json
import os
import struct
import sys
import time

import ppc

MUST = "[[clang::musttail]] return "
rc = ppc.rc


def h32(v): return "0x%x" % (v & 0xFFFFFFFF)


def c64(v):
    v &= 0xFFFFFFFFFFFFFFFF
    return "0x%xULL" % v


def mask64(mb, me):
    if mb <= me:
        m = 0
        for i in range(mb, me + 1):
            m |= 1 << (63 - i)
        return m
    return ~mask64(me + 1, mb - 1) & 0xFFFFFFFFFFFFFFFF


class Unsupported(Exception):
    pass


class Gen:
    def __init__(self, img, funcs):
        self.img = img
        self.funcs = funcs
        self.starts = set(f["start"] for f in funcs)
        self.refs = set()  # external functions referenced by the file being written
        self.unknown = {}
        self.import_offset = 0
        # setjmp/longjmp: longjmp throws PPULongJmp; functions that call setjmp catch it and
        # resume right after the matching setjmp call (no musttail inside their try block).
        self.setjmp = set()
        self.longjmp = set()
        self.no_must = False
        self.cur_lj = False
        self.sj_sites = {}  # call-site address -> resume index

    # ---- helpers ---------------------------------------------------------
    def R(self, n): return "c.r[%d]" % n

    def ra0(self, n):
        return "0" if n == 0 else "c.r[%d]" % n

    def ea_d(self, w):
        a, d = ppc.rA(w), ppc.simm(w)
        if a == 0:
            return h32(d)
        return "(u32)(c.r[%d]%s)" % (a, ("+%d" % d) if d >= 0 else ("-%d" % -d)) if d else "(u32)c.r[%d]" % a

    def ea_ds(self, w):
        a, d = ppc.rA(w), ppc.ds(w)
        if a == 0:
            return h32(d)
        return "(u32)(c.r[%d]%s)" % (a, ("+%d" % d) if d >= 0 else ("-%d" % -d)) if d else "(u32)c.r[%d]" % a

    def ea_x(self, w):
        a, b = ppc.rA(w), ppc.rB(w)
        if a == 0:
            return "(u32)c.r[%d]" % b
        return "(u32)(c.r[%d]+c.r[%d])" % (a, b)

    def cr0(self, expr):
        return "cr0(c,(s64)(%s));" % expr

    def call(self, t):
        self.refs.add(t)
        return "f_%08x(c,m);" % t

    def tail(self, t):
        if t not in self.starts:
            return "ppu_bad_branch(c,m,%s);return;" % h32(t)
        self.refs.add(t)
        if self.no_must:
            return "{f_%08x(c,m);return;}" % t
        return MUST + "f_%08x(c,m);" % t

    def tail_indirect(self):
        if self.no_must:
            return "{ppu_lookup((u32)c.ctr)(c,m);return;}"
        return MUST + "ppu_lookup((u32)c.ctr)(c,m);"

    def cond(self, b, bi_, allow_ctr=True):
        pre, parts = "", []
        if not (b & 4) and allow_ctr:
            pre = "--c.ctr;"
            parts.append("c.ctr==0" if (b & 2) else "c.ctr!=0")
        if not (b & 16):
            parts.append(("c.cr[%d]" if (b & 8) else "!c.cr[%d]") % bi_)
        return pre, ("&&".join(parts) if parts else "1")

    # ---- branches --------------------------------------------------------
    def branch(self, a, w, f):
        b = ppc.classify(a, w)
        nxt = a + 4
        lo, hi = f["start"], f["end"]
        if b.kind in ("b", "bc"):
            t = b.target
            pre, cnd = ("", "1") if b.kind == "b" else self.cond(ppc.bo(w), ppc.bi(w))
            if b.link and t in self.setjmp and a in self.sj_sites:
                k = self.sj_sites[a]
                body = "c.lr=%s;sjb[%d]=((u32)c.r[3]+15)&~15u;%s" % (h32(nxt), k, self.call(t))
            elif b.link:
                body = ("c.lr=%s;" % h32(nxt)) + ("" if t == nxt else self.call(t) if t in self.starts else
                                                   "ppu_bad_branch(c,m,%s);" % h32(t))
            elif lo <= t < hi:
                body = "goto L_%08x;" % t
            else:
                body = self.tail(t)
            if cnd == "1":
                return pre + body
            return pre + "if(%s){%s}" % (cnd, body)
        if b.kind == "lr":
            pre, cnd = self.cond(ppc.bo(w), ppc.bi(w))
            if b.link:
                body = "{u32 t=(u32)c.lr;c.lr=%s;ppu_call(c,m,t);}" % h32(nxt)
            elif self.cur_lj:
                body = "ppu_longjmp_throw(ljbuf);"
            else:
                body = "return;"
            return pre + (body if cnd == "1" else "if(%s){%s}" % (cnd, body))
        if b.kind == "ctr":
            pre, cnd = self.cond(ppc.bo(w), ppc.bi(w), allow_ctr=False)
            if b.link:
                body = "c.lr=%s;ppu_call(c,m,(u32)c.ctr);" % h32(nxt)
            else:
                jt = f["jts"].get(str(a))
                if jt:
                    cases = []
                    for t in sorted(set(jt)):
                        if lo <= t < hi:
                            cases.append("case %s:goto L_%08x;" % (h32(t), t))
                        else:
                            cases.append("case %s:%s" % (h32(t), self.tail(t)))
                    body = "switch((u32)c.ctr){%sdefault:ppu_bad_jump(c,m,%s,(u32)c.ctr);return;}" % (
                        "".join(cases), h32(a))
                elif f.get("computed"):
                    cases = "".join("case %s:goto L_%08x;" % (h32(t), t) for t in f["labels"])
                    body = "switch((u32)c.ctr){%sdefault:%s}" % (cases, self.tail_indirect())
                else:
                    body = self.tail_indirect()
            return pre + (body if cnd == "1" else "if(%s){%s}" % (cnd, body))
        raise Unsupported

    # ---- integer / load-store -------------------------------------------
    def op(self, a, w):
        o = ppc.opcd(w)
        d, A, B = ppc.rD(w), ppc.rA(w), ppc.rB(w)
        R = self.R
        if o == 14:
            return "%s=%s;" % (R(d), c64(ppc.simm(w)) if A == 0 else "%s+%s" % (R(A), c64(ppc.simm(w))))
        if o == 15:
            v = ppc.simm(w) << 16
            return "%s=%s;" % (R(d), c64(v) if A == 0 else "%s+%s" % (R(A), c64(v)))
        if o == 12 or o == 13:  # addic(.)
            s = "{u64 x=%s;u64 r=x+%s;c.ca=r<x;%s=r;%s}" % (R(A), c64(ppc.simm(w)), R(d),
                                                            self.cr0(R(d)) if o == 13 else "")
            return s
        if o == 8:  # subfic
            return "{u128 t=(u128)(u64)~%s+(u128)%s+1;%s=(u64)t;c.ca=(u8)(t>>64);}" % (R(A), c64(ppc.simm(w)), R(d))
        if o == 7:
            return "%s=(u64)((s64)%s*%d);" % (R(d), R(A), ppc.simm(w))
        if o == 11:
            L = d & 1
            t = "s64" if L else "s32"
            return "cmps(c,%d,(s64)(%s)%s,(s64)%d);" % (ppc.crfD(w), t, R(A), ppc.simm(w))
        if o == 10:
            L = d & 1
            t = "u64" if L else "u32"
            return "cmpu(c,%d,(u64)(%s)%s,(u64)%d);" % (ppc.crfD(w), t, R(A), ppc.uimm(w))
        if o in (24, 25, 26, 27, 28, 29):
            imm = ppc.uimm(w) << (16 if o & 1 else 0)
            opx = {24: "|", 25: "|", 26: "^", 27: "^", 28: "&", 29: "&"}[o]
            s = "%s=%s%s%s;" % (R(A), R(d), opx, c64(imm))
            if o in (28, 29):
                s += self.cr0(R(A))
            return s
        if o in (20, 21, 23):
            sh, mb, me = B, ppc.rC(w), (w >> 1) & 31
            msk = mask64(mb + 32, me + 32)
            rot = ("rotl32x(%s,%d)" % (R(d), sh)) if o != 23 else ("rotl32x(%s,(u32)%s&31)" % (R(d), R(B)))
            if o == 20:
                s = "%s=(%s&%s)|(%s&%s);" % (R(A), rot, c64(msk), R(A), c64(~msk))
            else:
                s = "%s=%s&%s;" % (R(A), rot, c64(msk))
            if rc(w):
                s += self.cr0(R(A))
            return s
        if o == 30:
            sh, mb = ppc.md_sh(w), ppc.md_mb(w)
            x3 = (w >> 2) & 7
            x4 = (w >> 1) & 15
            if x3 == 0:
                s = "%s=rotl64(%s,%d)&%s;" % (R(A), R(d), sh, c64(mask64(mb, 63)))
            elif x3 == 1:
                s = "%s=rotl64(%s,%d)&%s;" % (R(A), R(d), sh, c64(mask64(0, mb)))
            elif x3 == 2:
                s = "%s=rotl64(%s,%d)&%s;" % (R(A), R(d), sh, c64(mask64(mb, 63 - sh)))
            elif x3 == 3:
                msk = mask64(mb, 63 - sh)
                s = "%s=(rotl64(%s,%d)&%s)|(%s&%s);" % (R(A), R(d), sh, c64(msk), R(A), c64(~msk))
            elif x4 == 8:
                s = "%s=rotl64(%s,(u32)%s&63)&%s;" % (R(A), R(d), R(B), c64(mask64(mb, 63)))
            elif x4 == 9:
                s = "%s=rotl64(%s,(u32)%s&63)&%s;" % (R(A), R(d), R(B), c64(mask64(0, mb)))
            else:
                raise Unsupported
            if rc(w):
                s += self.cr0(R(A))
            return s
        # D-form loads/stores
        ld = {32: ("ld32", ""), 34: ("ld8", ""), 40: ("ld16", ""), 42: ("ld16", "(u64)(s64)(s16)")}
        ldu = {33: "ld32", 35: "ld8", 41: "ld16", 43: "ld16"}
        st = {36: ("st32", "(u32)"), 38: ("st8", "(u8)"), 44: ("st16", "(u16)")}
        stu = {37: ("st32", "(u32)"), 39: ("st8", "(u8)"), 45: ("st16", "(u16)")}
        if o in ld:
            fn, cast = ld[o]
            return "%s=%s%s(m,%s);" % (R(d), cast, fn, self.ea_d(w))
        if o in ldu:
            cast = "(u64)(s64)(s16)" if o == 43 else ""
            return "{u32 e=%s;%s=%s%s(m,e);%s=e;}" % (self.ea_d(w), R(d), cast, ldu[o], R(A))
        if o in st:
            fn, cast = st[o]
            return "%s(m,%s,%s%s);" % (fn, self.ea_d(w), cast, R(d))
        if o in stu:
            fn, cast = stu[o]
            return "{u32 e=%s;%s(m,e,%s%s);%s=e;}" % (self.ea_d(w), fn, cast, R(d), R(A))
        if o == 46:
            return "{u32 e=%s;for(int i=%d;i<32;i++,e+=4)c.r[i]=ld32(m,e);}" % (self.ea_d(w), d)
        if o == 47:
            return "{u32 e=%s;for(int i=%d;i<32;i++,e+=4)st32(m,e,(u32)c.r[i]);}" % (self.ea_d(w), d)
        if o == 58:
            x = w & 3
            if x == 0:
                return "%s=ld64(m,%s);" % (R(d), self.ea_ds(w))
            if x == 1:
                return "{u32 e=%s;%s=ld64(m,e);%s=e;}" % (self.ea_ds(w), R(d), R(A))
            if x == 2:
                return "%s=(u64)(s64)(s32)ld32(m,%s);" % (R(d), self.ea_ds(w))
            raise Unsupported
        if o == 62:
            x = w & 3
            if x == 0:
                return "st64(m,%s,%s);" % (self.ea_ds(w), R(d))
            if x == 1:
                return "{u32 e=%s;st64(m,e,%s);%s=e;}" % (self.ea_ds(w), R(d), R(A))
            raise Unsupported
        # FP loads/stores
        if o in (48, 49, 50, 51, 52, 53, 54, 55):
            upd = o & 1
            ea = self.ea_d(w)
            if o in (48, 49):
                acc = "c.f[%d].d=(f64)ldf32(m,e);" % d
            elif o in (50, 51):
                acc = "c.f[%d].u=ld64(m,e);" % d
            elif o in (52, 53):
                acc = "stf32(m,e,(f32)c.f[%d].d);" % d
            else:
                acc = "st64(m,e,c.f[%d].u);" % d
            return "{u32 e=%s;%s%s}" % (ea, acc, ("c.r[%d]=e;" % A) if upd else "")
        if o == 17:
            return "ppu_syscall(c,m);"
        if o in (2, 3):  # tdi / twi
            return self.trap(a, d, R(A), c64(ppc.simm(w)), o == 2)
        if o == 31:
            return self.op31(a, w)
        if o == 19:
            return self.op19(a, w)
        if o == 59:
            return self.op59(a, w)
        if o == 63:
            return self.op63(a, w)
        if o == 4:
            return self.op4(a, w)
        raise Unsupported

    def trap(self, a, to, x, y, is64):
        if to == 31:
            return "ppu_trap(c,m,%s);" % h32(a)
        t = "s64" if is64 else "s32"
        u = "u64" if is64 else "u32"
        conds = []
        if to & 16: conds.append("(%s)%s<(%s)%s" % (t, x, t, y))
        if to & 8: conds.append("(%s)%s>(%s)%s" % (t, x, t, y))
        if to & 4: conds.append("(%s)%s==(%s)%s" % (t, x, t, y))
        if to & 2: conds.append("(%s)%s<(%s)%s" % (u, x, u, y))
        if to & 1: conds.append("(%s)%s>(%s)%s" % (u, x, u, y))
        if not conds:
            return ""
        return "if(%s)ppu_trap(c,m,%s);" % ("||".join(conds), h32(a))

    def op19(self, a, w):
        x = ppc.xo10(w)
        d, A, B = ppc.rD(w), ppc.rA(w), ppc.rB(w)
        if x == 0:
            fd, fs = ppc.crfD(w), ppc.crfS(w)
            return "memmove(&c.cr[%d],&c.cr[%d],4);" % (fd * 4, fs * 4)
        ops = {257: "c.cr[%d]&c.cr[%d]", 449: "c.cr[%d]|c.cr[%d]", 193: "c.cr[%d]^c.cr[%d]",
               225: "!(c.cr[%d]&c.cr[%d])", 33: "!(c.cr[%d]|c.cr[%d])", 289: "!(c.cr[%d]^c.cr[%d])",
               129: "c.cr[%d]&!c.cr[%d]", 417: "c.cr[%d]|!c.cr[%d]"}
        if x in ops:
            return "c.cr[%d]=(u8)(%s);" % (d, ops[x] % (A, B))
        if x in (150,):
            return "ppu_fence();"
        raise Unsupported

    def op31(self, a, w):
        x = ppc.xo10(w)
        x9 = x & 0x1FF
        d, A, B = ppc.rD(w), ppc.rA(w), ppc.rB(w)
        R = self.R
        rcs = lambda reg: self.cr0(reg) if rc(w) else ""
        if x in (0, 32):
            L = d & 1
            fn = "cmps" if x == 0 else "cmpu"
            t = ("s64" if L else "s32") if x == 0 else ("u64" if L else "u32")
            ct = "s64" if x == 0 else "u64"
            return "%s(c,%d,(%s)(%s)%s,(%s)(%s)%s);" % (fn, ppc.crfD(w), ct, t, R(A), ct, t, R(B))
        if x in (4, 68):
            return self.trap(a, d, R(A), R(B), x == 68)
        arith = {266, 40, 104, 8, 10, 136, 138, 200, 202, 232, 234, 233, 235, 9, 11, 73, 75, 457, 459, 489, 491}
        if x9 in arith and (x == x9 or (x == x9 + 512 and x9 not in (9, 11, 73, 75))):
            ra, rb = R(A), R(B)
            e = {
                266: "%s=%s+%s;" % (R(d), ra, rb),
                40: "%s=%s-%s;" % (R(d), rb, ra),
                104: "%s=(u64)-(s64)%s;" % (R(d), ra),
                8: "{u128 t=(u128)(u64)~%s+(u128)%s+1;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, rb, R(d)),
                10: "{u128 t=(u128)%s+(u128)%s;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, rb, R(d)),
                136: "{u128 t=(u128)(u64)~%s+(u128)%s+c.ca;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, rb, R(d)),
                138: "{u128 t=(u128)%s+(u128)%s+c.ca;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, rb, R(d)),
                200: "{u128 t=(u128)(u64)~%s+c.ca;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, R(d)),
                202: "{u128 t=(u128)%s+c.ca;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, R(d)),
                232: "{u128 t=(u128)(u64)~%s+c.ca+(u128)~0ULL;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, R(d)),
                234: "{u128 t=(u128)%s+c.ca+(u128)~0ULL;%s=(u64)t;c.ca=(u8)(t>>64);}" % (ra, R(d)),
                233: "%s=(u64)((s64)%s*(s64)%s);" % (R(d), ra, rb),
                235: "%s=(u64)((s64)(s32)%s*(s64)(s32)%s);" % (R(d), ra, rb),
                9: "%s=(u64)(((u128)%s*(u128)%s)>>64);" % (R(d), ra, rb),
                11: "%s=(u64)(((u64)(u32)%s*(u64)(u32)%s)>>32);" % (R(d), ra, rb),
                73: "%s=(u64)(((s128)(s64)%s*(s128)(s64)%s)>>64);" % (R(d), ra, rb),
                75: "%s=(u64)(((s64)(s32)%s*(s64)(s32)%s)>>32);" % (R(d), ra, rb),
                457: "%s=divdu(%s,%s);" % (R(d), ra, rb),
                459: "%s=divwu(%s,%s);" % (R(d), ra, rb),
                489: "%s=divd(%s,%s);" % (R(d), ra, rb),
                491: "%s=divw(%s,%s);" % (R(d), ra, rb),
            }[x9]
            return e + rcs(R(d))
        logic = {28: "%s&%s", 60: "%s&~%s", 124: "~(%s|%s)", 284: "~(%s^%s)", 316: "%s^%s", 412: "%s|~%s",
                 444: "%s|%s", 476: "~(%s&%s)"}
        if x in logic:
            return "%s=%s;%s" % (R(A), logic[x] % (R(d), R(B)), rcs(R(A)))
        if x == 922:
            return "%s=(u64)(s64)(s16)%s;%s" % (R(A), R(d), rcs(R(A)))
        if x == 954:
            return "%s=(u64)(s64)(s8)%s;%s" % (R(A), R(d), rcs(R(A)))
        if x == 986:
            return "%s=(u64)(s64)(s32)%s;%s" % (R(A), R(d), rcs(R(A)))
        if x == 26:
            return "%s=cntlz32((u32)%s);%s" % (R(A), R(d), rcs(R(A)))
        if x == 58:
            return "%s=cntlz64(%s);%s" % (R(A), R(d), rcs(R(A)))
        if x == 24:
            return "{u32 n=(u32)%s&63;%s=n&32?0:(u64)(u32)((u32)%s<<n);}%s" % (R(B), R(A), R(d), rcs(R(A)))
        if x == 536:
            return "{u32 n=(u32)%s&63;%s=n&32?0:(u64)((u32)%s>>n);}%s" % (R(B), R(A), R(d), rcs(R(A)))
        if x == 27:
            return "{u32 n=(u32)%s&127;%s=n&64?0:%s<<n;}%s" % (R(B), R(A), R(d), rcs(R(A)))
        if x == 539:
            return "{u32 n=(u32)%s&127;%s=n&64?0:%s>>n;}%s" % (R(B), R(A), R(d), rcs(R(A)))
        if x == 792:
            return "%s=sraw(c,%s,(u32)%s&63);%s" % (R(A), R(d), R(B), rcs(R(A)))
        if x == 824:
            return "%s=sraw(c,%s,%d);%s" % (R(A), R(d), B, rcs(R(A)))
        if x == 794:
            return "%s=srad(c,%s,(u32)%s&127);%s" % (R(A), R(d), R(B), rcs(R(A)))
        if x in (826, 827):
            sh = B | ((w >> 1) & 1) << 5
            return "%s=srad(c,%s,%d);%s" % (R(A), R(d), sh, rcs(R(A)))
        # loads / stores indexed
        ea = self.ea_x(w)
        eau = "(u32)(c.r[%d]+c.r[%d])" % (A, B)
        lx = {23: ("ld32", ""), 21: ("ld64", ""), 87: ("ld8", ""), 279: ("ld16", ""),
              343: ("ld16", "(u64)(s64)(s16)"), 341: ("ld32", "(u64)(s64)(s32)"),
              534: ("ld32r", ""), 532: ("ld64r", ""), 790: ("ld16r", "")}
        lux = {55: ("ld32", ""), 53: ("ld64", ""), 119: ("ld8", ""), 311: ("ld16", ""),
               375: ("ld16", "(u64)(s64)(s16)"), 373: ("ld32", "(u64)(s64)(s32)")}
        sx_ = {151: ("st32", "(u32)"), 149: ("st64", ""), 215: ("st8", "(u8)"), 407: ("st16", "(u16)"),
               662: ("st32r", "(u32)"), 660: ("st64r", ""), 918: ("st16r", "(u16)")}
        sux = {183: ("st32", "(u32)"), 181: ("st64", ""), 247: ("st8", "(u8)"), 439: ("st16", "(u16)")}
        if x in lx:
            fn, cast = lx[x]
            return "%s=%s%s(m,%s);" % (R(d), cast, fn, ea)
        if x in lux:
            fn, cast = lux[x]
            return "{u32 e=%s;%s=%s%s(m,e);%s=e;}" % (eau, R(d), cast, fn, R(A))
        if x in sx_:
            fn, cast = sx_[x]
            return "%s(m,%s,%s%s);" % (fn, ea, cast, R(d))
        if x in sux:
            fn, cast = sux[x]
            return "{u32 e=%s;%s(m,e,%s%s);%s=e;}" % (eau, fn, cast, R(d), R(A))
        if x == 20:
            return "%s=ppu_lwarx(c,m,%s);" % (R(d), ea)
        if x == 84:
            return "%s=ppu_ldarx(c,m,%s);" % (R(d), ea)
        if x == 150:
            return "ppu_stwcx(c,m,%s,(u32)%s);" % (ea, R(d))
        if x == 214:
            return "ppu_stdcx(c,m,%s,%s);" % (ea, R(d))
        if x == 1014:
            return "ppu_dcbz(m,%s);" % ea
        if x in (54, 86, 246, 278, 470, 982, 342, 374, 822):
            return ""
        if x in (598, 854):
            return "ppu_fence();"
        if x == 19:
            return "%s=mfcr(c);" % R(d)
        if x == 144:
            crm = (w >> 12) & 0xFF
            return "mtcrf(c,%d,(u32)%s);" % (crm, R(d))
        if x == 339:
            s = ppc.spr(w)
            if s == 8: return "%s=c.lr;" % R(d)
            if s == 9: return "%s=c.ctr;" % R(d)
            if s == 1: return "%s=mfxer(c);" % R(d)
            if s == 256: return "%s=c.vrsave;" % R(d)
            if s in (268, 269): return "%s=ppu_mftb()%s;" % (R(d), ">>32" if s == 269 else "")
            return "%s=ppu_mfspr(c,%d);" % (R(d), s)
        if x == 467:
            s = ppc.spr(w)
            if s == 8: return "c.lr=%s;" % R(d)
            if s == 9: return "c.ctr=%s;" % R(d)
            if s == 1: return "mtxer(c,%s);" % R(d)
            if s == 256: return "c.vrsave=(u32)%s;" % R(d)
            return "ppu_mtspr(c,%d,%s);" % (s, R(d))
        if x == 371:
            tbr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
            return "%s=ppu_mftb()%s;" % (R(d), ">>32" if tbr == 269 else "")
        # FP indexed
        if x in (535, 567, 599, 631, 663, 695, 727, 759):
            upd = x in (567, 631, 695, 759)
            e = eau if upd else ea
            acc = {535: "c.f[%d].d=(f64)ldf32(m,e);", 567: "c.f[%d].d=(f64)ldf32(m,e);",
                   599: "c.f[%d].u=ld64(m,e);", 631: "c.f[%d].u=ld64(m,e);",
                   663: "stf32(m,e,(f32)c.f[%d].d);", 695: "stf32(m,e,(f32)c.f[%d].d);",
                   727: "st64(m,e,c.f[%d].u);", 759: "st64(m,e,c.f[%d].u);"}[x] % d
            return "{u32 e=%s;%s%s}" % (e, acc, ("c.r[%d]=e;" % A) if upd else "")
        if x == 983:
            return "st32(m,%s,(u32)c.f[%d].u);" % (ea, d)
        # string ops
        if x == 597:
            return "ppu_lswi(c,m,%s,%d,%d);" % ("0" if A == 0 else "(u32)c.r[%d]" % A, d, B or 32)
        if x == 725:
            return "ppu_stswi(c,m,%s,%d,%d);" % ("0" if A == 0 else "(u32)c.r[%d]" % A, d, B or 32)
        if x == 533:
            return "ppu_lswx(c,m,%s,%d);" % (ea, d)
        if x == 661:
            return "ppu_stswx(c,m,%s,%d);" % (ea, d)
        # VMX memory
        vl = {103: "vld", 359: "vld", 7: "vld", 39: "vld", 71: "vld", 519: "vldl", 775: "vldl", 551: "vldr",
              807: "vldr"}
        if x in vl:
            return "c.v[%d]=%s(m,%s);" % (d, vl[x], ea)
        vs = {231: "vst", 487: "vst", 135: "vsteb", 167: "vsteh", 199: "vstew", 647: "vstl", 903: "vstl",
              679: "vstr", 935: "vstr"}
        if x in vs:
            return "%s(m,%s,c.v[%d]);" % (vs[x], ea, d)
        if x == 6:
            return "c.v[%d]=v_lvsl(%s);" % (d, ea)
        if x == 38:
            return "c.v[%d]=v_lvsr(%s);" % (d, ea)
        raise Unsupported

    # ---- floating point --------------------------------------------------
    def op59(self, a, w):
        x5 = (w >> 1) & 31
        d, A, B, C = ppc.rD(w), ppc.rA(w), ppc.rB(w), ppc.rC(w)
        fa, fb, fc = "c.f[%d].d" % A, "c.f[%d].d" % B, "c.f[%d].d" % C
        e = {18: "%s/%s" % (fa, fb), 20: "%s-%s" % (fa, fb), 21: "%s+%s" % (fa, fb), 22: "sqrt(%s)" % fb,
             24: "1.0/%s" % fb, 25: "%s*%s" % (fa, fc), 28: "fma(%s,%s,-%s)" % (fa, fc, fb),
             29: "fma(%s,%s,%s)" % (fa, fc, fb), 30: "-fma(%s,%s,-%s)" % (fa, fc, fb),
             31: "-fma(%s,%s,%s)" % (fa, fc, fb)}.get(x5)
        if e is None:
            raise Unsupported
        return "c.f[%d].d=(f64)(f32)(%s);%s" % (d, e, "cr1(c);" if rc(w) else "")

    def op63(self, a, w):
        x5 = (w >> 1) & 31
        x = ppc.xo10(w)
        d, A, B, C = ppc.rD(w), ppc.rA(w), ppc.rB(w), ppc.rC(w)
        fa, fb, fc = "c.f[%d].d" % A, "c.f[%d].d" % B, "c.f[%d].d" % C
        tail = "cr1(c);" if rc(w) else ""
        a_form = {18: "%s/%s" % (fa, fb), 20: "%s-%s" % (fa, fb), 21: "%s+%s" % (fa, fb), 22: "sqrt(%s)" % fb,
                  23: "(%s>=0.0)?%s:%s" % (fa, fc, fb), 25: "%s*%s" % (fa, fc), 26: "1.0/sqrt(%s)" % fb,
                  28: "fma(%s,%s,-%s)" % (fa, fc, fb), 29: "fma(%s,%s,%s)" % (fa, fc, fb),
                  30: "-fma(%s,%s,-%s)" % (fa, fc, fb), 31: "-fma(%s,%s,%s)" % (fa, fc, fb)}
        if x5 in a_form:
            return "c.f[%d].d=%s;%s" % (d, a_form[x5], tail)
        if x in (0, 32):
            return "fcmp(c,%d,%s,%s);" % (ppc.crfD(w), fa, fb)
        if x == 12:
            return "c.f[%d].d=(f64)(f32)%s;%s" % (d, fb, tail)
        if x == 14:
            return "c.f[%d].u=(u64)(u32)fctiw(%s);%s" % (d, fb, tail)
        if x == 15:
            return "c.f[%d].u=(u64)(u32)fctiwz(%s);%s" % (d, fb, tail)
        if x == 814:
            return "c.f[%d].u=(u64)fctid(%s);%s" % (d, fb, tail)
        if x == 815:
            return "c.f[%d].u=(u64)fctidz(%s);%s" % (d, fb, tail)
        if x == 846:
            return "c.f[%d].d=(f64)(s64)c.f[%d].u;%s" % (d, B, tail)
        if x == 40:
            return "c.f[%d].u=c.f[%d].u^0x8000000000000000ULL;%s" % (d, B, tail)
        if x == 72:
            return "c.f[%d].u=c.f[%d].u;%s" % (d, B, tail)
        if x == 136:
            return "c.f[%d].u=c.f[%d].u|0x8000000000000000ULL;%s" % (d, B, tail)
        if x == 264:
            return "c.f[%d].u=c.f[%d].u&0x7fffffffffffffffULL;%s" % (d, B, tail)
        if x == 583:
            return "c.f[%d].u=(u64)c.fpscr;%s" % (d, tail)
        if x == 711:
            fm = (w >> 17) & 0xFF
            return "mtfsf(c,%d,(u32)c.f[%d].u);%s" % (fm, B, tail)
        if x == 134:
            return "mtfsfi(c,%d,%d);%s" % (ppc.crfD(w), (w >> 12) & 15, tail)
        if x == 38:
            return "c.fpscr|=(1u<<(31-%d));%s" % (d, tail)
        if x == 70:
            return "c.fpscr&=~(1u<<(31-%d));%s" % (d, tail)
        if x == 64:
            return "mcrfs(c,%d,%d);" % (ppc.crfD(w), ppc.crfS(w))
        raise Unsupported

    # ---- VMX -------------------------------------------------------------
    VA = {32: "vmhaddshs", 33: "vmhraddshs", 34: "vmladduhm", 36: "vmsumubm", 37: "vmsummbm", 38: "vmsumuhm",
          39: "vmsumuhs", 40: "vmsumshm", 41: "vmsumshs", 42: "vsel", 43: "vperm", 46: "vmaddfp",
          47: "vnmsubfp"}
    VC = {6: "vcmpequb", 70: "vcmpequh", 134: "vcmpequw", 198: "vcmpeqfp", 454: "vcmpgefp", 518: "vcmpgtub",
          582: "vcmpgtuh", 646: "vcmpgtuw", 710: "vcmpgtfp", 774: "vcmpgtsb", 838: "vcmpgtsh", 902: "vcmpgtsw",
          966: "vcmpbfp"}
    VX2 = {0: "vaddubm", 2: "vmaxub", 4: "vrlb", 8: "vmuloub", 10: "vaddfp", 12: "vmrghb", 14: "vpkuhum",
           64: "vadduhm", 66: "vmaxuh", 68: "vrlh", 72: "vmulouh", 74: "vsubfp", 76: "vmrghh", 78: "vpkuwum",
           128: "vadduwm", 130: "vmaxuw", 132: "vrlw", 140: "vmrghw", 142: "vpkuhus", 206: "vpkuwus",
           258: "vmaxsb", 260: "vslb", 264: "vmulosb", 268: "vmrglb", 270: "vpkshus", 322: "vmaxsh", 324: "vslh",
           328: "vmulosh", 332: "vmrglh", 334: "vpkswus", 384: "vaddcuw", 386: "vmaxsw", 388: "vslw",
           396: "vmrglw", 398: "vpkshss", 452: "vsl", 462: "vpkswss", 512: "vaddubs", 514: "vminub",
           516: "vsrb", 520: "vmuleub", 576: "vadduhs", 578: "vminuh", 580: "vsrh", 584: "vmuleuh",
           640: "vadduws", 642: "vminuw", 644: "vsrw", 708: "vsr", 768: "vaddsbs", 770: "vminsb", 772: "vsrab",
           776: "vmulesb", 782: "vpkpx", 832: "vaddshs", 834: "vminsh", 836: "vsrah", 840: "vmulesh",
           896: "vaddsws", 898: "vminsw", 900: "vsraw", 1024: "vsububm", 1026: "vavgub", 1028: "vand",
           1034: "vmaxfp", 1036: "vslo", 1088: "vsubuhm", 1090: "vavguh", 1092: "vandc", 1098: "vminfp",
           1100: "vsro", 1152: "vsubuwm", 1154: "vavguw", 1156: "vor", 1220: "vxor", 1282: "vavgsb",
           1284: "vnor", 1346: "vavgsh", 1408: "vsubcuw", 1410: "vavgsw", 1536: "vsububs", 1544: "vsum4ubs",
           1600: "vsubuhs", 1608: "vsum4shs", 1664: "vsubuws", 1672: "vsum2sws", 1792: "vsubsbs",
           1800: "vsum4sbs", 1856: "vsubshs", 1920: "vsubsws", 1928: "vsumsws"}
    VX1 = {266: "vrefp", 330: "vrsqrtefp", 394: "vexptefp", 458: "vlogefp", 522: "vrfin", 586: "vrfiz",
           650: "vrfip", 714: "vrfim", 526: "vupkhsb", 590: "vupkhsh", 654: "vupklsb", 718: "vupklsh",
           846: "vupkhpx", 974: "vupklpx"}
    VXU = {524: "vspltb", 588: "vsplth", 652: "vspltw", 778: "vcfux", 842: "vcfsx", 906: "vctuxs",
           970: "vctsxs"}
    VXS = {780: "vspltisb", 844: "vspltish", 908: "vspltisw"}
    SAT = {"vmhaddshs", "vmhraddshs", "vmsumuhs", "vmsumshs", "vpkuhus", "vpkuwus", "vpkshus", "vpkswus",
           "vpkshss", "vpkswss", "vaddubs", "vadduhs", "vadduws", "vaddsbs", "vaddshs", "vaddsws", "vsububs",
           "vsubuhs", "vsubuws", "vsubsbs", "vsubshs", "vsubsws", "vsum4ubs", "vsum4shs", "vsum2sws",
           "vsum4sbs", "vsumsws", "vctuxs", "vctsxs"}

    def op4(self, a, w):
        d, A, B, C = ppc.rD(w), ppc.rA(w), ppc.rB(w), ppc.rC(w)
        x6 = w & 0x3F
        V = lambda n: "c.v[%d]" % n
        if x6 >= 32:
            if x6 == 44:
                return "c.v[%d]=v_vsldoi(%s,%s,%d);" % (d, V(A), V(B), (w >> 6) & 15)
            nm = self.VA.get(x6)
            if not nm:
                raise Unsupported
            sat = "c.vscr_sat," if nm in self.SAT else ""
            if nm in ("vmaddfp",):
                return "c.v[%d]=v_vmaddfp(%s,%s,%s);" % (d, V(A), V(C), V(B))
            if nm in ("vnmsubfp",):
                return "c.v[%d]=v_vnmsubfp(%s,%s,%s);" % (d, V(A), V(C), V(B))
            return "c.v[%d]=v_%s(%s%s,%s,%s);" % (d, nm, sat, V(A), V(B), V(C))
        x10 = w & 0x3FF
        if x10 in self.VC:
            nm = self.VC[x10]
            s = "c.v[%d]=v_%s(%s,%s);" % (d, nm, V(A), V(B))
            if (w >> 10) & 1:
                s += "vcr6(c,c.v[%d]%s);" % (d, ",true" if nm == "vcmpbfp" else "")
            return s
        x11 = w & 0x7FF
        if x11 in self.VX2:
            nm = self.VX2[x11]
            sat = "c.vscr_sat," if nm in self.SAT else ""
            return "c.v[%d]=v_%s(%s%s,%s);" % (d, nm, sat, V(A), V(B))
        if x11 in self.VX1:
            return "c.v[%d]=v_%s(%s);" % (d, self.VX1[x11], V(B))
        if x11 in self.VXU:
            nm = self.VXU[x11]
            sat = "c.vscr_sat," if nm in self.SAT else ""
            return "c.v[%d]=v_%s(%s%s,%d);" % (d, nm, sat, V(B), A)
        if x11 in self.VXS:
            return "c.v[%d]=v_%s(%d);" % (d, self.VXS[x11], ppc.sx(A, 5))
        if x11 == 1540:
            return "c.v[%d]=v_mfvscr(c);" % d
        if x11 == 1604:
            return "v_mtvscr(c,%s);" % V(B)
        raise Unsupported

    # ---- function body ---------------------------------------------------
    def function(self, f):
        s = f["start"]
        out = ["void f_%08x(PPUContext&c,u8*m){PPU_ENTER(c,0x%x);" % (s, s)]
        if "stub" in f:
            # import stubs save the caller's TOC at 40(r1) (callers reload it after the call)
            out.append("st64(m,(u32)(c.r[1]+40),c.r[2]);hle_call(c,m,%d);}" % (f["stub"]["index"] + self.import_offset))
            return "".join(out)
        labels = set(f["labels"])
        end = f["end"]
        # setjmp call sites in this function (resume points after each call)
        self.sj_sites = {}
        for lo, hi in f["ranges"]:
            for a in range(lo, hi, 4):
                b = ppc.classify(a, self.img.r32(a))
                if b.kind == "b" and b.link and b.target in self.setjmp:
                    self.sj_sites[a] = len(self.sj_sites) + 1
                    labels.add(a + 4)
        self.no_must = bool(self.sj_sites)
        self.cur_lj = s in self.longjmp
        if self.cur_lj:
            out.append("u32 ljbuf=((u32)c.r[3]+15)&~15u;")
        if self.sj_sites:
            n = len(self.sj_sites)
            resume = "".join("case %d:goto L_%08x;" % (k, a + 4) for a, k in self.sj_sites.items())
            out.append("u32 sjb[%d]={0};int sjr=0;for(;;){try{switch(sjr){%sdefault:break;}" % (n + 1, resume))
        for lo, hi in f["ranges"]:
            for a in range(lo, hi, 4):
                w = self.img.r32(a)
                if a in labels:
                    out.append("L_%08x:;" % a)
                b = ppc.classify(a, w)
                try:
                    if b.kind:
                        code = self.branch(a, w, f)
                    else:
                        code = self.op(a, w)
                except Unsupported:
                    self.unknown[ppc.opcd(w), ppc.xo10(w)] = self.unknown.get((ppc.opcd(w), ppc.xo10(w)), 0) + 1
                    code = "ppu_illegal(c,m,%s,%s);return;" % (h32(a), h32(w))
                out.append(code)
                if a + 4 == end and not ppc.ends_flow(a, w):
                    out.append(self.tail(end))
            # a range that stops before `end` always ends in a flow-ending instruction
        if self.sj_sites:
            n = len(self.sj_sites)
            out.append("return;}catch(const PPULongJmp&e){sjr=0;for(int k=1;k<=%d;k++)if(sjb[k]==e.buf)sjr=k;"
                       "if(!sjr)throw;}}" % n)
        out.append("}")
        self.no_must = False
        self.cur_lj = False
        return "\n".join(out)


def write_if_changed(path, src):
    old = open(path).read() if os.path.exists(path) else None
    if old != src:
        open(path, "w").write(src)


def generate(img, data, out_dir, per_file=1500, sym="ppu", import_offset=0, extra_table="", setjmp=(), longjmp=()):
    """Translate every function in `data` (from ppu_analyze) and write the address table.

    `sym` names the tables (g_<sym>_funcs, ...); `import_offset` is added to stub indices so
    several modules can share the runtime's import slot space."""
    funcs = data["functions"]
    os.makedirs(out_dir, exist_ok=True)
    g = Gen(img, funcs)
    g.import_offset = import_offset
    g.setjmp = set(setjmp)
    g.longjmp = set(longjmp)
    t0 = time.time()
    nfiles = 0
    total = 0
    for i in range(0, len(funcs), per_file):
        chunk = funcs[i:i + per_file]
        g.refs = set()
        bodies = [g.function(f) for f in chunk]
        own = set(f["start"] for f in chunk)
        decls = "".join("void f_%08x(PPUContext&,u8*);\n" % r for r in sorted(g.refs - own))
        own_decls = "".join("void f_%08x(PPUContext&,u8*);\n" % f["start"] for f in chunk)
        src = '#include "ppu_rt.h"\n' + decls + own_decls + "\n".join(bodies) + "\n"
        write_if_changed(os.path.join(out_dir, "%s_f%03d.cpp" % (sym, nfiles)), src)
        total += len(src)
        nfiles += 1
    # function table and import list
    tab = ['#include "ppu_rt.h"']
    tab += ["void f_%08x(PPUContext&,u8*);" % f["start"] for f in funcs]
    tab.append("extern const PPUFuncEntry g_%s_funcs[] = {" % sym)
    tab += ["{0x%x,f_%08x}," % (f["start"], f["start"]) for f in funcs]
    tab.append("};")
    tab.append("extern const u32 g_%s_func_count = %d;" % (sym, len(funcs)))
    stubs = sorted((f["stub"]["index"], f["stub"]["lib"], f["stub"]["nid"], f["start"]) for f in funcs if "stub" in f)
    tab.append("extern const PPUImport g_%s_imports[] = {" % sym)
    tab += ['{"%s",%s,0x%x},' % (lib, nid, st) for _, lib, nid, st in stubs]
    if not stubs:
        tab.append('{"",0,0},')
    tab.append("};")
    tab.append("extern const u32 g_%s_import_count = %d;" % (sym, len(stubs)))
    tab.append("extern const u32 g_%s_entry = 0x%x;" % (sym, data["entry"]))
    tab.append("extern const u32 g_%s_toc = 0x%x;" % (sym, data["toc"]))
    tab.append(extra_table)
    write_if_changed(os.path.join(out_dir, "%s_table.cpp" % sym), "\n".join(tab) + "\n")
    print("files %d, %.1f MB, %.1fs" % (nfiles, total / 1e6, time.time() - t0))
    if g.unknown:
        print("unsupported instructions (opcd, xo10): count")
        for k, v in sorted(g.unknown.items(), key=lambda kv: -kv[1])[:60]:
            print("  ", k, v)


def main():
    elf, fj, out_dir = sys.argv[1], sys.argv[2], sys.argv[3]
    per_file = int(sys.argv[4]) if len(sys.argv) > 4 else 1500
    img = ppc.Image(elf)
    data = json.load(open(fj))
    # GT6 EMAIN 1.22: libc setjmp / longjmp
    generate(img, data, out_dir, per_file, setjmp=(0xc61f88,), longjmp=(0xc620ac,))


if __name__ == "__main__":
    main()
