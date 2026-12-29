// SPDX-License-Identifier: GPL-2.0
/*
 * Apple VXD - H.264 (AVC) command-stream builder
 *
 * The AVC path of the kext (CH264Decoder::HOST_H264DecodeFrame
 * 0xfffffff0062a15f0 -> DecodePictureInternal 0x62a0c00 ->
 * DecodeExecuteH264VLD 0x62c4c98, docs/periph/ds-vxd-cmdstream.md section
 * 16.3-16.6) builds one command chunk and one kind-1 packet (mailbox
 * 0x81) per slice, in Imagination's DXVA control-allocation format
 * (psb_video's dxva_fw_ctrl.h):
 *
 *   CTRL_ALLOC_HEADER        0x90000000 + 9 words (slice params, strides,
 *                            first/last MB, chroma format)
 *   CMD_DMA                  the 0x440-byte CAVLC table, type VLC
 *   REGVALPAIR               26 constant VLC table address registers
 *   SR_SETUP + BITSTREAM_DMA the slice NAL from the OUTPUT buffer, with
 *                            the core stripping emulation prevention
 *   REGVALPAIR               entropy front end: control, SPS0, PPS0, PIC0,
 *                            SLICE0, SLICE1, first MB
 *   RENDEC_BLOCK x n         entropy back end, scaling lists, B-slice POCs
 *                            and co-located picture, reference lists,
 *                            reference surfaces, prediction weights,
 *                            picture geometry, intra buffer, cache policy,
 *                            stride
 *   CMD_COMPLETION           0x60000000
 *
 * The chunks follow each other with no pad; there is no per-picture
 * (kind-4) chunk in the AVC path.  Apple's register numbers map onto the
 * public MSVDX layout as 0x6000 + off = VEC + off and 0x7000 + off =
 * CMDS + off (FE_SPS0 0x200, BE_FOC0 0x250, BE_SPS0 0x2d8,
 * BE_BASE_ADDR_CUR_PIC 0x2ec, BE_REF0 0x2f0, BE_COL_PIC0 0x2f4,
 * BE_LIST0 0x33c, H264_WEIGHTED_FACTORS_A 0x200, VLC_TABLE_ADDR0 0xec,
 * ENTDEC_FE/BE_CONTROL 0xc/0x10).
 *
 * Supported here, by apple_vxd_h264_validate() and the slice checks:
 * progressive frames in 4:2:0, 4:2:2 and 4:4:4 at 8 bits and 4:2:0 at
 * 10 bits, I, P and B slices, CAVLC and CABAC, 8x8 transform and scaling
 * matrices, lossless macroblocks (High 4:4:4 Predictive), explicit and
 * implicit weighted prediction.  Not supported: interlace (field pictures,
 * MBAFF), FMO/ASO, SP/SI slices, monochrome, separate colour planes, the
 * second deblock pass, alternate output.
 */
#include <linux/bitfield.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/string.h>

#include "apple-vxd-h264-cmd.h"

/* Entropy decoder (Apple 0x6000 bank = MSVDX VEC). */
#define VXD_H264_FE_CONTROL		0x600c
#define VXD_H264_BE_CONTROL		0x6010
#define VXD_H264_VLC_ADDR0		0x60ec	/* + 22 */
#define VXD_H264_VLC_ADDR_HI		0x61c0	/* + 2, the 4:2:2 tables */
#define VXD_H264_FE_SPS0		0x6200	/* SPS0 PPS0 PIC0 SLICE0 SLICE1 */
#define VXD_H264_FE_SLICE2		0x6218
#define VXD_H264_BE_FOC0		0x6250	/* current, then per DPB slot */
#define VXD_H264_BE_SPS0		0x62d8	/* ... SLICE1, CUR_PIC, REF0 */
#define VXD_H264_BE_COL_PIC0		0x62f4	/* COL_PIC, LIST0_INVERSE, LIST1 */
#define VXD_H264_BE_L0			0x633c
#define VXD_H264_SCALING		0xe000
#define VXD_H264_SCALING_444		0xe100	/* 4:4:4: the Cb and Cr 8x8 lists */
/* Render commands (Apple 0x7000 bank = MSVDX CMDS). */
#define VXD_H264_CMDS_SIZE		0x7000	/* display, coded, mode, Y, UV */
#define VXD_H264_CMDS_INTRA		0x7018
#define VXD_H264_CMDS_CACHE		0x701c
#define VXD_H264_CMDS_WEIGHT_DENOM	0x7024
#define VXD_H264_CMDS_STRIDE		0x7040
#define VXD_H264_CMDS_REFS		0x7100	/* Y, UV per DPB slot */
#define VXD_H264_CMDS_CHROMA		0x71b4
#define VXD_H264_CMDS_WEIGHTS(list)	(0x7200 + 0x100 * (list))

/* Apple's forced profile 3 translates to 0x11 on both ends (0x62c6564). */
#define VXD_H264_ENTDEC_CONTROL		0x11
#define VXD_H264_CACHE_POLICY		0x013c000c	/* 0x62c4788 */
#define VXD_H264_WEIGHTS_DEFAULT	0x55		/* 5 / 5 */
#define VXD_H264_SCALING_WORDS		56		/* 2 x 8x8 + 6 x 4x4 */
#define VXD_H264_SCALING_444_WORDS	64		/* 4 x 8x8 */
#define VXD_H264_SCALING_FLAT		0x10
#define VXD_H264_FIELD_FRAME		2		/* progressive */
#define VXD_H264_WEIGHT_WORDS		64		/* 32 factors, 32 offsets */

/*
 * The A6 (VXD390) banks: VEC = A9 - 0x5800, CMDS = A9 - 0x6000, scaling
 * 0xe000 -> 0x0700 (VXD390_buildH264PictureCommands 0x8062f1c0 [E]).
 */
