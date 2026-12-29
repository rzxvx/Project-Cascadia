// SPDX-License-Identifier: GPL-2.0
/*
 * Apple VXD - V4L2 stateless m2m device
 *
 * Structure follows the rkvdec stateless template: one video node, a media
 * controller entity, mplane m2m queues with the request API mandatory on
 * the output queue, and the stateless H.264 control set.
 */
#include <linux/pm_runtime.h>

#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/videobuf2-dma-contig.h>

#include "apple-vxd.h"

/* Keep the same bitstream buffers across resolution changes up to 1080p. */
#define APPLE_VXD_MIN_BITSTREAM_SIZE	(SZ_2M + SZ_64K)

static struct apple_vxd_ctx *file_to_vxd_ctx(struct file *file)
{
	return container_of(file->private_data, struct apple_vxd_ctx, fh);
}

static void apple_vxd_reset_fmt(struct apple_vxd_ctx *ctx,
				struct v4l2_format *f, u32 fourcc)
{
	memset(f, 0, sizeof(*f));
	f->fmt.pix_mp.pixelformat = fourcc;
	f->fmt.pix_mp.field = V4L2_FIELD_NONE;
	f->fmt.pix_mp.colorspace = V4L2_COLORSPACE_REC709;
	f->fmt.pix_mp.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	f->fmt.pix_mp.quantization = V4L2_QUANTIZATION_DEFAULT;
	f->fmt.pix_mp.xfer_func = V4L2_XFER_FUNC_DEFAULT;
}

/*
 * Every MSVDX surface base register (luma and chroma reconstruction,
 * references) drops the low 12 bits, and the extended row stride counts
 * 64-byte units.  In a single-plane picture the chroma plane starts at
 * bytesperline * height, so the luma stride is rounded up to 256 bytes:
 * with the height a multiple of 16 that keeps the chroma plane 4 KiB
 * aligned behind a page-aligned buffer.  The CbCr plane follows with the
 * same stride (NV12, NV16, P010) or twice it (NV24); P010 has two bytes a
 * sample, the value in the top ten bits.
 */
#define APPLE_VXD_NV12_STRIDE_ALIGN	256

static void apple_vxd_fill_decoded_pixfmt(struct apple_vxd_ctx *ctx,
					  struct v4l2_pix_format_mplane *pix_mp)
{
	struct v4l2_plane_pix_format *plane = &pix_mp->plane_fmt[0];
	u32 bpl;

	v4l2_fill_pixfmt_mp(pix_mp, pix_mp->pixelformat,
			    pix_mp->width, pix_mp->height);
	switch (pix_mp->pixelformat) {
	case V4L2_PIX_FMT_NV12:
		bpl = ALIGN(pix_mp->width, APPLE_VXD_NV12_STRIDE_ALIGN);
		plane->sizeimage = bpl * pix_mp->height * 3 / 2;
		break;
	case V4L2_PIX_FMT_P010:
		bpl = ALIGN(2 * pix_mp->width, APPLE_VXD_NV12_STRIDE_ALIGN);
		plane->sizeimage = bpl * pix_mp->height * 3 / 2;
		break;
	case V4L2_PIX_FMT_NV16:
		bpl = ALIGN(pix_mp->width, APPLE_VXD_NV12_STRIDE_ALIGN);
		plane->sizeimage = bpl * pix_mp->height * 2;
		break;
	case V4L2_PIX_FMT_NV24:
		bpl = ALIGN(pix_mp->width, APPLE_VXD_NV12_STRIDE_ALIGN);
		plane->sizeimage = bpl * pix_mp->height * 3;
		break;
	default:
		return;
	}
	plane->bytesperline = bpl;
}

static const struct apple_vxd_decoded_fmt_desc *
apple_vxd_find_decoded_fmt(const struct apple_vxd_coded_fmt_desc *desc,
			   enum apple_vxd_image_fmt image_fmt)
{
	unsigned int i;

	for (i = 0; i < desc->num_decoded_fmts; i++)
		if (desc->decoded_fmts[i].image_fmt == image_fmt)
			return &desc->decoded_fmts[i];

	return NULL;
}

static u32 apple_vxd_enum_decoded_fmt(struct apple_vxd_ctx *ctx, int index,
				      enum apple_vxd_image_fmt image_fmt)
{
	const struct apple_vxd_decoded_fmt_desc *dfmt;

	if (image_fmt == APPLE_VXD_IMG_FMT_ANY)
		image_fmt = APPLE_VXD_IMG_FMT_420_8BIT;
	dfmt = apple_vxd_find_decoded_fmt(ctx->coded_fmt_desc, image_fmt);
	if (dfmt && !index)
		return dfmt->fourcc;
	return 0;
}

static bool apple_vxd_is_valid_fmt(struct apple_vxd_ctx *ctx, u32 fourcc,
				   enum apple_vxd_image_fmt image_fmt)
{
	return apple_vxd_enum_decoded_fmt(ctx, 0, image_fmt) == fourcc;
}

static const struct apple_vxd_coded_fmt_desc *
apple_vxd_find_coded_fmt_desc(struct apple_vxd_ctx *ctx, u32 fourcc)
{
	struct apple_vxd_dev *vxd = ctx->vxd;
	unsigned int i;

	for (i = 0; i < vxd->num_coded_fmts; i++)
		if (vxd->coded_fmts[i]->fourcc == fourcc)
			return vxd->coded_fmts[i];
	return NULL;
}

