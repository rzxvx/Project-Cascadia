// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple S5L8940X / S5L8942X (A5) M2Scaler hardware CSC & polyphase scaler
 *
 * V4L2 memory-to-memory driver for the Samsung-derived M2Scaler block
 * (0x38300000, IRQ 9) in the HPERF-NRT domain. Supports hardware NV12/NV16/
 * YUYV <-> XBGR32(BGRx)/ABGR32(BGRA)/RGB565 color-space conversion (BT.601 /
 * BT.709, video and full range) and 8-tap H / 4-tap V 9-phase scaling,
 * with VB2 DMA-contig buffers for zero-copy DMABUF sharing with apple-vxd.
 */

#include <linux/clk.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/overflow.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-contig.h>
#include <media/videobuf2-v4l2.h>

#include "apple-m2scaler-filters.h"

#define M2SCALER_NAME			"apple-m2scaler"
#define M2SCALER_MIN_W			16U
#define M2SCALER_MIN_H			16U
#define M2SCALER_MAX_W			4096U
#define M2SCALER_MAX_H			4096U
#define M2SCALER_TIMEOUT_MS		250U

/* M2Scaler Samsung HAL MMIO registers (0x38300000) */
#define SC_STATUS			0x000
#define  SC_STATUS_BUSY			BIT(1)
#define SC_CTRL				0x004
#define  SC_CTRL_START			BIT(0)
#define  SC_CTRL_SW_RESET		BIT(1)
#define  SC_CTRL_CSC_EN			BIT(8)
#define  SC_CTRL_DST_VIDEO_RANGE	BIT(9)
#define  SC_CTRL_SRC_VIDEO_RANGE	BIT(10)
#define SC_IRQ_EN			0x008
#define  SC_IRQ_DONE			BIT(0)
#define SC_IRQ_STAT			0x00c
#define SC_SRC_CFG			0x010
#define SC_SRC_ADDR0			0x014
#define SC_SRC_ADDR1			0x018
#define SC_SRC_STRIDE			0x01c
#define SC_SRC_OFFSET			0x020
#define SC_SRC_SIZE			0x024
#define SC_SRC_CHROMA_OFFSET		0x028
#define SC_DST_CFG			0x030
#define SC_DST_ADDR0			0x034
#define SC_DST_ADDR1			0x038
#define SC_DST_STRIDE			0x03c
#define SC_DST_SIZE			0x040
#define SC_DST_OFFSET			0x044
#define SC_H_RATIO			0x050
#define SC_V_RATIO			0x054
#define SC_ROTATION			0x058
#define SC_COEFF_H_LUMA			0x060	/* 9 phases * 4 u32 */
#define SC_COEFF_V_LUMA			0x0f0	/* 9 phases * 2 u32 */
#define SC_COEFF_H_CHROMA		0x140	/* 9 phases * 4 u32 */
#define SC_COEFF_V_CHROMA		0x1d0	/* 9 phases * 2 u32 */
#define SC_CSC_COEFF_BASE		0x220	/* 9 u32 */
#define SC_DITHER			0x250
#define SC_HW_VERSION			0x260

/* Hardware pixel format codes for S5L894x (hwver 0x00070000) */
#define SC_FMT_NV12			0x0
#define SC_FMT_NV16			0x2
#define SC_FMT_NV24			0x3
#define SC_FMT_RGB565			0x4
#define SC_FMT_ARGB1555			0x5
#define SC_FMT_BGRA8888			0x6
#define SC_FMT_YUYV			0xa

/* DART-NRT diagnostic registers (0x38b00000) */
#define DART_CONFIG			0x00c
#define DART_ERROR			0x010
#define DART_ERROR_ADDR			0x014

struct m2scaler_fmt {
	u32 fourcc;
	u8 hw_fmt;
	u8 bpp_p0;		/* bytes per pixel in plane 0 */
	u8 num_hw_planes;	/* 1 for packed, 2 for semi-planar Y+UV */
	u8 chroma_hdiv;		/* 1 or 2 */
	u8 chroma_vdiv;		/* 1 or 2 */
	bool is_yuv;
};

static const struct m2scaler_fmt m2scaler_formats[] = {
	{
		.fourcc = V4L2_PIX_FMT_NV12,
		.hw_fmt = SC_FMT_NV12,
		.bpp_p0 = 1,
		.num_hw_planes = 2,
		.chroma_hdiv = 2,
		.chroma_vdiv = 2,
		.is_yuv = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_XBGR32,	/* BGRx in memory = CoreVideo BGRA */
		.hw_fmt = SC_FMT_BGRA8888,
		.bpp_p0 = 4,
		.num_hw_planes = 1,
		.chroma_hdiv = 1,
		.chroma_vdiv = 1,
		.is_yuv = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_ABGR32,	/* BGRA in memory */
		.hw_fmt = SC_FMT_BGRA8888,
		.bpp_p0 = 4,
		.num_hw_planes = 1,
		.chroma_hdiv = 1,
		.chroma_vdiv = 1,
		.is_yuv = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_RGB565,
		.hw_fmt = SC_FMT_RGB565,
		.bpp_p0 = 2,
		.num_hw_planes = 1,
		.chroma_hdiv = 1,
		.chroma_vdiv = 1,
		.is_yuv = false,
	},
	{
		.fourcc = V4L2_PIX_FMT_NV16,
		.hw_fmt = SC_FMT_NV16,
		.bpp_p0 = 1,
		.num_hw_planes = 2,
		.chroma_hdiv = 2,
		.chroma_vdiv = 1,
		.is_yuv = true,
	},
	{
		.fourcc = V4L2_PIX_FMT_YUYV,
		.hw_fmt = SC_FMT_YUYV,
		.bpp_p0 = 2,
		.num_hw_planes = 1,
		.chroma_hdiv = 2,
		.chroma_vdiv = 1,
		.is_yuv = true,
	},
};