#define VXD390_H264_FE_CONTROL		0x080c
#define VXD390_H264_BE_CONTROL		0x0810
#define VXD390_H264_VLC_ADDR0		0x08ec	/* + 21 */
#define VXD390_H264_FE_SPS0		0x0a00
#define VXD390_H264_FE_SLICE2		0x0a18
#define VXD390_H264_BE_FOC0		0x0a50
#define VXD390_H264_BE_SPS0		0x0ad8
#define VXD390_H264_BE_COL_PIC0		0x0af4
#define VXD390_H264_BE_L0		0x0b3c
#define VXD390_H264_SCALING		0x0700
#define VXD390_H264_CMDS_SIZE		0x1000	/* 10 words, to 0x1024 */
#define VXD390_H264_CMDS_REFS		0x1100
#define VXD390_H264_CMDS_WEIGHTS(list)	(0x1200 + 0x100 * (list))
#define VXD390_H264_CMDS_SLICE_PARAMS	0x1400
#define VXD390_H264_CMDS_ALT_FLAGS	0x103c	/* + the stride at 0x1040 */
#define VXD390_H264_CACHE_POLICY	0x00048004	/* 4 | 0x48 << 12 */
#define VXD390_H264_CTRL_WORDS		7	/* after 0x90000000 */

/* Slice codes of the core: I 0, P 1, B 2 (0xfffffff007a6e7b4). */
#define VXD_H264_CODE_I			0
#define VXD_H264_CODE_P			1
#define VXD_H264_CODE_B			2

/* The 26 constant VLC table registers (0xfffffff005597148 [E]). */
static const u32 vxd_h264_vlc_addr[] = {
	0x00026000, 0x000738a0, 0x000828f4, 0x000a312d, 0x000b5959,
	0x000c517b, 0x000d1196, 0x000db1ad, 0x000e21be, 0x000e59c8,
	0x000e79cd, 0x000eb1d3, 0x000ed1d8, 0x000f09dd, 0x000f71e7,
	0x001041f6, 0x1256a4dd, 0x01489292, 0x11248050, 0x000022a2,
	0x00002a02, 0x8108282a, 0x00000012,
};

static const u32 vxd_h264_vlc_addr_hi[] = {
	0x0010920e, 0x0010d216, 0x0010f21c,
};

/*
 * The A6's 22 (0x8063c1cc [E]): the A9's first 22 for the 520-entry table,
 * entries 15, 19 and 21 differing.
 */
static const u32 vxd390_h264_vlc_addr[] = {
	0x00026000, 0x000738a0, 0x000828f4, 0x000a312d, 0x000b5959,
	0x000c517b, 0x000d1196, 0x000db1ad, 0x000e21be, 0x000e59c8,
	0x000e79cd, 0x000eb1d3, 0x000ed1d8, 0x000f09dd, 0x000f71e7,
	0x000001f6, 0x1256a4dd, 0x01489292, 0x11248050, 0x00000002,
	0x00002a02, 0x0108282a,
};

/*
 * The scaling-list block (0x62c66b0): Inter Y and Intra Y 8x8, then the
 * 4x4 lists in this order of the H.264 list index (Intra Y, Inter Y,
 * Inter Cb, Intra Cb, Inter Cr, Intra Cr), each in raster order:
 * AppleD5500's scaling_list() parser (0xfffffff00629c918) stores
 * list[zigzag[i]], and its defaults (0xfffffff005596170) are raster tables,
 * which is also V4L2's order.
 */
static const u8 vxd_h264_scaling_4x4_order[6] = { 0, 3, 4, 1, 5, 2 };

static int vxd_h264_slice_code(u8 slice_type)
{
	switch (slice_type) {
	case V4L2_H264_SLICE_TYPE_I:
		return VXD_H264_CODE_I;
	case V4L2_H264_SLICE_TYPE_P:
		return VXD_H264_CODE_P;
	case V4L2_H264_SLICE_TYPE_B:
		return VXD_H264_CODE_B;
	default:
		return -EINVAL;
	}
}

u32 apple_vxd_h264_colocated_size(unsigned int width_mbs,
				  unsigned int height_mbs)
{
	/* (W * H * 0x80 + 0x41ff) & ~0xfff, 0xfffffff0062c3b8c [E] */
	return (width_mbs * height_mbs * 0x80 + 0x41ff) & ~0xfffU;
}

static bool vxd_h264_has_scaling(const struct v4l2_ctrl_h264_pps *pps)
{
	return pps->flags & V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT;
}

/*
 * A scaling factor is 1..255: a zero list means the control was never set.
 * 4:4:4 has 8x8 lists for Cb and Cr too.
 */
static bool vxd_h264_scaling_set(const struct v4l2_ctrl_h264_pps *pps,
				 const struct v4l2_ctrl_h264_scaling_matrix *m,
				 u32 chroma)
{
	unsigned int i, j;

	if (!m)
		return false;
	for (i = 0; i < 6; i++)
		for (j = 0; j < 16; j++)
			if (!m->scaling_list_4x4[i][j])
				return false;
	if (!(pps->flags & V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE))
		return true;
	for (i = 0; i < (chroma == 3 ? 6 : 2); i++)
		for (j = 0; j < 64; j++)
			if (!m->scaling_list_8x8[i][j])
				return false;
	return true;
}

int apple_vxd_h264_validate(const struct v4l2_ctrl_h264_sps *sps,
			    const struct v4l2_ctrl_h264_pps *pps,
			    const struct v4l2_ctrl_h264_scaling_matrix *scaling,
			    const char **why)
{
	u32 chroma = V4L2_H264_SPS_HAS_CHROMA_FORMAT(sps) ? sps->chroma_format_idc : 1;

	if (!(sps->flags & V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY))
		*why = "interlaced coding (frame_mbs_only_flag = 0)";
	else if (sps->flags & V4L2_H264_SPS_FLAG_SEPARATE_COLOUR_PLANE)
		*why = "separate colour planes";
	else if (chroma < 1 || chroma > 3)
		*why = "monochrome";
	else if (sps->bit_depth_chroma_minus8 != sps->bit_depth_luma_minus8)
		*why = "luma and chroma of different bit depths";
	else if (sps->bit_depth_luma_minus8 &&
		 (sps->bit_depth_luma_minus8 != 2 || chroma != 1))
		*why = "bit depth other than 8, or 10 in 4:2:0";
	else if (pps->num_slice_groups_minus1)
		*why = "slice groups (FMO)";
	else if (pps->weighted_bipred_idc > 2)
		*why = "weighted_bipred_idc out of range";
	else if (vxd_h264_has_scaling(pps) && !vxd_h264_scaling_set(pps, scaling, chroma))
		*why = "scaling matrices signalled but the SCALING_MATRIX control is not set";
	else
		return 0;
	return -EINVAL;
}