static void apple_vxd_reset_coded_fmt(struct apple_vxd_ctx *ctx)
{
	struct v4l2_format *f = &ctx->coded_fmt;

	/* apple_vxd_ctx_init() checked vxd->coded_fmts before calling us. */
	ctx->coded_fmt_desc = ctx->vxd->coded_fmts[0];
	apple_vxd_reset_fmt(ctx, f, ctx->coded_fmt_desc->fourcc);
	f->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	f->fmt.pix_mp.width = ctx->coded_fmt_desc->frmsize.min_width;
	f->fmt.pix_mp.height = ctx->coded_fmt_desc->frmsize.min_height;
	/* Same normalization as TRY_FMT: one plane, a usable bitstream size. */
	f->fmt.pix_mp.num_planes = 1;
	f->fmt.pix_mp.plane_fmt[0].sizeimage = APPLE_VXD_MIN_BITSTREAM_SIZE;

	if (ctx->coded_fmt_desc->ops->adjust_fmt)
		ctx->coded_fmt_desc->ops->adjust_fmt(ctx, f);
}

static void apple_vxd_reset_decoded_fmt(struct apple_vxd_ctx *ctx)
{
	struct v4l2_format *f = &ctx->decoded_fmt;
	u32 fourcc = apple_vxd_enum_decoded_fmt(ctx, 0, ctx->image_fmt);

	apple_vxd_reset_fmt(ctx, f, fourcc);
	f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	f->fmt.pix_mp.width = ctx->coded_fmt.fmt.pix_mp.width;
	f->fmt.pix_mp.height = ctx->coded_fmt.fmt.pix_mp.height;
	apple_vxd_fill_decoded_pixfmt(ctx, &f->fmt.pix_mp);
}

static int apple_vxd_image_fmt_changed(struct apple_vxd_ctx *ctx,
				       enum apple_vxd_image_fmt image_fmt)
{
	if (image_fmt == APPLE_VXD_IMG_FMT_ANY)
		return ctx->image_fmt != image_fmt;

	return apple_vxd_find_decoded_fmt(ctx->coded_fmt_desc, image_fmt) !=
	       apple_vxd_find_decoded_fmt(ctx->coded_fmt_desc, ctx->image_fmt);
}

static int apple_vxd_try_ctrl(struct v4l2_ctrl *ctrl)
{
	struct apple_vxd_ctx *ctx =
		container_of(ctrl->handler, struct apple_vxd_ctx, ctrl_hdl);
	const struct apple_vxd_coded_fmt_desc *desc = ctx->coded_fmt_desc;

	if (desc->ops->try_ctrl)
		return desc->ops->try_ctrl(ctx, ctrl);
	return 0;
}

/*
 * Also runs from v4l2_ctrl_handler_setup() inside apple_vxd_ctx_init(), so
 * the m2m context (and its queues) must exist before the controls do.
 */
static int apple_vxd_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct apple_vxd_ctx *ctx =
		container_of(ctrl->handler, struct apple_vxd_ctx, ctrl_hdl);
	const struct apple_vxd_coded_fmt_desc *desc = ctx->coded_fmt_desc;
	enum apple_vxd_image_fmt image_fmt;
	struct vb2_queue *vq;

	if (!desc->ops->get_image_fmt)
		return 0;

	image_fmt = desc->ops->get_image_fmt(ctx, ctrl);
	if (apple_vxd_image_fmt_changed(ctx, image_fmt)) {
		vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx,
				     V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
		if (vb2_is_busy(vq))
			return -EBUSY;

		ctx->image_fmt = image_fmt;
		apple_vxd_reset_decoded_fmt(ctx);
	}

	return 0;
}

const struct v4l2_ctrl_ops apple_vxd_ctrl_ops = {
	.try_ctrl = apple_vxd_try_ctrl,
	.s_ctrl = apple_vxd_s_ctrl,
};

static int apple_vxd_add_ctrls(struct apple_vxd_ctx *ctx,
			       const struct apple_vxd_ctrls *ctrls)
{
	unsigned int i;

	for (i = 0; i < ctrls->num_ctrls; i++) {
		v4l2_ctrl_new_custom(&ctx->ctrl_hdl, &ctrls->ctrls[i].cfg, ctx);
		if (ctx->ctrl_hdl.error)
			return ctx->ctrl_hdl.error;
	}

	return 0;
}

static int apple_vxd_init_ctrls(struct apple_vxd_ctx *ctx)
{
	struct apple_vxd_dev *vxd = ctx->vxd;
	unsigned int i, nctrls = 0;
	int ret;

	for (i = 0; i < vxd->num_coded_fmts; i++)
		nctrls += vxd->coded_fmts[i]->ctrls->num_ctrls;

	v4l2_ctrl_handler_init(&ctx->ctrl_hdl, nctrls);

	for (i = 0; i < vxd->num_coded_fmts; i++) {
		ret = apple_vxd_add_ctrls(ctx, vxd->coded_fmts[i]->ctrls);
		if (ret)
			goto err_free_handler;
	}

	ret = v4l2_ctrl_handler_setup(&ctx->ctrl_hdl);
	if (ret)
		goto err_free_handler;

	ctx->fh.ctrl_handler = &ctx->ctrl_hdl;
	return 0;

err_free_handler:
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
	return ret;
}