/*
 * Q3.9 CSC 3x3 matrices (0x200 = 1.0), based on AppleM2ScalerCSC.
 * Hardware testing confirms the CSC block applies these coefficients directly
 * with no hidden range/matrix compensation:
 *  - csc_yuv2rgb_709_full[2] uses Rec. 709 0x326 (round(2*(1-0.2126)*512))
 *    rather than Apple's 0x319, matching V4L2 Rec. 709 within +/-1.
 *  - csc_rgb2yuv_709_full is added (AppleM2ScalerCSC only ships 709_lim) so
 *    full-range BT.709 RGB->YUV reaches Y=255 instead of compressing to Y=218.
 */
static const u32 csc_identity[9] = {
	0x200, 0x000, 0x000, 0x000, 0x200, 0x000, 0x000, 0x000, 0x200,
};
static const u32 csc_yuv2rgb_601_lim[9] = {
	0x254, 0x000, 0x331, 0x254, 0xf38, 0xe60, 0x254, 0x409, 0x000,
};
static const u32 csc_yuv2rgb_601_full[9] = {
	0x200, 0x000, 0x2ce, 0x200, 0xf50, 0xe92, 0x200, 0x38b, 0x000,
};
static const u32 csc_yuv2rgb_709_lim[9] = {
	0x254, 0x000, 0x396, 0x254, 0xf93, 0xeef, 0x254, 0x439, 0x000,
};
static const u32 csc_yuv2rgb_709_full[9] = {
	0x200, 0x000, 0x326, 0x200, 0xfa0, 0xf10, 0x200, 0x3b6, 0x000,
};
static const u32 csc_rgb2yuv_601_lim[9] = {
	0x084, 0x102, 0x032, 0xfb4, 0xf6b, 0x0e1, 0x0e1, 0xf44, 0xfdc,
};
static const u32 csc_rgb2yuv_601_full[9] = {
	0x099, 0x12d, 0x03a, 0xfaa, 0xf57, 0x0ff, 0x0ff, 0xf2a, 0xfd7,
};
static const u32 csc_rgb2yuv_709_lim[9] = {
	0x05d, 0x139, 0x020, 0xfcd, 0xf53, 0x0e0, 0x0e0, 0xf35, 0xfeb,
};
static const u32 csc_rgb2yuv_709_full[9] = {
	0x06d, 0x16e, 0x025, 0xfc6, 0xf3b, 0x0ff, 0x0ff, 0xf18, 0xfe9,
};

/* HPERF-NRT AXI bridge QoS tunables from ADT pmgr/bridge-settings (group 0) */
static const struct { u32 off, val; } nrt_bridge_tunables[] = {
	{ 0x01c, 0x00000707 }, { 0x020, 0x00000404 },
	{ 0x030, 0x00000707 }, { 0x034, 0x00000404 },
	{ 0x004, 0x00000808 }, { 0x008, 0x00000808 },
	{ 0x00c, 0x01010101 }, { 0x010, 0x01010101 },
};

struct m2scaler_q_data {
	u32 width;
	u32 height;
	u32 bytesperline;
	u32 sizeimage;
	const struct m2scaler_fmt *fmt;
};

struct m2scaler_dev;

struct m2scaler_ctx {
	struct v4l2_fh fh;
	struct m2scaler_dev *dev;
	struct m2scaler_q_data out_q;	/* V4L2 OUTPUT = scaler input */
	struct v4l2_rect crop;		/* visible OUTPUT rectangle, origin only */
	struct m2scaler_q_data cap_q;	/* V4L2 CAPTURE = scaler output */
	enum v4l2_colorspace colorspace;
	enum v4l2_ycbcr_encoding ycbcr_enc;
	enum v4l2_quantization quantization;
};

struct m2scaler_dev {
	struct device *dev;
	void __iomem *regs;
	void __iomem *dart;
	void __iomem *bridge;
	struct clk *nrt_clk;
	struct clk *ps_clk;
	int irq;
	u32 hw_version;

	struct v4l2_device v4l2_dev;
	struct video_device vfd;
	struct v4l2_m2m_dev *m2m_dev;
	struct mutex lock;
	spinlock_t irqlock;

	struct timer_list watchdog;
	bool job_active;
	int cur_h_luma_b;
	int cur_v_luma_b;
	int cur_h_chroma_b;
	int cur_v_chroma_b;
	u64 jobs_done;
	u64 jobs_err;
};

static const struct m2scaler_fmt *m2scaler_find_fmt(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(m2scaler_formats); i++) {
		if (m2scaler_formats[i].fourcc == fourcc)
			return &m2scaler_formats[i];
	}
	return &m2scaler_formats[0];
}

static u32 m2scaler_max_bpl(const struct m2scaler_fmt *fmt)
{
	/*
	 * SC_SRC_STRIDE / SC_DST_STRIDE hold 16-bit stride fields:
	 * plane 0 in pixels (bytesperline / bpp_p0) and, for 2-plane formats,
	 * plane 1 in bytes (bytesperline). Keep both within 0xffff and aligned
	 * to the pixel stride so hardware registers never truncate.
	 */
	u32 max_bpl = (fmt->num_hw_planes == 2) ? 0xffffU : (0xffffU * fmt->bpp_p0);

	return round_down(max_bpl, fmt->bpp_p0);
}

static u32 m2scaler_calc_sizeimage(const struct m2scaler_fmt *fmt,
				   u32 bytesperline, u32 height)
{
	u32 p0, p1, total;

	if (check_mul_overflow(bytesperline, height, &p0))
		return U32_MAX;

	if (fmt->num_hw_planes == 2) {
		if (check_mul_overflow(bytesperline, height / fmt->chroma_vdiv, &p1) ||
		    check_add_overflow(p0, p1, &total))
			return U32_MAX;
		return total;
	}
	return p0;
}