/* Bits of the slice NAL before slice_data(), escaped, NAL header included. */
static u32 vxd_h264_header_bits(const struct v4l2_ctrl_h264_pps *pps,
				const struct apple_vxd_h264_slice *sl)
{
	u32 bits = 8 + sl->header_bits_raw;

	/* CABAC slice data starts after cabac_alignment_one_bit padding. */
	if (pps->flags & V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE)
		bits = ALIGN(bits, 8);
	return bits;
}

/* POC registers: 17 bits, sign in bit 16 (0x62c66b0). */
static u32 vxd_h264_poc(s32 poc)
{
	return ((u32)poc >> 15 & 0x10000) | ((u32)poc & 0xffff);
}

/* Explicit weights in the bitstream (the kext's 0x62be348 condition). */
static bool vxd_h264_explicit_weights(const struct v4l2_ctrl_h264_pps *pps,
				      int code)
{
	return ((pps->flags & V4L2_H264_PPS_FLAG_WEIGHTED_PRED) &&
		code == VXD_H264_CODE_P) ||
	       (pps->weighted_bipred_idc == 1 && code == VXD_H264_CODE_B);
}

/* The weight tables go out for explicit and implicit modes (0x62c66b0). */
static bool vxd_h264_weight_tables(const struct v4l2_ctrl_h264_pps *pps,
				   int code)
{
	return ((pps->flags & V4L2_H264_PPS_FLAG_WEIGHTED_PRED) &&
		code == VXD_H264_CODE_P) ||
	       (pps->weighted_bipred_idc && code == VXD_H264_CODE_B);
}

static void vxd_h264_scaling_words(const struct apple_vxd_h264_frame *f,
				   u32 *w)
{
	const struct v4l2_ctrl_h264_scaling_matrix *m = f->scaling;
	u8 bytes[4 * VXD_H264_SCALING_WORDS];
	unsigned int i;

	memset(bytes, VXD_H264_SCALING_FLAT, sizeof(bytes));
	if (vxd_h264_has_scaling(f->pps) && m) {
		/* 8x8 lists only with the 8x8 transform (0x62be538). */
		if (f->pps->flags & V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE) {
			memcpy(&bytes[0], m->scaling_list_8x8[1], 64);
			memcpy(&bytes[64], m->scaling_list_8x8[0], 64);
		}
		for (i = 0; i < 6; i++)
			memcpy(&bytes[128 + 16 * i],
			       m->scaling_list_4x4[vxd_h264_scaling_4x4_order[i]],
			       16);
	}
	for (i = 0; i < VXD_H264_SCALING_WORDS; i++)
		w[i] = bytes[4 * i] | bytes[4 * i + 1] << 8 |
		       bytes[4 * i + 2] << 16 | (u32)bytes[4 * i + 3] << 24;
}

/*
 * 4:4:4's chroma 8x8 lists in V4L2's order (intra Cb, inter Cb, intra Cr,
 * inter Cr), where the luma block above starts with inter: flat unless
 * the PPS signals lists and the 8x8 transform is on.
 */
static void vxd_h264_scaling_words_444(const struct apple_vxd_h264_frame *f,
				       u32 *w)
{
	const struct v4l2_ctrl_h264_scaling_matrix *m = f->scaling;
	u8 bytes[4 * VXD_H264_SCALING_444_WORDS];
	unsigned int i;

	memset(bytes, VXD_H264_SCALING_FLAT, sizeof(bytes));
	if (vxd_h264_has_scaling(f->pps) && m &&
	    f->pps->flags & V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE)
		for (i = 0; i < 4; i++)
			memcpy(&bytes[64 * i], m->scaling_list_8x8[2 + i], 64);
	for (i = 0; i < VXD_H264_SCALING_444_WORDS; i++)
		w[i] = bytes[4 * i] | bytes[4 * i + 1] << 8 |
		       bytes[4 * i + 2] << 16 | (u32)bytes[4 * i + 3] << 24;
}

/* @n bytes of a reference list, four per word, low byte first. */
static unsigned int vxd_h264_pack_list(const u8 *list, unsigned int n, u32 *w)
{
	unsigned int i, words = DIV_ROUND_UP(n, 4);

	for (i = 0; i < words; i++)
		w[i] = 0;
	for (i = 0; i < 4 * words; i++)
		w[i / 4] |= (u32)list[i] << (8 * (i % 4));
	return words;
}

static bool vxd_h264_dpb_active(const struct v4l2_h264_dpb_entry *e)
{
	return (e->flags & V4L2_H264_DPB_ENTRY_FLAG_VALID) &&
	       (e->flags & V4L2_H264_DPB_ENTRY_FLAG_ACTIVE);
}

/*
 * B slices: the picture order counts (BE_FOC0/1, then TOP/BOT_FOC per
 * hardware DPB slot) and the co-located picture block (BE_COL_PIC0,
 * BE_BASE_ADDR_COL_PIC, BE_LIST0_INVERSE x 8, BE_LIST1), 0x62c66b0.
 * The co-located picture is RefPicList1[0].
 */
