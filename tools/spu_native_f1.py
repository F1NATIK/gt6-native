# Writes runtime\spu\spu_native_f1.inc: the SPU kernel 0x06bb0 (edge filter, one row), as C++ intrinsics. Same
# operations in the same order as the SPU code, so the same bytes (GT6_NATIVE_VERIFY compares them), without the
# per-instruction cost: masks known here become direct shuffles, gb + table + shufb a lane blend, addresses scalars.
# The only values outside the IEEE range are the estimates of 1/0, which only reach a fm whose result goes to cfltu.
import re, sys
DIS, LS, OUT = sys.argv[1:4]
ls = open(LS, "rb").read()
ins = []
for l in open(DIS):
    m = re.match(r"([0-9a-f]{5})  ([0-9a-f]{8})  (\S+)\s*(.*)", l.lstrip("\ufeff"))
    if m and 0x06bb0 <= int(m[1], 16) <= 0x07240:
        ins.append((int(m[1], 16), m[3], [t for t in m[4].strip().split(",") if t]))
LOOP0, LOOP1 = 0x06f20, 0x07184
R = lambda t: int(t[1:])
def num(t): return int(t, 0)
SKIP = {"nop", "lnop", "hbr*", "stop", "bi"}
def defreg(op, a):
    if op in SKIP or op in ("stqx", "stqd", "brnz"): return None
    return R(a[0])
def is_stack(op, a):  # the saves and restores of $80-$82: nothing in this kernel reads them
    return op in ("stqd", "lqd") and R(a[1]) == 1

def splat(w): return bytes.fromhex("%08x" % (w & 0xffffffff)) * 4
const, scal, tag = {}, {}, {}
lines, used = [], set()
def V(n):
    used.add(n)
    return "r%d" % n
def A(n):
    if n in const: return "0x%xu" % int.from_bytes(const[n][:4], "big")
    if n in scal: return "a%d" % n
    return "pref(%s)" % V(n)
def host_mask(k, ra, rb):
    ma, mb, orc = [0x80] * 16, [0x80] * 16, [0] * 16
    for i, c in enumerate(k):
        j = 15 - i
        if c & 0x80:
            if c >= 0xE0: orc[j] = 0x80
            elif c >= 0xC0: orc[j] = 0xFF
        elif (c & 0x1F) < 16: ma[j] = 15 - (c & 15)
        else: mb[j] = 15 - (c & 15)
    return ma, mb, orc
masks = {}
def mk(b):
    b = tuple(b)
    if b not in masks: masks[b] = "k_f1m%d" % len(masks)
    return masks[b]
def emit(s): lines.append("    " + s)