static int m2scaler_hw_reset(struct m2scaler_dev *sdev)
{
	u32 val;
	int ret;

	val = readl(sdev->regs + SC_CTRL);
	writel(val | SC_CTRL_SW_RESET, sdev->regs + SC_CTRL);
	ret = readl_poll_timeout_atomic(sdev->regs + SC_CTRL, val,
					!(val & SC_CTRL_SW_RESET), 10, 5000);
	if (ret) {
		dev_err(sdev->dev, "SW_RESET step 1 timeout (CTRL=0x%08x)\n", val);
		return ret;
	}

	val = readl(sdev->regs + SC_SRC_CFG);
	writel(val | BIT(0), sdev->regs + SC_SRC_CFG);
	ret = readl_poll_timeout_atomic(sdev->regs + SC_SRC_CFG, val,
					(val & BIT(0)), 10, 5000);
	if (ret) {
		dev_err(sdev->dev, "SW_RESET step 2 timeout (SRC_CFG=0x%08x)\n", val);
		return ret;
	}

	writel(SC_IRQ_DONE, sdev->regs + SC_IRQ_STAT);
	sdev->cur_h_luma_b = -1;
	sdev->cur_v_luma_b = -1;
	sdev->cur_h_chroma_b = -1;
	sdev->cur_v_chroma_b = -1;
	return 0;
}

static int m2scaler_ratio_to_bucket(u32 ratio_q16)
{
	/* ratio_q16 = (src << 16) / dst; <= 1.0 uses bucket 0 (sharp 1:1/upscale) */
	if (ratio_q16 <= 0x10000U)
		return 0;
	if (ratio_q16 <= 0x12000U)
		return 1;
	if (ratio_q16 <= 0x16000U)
		return 2;
	if (ratio_q16 <= 0x1c000U)
		return 3;
	if (ratio_q16 <= 0x24000U)
		return 4;
	if (ratio_q16 <= 0x30000U)
		return 5;
	return 6;
}

static void m2scaler_load_h_coeffs(struct m2scaler_dev *sdev, u32 base_off, int bucket)
{
	unsigned int p, w;

	for (p = 0; p < M2SCALER_FILTER_PHASES; p++) {
		for (w = 0; w < 4; w++)
			writel(m2scaler_h_coeffs[bucket][p][w],
			       sdev->regs + base_off + (p * 4 + w) * 4);
	}
}

static void m2scaler_load_v_coeffs(struct m2scaler_dev *sdev, u32 base_off, int bucket)
{
	unsigned int p, w;

	for (p = 0; p < M2SCALER_FILTER_PHASES; p++) {
		for (w = 0; w < 2; w++)
			writel(m2scaler_v_coeffs[bucket][p][w],
			       sdev->regs + base_off + (p * 2 + w) * 4);
	}
}

static void m2scaler_finish_job(struct m2scaler_dev *sdev,
				enum vb2_buffer_state state, bool put_pm)
{
	struct m2scaler_ctx *ctx;
	struct vb2_v4l2_buffer *src_buf, *dst_buf;

	ctx = v4l2_m2m_get_curr_priv(sdev->m2m_dev);
	if (!ctx) {
		if (put_pm) {
			pm_runtime_mark_last_busy(sdev->dev);
			pm_runtime_put_autosuspend(sdev->dev);
		}
		return;
	}

	src_buf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
	dst_buf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
	if (src_buf && dst_buf) {
		dst_buf->vb2_buf.timestamp = src_buf->vb2_buf.timestamp;
		dst_buf->timecode = src_buf->timecode;
		dst_buf->field = src_buf->field;
		dst_buf->flags &= ~V4L2_BUF_FLAG_TSTAMP_SRC_MASK;
		dst_buf->flags |= src_buf->flags & V4L2_BUF_FLAG_TSTAMP_SRC_MASK;
		vb2_set_plane_payload(&dst_buf->vb2_buf, 0, ctx->cap_q.sizeimage);
		v4l2_m2m_buf_done(src_buf, state);
		v4l2_m2m_buf_done(dst_buf, state);
	} else {
		if (src_buf)
			v4l2_m2m_buf_done(src_buf, VB2_BUF_STATE_ERROR);
		if (dst_buf)
			v4l2_m2m_buf_done(dst_buf, VB2_BUF_STATE_ERROR);
	}

	if (state == VB2_BUF_STATE_DONE)
		sdev->jobs_done++;
	else
		sdev->jobs_err++;

	if (put_pm) {
		pm_runtime_mark_last_busy(sdev->dev);
		pm_runtime_put_autosuspend(sdev->dev);
	}
	v4l2_m2m_job_finish(sdev->m2m_dev, ctx->fh.m2m_ctx);
}

static irqreturn_t m2scaler_irq(int irq, void *data)
{
	struct m2scaler_dev *sdev = data;
	unsigned long flags;
	u32 stat;

	spin_lock_irqsave(&sdev->irqlock, flags);
	stat = readl(sdev->regs + SC_IRQ_STAT);
	if (!(stat & SC_IRQ_DONE)) {
		spin_unlock_irqrestore(&sdev->irqlock, flags);
		return IRQ_NONE;
	}

	writel(SC_IRQ_DONE, sdev->regs + SC_IRQ_STAT);
	if (!sdev->job_active) {
		spin_unlock_irqrestore(&sdev->irqlock, flags);
		return IRQ_HANDLED;
	}
	sdev->job_active = false;
	spin_unlock_irqrestore(&sdev->irqlock, flags);

	del_timer(&sdev->watchdog);
	m2scaler_finish_job(sdev, VB2_BUF_STATE_DONE, true);
	return IRQ_HANDLED;
}

static void m2scaler_watchdog(struct timer_list *t)
{
	struct m2scaler_dev *sdev = from_timer(sdev, t, watchdog);
	unsigned long flags;
	bool active;
	u32 status, ctrl, irq_st, dart_err = 0, dart_addr = 0;

	spin_lock_irqsave(&sdev->irqlock, flags);
	active = sdev->job_active;
	sdev->job_active = false;
	spin_unlock_irqrestore(&sdev->irqlock, flags);

	if (!active)
		return;

	status = readl(sdev->regs + SC_STATUS);
	ctrl = readl(sdev->regs + SC_CTRL);
	irq_st = readl(sdev->regs + SC_IRQ_STAT);
	if (sdev->dart) {
		dart_err = readl(sdev->dart + DART_ERROR);
		dart_addr = readl(sdev->dart + DART_ERROR_ADDR);
	}
	dev_err(sdev->dev,
		"job timeout! STATUS=0x%08x CTRL=0x%08x IRQ=0x%08x DART_ERR=0x%08x ADDR=0x%08x\n",
		status, ctrl, irq_st, dart_err, dart_addr);

	m2scaler_hw_reset(sdev);
	m2scaler_finish_job(sdev, VB2_BUF_STATE_ERROR, true);
}