static void vxd_h264_emit_b(struct apple_vxd_cmdbuf *cb,
			    const struct apple_vxd_h264_frame *f,
			    const u8 *l0, const u8 *l1, u8 l1_minus1,
			    unsigned int highwater, u32 *w)
{
	u32 foc_reg = f->vxd390 ? VXD390_H264_BE_FOC0 : VXD_H264_BE_FOC0;
	u32 col_reg = f->vxd390 ? VXD390_H264_BE_COL_PIC0 : VXD_H264_BE_COL_PIC0;
	const struct v4l2_ctrl_h264_decode_params *dp = f->dp;
	u8 inverse[V4L2_H264_REF_LIST_LEN];
	unsigned int i, j, n;
	u8 col = l1[0];

	w[0] = vxd_h264_poc(dp->top_field_order_cnt);
	w[1] = vxd_h264_poc(dp->bottom_field_order_cnt);
	for (i = 0; i < highwater; i++) {
		const struct v4l2_h264_dpb_entry *e = &dp->dpb[i];
		bool active = vxd_h264_dpb_active(e);

		w[2 + 2 * i] = active ? vxd_h264_poc(e->top_field_order_cnt) : 0;
		w[3 + 2 * i] = active ? vxd_h264_poc(e->bottom_field_order_cnt) : 0;
	}
	apple_vxd_cmd_block(cb, foc_reg, 0, w, 2 + 2 * highwater);

	if (col < V4L2_H264_NUM_DPB_ENTRIES && f->dpb_colocated[col]) {
		const struct v4l2_h264_dpb_entry *e = &dp->dpb[col];
		s32 cur = min(dp->top_field_order_cnt, dp->bottom_field_order_cnt);
		s64 dtop = abs((s64)cur - e->top_field_order_cnt);
		s64 dbot = abs((s64)cur - e->bottom_field_order_cnt);

		/*
		 * Frame co-located picture: COL_NOTFRAME and COL_MBAFF clear,
		 * bottom field flag by POC distance, as psb_video and the kext.
		 */
		w[0] = (dbot <= dtop) | (f->colpic_bit4 ? BIT(4) : 0);
		w[1] = f->dpb_colocated[col];
	} else {
		w[0] = APPLE_VXD_H264_UNUSED_VA;
		w[1] = APPLE_VXD_H264_UNUSED_VA;
	}

	/*
	 * Stored motion names slots from the co-located picture's DPB, not
	 * this request's DPB. Userspace may reorder dpb[] between pictures.
	 * Translate those saved slots to the current L0 by CAPTURE timestamp.
	 * References absent from L0 stay NO_REF; descending order keeps the
	 * first position when a list contains a reference more than once.
	 */
	memset(inverse, APPLE_VXD_H264_NO_REF, sizeof(inverse));
	if (col < V4L2_H264_NUM_DPB_ENTRIES && f->dpb_ref_ts[col]) {
		for (i = V4L2_H264_REF_LIST_LEN; i--; ) {
			u8 slot = l0[i];

			if (slot >= V4L2_H264_NUM_DPB_ENTRIES)
				continue;
			for (j = 0; j < V4L2_H264_NUM_DPB_ENTRIES; j++)
				if ((f->dpb_ref_valid[col] & BIT(j)) &&
				    f->dpb_ref_ts[col][j] == dp->dpb[slot].reference_ts)
					inverse[j] = i;
		}
	}
	vxd_h264_pack_list(inverse, V4L2_H264_REF_LIST_LEN, &w[2]);
	n = vxd_h264_pack_list(l1, l1_minus1 + 1, &w[10]);
	apple_vxd_cmd_block(cb, col_reg, 0, w, 10 + n);
}

/*
 * H264_WEIGHTED_FACTORS/OFFSET A (list 0) and B (list 1), 32 entries each
 * (0x62c66b0, field layout as psb_video's msvdx_cmds_io2.h).
 * Implicit bi-prediction leaves the kext's tables unrefreshed (zero in a
 * fresh context); the core derives those weights from the POCs.
 */
static void vxd_h264_emit_weights(struct apple_vxd_cmdbuf *cb,
				  const struct apple_vxd_h264_frame *f,
				  const struct apple_vxd_h264_slice *sl,
				  const u8 *ref_slots, unsigned int list,
				  u8 n_minus1, int code, u32 *w)
{
	bool expl = vxd_h264_explicit_weights(f->pps, code);
	unsigned int i;

	memset(w, 0, VXD_H264_WEIGHT_WORDS * sizeof(*w));
	for (i = 0; expl && i <= n_minus1; i++) {
		const struct apple_vxd_h264_weight *wt = &sl->weights[list][i];

		if (ref_slots[i] == APPLE_VXD_H264_NO_REF)
			continue;
		w[i] = ((u32)wt->weight[2] & 0x1ff) << 18 |
		       ((u32)wt->weight[1] & 0x1ff) << 9 |
		       ((u32)wt->weight[0] & 0x1ff);
		w[32 + i] = (u32)(u8)wt->offset[2] << 16 |
			    (u32)(u8)wt->offset[1] << 8 | (u8)wt->offset[0];
	}
	apple_vxd_cmd_block(cb, f->vxd390 ? VXD390_H264_CMDS_WEIGHTS(list) :
					    VXD_H264_CMDS_WEIGHTS(list), 0, w,
			    VXD_H264_WEIGHT_WORDS);
}

