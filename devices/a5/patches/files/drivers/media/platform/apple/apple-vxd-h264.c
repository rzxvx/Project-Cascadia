// SPDX-License-Identifier: GPL-2.0-only
/*
 * apple-vxd-h264.c -- H.264 for the Apple A5's PowerVR VXD390: headers,
 * picture order counts, the DPB and reference lists (H.264 7.3, 8.2), and
 * the per-slice command streams the decoder's firmware takes.
 *
 * The command stream format was worked out from iOS 8.4.1's AppleVXD390
 * (docs/research/p105-vxd.md); this is a description of it, written
 * against a reference model (tools/vxd/vxdbuild.py) that matches iOS's
 * output word for word, not a copy of Apple's code.  Every slice is one
 * stream and one job; the stream starts with a prologue and a fixed table
 * load, points the bitstream engine at the slice data and fills the
 * decoder's command registers:
 *
 *   0x0a00..0x0a10  picture and slice parameters (also block 0x0ad8)
 *   0x0700          scaling lists                0x0a50  POCs (B)
 *   0x0af4          colocated picture (B)         0x0b3c  RefPicList0
 *   0x1100          reference picture planes      0x1200  weights (+0x100 list 1)
 *   0x1000          sizes, operating mode, output planes, intra buffer
 *   0x1400          slice control                 0x103c  row stride
 *
 * Two layouts from the kext are kept for that: a picture record (0x100
 * bytes) and a slice record (0x370 bytes), filled from the syntax.
 *
 * Progressive streams only: field pictures and MBAFF are refused.
 */
#include "apple-vxd-h264.h"

#ifdef __KERNEL__
#include <linux/kernel.h>
#include <linux/minmax.h>
#else
/* single evaluation, as the kernel's */
#define min(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define max(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define min_t(t, a, b) min((t)(a), (t)(b))
#define max_t(t, a, b) max((t)(a), (t)(b))
#endif

/* ---- bit reader over the escaped NAL, skipping emulation prevention ---- */

struct br {
	const u8 *d;
	u32 len, pos, bit, zeros;
	bool err;
};

static void br_init(struct br *b, const u8 *d, u32 len)
{
	b->d = d;
	b->len = len;
	b->pos = b->bit = b->zeros = 0;
	b->err = false;
}

static u32 br_u1(struct br *b)
{
	u8 byte;
	u32 v;

	if (b->bit == 0) {
		if (b->pos < b->len && b->zeros >= 2 && b->d[b->pos] == 3) {
			b->pos++;
			b->zeros = 0;
		}
		if (b->pos >= b->len) {
			b->err = true;
			return 0;
		}
	}
	byte = b->d[b->pos];
	v = (byte >> (7 - b->bit)) & 1;
	if (++b->bit == 8) {
		b->bit = 0;
		b->zeros = byte ? 0 : b->zeros + 1;
		b->pos++;
	}
	return v;
}

static u32 br_u(struct br *b, int n)
{
	u32 v = 0;

	while (n--)
		v = v << 1 | br_u1(b);
	return v;
}

static u32 br_ue(struct br *b)
{
	int z = 0;

	while (!br_u1(b)) {
		if (++z > 31 || b->err) {
			b->err = true;
			return 0;
		}
	}
	return ((1u << z) - 1) + br_u(b, z);
}

static s32 br_se(struct br *b)
{
	u32 k = br_ue(b);

	return k & 1 ? (s32)((k + 1) / 2) : -(s32)(k / 2);
}

static u32 br_bitpos(const struct br *b)
{
	return b->pos * 8 + b->bit;
}

static bool br_more_rbsp(const struct br *b)
{
	int last = b->len - 1;
	u32 stop;
	u8 v;

	while (last >= 0 && !b->d[last])
		last--;
	if (last < 0)
		return false;
	v = b->d[last];
	stop = last * 8 + 7 - __builtin_ctz(v);
	return br_bitpos(b) < stop;
}

/* ---- scaling lists ---- */

static const u8 zz4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const u8 zz8[64] = {
	0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
	41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23,
	30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63,
};
/* H.264 Table 7-3 and 7-4, in zigzag order */
static const u8 def4[2][16] = {
	{ 6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42 },
	{ 10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34 },
};
static const u8 def8[2][64] = {
	{ 6, 10, 10, 13, 11, 13, 16, 16, 16, 16, 18, 18, 18, 18, 18, 23, 23, 23, 23, 23, 23,
	  25, 25, 25, 25, 25, 25, 25, 27, 27, 27, 27, 27, 27, 27, 27, 29, 29, 29, 29, 29, 29,
	  29, 31, 31, 31, 31, 31, 31, 33, 33, 33, 33, 33, 36, 36, 36, 36, 38, 38, 38, 40, 40, 42 },
	{ 9, 13, 13, 15, 13, 15, 17, 17, 17, 17, 19, 19, 19, 19, 19, 21, 21, 21, 21, 21, 21,
	  22, 22, 22, 22, 22, 22, 22, 24, 24, 24, 24, 24, 24, 24, 24, 25, 25, 25, 25, 25, 25,
	  25, 27, 27, 27, 27, 27, 27, 28, 28, 28, 28, 28, 30, 30, 30, 30, 32, 32, 32, 33, 33, 35 },
};

/* 7.3.2.1.1.1; returns 1 present, 2 useDefaultScalingMatrixFlag */
static int scaling_list(struct br *b, u8 *out, int size)
{
	int last = 8, next = 8, j;

	for (j = 0; j < size; j++) {
		if (next) {
			next = (last + br_se(b) + 256) % 256;
			if (j == 0 && next == 0)
				return 2;
		}
		out[j] = next ? next : last;
		last = out[j];
	}
	return 1;
}

static u8 *list_ptr(u8 (*s4)[16], u8 (*s8)[64], int i)
{
	return i < 6 ? s4[i] : s8[i - 6];
}

static const u8 *def_list(int i)
{
	return i < 6 ? def4[i >= 3] : def8[i - 6];
}

/* resolve 8 lists in place: state 0 absent, 1 present, 2 default; fallback
 * rule A (fb == NULL: the defaults) or B (fb: the SPS's lists) */
static void resolve_lists(u8 (*s4)[16], u8 (*s8)[64], const u8 *state,
			  const struct vxd_sps *fb)
{
	int i;

	for (i = 0; i < 8; i++) {
		int n = i < 6 ? 16 : 64;
		u8 *dst = list_ptr(s4, s8, i);

		if (state[i] == 1)
			continue;
		if (state[i] == 2)
			memcpy(dst, def_list(i), n);
		else if (i == 0 || i == 3 || i == 6 || i == 7)
			memcpy(dst, fb ? (i < 6 ? fb->scal4[i] : fb->scal8[i - 6]) : def_list(i), n);
		else
			memcpy(dst, list_ptr(s4, s8, i - 1), n);
	}
}

/* ---- SPS (7.3.2.1.1) ---- */

static void skip_hrd(struct br *b)
{
	u32 n = br_ue(b) + 1, i;

	br_u(b, 8);
	for (i = 0; i < n && !b->err; i++) {
		br_ue(b);
		br_ue(b);
		br_u1(b);
	}
	br_u(b, 20);
}

