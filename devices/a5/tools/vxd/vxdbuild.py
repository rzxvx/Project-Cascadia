"""vxdbuild.py -- build a VXD390 H.264 slice command stream (reference model).

A clean-room description of what the iOS 8.4.1 AppleVXD390 builder
(0x80624038) emits per slice, written from its disassembly and checked word
for word against the emulator (vxdemu.py) on a corpus of streams.  It is the
model for the Linux driver's C builder (drivers/media/platform/apple/vxd).

The inputs are the three structures the kext's parser fills, kept with the
same byte layout so the C port can share it:

  pic   (0x100 bytes)  picture parameters
     +0    u16 width_mbs - 1           +2  u16 height_map_units - 1
     +4    u8  current DPB slot | 0x80 bottom field
     +5    u8  number of DPB entries   +6  u16 flags (see PF_*)
     +8/+9 u8  bit depth luma/chroma - 8
     +0xc  u8[16] DPB entries: buffer slot | 0x80 long term, 0x7f empty
     +0x1c s32 top POC, +0x20 s32 bottom POC
     +0x24 s32[16][2] DPB entries' top/bottom POC
     +0xa5 s8 chroma_qp_index_offset   +0xa6 s8 second_chroma_qp_index_offset
     +0xa8 s8 pic_init_qp_minus26      +0xd8 u8 direct_8x8_inference_flag
     +0xd9 u8 entropy_coding_mode_flag +0xdb u8 (0)
  slice (0x370 bytes)
     +4    u32 offset of the slice NAL in the bitstream buffer
     +8    u32 NAL size in bytes       +0xc u16 first_mb_in_slice
     +0x10 u16 bit offset of the slice data from the NAL header byte
     +0x12 u8  slice_type % 5          +0x13/+0x14 u8 luma/chroma log2 weight denom
     +0x15/+0x16 u8 num_ref_idx_l0/l1_active_minus1
     +0x17 s8  slice_alpha_c0_offset_div2, +0x18 s8 slice_beta_offset_div2
     +0x1a u8[32] RefPicList0 (DPB index | 0x80 bottom field, 0xff none)
     +0x3a u8[32] RefPicList1
     +0x5a s16[2][32][6] weights: luma w, luma o, cb w, cb o, cr w, cr o
     +0x35b s8 slice_qp_delta  +0x35d direct_spatial_mv_pred_flag
     +0x35e u8 (0)             +0x35f disable_deblocking_filter_idc
  scal  (0xe0 bytes) scaling lists: 6 x 16 (4x4) at +0, 2 x 64 (8x8) at +0x60

Buffers (device addresses) come in `bufs`:
  cur_y, cur_c, stride   output picture planes and row stride (bytes)
  cur_aux                the output picture's motion vector buffer
  ref[slot] = (y, c, aux) every picture buffer slot
  bits                   device address of the bitstream buffer
  intra                  512 KB intra prediction buffer
  ctx_a (0x10080000), ctx_b (0x10081000) the two context pages
"""
import struct

PF_FIELD, PF_MBAFF, PF_SEPCOLOUR = 1, 2, 4
PF_CHROMA_SHIFT = 4                      # 2 bits: chroma_format_idc
PF_REF, PF_CONSTR_INTRA, PF_WP = 0x40, 0x80, 0x100
PF_BIPRED_SHIFT = 9                      # 2 bits: weighted_bipred_idc
PF_ALWAYS, PF_FRAME_MBS_ONLY, PF_T8X8, PF_BIGPIC = 0x800, 0x1000, 0x2000, 0x4000