static void vxd_h264_emit_slice(struct apple_vxd_cmdbuf *cb,
				const struct apple_vxd_h264_frame *f,
				unsigned int idx, int code)
{
	const struct v4l2_ctrl_h264_sps *sps = f->sps;
	const struct v4l2_ctrl_h264_pps *pps = f->pps;
	const struct apple_vxd_h264_slice *sl = &f->slices[idx];
	const u8 *l0 = f->ref_slots[idx][0];
	const u8 *l1 = f->ref_slots[idx][1];
	u32 w = sps->pic_width_in_mbs_minus1 + 1;
	u32 h = sps->pic_height_in_map_units_minus1 + 1;
	u32 mb_x = sl->first_mb_in_slice % w, mb_y = sl->first_mb_in_slice / w;
	u32 chroma = V4L2_H264_SPS_HAS_CHROMA_FORMAT(sps) ? sps->chroma_format_idc : 1;
	u32 wmode = !!(pps->flags & V4L2_H264_PPS_FLAG_WEIGHTED_PRED) |
		    pps->weighted_bipred_idc << 1;
	u32 hdr[VXD_CMD_SLICE_BLOCK_WORDS - 1] = { };
	u32 sps0, pps0, pic0, slice0, slice1, skip, bits, longterm = 0, cstride;
	unsigned int i, n, highwater = 0;
	bool min_bipred8, used[V4L2_H264_NUM_DPB_ENTRIES] = { };
	/*
	 * I slices zero both counts; P slices keep the parsed L1 count (the
	 * PPS default, 0x62a0058) as the kext does (0x62c5fb8).
	 */
	u8 l0_minus1 = code ? sl->num_ref_idx_l0_active_minus1 : 0;
	u8 l1_minus1 = code ? sl->num_ref_idx_l1_active_minus1 : 0;
	/* Scratch for one block at a time: the largest is the weight table. */
	u32 buf[VXD_H264_WEIGHT_WORDS];

	min_bipred8 = w > 80 && sps->level_idc > 30;
	sps0 = ((chroma >> 1) & 1) << 28 | sps->bit_depth_chroma_minus8 << 25 |
	       sps->bit_depth_luma_minus8 << 22 | 1 << 14 | 3 << 12 |
	       min_bipred8 << 11 |
	       !!(sps->flags & V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE) << 10 |
	       (chroma & 1) << 9 |
	       !!(sps->flags & V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY) << 8 | (w - 1);
	/* lossless macroblocks (High 4:4:4 Predictive), to the front and back end */
	if (sps->profile_idc == 244 &&
	    sps->flags & V4L2_H264_SPS_FLAG_QPPRIME_Y_ZERO_TRANSFORM_BYPASS)
		sps0 |= BIT(20);
	pps0 = ((u8)pps->second_chroma_qp_index_offset & 31) << 24 |
	       ((u8)pps->chroma_qp_index_offset & 31) << 16 |
	       pps->weighted_bipred_idc << 8 |
	       pps->num_slice_groups_minus1 << 4 |
	       !!(pps->flags & V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE) << 2 |
	       !!(pps->flags & V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED) << 1 |
	       !!(pps->flags & V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE);
	pic0 = (w * h - 1) << 16 | (h - 1) << 8 | !!f->dp->nal_ref_idc << 3;
	slice0 = sl->direct_spatial_mv_pred << 31 |
		 sl->disable_deblocking_filter_idc << 28 |
		 ((u8)sl->slice_alpha_c0_offset_div2 & 15) << 24 |
		 ((u8)sl->slice_beta_offset_div2 & 15) << 20 |
		 VXD_H264_FIELD_FRAME << 18 | code << 16 |
		 sl->cabac_init_idc << 14 | (idx & 0x3fff);
	slice1 = mb_y << 24 | mb_x << 16 |
		 ((26 + pps->pic_init_qp_minus26 + sl->slice_qp_delta) & 63) << 10 |
		 (l1_minus1 & 31) << 5 | (l0_minus1 & 31);

	/* CTRL_ALLOC_HEADER; MODE_CONFIG = weighted_pred | bipred_idc << 1. */
	hdr[0] = !!(pps->flags & V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED) << 23 |
		 wmode << 17 |
		 sl->disable_deblocking_filter_idc << 12 |
		 ((u8)sl->slice_alpha_c0_offset_div2 & 15) << 8 |
		 ((u8)sl->slice_beta_offset_div2 & 15) << 4 |
		 VXD_H264_FIELD_FRAME << 2 | code;
	/* NV24's CbCr rows hold two samples a pixel */
	cstride = chroma == 3 ? 2 * f->dst_stride : f->dst_stride;
	hdr[2] = cstride | cstride << 16;
	hdr[3] = mb_x | mb_y << 16;
	hdr[4] = (w - 1) | (h - 1) << 16;
	hdr[8] = sps->bit_depth_chroma_minus8 << 12 |
		 sps->bit_depth_luma_minus8 << 8 | chroma;
	apple_vxd_cmd_ctrl_alloc(cb, hdr);

	/* CAVLC table + its address registers, every slice. */
	apple_vxd_cmd_dma(cb, VXD_CMD_DMA_TYPE_VLC, APPLE_VXD_H264_VLC_BYTES,
			  f->bufs.cavlc);
	apple_vxd_cmd_group_open(cb, 0);
	for (i = 0; i < ARRAY_SIZE(vxd_h264_vlc_addr); i++)
		apple_vxd_cmd_reg(cb, VXD_H264_VLC_ADDR0 + 4 * i,
				  vxd_h264_vlc_addr[i]);
	for (i = 0; i < ARRAY_SIZE(vxd_h264_vlc_addr_hi); i++)
		apple_vxd_cmd_reg(cb, VXD_H264_VLC_ADDR_HI + 4 * i,
				  vxd_h264_vlc_addr_hi[i]);
	apple_vxd_cmd_group_close(cb);

	/*
	 * The slice NAL from its header byte: whole 32-bit words of header go
	 * by DMA offset, the rest by the SR bit offset (0x62c5b18 [E]).
	 */
	bits = vxd_h264_header_bits(pps, sl);
	skip = (bits & 0xffe0) >> 3;
	apple_vxd_cmd_slice_desc(cb, bits & 31, sl->nal_size - skip);
	apple_vxd_cmd_load(cb, f->src_va + sl->nal_offset + skip,
			   sl->nal_size - skip);

	/* Entropy front end. */
	apple_vxd_cmd_group_open(cb, 0);
	apple_vxd_cmd_reg(cb, VXD_H264_FE_CONTROL, VXD_H264_ENTDEC_CONTROL);
	apple_vxd_cmd_reg(cb, VXD_H264_FE_SPS0, sps0);
	apple_vxd_cmd_reg(cb, VXD_H264_FE_SPS0 + 4, pps0);
	apple_vxd_cmd_reg(cb, VXD_H264_FE_SPS0 + 8, pic0);
	apple_vxd_cmd_reg(cb, VXD_H264_FE_SPS0 + 12, slice0);
	apple_vxd_cmd_reg(cb, VXD_H264_FE_SPS0 + 16, slice1);
	apple_vxd_cmd_reg(cb, VXD_H264_FE_SLICE2, sl->first_mb_in_slice << 16);
	apple_vxd_cmd_group_close(cb);

	/* Entropy back end. */
	buf[0] = VXD_H264_ENTDEC_CONTROL;
	apple_vxd_cmd_block(cb, VXD_H264_BE_CONTROL, 0, buf, 1);

	for (i = 0; i < V4L2_H264_NUM_DPB_ENTRIES; i++) {
		const struct v4l2_h264_dpb_entry *e = &f->dp->dpb[i];

		if (!vxd_h264_dpb_active(e))
			continue;
		highwater = i + 1;
		if (e->flags & V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM)
			longterm |= BIT(i);
	}
	buf[0] = sps0;
	buf[1] = pps0;
	buf[2] = pic0;
	buf[3] = slice0;
	buf[4] = slice1;
	buf[5] = f->colocated;
	buf[6] = longterm;
	apple_vxd_cmd_block(cb, VXD_H264_BE_SPS0, 0, buf, 7);

	vxd_h264_scaling_words(f, buf);
	apple_vxd_cmd_block(cb, VXD_H264_SCALING, 0, buf,
			    VXD_H264_SCALING_WORDS);
	if (chroma == 3) {
		vxd_h264_scaling_words_444(f, buf);
		apple_vxd_cmd_block(cb, VXD_H264_SCALING_444, 0, buf,
				    VXD_H264_SCALING_444_WORDS);
	}

	if (code == VXD_H264_CODE_B)
		vxd_h264_emit_b(cb, f, l0, l1, l1_minus1, highwater, buf);

	if (code) {
		n = vxd_h264_pack_list(l0, l0_minus1 + 1, buf);
		apple_vxd_cmd_block(cb, VXD_H264_BE_L0, 0, buf, n);
	}

	/* Surfaces only for the references this slice's lists use. */
	for (i = 0; code && i <= l0_minus1; i++)
		if (l0[i] < V4L2_H264_NUM_DPB_ENTRIES)
			used[l0[i]] = true;
	for (i = 0; code == VXD_H264_CODE_B && i <= l1_minus1; i++)
		if (l1[i] < V4L2_H264_NUM_DPB_ENTRIES)
			used[l1[i]] = true;
	if (highwater) {
		for (i = 0; i < highwater; i++) {
			bool real = used[i] && f->dpb_luma[i];

			buf[2 * i] = real ? f->dpb_luma[i] : APPLE_VXD_H264_UNUSED_VA;
			buf[2 * i + 1] = real ? f->dpb_chroma[i] :
						APPLE_VXD_H264_UNUSED_VA;
		}
		apple_vxd_cmd_block(cb, VXD_H264_CMDS_REFS, VXD_CMD_BLOCK_FLAG_REFS,
				    buf, 2 * highwater);
	}

	if (vxd_h264_weight_tables(pps, code)) {
		vxd_h264_emit_weights(cb, f, sl, l0, 0, l0_minus1, code, buf);
		if (code == VXD_H264_CODE_B)
			vxd_h264_emit_weights(cb, f, sl, l1, 1, l1_minus1, code,
					      buf);
	}

	/* Picture geometry, operating mode, output. */
	buf[0] = (16 * h - 1) << 12 | (16 * w - 1);
	buf[1] = buf[0];
	buf[2] = APPLE_VXD_H264_OPMODE_BASE | 2 << 20 | (chroma != 0) << 12;
	buf[3] = f->dst_luma;
	buf[4] = f->dst_chroma;
	apple_vxd_cmd_block(cb, VXD_H264_CMDS_SIZE, 0, buf, 5);
	buf[0] = f->bufs.intra;
	apple_vxd_cmd_block(cb, VXD_H264_CMDS_INTRA, 0, buf, 1);
	/* Denominators: the slice's when explicit, 5 / 5 otherwise. */
	buf[0] = vxd_h264_explicit_weights(pps, code) ?
		 sl->chroma_log2_weight_denom << 4 | sl->luma_log2_weight_denom :
		 VXD_H264_WEIGHTS_DEFAULT;
	apple_vxd_cmd_block(cb, VXD_H264_CMDS_WEIGHT_DENOM, 0, buf, 1);
	buf[0] = VXD_H264_CACHE_POLICY;
	apple_vxd_cmd_block(cb, VXD_H264_CMDS_CACHE, 0, buf, 1);
	buf[0] = f->dst_stride & ~63U;
	apple_vxd_cmd_block(cb, VXD_H264_CMDS_STRIDE, 0, buf, 1);
	buf[0] = chroma;
	apple_vxd_cmd_block(cb, VXD_H264_CMDS_CHROMA, 0, buf, 1);

	apple_vxd_cmd_end_slice(cb);
}

