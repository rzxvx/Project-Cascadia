"""h264fe.py -- H.264 decoding front end for the VXD390 (reference model).

Everything the hardware does not do itself: picture order counts, the DPB
(reference marking, sliding window, MMCO), reference list construction and
modification, explicit prediction weights and the scaling-list fallback rules
(H.264 8.2.1, 8.2.4, 8.2.5, 7.4.2.1.1).  For each slice it fills the three
structures vxdbuild.build_slice() takes.  Progressive (frame) coding only;
field pictures and MBAFF are refused.

DPB indices are buffer slots: a picture keeps its slot (0..15) as long as it
is in the DPB, so the indices the hardware writes into a picture's motion
vector buffer stay valid while that picture can be a colocated reference.

  python3 h264fe.py STREAM.h264    prints each picture's slot, POC and lists
"""
import struct, sys
import h264hdr as hh

FLAT16 = [16] * 16
FLAT64 = [16] * 64
DEF4_INTRA = [6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42]
DEF4_INTER = [10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34]
DEF8_INTRA = [6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23,
              25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 27, 27, 29, 29, 29, 29, 29, 29,
              29, 31, 31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42]
DEF8_INTER = [9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21,
              22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24, 24, 24, 24, 24, 25, 25, 25, 25, 25, 25,
              25, 27, 27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35]
DEFAULTS = [DEF4_INTRA] * 3 + [DEF4_INTER] * 3 + [DEF8_INTRA, DEF8_INTER]


def zigzag4():
    return [0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15]


ZIGZAG8 = [0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
           41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
           30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63]


def zigzag8():
    return ZIGZAG8


def resolve_lists(raw, fallback, is_sps):
    """raw: parser output (None = not present, "default" = use default, list =
    explicit, in zigzag scan order).  Returns 8 lists in zigzag order."""
    out = []
    for i in range(8):
        v = raw[i] if raw and i < len(raw) else None
        if v is None:
            if i in (0, 3, 6, 7):
                v = DEFAULTS[i] if is_sps else fallback[i]
            else:
                v = out[i - 1]
        elif v == "default":
            v = DEFAULTS[i]
        out.append(list(v))
    return out


class Pic:
    def __init__(self, **kw):
        self.__dict__.update(kw)

    def __repr__(self):
        return "Pic(slot %d fn %d poc %d %s)" % (self.slot, self.frame_num, self.poc,
                                                 "LT%d" % self.lt_idx if self.long_term else ("ST" if self.ref else "--"))