# 22 constant registers every slice starts with (0x08ec..0x0940).  Apple's
# values: they come from the firmware file (scripts/extract-vxd-firmware.py,
# format 2), not from this repository.  VXD_FW names another file.
def _const_regs():
    import os
    fw = os.environ.get("VXD_FW") or os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                                  "..", "..", "build", "firmware", "apple", "vxd390.fw")
    b = open(fw, "rb").read()
    if b[:8] != b"VXD390FW" or struct.unpack_from("<I", b, 8)[0] < 2:
        raise SystemExit("%s: not a format-2 VXD390FW file" % fw)
    off, = struct.unpack_from("<I", b, 0x34)
    nvlc, nconst = struct.unpack_from("<II", b, 0x74)
    return list(struct.unpack_from("<%dI" % nconst, b, off + nvlc))


CONST_REGS = _const_regs()
HW_SLICE_TYPE = [1, 2, 0, 0, 0]          # P, B, I, SP, SI -> hardware code
MC_CACHE_CONFIG = 0x00048004
DEADBEEF = 0xdeadbeef


def u8(b, o): return b[o]
def s8(b, o): return struct.unpack_from("b", b, o)[0]
def u16(b, o): return struct.unpack_from("<H", b, o)[0]
def s16(b, o): return struct.unpack_from("<h", b, o)[0]
def u32(b, o): return struct.unpack_from("<I", b, o)[0]
def s32(b, o): return struct.unpack_from("<i", b, o)[0]


def poc17(v):
    """POCs go out as 17-bit two's complement"""
    v &= 0xffffffff
    return (v & 0xffff) | ((v >> 15) & 0xffff0000)


class Stream:
    def __init__(self):
        self.w = []

    def regs(self, reg, vals):            # 0x1nnn rrrr: n consecutive registers
        self.w.append(0x10000000 | len(vals) << 16 | reg)
        self.w.extend(vals)

    def blk(self, addr, vals):            # 0x5nnn aaaa: n words to command block addr
        self.w.append(0x50000000 | len(vals) << 16 | addr)
        self.w.extend(v & 0xffffffff for v in vals)


def mbaff(F): return (F & PF_MBAFF) and not (F & PF_FIELD)