static void m2scaler_device_run(void *priv)
{
	struct m2scaler_ctx *ctx = priv;
	struct m2scaler_dev *sdev = ctx->dev;
	struct vb2_v4l2_buffer *src_buf, *dst_buf;
	const struct m2scaler_fmt *sfmt = ctx->out_q.fmt;
	const struct m2scaler_fmt *dfmt = ctx->cap_q.fmt;
	dma_addr_t src_addr0, src_addr1 = 0;
	dma_addr_t dst_addr0, dst_addr1 = 0;
	u32 src_stride_p0, src_stride_p1, dst_stride_p0;
	u32 h_ratio, v_ratio, ch_ratio, cv_ratio;
	int hb, vb, chb, cvb;
	const u32 *csc;
	u32 ctrl;
	bool bt709, full_range;
	unsigned long flags;
	unsigned int i;
	int ret;

	ret = pm_runtime_resume_and_get(sdev->dev);
	if (ret < 0) {
		dev_err(sdev->dev, "runtime resume failed: %d\n", ret);
		m2scaler_finish_job(sdev, VB2_BUF_STATE_ERROR, false);
		return;
	}

	src_buf = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	dst_buf = v4l2_m2m_next_dst_buf(ctx->fh.m2m_ctx);

	/*
	 * The second plane starts after the full coded luma allocation,
	 * even when the visible crop ends before the last stored row.
	 */
	src_addr0 = vb2_dma_contig_plane_dma_addr(&src_buf->vb2_buf, 0);
	if (sfmt->num_hw_planes == 2)
		src_addr1 = src_addr0 + ctx->out_q.bytesperline * ctx->out_q.height;

	dst_addr0 = vb2_dma_contig_plane_dma_addr(&dst_buf->vb2_buf, 0);
	if (dfmt->num_hw_planes == 2)
		dst_addr1 = dst_addr0 + ctx->cap_q.bytesperline * ctx->cap_q.height;

	/*
	 * Samsung HAL (hwver 0x70000): linear SRC_STRIDE = (plane1_bytes << 16) | plane0_pixels,
	 * linear DST_STRIDE = (plane0_pixels << 16) | plane0_pixels.
	 */
	src_stride_p0 = ctx->out_q.bytesperline / sfmt->bpp_p0;
	src_stride_p1 = (sfmt->num_hw_planes == 2) ? ctx->out_q.bytesperline : 0;
	dst_stride_p0 = ctx->cap_q.bytesperline / dfmt->bpp_p0;

	/* Source configuration */
	writel(sfmt->hw_fmt, sdev->regs + SC_SRC_CFG);
	writel((u32)src_addr0, sdev->regs + SC_SRC_ADDR0);
	writel((u32)src_addr1, sdev->regs + SC_SRC_ADDR1);
	writel((src_stride_p1 << 16) | (src_stride_p0 & 0xffff),
	       sdev->regs + SC_SRC_STRIDE);
	writel(0, sdev->regs + SC_SRC_OFFSET);
	writel(((ctx->crop.width & 0x7fff) << 16) | (ctx->crop.height & 0x7fff),
	       sdev->regs + SC_SRC_SIZE);
	writel(0, sdev->regs + SC_SRC_CHROMA_OFFSET);

	/* Destination configuration */
	writel(dfmt->hw_fmt, sdev->regs + SC_DST_CFG);
	writel((u32)dst_addr0, sdev->regs + SC_DST_ADDR0);
	writel((u32)dst_addr1, sdev->regs + SC_DST_ADDR1);
	writel((dst_stride_p0 << 16) | (dst_stride_p0 & 0xffff),
	       sdev->regs + SC_DST_STRIDE);
	writel(((ctx->cap_q.width & 0x1fff) << 16) | (ctx->cap_q.height & 0x1fff),
	       sdev->regs + SC_DST_SIZE);
	writel(0, sdev->regs + SC_DST_OFFSET);

	/* Scaling ratios (Q3.16 fixed point) */
	h_ratio = (u32)div_u64((u64)ctx->crop.width << 16, ctx->cap_q.width);
	v_ratio = (u32)div_u64((u64)ctx->crop.height << 16, ctx->cap_q.height);
	writel(h_ratio & 0x7ffff, sdev->regs + SC_H_RATIO);
	writel(v_ratio & 0x7ffff, sdev->regs + SC_V_RATIO);
	writel(0, sdev->regs + SC_ROTATION);
	writel(0, sdev->regs + SC_DITHER);

	/* Filter coefficients (reload only when downscale bucket changes) */
	hb = m2scaler_ratio_to_bucket(h_ratio);
	vb = m2scaler_ratio_to_bucket(v_ratio);
	ch_ratio = (u32)div_u64((u64)(ctx->crop.width / sfmt->chroma_hdiv) << 16,
				ctx->cap_q.width / dfmt->chroma_hdiv);
	cv_ratio = (u32)div_u64((u64)(ctx->crop.height / sfmt->chroma_vdiv) << 16,
				ctx->cap_q.height / dfmt->chroma_vdiv);
	chb = m2scaler_ratio_to_bucket(ch_ratio);
	cvb = m2scaler_ratio_to_bucket(cv_ratio);

	if (hb != sdev->cur_h_luma_b) {
		m2scaler_load_h_coeffs(sdev, SC_COEFF_H_LUMA, hb);
		sdev->cur_h_luma_b = hb;
	}
	if (vb != sdev->cur_v_luma_b) {
		m2scaler_load_v_coeffs(sdev, SC_COEFF_V_LUMA, vb);
		sdev->cur_v_luma_b = vb;
	}
	if (chb != sdev->cur_h_chroma_b) {
		m2scaler_load_h_coeffs(sdev, SC_COEFF_H_CHROMA, chb);
		sdev->cur_h_chroma_b = chb;
	}
	if (cvb != sdev->cur_v_chroma_b) {
		m2scaler_load_v_coeffs(sdev, SC_COEFF_V_CHROMA, cvb);
		sdev->cur_v_chroma_b = cvb;
	}

	/* Color space conversion matrix & YCbCr video-range offset bits */
	bt709 = (ctx->ycbcr_enc == V4L2_YCBCR_ENC_709) ||
		(ctx->colorspace == V4L2_COLORSPACE_REC709) ||
		(ctx->colorspace == V4L2_COLORSPACE_DEFAULT && ctx->out_q.height >= 720);
	full_range = (ctx->quantization == V4L2_QUANTIZATION_FULL_RANGE);

	ctrl = SC_CTRL_CSC_EN;
	if (sfmt->is_yuv && !dfmt->is_yuv) {
		if (!full_range)
			ctrl |= SC_CTRL_SRC_VIDEO_RANGE;
		if (bt709)
			csc = full_range ? csc_yuv2rgb_709_full : csc_yuv2rgb_709_lim;
		else
			csc = full_range ? csc_yuv2rgb_601_full : csc_yuv2rgb_601_lim;
	} else if (!sfmt->is_yuv && dfmt->is_yuv) {
		if (!full_range)
			ctrl |= SC_CTRL_DST_VIDEO_RANGE;
		if (bt709)
			csc = full_range ? csc_rgb2yuv_709_full : csc_rgb2yuv_709_lim;
		else
			csc = full_range ? csc_rgb2yuv_601_full : csc_rgb2yuv_601_lim;
	} else {
		csc = csc_identity;
	}

	for (i = 0; i < 9; i++)
		writel(csc[i], sdev->regs + SC_CSC_COEFF_BASE + i * 4);

	/* Arm IRQ and start hardware transform */
	spin_lock_irqsave(&sdev->irqlock, flags);
	sdev->job_active = true;
	writel(SC_IRQ_DONE, sdev->regs + SC_IRQ_STAT);
	writel(SC_IRQ_DONE, sdev->regs + SC_IRQ_EN);
	writel(ctrl, sdev->regs + SC_CTRL);
	writel(ctrl | SC_CTRL_START, sdev->regs + SC_CTRL);
	mod_timer(&sdev->watchdog, jiffies + msecs_to_jiffies(M2SCALER_TIMEOUT_MS));
	spin_unlock_irqrestore(&sdev->irqlock, flags);
}