/* --- handler bodies (context based) ------------------------------------ */

static int apple_vxd_do_enum_framesizes(struct apple_vxd_ctx *ctx,
					struct v4l2_frmsizeenum *fsize)
{
	const struct apple_vxd_coded_fmt_desc *desc;

	if (fsize->index != 0)
		return -EINVAL;

	desc = apple_vxd_find_coded_fmt_desc(ctx, fsize->pixel_format);
	if (!desc)
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_CONTINUOUS;
	fsize->stepwise.min_width = 1;
	fsize->stepwise.max_width = desc->frmsize.max_width;
	fsize->stepwise.step_width = 1;
	fsize->stepwise.min_height = 1;
	fsize->stepwise.max_height = desc->frmsize.max_height;
	fsize->stepwise.step_height = 1;

	return 0;
}

/*
 * The V4L2 core fills device_caps, capabilities and bus_info (from the
 * node's parent device, "platform:207f00000.vxd", matching the media
 * device's default) before calling the driver.
 */
static void apple_vxd_fill_querycap(struct apple_vxd_dev *vxd,
				    struct v4l2_capability *cap)
{
	strscpy(cap->driver, APPLE_VXD_DRV_NAME, sizeof(cap->driver));
	strscpy(cap->card, APPLE_VXD_DRV_NAME, sizeof(cap->card));
}

static int apple_vxd_do_try_capture_fmt(struct apple_vxd_ctx *ctx,
					struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	const struct apple_vxd_coded_fmt_desc *coded_desc = ctx->coded_fmt_desc;

	if (!apple_vxd_is_valid_fmt(ctx, pix_mp->pixelformat, ctx->image_fmt))
		pix_mp->pixelformat =
			apple_vxd_enum_decoded_fmt(ctx, 0, ctx->image_fmt);

	/* Always apply the frmsize constraint of the coded end. */
	pix_mp->width = max(pix_mp->width, ctx->coded_fmt.fmt.pix_mp.width);
	pix_mp->height = max(pix_mp->height, ctx->coded_fmt.fmt.pix_mp.height);
	v4l2_apply_frmsize_constraints(&pix_mp->width, &pix_mp->height,
				       &coded_desc->frmsize);

	apple_vxd_fill_decoded_pixfmt(ctx, pix_mp);
	pix_mp->field = V4L2_FIELD_NONE;

	return 0;
}

static int apple_vxd_do_try_output_fmt(struct apple_vxd_ctx *ctx,
				       struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *pix_mp = &f->fmt.pix_mp;
	const struct apple_vxd_coded_fmt_desc *desc;

	desc = apple_vxd_find_coded_fmt_desc(ctx, pix_mp->pixelformat);
	if (!desc) {
		desc = ctx->vxd->coded_fmts[0];
		pix_mp->pixelformat = desc->fourcc;
	}

	v4l2_apply_frmsize_constraints(&pix_mp->width, &pix_mp->height,
				       &desc->frmsize);

	pix_mp->field = V4L2_FIELD_NONE;
	/* All coded formats are considered single planar for now. */
	pix_mp->num_planes = 1;

	if (desc->ops->adjust_fmt) {
		int ret;

		ret = desc->ops->adjust_fmt(ctx, f);
		if (ret)
			return ret;
	}

	/*
	 * One access unit per buffer (frame-based decode): one byte per
	 * pixel covers a level 4.2 1080p intra picture (about 2 MiB),
	 * userspace such as GStreamer leaves sizeimage to the driver.
	 */
	pix_mp->plane_fmt[0].sizeimage =
		max3(pix_mp->plane_fmt[0].sizeimage,
		     (u32)APPLE_VXD_MIN_BITSTREAM_SIZE,
		     (u32)PAGE_ALIGN(pix_mp->width * pix_mp->height));
	return 0;
}

static int apple_vxd_do_s_capture_fmt(struct apple_vxd_ctx *ctx,
				      struct v4l2_format *f)
{
	struct vb2_queue *vq;
	int ret;

	/* Change not allowed if queue is busy */
	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx,
			     V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (vb2_is_busy(vq))
		return -EBUSY;

	ret = apple_vxd_do_try_capture_fmt(ctx, f);
	if (ret)
		return ret;

	ctx->decoded_fmt = *f;
	return 0;
}

static int apple_vxd_do_s_output_fmt(struct apple_vxd_ctx *ctx,
				     struct v4l2_format *f)
{
	struct v4l2_m2m_ctx *m2m_ctx = ctx->fh.m2m_ctx;
	const struct v4l2_pix_format_mplane *coded = &ctx->coded_fmt.fmt.pix_mp;
	const struct apple_vxd_coded_fmt_desc *desc;
	struct v4l2_format *cap_fmt;
	struct vb2_queue *peer_vq, *vq;
	int ret;

