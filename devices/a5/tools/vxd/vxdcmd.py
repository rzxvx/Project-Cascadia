"""vxdcmd.py PKL [REQ_DVA [N]] -- decode the command buffer of a submit vxdemu.py captured
(REQ_DVA: the submit's request buffer; N: use the snapshot taken at submit N)."""
import pickle, struct, sys
d = pickle.load(open(sys.argv[1], "rb")); DEV = 0xa0000000
mem = d["snaps"][int(sys.argv[3])] if len(sys.argv) > 3 else d["dev"]
def w(dva): return struct.unpack_from("<I", mem, dva - 0x10000000)[0]
def name(v):
    for i, (va, dva, size, out) in d["bufs"].items():
        if dva <= v < dva + max(size, 0x1000): return "  <buf#%d+%x>" % (i, v - dva)
    if v >> 24 in (0xdd, 0xee): return "  <MARKER %s#%d+%x>" % ("desc" if v >> 24 == 0xdd else "rec", (v >> 12) & 0xfff, v & 0xfff)
    return ""
hdr_dva = int(sys.argv[2], 16) if len(sys.argv) > 2 else 0x10182000
h = [w(hdr_dva + 4 * i) for i in range(0x58 // 4)]
print("job header @%08x:" % hdr_dva, " ".join("%08x" % x for x in h))
size, cmd = h[7], h[8]
print("command buffer %08x, %d bytes; +0x18 %08x%s" % (cmd, size, h[6], name(h[6])))
print("prologue:", " ".join("%08x" % w(cmd + 4 * i) for i in range(8)))
p, end = cmd + 0x20, cmd + size
while p < end:
    x = w(p); op = x >> 28
    if op == 1:
        n, reg = (x >> 16) & 0xfff, x & 0xffff
        vals = [w(p + 4 + 4 * i) for i in range(n)]
        print("%04x: REG  %04x x%d:" % (p - cmd, reg, n), " ".join("%08x%s" % (v, name(v)) for v in vals[:12]), "..." if n > 12 else "")
        p += 4 + 4 * n
    elif op == 5:
        n, a = (x >> 16) & 0xfff, x & 0xffff
        vals = [w(p + 4 + 4 * i) for i in range(n)]
        uniq = set(vals)
        print("%04x: BLK  %04x x%d:" % (p - cmd, a, n), ("all %08x" % vals[0]) if len(uniq) == 1 and n > 4 else " ".join("%08x%s" % (v, name(v)) for v in vals[:12]), "..." if n > 12 and len(uniq) > 1 else "")
        p += 4 + 4 * n
    elif op in (0xa, 0xe, 0x9, 0xb, 0x2, 0x6):
        print("%04x: OP%x  %08x %08x%s" % (p - cmd, op, x, w(p + 4), name(w(p + 4))))
        p += 8
    else:
        print("%04x: ?    %08x" % (p - cmd, x)); p += 4