static void parse_vui(struct br *b, struct vxd_sps *s)
{
	bool nal_hrd, vcl_hrd;

	if (br_u1(b) && br_u(b, 8) == 255)	/* aspect_ratio_info, idc */
		br_u(b, 32);
	if (br_u1(b))				/* overscan_info_present */
		br_u1(b);
	if (br_u1(b)) {				/* video_signal_type_present */
		br_u(b, 4);
		if (br_u1(b))
			br_u(b, 24);
	}
	if (br_u1(b)) {				/* chroma_loc_info_present */
		br_ue(b);
		br_ue(b);
	}
	if (br_u1(b)) {				/* timing_info_present */
		br_u(b, 32);
		br_u(b, 32);
		br_u1(b);
	}
	nal_hrd = br_u1(b);
	if (nal_hrd)
		skip_hrd(b);
	vcl_hrd = br_u1(b);
	if (vcl_hrd)
		skip_hrd(b);
	if (nal_hrd || vcl_hrd)
		br_u1(b);			/* low_delay_hrd_flag */
	br_u1(b);				/* pic_struct_present_flag */
	if (br_u1(b) && !b->err) {		/* bitstream_restriction_flag */
		br_u1(b);
		br_ue(b);
		br_ue(b);
		br_ue(b);
		br_ue(b);
		s->max_num_reorder_frames = min_t(u32, br_ue(b), 16);
		s->max_dec_frame_buffering = min_t(u32, br_ue(b), 16);
		s->reorder_known = !b->err;
	}
}

static int parse_sps(const u8 *nal, u32 len, struct vxd_sps *s, u8 *id)
{
	struct br b;
	u8 state[8] = { 0 };
	u32 i, v;

	memset(s, 0, sizeof(*s));
	br_init(&b, nal, len);
	br_u(&b, 8);
	s->profile_idc = br_u(&b, 8);
	s->constraint_flags = br_u(&b, 8);
	s->level_idc = br_u(&b, 8);
	v = br_ue(&b);
	if (v >= VXD_MAX_SPS)
		return -EINVAL;
	*id = v;
	s->chroma_format_idc = 1;
	switch (s->profile_idc) {
	case 100: case 110: case 122: case 244: case 44: case 83: case 86:
	case 118: case 128: case 138: case 139: case 134: case 135:
		s->chroma_format_idc = br_ue(&b);
		if (s->chroma_format_idc == 3)
			s->separate_colour_plane_flag = br_u1(&b);
		s->bit_depth_luma_minus8 = br_ue(&b);
		s->bit_depth_chroma_minus8 = br_ue(&b);
		br_u1(&b);			/* qpprime_y_zero_transform_bypass */
		s->seq_scaling_matrix_present_flag = br_u1(&b);
		if (s->seq_scaling_matrix_present_flag) {
			for (i = 0; i < (s->chroma_format_idc != 3 ? 8u : 12u); i++) {
				u8 tmp[64];

				if (!br_u1(&b))
					continue;
				if (i < 8)
					state[i] = scaling_list(&b, list_ptr(s->scal4, s->scal8, i),
								i < 6 ? 16 : 64);
				else
					scaling_list(&b, tmp, 64);
			}
		}
		break;
	}
	if (s->seq_scaling_matrix_present_flag) {
		resolve_lists(s->scal4, s->scal8, state, NULL);
	} else {
		memset(s->scal4, 16, sizeof(s->scal4));
		memset(s->scal8, 16, sizeof(s->scal8));
	}
	s->log2_max_frame_num = br_ue(&b) + 4;
	s->poc_type = br_ue(&b);
	if (s->poc_type == 0) {
		s->log2_max_poc_lsb = br_ue(&b) + 4;
	} else if (s->poc_type == 1) {
		s->delta_pic_order_always_zero_flag = br_u1(&b);
		s->offset_for_non_ref_pic = br_se(&b);
		s->offset_for_top_to_bottom_field = br_se(&b);
		v = br_ue(&b);
		if (v > 255)
			return -EINVAL;
		s->num_ref_frames_in_poc_cycle = v;
		for (i = 0; i < v; i++)
			s->offset_for_ref_frame[i] = br_se(&b);
	}
	s->max_num_ref_frames = min_t(u32, br_ue(&b), 16);
	s->gaps_in_frame_num_allowed = br_u1(&b);
	s->width_mbs = br_ue(&b) + 1;
	s->height_map_units = br_ue(&b) + 1;
	s->frame_mbs_only_flag = br_u1(&b);
	if (!s->frame_mbs_only_flag)
		s->mb_adaptive_frame_field_flag = br_u1(&b);
	s->direct_8x8_inference_flag = br_u1(&b);
	if (br_u1(&b)) {			/* frame_cropping_flag */
		u32 cx = s->chroma_format_idc == 1 || s->chroma_format_idc == 2 ? 2 : 1;
		u32 cy = (s->chroma_format_idc == 1 ? 2 : 1) * (2 - s->frame_mbs_only_flag);

		s->crop_left = br_ue(&b) * cx;
		s->crop_right = br_ue(&b) * cx;
		s->crop_top = br_ue(&b) * cy;
		s->crop_bottom = br_ue(&b) * cy;
	}
	if (br_u1(&b))
		parse_vui(&b, s);
	if (b.err && !s->width_mbs)
		return -EINVAL;
	if (s->log2_max_frame_num > 16 || s->log2_max_poc_lsb > 16 || s->poc_type > 2 ||
	    s->width_mbs > 120 || s->height_map_units > 68)
		return -EINVAL;
	s->valid = true;
	return 0;
}

int vxd_h264_peek_sps(const u8 *nal, u32 len, struct vxd_sps *sps, u8 *id)
{
	return parse_sps(nal, len, sps, id);
}

/* ---- PPS (7.3.2.2) ---- */

static int parse_pps(struct vxd_h264 *h, const u8 *nal, u32 len)
{
	struct vxd_pps *p, tmp;
	struct br b;
	u32 id, v, i;

	br_init(&b, nal, len);
	br_u(&b, 8);
	id = br_ue(&b);
	if (id >= VXD_MAX_PPS)
		return -EINVAL;
	p = &tmp;
	memset(p, 0, sizeof(*p));
	v = br_ue(&b);
	if (v >= VXD_MAX_SPS || !h->sps[v].valid)
		return -EINVAL;
	p->sps_id = v;
	p->entropy_coding_mode_flag = br_u1(&b);
	p->bottom_field_pic_order_in_frame_present_flag = br_u1(&b);
	if (br_ue(&b))				/* num_slice_groups_minus1: FMO */
		return -EOPNOTSUPP;
	p->num_ref_idx_default[0] = min_t(u32, br_ue(&b), 31);
	p->num_ref_idx_default[1] = min_t(u32, br_ue(&b), 31);
	p->weighted_pred_flag = br_u1(&b);
	p->weighted_bipred_idc = br_u(&b, 2);
	p->pic_init_qp_minus26 = br_se(&b);
	br_se(&b);				/* pic_init_qs_minus26 */
	p->chroma_qp_index_offset = br_se(&b);
	p->deblocking_filter_control_present_flag = br_u1(&b);
	p->constrained_intra_pred_flag = br_u1(&b);
	p->redundant_pic_cnt_present_flag = br_u1(&b);
	p->second_chroma_qp_index_offset = p->chroma_qp_index_offset;
	if (br_more_rbsp(&b)) {
		const struct vxd_sps *s = &h->sps[p->sps_id];

		p->transform_8x8_mode_flag = br_u1(&b);
		p->pic_scaling_matrix_present_flag = br_u1(&b);
		if (p->pic_scaling_matrix_present_flag) {
			u32 n = 6 + (s->chroma_format_idc != 3 ? 2 : 6) * p->transform_8x8_mode_flag;

			for (i = 0; i < n; i++) {
				u8 junk[64];

				if (!br_u1(&b))
					continue;
				if (i < 8)
					p->list_state[i] = scaling_list(&b, list_ptr(p->scal4, p->scal8, i),
									i < 6 ? 16 : 64);
				else
					scaling_list(&b, junk, 64);
			}
		}
		p->second_chroma_qp_index_offset = br_se(&b);
	}
	if (b.err)
		return -EINVAL;
	p->valid = true;
	h->pps[id] = *p;
	return 0;
}