	/*
	 * The iOS parser is one-stream-configuration-per-instance ("SPS
	 * changes not supported!"); resolution changes only within the
	 * same pixelformat.  Never while streaming.
	 */
	vq = v4l2_m2m_get_vq(m2m_ctx, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (vb2_is_streaming(vq))
		return -EBUSY;

	peer_vq = v4l2_m2m_get_vq(m2m_ctx, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (vb2_is_busy(peer_vq))
		return -EBUSY;

	ret = apple_vxd_do_try_output_fmt(ctx, f);
	if (ret)
		return ret;

	if (vb2_is_busy(vq) &&
	    (f->fmt.pix_mp.pixelformat != coded->pixelformat ||
	     f->fmt.pix_mp.plane_fmt[0].sizeimage > coded->plane_fmt[0].sizeimage))
		return -EBUSY;

	desc = apple_vxd_find_coded_fmt_desc(ctx, f->fmt.pix_mp.pixelformat);
	if (!desc)
		return -EINVAL;
	ctx->coded_fmt_desc = desc;
	ctx->coded_fmt = *f;

	/*
	 * Reset the decoded format; the user is mandated to set it again
	 * after we return.
	 */
	ctx->image_fmt = APPLE_VXD_IMG_FMT_ANY;
	apple_vxd_reset_decoded_fmt(ctx);

	/* Propagate colorspace information to capture. */
	cap_fmt = &ctx->decoded_fmt;
	cap_fmt->fmt.pix_mp.colorspace = f->fmt.pix_mp.colorspace;
	cap_fmt->fmt.pix_mp.xfer_func = f->fmt.pix_mp.xfer_func;
	cap_fmt->fmt.pix_mp.ycbcr_enc = f->fmt.pix_mp.ycbcr_enc;
	cap_fmt->fmt.pix_mp.quantization = f->fmt.pix_mp.quantization;

	return 0;
}

static int apple_vxd_do_enum_output_fmt(struct apple_vxd_ctx *ctx,
					struct v4l2_fmtdesc *f)
{
	if (f->index >= ctx->vxd->num_coded_fmts)
		return -EINVAL;
	f->pixelformat = ctx->vxd->coded_fmts[f->index]->fourcc;
	return 0;
}

static int apple_vxd_do_enum_capture_fmt(struct apple_vxd_ctx *ctx,
					 struct v4l2_fmtdesc *f)
{
	u32 fourcc;

	fourcc = apple_vxd_enum_decoded_fmt(ctx, f->index, ctx->image_fmt);
	if (!fourcc)
		return -EINVAL;
	f->pixelformat = fourcc;
	return 0;
}

/* --- ioctl entry points ------------------------------------------------ */

static int apple_vxd_enum_framesizes(struct file *file, void *priv,
				     struct v4l2_frmsizeenum *fsize)
{
	return apple_vxd_do_enum_framesizes(file_to_vxd_ctx(file), fsize);
}

static int apple_vxd_querycap(struct file *file, void *priv,
			      struct v4l2_capability *cap)
{
	apple_vxd_fill_querycap(video_drvdata(file), cap);
	return 0;
}

static int apple_vxd_try_capture_fmt(struct file *file, void *priv,
				     struct v4l2_format *f)
{
	return apple_vxd_do_try_capture_fmt(file_to_vxd_ctx(file), f);
}

static int apple_vxd_try_output_fmt(struct file *file, void *priv,
				    struct v4l2_format *f)
{
	return apple_vxd_do_try_output_fmt(file_to_vxd_ctx(file), f);
}

static int apple_vxd_s_capture_fmt(struct file *file, void *priv,
				   struct v4l2_format *f)
{
	return apple_vxd_do_s_capture_fmt(file_to_vxd_ctx(file), f);
}

static int apple_vxd_s_output_fmt(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	return apple_vxd_do_s_output_fmt(file_to_vxd_ctx(file), f);
}

static int apple_vxd_g_output_fmt(struct file *file, void *priv,
				  struct v4l2_format *f)
{
	*f = file_to_vxd_ctx(file)->coded_fmt;
	return 0;
}

static int apple_vxd_g_capture_fmt(struct file *file, void *priv,
				   struct v4l2_format *f)
{
	*f = file_to_vxd_ctx(file)->decoded_fmt;
	return 0;
}

static int apple_vxd_enum_output_fmt(struct file *file, void *priv,
				     struct v4l2_fmtdesc *f)
{
	return apple_vxd_do_enum_output_fmt(file_to_vxd_ctx(file), f);
}

static int apple_vxd_enum_capture_fmt(struct file *file, void *priv,
				      struct v4l2_fmtdesc *f)
{
	return apple_vxd_do_enum_capture_fmt(file_to_vxd_ctx(file), f);
}

static const struct v4l2_ioctl_ops apple_vxd_ioctl_ops = {
	.vidioc_querycap = apple_vxd_querycap,
	.vidioc_enum_framesizes = apple_vxd_enum_framesizes,

	.vidioc_try_fmt_vid_cap_mplane = apple_vxd_try_capture_fmt,
	.vidioc_try_fmt_vid_out_mplane = apple_vxd_try_output_fmt,
	.vidioc_s_fmt_vid_cap_mplane = apple_vxd_s_capture_fmt,
	.vidioc_s_fmt_vid_out_mplane = apple_vxd_s_output_fmt,
	.vidioc_g_fmt_vid_out_mplane = apple_vxd_g_output_fmt,
	.vidioc_g_fmt_vid_cap_mplane = apple_vxd_g_capture_fmt,
	.vidioc_enum_fmt_vid_out = apple_vxd_enum_output_fmt,
	.vidioc_enum_fmt_vid_cap = apple_vxd_enum_capture_fmt,

	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,

	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,

	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,

	.vidioc_decoder_cmd = v4l2_m2m_ioctl_stateless_decoder_cmd,
	.vidioc_try_decoder_cmd = v4l2_m2m_ioctl_stateless_try_decoder_cmd,
};

/* --- vb2 / m2m / media ops --------------------------------------------- */

static int apple_vxd_queue_setup(struct vb2_queue *vq, unsigned int *num_buffers,
				 unsigned int *num_planes, unsigned int sizes[],
				 struct device *alloc_devs[])
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(vq);
	struct v4l2_format *f;
	unsigned int i;

	f = V4L2_TYPE_IS_OUTPUT(vq->type) ? &ctx->coded_fmt : &ctx->decoded_fmt;

	if (*num_planes) {
		if (*num_planes != f->fmt.pix_mp.num_planes)
			return -EINVAL;

		for (i = 0; i < f->fmt.pix_mp.num_planes; i++) {
			if (sizes[i] < f->fmt.pix_mp.plane_fmt[i].sizeimage)
				return -EINVAL;
		}
	} else {
		*num_planes = f->fmt.pix_mp.num_planes;
		for (i = 0; i < f->fmt.pix_mp.num_planes; i++)
			sizes[i] = f->fmt.pix_mp.plane_fmt[i].sizeimage;
	}

	return 0;
}

static int apple_vxd_buf_prepare(struct vb2_buffer *vb)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	const struct v4l2_pix_format_mplane *capture = &ctx->decoded_fmt.fmt.pix_mp;
	unsigned int i;

