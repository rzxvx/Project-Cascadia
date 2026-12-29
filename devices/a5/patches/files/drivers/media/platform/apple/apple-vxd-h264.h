/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * apple-vxd-h264.h -- the host half of H.264 decoding on the Apple A5's
 * PowerVR VXD390: header parsing, the reference picture machinery and the
 * per-slice command streams.  No hardware access here; apple-vxd.c owns the
 * decoder.  Also builds in userspace (tools/vxd/vxdc-test.c) so it can be
 * checked against the Python model (tools/vxd/h264fe.py, vxdbuild.py).
 */
#ifndef APPLE_VXD_H264_H
#define APPLE_VXD_H264_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/string.h>
#include <linux/errno.h>
#else
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
#endif

#define VXD_MAX_SPS	32
#define VXD_MAX_PPS	256
#define VXD_NSLOTS	16		/* DPB indices = picture slots */
#define VXD_MAX_REFS	32
#define VXD_CMD_WORDS	1024		/* longest slice stream: ~330 words */

struct vxd_sps {
	bool valid;
	u8 profile_idc, constraint_flags, level_idc;
	u8 chroma_format_idc, separate_colour_plane_flag;
	u8 bit_depth_luma_minus8, bit_depth_chroma_minus8;
	u8 seq_scaling_matrix_present_flag;
	u8 log2_max_frame_num, poc_type, log2_max_poc_lsb;
	u8 delta_pic_order_always_zero_flag;
	u8 num_ref_frames_in_poc_cycle;
	s32 offset_for_non_ref_pic, offset_for_top_to_bottom_field;
	s32 offset_for_ref_frame[256];
	u8 max_num_ref_frames, gaps_in_frame_num_allowed;
	u16 width_mbs, height_map_units;	/* the values, not minus 1 */
	u8 frame_mbs_only_flag, mb_adaptive_frame_field_flag;
	u8 direct_8x8_inference_flag;
	u32 crop_left, crop_right, crop_top, crop_bottom;	/* in pixels */
	bool reorder_known;
	u8 max_num_reorder_frames, max_dec_frame_buffering;
	u8 scal4[6][16], scal8[2][64];	/* resolved, zigzag scan order */
};

struct vxd_pps {
	bool valid;
	u8 sps_id;
	u8 entropy_coding_mode_flag, bottom_field_pic_order_in_frame_present_flag;
	u8 num_ref_idx_default[2];	/* minus 1 */
	u8 weighted_pred_flag, weighted_bipred_idc;
	s8 pic_init_qp_minus26, chroma_qp_index_offset, second_chroma_qp_index_offset;
	u8 deblocking_filter_control_present_flag, constrained_intra_pred_flag;
	u8 redundant_pic_cnt_present_flag, transform_8x8_mode_flag;
	u8 pic_scaling_matrix_present_flag;
	/* as sent: 0 absent, 1 present (list below), 2 use the default */
	u8 list_state[8];
	u8 scal4[6][16], scal8[2][64];
};

struct vxd_slice_hdr {
	u8 nal_ref_idc, nal_unit_type;
	u32 first_mb_in_slice;
	u8 slice_type;			/* % 5: 0 P, 1 B, 2 I, 3 SP, 4 SI */
	u8 pps_id;
	u16 frame_num;
	u8 field_pic_flag, bottom_field_flag;
	u16 idr_pic_id;
	u32 pic_order_cnt_lsb;
	s32 delta_pic_order_cnt_bottom, delta_pic_order_cnt[2];
	u8 direct_spatial_mv_pred_flag;
	u8 num_ref_idx_active[2];	/* minus 1 */
	u8 nrplm[2];
	struct { u8 idc; u32 val; } rplm[2][VXD_MAX_REFS + 1];
	bool has_pwt;
	u8 luma_log2_weight_denom, chroma_log2_weight_denom;
	s16 weights[2][VXD_MAX_REFS][6];	/* luma w, o, cb w, o, cr w, o */
	u8 no_output_of_prior_pics_flag, long_term_reference_flag;
	u8 adaptive_ref_pic_marking_mode_flag;
	u8 nmmco;
	struct { u8 op; u32 a, b; } mmco[66];
	u8 cabac_init_idc;
	s8 slice_qp_delta;
	u8 disable_deblocking_filter_idc;
	s8 slice_alpha_c0_offset_div2, slice_beta_offset_div2;
	u32 header_bits;		/* to the slice data, from the NAL header byte,
					 * in raw (escaped) bits, before cabac_alignment */
};