/* ---- slice header (7.3.3) ---- */

static int parse_slice(struct vxd_h264 *h, const u8 *nal, u32 len, struct vxd_slice_hdr *sh)
{
	const struct vxd_pps *p;
	const struct vxd_sps *s;
	struct br b;
	u32 st, i, lx;
	bool idr;

	memset(sh, 0, sizeof(*sh));
	br_init(&b, nal, len);
	br_u1(&b);
	sh->nal_ref_idc = br_u(&b, 2);
	sh->nal_unit_type = br_u(&b, 5);
	idr = sh->nal_unit_type == 5;
	sh->first_mb_in_slice = br_ue(&b);
	st = br_ue(&b);
	if (st > 9)
		return -EINVAL;
	sh->slice_type = st % 5;
	i = br_ue(&b);
	if (i >= VXD_MAX_PPS || !h->pps[i].valid)
		return -EINVAL;
	sh->pps_id = i;
	p = &h->pps[i];
	s = &h->sps[p->sps_id];
	if (!s->valid)
		return -EINVAL;
	if (s->separate_colour_plane_flag)
		br_u(&b, 2);
	sh->frame_num = br_u(&b, s->log2_max_frame_num);
	if (!s->frame_mbs_only_flag) {
		sh->field_pic_flag = br_u1(&b);
		if (sh->field_pic_flag)
			sh->bottom_field_flag = br_u1(&b);
	}
	if (idr)
		sh->idr_pic_id = br_ue(&b);
	if (s->poc_type == 0) {
		sh->pic_order_cnt_lsb = br_u(&b, s->log2_max_poc_lsb);
		if (p->bottom_field_pic_order_in_frame_present_flag && !sh->field_pic_flag)
			sh->delta_pic_order_cnt_bottom = br_se(&b);
	}
	if (s->poc_type == 1 && !s->delta_pic_order_always_zero_flag) {
		sh->delta_pic_order_cnt[0] = br_se(&b);
		if (p->bottom_field_pic_order_in_frame_present_flag && !sh->field_pic_flag)
			sh->delta_pic_order_cnt[1] = br_se(&b);
	}
	if (p->redundant_pic_cnt_present_flag)
		br_ue(&b);
	st = sh->slice_type;
	if (st == 1)
		sh->direct_spatial_mv_pred_flag = br_u1(&b);
	sh->num_ref_idx_active[0] = p->num_ref_idx_default[0];
	sh->num_ref_idx_active[1] = p->num_ref_idx_default[1];
	if (st == 0 || st == 1 || st == 3) {
		if (br_u1(&b)) {
			sh->num_ref_idx_active[0] = br_ue(&b);
			if (st == 1)
				sh->num_ref_idx_active[1] = br_ue(&b);
		}
	}
	if (sh->num_ref_idx_active[0] > 31 || sh->num_ref_idx_active[1] > 31)
		return -EINVAL;
	for (lx = 0; lx < 2; lx++) {
		if (!((lx == 0 && st != 2 && st != 4) || (lx == 1 && st == 1)))
			continue;
		if (!br_u1(&b))
			continue;
		for (;;) {
			u32 idc = br_ue(&b);

			if (idc == 3 || b.err)
				break;
			if (idc > 5 || sh->nrplm[lx] > VXD_MAX_REFS)
				return -EINVAL;
			sh->rplm[lx][sh->nrplm[lx]].idc = idc;
			sh->rplm[lx][sh->nrplm[lx]].val = br_ue(&b);
			sh->nrplm[lx]++;
		}
	}
	sh->has_pwt = (p->weighted_pred_flag && (st == 0 || st == 3)) ||
		      (p->weighted_bipred_idc == 1 && st == 1);
	if (sh->has_pwt) {
		u32 ld, cd, n;

		memset(sh->weights, 0, sizeof(sh->weights));
		ld = sh->luma_log2_weight_denom = min_t(u32, br_ue(&b), 7);
		cd = 0;
		if (s->chroma_format_idc)
			cd = sh->chroma_log2_weight_denom = min_t(u32, br_ue(&b), 7);
		for (lx = 0; lx < (st == 1 ? 2u : 1u); lx++) {
			n = sh->num_ref_idx_active[lx] + 1;
			for (i = 0; i < n; i++) {
				s16 *w = sh->weights[lx][i];

				w[0] = 1 << ld;
				w[2] = w[4] = 1 << cd;
				if (br_u1(&b)) {
					w[0] = br_se(&b);
					w[1] = br_se(&b);
				}
				if (s->chroma_format_idc && br_u1(&b)) {
					w[2] = br_se(&b);
					w[3] = br_se(&b);
					w[4] = br_se(&b);
					w[5] = br_se(&b);
				}
			}
		}
	}
	if (sh->nal_ref_idc) {
		if (idr) {
			sh->no_output_of_prior_pics_flag = br_u1(&b);
			sh->long_term_reference_flag = br_u1(&b);
		} else {
			sh->adaptive_ref_pic_marking_mode_flag = br_u1(&b);
			while (sh->adaptive_ref_pic_marking_mode_flag) {
				u32 op = br_ue(&b);

				if (op == 0 || b.err)
					break;
				if (op > 6 || sh->nmmco >= 66)
					return -EINVAL;
				sh->mmco[sh->nmmco].op = op;
				if (op == 1 || op == 3)
					sh->mmco[sh->nmmco].a = br_ue(&b);
				if (op == 2)
					sh->mmco[sh->nmmco].a = br_ue(&b);
				if (op == 3 || op == 6)
					sh->mmco[sh->nmmco].b = br_ue(&b);
				if (op == 4)
					sh->mmco[sh->nmmco].a = br_ue(&b);
				if (op == 6)
					sh->mmco[sh->nmmco].a = sh->mmco[sh->nmmco].b;
				sh->nmmco++;
			}
		}
	}
	if (p->entropy_coding_mode_flag && st != 2 && st != 4)
		sh->cabac_init_idc = br_ue(&b);
	sh->slice_qp_delta = br_se(&b);
	if (st == 3 || st == 4) {
		if (st == 3)
			br_u1(&b);
		br_se(&b);
	}
	if (p->deblocking_filter_control_present_flag) {
		sh->disable_deblocking_filter_idc = br_ue(&b);
		if (sh->disable_deblocking_filter_idc != 1) {
			sh->slice_alpha_c0_offset_div2 = br_se(&b);
			sh->slice_beta_offset_div2 = br_se(&b);
		}
	}
	/* the decoder skips cabac_alignment_one_bit itself */
	sh->header_bits = br_bitpos(&b);
	if (b.err)
		return -EINVAL;
	if (!s->frame_mbs_only_flag)
		return -EOPNOTSUPP;
	return 0;
}

/* ---- pictures, POC (8.2.1), marking (8.2.5), output ---- */

static void release_if_done(struct vxd_h264 *h, struct vxd_pic *p)
{
	if (p->used && p != h->cur && !p->ref && !p->output_needed) {
		p->used = false;
		if (h->ops->release_pic)
			h->ops->release_pic(h->ops_ctx, p);
	}
}