	if (V4L2_TYPE_IS_OUTPUT(vb->type)) {
		unsigned long length = vb2_plane_size(vb, 0);

		if (!length || vb2_get_plane_payload(vb, 0) > length)
			return -EINVAL;
		return 0;
	}

	for (i = 0; i < capture->num_planes; ++i) {
		if (vb2_plane_size(vb, i) < capture->plane_fmt[i].sizeimage)
			return -EINVAL;
	}
	vb2_set_plane_payload(vb, 0, capture->plane_fmt[0].sizeimage);

	return 0;
}

static struct apple_vxd_buffer *vxd_buf(struct vb2_v4l2_buffer *vbuf)
{
	return container_of(vbuf, struct apple_vxd_buffer, base.vb);
}

/*
 * Every buffer gets a GART mapping for its whole life.  The command
 * stream names the bitstream by device address (the 0xa load command,
 * ds-vxd-cmdstream.md section 3.3) and the render target / DPB surfaces
 * the same way (section 6).  The mapping is the identity window
 * (low 32 bits of the DMA address), 4 KiB granular; vb2
 * dma-contig buffers are physically contiguous here (no IOMMU on this
 * node) and start page aligned.  Only page-table memory is written: no
 * register access, so this is safe with the firmware down.
 */
static int apple_vxd_buf_init(struct vb2_buffer *vb)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct apple_vxd_buffer *buf = vxd_buf(to_vb2_v4l2_buffer(vb));
	dma_addr_t dma = vb2_dma_contig_plane_dma_addr(vb, 0);
	dma_addr_t start = ALIGN_DOWN(dma, VXD_GART_PAGE_SIZE);
	size_t len = vb2_plane_size(vb, 0);
	int ret;

	ret = apple_vxd_gart_map(ctx->vxd, start,
				 ALIGN(dma + len, VXD_GART_PAGE_SIZE) - start,
				 &buf->map);
	if (ret) {
		dev_err(ctx->vxd->dev,
			"%s buffer %u: GART map of %pad (+%zu) failed: %d\n",
			V4L2_TYPE_IS_OUTPUT(vb->type) ? "output" : "capture",
			vb->index, &dma, len, ret);
		return ret;
	}
	buf->va = buf->map.va + (u32)(dma - start);

	if (V4L2_TYPE_IS_CAPTURE(vb->type) &&
	    ctx->coded_fmt_desc->ops->capture_aux_size) {
		size_t aux = ctx->coded_fmt_desc->ops->capture_aux_size(ctx);

		if (aux) {
			ret = apple_vxd_dev_buf_alloc(ctx->vxd, aux, &buf->aux);
			if (ret) {
				dev_err(ctx->vxd->dev,
					"capture buffer %u: %zu-byte side buffer: %d\n",
					vb->index, aux, ret);
				apple_vxd_gart_unmap(ctx->vxd, &buf->map);
				buf->va = 0;
				return ret;
			}
		}
	}
	return 0;
}

static void apple_vxd_buf_cleanup(struct vb2_buffer *vb)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct apple_vxd_buffer *buf = vxd_buf(to_vb2_v4l2_buffer(vb));

	apple_vxd_dev_buf_free(ctx->vxd, &buf->aux);
	apple_vxd_gart_unmap(ctx->vxd, &buf->map);
	buf->va = 0;
}

/* Device VA of plane 0 of a queued buffer (valid between buf_init and cleanup). */
u32 apple_vxd_buf_va(struct vb2_v4l2_buffer *vbuf)
{
	return vxd_buf(vbuf)->va;
}

/* Device VA of a CAPTURE buffer's side buffer, 0 if it has none. */
u32 apple_vxd_buf_aux_va(struct vb2_v4l2_buffer *vbuf)
{
	return vxd_buf(vbuf)->aux.va;
}