def build_slice(pic, slc, scal, nslice, bufs):
    """-> list of command words for one slice (the kext's per-slice stream)"""
    F = u16(pic, 6)
    w_mbs, h_mbs = u16(pic, 0) + 1, u16(pic, 2) + 1
    cur, ndpb = pic[4], pic[5]
    v = 3 if F & PF_ALWAYS else 0        # [ctx+0x44c]
    no_always = 0 if F & PF_ALWAYS else 1  # [ctx+0x4a4]
    st = slc[0x12]
    stype = st % 5
    # picture structure: 0 top field, 1 bottom field, 2 frame, 3 MBAFF frame
    if F & PF_FIELD:
        struc = 1 if cur & 0x80 else 0
    else:
        struc = 2 | ((F & PF_MBAFF) >> 1)
    lt = 0
    for i in range(ndpb):
        e = pic[0xc + i]
        if e & 0x7f != 0x7f:
            lt |= (e >> 7) << i
    r0a00 = ((((F & 0x800) << 7) ^ 0x40000) | v << 12 | no_always << 16 | 0x4000
             | (F >> 3) & 0x800 | pic[0xd8] << 10 | (F << 5) & 0x600
             | (w_mbs - 1) | (F >> 4) & 0x100)
    r0a04 = ((F >> 13) & 1 | pic[0xd9] << 2 | (F >> 6) & 2 | pic[0xdb] << 4
             | (F >> 1) & 0x300 | (pic[0xa5] << 16) & 0x1f0000 | (pic[0xa6] << 24) & 0x1f000000)
    fh = h_mbs // ((F & PF_FIELD) + 1)
    r0a08 = ((fh * w_mbs) << 16) - 0x10000 + (fh << 8) - 0x100
    r0a08 = (r0a08 | (F >> 3) & 8 | (F << 1) & 4 | (F & 1) << 1 | cur >> 7) & 0xffffffff
    # weights: explicit only for weighted P, or B with weighted_bipred_idc 1
    luma_denom, chroma_denom = slc[0x13], slc[0x14]
    nl0, nl1 = slc[0x15] & 0x1f, slc[0x16] & 0x1f
    if not ((F & PF_WP and stype == 0) or ((F & 0x600) == 0x200 and stype == 1)):
        luma_denom = chroma_denom = 5
        if stype == 2:
            nl0 = nl1 = 0
    first_mb = u16(slc, 0xc)
    mb_y, mb_x = divmod(first_mb, w_mbs)
    if F & PF_MBAFF and not F & PF_FIELD:
        mb_y <<= 1
    mbaddr = mb_y * w_mbs + mb_x
    mb_y2, mb_x2 = divmod(mbaddr, w_mbs)
    qp = s8(slc, 0x35b) + s8(pic, 0xa8) + 26
    alpha, beta = slc[0x17], slc[0x18]
    r0a0c = ((alpha << 24) & 0xf000000 | slc[0x35f] << 28 | slc[0x35d] << 31 | struc << 18
             | (beta & 0xf) << 20 | HW_SLICE_TYPE[st] << 16 | nslice | slc[0x35e] << 14) & 0xffffffff
    r0a10 = (slc[0x15] | slc[0x16] << 5 | qp << 10 | mb_x2 << 16 | mb_y2 << 24) & 0xffffffff
    picregs = [r0a00, r0a04, r0a08, r0a0c, r0a10]

    s = Stream()
    s.w = [0x90000000, 0, bufs["ctx_a"], 0, 0, 0, 0, 0]       # prologue, filled below
    s.w += [0xe0000410, bufs["ctx_b"]]
    s.regs(0x08ec, CONST_REGS)
    bitoff = u16(slc, 0x10)
    skip = bitoff >> 5
    n = u32(slc, 8) - 4 * skip
    s.w += [0xb0000001, bitoff & 31, n, 0xa0000000 | n, bufs["bits"] + u32(slc, 4) + 4 * skip]
    s.regs(0x080c, [0x11 if v == 3 else 1 | v << 3])
    s.regs(0x0a00, picregs)
    s.regs(0x0a18, [first_mb << 16])
    s.blk(0x0810, [0x11 if v == 3 else 1 | v << 3])
    s.blk(0x0ad8, picregs + [bufs["cur_aux"] or 0, lt])
    if v == 3:
        q = lambda o, n: list(struct.unpack_from("<%dI" % n, scal, o))
        s.blk(0x0700, q(0xa0, 16) + q(0x60, 16) + q(0, 4) + q(0x30, 4) + q(0x40, 4)
              + q(0x10, 4) + q(0x50, 4) + q(0x20, 4))
    if stype == 1:
        pocs = [poc17(s32(pic, 0x1c)), poc17(s32(pic, 0x20))]
        for i in range(ndpb):
            pocs += [poc17(s32(pic, 0x24 + 8 * i)), poc17(s32(pic, 0x28 + 8 * i))]
        s.blk(0x0a50, pocs)
        # colocated picture: RefPicList1[0]
        e = slc[0x3a]
        k = e & 0x7f
        if k > 15 or pic[0xc + k] & 0x7f == 0x7f or bufs["ref"].get(pic[0xc + k] & 0x7f) is None:
            col = [DEADBEEF, DEADBEEF]
        else:
            slot = pic[0xc + k] & 0x7f
            if F & PF_FIELD:
                bot = e >> 7
            else:
                ct, cb = s32(pic, 0x1c), s32(pic, 0x20)
                m = min(ct, cb)
                t, b = s32(pic, 0x24 + 8 * k), s32(pic, 0x28 + 8 * k)
                bot = 1 if abs(t - m) >= abs(b - m) else 0
            # (field bit, structure) of the colocated picture's record; frames are (0, 1).
            # Field and MBAFF streams are untested: the kext reads these from its
            # picture record (+4 bit 0, +0x14).
            info = bufs.get("col_info", {}).get(slot, (0, 1))
            col = [bot | (info[0] & 1) << 2 | (1 if info[1] != 1 else 0) << 4,
                   bufs["ref"][slot][2] or 0]
        inv = [0xff] * 32
        for i in range(31, -1, -1):
            b = slc[0x1a + i]
            if b != 0xff:
                inv[(b & 0x1f) | (b >> 3) & 0x10] = i
        words = col + list(struct.unpack("<8I", bytes(inv)))
        words += list(struct.unpack_from("<%dI" % ((slc[0x16] + 4) // 4), slc, 0x3a))
        s.blk(0x0af4, words)
    if stype <= 1:
        s.blk(0x0b3c, list(struct.unpack_from("<%dI" % ((slc[0x15] + 4) // 4), slc, 0x1a)))
    if ndpb:
        used = [0] * 32
        for i in range(nl0 + 1):
            if slc[0x1a + i] & 0x7f != 0x7f:
                used[slc[0x1a + i] & 0x7f] = 1
        for i in range(slc[0x16] + 1):
            if slc[0x3a + i] & 0x7f != 0x7f:
                used[slc[0x3a + i] & 0x7f] = 1
        words = []
        for i in range(ndpb):
            e = pic[0xc + i] & 0x7f
            r = bufs["ref"].get(e)
            if e == 0x7f or not used[i] or r is None:
                words += [DEADBEEF, DEADBEEF]
            else:
                words += [r[0], r[1]]
        s.blk(0x1100, words)
    if (F & PF_WP and stype == 0) or (F & 0x600 and stype == 1):
        nref = [slc[0x15], slc[0x16]]
        for l in range(2 if stype == 1 else 1):
            base = 0x5a + 0x180 * l
            words = []
            for i in range(nref[l] + 1):
                e = base + 12 * i
                words.append((u16(slc, e) & 0x1ff) | (u16(slc, e + 4) & 0x1ff) << 9
                             | (u16(slc, e + 8) << 18) & 0x7fc0000)
            words += [0] * (32 - len(words))
            offs = []
            for i in range(nref[l] + 1):
                e = base + 2 + 12 * i
                offs.append(slc[e] | (u16(slc, e + 4) & 0xff) << 8 | (u16(slc, e + 8) & 0xff) << 16)
            offs += [0] * (32 - len(offs))
            s.blk(0x1200 + 0x100 * l, words + offs)
    size = ((h_mbs << 16) - 0x1000 + (w_mbs << 4) - 1) & 0xffffffff   # (16h-1)<<12 | (16w-1)
    mode = (0x10210000 if v == 3 else 0x10010000 | v << 20) | (1 if no_always else 0) << 13 \
        | (F << 8) & 0x3000
    s.blk(0x1000, [size, size, mode, bufs["cur_y"], bufs["cur_c"], 0, bufs["intra"],
                   MC_CACHE_CONFIG, 0, luma_denom | chroma_denom << 4])
    w1400 = ((alpha << 8) & 0xf00 | (F << 16) & 0x800000 | slc[0x35f] << 12 | struc << 2
             | ((F >> 8) & 6 | (F >> 8) & 1) << 17 | (beta << 4) & 0xff | HW_SLICE_TYPE[st])
    s.blk(0x1400, [w1400])
    s.blk(0x103c, [0, bufs["stride"] & ~0x3f])
    s.w.append(0x60000000)
    # prologue: [1] the 0x1400 word, [4] first MB position and picture size in MBs
    s.w[1] = w1400
    s.w[4] = ((mb_x2 | mb_y2 << 8) << 16 | (((h_mbs >> (F & 1)) << 8) - 0x100) | (w_mbs - 1)) & 0xffffffff
    return s.w, mode


def job_flags(pic, nslice):
    """the job record's flags word (sent in the 0x81 message): 1 first slice,
    2 MBAFF/frame bit 1, 8 when picture flag 0x800 is clear"""
    F = u16(pic, 6)
    return (F & 2) | (1 if nslice == 0 else 0) | (0 if F & PF_ALWAYS else 8)
