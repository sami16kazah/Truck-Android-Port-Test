"""x86-32 -> C translation of one analysed function.

Conventions of the generated code (see runtime/include/recomp.h):
  * guest registers and flags are C locals inside each function; the CPU
    struct is authoritative only across calls (SPILL/RELOAD),
  * guest memory is M + guest_address (M = g_mem, a 4 GiB reservation),
  * every guest call pushes the real return address, the callee's `ret`
    pops it and returns from the C function,
  * x87 registers live in c->st[8] with a local stack top.
"""
from capstone import x86_const as X

REG32 = ("eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi")
REG16 = {"ax": "eax", "cx": "ecx", "dx": "edx", "bx": "ebx", "sp": "esp", "bp": "ebp", "si": "esi", "di": "edi"}
REG8L = {"al": "eax", "cl": "ecx", "dl": "edx", "bl": "ebx"}
REG8H = {"ah": "eax", "ch": "ecx", "dh": "edx", "bh": "ebx"}
MASK = {8: "0xFFu", 16: "0xFFFFu", 32: "0xFFFFFFFFu"}
SCAST = {8: "int8_t", 16: "int16_t", 32: "int32_t"}
SIGN = {8: "0x80u", 16: "0x8000u", 32: "0x80000000u"}

CONDS = {
    "o": ("of", {"of"}), "no": ("!of", {"of"}),
    "b": ("cf", {"cf"}), "ae": ("!cf", {"cf"}), "nb": ("!cf", {"cf"}), "nae": ("cf", {"cf"}),
    "c": ("cf", {"cf"}), "nc": ("!cf", {"cf"}),
    "e": ("zf", {"zf"}), "z": ("zf", {"zf"}), "ne": ("!zf", {"zf"}), "nz": ("!zf", {"zf"}),
    "be": ("(cf|zf)", {"cf", "zf"}), "na": ("(cf|zf)", {"cf", "zf"}),
    "a": ("!(cf|zf)", {"cf", "zf"}), "nbe": ("!(cf|zf)", {"cf", "zf"}),
    "s": ("sf", {"sf"}), "ns": ("!sf", {"sf"}),
    "p": ("pf", {"pf"}), "pe": ("pf", {"pf"}), "np": ("!pf", {"pf"}), "po": ("!pf", {"pf"}),
    "l": ("(sf!=of)", {"sf", "of"}), "nge": ("(sf!=of)", {"sf", "of"}),
    "ge": ("(sf==of)", {"sf", "of"}), "nl": ("(sf==of)", {"sf", "of"}),
    "le": ("(zf||(sf!=of))", {"zf", "sf", "of"}), "ng": ("(zf||(sf!=of))", {"zf", "sf", "of"}),
    "g": ("(!zf&&(sf==of))", {"zf", "sf", "of"}), "nle": ("(!zf&&(sf==of))", {"zf", "sf", "of"}),
}
ALLFLAGS = {"cf", "pf", "af", "zf", "sf", "of"}

SSE_REG_PREFIX = ("xmm", "mm")
NOP_MNEMS = {"nop", "wait", "fwait", "prefetch", "prefetchw", "prefetchnta", "prefetcht0", "prefetcht1",
             "prefetcht2", "sfence", "lfence", "mfence", "emms", "femms", "pause"}


def h(a):
    return "0x%08X" % (a & 0xFFFFFFFF)


def cond_flags(cc):
    return CONDS[cc][1]


def insn_cc(m):
    """condition-code suffix of jcc/setcc/cmovcc mnemonics"""
    for p in ("j", "set", "cmov"):
        if m.startswith(p) and m[len(p):] in CONDS:
            return m[len(p):]
    return None


def flags_read(insn):
    m = insn.mnemonic.split()[-1]
    cc = insn_cc(m)
    if cc and m not in ("jecxz", "jcxz"):
        return cond_flags(cc)
    if m in ("adc", "sbb", "rcl", "rcr", "cmc", "salc"):
        return {"cf"}
    if m in ("pushfd", "pushf", "lahf"):
        return set(ALLFLAGS)
    if m in ("loope", "loopne", "loopz", "loopnz"):
        return {"zf"}
    if m in ("fcmovb", "fcmovnb", "fcmove", "fcmovne", "fcmovbe", "fcmovnbe", "fcmovu", "fcmovnu"):
        return {"cf", "zf", "pf"}
    if m == "into":
        return {"of"}
    return set()


class Unsupported(Exception):
    pass