static u32 reorder_depth(const struct vxd_h264 *h, const struct vxd_sps *s)
{
	if (h->low_delay || s->poc_type == 2)
		return 0;
	if (s->reorder_known)
		return s->max_num_reorder_frames;
	if (s->profile_idc == 66 || ((s->constraint_flags & 0x10) &&
				     (s->profile_idc == 77 || s->profile_idc == 88 ||
				      s->profile_idc == 100)))
		return 0;
	return max_t(u32, s->max_num_ref_frames, 1);
}

u32 vxd_h264_dpb_frames(const struct vxd_sps *s)
{
	u32 n = max_t(u32, s->max_num_ref_frames, 1);

	if (s->reorder_known)
		n = max_t(u32, n, s->max_dec_frame_buffering);
	return min_t(u32, n + 1, VXD_NSLOTS);	/* + the one being decoded */
}

/* output the waiting picture with the lowest POC */
static bool bump_one(struct vxd_h264 *h)
{
	struct vxd_pic *best = NULL;
	int i;

	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *p = &h->pics[i];

		if (p->used && p != h->cur && p->output_needed && (!best || p->poc < best->poc))
			best = p;
	}
	if (!best)
		return false;
	best->output_needed = false;
	if (h->ops->output_pic)
		h->ops->output_pic(h->ops_ctx, best);
	release_if_done(h, best);
	return true;
}

static void bump(struct vxd_h264 *h, const struct vxd_sps *s)
{
	u32 depth = reorder_depth(h, s);

	for (;;) {
		u32 waiting = 0;
		int i;

		for (i = 0; i < VXD_NSLOTS; i++)
			waiting += h->pics[i].used && &h->pics[i] != h->cur && h->pics[i].output_needed;
		if (waiting <= depth || !bump_one(h))
			break;
	}
}

void vxd_h264_flush(struct vxd_h264 *h)
{
	vxd_h264_finish_pic(h);
	while (bump_one(h))
		;
}

void vxd_h264_reset(struct vxd_h264 *h)
{
	int i;

	h->cur = NULL;
	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *p = &h->pics[i];

		p->ref = p->long_term = p->output_needed = false;
		release_if_done(h, p);
	}
	h->nslice = 0;
	h->max_lt_idx = -1;
	h->prev_ref_poc_msb = h->prev_ref_poc_lsb = 0;
	h->prev_frame_num_offset = h->prev_frame_num = 0;
	h->prev_mmco5 = false;
}

void vxd_h264_init(struct vxd_h264 *h, const struct vxd_h264_ops *ops, void *ctx)
{
	int i;

	memset(h, 0, sizeof(*h));
	h->ops = ops;
	h->ops_ctx = ctx;
	h->max_lt_idx = -1;
	for (i = 0; i < VXD_NSLOTS; i++)
		h->pics[i].slot = i;
}

static s32 frame_num_wrap(const struct vxd_h264 *h, const struct vxd_pic *p, u32 cur_fn)
{
	s32 maxfn = 1 << h->cur_sps->log2_max_frame_num;
	return p->frame_num > cur_fn ? (s32)p->frame_num - maxfn : (s32)p->frame_num;
}

static void compute_poc(struct vxd_h264 *h, const struct vxd_sps *s,
			const struct vxd_slice_hdr *sh, s32 *top, s32 *bot)
{
	bool idr = sh->nal_unit_type == 5;
	u32 maxfn = 1u << s->log2_max_frame_num, fno, prev_off;

	if (s->poc_type == 0) {
		s32 pmsb, plsb, msb, mx = 1 << s->log2_max_poc_lsb, lsb = sh->pic_order_cnt_lsb;

		if (idr) {
			pmsb = plsb = 0;
		} else if (h->prev_mmco5) {
			pmsb = 0;
			plsb = h->prev_mmco5_top;
		} else {
			pmsb = h->prev_ref_poc_msb;
			plsb = h->prev_ref_poc_lsb;
		}
		if (lsb < plsb && plsb - lsb >= mx / 2)
			msb = pmsb + mx;
		else if (lsb > plsb && lsb - plsb > mx / 2)
			msb = pmsb - mx;
		else
			msb = pmsb;
		*top = msb + lsb;
		*bot = *top + sh->delta_pic_order_cnt_bottom;
		h->poc_msb = msb;
		h->poc_lsb = lsb;
		return;
	}
	prev_off = h->prev_mmco5 ? 0 : h->prev_frame_num_offset;
	if (idr)
		fno = 0;
	else if (h->prev_frame_num > sh->frame_num)
		fno = prev_off + maxfn;
	else
		fno = prev_off;
	h->frame_num_offset = fno;
	if (s->poc_type == 1) {
		u32 n = s->num_ref_frames_in_poc_cycle, absn = n ? fno + sh->frame_num : 0, i;
		s32 exp = 0, delta = 0;

		if (!sh->nal_ref_idc && absn > 0)
			absn--;
		if (absn > 0) {
			u32 cyc = (absn - 1) / n, inc = (absn - 1) % n;

			for (i = 0; i < n; i++)
				delta += s->offset_for_ref_frame[i];
			exp = cyc * delta;
			for (i = 0; i <= inc; i++)
				exp += s->offset_for_ref_frame[i];
		}
		if (!sh->nal_ref_idc)
			exp += s->offset_for_non_ref_pic;
		*top = exp + sh->delta_pic_order_cnt[0];
		*bot = *top + s->offset_for_top_to_bottom_field + sh->delta_pic_order_cnt[1];
		return;
	}
	if (idr)
		*top = 0;
	else if (!sh->nal_ref_idc)
		*top = 2 * (fno + sh->frame_num) - 1;
	else
		*top = 2 * (fno + sh->frame_num);
	*bot = *top;
}

static void sliding_window(struct vxd_h264 *h, const struct vxd_sps *s)
{
	u32 maxref = max_t(u32, s->max_num_ref_frames, 1), nref = 0;
	struct vxd_pic *victim = NULL;
	int i;

	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *p = &h->pics[i];

		if (!p->used || p == h->cur || !p->ref)
			continue;
		nref++;
		if (!p->long_term && (!victim || frame_num_wrap(h, p, h->cur->frame_num) <
						 frame_num_wrap(h, victim, h->cur->frame_num)))
			victim = p;
	}
	if (nref >= maxref && victim)
		victim->ref = false;
}

static void unmark_lt_idx(struct vxd_h264 *h, u32 idx)
{
	int i;

	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *p = &h->pics[i];

		if (p->used && p != h->cur && p->ref && p->long_term && p->lt_idx == idx)
			p->ref = p->long_term = false;
	}
}

static struct vxd_pic *short_by_picnum(struct vxd_h264 *h, s32 pn)
{
	int i;

	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *p = &h->pics[i];

		if (p->used && p != h->cur && p->ref && !p->long_term &&
		    frame_num_wrap(h, p, h->cur->frame_num) == pn)
			return p;
	}
	return NULL;
}

static void mmco(struct vxd_h264 *h, struct vxd_pic *c, const struct vxd_slice_hdr *sh)
{
	int k, i;

	for (k = 0; k < sh->nmmco; k++) {
		u32 a = sh->mmco[k].a, b = sh->mmco[k].b;
		struct vxd_pic *p;

		switch (sh->mmco[k].op) {
		case 1:
			p = short_by_picnum(h, (s32)c->frame_num - (s32)(a + 1));
			if (p)
				p->ref = false;
			break;
		case 2:
			unmark_lt_idx(h, a);
			break;
		case 3:
			p = short_by_picnum(h, (s32)c->frame_num - (s32)(a + 1));
			unmark_lt_idx(h, b);
			if (p) {
				p->long_term = true;
				p->lt_idx = b;
			}
			break;
		case 4:
			h->max_lt_idx = (int)a - 1;
			for (i = 0; i < VXD_NSLOTS; i++) {
				p = &h->pics[i];
				if (p->used && p != c && p->ref && p->long_term &&
				    (int)p->lt_idx > h->max_lt_idx)
					p->ref = p->long_term = false;
			}
			break;
		case 5:
			for (i = 0; i < VXD_NSLOTS; i++) {
				p = &h->pics[i];
				if (p != c)
					p->ref = p->long_term = false;
			}
			h->max_lt_idx = -1;
			c->mmco5 = true;
			break;
		case 6:
			unmark_lt_idx(h, a);
			c->long_term = true;
			c->lt_idx = a;
			break;
		}
	}
}