static const struct v4l2_m2m_ops m2scaler_m2m_ops = {
	.device_run = m2scaler_device_run,
};

/* --- VB2 queue operations --- */

static struct m2scaler_q_data *m2scaler_get_q_data(struct m2scaler_ctx *ctx,
						   enum v4l2_buf_type type)
{
	return V4L2_TYPE_IS_OUTPUT(type) ? &ctx->out_q : &ctx->cap_q;
}

static int m2scaler_queue_setup(struct vb2_queue *vq, unsigned int *nbuffers,
				unsigned int *nplanes, unsigned int sizes[],
				struct device *alloc_devs[])
{
	struct m2scaler_ctx *ctx = vb2_get_drv_priv(vq);
	struct m2scaler_q_data *q = m2scaler_get_q_data(ctx, vq->type);

	if (*nplanes)
		return sizes[0] < q->sizeimage ? -EINVAL : 0;

	*nplanes = 1;
	sizes[0] = q->sizeimage;
	return 0;
}

static int m2scaler_buf_prepare(struct vb2_buffer *vb)
{
	struct m2scaler_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct m2scaler_q_data *q = m2scaler_get_q_data(ctx, vb->vb2_queue->type);

	if (vb2_plane_size(vb, 0) < q->sizeimage)
		return -EINVAL;
	vb2_set_plane_payload(vb, 0, q->sizeimage);
	return 0;
}

static void m2scaler_buf_queue(struct vb2_buffer *vb)
{
	struct m2scaler_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
}

static int m2scaler_prepare_streaming(struct vb2_queue *vq)
{
	struct m2scaler_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_queue *other;

	/* The other format can still change after the first STREAMON. */
	other = V4L2_TYPE_IS_OUTPUT(vq->type) ?
		v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx) :
		v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx);
	if (!vb2_is_streaming(other))
		return 0;

	/*
	 * Horizontal Q3.16 ratio must fit in 19 bits (< 8x); vertical downscale
	 * above 7.0x (v_ratio > 0x70000) degrades output and wedges the next
	 * job on hwver 0x00070000 until a SW_RESET.
	 */
	if (ctx->crop.width >= 8 * ctx->cap_q.width ||
	    ctx->crop.height > 7 * ctx->cap_q.height)
		return -ERANGE;

	return 0;
}

static void m2scaler_stop_streaming(struct vb2_queue *vq)
{
	struct m2scaler_ctx *ctx = vb2_get_drv_priv(vq);
	struct vb2_v4l2_buffer *vbuf;

	for (;;) {
		if (V4L2_TYPE_IS_OUTPUT(vq->type))
			vbuf = v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx);
		else
			vbuf = v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
		if (!vbuf)
			break;
		v4l2_m2m_buf_done(vbuf, VB2_BUF_STATE_ERROR);
	}
}

