"""Control-flow analysis: function discovery, jump tables, noreturn detection.

A "function" here is the set of instructions reachable from an entry point
through jumps (calls are assumed to return).  Code shared between functions
is simply translated into each of them, which is always semantically correct
for static recompilation.  A jump to another known entry becomes a tail call.
"""
import struct

from capstone import Cs, CS_ARCH_X86, CS_MODE_32
from capstone import x86_const as X

from modules import NORETURN_IMPORTS

JCC = {
    X.X86_INS_JO, X.X86_INS_JNO, X.X86_INS_JB, X.X86_INS_JAE, X.X86_INS_JE, X.X86_INS_JNE,
    X.X86_INS_JBE, X.X86_INS_JA, X.X86_INS_JS, X.X86_INS_JNS, X.X86_INS_JP, X.X86_INS_JNP,
    X.X86_INS_JL, X.X86_INS_JGE, X.X86_INS_JLE, X.X86_INS_JG,
    X.X86_INS_JECXZ, X.X86_INS_LOOP, X.X86_INS_LOOPE, X.X86_INS_LOOPNE,
}
TRAPS = {X.X86_INS_INT3, X.X86_INS_HLT, X.X86_INS_UD2, X.X86_INS_INT, X.X86_INS_INTO,
         X.X86_INS_IRETD, X.X86_INS_IRET, X.X86_INS_RETF, X.X86_INS_INT1}


class Decoder:
    def __init__(self, image):
        self.img = image
        self.md = Cs(CS_ARCH_X86, CS_MODE_32)
        self.md.detail = True
        self.cache = {}

    def get(self, a):
        if a in self.cache:
            return self.cache[a]
        insn = None
        if self.img.in_code(a):
            b = self.img.read(a, 16) or self.img.read(a, self.img.base + self.img.size - a)
            if b:
                for i in self.md.disasm(b, a, 1):
                    insn = i
        self.cache[a] = insn
        return insn


def imm_target(insn):
    op = insn.operands[0]
    if op.type == X.X86_OP_IMM:
        return op.imm & 0xFFFFFFFF
    return None


class Function:
    def __init__(self, entry):
        self.entry = entry
        self.insns = {}          # addr -> capstone insn (None = undecodable)
        self.labels = set()      # addresses that need a label
        self.tailcalls = set()   # direct jump targets that are other functions
        self.jumptables = {}     # jmp addr -> list of targets
        self.calls = set()       # direct call targets
        self.returns = False     # has a reachable ret / indirect tail jump
        self.noreturn_after = set()  # call addrs whose callee never returns