/* the last slice header of the current picture, for its marking */
static struct vxd_slice_hdr *cur_sh(struct vxd_h264 *h)
{
	return &h->work.sh;
}

void vxd_h264_finish_pic(struct vxd_h264 *h)
{
	struct vxd_pic *c = h->cur;
	const struct vxd_slice_hdr *sh;
	const struct vxd_sps *s = h->cur_sps;
	int i;

	if (!c)
		return;
	sh = cur_sh(h);
	if (c->nal_ref_idc) {
		if (c->idr) {
			if (sh->long_term_reference_flag) {
				c->long_term = true;
				c->lt_idx = 0;
				h->max_lt_idx = 0;
			} else {
				h->max_lt_idx = -1;
			}
		} else if (sh->adaptive_ref_pic_marking_mode_flag) {
			mmco(h, c, sh);
		} else {
			sliding_window(h, s);
		}
	}
	if (c->mmco5) {
		s32 t = c->top;

		c->top -= t;
		c->bot -= t;
		c->poc = min(c->top, c->bot);
		c->frame_num = 0;
	}
	if (c->nal_ref_idc) {
		if (c->mmco5) {
			h->prev_ref_poc_msb = 0;
			h->prev_ref_poc_lsb = c->top;
		} else if (s->poc_type == 0) {
			h->prev_ref_poc_msb = h->poc_msb;
			h->prev_ref_poc_lsb = h->poc_lsb;
		}
	}
	h->prev_mmco5 = c->mmco5;
	h->prev_mmco5_top = c->top;
	h->prev_frame_num = c->frame_num;
	h->prev_frame_num_offset = c->mmco5 ? 0 : h->frame_num_offset;
	h->cur = NULL;
	/* pictures no longer referenced may go now */
	for (i = 0; i < VXD_NSLOTS; i++)
		release_if_done(h, &h->pics[i]);
	bump(h, s);
}

/* ---- reference lists (8.2.4), frames ---- */

static void sort_pics(struct vxd_pic **v, int n, int (*key)(struct vxd_h264 *, struct vxd_pic *),
		      struct vxd_h264 *h)
{
	int i, j;

	for (i = 1; i < n; i++)	/* insertion sort, stable */
		for (j = i; j > 0 && key(h, v[j - 1]) > key(h, v[j]); j--) {
			struct vxd_pic *t = v[j];

			v[j] = v[j - 1];
			v[j - 1] = t;
		}
}

static int key_picnum_desc(struct vxd_h264 *h, struct vxd_pic *p)
{
	return -frame_num_wrap(h, p, h->cur->frame_num);
}

static int key_lt(struct vxd_h264 *h, struct vxd_pic *p)
{
	return p->lt_idx;
}

static int key_poc_desc(struct vxd_h264 *h, struct vxd_pic *p)
{
	return -p->poc;
}

static int key_poc_asc(struct vxd_h264 *h, struct vxd_pic *p)
{
	return p->poc;
}

static void ref_lists(struct vxd_h264 *h, const struct vxd_slice_hdr *sh,
		      struct vxd_pic *list[2][VXD_MAX_REFS + 1])
{
	struct vxd_pic *st[VXD_NSLOTS], *lt[VXD_NSLOTS], *bef[VXD_NSLOTS], *aft[VXD_NSLOTS];
	int nst = 0, nlt = 0, nb = 0, na = 0, n[2], lx, i, k;
	struct vxd_pic *c = h->cur;
	u32 maxfn = 1u << h->cur_sps->log2_max_frame_num;

	memset(list, 0, sizeof(struct vxd_pic *) * 2 * (VXD_MAX_REFS + 1));
	if (sh->slice_type == 2 || sh->slice_type == 4)
		return;
	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *p = &h->pics[i];

		if (!p->used || p == c || !p->ref)
			continue;
		if (p->long_term)
			lt[nlt++] = p;
		else
			st[nst++] = p;
	}
	sort_pics(lt, nlt, key_lt, h);
	n[0] = sh->num_ref_idx_active[0] + 1;
	n[1] = sh->num_ref_idx_active[1] + 1;
	if (sh->slice_type != 1) {
		struct vxd_pic *l0[2 * VXD_NSLOTS];
		int m = 0;

		sort_pics(st, nst, key_picnum_desc, h);
		for (i = 0; i < nst; i++)
			l0[m++] = st[i];
		for (i = 0; i < nlt; i++)
			l0[m++] = lt[i];
		for (i = 0; i < min(m, n[0]); i++)
			list[0][i] = l0[i];
	} else {
		struct vxd_pic *l0[2 * VXD_NSLOTS], *l1[2 * VXD_NSLOTS];
		int m = 0;
		bool same;

		for (i = 0; i < nst; i++) {
			if (st[i]->poc < c->poc)
				bef[nb++] = st[i];
			else if (st[i]->poc > c->poc)
				aft[na++] = st[i];
		}
		sort_pics(bef, nb, key_poc_desc, h);
		sort_pics(aft, na, key_poc_asc, h);
		for (i = 0; i < nb; i++)
			l0[m++] = bef[i];
		for (i = 0; i < na; i++)
			l0[m++] = aft[i];
		for (i = 0; i < nlt; i++)
			l0[m++] = lt[i];
		m = 0;
		for (i = 0; i < na; i++)
			l1[m++] = aft[i];
		for (i = 0; i < nb; i++)
			l1[m++] = bef[i];
		for (i = 0; i < nlt; i++)
			l1[m++] = lt[i];
		same = m > 1;
		for (i = 0; i < m && same; i++)
			same = l0[i] == l1[i];
		if (same) {
			struct vxd_pic *t = l1[0];

			l1[0] = l1[1];
			l1[1] = t;
		}
		for (i = 0; i < min(m, n[0]); i++)
			list[0][i] = l0[i];
		for (i = 0; i < min(m, n[1]); i++)
			list[1][i] = l1[i];
	}
	/* modification (8.2.4.3) */
	for (lx = 0; lx < (sh->slice_type == 1 ? 2 : 1); lx++) {
		s32 pred = c->frame_num;
		int idx = 0;

		for (k = 0; k < sh->nrplm[lx]; k++) {
			u32 idc = sh->rplm[lx][k].idc, val = sh->rplm[lx][k].val;
			struct vxd_pic *pic = NULL, *tmp[VXD_MAX_REFS + 2];
			int m = 0;

			if (idc == 0 || idc == 1) {
				s32 d = val + 1, pn;

				pred = idc == 0 ? (s32)(((pred - d) % (s32)maxfn + maxfn) % maxfn)
						: (s32)((pred + d) % maxfn);
				pn = pred > (s32)c->frame_num ? pred - (s32)maxfn : pred;
				pic = short_by_picnum(h, pn);
			} else if (idc == 2) {
				for (i = 0; i < nlt; i++)
					if (lt[i]->lt_idx == val)
						pic = lt[i];
			} else {
				continue;
			}
			for (i = 0; i < idx; i++)
				tmp[m++] = list[lx][i];
			tmp[m++] = pic;
			for (i = idx; i < n[lx]; i++)
				if (list[lx][i] != pic || !pic)
					tmp[m++] = list[lx][i];
			idx++;
			for (i = 0; i < n[lx]; i++)
				list[lx][i] = i < m ? tmp[i] : NULL;
		}
	}
}