static const struct vb2_ops m2scaler_qops = {
	.queue_setup = m2scaler_queue_setup,
	.buf_prepare = m2scaler_buf_prepare,
	.buf_queue = m2scaler_buf_queue,
	.prepare_streaming = m2scaler_prepare_streaming,
	.stop_streaming = m2scaler_stop_streaming,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

static int m2scaler_queue_init(void *priv, struct vb2_queue *src_vq,
			       struct vb2_queue *dst_vq)
{
	struct m2scaler_ctx *ctx = priv;
	int ret;

	src_vq->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	src_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	src_vq->drv_priv = ctx;
	src_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	src_vq->ops = &m2scaler_qops;
	src_vq->mem_ops = &vb2_dma_contig_memops;
	src_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src_vq->lock = &ctx->dev->lock;
	src_vq->dev = ctx->dev->dev;

	ret = vb2_queue_init(src_vq);
	if (ret)
		return ret;

	dst_vq->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	dst_vq->io_modes = VB2_MMAP | VB2_DMABUF;
	dst_vq->drv_priv = ctx;
	dst_vq->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
	dst_vq->ops = &m2scaler_qops;
	dst_vq->mem_ops = &vb2_dma_contig_memops;
	dst_vq->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst_vq->lock = &ctx->dev->lock;
	dst_vq->dev = ctx->dev->dev;

	return vb2_queue_init(dst_vq);
}

/* --- V4L2 ioctl operations --- */

static int m2scaler_querycap(struct file *file, void *priv,
			     struct v4l2_capability *cap)
{
	strscpy(cap->driver, M2SCALER_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Apple A5 M2Scaler CSC", sizeof(cap->card));
	strscpy(cap->bus_info, "platform:apple-m2scaler", sizeof(cap->bus_info));
	return 0;
}

static int m2scaler_enum_fmt(struct file *file, void *priv,
			     struct v4l2_fmtdesc *f)
{
	if (f->index >= ARRAY_SIZE(m2scaler_formats))
		return -EINVAL;
	f->pixelformat = m2scaler_formats[f->index].fourcc;
	return 0;
}

static int m2scaler_enum_framesizes(struct file *file, void *priv,
				    struct v4l2_frmsizeenum *fsize)
{
	unsigned int i;

	if (fsize->index != 0)
		return -EINVAL;

	for (i = 0; i < ARRAY_SIZE(m2scaler_formats); i++) {
		if (m2scaler_formats[i].fourcc == fsize->pixel_format)
			break;
	}
	if (i == ARRAY_SIZE(m2scaler_formats))
		return -EINVAL;

	fsize->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fsize->stepwise.min_width = M2SCALER_MIN_W;
	fsize->stepwise.max_width = M2SCALER_MAX_W;
	fsize->stepwise.step_width = 2;
	fsize->stepwise.min_height = M2SCALER_MIN_H;
	fsize->stepwise.max_height = M2SCALER_MAX_H;
	fsize->stepwise.step_height = 2;
	return 0;
}

static int m2scaler_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct m2scaler_ctx *ctx = container_of(priv, struct m2scaler_ctx, fh);
	struct m2scaler_q_data *q = m2scaler_get_q_data(ctx, f->type);
	struct v4l2_pix_format *pix = &f->fmt.pix;

	pix->width = q->width;
	pix->height = q->height;
	pix->pixelformat = q->fmt->fourcc;
	pix->field = V4L2_FIELD_NONE;
	pix->bytesperline = q->bytesperline;
	pix->sizeimage = q->sizeimage;
	pix->colorspace = ctx->colorspace;
	pix->ycbcr_enc = ctx->ycbcr_enc;
	pix->quantization = ctx->quantization;
	return 0;
}

static int m2scaler_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct m2scaler_ctx *ctx = container_of(priv, struct m2scaler_ctx, fh);
	struct v4l2_pix_format *pix = &f->fmt.pix;
	const struct m2scaler_fmt *fmt = m2scaler_find_fmt(pix->pixelformat);
	u32 min_bpl, max_bpl;

	pix->pixelformat = fmt->fourcc;
	pix->width = clamp_t(u32, round_up(pix->width, 2), M2SCALER_MIN_W, M2SCALER_MAX_W);
	pix->height = clamp_t(u32, round_up(pix->height, 2), M2SCALER_MIN_H, M2SCALER_MAX_H);
	pix->field = V4L2_FIELD_NONE;

	min_bpl = pix->width * fmt->bpp_p0;
	max_bpl = m2scaler_max_bpl(fmt);
	/* Clamp before round_up so values near U32_MAX cannot wrap to 0 */
	pix->bytesperline = clamp_t(u32, pix->bytesperline, min_bpl, max_bpl);
	pix->bytesperline = round_up(pix->bytesperline, fmt->bpp_p0);
	if (pix->bytesperline > max_bpl)
		pix->bytesperline = max_bpl;
	pix->sizeimage = m2scaler_calc_sizeimage(fmt, pix->bytesperline, pix->height);

	if (V4L2_TYPE_IS_CAPTURE(f->type)) {
		pix->colorspace = ctx->colorspace;
		pix->ycbcr_enc = ctx->ycbcr_enc;
		pix->quantization = ctx->quantization;
	}
	return 0;
}

static struct v4l2_rect m2scaler_bounds(const struct m2scaler_ctx *ctx)
{
	return (struct v4l2_rect) {
		.width = ctx->out_q.width, .height = ctx->out_q.height,
	};
}

static int m2scaler_g_selection(struct file *file, void *priv,
				struct v4l2_selection *sel)
{
	struct m2scaler_ctx *ctx = container_of(priv, struct m2scaler_ctx, fh);

	if (sel->type != V4L2_BUF_TYPE_VIDEO_OUTPUT)
		return -EINVAL;
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:
		sel->r = ctx->crop;
		return 0;
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
		sel->r = m2scaler_bounds(ctx);
		return 0;
	default:
		return -EINVAL;
	}
}

/*
 * The scaler currently starts at (0, 0). Round each extent to an even
 * number of pixels and respect containment relative to that fixed origin.
 * Use a wide signed endpoint even for requests outside the coded frame.
 */
static int m2scaler_crop_extent(s32 start, u32 *size, u32 low, u32 high, u32 flags)
{
	s64 end = (s64)start + *size;
	u32 extent;

	if (flags & V4L2_SEL_FLAG_GE) {
		if (start < 0 || end > high)
			return -ERANGE;
		low = max_t(u32, low, round_up((u32)end, 2));
	}
	if (flags & V4L2_SEL_FLAG_LE) {
		if (start > 0 || end < low)
			return -ERANGE;
		high = min_t(u32, high, round_down((u32)end, 2));
	}
	/*
	 * At origin zero the extent is twice the center. Preserve the
	 * requested center first, breaking ties toward the original size.
	 */
	extent = clamp_t(s64, start + end, low, high);
	*size = round_down(extent + (start < 0), 2);
	return 0;
}

static int m2scaler_s_selection(struct file *file, void *priv,
				struct v4l2_selection *sel)
{
	struct m2scaler_ctx *ctx = container_of(priv, struct m2scaler_ctx, fh);
	struct v4l2_rect r = sel->r;
	struct vb2_queue *vq;
	int ret;

