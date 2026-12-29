/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Apple VXD - H.264 (AVC) command-stream builder
 *
 * Pure function of its inputs: no allocation, no MMIO, no V4L2 core, so
 * it builds unchanged in the host harness (scripts/vdec/host/) and is
 * diffed word for word against tools/ds-video/cmdstream.py --gen.
 */
#ifndef __APPLE_VXD_H264_CMD_H__
#define __APPLE_VXD_H264_CMD_H__

#include <linux/types.h>
#include <linux/v4l2-controls.h>

#include "apple-vxd-cmd.h"
#include "apple-vxd-h264-parse.h"

/* Hardware DPB slot of a reference list entry; slot == V4L2 dpb[] index. */
#define APPLE_VXD_H264_NO_REF		0xff
#define APPLE_VXD_H264_UNUSED_VA	0xdeadbeef

/* The CAVLC table travels by CMD_DMA, 0x440 bytes, every slice. */
#define APPLE_VXD_H264_VLC_BYTES	0x440
/* The A6 takes the table's first 520 entries (psb_video's table). */
#define APPLE_VXD390_H264_VLC_BYTES	0x410
#define APPLE_VXD390_H264_VLC_CRC32	0xe8de3979

/* Operating mode for frames of every format (CMDS 0x7008, payload +0x08). */
#define APPLE_VXD_H264_OPMODE_BASE	0x10010000

/* Device VAs of the decode context's own buffers (DecodeCreateH264VLD). */
struct apple_vxd_h264_bufs {
	u32 cavlc;			/* 0x1000, the 0x440-byte VLC table */
	u32 intra;			/* IntraBuffer */
	u32 stream_state;		/* StreamStateBuffer -> message w5 */
};

struct apple_vxd_h264_frame {
	const struct v4l2_ctrl_h264_sps *sps;
	const struct v4l2_ctrl_h264_pps *pps;
	const struct v4l2_ctrl_h264_decode_params *dp;
	/*
	 * Used when the PPS has V4L2_H264_PPS_FLAG_SCALING_MATRIX_PRESENT;
	 * flat (16) lists otherwise.
	 */
	const struct v4l2_ctrl_h264_scaling_matrix *scaling;
	const struct apple_vxd_h264_slice *slices;
	unsigned int nslices;
	/* Per slice: final RefPicList0/1 as DPB slots, NO_REF past the end. */
	const u8 (*ref_slots)[2][V4L2_H264_REF_LIST_LEN];

	u32 src_va;			/* OUTPUT buffer, byte 0 */
	u32 dst_luma, dst_chroma;	/* CAPTURE planes */
	u32 dst_stride;			/* luma row bytes (NV24's CbCr: twice) */
	u32 colocated;			/* CAPTURE's stored-MB parameter buffer */
	u32 dpb_luma[V4L2_H264_NUM_DPB_ENTRIES];	/* 0: not resolvable */
	u32 dpb_chroma[V4L2_H264_NUM_DPB_ENTRIES];
	/* Each reference's stored-MB buffer: the B co-located picture's. */
	u32 dpb_colocated[V4L2_H264_NUM_DPB_ENTRIES];
	/* Saved DPB slot identities belonging to each stored-MB buffer. */
	const u64 *dpb_ref_ts[V4L2_H264_NUM_DPB_ENTRIES];
	u16 dpb_ref_valid[V4L2_H264_NUM_DPB_ENTRIES];
	struct apple_vxd_h264_bufs bufs;
	bool first_picture;		/* first picture of the context */
	/*
	 * A6 (VXD390) command stream: rebased banks, the 8-word control
	 * header, the 0x1000/0x1400/0x103c blocks.  @colpic_bit4 sets bit 4 of
	 * the B-slice co-located word (the A6 kext's value is unresolved,
	 * docs/video/n42-vxd-port-spec-20261203.md section 8.1).
	 */
	bool vxd390;
	bool colpic_bit4;
};

int apple_vxd_h264_validate(const struct v4l2_ctrl_h264_sps *sps,
			    const struct v4l2_ctrl_h264_pps *pps,
			    const struct v4l2_ctrl_h264_scaling_matrix *scaling,
			    const char **why);
int apple_vxd_h264_build(struct apple_vxd_cmdbuf *cb,
			 const struct apple_vxd_h264_frame *f,
			 const char **why);
u32 apple_vxd_h264_colocated_size(unsigned int width_mbs,
				  unsigned int height_mbs);

#endif /* __APPLE_VXD_H264_CMD_H__ */