def walk(items, out=True):
    for pc, op, a in items:
        if op in SKIP or is_stack(op, a): continue
        def E(s):
            if out: emit(s + "  // %05x" % pc)
        if op == "brnz": continue
        d = defreg(op, a)
        if op == "lqr":
            ad = num(a[1]); const[d] = ls[ad:ad + 16]; scal.pop(d, None); tag.pop(d, None)
            E("r%d = ls_load(ls, 0x%xu);" % (d, ad)); continue
        if op in ("il", "ila", "ilhu", "iohl", "brsl"):
            if op == "il": w = num(a[1]) | (0xffff0000 if num(a[1]) & 0x8000 else 0)
            elif op == "ila": w = num(a[1])
            elif op == "ilhu": w = num(a[1]) << 16
            elif op == "iohl":
                w = int.from_bytes(const[d][:4], "big") | num(a[1])
            if op == "brsl":
                const[d] = bytes.fromhex("%08x" % (pc + 4)) + bytes(12)
                E("r%d = _mm_set_epi32(0x%x, 0, 0, 0);" % (d, pc + 4))
            else:
                const[d] = splat(w)
                E("r%d = _mm_set1_epi32((int)0x%xu);" % (d, w))
            scal.pop(d, None); tag.pop(d, None); continue
        # (reads first: an operand may be the register written)
        new_tag = None; new_scal = None; new_const = None
        if op == "ai":
            imm = num(a[2]); s = R(a[1])
            if s in const and imm == 0: new_const = const[s]
            elif s in const:
                new_const = b"".join(bytes.fromhex("%08x" % ((int.from_bytes(const[s][i:i+4], "big") + imm) & 0xffffffff)) for i in range(0, 16, 4))
            if imm == 0 and s in tag: new_tag = tag[s]
            new_scal = "%s + (u32)%d" % (A(s), imm)
            if new_const is None and imm == 0 and False: pass
            E("r%d = _mm_add_epi32(%s, _mm_set1_epi32(%d));" % (d, V(s), imm))
        elif op == "ori":
            s = R(a[1]); assert num(a[2]) == 0
            if s in const: new_const = const[s]
            if s in tag: new_tag = tag[s]
            new_scal = A(s)
            E("r%d = %s;" % (d, V(s)))
        elif op in ("a", "sf"):
            x, y = R(a[1]), R(a[2])
            if x in const and y in const:
                f = (lambda p, q: p + q) if op == "a" else (lambda p, q: q - p)
                new_const = b"".join(bytes.fromhex("%08x" % (f(int.from_bytes(const[x][i:i+4], "big"), int.from_bytes(const[y][i:i+4], "big")) & 0xffffffff)) for i in range(0, 16, 4))
            new_scal = ("%s + %s" % (A(x), A(y))) if op == "a" else ("%s - %s" % (A(y), A(x)))
            E(("r%d = _mm_add_epi32(%s, %s);" % (d, V(x), V(y))) if op == "a" else ("r%d = _mm_sub_epi32(%s, %s);" % (d, V(y), V(x))))
        elif op == "ah": E("r%d = _mm_add_epi16(%s, %s);" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "sfh": E("r%d = _mm_sub_epi16(%s, %s);" % (d, V(R(a[2])), V(R(a[1]))))
        elif op == "avgb": E("r%d = _mm_avg_epu8(%s, %s);" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "absdb": E("r%d = nf_absdb(%s, %s);" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "sumb": E("r%d = nf_sumb(%s, %s);" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "clgt": E("r%d = gtu32(%s, %s);" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "clgth": E("r%d = gtu16(%s, %s);" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "selb": E("r%d = nf_selb(%s, %s, %s);" % (d, V(R(a[1])), V(R(a[2])), V(R(a[3]))))
        elif op == "gb":
            new_tag = "blend"
            E("r%d = _mm_slli_epi32(%s, 31);" % (d, V(R(a[1]))))
        elif op == "rotqbii":
            s, n = R(a[1]), num(a[2])
            if s in tag: new_tag = tag[s]; E("r%d = %s;" % (d, V(s)))
            elif n == 0:
                new_scal = A(s)
                if s in const: new_const = const[s]
                E("r%d = %s;" % (d, V(s)))
            else: E("r%d = nf_rotqbi<%d>(%s);" % (d, n, V(s)))
        elif op == "rotqbyi":
            E("r%d = _mm_alignr_epi8(%s, %s, %d);" % (d, V(R(a[1])), V(R(a[1])), (16 - num(a[2])) & 15))
        elif op == "lqx":
            b_, i_ = R(a[1]), R(a[2])
            if i_ in tag:
                assert b_ in const and int.from_bytes(const[b_][:4], "big") == 0x8380
                new_tag = "blend"
                E("r%d = %s;" % (d, V(i_)))
            else:
                E("r%d = ls_load(ls, %s + %s);" % (d, A(b_), A(i_)))
        elif op == "lqd":
            E("r%d = ls_load(ls, %s + (u32)%d);" % (d, A(R(a[1])), num(a[2]) * 16))
        elif op == "stqx":
            E("nf_store(ls, %s + %s, %s);" % (A(R(a[1])), A(R(a[2])), V(R(a[0]))))
            continue
        elif op == "shufb":
            x, y, c = R(a[1]), R(a[2]), R(a[3])
            if c in tag:
                E("r%d = nf_blend(%s, %s, %s);" % (d, V(x), V(y), V(c)))
            else:
                k = const[c]
                ma, mb, orc = host_mask(k, x, y)
                if x == y:
                    ma = [m if m != 0x80 else n for m, n in zip(ma, mb)]; mb = [0x80] * 16
                ea = "_mm_shuffle_epi8(%s, %s)" % (V(x), mk(ma))
                eb = "_mm_shuffle_epi8(%s, %s)" % (V(y), mk(mb))
                s = ea if all(m == 0x80 for m in mb) else (eb if all(m == 0x80 for m in ma) else "_mm_or_si128(%s, %s)" % (ea, eb))
                if any(orc): s = "_mm_or_si128(%s, %s)" % (s, mk(orc))
                E("r%d = %s;" % (d, s))
        elif op == "fa": E("r%d = iv(_mm_add_ps(fv(%s), fv(%s)));" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "fs": E("r%d = iv(_mm_sub_ps(fv(%s), fv(%s)));" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "fm":
            x, y = R(a[1]), R(a[2])
            if tag.get(y) == "est": E("r%d = nf_fm_est(%s, %s);" % (d, V(x), V(y)))
            elif tag.get(x) == "est": E("r%d = nf_fm_est(%s, %s);" % (d, V(y), V(x)))
            else: E("r%d = iv(_mm_mul_ps(fv(%s), fv(%s)));" % (d, V(x), V(y)))
        elif op == "fma": E("r%d = iv(_mm_fmadd_ps(fv(%s), fv(%s), fv(%s)));" % (d, V(R(a[1])), V(R(a[2])), V(R(a[3]))))
        elif op == "frest": E("r%d = frest4(%s);" % (d, V(R(a[1]))))
        elif op == "fi":
            new_tag = "est"
            E("r%d = fi4(%s, %s);" % (d, V(R(a[1])), V(R(a[2]))))
        elif op == "cfltu": E("r%d = nf_cfltu(%s, %s);" % (d, V(R(a[1])), "%.1ff" % 2.0 ** (173 - num(a[2]))))
        elif op == "cuflt": E("r%d = nf_cuflt(%s, 0x%x);" % (d, V(R(a[1])), (num(a[2]) - 155 + 127) << 23))
        else:
            raise SystemExit("op %s at %05x" % (op, pc))
        # the write
        if new_const is not None: const[d] = new_const
        else: const.pop(d, None)
        if new_tag: tag[d] = new_tag
        else: tag.pop(d, None)
        if new_scal is not None and d not in const:
            scal[d] = 1
            if out: emit("a%d = %s;" % (d, new_scal))
        else:
            scal.pop(d, None)
            if d in const and out and new_scal is not None: pass

pre = [x for x in ins if x[0] < LOOP0]
loop = [x for x in ins if LOOP0 <= x[0] <= LOOP1]
post = [x for x in ins if x[0] > LOOP1]
STORES = {x[0] for x in ins if x[1] == "stqx"}
# entry registers: read before any write
written, entry = set(), []
order = pre + loop + post
for pc, op, a in order:
    if op in SKIP or is_stack(op, a) or op in ("lqr", "il", "ila", "ilhu", "brsl"):
        if op in ("lqr", "il", "ila", "ilhu", "brsl"): written.add(R(a[0]))
        continue
    if op == "brnz": rs = [R(a[0])]
    elif op == "stqx": rs = [R(t) for t in a]
    elif op in ("iohl",): rs = []
    else: rs = [R(t) for t in a[1:] if t.startswith("$") and t != "$0"]
    for r in rs:
        if r not in written and r not in entry: entry.append(r)
    d = defreg(op, a)
    if d is not None: written.add(d)
for r in entry:
    if r in (3, 4, 5, 6, 7, 8, 9, 10, 11, 12): scal[r] = 1
# (a register written in the loop has no value known here at its start)
walk(pre, out=False)
head_const, head_scal, head_tag = dict(const), dict(scal), dict(tag)
ldef = {defreg(o, a) for _, o, a in loop if not is_stack(o, a)} - {None}
# fixed point: what holds at the top of the loop
for _ in range(6):
    c0 = {k: v for k, v in head_const.items() if k not in ldef}
    const.clear(); const.update(c0)
    scal.clear(); scal.update(head_scal)
    tag.clear(); tag.update(head_tag)
    for _i in range(3): walk(loop, out=False); const_after = dict(const); 
    new_scal = {k: 1 for k in head_scal if k not in ldef or k in scal}
    new_scal.update({k: 1 for k in scal if k in head_scal})
    if new_scal == head_scal: break
    head_scal = new_scal
loop_scal = dict(scal); loop_tag = dict(tag)
# output
const.clear(); scal.clear(); tag.clear(); lines.clear()
for r in entry:
    if r in (3, 4, 5, 6, 7, 8, 9, 10, 11, 12): scal[r] = 1
walk(pre)
const.update({k: v for k, v in const.items()})
for k in ldef: const.pop(k, None)
# a register whose shadow doesn't hold round the loop is read as a vector
for k in list(scal):
    if k not in head_scal: scal.pop(k)
tag.update({k: v for k, v in loop_tag.items()})
# loop-carried registers known in the preheader as constants need their scalar form
pre_lines = list(lines); lines.clear()
walk(loop)
loop_lines = list(lines); lines.clear()
walk(post)
post_lines = list(lines)
allr = sorted(set(re.findall(r"\br(\d+)\b", "\n".join(pre_lines + loop_lines + post_lines)), ) , key=int)
alla = sorted(set(re.findall(r"\ba(\d+)\b", "\n".join(pre_lines + loop_lines + post_lines))), key=int)
with open(OUT, "w", newline="\n") as f:
    f.write("// Written by tools\\spu_native_f1.py: do not edit.\n")
    for b, name in masks.items():
        f.write("alignas(16) static const u8 %s_b[16] = {%s};\n" % (name, ",".join("0x%02x" % x for x in b)))
    f.write("static void f1_kernel(u8* ls, const v128* gpr) {\n")
    for name in masks.values():
        f.write("    const __m128i %s = _mm_load_si128((const __m128i*)%s_b);\n" % (name, name))
    f.write("    __m128i %s;\n" % ", ".join("r" + r for r in allr))
    f.write("    u32 %s;\n" % ", ".join("a" + a for a in alla))
    for r in entry:
        if r not in (3,4,5,6,7,8,9,10,11,12) : f.write("    r%d = gpr[%d].i;\n" % (r, r))
    for r in (3,4,5,6,7,8,9,10,11,12):
        if r in entry:
            f.write("    r%d = gpr[%d].i; a%d = pref(r%d);\n" % (r, r, r, r))
    f.write("    u32 count = 0;\n")
    f.write("\n".join(pre_lines) + "\n    do {\n")
    f.write("\n".join("    " + l for l in loop_lines) + "\n    } while (a49 != 0);\n")
    f.write("\n".join(post_lines) + "\n")
    f.write("}\n")
    print("entry", entry, "masks", len(masks), "stores", sorted(hex(s) for s in STORES))