/* CPU address of a CAPTURE buffer's side buffer, NULL if it has none. */
void *apple_vxd_buf_aux_cpu(struct vb2_v4l2_buffer *vbuf)
{
	return vxd_buf(vbuf)->aux.va ? vxd_buf(vbuf)->aux.mem.vaddr : NULL;
}

/* Size of a CAPTURE buffer's side buffer, 0 if it has none. */
size_t apple_vxd_buf_aux_size(struct vb2_v4l2_buffer *vbuf)
{
	return vxd_buf(vbuf)->aux.va ? vxd_buf(vbuf)->aux.mem.size : 0;
}

static void apple_vxd_buf_queue(struct vb2_buffer *vb)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, vbuf);
}

static int apple_vxd_buf_out_validate(struct vb2_buffer *vb)
{
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	vbuf->field = V4L2_FIELD_NONE;
	return 0;
}

static void apple_vxd_buf_request_complete(struct vb2_buffer *vb)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_ctrl_request_complete(vb->req_obj.req, &ctx->ctrl_hdl);
}

static int apple_vxd_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(q);
	int ret;

	if (V4L2_TYPE_IS_CAPTURE(q->type))
		return 0;

	if (!ctx->coded_fmt_desc->ops->start)
		return 0;

	ret = ctx->coded_fmt_desc->ops->start(ctx);
	if (ret) {
		dev_err(ctx->vxd->dev,
			"failed to start decode context: %d\n", ret);
		return ret;
	}

	return 0;
}

static void apple_vxd_queue_cleanup(struct vb2_queue *vq, u32 state)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(vq);

	while (true) {
		struct vb2_v4l2_buffer *vbuf;

		if (V4L2_TYPE_IS_OUTPUT(vq->type))
			vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
		else
			vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);

		if (!vbuf)
			break;

		v4l2_ctrl_request_complete(vbuf->vb2_buf.req_obj.req,
					   &ctx->ctrl_hdl);
		v4l2_m2m_buf_done(vbuf, state);
	}
}

static void apple_vxd_stop_streaming(struct vb2_queue *q)
{
	struct apple_vxd_ctx *ctx = vb2_get_drv_priv(q);

	/* Its pictures in flight come back first; the watchdog bounds the wait. */
	wait_event_timeout(ctx->vxd->job_wq, !apple_vxd_ctx_busy(ctx),
			   msecs_to_jiffies(2 * APPLE_VXD_JOB_TIMEOUT_MS));
	if (V4L2_TYPE_IS_OUTPUT(q->type) && ctx->coded_fmt_desc->ops->stop)
		ctx->coded_fmt_desc->ops->stop(ctx);

	apple_vxd_queue_cleanup(q, VB2_BUF_STATE_ERROR);
}

static const struct vb2_ops apple_vxd_queue_ops = {
	.queue_setup = apple_vxd_queue_setup,
	.buf_init = apple_vxd_buf_init,
	.buf_cleanup = apple_vxd_buf_cleanup,
	.buf_prepare = apple_vxd_buf_prepare,
	.buf_queue = apple_vxd_buf_queue,
	.buf_out_validate = apple_vxd_buf_out_validate,
	.buf_request_complete = apple_vxd_buf_request_complete,
	.start_streaming = apple_vxd_start_streaming,
	.stop_streaming = apple_vxd_stop_streaming,
	/* 6.12 drops the queue lock in a blocking DQBUF only through these. */
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

/* The media node's only driver hooks are the request ops. */
static int apple_vxd_request_validate(struct media_request *req)
{
	unsigned int count;

	count = vb2_request_buffer_cnt(req);
	if (!count)
		return -ENOENT;
	else if (count > 1)
		return -EINVAL;

	return vb2_request_validate(req);
}

static const struct media_device_ops apple_vxd_media_ops = {
	.req_validate = apple_vxd_request_validate,
	.req_queue = v4l2_m2m_request_queue,
};

/* Whether a pixel pipe is free: device_run() reserves it under job_lock. */
static int apple_vxd_job_ready(void *priv)
{
	struct apple_vxd_ctx *ctx = priv;
	struct apple_vxd_dev *vxd = ctx->vxd;
	unsigned int i;

	for (i = 0; i < vxd->num_pipes; i++)
		if (!READ_ONCE(vxd->jobs[i].active))
			return 1;
	return 0;
}

/* A picture that never reaches the codec: its request's controls complete. */
static void apple_vxd_request_complete(struct apple_vxd_ctx *ctx,
				       struct vb2_v4l2_buffer *src)
{
	if (src->vb2_buf.req_obj.req)
		v4l2_ctrl_request_complete(src->vb2_buf.req_obj.req, &ctx->ctrl_hdl);
}

/*
 * One picture per pixel pipe: the picture's buffers leave their queues
 * here, it goes to a free pipe, and the mem2mem job ends at once, so the
 * framework can start the next picture on the other pipe.  The buffers
 * come back when the firmware answers (apple_vxd_job_end()).
 */
static void apple_vxd_device_run(void *priv)
{
	struct apple_vxd_ctx *ctx = priv;
	struct apple_vxd_dev *vxd = ctx->vxd;
	const struct apple_vxd_coded_fmt_desc *desc = ctx->coded_fmt_desc;
	struct apple_vxd_job *job = NULL;
	struct apple_vxd_run run = { };
	int ret;

	if (WARN_ON(!desc))
		return;

	run.src = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	run.dst = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);

	ret = pm_runtime_resume_and_get(vxd->dev);
	if (ret < 0)
		goto fail;

	apple_vxd_restart_hung(vxd);

	/* job_ready() saw a free pipe: this waits only if a job took it since. */
	wait_event_timeout(vxd->job_wq,
			   (job = apple_vxd_job_reserve(ctx, run.src, run.dst)), HZ);
	if (!job) {
		pm_runtime_put_autosuspend(vxd->dev);
		goto fail;
	}
	run.pipe = job->pipe;

	/*
	 * A system sleep took the firmware down with the domain: start it
	 * again before the job, as AppleD5500's submitCommandInternal does.
	 * Once it runs this returns at once.
	 */
	ret = apple_vxd_boot_firmware(vxd);
	if (ret) {
		apple_vxd_request_complete(ctx, run.src);
		apple_vxd_job_end(vxd, job, false);
	} else if (desc->ops->run(ctx, &run)) {
		apple_vxd_job_end(vxd, job, false);
	}
	v4l2_m2m_job_finish(vxd->m2m_dev, ctx->fh.m2m_ctx);
	return;

fail:
	apple_vxd_request_complete(ctx, run.src);
	v4l2_m2m_buf_done(run.dst, VB2_BUF_STATE_ERROR);
	v4l2_m2m_buf_done(run.src, VB2_BUF_STATE_ERROR);
	v4l2_m2m_job_finish(vxd->m2m_dev, ctx->fh.m2m_ctx);
}