class ModuleAnalysis:
    def __init__(self, image, all_images):
        self.img = image
        self.images = all_images
        self.dec = Decoder(image)
        self.entries = set()
        self.jt_sites = set()          # addresses of dwords that belong to jump tables
        self.jumptables = {}           # jmp insn addr -> targets
        self.prev = {}                 # fallthrough predecessor map
        self.noreturn = set()
        self.functions = {}

    # ------------------------------------------------------------------
    def import_at(self, op):
        """If op is [disp] referencing an IAT slot of this image, return Import."""
        if op.type != X.X86_OP_MEM or op.mem.base or op.mem.index or op.mem.segment:
            return None
        return self.img.import_by_slot.get(op.mem.disp & 0xFFFFFFFF)

    def call_is_noreturn(self, insn):
        op = insn.operands[0]
        if op.type == X.X86_OP_IMM:
            return (op.imm & 0xFFFFFFFF) in self.noreturn
        imp = self.import_at(op)
        if imp is not None:
            return (imp.dll, imp.symbol) in NORETURN_IMPORTS
        return False

    def find_jumptable(self, insn):
        op = insn.operands[0]
        m = op.mem
        if not (m.base == 0 and m.index != 0 and m.scale == 4 and op.size == 4 and m.segment == 0):
            return None
        table = m.disp & 0xFFFFFFFF
        if not self.img.contains(table):
            return None
        idx = insn.reg_name(m.index)
        # walk back to find "cmp idx, N" / byte-table load
        bound = None
        btable = None
        negated = False
        a = insn.address
        steps = 0
        cur_idx = idx
        while steps < 12 and a in self.prev:
            a = self.prev[a]
            steps += 1
            p = self.dec.get(a)
            if p is None:
                break
            if p.id == X.X86_INS_NEG and p.operands[0].type == X.X86_OP_REG and same_reg(p.reg_name(p.operands[0].reg), cur_idx):
                negated = True
                continue
            if p.id in (X.X86_INS_MOVZX, X.X86_INS_MOV) and len(p.operands) == 2:
                d, s = p.operands
                if d.type == X.X86_OP_REG and s.type == X.X86_OP_MEM and s.size == 1 \
                        and same_reg(p.reg_name(d.reg), cur_idx) and s.mem.base and not s.mem.index:
                    btable = s.mem.disp & 0xFFFFFFFF
                    cur_idx = p.reg_name(s.mem.base)
                    continue
            if p.id in (X.X86_INS_CMP, X.X86_INS_AND) and len(p.operands) == 2:
                d, s = p.operands
                if d.type == X.X86_OP_REG and s.type == X.X86_OP_IMM and same_reg(p.reg_name(d.reg), cur_idx):
                    bound = s.imm & 0xFFFFFFFF
                    break
            # anything writing the index register before the cmp ends the search
            if p.id in JCC or p.id == X.X86_INS_JMP:
                continue
        count = None
        if bound is not None and bound < 4096:
            if btable is not None:
                bs = self.img.read(btable, bound + 1)
                if bs:
                    count = max(bs) + 1
            else:
                count = bound + 1
        targets = []
        if negated:
            # index runs 0, -1, ... -bound: the table lies before the displacement
            for k in range((bound + 1) if bound is not None and bound < 4096 else 64):
                site = table - 4 * k
                v = self.img.u32(site)
                if v is None or not self.img.in_code(v):
                    if bound is None:
                        break
                    continue
                if self.img.has_relocs and site not in self.img.reloc_sites:
                    continue
                targets.append(v)
                self.jt_sites.add(site)
            return targets or None
        limit = count if count is not None else 1024
        for k in range(limit):
            site = table + 4 * k
            v = self.img.u32(site)
            if v is None:
                break
            if count is None:
                if self.img.has_relocs and site not in self.img.reloc_sites:
                    break
                if not self.img.in_code(v):
                    break
            elif not self.img.in_code(v) or (self.img.has_relocs and site not in self.img.reloc_sites):
                continue   # unused slot of a bounded table (e.g. index 0 of memcpy's tables)
            targets.append(v)
            self.jt_sites.add(site)
        if not targets and count is None:
            # negative index (e.g. MSVC memcpy: TrailUpVec[ecx*4+16] with ecx in -4..-1):
            # the table ends right before the displacement
            for k in range(1, 65):
                site = table - 4 * k
                v = self.img.u32(site)
                if v is None or not self.img.in_code(v):
                    break
                if self.img.has_relocs and site not in self.img.reloc_sites:
                    break
                targets.append(v)
                self.jt_sites.add(site)
        return targets or None

    # ------------------------------------------------------------------
    def explore(self, entry, final):
        """Explore one function. If final, jumps to other entries become tail calls."""
        f = Function(entry)
        work = [entry]
        seen = set()
        while work:
            a = work.pop()
            while True:
                if a in seen:
                    break
                seen.add(a)
                insn = self.dec.get(a)
                f.insns[a] = insn
                if insn is None:
                    break
                nxt = a + insn.size
                iid = insn.id
                if iid in TRAPS:
                    break
                if iid == X.X86_INS_RET:
                    f.returns = True
                    break
                if iid == X.X86_INS_JMP:
                    t = imm_target(insn)
                    if t is not None:
                        if final and t in self.entries and t != entry:
                            f.tailcalls.add(t)
                        elif self.img.in_code(t):
                            f.labels.add(t)
                            work.append(t)
                        break
                    op = insn.operands[0]
                    if op.type == X.X86_OP_MEM:
                        if self.import_at(op) is not None:
                            f.returns = True
                            break
                        jt = self.jumptables.get(a)
                        if jt is None:
                            jt = self.find_jumptable(insn)
                            if jt:
                                self.jumptables[a] = jt
                        if jt:
                            f.jumptables[a] = jt
                            for t in jt:
                                f.labels.add(t)
                                work.append(t)
                            break
                    f.returns = True  # indirect tail jump
                    break
                if iid in JCC:
                    t = imm_target(insn)
                    if final and t in self.entries and t != entry:
                        f.tailcalls.add(t)
                    elif self.img.in_code(t):
                        f.labels.add(t)
                        work.append(t)
                    self.prev[nxt] = a
                    a = nxt
                    continue
                if iid == X.X86_INS_CALL:
                    t = imm_target(insn)
                    if t is not None and t != nxt and self.img.in_code(t):
                        f.calls.add(t)
                    if self.call_is_noreturn(insn):
                        f.noreturn_after.add(a)
                        break
                self.prev[nxt] = a
                a = nxt
        return f

    def reloc_code_targets(self):
        out = set()
        img = self.img
        if img.has_relocs:
            for site in img.reloc_sites:
                if site in self.jt_sites:
                    continue
                v = img.u32(site)
                if v is not None and img.in_code(v):
                    out.add(v)
        else:
            # no relocations: scan aligned dwords of non-code sections
            for s in img.sections:
                if s.is_code:
                    continue
                data = img.read(s.va, s.vsize) or b""
                for o in range(0, len(data) - 3, 4):
                    v = struct.unpack_from("<I", data, o)[0]
                    if img.in_code(v):
                        out.add(v)
        return out

    def code_immediates(self, funcs):
        """Code addresses used as immediates (push offset fn etc.), for images without relocs."""
        out = set()
        for f in funcs:
            for a, insn in f.insns.items():
                if insn is None or insn.id in JCC or insn.id in (X.X86_INS_JMP, X.X86_INS_CALL):
                    continue
                for op in insn.operands:
                    if op.type == X.X86_OP_IMM and self.img.in_code(op.imm & 0xFFFFFFFF):
                        out.add(op.imm & 0xFFFFFFFF)
        return out

    def run(self, extra=()):
        img = self.img
        seeds = set(img.exports.values()) | {img.entry} | {e for e in extra if img.in_code(e)}
        seeds = {s for s in seeds if img.in_code(s)}
        # phase 1: discover entries (calls + relocs) until fixpoint
        self.entries = set(seeds)
        explored = {}
        for _ in range(50):
            work = [e for e in self.entries if e not in explored]
            while work:
                e = work.pop()
                if e in explored:
                    continue
                f = self.explore(e, final=False)
                explored[e] = f
                for t in f.calls:
                    if t not in self.entries:
                        self.entries.add(t)
                        work.append(t)
            # rebuild the entry set from scratch: jump-table sites found meanwhile
            # must not keep their case labels alive as fake functions
            live = [explored[e] for e in self.entries]
            new = set(seeds)
            for f in live:
                new |= f.calls
            extra_t = self.reloc_code_targets()
            if not img.has_relocs:
                extra_t |= self.code_immediates(live)
            new |= {t for t in extra_t if self.dec.get(t) is not None}
            if new == self.entries:
                break
            self.entries = new
        # phase 2: final functions with noreturn fixpoint
        for _ in range(4):
            funcs = {e: self.explore(e, final=True) for e in sorted(self.entries)}
            nr = set()
            # a function is noreturn if it has no ret/indirect exit and all tail calls are noreturn
            changed = True
            while changed:
                changed = False
                for e, f in funcs.items():
                    if e in nr:
                        continue
                    if not f.returns and all(t in nr for t in f.tailcalls):
                        nr.add(e)
                        changed = True
            if nr == self.noreturn:
                break
            self.noreturn = nr
        # functions never "return" only because they loop forever are fine either way
        self.functions = funcs
        return funcs


def same_reg(a, b):
    fam = {
        "eax": "a", "ax": "a", "al": "a", "ah": "a",
        "ebx": "b", "bx": "b", "bl": "b", "bh": "b",
        "ecx": "c", "cx": "c", "cl": "c", "ch": "c",
        "edx": "d", "dx": "d", "dl": "d", "dh": "d",
        "esi": "si", "si": "si", "edi": "di", "di": "di",
        "ebp": "bp", "bp": "bp", "esp": "sp", "sp": "sp",
    }
    return fam.get(a, a) == fam.get(b, b)