/*
 * One A6 slice (VXD390_buildH264PictureCommands 0x8062f1c0 [E], word by
 * word in docs/video/n42-vxd-port-spec-20261203.md section 8.1): the A9
 * register values in rebased banks, an 8-word control header, the 0x410
 * byte CAVLC table with 22 address registers, the render-command words in
 * one 0x1000 block, the slice parameters again at 0x1400 and the stride
 * at 0x1040.  Progressive 8-bit 4:2:0 only (checked by the SPS control).
 */
static void vxd390_h264_emit_slice(struct apple_vxd_cmdbuf *cb,
				   const struct apple_vxd_h264_frame *f,
				   unsigned int idx, int code)
{
	const struct v4l2_ctrl_h264_sps *sps = f->sps;
	const struct v4l2_ctrl_h264_pps *pps = f->pps;
	const struct apple_vxd_h264_slice *sl = &f->slices[idx];
	const u8 *l0 = f->ref_slots[idx][0];
	const u8 *l1 = f->ref_slots[idx][1];
	u32 w = sps->pic_width_in_mbs_minus1 + 1;
	u32 h = sps->pic_height_in_map_units_minus1 + 1;
	u32 mb_x = sl->first_mb_in_slice % w, mb_y = sl->first_mb_in_slice / w;
	u32 wmode = !!(pps->flags & V4L2_H264_PPS_FLAG_WEIGHTED_PRED) |
		    pps->weighted_bipred_idc << 1;
	u32 hdr[VXD390_H264_CTRL_WORDS] = { };
	u32 sps0, pps0, pic0, slice0, slice1, params, skip, bits, longterm = 0;
	unsigned int i, n, highwater = 0;
	bool min_bipred8, used[V4L2_H264_NUM_DPB_ENTRIES] = { };
	u8 l0_minus1 = code ? sl->num_ref_idx_l0_active_minus1 : 0;
	u8 l1_minus1 = code ? sl->num_ref_idx_l1_active_minus1 : 0;
	u32 buf[VXD_H264_WEIGHT_WORDS];

	/* The A6 sets this for either condition (VXD390_h264FillSequenceParams). */
	min_bipred8 = w > 80 || sps->level_idc > 30;
	sps0 = 1 << 14 | 3 << 12 | min_bipred8 << 11 |
	       !!(sps->flags & V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE) << 10 |
	       1 << 9 |		/* chroma_format_idc 1 */
	       !!(sps->flags & V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY) << 8 | (w - 1);
	pps0 = ((u8)pps->second_chroma_qp_index_offset & 31) << 24 |
	       ((u8)pps->chroma_qp_index_offset & 31) << 16 |
	       pps->weighted_bipred_idc << 8 |
	       pps->num_slice_groups_minus1 << 4 |
	       !!(pps->flags & V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE) << 2 |
	       !!(pps->flags & V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED) << 1 |
	       !!(pps->flags & V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE);
	pic0 = (w * h - 1) << 16 | (h - 1) << 8 | !!f->dp->nal_ref_idc << 3;
	slice0 = sl->direct_spatial_mv_pred << 31 |
		 sl->disable_deblocking_filter_idc << 28 |
		 ((u8)sl->slice_alpha_c0_offset_div2 & 15) << 24 |
		 ((u8)sl->slice_beta_offset_div2 & 15) << 20 |
		 VXD_H264_FIELD_FRAME << 18 | code << 16 |
		 sl->cabac_init_idc << 14 | (idx & 0x3fff);
	slice1 = mb_y << 24 | mb_x << 16 |
		 ((26 + pps->pic_init_qp_minus26 + sl->slice_qp_delta) & 63) << 10 |
		 (l1_minus1 & 31) << 5 | (l0_minus1 & 31);
	/* The 0x1400 word, also control-header word 1. */
	params = !!(pps->flags & V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED) << 23 |
		 wmode << 17 |
		 sl->disable_deblocking_filter_idc << 12 |
		 ((u8)sl->slice_alpha_c0_offset_div2 & 15) << 8 |
		 ((u8)sl->slice_beta_offset_div2 & 15) << 4 |
		 VXD_H264_FIELD_FRAME << 2 | code;

	/*
	 * Control header: slice params, the 4 KiB extern-state buffer, 0,
	 * geometry and first MB, then the (unused) alternate output.
	 */
	hdr[0] = params;
	hdr[1] = f->bufs.stream_state;
	hdr[3] = (h - 1) << 8 | (w - 1) | (mb_x | mb_y << 8) << 16;
	apple_vxd_cmd_ctrl_alloc_n(cb, hdr, VXD390_H264_CTRL_WORDS);

	apple_vxd_cmd_dma(cb, VXD_CMD_DMA_TYPE_VLC, APPLE_VXD390_H264_VLC_BYTES,
			  f->bufs.cavlc);
	apple_vxd_cmd_group_open(cb, 0);
	for (i = 0; i < ARRAY_SIZE(vxd390_h264_vlc_addr); i++)
		apple_vxd_cmd_reg(cb, VXD390_H264_VLC_ADDR0 + 4 * i,
				  vxd390_h264_vlc_addr[i]);
	apple_vxd_cmd_group_close(cb);

	bits = vxd_h264_header_bits(pps, sl);
	skip = (bits & 0xffe0) >> 3;
	apple_vxd_cmd_slice_desc(cb, bits & 31, sl->nal_size - skip);
	apple_vxd_cmd_load(cb, f->src_va + sl->nal_offset + skip,
			   sl->nal_size - skip);

	apple_vxd_cmd_group_open(cb, 0);
	apple_vxd_cmd_reg(cb, VXD390_H264_FE_CONTROL, VXD_H264_ENTDEC_CONTROL);
	apple_vxd_cmd_reg(cb, VXD390_H264_FE_SPS0, sps0);
	apple_vxd_cmd_reg(cb, VXD390_H264_FE_SPS0 + 4, pps0);
	apple_vxd_cmd_reg(cb, VXD390_H264_FE_SPS0 + 8, pic0);
	apple_vxd_cmd_reg(cb, VXD390_H264_FE_SPS0 + 12, slice0);
	apple_vxd_cmd_reg(cb, VXD390_H264_FE_SPS0 + 16, slice1);
	apple_vxd_cmd_reg(cb, VXD390_H264_FE_SLICE2, sl->first_mb_in_slice << 16);
	apple_vxd_cmd_group_close(cb);

	buf[0] = VXD_H264_ENTDEC_CONTROL;
	apple_vxd_cmd_block(cb, VXD390_H264_BE_CONTROL, 0, buf, 1);

	for (i = 0; i < V4L2_H264_NUM_DPB_ENTRIES; i++) {
		const struct v4l2_h264_dpb_entry *e = &f->dp->dpb[i];

		if (!vxd_h264_dpb_active(e))
			continue;
		highwater = i + 1;
		if (e->flags & V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM)
			longterm |= BIT(i);
	}
	buf[0] = sps0;
	buf[1] = pps0;
	buf[2] = pic0;
	buf[3] = slice0;
	buf[4] = slice1;
	buf[5] = f->colocated;
	buf[6] = longterm;
	apple_vxd_cmd_block(cb, VXD390_H264_BE_SPS0, 0, buf, 7);

	vxd_h264_scaling_words(f, buf);
	apple_vxd_cmd_block(cb, VXD390_H264_SCALING, 0, buf,
			    VXD_H264_SCALING_WORDS);

	if (code == VXD_H264_CODE_B)
		vxd_h264_emit_b(cb, f, l0, l1, l1_minus1, highwater, buf);

	if (code) {
		n = vxd_h264_pack_list(l0, l0_minus1 + 1, buf);
		apple_vxd_cmd_block(cb, VXD390_H264_BE_L0, 0, buf, n);
	}

	for (i = 0; code && i <= l0_minus1; i++)
		if (l0[i] < V4L2_H264_NUM_DPB_ENTRIES)
			used[l0[i]] = true;
	for (i = 0; code == VXD_H264_CODE_B && i <= l1_minus1; i++)
		if (l1[i] < V4L2_H264_NUM_DPB_ENTRIES)
			used[l1[i]] = true;
	if (highwater) {
		for (i = 0; i < highwater; i++) {
			bool real = used[i] && f->dpb_luma[i];

			buf[2 * i] = real ? f->dpb_luma[i] : APPLE_VXD_H264_UNUSED_VA;
			buf[2 * i + 1] = real ? f->dpb_chroma[i] :
						APPLE_VXD_H264_UNUSED_VA;
		}
		/* No 0x08000000 flag on the A6's reference block. */
		apple_vxd_cmd_block(cb, VXD390_H264_CMDS_REFS, 0, buf, 2 * highwater);
	}

	if (vxd_h264_weight_tables(pps, code)) {
		vxd_h264_emit_weights(cb, f, sl, l0, 0, l0_minus1, code, buf);
		if (code == VXD_H264_CODE_B)
			vxd_h264_emit_weights(cb, f, sl, l1, 1, l1_minus1, code,
					      buf);
	}

	/*
	 * Display and coded size, mode, Y, UV, 0, intra buffer, cache policy,
	 * 0, weight denominators: one block.
	 */
	buf[0] = (16 * h - 1) << 12 | (16 * w - 1);
	buf[1] = buf[0];
	buf[2] = APPLE_VXD_H264_OPMODE_BASE | 2 << 20 | 1 << 12;
	buf[3] = f->dst_luma;
	buf[4] = f->dst_chroma;
	buf[5] = 0;
	buf[6] = f->bufs.intra;
	buf[7] = VXD390_H264_CACHE_POLICY;
	buf[8] = 0;
	buf[9] = vxd_h264_explicit_weights(pps, code) ?
		 sl->chroma_log2_weight_denom << 4 | sl->luma_log2_weight_denom :
		 VXD_H264_WEIGHTS_DEFAULT;
	apple_vxd_cmd_block(cb, VXD390_H264_CMDS_SIZE, 0, buf, 10);

	buf[0] = params;
	apple_vxd_cmd_block(cb, VXD390_H264_CMDS_SLICE_PARAMS, 0, buf, 1);

	/* No alternate output: flags 0, then the row stride. */
	buf[0] = 0;
	buf[1] = f->dst_stride & ~63U;
	apple_vxd_cmd_block(cb, VXD390_H264_CMDS_ALT_FLAGS, 0, buf, 2);

	apple_vxd_cmd_end_slice(cb);
}