static const struct v4l2_m2m_ops apple_vxd_m2m_ops = {
	.device_run = apple_vxd_device_run,
	.job_ready = apple_vxd_job_ready,
};

static int apple_vxd_queue_init(void *priv, struct vb2_queue *src_vq,
				struct vb2_queue *dst_vq)
{
	struct apple_vxd_ctx *ctx = priv;
	struct apple_vxd_dev *vxd = ctx->vxd;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->ops = &apple_vxd_queue_ops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	/*
	 * Frame-based decode: the driver walks the access unit and parses
	 * the slice headers itself, so the bitstream needs a kernel mapping.
	 */
	src_vq->dma_attrs = DMA_ATTR_ALLOC_SINGLE_PAGES;
	src_vq->buf_struct_size = sizeof(struct apple_vxd_buffer);
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &vxd->vdev_lock;
	src_vq->dev = vxd->v4l2_dev.dev;
	src_vq->supports_requests = true;
	src_vq->requires_requests = true;

	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->bidirectional = true;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	/*
	 * The VXD is not DMA-coherent, so coherent buffers are uncached for
	 * the CPU. Applications that read decoded pictures on the CPU can
	 * ask for cacheable buffers with V4L2_MEMORY_FLAG_NON_COHERENT; vb2
	 * then cleans them at QBUF and invalidates them at DQBUF.
	 * dma_alloc_noncontiguous() takes no other attribute, so the
	 * coherent path keeps a kernel mapping as well.
	 */
	dst_vq->dma_attrs = DMA_ATTR_ALLOC_SINGLE_PAGES;
	dst_vq->allow_cache_hints = 1;
	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->ops = &apple_vxd_queue_ops;
	dst_vq->buf_struct_size = sizeof(struct apple_vxd_buffer);
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &vxd->vdev_lock;
	dst_vq->dev = vxd->v4l2_dev.dev;

	return vb2_queue_init(dst_vq);
}

/* --- open / release ---------------------------------------------------- */

/*
 * The driver half of open(): everything except the v4l2_fh bookkeeping.
 * Order matters: the control handler setup runs s_ctrl, which inspects
 * the m2m queues, so the m2m context comes first.
 */
static int apple_vxd_ctx_init(struct apple_vxd_ctx *ctx)
{
	struct apple_vxd_dev *vxd = ctx->vxd;
	int ret;

	apple_vxd_reset_coded_fmt(ctx);
	apple_vxd_reset_decoded_fmt(ctx);

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(vxd->m2m_dev, ctx,
					    apple_vxd_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		ctx->fh.m2m_ctx = NULL;
		return ret;
	}

	ret = apple_vxd_init_ctrls(ctx);
	if (ret) {
		v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
		ctx->fh.m2m_ctx = NULL;
		return ret;
	}

	return 0;
}

/* The driver half of release(). */
static void apple_vxd_ctx_fini(struct apple_vxd_ctx *ctx)
{
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	v4l2_ctrl_handler_free(&ctx->ctrl_hdl);
}

static int apple_vxd_open(struct file *filp)
{
	struct video_device *vdev = video_devdata(filp);
	struct apple_vxd_dev *vxd = video_drvdata(filp);
	struct apple_vxd_ctx *ctx;
	int ret;

	/*
	 * Do not power on the block or boot the DEVA firmware on open: udev
	 * and media frameworks open the video node just to query capabilities.
	 * device_run() resumes the domain and boots the firmware on demand.
	 */
	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->vxd = vxd;
	v4l2_fh_init(&ctx->fh, vdev);

	ret = apple_vxd_ctx_init(ctx);
	if (ret) {
		v4l2_fh_exit(&ctx->fh);
		kfree(ctx);
		return ret;
	}

	filp->private_data = &ctx->fh;
	v4l2_fh_add(&ctx->fh);
	mutex_lock(&vxd->ctx_lock);
	list_add_tail(&ctx->node, &vxd->ctxs);
	mutex_unlock(&vxd->ctx_lock);
	return 0;
}

