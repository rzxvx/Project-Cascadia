"""h264hdr.py -- minimal H.264 Annex B header parser (SPS, PPS, slice header).

Reference model for the VXD390 driver's in-kernel parser (same field names as
the spec).  Used to map the iOS kext's parsed structures to syntax elements
and to check the C port.

  python3 h264hdr.py STREAM.h264      prints every NAL's parsed header
"""
import sys


def nals(data):
    """Annex B -> list of (offset of the NAL header byte, raw NAL bytes)."""
    out, i, n = [], 0, len(data)
    starts = []
    while True:
        j = data.find(b"\x00\x00\x01", i)
        if j < 0:
            break
        starts.append(j + 3)
        i = j + 3
    for k, s in enumerate(starts):
        e = starts[k + 1] - 3 if k + 1 < len(starts) else n
        while e > s and data[e - 1] == 0:
            e -= 1
        out.append((s, data[s:e]))
    return out


def unescape(raw):
    """Remove emulation prevention bytes; return (rbsp, list of raw offsets of removed bytes)."""
    out, removed, z = bytearray(), [], 0
    for i, b in enumerate(raw):
        if z >= 2 and b == 3:
            removed.append(i)
            z = 0
            continue
        out.append(b)
        z = z + 1 if b == 0 else 0
    return bytes(out), removed


class Bits:
    def __init__(self, data):
        self.d, self.p = data, 0

    def u(self, n):
        v = 0
        for _ in range(n):
            v = (v << 1) | ((self.d[self.p >> 3] >> (7 - (self.p & 7))) & 1)
            self.p += 1
        return v

    def ue(self):
        z = 0
        while self.u(1) == 0:
            z += 1
        return (1 << z) - 1 + self.u(z)

    def se(self):
        k = self.ue()
        return (k + 1) // 2 if k & 1 else -(k // 2)

    def more_rbsp(self):
        # any bit set after the current position other than the final stop bit
        rest = self.d[self.p >> 3:]
        if not rest:
            return False
        last = len(self.d) - 1
        while last >= 0 and self.d[last] == 0:
            last -= 1
        stop = last * 8 + (7 - (self.d[last] & -self.d[last]).bit_length() + 1)
        return self.p < stop


def scaling_list(b, size):
    """-> the list in scan order, or "default" (useDefaultScalingMatrixFlag)"""
    last, nxt, out = 8, 8, []
    for j in range(size):
        if nxt:
            nxt = (last + b.se() + 256) % 256
            if j == 0 and nxt == 0:
                return "default"
        v = last if nxt == 0 else nxt
        out.append(v)
        last = v
    return out


def parse_sps(rbsp):
    b = Bits(rbsp)
    b.u(8)  # NAL header
    s = {"profile_idc": b.u(8), "constraint_flags": b.u(8), "level_idc": b.u(8), "sps_id": b.ue()}
    s.update(chroma_format_idc=1, separate_colour_plane_flag=0, bit_depth_luma_minus8=0,
             bit_depth_chroma_minus8=0, qpprime_y_zero_transform_bypass_flag=0,
             seq_scaling_matrix_present_flag=0, scaling_lists=None)
    if s["profile_idc"] in (100, 110, 122, 244, 44, 83, 86, 118, 128, 138, 139, 134, 135):
        s["chroma_format_idc"] = b.ue()
        if s["chroma_format_idc"] == 3:
            s["separate_colour_plane_flag"] = b.u(1)
        s["bit_depth_luma_minus8"] = b.ue()
        s["bit_depth_chroma_minus8"] = b.ue()
        s["qpprime_y_zero_transform_bypass_flag"] = b.u(1)
        s["seq_scaling_matrix_present_flag"] = b.u(1)
        if s["seq_scaling_matrix_present_flag"]:
            lists = []
            for i in range(8 if s["chroma_format_idc"] != 3 else 12):
                lists.append(scaling_list(b, 16 if i < 6 else 64) if b.u(1) else None)
            s["scaling_lists"] = lists
    s["log2_max_frame_num_minus4"] = b.ue()
    s["pic_order_cnt_type"] = b.ue()
    if s["pic_order_cnt_type"] == 0:
        s["log2_max_pic_order_cnt_lsb_minus4"] = b.ue()
    elif s["pic_order_cnt_type"] == 1:
        s["delta_pic_order_always_zero_flag"] = b.u(1)
        s["offset_for_non_ref_pic"] = b.se()
        s["offset_for_top_to_bottom_field"] = b.se()
        n = b.ue()
        s["offset_for_ref_frame"] = [b.se() for _ in range(n)]
    s["max_num_ref_frames"] = b.ue()
    s["gaps_in_frame_num_value_allowed_flag"] = b.u(1)
    s["pic_width_in_mbs_minus1"] = b.ue()
    s["pic_height_in_map_units_minus1"] = b.ue()
    s["frame_mbs_only_flag"] = b.u(1)
    s["mb_adaptive_frame_field_flag"] = 0 if s["frame_mbs_only_flag"] else b.u(1)
    s["direct_8x8_inference_flag"] = b.u(1)
    s["frame_cropping_flag"] = b.u(1)
    if s["frame_cropping_flag"]:
        s["crop"] = [b.ue() for _ in range(4)]
    s["vui_parameters_present_flag"] = b.u(1)
    return s