class Frontend:
    NSLOTS = 16

    def __init__(self):
        self.sps, self.pps = {}, {}
        self.dpb = []                       # Pic objects in the DPB (reference or waiting for output)
        self.prev_ref_poc_msb = self.prev_ref_poc_lsb = 0
        self.prev_frame_num_offset = self.prev_frame_num = 0
        self.prev_has_mmco5 = False
        self.max_lt_idx = None              # None = "no long-term frame indices"
        self.cur = None
        self.nslice = 0
        self.output = []                    # pictures in output order (for the test model)
        self.npics = 0

    # ---- parameter sets -------------------------------------------------
    def add_sps(self, s):
        self.sps[s["sps_id"]] = s

    def add_pps(self, p):
        self.pps[p["pps_id"]] = p

    # ---- picture order count (8.2.1), frames only ----------------------
    def poc(self, sps, h, idr):
        if sps["pic_order_cnt_type"] == 0:
            if idr:
                pmsb = plsb = 0
            elif self.prev_has_mmco5:
                pmsb, plsb = 0, self.prev_mmco5_top
            else:
                pmsb, plsb = self.prev_ref_poc_msb, self.prev_ref_poc_lsb
            mx = 1 << (sps["log2_max_pic_order_cnt_lsb_minus4"] + 4)
            lsb = h["pic_order_cnt_lsb"]
            if lsb < plsb and plsb - lsb >= mx // 2:
                msb = pmsb + mx
            elif lsb > plsb and lsb - plsb > mx // 2:
                msb = pmsb - mx
            else:
                msb = pmsb
            top = msb + lsb
            bot = top + h["delta_pic_order_cnt_bottom"]
            self._poc_msb, self._poc_lsb = msb, lsb
            return top, bot
        maxfn = 1 << (sps["log2_max_frame_num_minus4"] + 4)
        prev_off = 0 if self.prev_has_mmco5 else self.prev_frame_num_offset
        if idr:
            fno = 0
        elif self.prev_frame_num > h["frame_num"]:
            fno = prev_off + maxfn
        else:
            fno = prev_off
        self._fno = fno
        if sps["pic_order_cnt_type"] == 1:
            n = len(sps["offset_for_ref_frame"])
            absn = fno + h["frame_num"] if n else 0
            if h["nal_ref_idc"] == 0 and absn > 0:
                absn -= 1
            exp = 0
            if absn > 0:
                cyc, inc = (absn - 1) // n, (absn - 1) % n
                delta = sum(sps["offset_for_ref_frame"])
                exp = cyc * delta + sum(sps["offset_for_ref_frame"][:inc + 1])
            if h["nal_ref_idc"] == 0:
                exp += sps["offset_for_non_ref_pic"]
            top = exp + h["delta_pic_order_cnt"][0]
            bot = top + sps["offset_for_top_to_bottom_field"] + h["delta_pic_order_cnt"][1]
            return top, bot
        # type 2
        if idr:
            t = 0
        elif h["nal_ref_idc"] == 0:
            t = 2 * (fno + h["frame_num"]) - 1
        else:
            t = 2 * (fno + h["frame_num"])
        return t, t

    # ---- picture start ---------------------------------------------------
    def new_picture(self, h, sps, pps, nal_off):
        idr = h["nal_unit_type"] == 5
        if not sps["frame_mbs_only_flag"] or h["field_pic_flag"]:
            raise ValueError("interlaced streams are not supported")
        if idr:
            for p in self.dpb:
                p.ref = p.long_term = False
            self.flush_output()
            self.dpb = []
            self.max_lt_idx = None
        top, bot = self.poc(sps, h, idr)
        used = {p.slot for p in self.dpb}
        slot = next(i for i in range(self.NSLOTS) if i not in used)
        self.cur = Pic(slot=slot, frame_num=h["frame_num"], poc=min(top, bot), top=top, bot=bot,
                       ref=h["nal_ref_idc"] != 0, long_term=False, lt_idx=None, idr=idr,
                       nal_ref_idc=h["nal_ref_idc"], h=h, sps=sps, pps=pps, id=self.npics,
                       output_needed=True, mmco5=False)
        self.npics += 1
        self.nslice = 0

    def finish_picture(self):
        """reference marking (8.2.5) and the DPB update once all slices are decoded"""
        c = self.cur
        if c is None:
            return
        h, sps = c.h, c.sps
        if c.nal_ref_idc:
            if c.idr:
                if h.get("long_term_reference_flag"):
                    c.long_term, c.lt_idx, self.max_lt_idx = True, 0, 0
                else:
                    self.max_lt_idx = None
            elif h.get("adaptive_ref_pic_marking_mode_flag"):
                self.mmco(c, h["mmco"])
            else:
                self.sliding_window(sps)
        if c.mmco5:
            # after MMCO 5 the picture counts as frame_num 0 with POC relative to itself
            tmp = c.top
            c.top -= tmp
            c.bot -= tmp
            c.poc = min(c.top, c.bot)
            c.frame_num = 0
        # state for the next picture's POC
        if c.nal_ref_idc:
            if c.mmco5:
                self.prev_ref_poc_msb, self.prev_ref_poc_lsb = 0, c.top
            elif sps["pic_order_cnt_type"] == 0:
                self.prev_ref_poc_msb, self.prev_ref_poc_lsb = self._poc_msb, self._poc_lsb
        self.prev_has_mmco5 = c.mmco5
        self.prev_mmco5_top = c.top
        self.prev_frame_num = c.frame_num
        self.prev_frame_num_offset = 0 if c.mmco5 else getattr(self, "_fno", 0)
        self.dpb.append(c)
        self.bump(sps)
        self.cur = None

    def sliding_window(self, sps):
        maxref = max(sps["max_num_ref_frames"], 1)
        refs = [p for p in self.dpb if p.ref]
        if len(refs) >= maxref:
            st = [p for p in refs if not p.long_term]
            if st:
                v = min(st, key=lambda p: self.frame_num_wrap(p, sps))
                v.ref = False
        self.cur_is_short = True

    def frame_num_wrap(self, p, sps, cur_fn=None):
        maxfn = 1 << (sps["log2_max_frame_num_minus4"] + 4)
        cur_fn = self.cur.frame_num if cur_fn is None else cur_fn
        return p.frame_num - maxfn if p.frame_num > cur_fn else p.frame_num

    def mmco(self, c, ops):
        sps = c.sps
        for op, a in ops:
            if op == 1:                     # short-term -> unused
                pn = c.frame_num - (a[0] + 1)
                for p in self.dpb:
                    if p.ref and not p.long_term and self.frame_num_wrap(p, sps) == pn:
                        p.ref = False
            elif op == 2:                   # long-term -> unused
                for p in self.dpb:
                    if p.ref and p.long_term and p.lt_idx == a[0]:
                        p.ref = p.long_term = False
            elif op == 3:                   # short-term -> long-term idx
                pn = c.frame_num - (a[0] + 1)
                for p in self.dpb:
                    if p.ref and p.long_term and p.lt_idx == a[1]:
                        p.ref = p.long_term = False
                for p in self.dpb:
                    if p.ref and not p.long_term and self.frame_num_wrap(p, sps) == pn:
                        p.long_term, p.lt_idx = True, a[1]
            elif op == 4:                   # max long-term idx
                self.max_lt_idx = None if a[0] == 0 else a[0] - 1
                for p in self.dpb:
                    if p.ref and p.long_term and (self.max_lt_idx is None or p.lt_idx > self.max_lt_idx):
                        p.ref = p.long_term = False
            elif op == 5:                   # everything unused, max idx none
                for p in self.dpb:
                    p.ref = p.long_term = False
                self.max_lt_idx = None
                c.mmco5 = True
            elif op == 6:                   # current -> long-term idx
                for p in self.dpb:
                    if p.ref and p.long_term and p.lt_idx == a[0]:
                        p.ref = p.long_term = False
                c.long_term, c.lt_idx = True, a[0]

    # ---- output (bumping) --------------------------------------------------
    def reorder_depth(self, sps):
        if sps["profile_idc"] == 66 or sps.get("constraint_flags", 0) & 0x10 and sps["profile_idc"] in (77, 88, 100):
            return 0                        # baseline / constrained: no reordering
        return max(sps["max_num_ref_frames"], 1)

    def bump(self, sps):
        while True:
            waiting = [p for p in self.dpb if p.output_needed]
            if len(waiting) <= self.reorder_depth(sps):
                break
            p = min(waiting, key=lambda p: p.poc)
            p.output_needed = False
            self.output.append(p)
        self.dpb = [p for p in self.dpb if p.ref or p.output_needed]

    def flush_output(self):
        for p in sorted([p for p in self.dpb if p.output_needed], key=lambda p: p.poc):
            p.output_needed = False
            self.output.append(p)

    # ---- reference lists (8.2.4) ----------------------------------------------
    def ref_lists(self, h, sps):
        st = h["slice_type"]
        refs = [p for p in self.dpb if p.ref]
        short = [p for p in refs if not p.long_term]
        long_ = sorted([p for p in refs if p.long_term], key=lambda p: p.lt_idx)
        cur = self.cur
        if st in (0, 3):
            l0 = sorted(short, key=lambda p: -self.frame_num_wrap(p, sps)) + long_
            lists = [l0, []]
        elif st == 1:
            before = sorted([p for p in short if p.poc < cur.poc], key=lambda p: -p.poc)
            after = sorted([p for p in short if p.poc > cur.poc], key=lambda p: p.poc)
            l0 = before + after + long_
            l1 = after + before + long_
            if len(l1) > 1 and l1 == l0:
                l1[0], l1[1] = l1[1], l1[0]
            lists = [l0, l1]
        else:
            return [[], []]
        n = [h["num_ref_idx_l0_active_minus1"] + 1, h["num_ref_idx_l1_active_minus1"] + 1]
        maxfn = 1 << (sps["log2_max_frame_num_minus4"] + 4)
        for lx in (0, 1) if st == 1 else (0,):
            lst = lists[lx][:n[lx]]
            lst += [None] * (n[lx] - len(lst))
            pred = cur.frame_num
            idx = 0
            for idc, val in h["rplm"][lx]:
                if idc in (0, 1):
                    d = val + 1
                    pred = (pred - d) % maxfn if idc == 0 else (pred + d) % maxfn
                    pn = pred - maxfn if pred > cur.frame_num else pred
                    pic = next((p for p in short if self.frame_num_wrap(p, sps) == pn), None)
                    ok = lambda p: p is not None and not p.long_term and self.frame_num_wrap(p, sps) == pn
                else:
                    pic = next((p for p in long_ if p.lt_idx == val), None)
                    ok = lambda p, v=val: p is not None and p.long_term and p.lt_idx == v
                lst.insert(idx, pic)
                idx += 1
                rest = [p for p in lst[idx:] if not ok(p)]
                lst = lst[:idx] + rest
                lst = (lst + [None] * n[lx])[:n[lx]]
            lists[lx] = lst
        return lists

    # ---- struct filling ------------------------------------------------------
    def slice_structs(self, h, nal_off, nal_len):
        pps = self.pps[h["pps_id"]]
        sps = self.sps[pps["sps_id"]]
        if h["first_mb_in_slice"] == 0 or self.cur is None:
            self.finish_picture()
            self.new_picture(h, sps, pps, nal_off)
        c = self.cur
        l0, l1 = self.ref_lists(h, sps)
        pic = bytearray(0x100)
        struct.pack_into("<HH", pic, 0, sps["pic_width_in_mbs_minus1"], sps["pic_height_in_map_units_minus1"])
        pic[4] = c.slot
        F = 0x800
        F |= sps["separate_colour_plane_flag"] << 2 | sps["chroma_format_idc"] << 4
        F |= (h["nal_ref_idc"] != 0) << 6 | pps["constrained_intra_pred_flag"] << 7
        F |= pps["weighted_pred_flag"] << 8 | pps["weighted_bipred_idc"] << 9
        F |= sps["frame_mbs_only_flag"] << 12 | pps["transform_8x8_mode_flag"] << 13
        if sps["level_idc"] > 30 or sps["pic_width_in_mbs_minus1"] + 1 >= 81:
            F |= 0x4000
        struct.pack_into("<H", pic, 6, F)
        pic[8], pic[9] = sps["bit_depth_luma_minus8"], sps["bit_depth_chroma_minus8"]
        refs = [p for p in self.dpb if p.ref]
        n = max([p.slot + 1 for p in refs], default=0)
        pic[5] = n
        for i in range(16):
            pic[0xc + i] = 0xff if i >= n else 0x7f
        for p in refs:
            pic[0xc + p.slot] = p.slot | (0x80 if p.long_term else 0)
            struct.pack_into("<ii", pic, 0x24 + 8 * p.slot, p.top, p.bot)
        struct.pack_into("<ii", pic, 0x1c, c.top, c.bot)
        struct.pack_into("bbb", pic, 0xa5, pps["chroma_qp_index_offset"], pps["second_chroma_qp_index_offset"], 0)
        struct.pack_into("b", pic, 0xa8, pps["pic_init_qp_minus26"])
        pic[0xd8], pic[0xd9] = sps["direct_8x8_inference_flag"], pps["entropy_coding_mode_flag"]

        slc = bytearray(0x370)
        struct.pack_into("<IIIH", slc, 0, 0, nal_off, nal_len, h["first_mb_in_slice"])
        struct.pack_into("<H", slc, 0x10, h["header_bits_raw"])
        st = h["slice_type"]
        slc[0x12] = st
        slc[0x13] = slc[0x14] = 5
        slc[0x15], slc[0x16] = h["num_ref_idx_l0_active_minus1"], h["num_ref_idx_l1_active_minus1"]
        if st in (2, 4):
            slc[0x16] = 0
        if st != 1:
            slc[0x16] = 0
        struct.pack_into("bb", slc, 0x17, h["slice_alpha_c0_offset_div2"], h["slice_beta_offset_div2"])
        for i in range(32):
            slc[0x1a + i] = slc[0x3a + i] = 0xff
        for lx, lst in ((0, l0), (1, l1)):
            for i, p in enumerate(lst):
                slc[(0x1a, 0x3a)[lx] + i] = 0xff if p is None else p.slot
        if h["pwt"]:
            w = h["pwt"]
            ld, cd = w["luma_log2_weight_denom"], w.get("chroma_log2_weight_denom", 0)
            slc[0x13], slc[0x14] = ld, cd
            for lx in (0, 1):
                for i, e in enumerate(w["l"][lx]):
                    lw, lo = e["luma"] or (1 << ld, 0)
                    ch = e["chroma"] or [(1 << cd, 0), (1 << cd, 0)]
                    struct.pack_into("<6h", slc, 0x5a + 0x180 * lx + 12 * i, lw, lo, ch[0][0], ch[0][1], ch[1][0], ch[1][1])
        struct.pack_into("b", slc, 0x35b, h["slice_qp_delta"])
        slc[0x35d] = h.get("direct_spatial_mv_pred_flag", 0)
        slc[0x35f] = h["disable_deblocking_filter_idc"]

        sl = resolve_lists(sps["scaling_lists"], None, True) if sps["seq_scaling_matrix_present_flag"] \
            else [FLAT16] * 6 + [FLAT64] * 2
        if pps["pic_scaling_matrix_present_flag"]:
            # fall-back rule A (defaults) without an SPS matrix, rule B (the SPS lists) with one
            sl = resolve_lists(pps["scaling_lists"], sl, not sps["seq_scaling_matrix_present_flag"])
        scal = bytearray(0x200)
        z4, z8 = zigzag4(), zigzag8()
        for i in range(6):
            for k in range(16):
                scal[16 * i + z4[k]] = sl[i][k]
        for i in range(2):
            for k in range(64):
                scal[0x60 + 64 * i + z8[k]] = sl[6 + i][k]
        ns = self.nslice
        self.nslice += 1
        return bytes(pic), bytes(slc), bytes(scal), ns, c


def frames_4byte(data):
    """the way the emulator fed the kext: per frame, SEIs + slices with 4-byte lengths"""
    return hh.nals(data)


if __name__ == "__main__":
    data = open(sys.argv[1], "rb").read()
    fe = Frontend()
    for off, raw in hh.nals(data):
        t = raw[0] & 0x1f
        rbsp, removed = hh.unescape(raw)
        if t == 7:
            fe.add_sps(hh.parse_sps(rbsp))
        elif t == 8:
            fe.add_pps(hh.parse_pps(rbsp, fe.sps))
        elif t in (1, 5):
            h = hh.parse_slice(raw, rbsp, removed, fe.sps, fe.pps)
            pic, slc, scal, ns, c = fe.slice_structs(h, off, len(raw))
            print("pic %d slot %d poc %d st %d l0 %s l1 %s" % (c.id, c.slot, c.poc, h["slice_type"],
                  slc[0x1a:0x1a + slc[0x15] + 1].hex(), slc[0x3a:0x3a + slc[0x16] + 1].hex()))
    fe.finish_picture()
    fe.flush_output()
    print("output order:", [p.id for p in fe.output])