static int apple_vxd_release(struct file *filp)
{
	struct apple_vxd_ctx *ctx = file_to_vxd_ctx(filp);
	struct apple_vxd_dev *vxd = ctx->vxd;

	mutex_lock(&vxd->ctx_lock);
	list_del(&ctx->node);
	mutex_unlock(&vxd->ctx_lock);
	v4l2_fh_del(&ctx->fh);
	apple_vxd_ctx_fini(ctx);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);

	return 0;
}

static const struct v4l2_file_operations apple_vxd_fops = {
	.owner = THIS_MODULE,
	.open = apple_vxd_open,
	.release = apple_vxd_release,
	.poll = v4l2_m2m_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

/* --- registration ------------------------------------------------------ */

/*
 * Add one coded format to the device's table.  The codec units call this
 * during probe, before any V4L2 node exists; the first one added is the
 * default OUTPUT format.
 */
int apple_vxd_register_coded_fmt(struct apple_vxd_dev *vxd,
				 const struct apple_vxd_coded_fmt_desc *desc)
{
	if (vxd->num_coded_fmts >= ARRAY_SIZE(vxd->coded_fmts))
		return -ENOSPC;
	vxd->coded_fmts[vxd->num_coded_fmts++] = desc;
	return 0;
}

int apple_vxd_v4l2_init(struct apple_vxd_dev *vxd)
{
	int ret;

	if (!vxd->num_coded_fmts) {
		dev_err(vxd->dev, "v4l2: no coded formats registered, not exposing a node\n");
		return -ENODEV;
	}

	ret = v4l2_device_register(vxd->dev, &vxd->v4l2_dev);
	if (ret) {
		dev_err(vxd->dev, "failed to register v4l2 device\n");
		return ret;
	}

	vxd->m2m_dev = v4l2_m2m_init(&apple_vxd_m2m_ops);
	if (IS_ERR(vxd->m2m_dev)) {
		ret = PTR_ERR(vxd->m2m_dev);
		vxd->m2m_dev = NULL;
		v4l2_err(&vxd->v4l2_dev, "failed to init mem2mem device\n");
		goto err_unregister_v4l2;
	}

	vxd->vdev.lock = &vxd->vdev_lock;
	vxd->vdev.v4l2_dev = &vxd->v4l2_dev;
	vxd->vdev.fops = &apple_vxd_fops;
	vxd->vdev.release = video_device_release_empty;
	vxd->vdev.vfl_dir = VFL_DIR_M2M;
	vxd->vdev.device_caps = V4L2_CAP_STREAMING |
				V4L2_CAP_VIDEO_M2M_MPLANE;
	vxd->vdev.ioctl_ops = &apple_vxd_ioctl_ops;
	video_set_drvdata(&vxd->vdev, vxd);
	strscpy(vxd->vdev.name, APPLE_VXD_DRV_NAME, sizeof(vxd->vdev.name));

	/* bus_info stays empty: media_device_init() derives it from mdev.dev. */
	vxd->mdev.dev = vxd->dev;
	strscpy(vxd->mdev.model, APPLE_VXD_DRV_NAME, sizeof(vxd->mdev.model));
	media_device_init(&vxd->mdev);
	vxd->mdev.ops = &apple_vxd_media_ops;
	vxd->v4l2_dev.mdev = &vxd->mdev;

	ret = video_register_device(&vxd->vdev, VFL_TYPE_VIDEO, -1);
	if (ret) {
		v4l2_err(&vxd->v4l2_dev, "failed to register video device\n");
		goto err_cleanup_mc;
	}

	ret = v4l2_m2m_register_media_controller(vxd->m2m_dev, &vxd->vdev,
						 MEDIA_ENT_F_PROC_VIDEO_DECODER);
	if (ret) {
		v4l2_err(&vxd->v4l2_dev,
			 "failed to initialize v4l2 m2m media controller\n");
		goto err_unregister_vdev;
	}

	ret = media_device_register(&vxd->mdev);
	if (ret) {
		v4l2_err(&vxd->v4l2_dev, "failed to register media device\n");
		goto err_unregister_mc;
	}
	return 0;

err_unregister_mc:
	v4l2_m2m_unregister_media_controller(vxd->m2m_dev);
err_unregister_vdev:
	video_unregister_device(&vxd->vdev);
err_cleanup_mc:
	vxd->v4l2_dev.mdev = NULL;
	media_device_cleanup(&vxd->mdev);
	v4l2_m2m_release(vxd->m2m_dev);
	vxd->m2m_dev = NULL;
err_unregister_v4l2:
	v4l2_device_unregister(&vxd->v4l2_dev);
	return ret;
}

void apple_vxd_v4l2_cleanup(struct apple_vxd_dev *vxd)
{
	/* Never registered: the firmware file was missing or unusable. */
	if (!vxd->m2m_dev)
		return;

	media_device_unregister(&vxd->mdev);
	v4l2_m2m_unregister_media_controller(vxd->m2m_dev);
	video_unregister_device(&vxd->vdev);
	media_device_cleanup(&vxd->mdev);
	v4l2_m2m_release(vxd->m2m_dev);
	vxd->m2m_dev = NULL;
	v4l2_device_unregister(&vxd->v4l2_dev);
}