	if (sel->type != V4L2_BUF_TYPE_VIDEO_OUTPUT ||
	    sel->target != V4L2_SEL_TGT_CROP ||
	    (sel->flags & ~(V4L2_SEL_FLAG_LE | V4L2_SEL_FLAG_GE)))
		return -EINVAL;
	vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, sel->type);
	if (vb2_is_busy(vq))
		return -EBUSY;

	ret = m2scaler_crop_extent(r.left, &r.width, M2SCALER_MIN_W,
				   ctx->out_q.width, sel->flags);
	if (ret)
		return ret;
	ret = m2scaler_crop_extent(r.top, &r.height, M2SCALER_MIN_H,
				   ctx->out_q.height, sel->flags);
	if (ret)
		return ret;

	r.left = 0;
	r.top = 0;
	ctx->crop = r;
	sel->r = r;
	return 0;
}

static int m2scaler_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct m2scaler_ctx *ctx = container_of(priv, struct m2scaler_ctx, fh);
	struct m2scaler_q_data *q = m2scaler_get_q_data(ctx, f->type);
	struct vb2_queue *vq = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);
	struct v4l2_pix_format *pix = &f->fmt.pix;
	int ret;

	if (vb2_is_busy(vq))
		return -EBUSY;

	ret = m2scaler_try_fmt(file, priv, f);
	if (ret)
		return ret;

	q->fmt = m2scaler_find_fmt(pix->pixelformat);
	q->width = pix->width;
	q->height = pix->height;
	q->bytesperline = pix->bytesperline;
	q->sizeimage = pix->sizeimage;

	if (V4L2_TYPE_IS_OUTPUT(f->type)) {
		ctx->crop = m2scaler_bounds(ctx);
		ctx->colorspace = pix->colorspace;
		ctx->ycbcr_enc = pix->ycbcr_enc;
		ctx->quantization = pix->quantization;
	}
	return 0;
}