/* a decoded (or decoding) picture; the driver's buffers hang off priv */
struct vxd_pic {
	bool used;			/* slot taken: in the DPB or being decoded */
	u8 slot;
	u32 id;				/* decode order, for logs */
	u16 frame_num;
	s32 top, bot, poc;
	bool ref, long_term, idr, mmco5, output_needed;
	u8 lt_idx, nal_ref_idc;
	u32 y, c, mv;			/* device addresses (the driver fills them) */
	void *priv;
};

struct vxd_h264_ops {
	/* a new picture starts: give it an output buffer (y, c, mv, priv);
	 * -EAGAIN when none is free yet */
	int (*start_pic)(void *ctx, struct vxd_pic *p);
	/* p is next in output order */
	void (*output_pic)(void *ctx, struct vxd_pic *p);
	/* p left the DPB: its buffer and slot are free again */
	void (*release_pic)(void *ctx, struct vxd_pic *p);
};

/* fixed device addresses and the row stride, for the command builder */
struct vxd_h264_bufs {
	u32 intra, ctx_a, ctx_b;
	u32 stride;
};

/* the per-slice records, in the layout the command builder reads */
struct vxd_h264_work {
	u8 pic[0x100], slc[0x370], scal[0xe0];
	struct vxd_slice_hdr sh;	/* the current picture's latest slice */
	struct vxd_slice_hdr sh_new;	/* being parsed (too big for a kernel stack) */
	struct vxd_sps sps_new;
	struct vxd_pic *list[2][VXD_MAX_REFS + 1];
};

struct vxd_h264 {
	const struct vxd_h264_ops *ops;
	void *ops_ctx;
	struct vxd_sps sps[VXD_MAX_SPS];
	struct vxd_pps pps[VXD_MAX_PPS];
	struct vxd_pic pics[VXD_NSLOTS];
	struct vxd_pic *cur;
	const struct vxd_sps *cur_sps;	/* the active SPS of the stream */
	u32 npics;
	u32 nslice;			/* slices so far of the current picture */
	int max_lt_idx;			/* -1: none */
	s32 prev_ref_poc_msb, prev_ref_poc_lsb, poc_msb, poc_lsb;
	u32 prev_frame_num_offset, frame_num_offset;
	u16 prev_frame_num;
	bool prev_mmco5;
	s32 prev_mmco5_top;
	bool low_delay;			/* output in decode order, no reordering */
	u32 const_regs[22];		/* from the firmware file */
	struct vxd_h264_bufs bufs;
	struct vxd_h264_work work;
};

/* a slice ready for the decoder */
struct vxd_slice_job {
	u32 words[VXD_CMD_WORDS];
	u32 nwords;
	u32 mode;			/* the job message's operating mode */
	u32 flags;			/* the job message's flags, low 16 bits */
	struct vxd_pic *pic;
	bool first;
};

void vxd_h264_init(struct vxd_h264 *h, const struct vxd_h264_ops *ops, void *ctx);
/* forget the pictures (after a seek or a stop): releases all of them */
void vxd_h264_reset(struct vxd_h264 *h);

/* one NAL unit, without its start code.  SPS and PPS are stored; a slice
 * of a new picture finishes the previous one and starts the next (start_pic).
 * For a slice, *job is filled; bits is the device address of nal[0].
 * Returns 1 when job holds a slice, 0 when the NAL needs no decoding, or
 * -EAGAIN (no output buffer; call again with the same NAL), -EINVAL, -ENOTSUPP. */
int vxd_h264_nal(struct vxd_h264 *h, const u8 *nal, u32 len, u32 bits,
		 struct vxd_slice_job *job);
/* parse an SPS only (for the driver's format negotiation) */
int vxd_h264_peek_sps(const u8 *nal, u32 len, struct vxd_sps *sps, u8 *id);
/* the current picture is complete: reference marking and output */
void vxd_h264_finish_pic(struct vxd_h264 *h);
/* end of stream: everything in the DPB goes out */
void vxd_h264_flush(struct vxd_h264 *h);
/* frames the decoder may hold at once for this SPS (DPB + reorder) */
u32 vxd_h264_dpb_frames(const struct vxd_sps *s);

#endif
