"""vxdjob.py STREAM.h264 VLC.bin OUTDIR [REMOTEDIR] -- vxd-replay jobs from our own
H.264 front end (h264fe.py) and command builder (vxdbuild.py), no iOS code.

Device memory (decoder addresses), the layout the Linux driver uses:
  0x10000000  intra prediction buffer (512 KB)
  0x10080000  context page A (zero)        0x10081000  context page B: VLC table
  0x10082000  command streams, 0x1000 per slice of the current picture
  0x100a2000  bitstream: the current picture's NAL units, 256 KB
  0x100e2000  motion vector buffers, one per slot   } kept between jobs
  then        picture buffers, one per slot         }
Pictures: luma at +0, chroma at +stride * align16(H); stride = align64(W).
One job per slice; OUTDIR/map lists, per job, the picture it decodes, and
OUTDIR/order the pictures in output order.
"""
import os, struct, sys
here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
import h264hdr as hh, h264fe, vxdbuild as vb

data = open(sys.argv[1], "rb").read()
vlc = open(sys.argv[2], "rb").read()
out = sys.argv[3]
remote = sys.argv[4] if len(sys.argv) > 4 else "/root/vxdjobs/" + os.path.basename(out)
os.makedirs(out, exist_ok=True)

INTRA, CTXA, CTXB, CMD, BITS, MV0 = 0x10000000, 0x10080000, 0x10081000, 0x10082000, 0x100a2000, 0x100e2000
POOL_END = 0x10000000 + 0x300000          # vxd-replay's pool

fe = h264fe.Frontend()
# group NAL units into pictures as a driver sees them in its OUTPUT buffers
pics, cur = [], []
for off, raw in hh.nals(data):
    t = raw[0] & 0x1f
    if t in (1, 5) and raw[1] & 0x80 and cur and any(r[0] & 0x1f in (1, 5) for r in cur):
        pics.append(cur); cur = []
    cur.append(raw)
pics.append(cur)

jobs, maps, plan = [], [], []
geom = None
for pn, nalus in enumerate(pics):
    # this picture's bitstream buffer: NAL units, each preceded by a start code
    bits, slices = bytearray(), []
    for raw in nalus:
        t = raw[0] & 0x1f
        rbsp, removed = hh.unescape(raw)
        if os.environ.get("VXD_ALIGN", "1") == "1":
            bits += b"\0" * (-(len(bits) + 4) % 4)     # NAL header byte 4-byte aligned
        bits += b"\0\0\0\1"
        off = len(bits)
        bits += raw
        if t == 7:
            fe.add_sps(hh.parse_sps(rbsp))
        elif t == 8:
            fe.add_pps(hh.parse_pps(rbsp, fe.sps))
        elif t in (1, 5):
            h = hh.parse_slice(raw, rbsp, removed, fe.sps, fe.pps)
            slices.append((h, off, len(raw)))
    for h, off, ln in slices:
        pic, slc, scal, ns, c = fe.slice_structs(h, off, ln)
        if geom is None:
            sps = c.sps
            W, H = 16 * (sps["pic_width_in_mbs_minus1"] + 1), 16 * (sps["pic_height_in_map_units_minus1"] + 1)
            stride = (W + 63) & ~63
            nmbs = (W // 16) * (H // 16)
            mvsize = (nmbs * 128 + 0x41ff) & ~0xfff
            picsize = (stride * H * 3 // 2 + 0xfff) & ~0xfff
            nslot = 16 if os.environ.get("VXD_NOPOOL") else max(sps["max_num_ref_frames"], 1) + 2
            PIC0 = MV0 + nslot * mvsize
            assert os.environ.get("VXD_NOPOOL") or PIC0 + nslot * picsize <= POOL_END, "does not fit vxd-replay's 3 MB pool"
            geom = (W, H, stride)
            plan.append("keep %08x %08x" % (MV0, PIC0 + nslot * picsize))
        ref = {k: (PIC0 + k * picsize, PIC0 + k * picsize + stride * H, MV0 + k * mvsize) for k in range(nslot)}
        bufs = dict(ctx_a=CTXA, ctx_b=CTXB, intra=INTRA, bits=BITS - 0, stride=stride, ref=ref,
                    cur_y=ref[c.slot][0], cur_c=ref[c.slot][1], cur_aux=ref[c.slot][2])
        assert c.slot < nslot, "slot %d >= %d" % (c.slot, nslot)
        words, mode = vb.build_slice(pic, slc, scal, ns, bufs)
        flags = vb.job_flags(pic, ns)
        img = bytearray(BITS - 0x10000000 + len(bits) + 64)    # zero tail: the decoder reads ahead
        img[CTXB - 0x10000000:CTXB - 0x10000000 + len(vlc)] = vlc
        cmd = CMD + 0x1000 * ns
        struct.pack_into("<%dI" % len(words), img, cmd - 0x10000000, *words)
        img[BITS - 0x10000000:] = bits
        n = len(jobs)
        open(os.path.join(out, "j%d.img" % n), "wb").write(img)
        jflags = (0x4004 if n == 0 else 0x4000) | 0x10 | flags
        plan.append("job %s/j%d.img %08x %x %x %08x %08x %08x %x" % (remote, n, cmd, 4 * len(words), jflags, mode,
                                                                        ref[c.slot][0], ref[c.slot][1], H))
        jobs.append(n)
        maps.append(c.id)
fe.finish_picture()
fe.flush_output()
open(os.path.join(out, "plan"), "w").write("\n".join(plan) + "\n")
open(os.path.join(out, "map"), "w").write(" ".join(map(str, maps)) + "\n")
open(os.path.join(out, "order"), "w").write(" ".join(str(p.id) for p in fe.output) + "\n")
print("%d jobs, %d pictures, %dx%d stride %d" % (len(jobs), len(fe.output), geom[0], geom[1], geom[2]))
