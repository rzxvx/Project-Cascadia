"""cdis.py CACHE LO HI -- Thumb disassembly of a dyld-cache range, literals and PC-relative strings resolved."""
import sys, struct, mmap
from capstone import Cs, CS_ARCH_ARM, CS_MODE_THUMB, CsError
from capstone.arm import ARM_OP_MEM, ARM_OP_IMM, ARM_OP_REG, ARM_REG_PC
f = open(sys.argv[1], "rb"); D = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
mo, mc = struct.unpack_from("<2I", D, 16)
maps = [struct.unpack_from("<QQQ", D, mo + 32 * i) for i in range(mc)]
def a2o(a):
    for ma, s, o in maps:
        if ma <= a < ma + s: return a - ma + o
def rd(a):
    o = a2o(a); return None if o is None else struct.unpack_from("<I", D, o)[0]
def cstr(a):
    o = a2o(a)
    if o is None: return None
    s = D[o:o + 70].split(b"\0")[0]
    return s.decode("latin1") if len(s) > 2 and all(32 <= c < 127 or c in (9, 10) for c in s) else None
syms = {}
for line in open(sys.argv[4]) if len(sys.argv) > 4 else []:
    a, n = line.split(None, 1); syms[int(a, 16) & ~1] = n.strip()
lo, hi = int(sys.argv[2], 16), int(sys.argv[3], 16)
md = Cs(CS_ARCH_ARM, CS_MODE_THUMB); md.detail = True; md.skipdata = True
pend = {}
o = a2o(lo)
for i in md.disasm(D[o:o + hi - lo], lo):
    if i.address in syms: print("\n%s:" % syms[i.address])
    note = ""
    try: ops = i.operands
    except CsError: ops = []
    m = i.mnemonic
    if m.startswith("ldr") and len(ops) == 2 and ops[1].type == ARM_OP_MEM and ops[1].mem.base == ARM_REG_PC:
        a = ((i.address + 4) & ~3) + ops[1].mem.disp; v = rd(a)
        if v is not None: pend[ops[0].reg] = v; note = "=%08x" % v
    elif m.startswith("movw") and len(ops) == 2 and ops[1].type == ARM_OP_IMM: pend[ops[0].reg] = ops[1].imm
    elif m.startswith("movt") and len(ops) == 2 and ops[0].reg in pend:
        pend[ops[0].reg] = (pend[ops[0].reg] & 0xffff) | (ops[1].imm << 16)
    elif m == "add" and len(ops) == 2 and ops[1].type == ARM_OP_REG and ops[1].reg == ARM_REG_PC and ops[0].reg in pend:
        t = (pend.pop(ops[0].reg) + i.address + 4) & 0xffffffff
        s = cstr(t); v = rd(t)
        note = "-> %08x %s" % (t, repr(s) if s else ("[%08x]" % v if v is not None else ""))
    elif m in ("bl", "blx", "b", "b.w") and ops and ops[0].type == ARM_OP_IMM:
        t = ops[0].imm; note = "-> " + syms.get(t & ~1, "%08x" % t)
    print("%08x: %-8s %-34s %s" % (i.address, m, i.op_str, note))