def parse_pps(rbsp, spss):
    b = Bits(rbsp)
    b.u(8)
    p = {"pps_id": b.ue(), "sps_id": b.ue()}
    p["entropy_coding_mode_flag"] = b.u(1)
    p["bottom_field_pic_order_in_frame_present_flag"] = b.u(1)
    p["num_slice_groups_minus1"] = b.ue()
    if p["num_slice_groups_minus1"]:
        raise ValueError("slice groups (FMO) not supported")
    p["num_ref_idx_l0_default_active_minus1"] = b.ue()
    p["num_ref_idx_l1_default_active_minus1"] = b.ue()
    p["weighted_pred_flag"] = b.u(1)
    p["weighted_bipred_idc"] = b.u(2)
    p["pic_init_qp_minus26"] = b.se()
    p["pic_init_qs_minus26"] = b.se()
    p["chroma_qp_index_offset"] = b.se()
    p["deblocking_filter_control_present_flag"] = b.u(1)
    p["constrained_intra_pred_flag"] = b.u(1)
    p["redundant_pic_cnt_present_flag"] = b.u(1)
    p["transform_8x8_mode_flag"] = 0
    p["pic_scaling_matrix_present_flag"] = 0
    p["scaling_lists"] = None
    p["second_chroma_qp_index_offset"] = p["chroma_qp_index_offset"]
    if b.more_rbsp():
        p["transform_8x8_mode_flag"] = b.u(1)
        p["pic_scaling_matrix_present_flag"] = b.u(1)
        if p["pic_scaling_matrix_present_flag"]:
            sps = spss[p["sps_id"]]
            n = 6 + (2 if sps["chroma_format_idc"] != 3 else 6) * p["transform_8x8_mode_flag"]
            p["scaling_lists"] = [scaling_list(b, 16 if i < 6 else 64) if b.u(1) else None for i in range(n)]
        p["second_chroma_qp_index_offset"] = b.se()
    return p