class FuncEmitter:
    def __init__(self, gen, ma, func):
        self.gen = gen          # global Generator (symbol resolution)
        self.ma = ma
        self.img = ma.img
        self.f = func
        self.out = []
        self.need = set()
        for i in func.insns.values():
            if i is not None:
                self.need |= flags_read(i)
        self.last = None        # (kind, bits) of last fusable flag producer
        self.tmp = 0

    # ------------------------------------------------------------ helpers
    def w(self, s):
        self.out.append("  " + s)

    def newtmp(self):
        self.tmp += 1
        return "t%d" % self.tmp

    def regname(self, insn, r):
        return insn.reg_name(r)

    def addr(self, insn, op):
        m = op.mem
        parts = []
        if m.base:
            b = insn.reg_name(m.base)
            if b not in REG32:
                raise Unsupported("addr base " + b)
            parts.append(b)
        if m.index:
            ix = insn.reg_name(m.index)
            if ix not in REG32:
                raise Unsupported("addr index " + ix)
            parts.append(ix if m.scale == 1 else "%s*%du" % (ix, m.scale))
        disp = m.disp & 0xFFFFFFFF
        if disp or not parts:
            parts.append(h(disp) + "u")
        e = "+".join(parts)
        if len(parts) > 1:
            e = "(uint32_t)(%s)" % e
        seg = insn.reg_name(m.segment) if m.segment else None
        if seg == "fs":
            e = "(uint32_t)(c->fs_base+%s)" % e
        elif seg == "gs":
            raise Unsupported("gs segment")
        return e

    def bits(self, op):
        return op.size * 8

    def prep(self, insn, ops):
        """bind memory operands to ea temps; returns accessors"""
        acc = []
        for op in ops:
            if op.type == X.X86_OP_MEM:
                t = self.newtmp()
                self.w("uint32_t %s = %s;" % (t, self.addr(insn, op)))
                acc.append(("mem", t, op.size * 8))
            elif op.type == X.X86_OP_REG:
                r = insn.reg_name(op.reg)
                acc.append(("reg", r, op.size * 8))
            elif op.type == X.X86_OP_IMM:
                acc.append(("imm", op.imm & ((1 << (op.size * 8)) - 1) if op.size else op.imm & 0xFFFFFFFF, op.size * 8))
        return acc

    def rd(self, a):
        kind, v, bits = a
        if kind == "imm":
            return h(v) + "u"
        if kind == "mem":
            return "RD%d(%s)" % (bits, v)
        return self.rdreg(v)

    def rdreg(self, r):
        if r in REG32:
            return r
        if r in REG16:
            return "(%s&0xFFFFu)" % REG16[r]
        if r in REG8L:
            return "(%s&0xFFu)" % REG8L[r]
        if r in REG8H:
            return "((%s>>8)&0xFFu)" % REG8H[r]
        if r in ("es", "cs", "ss", "ds"):
            return "0x23u"
        if r == "fs":
            return "0x3Bu"
        raise Unsupported("reg " + r)

    def wr(self, a, val):
        kind, v, bits = a
        if kind == "mem":
            self.w("WR%d(%s, %s);" % (bits, v, val))
            return
        self.wrreg(v, val)

    def wrreg(self, r, val):
        if r in REG32:
            self.w("%s = %s;" % (r, val))
        elif r in REG16:
            R = REG16[r]
            self.w("%s = (%s&0xFFFF0000u)|((%s)&0xFFFFu);" % (R, R, val))
        elif r in REG8L:
            R = REG8L[r]
            self.w("%s = (%s&0xFFFFFF00u)|((%s)&0xFFu);" % (R, R, val))
        elif r in REG8H:
            R = REG8H[r]
            self.w("%s = (%s&0xFFFF00FFu)|(((%s)&0xFFu)<<8);" % (R, R, val))
        elif r in ("es", "cs", "ss", "ds", "fs"):
            pass  # flat segments
        else:
            raise Unsupported("write reg " + r)

    def sx(self, expr, bits):
        if bits == 32:
            return expr
        return "(uint32_t)(int32_t)(%s)(%s)" % (SCAST[bits], expr)

    # ------------------------------------------------------------ flags
    def flags_sub(self, bits, a, b, r, cin=None):
        n = self.need
        sb = bits - 1
        if "cf" in n:
            if cin is None:
                self.w("cf = %s < %s;" % (a, b))
            else:
                self.w("cf = (uint64_t)%s < (uint64_t)%s + %s;" % (a, b, cin))
        self.flags_common(bits, r)
        if "of" in n:
            self.w("of = (((%s^%s)&(%s^%s))>>%d)&1u;" % (a, b, a, r, sb))
        if "af" in n:
            self.w("af = ((%s^%s^%s)>>4)&1u;" % (a, b, r))

    def flags_add(self, bits, a, b, r, cin=None):
        n = self.need
        sb = bits - 1
        if "cf" in n:
            if cin is None:
                self.w("cf = %s < %s;" % (r, a))
            else:
                self.w("cf = ((uint64_t)%s + %s + %s) > %s;" % (a, b, cin, MASK[bits]))
        self.flags_common(bits, r)
        if "of" in n:
            self.w("of = (((%s^%s)&(%s^%s))>>%d)&1u;" % (a, r, b, r, sb))
        if "af" in n:
            self.w("af = ((%s^%s^%s)>>4)&1u;" % (a, b, r))

    def flags_common(self, bits, r):
        n = self.need
        if "zf" in n:
            self.w("zf = %s == 0;" % r)
        if "sf" in n:
            self.w("sf = (%s>>%d)&1u;" % (r, bits - 1))
        if "pf" in n:
            self.w("pf = PARITY(%s);" % r)

    def flags_logic(self, bits, r):
        n = self.need
        if "cf" in n:
            self.w("cf = 0;")
        if "of" in n:
            self.w("of = 0;")
        if "af" in n:
            self.w("af = 0;")
        self.flags_common(bits, r)

    def record(self, kind, bits, a=None, b=None, r=None):
        if a is not None:
            self.w("fa = %s;" % a)
        if b is not None:
            self.w("fb = %s;" % b)
        if r is not None:
            self.w("fr = %s;" % r)
        self.last = (kind, bits)

    def cond(self, cc):
        if self.last:
            kind, bits = self.last
            S = SCAST[bits]
            sign = "((fr>>%d)&1u)" % (bits - 1)
            fused = None
            if kind == "sub":
                fused = {
                    "e": "fa == fb", "z": "fa == fb", "ne": "fa != fb", "nz": "fa != fb",
                    "b": "fa < fb", "c": "fa < fb", "nae": "fa < fb",
                    "ae": "fa >= fb", "nb": "fa >= fb", "nc": "fa >= fb",
                    "be": "fa <= fb", "na": "fa <= fb", "a": "fa > fb", "nbe": "fa > fb",
                    "l": "(%s)fa < (%s)fb" % (S, S), "nge": "(%s)fa < (%s)fb" % (S, S),
                    "ge": "(%s)fa >= (%s)fb" % (S, S), "nl": "(%s)fa >= (%s)fb" % (S, S),
                    "le": "(%s)fa <= (%s)fb" % (S, S), "ng": "(%s)fa <= (%s)fb" % (S, S),
                    "g": "(%s)fa > (%s)fb" % (S, S), "nle": "(%s)fa > (%s)fb" % (S, S),
                    "s": sign, "ns": "!" + sign,
                }.get(cc)
            elif kind == "logic":
                fused = {
                    "e": "fr == 0", "z": "fr == 0", "ne": "fr != 0", "nz": "fr != 0",
                    "s": sign, "ns": "!" + sign, "l": sign, "nge": sign, "ge": "!" + sign, "nl": "!" + sign,
                    "le": "(fr == 0 || %s)" % sign, "ng": "(fr == 0 || %s)" % sign,
                    "g": "(fr != 0 && !%s)" % sign, "nle": "(fr != 0 && !%s)" % sign,
                    "b": "0", "c": "0", "nae": "0", "ae": "1", "nb": "1", "nc": "1",
                    "be": "fr == 0", "na": "fr == 0", "a": "fr != 0", "nbe": "fr != 0",
                    "o": "0", "no": "1",
                }.get(cc)
            elif kind in ("add", "res"):
                fused = {"e": "fr == 0", "z": "fr == 0", "ne": "fr != 0", "nz": "fr != 0",
                         "s": sign, "ns": "!" + sign}.get(cc)
                if kind == "add" and fused is None:
                    fused = {"b": "fr < fa", "c": "fr < fa", "ae": "fr >= fa", "nb": "fr >= fa", "nc": "fr >= fa"}.get(cc)
            if fused is not None:
                return "(" + fused + ")"
        return CONDS[cc][0]

    def clobber_flags(self):
        self.last = None

    # ------------------------------------------------------------ calls
    def spill_call(self, call_stmt, ret_addr):
        self.w("esp -= 4; WR32(esp, %su); SPILL(); %s RELOAD();" % (h(ret_addr), call_stmt))
        self.clobber_flags()

    def import_target(self, op):
        imp = self.ma.import_at(op)
        if imp is None:
            return None
        return self.gen.resolve_import(imp)

    def call_stmt_for(self, target):
        """C statement invoking guest address target (direct known function)"""
        return "F_%08X(c);" % target

    # ------------------------------------------------------------ main
    def emit(self):
        f = self.f
        addrs = sorted(f.insns)
        order_next = {addrs[i]: addrs[i + 1] for i in range(len(addrs) - 1)}
        # labels: branch targets + non-linear fallthroughs
        labels = set(f.labels)
        for a in addrs:
            i = f.insns[a]
            if i is not None and self.falls_through(i, a):
                nxt = a + i.size
                if order_next.get(a) != nxt:
                    labels.add(nxt)
        if f.entry != addrs[0]:
            pass  # entry jump emitted below
        self.out.append("void F_%08X(CPU* c) {" % f.entry)
        self.out.append("  PROLOGUE();")
        if addrs[0] != f.entry:
            labels.add(f.entry)
            self.w("goto L_%08X;" % f.entry)
        for a in addrs:
            i = f.insns[a]
            if a in labels:
                self.out.append("L_%08X:;" % a)
                self.last = None
            if i is None:
                self.w("SPILL(); rt_bad_code(c, %su); return;" % h(a))
                continue
            self.out.append("  /* %08X: %s %s */" % (a, i.mnemonic, i.op_str.replace("*/", "* /")))
            try:
                self.insn(i)
            except Unsupported as e:
                self.w("SPILL(); rt_unimpl(c, %su, \"%s %s\"); return;" % (h(a), i.mnemonic, str(e).replace('"', "'")))
                self.gen.unsupported[i.mnemonic] = self.gen.unsupported.get(i.mnemonic, 0) + 1
            if self.falls_through(i, a):
                nxt = a + i.size
                if order_next.get(a) != nxt:
                    if nxt in f.insns:
                        self.w("goto L_%08X;" % nxt)
                    else:
                        self.w("SPILL(); rt_bad_code(c, %su); return;" % h(nxt))
        last = addrs[-1]
        li = f.insns[last]
        if li is not None and self.falls_through(li, last) and (last + li.size) not in f.insns:
            pass
        self.out.append("}")
        return "\n".join(self.out)

    def falls_through(self, i, a):
        m = i.mnemonic.split()[-1]
        if i.id in (X.X86_INS_RET, X.X86_INS_JMP) or m in ("ret", "jmp", "retf", "iretd", "ljmp"):
            return False
        if i.id in (X.X86_INS_INT3, X.X86_INS_HLT, X.X86_INS_UD2, X.X86_INS_INT, X.X86_INS_INT1, X.X86_INS_INTO):
            return False
        if i.id == X.X86_INS_CALL and a in self.f.noreturn_after:
            return False
        return True

    # ------------------------------------------------------------ dispatcher
    def insn(self, i):
        parts = i.mnemonic.split()
        m = parts[-1]
        pre = parts[:-1]
        ops = i.operands
        lock = "lock" in pre
        if any(insn_reg_is_mmx(i, op) for op in ops) and not any(insn_reg_is_xmm(i, op) for op in ops) \
                and not m.startswith("pf") and m not in ("pswapd", "pi2fd", "pf2id", "pi2fw", "pf2iw"):
            self.mmx(i, m, ops)
            return
        if any(insn_reg_is_simd(i, op) for op in ops) or m.startswith("pf") or m in ("pswapd", "pi2fd", "pf2id"):
            raise Unsupported("simd")
        if i.bytes[0] in (0xD8, 0xD9, 0xDA, 0xDB, 0xDC, 0xDD, 0xDE, 0xDF) or \
                (len(i.bytes) > 1 and i.bytes[0] in (0x66, 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65) and 0xD8 <= i.bytes[1] <= 0xDF):
            self.x87(i)
            return
        cc = insn_cc(m)
        if m in NOP_MNEMS:
            return
        h_ = getattr(self, "i_" + m, None)
        if cc and m.startswith("j") and m not in ("jmp",):
            self.i_jcc(i, cc)
            return
        if cc and m.startswith("set"):
            a = self.prep(i, ops)
            self.wr(a[0], "(%s)?1u:0u" % self.cond(cc))
            return
        if cc and m.startswith("cmov"):
            a = self.prep(i, ops)
            c = self.cond(cc)
            v = self.rd(a[1])
            self.w("if (%s) { %s }" % (c, self.capture(lambda: self.wr(a[0], v))))
            return
        if m in ("movsb", "movsw", "movsd", "stosb", "stosw", "stosd", "lodsb", "lodsw", "lodsd",
                 "scasb", "scasw", "scasd", "cmpsb", "cmpsw", "cmpsd") and not ops_simd(i):
            self.string_op(i, m, pre)
            return
        if h_ is None:
            raise Unsupported("no handler")
        if lock and m in ("add", "sub", "inc", "dec", "xadd", "cmpxchg", "or", "and", "xor", "xchg") \
                and ops and ops[0].type == X.X86_OP_MEM:
            self.locked(i, m)
            return
        h_(i, ops)

    def capture(self, fn):
        save = self.out
        self.out = []
        fn()
        s = " ".join(x.strip() for x in self.out)
        self.out = save
        return s

    # ------------------------------------------------------------ control flow
    def i_jcc(self, i, cc):
        t = i.operands[0].imm & 0xFFFFFFFF
        c = self.cond(cc)
        self.w("if %s { %s }" % (c if c.startswith("(") else "(" + c + ")", self.jump_to(t)))

    def jump_to(self, t):
        f = self.f
        if t in f.tailcalls:
            return "SPILL(); %s return;" % self.call_stmt_for(t)
        if t in f.insns:
            return "goto L_%08X;" % t
        return "SPILL(); rt_ijmp(c, %su); return;" % h(t)

    def i_jecxz(self, i, ops):
        t = ops[0].imm & 0xFFFFFFFF
        self.w("if (ecx == 0) { %s }" % self.jump_to(t))

    def i_loop(self, i, ops):
        t = ops[0].imm & 0xFFFFFFFF
        self.w("ecx--; if (ecx != 0) { %s }" % self.jump_to(t))

    def i_loope(self, i, ops):
        t = ops[0].imm & 0xFFFFFFFF
        self.w("ecx--; if (ecx != 0 && %s) { %s }" % (self.cond("e"), self.jump_to(t)))

    def i_loopne(self, i, ops):
        t = ops[0].imm & 0xFFFFFFFF
        self.w("ecx--; if (ecx != 0 && !%s) { %s }" % (self.cond("e"), self.jump_to(t)))

    def i_jmp(self, i, ops):
        op = ops[0]
        if op.type == X.X86_OP_IMM:
            self.w(self.jump_to(op.imm & 0xFFFFFFFF))
            return
        if op.type == X.X86_OP_MEM:
            stmt = self.import_target(op)
            if stmt is not None:
                self.w("SPILL(); %s return;" % stmt)
                return
        jt = self.f.jumptables.get(i.address)
        t = self.newtmp()
        if op.type == X.X86_OP_MEM:
            self.w("uint32_t %s = RD32(%s);" % (t, self.addr(i, op)))
        else:
            self.w("uint32_t %s = %s;" % (t, self.rdreg(i.reg_name(op.reg))))
        if not jt and op.type == X.X86_OP_MEM and op.mem.index and len(self.f.labels) < 400:
            # unresolved table: accept any label of this function as a target
            jt = sorted(self.f.labels)
        if jt:
            cases = " ".join("case %su: goto L_%08X;" % (h(x), x) for x in sorted(set(jt)))
            self.w("switch (%s) { %s default: break; }" % (t, cases))
        self.w("SPILL(); rt_ijmp_from(c, %s, %su); return;" % (t, h(i.address)))

    def i_call(self, i, ops):
        op = ops[0]
        ret = i.address + i.size
        if op.type == X.X86_OP_IMM:
            t = op.imm & 0xFFFFFFFF
            if t == ret:  # call $+5 ; pop reg  (get EIP)
                self.w("esp -= 4; WR32(esp, %su);" % h(ret))
                return
            if t in self.ma.entries:
                self.spill_call(self.call_stmt_for(t), ret)
            else:
                self.spill_call("rt_icall(c, %su);" % h(t), ret)
        else:
            stmt = self.import_target(op) if op.type == X.X86_OP_MEM else None
            if stmt is not None:
                self.spill_call(stmt, ret)
            else:
                tv = self.newtmp()
                if op.type == X.X86_OP_MEM:
                    self.w("uint32_t %s = RD32(%s);" % (tv, self.addr(i, op)))
                else:
                    self.w("uint32_t %s = %s;" % (tv, self.rdreg(i.reg_name(op.reg))))
                self.spill_call("rt_icall(c, %s);" % tv, ret)
        if i.address in self.f.noreturn_after:
            self.w("rt_noreturn(c, %su); return;" % h(i.address))

    def i_ret(self, i, ops):
        n = (ops[0].imm & 0xFFFF) if ops else 0
        self.w("esp += %d; SPILL(); return;" % (4 + n))

    # ------------------------------------------------------------ data movement
    def i_mov(self, i, ops):
        a = self.prep(i, ops)
        self.wr(a[0], self.rd(a[1]))

    def i_movabs(self, i, ops):
        self.i_mov(i, ops)

    def i_movzx(self, i, ops):
        a = self.prep(i, ops)
        self.wr(a[0], self.rd(a[1]))

    def i_movsx(self, i, ops):
        a = self.prep(i, ops)
        self.wr(a[0], self.sx(self.rd(a[1]), a[1][2]))

    def i_lea(self, i, ops):
        d = i.reg_name(ops[0].reg)
        e = self.addr(i, ops[1]).replace("c->fs_base+", "")
        self.wrreg(d, e)

    def i_xchg(self, i, ops):
        a = self.prep(i, ops)
        if a[0][0] == "mem" or a[1][0] == "mem":
            mem, reg = (a[0], a[1]) if a[0][0] == "mem" else (a[1], a[0])
            t = self.newtmp()
            self.w("uint32_t %s = ATOMIC_XCHG%d(%s, %s);" % (t, mem[2], mem[1], self.rd(reg)))
            self.wr(reg, t)
            return
        t = self.newtmp()
        self.w("uint32_t %s = %s;" % (t, self.rd(a[0])))
        self.wr(a[0], self.rd(a[1]))
        self.wr(a[1], t)

    def i_bswap(self, i, ops):
        r = i.reg_name(ops[0].reg)
        self.w("%s = __builtin_bswap32(%s);" % (r, r))

    def i_push(self, i, ops):
        a = self.prep(i, ops)
        bits = ops[0].size * 8 if ops[0].type != X.X86_OP_IMM else (16 if i.prefix[2] == 0x66 else 32)
        v = self.rd(a[0])
        if a[0][0] == "imm":
            v = h(ops[0].imm & (0xFFFF if bits == 16 else 0xFFFFFFFF)) + "u"
        t = self.newtmp()
        self.w("uint32_t %s = %s;" % (t, v))
        if bits == 16:
            self.w("esp -= 2; WR16(esp, %s);" % t)
        else:
            self.w("esp -= 4; WR32(esp, %s);" % t)

    def i_pop(self, i, ops):
        op = ops[0]
        bits = op.size * 8
        t = self.newtmp()
        if bits == 16:
            self.w("uint32_t %s = RD16(esp); esp += 2;" % t)
        else:
            self.w("uint32_t %s = RD32(esp); esp += 4;" % t)
        a = self.prep(i, ops)   # address computed after the increment
        self.wr(a[0], t)

    def i_pushal(self, i, ops):
        self.w("{ uint32_t s0 = esp; esp -= 32; WR32(esp+28,eax); WR32(esp+24,ecx); WR32(esp+20,edx); "
               "WR32(esp+16,ebx); WR32(esp+12,s0); WR32(esp+8,ebp); WR32(esp+4,esi); WR32(esp,edi); }")

    def i_popal(self, i, ops):
        self.w("edi=RD32(esp); esi=RD32(esp+4); ebp=RD32(esp+8); ebx=RD32(esp+16); edx=RD32(esp+20); "
               "ecx=RD32(esp+24); eax=RD32(esp+28); esp += 32;")

    def i_pushfd(self, i, ops):
        self.w("esp -= 4; WR32(esp, (efl_x & ~0xED5u) | cf | 2u | (pf<<2) | (af<<4) | (zf<<6) | (sf<<7) | (df<<10) | (of<<11));")

    def i_popfd(self, i, ops):
        self.w("{ uint32_t v = RD32(esp); esp += 4; cf=v&1u; pf=(v>>2)&1u; af=(v>>4)&1u; zf=(v>>6)&1u; "
               "sf=(v>>7)&1u; df=(v>>10)&1u; of=(v>>11)&1u; efl_x = v; }")
        self.clobber_flags()

    def i_lahf(self, i, ops):
        self.w("eax = (eax&0xFFFF00FFu) | ((cf | 2u | (pf<<2) | (af<<4) | (zf<<6) | (sf<<7)) << 8);")

    def i_sahf(self, i, ops):
        self.w("{ uint32_t v = (eax>>8)&0xFFu; cf=v&1u; pf=(v>>2)&1u; af=(v>>4)&1u; zf=(v>>6)&1u; sf=(v>>7)&1u; }")
        self.clobber_flags()

    def i_cdq(self, i, ops):
        self.w("edx = (int32_t)eax < 0 ? 0xFFFFFFFFu : 0u;")

    def i_cwde(self, i, ops):
        self.w("eax = (uint32_t)(int32_t)(int16_t)eax;")

    def i_cbw(self, i, ops):
        self.w("eax = (eax&0xFFFF0000u) | ((uint32_t)(int32_t)(int8_t)eax & 0xFFFFu);")

    def i_cwd(self, i, ops):
        self.w("edx = (edx&0xFFFF0000u) | (((int16_t)eax < 0) ? 0xFFFFu : 0u);")

    def i_leave(self, i, ops):
        self.w("esp = ebp; ebp = RD32(esp); esp += 4;")

    def i_enter(self, i, ops):
        n = ops[0].imm & 0xFFFF
        lvl = ops[1].imm & 0x1F
        if lvl != 0:
            raise Unsupported("enter level")
        self.w("esp -= 4; WR32(esp, ebp); ebp = esp; esp -= %du;" % n)

    def i_xlatb(self, i, ops):
        self.w("eax = (eax&0xFFFFFF00u) | RD8(ebx + (eax&0xFFu));")

    def i_clc(self, i, ops):
        self.w("cf = 0;")
        self.clobber_flags()

    def i_stc(self, i, ops):
        self.w("cf = 1;")
        self.clobber_flags()

    def i_cmc(self, i, ops):
        self.w("cf ^= 1u;")
        self.clobber_flags()

    def i_cld(self, i, ops):
        self.w("df = 0;")

    def i_std(self, i, ops):
        self.w("df = 1;")

    def i_salc(self, i, ops):
        self.w("eax = (eax&0xFFFFFF00u) | (cf ? 0xFFu : 0u);")

    def i_cpuid(self, i, ops):
        self.w("rt_cpuid(&eax, &ebx, &ecx, &edx);")

    def i_rdtsc(self, i, ops):
        self.w("rt_rdtsc(&eax, &edx);")

    def i_int3(self, i, ops):
        self.w("SPILL(); rt_trap(c, %su); return;" % h(i.address))

    i_hlt = i_int3
    i_ud2 = i_int3

    # ------------------------------------------------------------ arithmetic
    def binop(self, i, ops, kind):
        a = self.prep(i, ops)
        bits = a[0][2]
        src = self.rd(a[1])
        if a[1][0] == "imm" and a[1][2] != bits:
            # imm8 sign-extended to operand size
            src = h(ops[1].imm & ((1 << bits) - 1)) + "u"
        d = self.rd(a[0])
        A, B, R = self.newtmp(), self.newtmp(), self.newtmp()
        M_ = MASK[bits]
        self.w("uint32_t %s = %s, %s = %s;" % (A, d, B, src))
        if kind == "add":
            self.w("uint32_t %s = (%s + %s)%s;" % (R, A, B, "" if bits == 32 else "&" + M_))
            self.flags_add(bits, A, B, R)
            self.record("add", bits, A, B, R)
        elif kind == "adc":
            self.w("uint32_t %s = (%s + %s + cf)%s;" % (R, A, B, "" if bits == 32 else "&" + M_))
            self.flags_add(bits, A, B, R, cin="cf")
            self.clobber_flags()
        elif kind in ("sub", "cmp"):
            self.w("uint32_t %s = (%s - %s)%s;" % (R, A, B, "" if bits == 32 else "&" + M_))
            self.flags_sub(bits, A, B, R)
            self.record("sub", bits, A, B, R)
        elif kind == "sbb":
            # cf must be read before flags_sub overwrites it
            C = self.newtmp()
            self.w("uint32_t %s = cf;" % C)
            self.w("uint32_t %s = (%s - %s - %s)%s;" % (R, A, B, C, "" if bits == 32 else "&" + M_))
            self.flags_sub(bits, A, B, R, cin=C)
            self.clobber_flags()
        elif kind in ("and", "test"):
            self.w("uint32_t %s = %s & %s;" % (R, A, B))
            self.flags_logic(bits, R)
            self.record("logic", bits, r=R)
        elif kind == "or":
            self.w("uint32_t %s = %s | %s;" % (R, A, B))
            self.flags_logic(bits, R)
            self.record("logic", bits, r=R)
        elif kind == "xor":
            self.w("uint32_t %s = %s ^ %s;" % (R, A, B))
            self.flags_logic(bits, R)
            self.record("logic", bits, r=R)
        if kind not in ("cmp", "test"):
            self.wr(a[0], R)

    def i_add(self, i, ops): self.binop(i, ops, "add")
    def i_adc(self, i, ops): self.binop(i, ops, "adc")
    def i_sub(self, i, ops): self.binop(i, ops, "sub")
    def i_sbb(self, i, ops): self.binop(i, ops, "sbb")
    def i_cmp(self, i, ops): self.binop(i, ops, "cmp")
    def i_and(self, i, ops): self.binop(i, ops, "and")
    def i_or(self, i, ops): self.binop(i, ops, "or")
    def i_xor(self, i, ops): self.binop(i, ops, "xor")
    def i_test(self, i, ops): self.binop(i, ops, "test")

    def i_inc(self, i, ops, delta=1):
        a = self.prep(i, ops)
        bits = a[0][2]
        A, R = self.newtmp(), self.newtmp()
        self.w("uint32_t %s = %s;" % (A, self.rd(a[0])))
        op = "+" if delta > 0 else "-"
        self.w("uint32_t %s = (%s %s 1u)%s;" % (R, A, op, "" if bits == 32 else "&" + MASK[bits]))
        self.flags_common(bits, R)
        if "of" in self.need:
            self.w("of = %s == %s;" % (R if delta > 0 else A, SIGN[bits]))
        if "af" in self.need:
            self.w("af = ((%s^%s)>>4)&1u;" % (A, R))
        self.record("res", bits, r=R)
        self.wr(a[0], R)

    def i_dec(self, i, ops):
        self.i_inc(i, ops, -1)

    def i_neg(self, i, ops):
        a = self.prep(i, ops)
        bits = a[0][2]
        A, R = self.newtmp(), self.newtmp()
        self.w("uint32_t %s = %s;" % (A, self.rd(a[0])))
        self.w("uint32_t %s = (0u - %s)%s;" % (R, A, "" if bits == 32 else "&" + MASK[bits]))
        if "cf" in self.need:
            self.w("cf = %s != 0;" % A)
        self.flags_common(bits, R)
        if "of" in self.need:
            self.w("of = %s == %s;" % (A, SIGN[bits]))
        if "af" in self.need:
            self.w("af = ((%s^%s)>>4)&1u;" % (A, R))
        self.record("res", bits, r=R)
        self.wr(a[0], R)

    def i_not(self, i, ops):
        a = self.prep(i, ops)
        bits = a[0][2]
        self.wr(a[0], "(~%s)%s" % (self.rd(a[0]), "" if bits == 32 else "&" + MASK[bits]))

    def i_mul(self, i, ops):
        a = self.prep(i, ops)
        bits = a[0][2]
        s = self.rd(a[0])
        if bits == 32:
            self.w("{ uint64_t p = (uint64_t)eax * (uint64_t)%s; eax = (uint32_t)p; edx = (uint32_t)(p>>32); cf = of = edx != 0; }" % s)
        elif bits == 16:
            self.w("{ uint32_t p = (eax&0xFFFFu) * %s; eax = (eax&0xFFFF0000u)|(p&0xFFFFu); edx = (edx&0xFFFF0000u)|(p>>16); cf = of = (p>>16) != 0; }" % s)
        else:
            self.w("{ uint32_t p = (eax&0xFFu) * %s; eax = (eax&0xFFFF0000u)|(p&0xFFFFu); cf = of = (p>>8) != 0; }" % s)
        self.clobber_flags()

    def i_imul(self, i, ops):
        if len(ops) == 1:
            a = self.prep(i, ops)
            bits = a[0][2]
            s = self.rd(a[0])
            if bits == 32:
                self.w("{ int64_t p = (int64_t)(int32_t)eax * (int64_t)(int32_t)%s; eax = (uint32_t)p; edx = (uint32_t)((uint64_t)p>>32); cf = of = p != (int64_t)(int32_t)p; }" % s)
            elif bits == 16:
                self.w("{ int32_t p = (int32_t)(int16_t)eax * (int32_t)(int16_t)%s; eax = (eax&0xFFFF0000u)|((uint32_t)p&0xFFFFu); edx = (edx&0xFFFF0000u)|(((uint32_t)p>>16)&0xFFFFu); cf = of = p != (int32_t)(int16_t)p; }" % s)
            else:
                self.w("{ int32_t p = (int32_t)(int8_t)eax * (int32_t)(int8_t)%s; eax = (eax&0xFFFF0000u)|((uint32_t)p&0xFFFFu); cf = of = p != (int32_t)(int8_t)p; }" % s)
            self.clobber_flags()
            return
        a = self.prep(i, ops)
        bits = a[0][2]
        if len(ops) == 2:
            x, y = self.rd(a[0]), self.rd(a[1])
            ybits = a[1][2]
        else:
            x, y = self.rd(a[1]), h(ops[2].imm & ((1 << bits) - 1)) + "u"
            ybits = bits
        S = SCAST[bits]
        P = self.newtmp()
        self.w("int64_t %s = (int64_t)(%s)%s * (int64_t)(%s)%s;" % (P, S, x, S, y))
        self.w("cf = of = %s != (int64_t)(%s)%s;" % (P, S, P))
        self.wr(a[0], "(uint32_t)%s" % P if bits == 32 else "(uint32_t)%s&%s" % (P, MASK[bits]))
        self.clobber_flags()

    def i_div(self, i, ops, signed=False):
        a = self.prep(i, ops)
        bits = a[0][2]
        s = self.rd(a[0])
        fn = "IDIV" if signed else "DIV"
        self.w("%s%d(c, %s, &eax, &edx);" % (fn, bits, s))
        self.clobber_flags()

    def i_idiv(self, i, ops):
        self.i_div(i, ops, True)

    def shift(self, i, ops, kind):
        a = self.prep(i, ops)
        bits = a[0][2]
        if len(ops) == 1:
            cnt = "1u"
            const = 1
        elif a[1][0] == "imm":
            const = (ops[1].imm & 0x1F)
            cnt = "%du" % const
        else:
            cnt = "(ecx&0x1Fu)"
            const = None
        if const == 0:
            return
        A, R, N = self.newtmp(), self.newtmp(), self.newtmp()
        M_ = MASK[bits]
        sb = bits - 1
        body = []
        out_save = self.out
        self.out = body
        self.w("uint32_t %s = %s;" % (A, self.rd(a[0])))
        n = self.need
        if kind in ("shl", "sal"):
            self.w("uint32_t %s = (uint32_t)((uint64_t)%s << %s)%s;" % (R, A, N, "&" + M_ if bits != 32 else ""))
            if "cf" in n:
                self.w("cf = (%s >= 1u && %s <= %du) ? (uint32_t)(((uint64_t)%s >> (%d - %s)) & 1u) : 0u;" % (N, N, bits, A, bits, N))
            self.flags_common(bits, R)
            if "of" in n:
                self.w("of = ((%s>>%d)&1u) ^ cf;" % (R, sb))
        elif kind == "shr":
            self.w("uint32_t %s = (uint32_t)((uint64_t)%s >> %s);" % (R, A, N))
            if "cf" in n:
                self.w("cf = (uint32_t)(((uint64_t)%s >> (%s - 1u)) & 1u);" % (A, N))
            self.flags_common(bits, R)
            if "of" in n:
                self.w("of = (%s>>%d)&1u;" % (A, sb))
        elif kind == "sar":
            S = SCAST[bits]
            self.w("uint32_t %s = (uint32_t)((int32_t)(%s)%s >> (%s > %du ? %du : %s))%s;" % (R, S, A, N, sb, sb, N, "&" + M_ if bits != 32 else ""))
            if "cf" in n:
                self.w("cf = (uint32_t)(((int32_t)(%s)%s >> (%s - 1u > %du ? %du : %s - 1u)) & 1);" % (S, A, N, sb, sb, N))
            self.flags_common(bits, R)
            if "of" in n:
                self.w("of = 0;")
        elif kind in ("rol", "ror"):
            K = self.newtmp()
            self.w("uint32_t %s = %s %% %du;" % (K, N, bits))
            if kind == "rol":
                self.w("uint32_t %s = %s ? ((%s << %s) | (%s >> (%d - %s)))%s : %s;" % (R, K, A, K, A, bits, K, "&" + M_ if bits != 32 else "", A))
                self.w("cf = %s & 1u;" % R)
                if "of" in n:
                    self.w("of = ((%s>>%d)&1u) ^ cf;" % (R, sb))
            else:
                self.w("uint32_t %s = %s ? ((%s >> %s) | (%s << (%d - %s)))%s : %s;" % (R, K, A, K, A, bits, K, "&" + M_ if bits != 32 else "", A))
                self.w("cf = (%s>>%d)&1u;" % (R, sb))
                if "of" in n:
                    self.w("of = ((%s>>%d) ^ (%s>>%d)) & 1u;" % (R, sb, R, sb - 1))
        elif kind in ("rcl", "rcr"):
            self.w("uint32_t %s = %s; for (uint32_t k_ = 0; k_ < %s %% %du; k_++) {" % (R, A, N, bits + 1))
            if kind == "rcl":
                self.w("  uint32_t nc_ = (%s>>%d)&1u; %s = ((%s<<1)|cf)%s; cf = nc_; }" % (R, sb, R, R, "&" + M_ if bits != 32 else ""))
                if "of" in n:
                    self.w("of = ((%s>>%d)&1u) ^ cf;" % (R, sb))
            else:
                self.w("  uint32_t nc_ = %s&1u; %s = (%s>>1)|(cf<<%d); cf = nc_; }" % (R, R, R, sb))
                if "of" in n:
                    self.w("of = ((%s>>%d) ^ (%s>>%d)) & 1u;" % (R, sb, R, sb - 1))
        self.wr(a[0], R)
        self.out = out_save
        self.w("uint32_t %s = %s;" % (N, cnt))
        if const is None:
            self.w("if (%s) {" % N)
            self.out.extend("  " + x for x in body)
            self.w("}")
            self.clobber_flags()
        else:
            self.out.extend(body)
            if kind in ("shl", "sal", "shr", "sar"):
                self.record("res", bits, r=R)
            else:
                self.clobber_flags()

    def i_shl(self, i, ops): self.shift(i, ops, "shl")
    def i_sal(self, i, ops): self.shift(i, ops, "shl")
    def i_shr(self, i, ops): self.shift(i, ops, "shr")
    def i_sar(self, i, ops): self.shift(i, ops, "sar")
    def i_rol(self, i, ops): self.shift(i, ops, "rol")
    def i_ror(self, i, ops): self.shift(i, ops, "ror")
    def i_rcl(self, i, ops): self.shift(i, ops, "rcl")
    def i_rcr(self, i, ops): self.shift(i, ops, "rcr")

    def i_shld(self, i, ops, right=False):
        a = self.prep(i, ops)
        bits = a[0][2]
        if bits != 32:
            raise Unsupported("shld16")
        cnt = ("%du" % (ops[2].imm & 31)) if a[2][0] == "imm" else "(ecx&0x1Fu)"
        D, S, N, R = self.newtmp(), self.newtmp(), self.newtmp(), self.newtmp()
        self.w("uint32_t %s = %s, %s = %s, %s = %s;" % (D, self.rd(a[0]), S, self.rd(a[1]), N, cnt))
        if not right:
            self.w("uint32_t %s = %s ? ((%s << %s) | (%s >> (32u - %s))) : %s;" % (R, N, D, N, S, N, D))
            self.w("if (%s) { cf = (%s >> (32u - %s)) & 1u; zf = %s == 0; sf = %s >> 31; pf = PARITY(%s); }" % (N, D, N, R, R, R))
        else:
            self.w("uint32_t %s = %s ? ((%s >> %s) | (%s << (32u - %s))) : %s;" % (R, N, D, N, S, N, D))
            self.w("if (%s) { cf = (%s >> (%s - 1u)) & 1u; zf = %s == 0; sf = %s >> 31; pf = PARITY(%s); }" % (N, D, N, R, R, R))
        self.wr(a[0], R)
        self.clobber_flags()

    def i_shrd(self, i, ops):
        self.i_shld(i, ops, True)

    def bitop(self, i, ops, kind):
        op0, op1 = ops
        if op0.type == X.X86_OP_MEM and op1.type == X.X86_OP_REG:
            ea = self.newtmp()
            off = self.rdreg(i.reg_name(op1.reg))
            self.w("uint32_t %s = %s + (uint32_t)(((int32_t)%s >> 5) * 4);" % (ea, self.addr(i, op0), off))
            acc = ("mem", ea, 32)
            bit = "(%s & 31u)" % off
        else:
            a = self.prep(i, ops)
            acc = a[0]
            bit = ("%du" % (ops[1].imm & (acc[2] - 1))) if a[1][0] == "imm" else "(%s & %du)" % (self.rd(a[1]), acc[2] - 1)
        V, B = self.newtmp(), self.newtmp()
        self.w("uint32_t %s = %s, %s = %s;" % (V, self.rd(acc), B, bit))
        self.w("cf = (%s >> %s) & 1u;" % (V, B))
        if kind == "bts":
            self.wr(acc, "%s | (1u << %s)" % (V, B))
        elif kind == "btr":
            self.wr(acc, "%s & ~(1u << %s)" % (V, B))
        elif kind == "btc":
            self.wr(acc, "%s ^ (1u << %s)" % (V, B))
        self.clobber_flags()

    def i_bt(self, i, ops): self.bitop(i, ops, "bt")
    def i_bts(self, i, ops): self.bitop(i, ops, "bts")
    def i_btr(self, i, ops): self.bitop(i, ops, "btr")
    def i_btc(self, i, ops): self.bitop(i, ops, "btc")

    def i_bsf(self, i, ops, rev=False):
        a = self.prep(i, ops)
        S = self.newtmp()
        self.w("uint32_t %s = %s;" % (S, self.rd(a[1])))
        val = ("31u - (uint32_t)__builtin_clz(%s)" % S) if rev else ("(uint32_t)__builtin_ctz(%s)" % S)
        self.w("zf = %s == 0; if (%s) { %s }" % (S, S, self.capture(lambda: self.wr(a[0], val))))
        self.clobber_flags()

    def i_bsr(self, i, ops):
        self.i_bsf(i, ops, True)

    def i_cmpxchg(self, i, ops, locked=False):
        a = self.prep(i, ops)
        bits = a[0][2]
        acc = {32: "eax", 16: "ax", 8: "al"}[bits]
        A, D = self.newtmp(), self.newtmp()
        self.w("uint32_t %s = %s, %s = %s;" % (A, self.rdreg(acc), D, self.rd(a[0])))
        R = self.newtmp()
        self.w("uint32_t %s = (%s - %s)%s;" % (R, A, D, "" if bits == 32 else "&" + MASK[bits]))
        self.flags_sub(bits, A, D, R)
        self.w("zf = %s == %s;" % (A, D))
        self.w("if (zf) { %s } else { %s }" % (self.capture(lambda: self.wr(a[0], self.rd(a[1]))),
                                                self.capture(lambda: self.wrreg(acc, D))))
        self.record("sub", bits, A, D, R)

    def i_xadd(self, i, ops):
        a = self.prep(i, ops)
        bits = a[0][2]
        A, B, R = self.newtmp(), self.newtmp(), self.newtmp()
        self.w("uint32_t %s = %s, %s = %s;" % (A, self.rd(a[0]), B, self.rd(a[1])))
        self.w("uint32_t %s = (%s + %s)%s;" % (R, A, B, "" if bits == 32 else "&" + MASK[bits]))
        self.flags_add(bits, A, B, R)
        self.wr(a[1], A)
        self.wr(a[0], R)
        self.record("add", bits, A, B, R)

    def locked(self, i, m):
        """lock-prefixed RMW on memory -> host atomics"""
        ops = i.operands
        bits = ops[0].size * 8
        if bits != 32:
            raise Unsupported("lock %d-bit" % bits)
        ea = self.newtmp()
        self.w("uint32_t %s = %s;" % (ea, self.addr(i, ops[0])))
        P = "(uint32_t*)(M+%s)" % ea
        O, R = self.newtmp(), self.newtmp()
        if m in ("inc", "dec"):
            fn = "__atomic_fetch_add" if m == "inc" else "__atomic_fetch_sub"
            self.w("uint32_t %s = %s(%s, 1u, __ATOMIC_SEQ_CST); uint32_t %s = %s %s 1u;" % (O, fn, P, R, O, "+" if m == "inc" else "-"))
            self.flags_common(32, R)
            if "of" in self.need:
                self.w("of = %s == 0x80000000u;" % (R if m == "inc" else O))
            self.record("res", 32, r=R)
            return
        src = self.rdreg(i.reg_name(ops[1].reg)) if ops[1].type == X.X86_OP_REG else h(ops[1].imm) + "u"
        if m in ("add", "sub", "or", "and", "xor", "xadd"):
            fn = {"add": "add", "xadd": "add", "sub": "sub", "or": "or", "and": "and", "xor": "xor"}[m]
            B = self.newtmp()
            self.w("uint32_t %s = %s; uint32_t %s = __atomic_fetch_%s(%s, %s, __ATOMIC_SEQ_CST);" % (B, src, O, fn, P, B))
            op = {"add": "+", "sub": "-", "or": "|", "and": "&", "xor": "^"}[fn]
            self.w("uint32_t %s = %s %s %s;" % (R, O, op, B))
            if fn == "add":
                self.flags_add(32, O, B, R)
                self.record("add", 32, O, B, R)
            elif fn == "sub":
                self.flags_sub(32, O, B, R)
                self.record("sub", 32, O, B, R)
            else:
                self.flags_logic(32, R)
                self.record("logic", 32, r=R)
            if m == "xadd":
                self.wrreg(i.reg_name(ops[1].reg), O)
            return
        if m == "xchg":
            self.w("uint32_t %s = __atomic_exchange_n(%s, %s, __ATOMIC_SEQ_CST);" % (O, P, src))
            self.wrreg(i.reg_name(ops[1].reg), O)
            return
        if m == "cmpxchg":
            self.w("uint32_t %s = eax; uint32_t %s = %s;" % (O, R, O))
            self.w("zf = __atomic_compare_exchange_n(%s, &%s, %s, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);" % (P, R, src))
            self.w("if (!zf) eax = %s;" % R)
            self.w("fa = %s; fb = %s; fr = %s - %s; cf = fa < fb; sf = fr >> 31; of = ((fa^fb)&(fa^fr))>>31; pf = PARITY(fr);" % (O, R, O, R))
            self.last = ("sub", 32)
            return
        raise Unsupported("lock " + m)


    # ------------------------------------------------------------ MMX
    MMX_BIN = {"paddb", "paddw", "paddd", "paddsb", "paddsw", "paddusb", "paddusw", "psubb", "psubw", "psubd",
               "psubsb", "psubsw", "psubusb", "psubusw", "pmullw", "pmulhw", "pmulhuw", "pmaddwd", "pcmpeqb",
               "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd", "pand", "pandn", "por", "pxor", "pavgb",
               "pavgw", "pmaxub", "pminub", "pmaxsw", "pminsw", "psadbw", "punpcklbw", "punpcklwd", "punpckldq",
               "punpckhbw", "punpckhwd", "punpckhdq", "packuswb", "packsswb", "packssdw"}
    MMX_SHIFT = {"psllw": (2, 0), "pslld": (4, 0), "psllq": (8, 0), "psrlw": (2, 1), "psrld": (4, 1),
                 "psrlq": (8, 1), "psraw": (2, 2), "psrad": (4, 2)}

    def mmsrc(self, i, op):
        if op.type == X.X86_OP_REG:
            r = i.reg_name(op.reg)
            if r.startswith("mm"):
                return "c->mm[%s]" % r[2:]
            return "(uint64_t)%s" % self.rdreg(r)
        if op.type == X.X86_OP_IMM:
            return "%du" % (op.imm & 0xFF)
        a = self.addr(i, op)
        return "RD64(%s)" % a if op.size == 8 else "(uint64_t)RD32(%s)" % a

    def mmx(self, i, m, ops):
        d = ops[0]
        dreg = i.reg_name(d.reg) if d.type == X.X86_OP_REG else None
        dst = "c->mm[%s]" % dreg[2:] if dreg and dreg.startswith("mm") else None
        if m in self.MMX_BIN:
            self.w("%s = mmx_%s(%s, %s);" % (dst, m, dst, self.mmsrc(i, ops[1])))
        elif m in self.MMX_SHIFT:
            size, kind = self.MMX_SHIFT[m]
            self.w("%s = mmx_shift(%s, %s, %d, %d);" % (dst, dst, self.mmsrc(i, ops[1]), size, kind))
        elif m in ("movq", "movntq", "movd"):
            if dst:
                v = self.mmsrc(i, ops[1])
                if m == "movd" and ops[1].type == X.X86_OP_MEM:
                    v = "(uint64_t)RD32(%s)" % self.addr(i, ops[1])
                self.w("%s = %s;" % (dst, v))
            else:
                src = "c->mm[%s]" % i.reg_name(ops[1].reg)[2:]
                if d.type == X.X86_OP_MEM:
                    if m == "movd":
                        self.w("WR32(%s, (uint32_t)%s);" % (self.addr(i, d), src))
                    else:
                        self.w("WR64(%s, %s);" % (self.addr(i, d), src))
                else:
                    self.wrreg(dreg, "(uint32_t)%s" % src)
        elif m == "pshufw":
            self.w("%s = mmx_pshufw(%s, %du);" % (dst, self.mmsrc(i, ops[1]), ops[2].imm & 0xFF))
        elif m == "pmovmskb":
            self.wrreg(dreg, "mmx_pmovmskb(c->mm[%s])" % i.reg_name(ops[1].reg)[2:])
        elif m == "pextrw":
            self.wrreg(dreg, "(uint32_t)((c->mm[%s] >> (16 * (%d & 3))) & 0xFFFF)" % (i.reg_name(ops[1].reg)[2:], ops[2].imm))
        elif m == "pinsrw":
            k = (ops[2].imm & 3) * 16
            v = self.mmsrc(i, ops[1])
            self.w("%s = (%s & ~(0xFFFFull << %d)) | ((%s & 0xFFFFull) << %d);" % (dst, dst, k, v, k))
        else:
            raise Unsupported("mmx " + m)

    # ------------------------------------------------------------ strings
    def string_op(self, i, m, pre):
        base, sz = m[:-1], {"b": 1, "w": 2, "d": 4}[m[-1]]
        bits = sz * 8
        rep = "rep" in pre or "repe" in pre or "repz" in pre
        repne = "repne" in pre or "repnz" in pre
        D = "(df ? (uint32_t)-%d : %du)" % (sz, sz)
        acc = {1: "(eax&0xFFu)", 2: "(eax&0xFFFFu)", 4: "eax"}[sz]
        if base == "movs":
            if rep:
                self.w("REP_MOVS(%d);" % sz)
            else:
                self.w("WR%d(edi, RD%d(esi)); esi += %s; edi += %s;" % (bits, bits, D, D))
            return
        if base == "stos":
            if rep:
                self.w("REP_STOS(%d);" % sz)
            else:
                self.w("WR%d(edi, %s); edi += %s;" % (bits, acc, D))
            return
        if base == "lods":
            if rep:
                raise Unsupported("rep lods")
            self.wrreg({1: "al", 2: "ax", 4: "eax"}[sz], "RD%d(esi)" % bits)
            self.w("esi += %s;" % D)
            return
        if base in ("scas", "cmps"):
            if base == "scas":
                lhs, rhs, step = acc, "RD%d(edi)" % bits, "edi += %s;" % D
            else:
                lhs, rhs, step = "RD%d(esi)" % bits, "RD%d(edi)" % bits, "esi += %s; edi += %s;" % (D, D)
            body = "fa = %s; fb = %s; fr = (fa - fb)%s; %s" % (lhs, rhs, "" if bits == 32 else "&" + MASK[bits], step)
            looped = rep or repne
            if looped:
                stop = "fr == 0" if repne else "fr != 0"
                RAN = self.newtmp()
                self.w("uint32_t %s = ecx != 0;" % RAN)
                self.w("while (ecx) { %s ecx--; if (%s) break; }" % (body, stop))
            else:
                self.w(body)
            fl = []
            n = self.need
            if "cf" in n:
                fl.append("cf = fa < fb;")
            if "zf" in n:
                fl.append("zf = fr == 0;")
            if "sf" in n:
                fl.append("sf = (fr>>%d)&1u;" % (bits - 1))
            if "of" in n:
                fl.append("of = (((fa^fb)&(fa^fr))>>%d)&1u;" % (bits - 1))
            if "pf" in n:
                fl.append("pf = PARITY(fr);")
            if fl:
                if looped:  # flags only change if at least one iteration ran
                    self.w("if (%s) { %s }" % (RAN, " ".join(fl)))
                else:
                    self.w(" ".join(fl))
            self.last = None if looped else ("sub", bits)
            return
        raise Unsupported("string " + m)

    # ------------------------------------------------------------ x87
    def x87(self, i):
        b = list(i.bytes)
        k = 0
        while b[k] in (0x66, 0x26, 0x2E, 0x36, 0x3E, 0x64, 0x65, 0x9B):
            k += 1
        op = b[k]
        modrm = b[k + 1]
        mod, reg, rm = modrm >> 6, (modrm >> 3) & 7, modrm & 7
        mem = None
        if mod != 3:
            mops = [o for o in i.operands if o.type == X.X86_OP_MEM]
            if not mops:
                raise Unsupported("x87 mem operand")
            ea = self.newtmp()
            self.w("uint32_t %s = %s;" % (ea, self.addr(i, mops[0])))
            mem = ea
        W = self.w
        ARITH = ["+", "*", "cmp", "cmpp", "-", "-r", "/", "/r"]

        def arith(dst, src, o):
            if o == "+":
                W("%s = %s + %s;" % (dst, dst, src))
            elif o == "*":
                W("%s = %s * %s;" % (dst, dst, src))
            elif o == "-":
                W("%s = %s - %s;" % (dst, dst, src))
            elif o == "-r":
                W("%s = %s - %s;" % (dst, src, dst))
            elif o == "/":
                W("%s = %s / %s;" % (dst, dst, src))
            elif o == "/r":
                W("%s = %s / %s;" % (dst, src, dst))

        def fcom(x, y):
            W("FCOM(%s, %s);" % (x, y))

        if mod != 3:
            if op in (0xD8, 0xDC, 0xDA, 0xDE):
                if op == 0xD8:
                    src = "RDF32(%s)" % mem
                elif op == 0xDC:
                    src = "RDF64(%s)" % mem
                elif op == 0xDA:
                    src = "(double)(int32_t)RD32(%s)" % mem
                else:
                    src = "(double)(int16_t)RD16(%s)" % mem
                o = ARITH[reg]
                if o in ("cmp", "cmpp"):
                    fcom("ST(0)", src)
                    if o == "cmpp":
                        W("FPOP();")
                else:
                    arith("ST(0)", src, o)
                return
            if op == 0xD9:
                if reg == 0:
                    W("FPUSH(RDF32(%s));" % mem)
                elif reg == 2:
                    W("WRF32(%s, ST(0));" % mem)
                elif reg == 3:
                    W("WRF32(%s, ST(0)); FPOP();" % mem)
                elif reg == 5:
                    W("c->fpu_cw = RD16(%s);" % mem)
                elif reg == 7:
                    W("WR16(%s, c->fpu_cw);" % mem)
                elif reg == 6:
                    W("rt_fnstenv(c, %s, top, FSW());" % mem)
                elif reg == 4:
                    W("rt_fldenv(c, %s);" % mem)
                else:
                    raise Unsupported("D9 /%d" % reg)
                return
            if op == 0xDB:
                if reg == 0:
                    W("FPUSH((double)(int32_t)RD32(%s));" % mem)
                elif reg in (1, 2, 3):
                    v = "FIST32(c, ST(0))" if reg != 1 else "FIST32T(ST(0))"
                    W("WR32(%s, %s);%s" % (mem, v, " FPOP();" if reg != 2 else ""))
                elif reg == 5:
                    W("FPUSH(rt_f80_load(M + %s));" % mem)
                elif reg == 7:
                    W("rt_f80_store(M + %s, ST(0)); FPOP();" % mem)
                else:
                    raise Unsupported("DB /%d" % reg)
                return
            if op == 0xDD:
                if reg == 0:
                    W("FPUSH(RDF64(%s));" % mem)
                elif reg == 1:
                    W("WR64(%s, FIST64T(ST(0))); FPOP();" % mem)
                elif reg == 2:
                    W("WRF64(%s, ST(0));" % mem)
                elif reg == 3:
                    W("WRF64(%s, ST(0)); FPOP();" % mem)
                elif reg == 7:
                    W("WR16(%s, FSW());" % mem)
                elif reg == 6:
                    W("rt_fnsave(c, %s, top, FSW()); top = 0;" % mem)
                elif reg == 4:
                    W("rt_frstor(c, %s); top = c->fpu_top;" % mem)
                else:
                    raise Unsupported("DD /%d" % reg)
                return
            if op == 0xDF:
                if reg == 0:
                    W("FPUSH((double)(int16_t)RD16(%s));" % mem)
                elif reg in (1, 2, 3):
                    v = "FIST16(c, ST(0))" if reg != 1 else "FIST16T(ST(0))"
                    W("WR16(%s, %s);%s" % (mem, v, " FPOP();" if reg != 2 else ""))
                elif reg == 5:
                    W("FPUSH((double)(int64_t)RD64(%s));" % mem)
                elif reg == 7:
                    W("WR64(%s, FIST64(c, ST(0))); FPOP();" % mem)
                else:
                    raise Unsupported("DF /%d" % reg)
                return
            raise Unsupported("x87 mem op %02X" % op)

        # register forms
        sti = "ST(%d)" % rm
        if op == 0xD8:
            o = ARITH[reg]
            if o == "cmp":
                fcom("ST(0)", sti)
            elif o == "cmpp":
                fcom("ST(0)", sti)
                W("FPOP();")
            else:
                W("{ double s_ = %s; %s }" % (sti, self.capture(lambda: arith("ST(0)", "s_", o))))
            return
        if op == 0xDC or op == 0xDE:
            # DC: st(i) = st(i) op st0 ; DE: same then pop.  reg 4: subr, 5: sub, 6: divr, 7: div
            o = {0: "+", 1: "*", 4: "-r", 5: "-", 6: "/r", 7: "/"}.get(reg)
            if op == 0xDE and modrm == 0xD9:
                fcom("ST(0)", "ST(1)")
                W("FPOP(); FPOP();")
                return
            if o is None:
                if reg in (2, 3):
                    fcom("ST(0)", sti)
                    if reg == 3 or op == 0xDE:
                        W("FPOP();")
                    return
                raise Unsupported("x87 %02X %02X" % (op, modrm))
            W("{ double s_ = ST(0); %s }" % self.capture(lambda: arith(sti, "s_", o)))
            if op == 0xDE:
                W("FPOP();")
            return
        if op == 0xD9:
            if 0xC0 <= modrm <= 0xC7:
                W("{ double v_ = %s; FPUSH(v_); }" % sti)
            elif 0xC8 <= modrm <= 0xCF:
                W("{ double v_ = ST(0); ST(0) = %s; %s = v_; }" % (sti, sti))
            elif 0xD8 <= modrm <= 0xDF:
                W("%s = ST(0); FPOP();" % sti)
            else:
                t = {
                    0xD0: "",
                    0xE0: "ST(0) = -ST(0);",
                    0xE1: "ST(0) = fabs(ST(0));",
                    0xE4: "FCOM(ST(0), 0.0);",
                    0xE5: "FXAM(ST(0));",
                    0xE8: "FPUSH(1.0);",
                    0xE9: "FPUSH(3.321928094887362347870);",
                    0xEA: "FPUSH(1.442695040888963407360);",
                    0xEB: "FPUSH(3.141592653589793238463);",
                    0xEC: "FPUSH(0.301029995663981195214);",
                    0xED: "FPUSH(0.693147180559945309417);",
                    0xEE: "FPUSH(0.0);",
                    0xF0: "ST(0) = exp2(ST(0)) - 1.0;",
                    0xF1: "ST(1) = ST(1) * log2(ST(0)); FPOP();",
                    0xF2: "ST(0) = tan(ST(0)); FPUSH(1.0); fc2 = 0;",
                    0xF3: "ST(1) = atan2(ST(1), ST(0)); FPOP();",
                    0xF4: "{ int e_; double m_ = frexp(ST(0), &e_); ST(0) = (double)(e_ - 1); FPUSH(m_ * 2.0); }",
                    0xF5: "ST(0) = remainder(ST(0), ST(1)); fc2 = 0;",
                    0xF6: "top = (top - 1) & 7;",
                    0xF7: "top = (top + 1) & 7;",
                    0xF8: "ST(0) = fmod(ST(0), ST(1)); fc2 = 0;",
                    0xF9: "ST(1) = ST(1) * log2(ST(0) + 1.0); FPOP();",
                    0xFA: "ST(0) = sqrt(ST(0));",
                    0xFB: "{ double v_ = ST(0); ST(0) = sin(v_); FPUSH(cos(v_)); fc2 = 0; }",
                    0xFC: "ST(0) = FROUND(c, ST(0));",
                    0xFD: "ST(0) = ldexp(ST(0), (int)trunc(ST(1)));",
                    0xFE: "ST(0) = sin(ST(0)); fc2 = 0;",
                    0xFF: "ST(0) = cos(ST(0)); fc2 = 0;",
                }.get(modrm)
                if t is None:
                    raise Unsupported("D9 %02X" % modrm)
                if t:
                    W(t)
            return
        if op == 0xDA:
            if modrm == 0xE9:
                fcom("ST(0)", "ST(1)")
                W("FPOP(); FPOP();")
                return
            cc = {0: "cf", 1: "zf", 2: "(cf|zf)", 3: "pf"}[reg] if reg < 4 else None
            if cc is None:
                raise Unsupported("DA %02X" % modrm)
            W("if (%s) ST(0) = %s;" % (cc, sti))
            return
        if op == 0xDB:
            if modrm in (0xE2,):
                W("fc0 = fc1 = fc2 = fc3 = 0;")
                return
            if modrm == 0xE3:
                W("top = 0; c->fpu_cw = 0x37F; fc0 = fc1 = fc2 = fc3 = 0;")
                return
            if 0xE8 <= modrm <= 0xF7:
                W("FCOMI(ST(0), %s);" % sti)
                self.clobber_flags()
                return
            if reg < 4:
                cc = {0: "!cf", 1: "!zf", 2: "!(cf|zf)", 3: "!pf"}[reg]
                W("if (%s) ST(0) = %s;" % (cc, sti))
                return
            raise Unsupported("DB %02X" % modrm)
        if op == 0xDD:
            if reg == 0:
                return  # ffree
            if reg == 2:
                W("%s = ST(0);" % sti)
                return
            if reg == 3:
                W("%s = ST(0); FPOP();" % sti)
                return
            if reg in (4, 5):
                fcom("ST(0)", sti)
                if reg == 5:
                    W("FPOP();")
                return
            raise Unsupported("DD %02X" % modrm)
        if op == 0xDF:
            if modrm == 0xE0:
                W("eax = (eax&0xFFFF0000u) | FSW();")
                return
            if 0xE8 <= modrm <= 0xF7:
                W("FCOMI(ST(0), %s); FPOP();" % sti)
                self.clobber_flags()
                return
            if reg == 0:
                W("FPOP();")  # ffreep
                return
            raise Unsupported("DF %02X" % modrm)
        raise Unsupported("x87 %02X %02X" % (op, modrm))


def insn_reg_is_simd(i, op):
    if op.type == X.X86_OP_REG:
        n = i.reg_name(op.reg)
        return n.startswith("xmm") or (n.startswith("mm") and n[2:].isdigit())
    return False


def insn_reg_is_mmx(i, op):
    if op.type == X.X86_OP_REG:
        n = i.reg_name(op.reg)
        return n.startswith("mm") and n[2:].isdigit()
    return False


def insn_reg_is_xmm(i, op):
    return op.type == X.X86_OP_REG and i.reg_name(op.reg).startswith("xmm")


def ops_simd(i):
    return any(insn_reg_is_simd(i, o) for o in i.operands)