static const struct v4l2_ioctl_ops m2scaler_ioctl_ops = {
	.vidioc_querycap = m2scaler_querycap,
	.vidioc_enum_fmt_vid_out = m2scaler_enum_fmt,
	.vidioc_enum_fmt_vid_cap = m2scaler_enum_fmt,
	.vidioc_enum_framesizes = m2scaler_enum_framesizes,
	.vidioc_g_fmt_vid_out = m2scaler_g_fmt,
	.vidioc_g_fmt_vid_cap = m2scaler_g_fmt,
	.vidioc_try_fmt_vid_out = m2scaler_try_fmt,
	.vidioc_try_fmt_vid_cap = m2scaler_try_fmt,
	.vidioc_s_fmt_vid_out = m2scaler_s_fmt,
	.vidioc_s_fmt_vid_cap = m2scaler_s_fmt,
	.vidioc_g_selection = m2scaler_g_selection,
	.vidioc_s_selection = m2scaler_s_selection,

	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,

	.vidioc_subscribe_event = v4l2_ctrl_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

/* --- V4L2 file operations --- */

static int m2scaler_open(struct file *file)
{
	struct m2scaler_dev *sdev = video_drvdata(file);
	struct m2scaler_ctx *ctx;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->dev = sdev;
	v4l2_fh_init(&ctx->fh, &sdev->vfd);
	file->private_data = &ctx->fh;

	ctx->out_q.fmt = &m2scaler_formats[0]; /* NV12 */
	ctx->out_q.width = 640;
	ctx->out_q.height = 480;
	ctx->crop = m2scaler_bounds(ctx);
	ctx->out_q.bytesperline = 640;
	ctx->out_q.sizeimage = m2scaler_calc_sizeimage(ctx->out_q.fmt, 640, 480);

	ctx->cap_q.fmt = &m2scaler_formats[1]; /* XBGR32 (BGRx) */
	ctx->cap_q.width = 640;
	ctx->cap_q.height = 480;
	ctx->cap_q.bytesperline = 640 * 4;
	ctx->cap_q.sizeimage = m2scaler_calc_sizeimage(ctx->cap_q.fmt, 640 * 4, 480);

	ctx->colorspace = V4L2_COLORSPACE_DEFAULT;
	ctx->ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	ctx->quantization = V4L2_QUANTIZATION_DEFAULT;

	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(sdev->m2m_dev, ctx, m2scaler_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		int ret = PTR_ERR(ctx->fh.m2m_ctx);

		v4l2_fh_exit(&ctx->fh);
		kfree(ctx);
		return ret;
	}

	v4l2_fh_add(&ctx->fh);
	return 0;
}

static int m2scaler_release(struct file *file)
{
	struct m2scaler_ctx *ctx = container_of(file->private_data, struct m2scaler_ctx, fh);

	v4l2_fh_del(&ctx->fh);
	v4l2_fh_exit(&ctx->fh);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	kfree(ctx);
	return 0;
}

static const struct v4l2_file_operations m2scaler_fops = {
	.owner = THIS_MODULE,
	.open = m2scaler_open,
	.release = m2scaler_release,
	.poll = v4l2_m2m_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

/* --- Runtime PM --- */

static int m2scaler_runtime_resume(struct device *dev)
{
	struct m2scaler_dev *sdev = dev_get_drvdata(dev);
	unsigned int i;
	int ret;

	ret = clk_prepare_enable(sdev->nrt_clk);
	if (ret)
		return ret;

	ret = clk_prepare_enable(sdev->ps_clk);
	if (ret) {
		clk_disable_unprepare(sdev->nrt_clk);
		return ret;
	}

	/* Apply Apple's HPERF-NRT AXI bridge QoS tunables after domain wake */
	if (sdev->bridge) {
		for (i = 0; i < ARRAY_SIZE(nrt_bridge_tunables); i++)
			writel(nrt_bridge_tunables[i].val,
			       sdev->bridge + nrt_bridge_tunables[i].off);
	}

	/* Ensure DART-NRT is in clean bypass mode and clear any stale error */
	if (sdev->dart) {
		writel(0, sdev->dart + DART_CONFIG);
		writel(0x3f, sdev->dart + DART_ERROR);
	}

	ret = m2scaler_hw_reset(sdev);
	if (ret) {
		clk_disable_unprepare(sdev->ps_clk);
		clk_disable_unprepare(sdev->nrt_clk);
		return ret;
	}

	return 0;
}

static int m2scaler_runtime_suspend(struct device *dev)
{
	struct m2scaler_dev *sdev = dev_get_drvdata(dev);

	writel(0, sdev->regs + SC_IRQ_EN);
	clk_disable_unprepare(sdev->ps_clk);
	clk_disable_unprepare(sdev->nrt_clk);
	return 0;
}

static const struct dev_pm_ops m2scaler_pm_ops = {
	SET_RUNTIME_PM_OPS(m2scaler_runtime_suspend, m2scaler_runtime_resume, NULL)
};

/* --- Platform probe / remove --- */

static int m2scaler_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct m2scaler_dev *sdev;
	struct resource *res;
	int ret;

	sdev = devm_kzalloc(dev, sizeof(*sdev), GFP_KERNEL);
	if (!sdev)
		return -ENOMEM;

	sdev->dev = dev;
	mutex_init(&sdev->lock);
	spin_lock_init(&sdev->irqlock);
	timer_setup(&sdev->watchdog, m2scaler_watchdog, 0);
	sdev->cur_h_luma_b = -1;
	sdev->cur_v_luma_b = -1;
	sdev->cur_h_chroma_b = -1;
	sdev->cur_v_chroma_b = -1;

	sdev->regs = devm_platform_ioremap_resource_byname(pdev, "scaler");
	if (IS_ERR(sdev->regs))
		return PTR_ERR(sdev->regs);

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "dart");
	if (res) {
		sdev->dart = devm_ioremap(dev, res->start, resource_size(res));
		if (!sdev->dart)
			return -ENOMEM;
	}

	res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "bridge");
	if (res) {
		sdev->bridge = devm_ioremap(dev, res->start, resource_size(res));
		if (!sdev->bridge)
			return -ENOMEM;
	}

	sdev->nrt_clk = devm_clk_get_optional(dev, "hperf_nrt");
	if (IS_ERR(sdev->nrt_clk))
		return dev_err_probe(dev, PTR_ERR(sdev->nrt_clk), "failed to get hperf_nrt clock\n");

	sdev->ps_clk = devm_clk_get(dev, "ps");
	if (IS_ERR(sdev->ps_clk))
		return dev_err_probe(dev, PTR_ERR(sdev->ps_clk), "failed to get ps clock\n");

	sdev->irq = platform_get_irq(pdev, 0);
	if (sdev->irq < 0)
		return sdev->irq;

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	ret = devm_request_irq(dev, sdev->irq, m2scaler_irq, 0, M2SCALER_NAME, sdev);
	if (ret)
		return dev_err_probe(dev, ret, "failed to request IRQ %d\n", sdev->irq);

	platform_set_drvdata(pdev, sdev);

	/* Briefly wake hardware to verify revision and leave autosuspended */
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);

	ret = pm_runtime_resume_and_get(dev);
	if (ret < 0)
		goto err_pm;

	sdev->hw_version = readl(sdev->regs + SC_HW_VERSION);
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);

	ret = v4l2_device_register(dev, &sdev->v4l2_dev);
	if (ret)
		goto err_pm;

	sdev->m2m_dev = v4l2_m2m_init(&m2scaler_m2m_ops);
	if (IS_ERR(sdev->m2m_dev)) {
		ret = PTR_ERR(sdev->m2m_dev);
		goto err_v4l2;
	}

	sdev->vfd.fops = &m2scaler_fops;
	sdev->vfd.ioctl_ops = &m2scaler_ioctl_ops;
	sdev->vfd.release = video_device_release_empty;
	sdev->vfd.lock = &sdev->lock;
	sdev->vfd.v4l2_dev = &sdev->v4l2_dev;
	sdev->vfd.vfl_dir = VFL_DIR_M2M;
	sdev->vfd.device_caps = V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING;
	strscpy(sdev->vfd.name, M2SCALER_NAME, sizeof(sdev->vfd.name));
	video_set_drvdata(&sdev->vfd, sdev);

	ret = video_register_device(&sdev->vfd, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;

	dev_info(dev, "M2Scaler hwver 0x%08x registered as /dev/%s (IRQ %d)\n",
		 sdev->hw_version, video_device_node_name(&sdev->vfd), sdev->irq);
	return 0;

err_m2m:
	v4l2_m2m_release(sdev->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&sdev->v4l2_dev);
err_pm:
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_disable(dev);
	return ret;
}

static void m2scaler_remove(struct platform_device *pdev)
{
	struct m2scaler_dev *sdev = platform_get_drvdata(pdev);

	video_unregister_device(&sdev->vfd);
	/*
	 * The IRQ handler and the watchdog both finish jobs through m2m_dev:
	 * stop them before it is freed.  No new job may start, the one in
	 * flight ends (its interrupt or the watchdog completes it), then a
	 * handler or timer callback still running is waited for.
	 */
	v4l2_m2m_suspend(sdev->m2m_dev);
	disable_irq(sdev->irq);
	del_timer_sync(&sdev->watchdog);
	v4l2_m2m_release(sdev->m2m_dev);
	v4l2_device_unregister(&sdev->v4l2_dev);
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
}

static const struct of_device_id m2scaler_of_match[] = {
	{ .compatible = "apple,s5l8940x-m2scaler" },
	{ .compatible = "apple,s5l8720x-m2scaler" },
	{ }
};
MODULE_DEVICE_TABLE(of, m2scaler_of_match);

static struct platform_driver m2scaler_driver = {
	.probe = m2scaler_probe,
	.remove = m2scaler_remove,
	.driver = {
		.name = M2SCALER_NAME,
		.of_match_table = m2scaler_of_match,
		.pm = &m2scaler_pm_ops,
		/* Open file handles keep using the device after remove(). */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(m2scaler_driver);

MODULE_DESCRIPTION("Apple S5L8940X/S5L8942X M2Scaler V4L2 M2M CSC & Scaler driver");
MODULE_LICENSE("GPL");