/* ---- the records (kext layout) and the command builder ---- */

#define PF_FIELD	0x1
#define PF_MBAFF	0x2
#define PF_REF		0x40
#define PF_WP		0x100
#define PF_ALWAYS	0x800

static inline void put16(u8 *b, int o, u32 v) { b[o] = v; b[o + 1] = v >> 8; }
static inline void put32(u8 *b, int o, u32 v)
{
	b[o] = v; b[o + 1] = v >> 8; b[o + 2] = v >> 16; b[o + 3] = v >> 24;
}
static inline u32 get16(const u8 *b, int o) { return b[o] | b[o + 1] << 8; }
static inline s32 gets16(const u8 *b, int o) { return (s16)get16(b, o); }
static inline u32 get32(const u8 *b, int o)
{
	return b[o] | b[o + 1] << 8 | b[o + 2] << 16 | (u32)b[o + 3] << 24;
}


static void fill_records(struct vxd_h264 *h, struct vxd_h264_work *w, u32 nal_off, u32 nal_len)
{
	const struct vxd_slice_hdr *sh = &w->sh;
	const struct vxd_pps *p = &h->pps[sh->pps_id];
	const struct vxd_sps *s = h->cur_sps;
	struct vxd_pic *c = h->cur;
	u8 *pic = w->pic, *slc = w->slc, *scal = w->scal;
	u8 s4[6][16], s8[2][64];
	u32 F, n = 0;
	int i, k, lx;

	memset(pic, 0, sizeof(w->pic));
	put16(pic, 0, s->width_mbs - 1);
	put16(pic, 2, s->height_map_units - 1);
	pic[4] = c->slot;
	F = PF_ALWAYS | s->separate_colour_plane_flag << 2 | s->chroma_format_idc << 4 |
	    (sh->nal_ref_idc != 0) << 6 | p->constrained_intra_pred_flag << 7 |
	    p->weighted_pred_flag << 8 | p->weighted_bipred_idc << 9 |
	    s->frame_mbs_only_flag << 12 | p->transform_8x8_mode_flag << 13;
	if (s->level_idc > 30 || s->width_mbs >= 81)
		F |= 0x4000;
	put16(pic, 6, F);
	pic[8] = s->bit_depth_luma_minus8;
	pic[9] = s->bit_depth_chroma_minus8;
	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *q = &h->pics[i];

		if (q->used && q != c && q->ref)
			n = i + 1;
	}
	pic[5] = n;
	for (i = 0; i < 16; i++)
		pic[0xc + i] = i >= (int)n ? 0xff : 0x7f;
	for (i = 0; i < VXD_NSLOTS; i++) {
		struct vxd_pic *q = &h->pics[i];

		if (!q->used || q == c || !q->ref)
			continue;
		pic[0xc + i] = i | (q->long_term ? 0x80 : 0);
		put32(pic, 0x24 + 8 * i, q->top);
		put32(pic, 0x28 + 8 * i, q->bot);
	}
	put32(pic, 0x1c, c->top);
	put32(pic, 0x20, c->bot);
	pic[0xa5] = p->chroma_qp_index_offset;
	pic[0xa6] = p->second_chroma_qp_index_offset;
	pic[0xa8] = p->pic_init_qp_minus26;
	pic[0xd8] = s->direct_8x8_inference_flag;
	pic[0xd9] = p->entropy_coding_mode_flag;

	memset(slc, 0, sizeof(w->slc));
	put32(slc, 4, nal_off);
	put32(slc, 8, nal_len);
	put16(slc, 0xc, sh->first_mb_in_slice);
	put16(slc, 0x10, sh->header_bits);
	slc[0x12] = sh->slice_type;
	slc[0x13] = slc[0x14] = 5;
	slc[0x15] = sh->num_ref_idx_active[0];
	slc[0x16] = sh->slice_type == 1 ? sh->num_ref_idx_active[1] : 0;
	slc[0x17] = sh->slice_alpha_c0_offset_div2;
	slc[0x18] = sh->slice_beta_offset_div2;
	memset(slc + 0x1a, 0xff, 64);
	for (lx = 0; lx < 2; lx++)
		for (i = 0; i < VXD_MAX_REFS; i++)
			if (w->list[lx][i])
				slc[0x1a + 0x20 * lx + i] = w->list[lx][i]->slot;
	if (sh->has_pwt) {
		slc[0x13] = sh->luma_log2_weight_denom;
		slc[0x14] = sh->chroma_log2_weight_denom;
		for (lx = 0; lx < (sh->slice_type == 1 ? 2 : 1); lx++)
			for (i = 0; i <= sh->num_ref_idx_active[lx]; i++)
				for (k = 0; k < 6; k++)
					put16(slc, 0x5a + 0x180 * lx + 12 * i + 2 * k,
					      sh->weights[lx][i][k]);
	}
	slc[0x35b] = sh->slice_qp_delta;
	slc[0x35d] = sh->direct_spatial_mv_pred_flag;
	slc[0x35f] = sh->disable_deblocking_filter_idc;

	/* scaling lists: 7.4.2.2's fall-back rule A without an SPS matrix, B with */
	memcpy(s4, s->scal4, sizeof(s4));
	memcpy(s8, s->scal8, sizeof(s8));
	if (p->pic_scaling_matrix_present_flag) {
		memcpy(s4, p->scal4, sizeof(s4));
		memcpy(s8, p->scal8, sizeof(s8));
		resolve_lists(s4, s8, p->list_state, s->seq_scaling_matrix_present_flag ? s : NULL);
	}
	for (i = 0; i < 6; i++)
		for (k = 0; k < 16; k++)
			scal[16 * i + zz4[k]] = s4[i][k];
	for (i = 0; i < 2; i++)
		for (k = 0; k < 64; k++)
			scal[0x60 + 64 * i + zz8[k]] = s8[i][k];
}

static const u8 hw_slice_type[5] = { 1, 2, 0, 0, 0 };

#define DEADBEEF 0xdeadbeefu

struct stream {
	u32 *w;
	u32 n, max;
	bool overflow;
};

static void emit(struct stream *s, u32 v)
{
	if (s->n < s->max)
		s->w[s->n++] = v;
	else
		s->overflow = true;
}

static u32 *reserve(struct stream *s, u32 n)
{
	if (s->n + n > s->max) {
		s->overflow = true;
		return NULL;
	}
	s->n += n;
	return s->w + s->n - n;
}

/* 0x1nnn rrrr: n consecutive registers; 0x5nnn aaaa: n words to command block aaaa */
static void hdr(struct stream *s, u32 op, u32 addr, u32 n)
{
	emit(s, op << 28 | n << 16 | addr);
}

static u32 poc17(s32 v)
{
	u32 u = v;

	return (u & 0xffff) | ((u >> 15) & 0xffff0000);
}

static u32 le_word(const u8 *b, int o)
{
	return get32(b, o);
}