def parse_slice(raw, rbsp, removed, spss, ppss):
    b = Bits(rbsp)
    h = {"forbidden": b.u(1), "nal_ref_idc": b.u(2), "nal_unit_type": b.u(5)}
    idr = h["nal_unit_type"] == 5
    h["first_mb_in_slice"] = b.ue()
    h["slice_type"] = b.ue() % 5            # 0 P, 1 B, 2 I, 3 SP, 4 SI
    h["pps_id"] = b.ue()
    pps = ppss[h["pps_id"]]
    sps = spss[pps["sps_id"]]
    if sps["separate_colour_plane_flag"]:
        h["colour_plane_id"] = b.u(2)
    h["frame_num"] = b.u(sps["log2_max_frame_num_minus4"] + 4)
    h["field_pic_flag"] = h["bottom_field_flag"] = 0
    if not sps["frame_mbs_only_flag"]:
        h["field_pic_flag"] = b.u(1)
        if h["field_pic_flag"]:
            h["bottom_field_flag"] = b.u(1)
    if idr:
        h["idr_pic_id"] = b.ue()
    h["pic_order_cnt_lsb"] = h["delta_pic_order_cnt_bottom"] = 0
    h["delta_pic_order_cnt"] = [0, 0]
    if sps["pic_order_cnt_type"] == 0:
        h["pic_order_cnt_lsb"] = b.u(sps["log2_max_pic_order_cnt_lsb_minus4"] + 4)
        if pps["bottom_field_pic_order_in_frame_present_flag"] and not h["field_pic_flag"]:
            h["delta_pic_order_cnt_bottom"] = b.se()
    if sps["pic_order_cnt_type"] == 1 and not sps["delta_pic_order_always_zero_flag"]:
        h["delta_pic_order_cnt"][0] = b.se()
        if pps["bottom_field_pic_order_in_frame_present_flag"] and not h["field_pic_flag"]:
            h["delta_pic_order_cnt"][1] = b.se()
    if pps["redundant_pic_cnt_present_flag"]:
        h["redundant_pic_cnt"] = b.ue()
    st = h["slice_type"]
    if st == 1:
        h["direct_spatial_mv_pred_flag"] = b.u(1)
    h["num_ref_idx_l0_active_minus1"] = pps["num_ref_idx_l0_default_active_minus1"]
    h["num_ref_idx_l1_active_minus1"] = pps["num_ref_idx_l1_default_active_minus1"]
    h["num_ref_idx_active_override_flag"] = 0
    if st in (0, 1, 3):
        h["num_ref_idx_active_override_flag"] = b.u(1)
        if h["num_ref_idx_active_override_flag"]:
            h["num_ref_idx_l0_active_minus1"] = b.ue()
            if st == 1:
                h["num_ref_idx_l1_active_minus1"] = b.ue()
    # ref_pic_list_modification
    h["rplm"] = [[], []]
    for lx in (0, 1):
        if (lx == 0 and st not in (2, 4)) or (lx == 1 and st == 1):
            if b.u(1):
                while True:
                    idc = b.ue()
                    if idc == 3:
                        break
                    h["rplm"][lx].append((idc, b.ue()))
    # pred_weight_table
    h["pwt"] = None
    if (pps["weighted_pred_flag"] and st in (0, 3)) or (pps["weighted_bipred_idc"] == 1 and st == 1):
        w = {"luma_log2_weight_denom": b.ue()}
        if sps["chroma_format_idc"]:
            w["chroma_log2_weight_denom"] = b.ue()
        w["l"] = [[], []]
        for lx in (0, 1) if st == 1 else (0,):
            for _ in range(h["num_ref_idx_l%d_active_minus1" % lx] + 1):
                e = {"luma": None, "chroma": None}
                if b.u(1):
                    e["luma"] = (b.se(), b.se())
                if sps["chroma_format_idc"] and b.u(1):
                    e["chroma"] = [(b.se(), b.se()), (b.se(), b.se())]
                w["l"][lx].append(e)
        h["pwt"] = w
    # dec_ref_pic_marking
    h["mmco"] = []
    if h["nal_ref_idc"]:
        if idr:
            h["no_output_of_prior_pics_flag"] = b.u(1)
            h["long_term_reference_flag"] = b.u(1)
        else:
            h["adaptive_ref_pic_marking_mode_flag"] = b.u(1)
            if h["adaptive_ref_pic_marking_mode_flag"]:
                while True:
                    op = b.ue()
                    if op == 0:
                        break
                    args = []
                    if op in (1, 3):
                        args.append(b.ue())
                    if op == 2:
                        args.append(b.ue())
                    if op in (3, 6):
                        args.append(b.ue())
                    if op == 4:
                        args.append(b.ue())
                    h["mmco"].append((op, args))
    h["cabac_init_idc"] = 0
    if pps["entropy_coding_mode_flag"] and st not in (2, 4):
        h["cabac_init_idc"] = b.ue()
    h["slice_qp_delta"] = b.se()
    if st in (3, 4):
        if st == 3:
            h["sp_for_switch_flag"] = b.u(1)
        h["slice_qs_delta"] = b.se()
    h["disable_deblocking_filter_idc"] = 0
    h["slice_alpha_c0_offset_div2"] = h["slice_beta_offset_div2"] = 0
    if pps["deblocking_filter_control_present_flag"]:
        h["disable_deblocking_filter_idc"] = b.ue()
        if h["disable_deblocking_filter_idc"] != 1:
            h["slice_alpha_c0_offset_div2"] = b.se()
            h["slice_beta_offset_div2"] = b.se()
    # the slice data offset the hardware wants is before cabac_alignment_one_bit:
    # it aligns by itself
    h["header_bits"] = b.p                # in RBSP bits, from the NAL header byte
    # the same position in the raw (escaped) NAL
    rbsp_byte = b.p >> 3
    extra = sum(1 for r in removed if r - removed.index(r) <= rbsp_byte)
    h["header_bits_raw"] = b.p + 8 * extra
    return h


def parse_stream(data):
    spss, ppss, out = {}, {}, []
    for off, raw in nals(data):
        t = raw[0] & 0x1f
        rbsp, removed = unescape(raw)
        if t == 7:
            s = parse_sps(rbsp)
            spss[s["sps_id"]] = s
            out.append(("sps", off, s))
        elif t == 8:
            p = parse_pps(rbsp, spss)
            ppss[p["pps_id"]] = p
            out.append(("pps", off, p))
        elif t in (1, 5):
            out.append(("slice", off, parse_slice(raw, rbsp, removed, spss, ppss)))
        else:
            out.append(("nal%d" % t, off, None))
    return out, spss, ppss


if __name__ == "__main__":
    items, _, _ = parse_stream(open(sys.argv[1], "rb").read())
    for kind, off, v in items:
        print(kind, hex(off), v)