/*
 * One picture: per slice, the chunk and its kind-1 packet (payload as
 * 0x62c4c98 fills it).  Returns 0, or -EINVAL / -ENOSPC with @why set;
 * the buffer is then unusable for this picture.
 */
int apple_vxd_h264_build(struct apple_vxd_cmdbuf *cb,
			 const struct apple_vxd_h264_frame *f,
			 const char **why)
{
	u32 opmode = APPLE_VXD_H264_OPMODE_BASE | 2 << 20 | 1 << 12;
	unsigned int i;
	int ret;

	*why = NULL;
	ret = apple_vxd_h264_validate(f->sps, f->pps, f->scaling, why);
	if (ret)
		return ret;
	if (!f->nslices) {
		*why = "no slices";
		return -EINVAL;
	}

	for (i = 0; i < f->nslices; i++) {
		const struct apple_vxd_h264_slice *sl = &f->slices[i];
		int code = vxd_h264_slice_code(sl->slice_type);
		u32 off, bytes, *p;

		if (code < 0) {
			*why = "SP/SI slices are not supported";
			return -EINVAL;
		}
		if (vxd_h264_header_bits(f->pps, sl) >= 0x10000 ||
		    (vxd_h264_header_bits(f->pps, sl) & 0xffe0) >> 3 >= sl->nal_size) {
			*why = "slice header longer than the NAL";
			return -EINVAL;
		}

		if (f->vxd390)
			vxd390_h264_emit_slice(cb, f, i, code);
		else
			vxd_h264_emit_slice(cb, f, i, code);
		ret = apple_vxd_cmdbuf_chunk_end_exact(cb, &off, &bytes);
		if (ret) {
			*why = "command buffer full or misused";
			return ret;
		}

		p = apple_vxd_cmdbuf_add_packet(cb, VXD_PKT_MAGIC0,
						VXD_PKT_H264_PAYLOAD);
		if (!p) {
			*why = "packet list full";
			return -ENOSPC;
		}
		/* On the A6, 0x10 means "GART changed": the submit sets it. */
		p[VXD_PKT_FLAGS / 4] = (i ? 0 : 1) |
				       (!i && f->first_picture && !f->vxd390 ? 0x10 : 0);
		p[VXD_PKT_W4 / 4] = opmode;
		p[VXD_PKT_CMD_BYTES / 4] = bytes;
		p[VXD_PKT_W2 / 4] = cb->va + off;
		p[VXD_PKT_W5 / 4] = f->bufs.stream_state;
		p[VXD_PKT_KIND / 4] = VXD_PKT_KIND_PICTURE;
		p[VXD_PKT_NOT_REF / 4] = !f->dp->nal_ref_idc;
	}
	return 0;
}