static void build(struct vxd_h264 *h, struct vxd_h264_work *w, u32 nslice, u32 bits,
		  struct vxd_slice_job *job)
{
	const u8 *pic = w->pic, *slc = w->slc, *scal = w->scal;
	const struct vxd_pic *cur = h->cur;
	u32 F = get16(pic, 6), w_mbs = get16(pic, 0) + 1, h_mbs = get16(pic, 2) + 1;
	u32 curb = pic[4], ndpb = pic[5], st = slc[0x12], stype = st % 5;
	u32 v = F & PF_ALWAYS ? 3 : 0, no_always = F & PF_ALWAYS ? 0 : 1;
	u32 struc, lt = 0, r0a00, r0a04, r0a08, r0a0c, r0a10, fh, ld, cd, nl0, nl1;
	u32 first_mb, mb_x, mb_y, mbaddr, mb_x2, mb_y2, alpha, beta, bitoff, skip, n, nal;
	u32 size, mode, w1400, i, l, *p, picregs[5];
	s32 qp;
	struct stream s = { job->words, 0, VXD_CMD_WORDS, false };

	struc = F & PF_FIELD ? (curb & 0x80 ? 1 : 0) : 2 | (F & PF_MBAFF) >> 1;
	for (i = 0; i < ndpb; i++)
		if ((pic[0xc + i] & 0x7f) != 0x7f)
			lt |= (pic[0xc + i] >> 7) << i;
	r0a00 = (((F & 0x800) << 7) ^ 0x40000) | v << 12 | no_always << 16 | 0x4000 |
		((F >> 3) & 0x800) | pic[0xd8] << 10 | ((F << 5) & 0x600) | (w_mbs - 1) |
		((F >> 4) & 0x100);
	r0a04 = ((F >> 13) & 1) | pic[0xd9] << 2 | ((F >> 6) & 2) | pic[0xdb] << 4 |
		((F >> 1) & 0x300) | ((pic[0xa5] << 16) & 0x1f0000) | ((pic[0xa6] << 24) & 0x1f000000);
	fh = h_mbs / ((F & PF_FIELD) + 1);
	r0a08 = ((fh * w_mbs) << 16) - 0x10000 + (fh << 8) - 0x100;
	r0a08 |= ((F >> 3) & 8) | ((F << 1) & 4) | (F & 1) << 1 | curb >> 7;
	ld = slc[0x13];
	cd = slc[0x14];
	nl0 = slc[0x15] & 0x1f;
	nl1 = slc[0x16] & 0x1f;
	if (!((F & PF_WP && stype == 0) || ((F & 0x600) == 0x200 && stype == 1))) {
		ld = cd = 5;
		if (stype == 2)
			nl0 = nl1 = 0;
	}
	first_mb = get16(slc, 0xc);
	mb_y = first_mb / w_mbs;
	mb_x = first_mb % w_mbs;
	if ((F & PF_MBAFF) && !(F & PF_FIELD))
		mb_y <<= 1;
	mbaddr = mb_y * w_mbs + mb_x;
	mb_y2 = mbaddr / w_mbs;
	mb_x2 = mbaddr % w_mbs;
	qp = (s8)slc[0x35b] + (s8)pic[0xa8] + 26;
	alpha = slc[0x17];
	beta = slc[0x18];
	r0a0c = ((alpha << 24) & 0xf000000) | (u32)slc[0x35f] << 28 | (u32)slc[0x35d] << 31 |
		struc << 18 | (beta & 0xf) << 20 | (u32)hw_slice_type[stype] << 16 | nslice |
		(u32)slc[0x35e] << 14;
	r0a10 = slc[0x15] | slc[0x16] << 5 | (u32)qp << 10 | mb_x2 << 16 | mb_y2 << 24;
	picregs[0] = r0a00;
	picregs[1] = r0a04;
	picregs[2] = r0a08;
	picregs[3] = r0a0c;
	picregs[4] = r0a10;

	/* prologue; [1] and [4] are filled at the end */
	emit(&s, 0x90000000);
	emit(&s, 0);
	emit(&s, h->bufs.ctx_a);
	for (i = 0; i < 5; i++)
		emit(&s, 0);
	emit(&s, 0xe0000410);		/* load the VLC table, 0x410 bytes */
	emit(&s, h->bufs.ctx_b);
	hdr(&s, 1, 0x08ec, 22);
	for (i = 0; i < 22; i++)
		emit(&s, h->const_regs[i]);
	/* the bitstream engine reads whole words from a word address: a NAL
	 * that does not start on one starts that many bytes into the first */
	nal = bits + get32(slc, 4);
	bitoff = get16(slc, 0x10) + 8 * (nal & 3);
	nal &= ~3u;
	skip = bitoff >> 5;
	n = get32(slc, 8) + (bits + get32(slc, 4) - nal) - 4 * skip;
	emit(&s, 0xb0000001);		/* bitstream: bit offset, bytes */
	emit(&s, bitoff & 31);
	emit(&s, n);
	emit(&s, 0xa0000000 | n);	/* ... from */
	emit(&s, nal + 4 * skip);
	hdr(&s, 1, 0x080c, 1);
	emit(&s, v == 3 ? 0x11 : 1 | v << 3);
	hdr(&s, 1, 0x0a00, 5);
	for (i = 0; i < 5; i++)
		emit(&s, picregs[i]);
	hdr(&s, 1, 0x0a18, 1);
	emit(&s, first_mb << 16);
	hdr(&s, 5, 0x0810, 1);
	emit(&s, v == 3 ? 0x11 : 1 | v << 3);
	hdr(&s, 5, 0x0ad8, 7);
	for (i = 0; i < 5; i++)
		emit(&s, picregs[i]);
	emit(&s, cur->mv);
	emit(&s, lt);
	if (v == 3) {
		static const u8 order[8][2] = {
			{ 0xa0, 16 }, { 0x60, 16 }, { 0, 4 }, { 0x30, 4 },
			{ 0x40, 4 }, { 0x10, 4 }, { 0x50, 4 }, { 0x20, 4 },
		};

		hdr(&s, 5, 0x0700, 56);
		for (i = 0; i < 8; i++)
			for (l = 0; l < order[i][1]; l++)
				emit(&s, le_word(scal, order[i][0] + 4 * l));
	}
	if (stype == 1) {
		u32 e = slc[0x3a], k = e & 0x7f, words1 = (slc[0x16] + 4) / 4;
		u8 inv[32];

		hdr(&s, 5, 0x0a50, 2 + 2 * ndpb);
		emit(&s, poc17(get32(pic, 0x1c)));
		emit(&s, poc17(get32(pic, 0x20)));
		for (i = 0; i < ndpb; i++) {
			emit(&s, poc17(get32(pic, 0x24 + 8 * i)));
			emit(&s, poc17(get32(pic, 0x28 + 8 * i)));
		}
		hdr(&s, 5, 0x0af4, 2 + 8 + words1);
		if (k > 15 || (pic[0xc + k] & 0x7f) == 0x7f || !h->pics[pic[0xc + k] & 0x7f].used) {
			emit(&s, DEADBEEF);
			emit(&s, DEADBEEF);
		} else {
			const struct vxd_pic *col = &h->pics[pic[0xc + k] & 0x7f];
			u32 bot;

			if (F & PF_FIELD) {
				bot = e >> 7;
			} else {
				s32 ct = get32(pic, 0x1c), cb = get32(pic, 0x20), m = min(ct, cb);
				s32 t = get32(pic, 0x24 + 8 * k), b = get32(pic, 0x28 + 8 * k);
				s32 dt = t - m, db = b - m;

				bot = (dt < 0 ? -dt : dt) >= (db < 0 ? -db : db);
			}
			/* bit 2: colocated picture field-coded, bit 4: not a frame
			 * (the kext's picture record +4, +0x14); frames only here */
			emit(&s, bot);
			emit(&s, col->mv);
		}
		memset(inv, 0xff, sizeof(inv));
		for (i = 32; i-- > 0;) {
			u8 b = slc[0x1a + i];

			if (b != 0xff)
				inv[(b & 0x1f) | ((b >> 3) & 0x10)] = i;
		}
		for (i = 0; i < 8; i++)
			emit(&s, le_word(inv, 4 * i));
		for (i = 0; i < words1; i++)
			emit(&s, le_word(slc, 0x3a + 4 * i));
	}
	if (stype <= 1) {
		u32 words0 = (slc[0x15] + 4) / 4;

		hdr(&s, 5, 0x0b3c, words0);
		for (i = 0; i < words0; i++)
			emit(&s, le_word(slc, 0x1a + 4 * i));
	}
	if (ndpb) {
		bool used[32] = { false };

		for (i = 0; i <= nl0; i++)
			if ((slc[0x1a + i] & 0x7f) != 0x7f)
				used[slc[0x1a + i] & 0x1f] = true;
		for (i = 0; i <= slc[0x16]; i++)
			if ((slc[0x3a + i] & 0x7f) != 0x7f)
				used[slc[0x3a + i] & 0x1f] = true;
		hdr(&s, 5, 0x1100, 2 * ndpb);
		for (i = 0; i < ndpb; i++) {
			u32 e = pic[0xc + i] & 0x7f;

			if (e == 0x7f || !used[i] || !h->pics[e].used) {
				emit(&s, DEADBEEF);
				emit(&s, DEADBEEF);
			} else {
				emit(&s, h->pics[e].y);
				emit(&s, h->pics[e].c);
			}
		}
	}
	if ((F & PF_WP && stype == 0) || ((F & 0x600) && stype == 1)) {
		u32 nref[2] = { slc[0x15], slc[0x16] };

		for (l = 0; l < (stype == 1 ? 2u : 1u); l++) {
			u32 base = 0x5a + 0x180 * l;

			hdr(&s, 5, 0x1200 + 0x100 * l, 64);
			p = reserve(&s, 64);
			if (!p)
				break;
			memset(p, 0, 64 * 4);
			for (i = 0; i <= nref[l] && i < 32; i++) {
				u32 e = base + 12 * i;

				p[i] = (get16(slc, e) & 0x1ff) | (get16(slc, e + 4) & 0x1ff) << 9 |
				       ((get16(slc, e + 8) << 18) & 0x7fc0000);
				p[32 + i] = slc[e + 2] | (get16(slc, e + 6) & 0xff) << 8 |
					    (get16(slc, e + 10) & 0xff) << 16;
			}
		}
	}
	size = ((h_mbs << 16) - 0x1000 + (w_mbs << 4) - 1);	/* (16h-1)<<12 | (16w-1) */
	mode = (v == 3 ? 0x10210000 : 0x10010000 | v << 20) | no_always << 13 | ((F << 8) & 0x3000);
	hdr(&s, 5, 0x1000, 10);
	emit(&s, size);
	emit(&s, size);
	emit(&s, mode);
	emit(&s, cur->y);
	emit(&s, cur->c);
	emit(&s, 0);
	emit(&s, h->bufs.intra);
	emit(&s, 0x00048004);		/* MC cache configuration */
	emit(&s, 0);
	emit(&s, ld | cd << 4);
	w1400 = ((alpha << 8) & 0xf00) | ((F << 16) & 0x800000) | (u32)slc[0x35f] << 12 |
		struc << 2 | (((F >> 8) & 6) | ((F >> 8) & 1)) << 17 | ((beta << 4) & 0xff) |
		hw_slice_type[stype];
	hdr(&s, 5, 0x1400, 1);
	emit(&s, w1400);
	hdr(&s, 5, 0x103c, 2);
	emit(&s, 0);
	emit(&s, h->bufs.stride & ~0x3fu);
	emit(&s, 0x60000000);
	job->words[1] = w1400;
	job->words[4] = (mb_x2 | mb_y2 << 8) << 16 | (((h_mbs >> (F & 1)) << 8) - 0x100) | (w_mbs - 1);
	job->nwords = s.overflow ? 0 : s.n;
	job->mode = mode;
	job->flags = (F & 2) | (nslice == 0 ? 1 : 0) | (F & PF_ALWAYS ? 0 : 8);
}

/* ---- entry points ---- */

static struct vxd_pic *free_slot(struct vxd_h264 *h)
{
	int i;

	for (;;) {
		for (i = 0; i < VXD_NSLOTS; i++)
			if (!h->pics[i].used)
				return &h->pics[i];
		if (!bump_one(h))	/* DPB full of pictures waiting for output */
			return NULL;
	}
}

static int new_picture(struct vxd_h264 *h, const struct vxd_slice_hdr *sh)
{
	const struct vxd_pps *pp = &h->pps[sh->pps_id];
	const struct vxd_sps *s = &h->sps[pp->sps_id];
	struct vxd_pic *c;
	s32 top, bot;
	int i, ret;

	vxd_h264_finish_pic(h);
	h->cur_sps = s;
	if (sh->nal_unit_type == 5) {
		/* IDR: everything out (no_output_of_prior_pics_flag ignored) and gone */
		for (i = 0; i < VXD_NSLOTS; i++)
			h->pics[i].ref = h->pics[i].long_term = false;
		while (bump_one(h))
			;
		for (i = 0; i < VXD_NSLOTS; i++)
			release_if_done(h, &h->pics[i]);
		h->max_lt_idx = -1;
	}
	compute_poc(h, s, sh, &top, &bot);
	c = free_slot(h);
	if (!c)
		return -ENOSPC;
	c->frame_num = sh->frame_num;
	c->top = top;
	c->bot = bot;
	c->poc = min(top, bot);
	c->ref = sh->nal_ref_idc != 0;
	c->long_term = c->mmco5 = false;
	c->idr = sh->nal_unit_type == 5;
	c->nal_ref_idc = sh->nal_ref_idc;
	c->output_needed = true;
	c->id = h->npics;
	c->y = c->c = c->mv = 0;
	c->priv = NULL;
	ret = h->ops->start_pic ? h->ops->start_pic(h->ops_ctx, c) : 0;
	if (ret)
		return ret;
	c->used = true;
	h->cur = c;
	h->npics++;
	h->nslice = 0;
	return 0;
}

int vxd_h264_nal(struct vxd_h264 *h, const u8 *nal, u32 len, u32 bits,
		 struct vxd_slice_job *job)
{
	struct vxd_h264_work *w = &h->work;
	struct vxd_slice_hdr *sh = &w->sh_new;
	u8 type, id;
	int ret;

	if (len < 2)
		return 0;
	type = nal[0] & 0x1f;
	switch (type) {
	case 7:
		ret = parse_sps(nal, len, &w->sps_new, &id);
		if (ret)
			return ret;
		h->sps[id] = w->sps_new;
		return 0;
	case 8:
		return parse_pps(h, nal, len);
	case 1:
	case 5:
		break;
	case 11:			/* end of stream */
	case 10:			/* end of sequence */
		vxd_h264_finish_pic(h);
		return 0;
	default:
		return 0;
	}
	ret = parse_slice(h, nal, len, sh);
	if (ret)
		return ret;
	if (sh->first_mb_in_slice == 0 || !h->cur) {
		ret = new_picture(h, sh);
		if (ret)
			return ret;
	}
	w->sh = *sh;
	ref_lists(h, &w->sh, w->list);
	fill_records(h, w, 0, len);
	build(h, w, h->nslice, bits, job);
	if (!job->nwords)
		return -EINVAL;
	job->pic = h->cur;
	job->first = h->nslice == 0;
	h->nslice++;
	return 1;
}
