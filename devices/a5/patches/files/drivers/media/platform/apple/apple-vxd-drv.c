// SPDX-License-Identifier: GPL-2.0-only
/*
 * apple-vxd -- V4L2 stateful H.264 decoder for the Apple A5's PowerVR VXD390
 * (iPad 2, iPad mini 1).
 *
 * The VXD390 is a decoder core run by an embedded MTX processor.  The host
 * boots the MTX with Imagination's firmware (shipped by iOS, extracted by
 * scripts/extract-vxd-firmware.py into apple/vxd390.fw), sets up the
 * decoder's own two-level MMU and then talks to the firmware through two
 * message rings in the core's register window:
 *
 *   to the MTX:   INIT (type 0x80: two work buffers), then one DECODE
 *                 message (type 0x81) per slice, naming a command stream;
 *   to the host:  one reply (type 0xc0) per DECODE: 12 bytes when the slice
 *                 is done, 16 when the firmware reports an error (after which
 *                 it takes no more messages: the driver reboots it).
 *
 * The host does the H.264 parsing, the reference picture management and
 * builds the command streams (apple-vxd-h264.c); this file is the hardware
 * and V4L2 glue.  docs/research/p105-vxd.md has the details.
 *
 * V4L2: a stateful decoder (Documentation/userspace-api/media/v4l/
 * dev-decoder.rst), OUTPUT H264 (byte stream; every buffer holds whole NAL
 * units, and the end of a buffer ends an access unit), CAPTURE NV12 in one
 * plane: luma, then chroma at bytesperline * height, both 16-line aligned.
 * Capture buffers are the decoder's picture buffers (no copy): a buffer the
 * application has requeued while its picture is still a reference waits
 * until the picture leaves the DPB.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/genalloc.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-dma-sg.h>

#include "apple-vxd-h264.h"

#define VXD_NAME		"apple-vxd"
#define VXD_FIRMWARE		"apple/vxd390.fw"

/* registers (offsets in the core's window) */
#define MTX_ENABLE		0x0000
#define MTX_KICK		0x0080	/* doorbell: a message is in the to-MTX ring */
#define MTX_REG_DATA		0x00f8
#define MTX_REG_REQ		0x00fc
#define MTX_RAM_DATA		0x0104
#define MTX_RAM_CTRL		0x0108
#define MTX_RAM_STATUS		0x010c
#define MTX_SOFT_RESET		0x0200
#define VXD_CONTROL		0x0600
#define VXD_INT_STATUS		0x0608
#define VXD_INT_CLEAR		0x060c
#define VXD_HOST_INT_EN		0x0610
#define VXD_MAN_CLK_EN		0x0620
#define VXD_CORE_ID		0x0630
#define VXD_CORE_REV		0x0640
#define VXD_MMU_CONTROL0	0x0680
#define VXD_MMU_STATUS		0x068c
#define VXD_MMU_DIR_BASE0	0x0694
#define VXD_MTX_DEBUG		0x06f0
#define VXD_INT_MTX		0x4000	/* a message for the host */
#define VXD_INT_MMU		0x0f00
/* the message area the firmware manages, in the core's RAM window */
#define FW_SIGNATURE		0x2fe0	/* 0xa5a5a5a5 once the firmware runs */
#define FW_TOHOST_BUF		0x2fe4	/* offset << 16 | size (words) */
#define FW_TOHOST_RD		0x2fe8
#define FW_TOHOST_WR		0x2fec
#define FW_TOMTX_BUF		0x2ff0
#define FW_TOMTX_RD		0x2ff4
#define FW_TOMTX_WR		0x2ffc
#define FW_MSG_BASE		0x2000
#define FW_SIGNATURE_UP		0xa5a5a5a5

/* a ring the firmware describes (offset << 16 | size in words) lies in the
 * message area, below FW_SIGNATURE; anything else is a core that lost its
 * state (power cut by suspend to RAM, a reset) */
static bool fw_ring_ok(u32 buf, u32 r, u32 w)
{
	u32 size = buf & 0xffff;

	return size && FW_MSG_BASE + (buf >> 16) + 4 * size <= FW_SIGNATURE && r < size && w < size;
}

#define MSG_INIT		0x80
#define MSG_DECODE		0x81
#define MSG_REPLY		0xc0

/* device addresses */
#define DVA_SCRATCH		0x00000000	/* the firmware writes to page 0 */
#define DVA_WB1			0x00800000	/* INIT's work buffers */
#define DVA_WB2			0x00c00000
#define DVA_INTRA		0x10000000
#define DVA_CTX_A		0x10080000
#define DVA_CTX_B		0x10081000	/* the VLC table */
#define DVA_CMD			0x10082000
#define DVA_POOL		0x10100000	/* buffers, from here */
#define DVA_POOL_END		0x80000000
#define WB1_SIZE		SZ_1M
#define WB2_SIZE		SZ_256K
#define INTRA_SIZE		SZ_512K

#define VXD_MIN_W		32
#define VXD_MIN_H		32
#define VXD_MAX_W		1920
#define VXD_MAX_H		1088
#define VXD_BITS_DEFAULT	SZ_1M	/* also the least: FFmpeg asks for ~64K when it does not know the size */
#define VXD_BITS_MAX		SZ_8M

static bool low_delay;
module_param(low_delay, bool, 0644);
MODULE_PARM_DESC(low_delay, "output pictures in decode order (streams without B-frames, such as Android Auto's)");

static int use_irq = 1;
module_param(use_irq, int, 0644);
MODULE_PARM_DESC(use_irq, "wait for the firmware's interrupt (0: poll)");

static int debug;
module_param(debug, int, 0644);

/* firmware file, format 2 (scripts/extract-vxd-firmware.py) */
struct vxd_fw_hdr {
	char magic[8];			/* "VXD390FW" */
	__le32 version;
	__le32 text_off, text_size;
	__le32 data_off, data_size;
	__le32 data_loc, pc;
	__le32 f7, f8;
	__le32 vars_off, nvars;
	__le32 tables_off;
	char tag[24], date[20], build[16];
	__le32 vlc_size, nconst;
} __packed;

struct vxd_dma {
	void *cpu;
	dma_addr_t dma;
	size_t size;
};

struct vxd_dev {
	struct device *dev;
	void __iomem *regs;
	int irq;
	struct clk_bulk_data *clks;
	int nclks;
	struct v4l2_device v4l2_dev;
	struct video_device vfd;
	struct v4l2_m2m_dev *m2m_dev;
	struct mutex vfd_lock;
	struct mutex hw_lock;		/* the core, its rings and the MMU */
	struct workqueue_struct *wq;

	/* firmware */
	u32 *text, *data;
	u32 text_words, data_words, data_loc, pc;
	u32 const_regs[22];
	u8 *vlc;
	u32 vlc_size;

	/* MMU */
	struct vxd_dma pd;
	struct vxd_dma pt[1024];
	struct gen_pool *va;
	struct vxd_dma scratch, wb1, wb2, intra, ctx, cmd;

	int users;			/* open file handles */
	bool fw_loaded;
	bool powered, fw_up, first_job;
	u16 seq;
	struct completion msg;
	int irq_misses;
	bool irq_works;
	u32 errors, recoveries;
	bool resume_power;		/* powered when the system went to sleep */
};

enum vxd_state {
	VXD_S_HEADER,			/* no SPS yet */
	VXD_S_CAPTURE_SETUP,		/* SOURCE_CHANGE sent, CAPTURE to be (re)started */
	VXD_S_DECODING,
	VXD_S_STOPPED,			/* drained */
};

struct vxd_buf {
	struct v4l2_m2m_buffer m2m;	/* first */
	u32 dva, size;			/* its mapping, with a guard page after */
	struct vxd_pic *pic;		/* CAPTURE: the picture, while in the DPB */
	bool held;			/* CAPTURE: taken by the decoder, not yet output */
	bool error;
};

#define to_vxd_buf(vbuf) container_of(vbuf, struct vxd_buf, m2m.vb)

#define vxd_trace(ctx, fmt, ...) do { if (debug) dev_info((ctx)->vxd->dev, "[%p] " fmt, (ctx), ##__VA_ARGS__); } while (0)

struct vxd_ctx {
	struct v4l2_fh fh;
	struct vxd_dev *vxd;
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *ctrl_min_bufs;
	struct work_struct work;
	struct delayed_work setup_work;	/* waits for the client to read SOURCE_CHANGE */
	int setup_tries;

	struct v4l2_pix_format_mplane src_fmt, dst_fmt;
	struct v4l2_rect crop;
	enum vxd_state state;
	bool draining;			/* DEC_CMD_STOP: drain, then LAST + EOS */
	bool wait_capture;		/* a picture waits for a free CAPTURE buffer */
	u32 src_off;			/* where to go on in the current OUTPUT buffer */
	struct vb2_v4l2_buffer *src;	/* the OUTPUT buffer being decoded */
	u32 min_capture;
	u32 cap_size;			/* CAPTURE buffers' size, as allocated */

	/* motion vector buffers, one per picture slot */
	struct vxd_dma mv[VXD_NSLOTS];
	u32 mv_dva[VXD_NSLOTS];
	u32 mv_size;

	struct vxd_slice_job job;
	struct vxd_h264 *h;
};

static inline struct vxd_ctx *fh_to_ctx(struct file *file)
{
	return container_of(file->private_data, struct vxd_ctx, fh);
}

static u32 rd(struct vxd_dev *vxd, u32 off)
{
	return readl(vxd->regs + off);
}

static void wr(struct vxd_dev *vxd, u32 off, u32 val)
{
	writel(val, vxd->regs + off);
}

/* ---- decoder MMU ---- */

static int vxd_map_page(struct vxd_dev *vxd, u32 dva, dma_addr_t pa)
{
	u32 di = dva >> 22, ti = (dva >> 12) & 1023;
	struct vxd_dma *pt = &vxd->pt[di];
	u32 *pd = vxd->pd.cpu;

	if (!pt->cpu) {
		pt->cpu = dma_alloc_coherent(vxd->dev, SZ_4K, &pt->dma, GFP_KERNEL);
		if (!pt->cpu)
			return -ENOMEM;
		pt->size = SZ_4K;
		pd[di] = pt->dma | 1;
	}
	((u32 *)pt->cpu)[ti] = pa | 1;
	return 0;
}

static void vxd_unmap_range(struct vxd_dev *vxd, u32 dva, u32 size)
{
	u32 a;

	for (a = dva; a < dva + size; a += SZ_4K) {
		struct vxd_dma *pt = &vxd->pt[a >> 22];

		if (pt->cpu)
			((u32 *)pt->cpu)[(a >> 12) & 1023] = 0;
	}
	/* the firmware invalidates its TLB with every DECODE message */
}

static int vxd_map_contig(struct vxd_dev *vxd, u32 dva, dma_addr_t pa, u32 size)
{
	u32 o;
	int ret;

	for (o = 0; o < size; o += SZ_4K) {
		ret = vxd_map_page(vxd, dva + o, pa + o);
		if (ret)
			return ret;
	}
	return 0;
}

/* a scatterlist at a new device address, one guard page (the scratch page) after */
static int vxd_map_sgt(struct vxd_dev *vxd, struct sg_table *sgt, u32 size, u32 *dva_out)
{
	struct sg_dma_page_iter it;
	u32 pages = DIV_ROUND_UP(size, SZ_4K), n = 0;
	unsigned long dva;
	int ret = 0;

	dva = gen_pool_alloc(vxd->va, (pages + 1) * SZ_4K);
	if (!dva)
		return -ENOMEM;
	mutex_lock(&vxd->hw_lock);
	for_each_sgtable_dma_page(sgt, &it, 0) {
		if (n == pages)
			break;
		ret = vxd_map_page(vxd, dva + n * SZ_4K, sg_page_iter_dma_address(&it));
		if (ret)
			break;
		n++;
	}
	if (!ret && n < pages)
		ret = -EINVAL;
	if (!ret)
		ret = vxd_map_page(vxd, dva + pages * SZ_4K, vxd->scratch.dma);
	if (ret)
		vxd_unmap_range(vxd, dva, (pages + 1) * SZ_4K);
	mutex_unlock(&vxd->hw_lock);
	if (ret) {
		gen_pool_free(vxd->va, dva, (pages + 1) * SZ_4K);
		return ret;
	}
	*dva_out = dva;
	return 0;
}

static void vxd_unmap_free(struct vxd_dev *vxd, u32 dva, u32 size)
{
	u32 len = (DIV_ROUND_UP(size, SZ_4K) + 1) * SZ_4K;

	mutex_lock(&vxd->hw_lock);
	vxd_unmap_range(vxd, dva, len);
	mutex_unlock(&vxd->hw_lock);
	gen_pool_free(vxd->va, dva, len);
}

static int vxd_dma_alloc(struct vxd_dev *vxd, struct vxd_dma *m, size_t size)
{
	m->cpu = dma_alloc_coherent(vxd->dev, size, &m->dma, GFP_KERNEL);
	if (!m->cpu)
		return -ENOMEM;
	m->size = size;
	return 0;
}

static void vxd_dma_free(struct vxd_dev *vxd, struct vxd_dma *m)
{
	if (m->cpu)
		dma_free_coherent(vxd->dev, m->size, m->cpu, m->dma);
	m->cpu = NULL;
}

/* ---- firmware boot (iOS's AppleVXD390 order, tools/vxd/vxd-boot.c) ---- */

static int vxd_poll(struct vxd_dev *vxd, u32 off, u32 mask, u32 want, const char *what)
{
	u32 v;
	int ret = readl_poll_timeout_atomic(vxd->regs + off, v, (v & mask) == want, 0, 100000);

	if (ret)
		dev_err(vxd->dev, "timeout: %04x = %08x, want %08x under %08x (%s)\n",
			off, v, want, mask, what);
	return ret;
}

static int vxd_ram_write(struct vxd_dev *vxd, u32 ramid, u32 addr, const u32 *w, u32 n)
{
	u32 bank = 1u << (((rd(vxd, VXD_MTX_DEBUG) >> 16) & 0xf) + 2), cur = ~0u, i;
	int ret = vxd_poll(vxd, MTX_RAM_STATUS, ~0u, 1, "RAM port idle");

	for (i = 0; i < n && !ret; i++) {
		u32 a = addr + 4 * i, rid = ramid + a / bank;

		if (rid != cur) {
			wr(vxd, MTX_RAM_CTRL, (a & ~3u) | rid << 20 | 2);
			cur = rid;
		}
		wr(vxd, MTX_RAM_DATA, w[i]);
		ret = vxd_poll(vxd, MTX_RAM_STATUS, ~0u, 1, "RAM write");
	}
	return ret;
}

static int vxd_boot(struct vxd_dev *vxd)
{
	u32 saved, i;
	int ret;

	vxd->fw_up = false;
	wr(vxd, VXD_CONTROL, 0x11110100);	/* core reset */
	ret = vxd_poll(vxd, VXD_CONTROL, 0x100, 0, "core reset");
	if (ret)
		return ret;
	wr(vxd, VXD_CONTROL, 0);
	dev_dbg(vxd->dev, "core id %08x rev %08x\n", rd(vxd, VXD_CORE_ID), rd(vxd, VXD_CORE_REV));
	wr(vxd, VXD_HOST_INT_EN, 0);
	wr(vxd, VXD_INT_CLEAR, 0xffffffff);
	wr(vxd, VXD_MAN_CLK_EN, 0x003e0041);
	wr(vxd, VXD_INT_CLEAR, VXD_INT_MTX);
	wr(vxd, VXD_MMU_CONTROL0, 0);
	wr(vxd, 0x6d4, 4);
	wr(vxd, 0x690, 0);
	wr(vxd, 0x2fdc, 0);

	wr(vxd, MTX_SOFT_RESET, 1);
	wr(vxd, FW_SIGNATURE, 0);
	wr(vxd, FW_TOHOST_RD, 0);
	wr(vxd, FW_TOHOST_WR, 0);
	wr(vxd, FW_TOMTX_RD, 0);
	wr(vxd, FW_TOMTX_WR, 0);
	wr(vxd, 0x2ff8, 8);

	wr(vxd, VXD_MTX_DEBUG, 6);		/* the host takes the MTX's RAM port */
	ret = vxd_poll(vxd, VXD_MTX_DEBUG, 0x18, 0, "MTX debug handshake");
	if (ret)
		return ret;
	saved = rd(vxd, MTX_RAM_CTRL);
	ret = vxd_ram_write(vxd, 0x10, 0, vxd->text, vxd->text_words) ?:
	      vxd_ram_write(vxd, 0x18, vxd->data_loc, vxd->data, vxd->data_words);
	if (ret)
		return ret;
	wr(vxd, MTX_REG_DATA, vxd->pc);		/* MTX register 5: the PC */
	wr(vxd, MTX_REG_REQ, 5);
	ret = vxd_poll(vxd, MTX_REG_REQ, BIT(31), BIT(31), "MTX PC");
	if (ret)
		return ret;
	wr(vxd, MTX_RAM_CTRL, saved);
	wr(vxd, VXD_MTX_DEBUG, 4);

	/* the MMU: our directory, cleared work buffers */
	memset(vxd->wb1.cpu, 0, WB1_SIZE);
	memset(vxd->wb2.cpu, 0, WB2_SIZE);
	wr(vxd, VXD_MMU_DIR_BASE0, vxd->pd.dma);

	wr(vxd, MTX_ENABLE, 1);
	for (i = 0; i < 200 && rd(vxd, FW_SIGNATURE) != FW_SIGNATURE_UP; i++)
		usleep_range(500, 1000);
	if (rd(vxd, FW_SIGNATURE) != FW_SIGNATURE_UP) {
		dev_err(vxd->dev, "firmware did not start (signature %08x)\n",
			rd(vxd, FW_SIGNATURE));
		return -ETIMEDOUT;
	}
	wr(vxd, VXD_INT_CLEAR, 0xffffffff);
	wr(vxd, VXD_HOST_INT_EN, VXD_INT_MTX);
	vxd->fw_up = true;
	vxd->first_job = true;
	return 0;
}

/* ---- message rings ---- */

static int vxd_send(struct vxd_dev *vxd, const u32 *m, u32 n)
{
	u32 buf = rd(vxd, FW_TOMTX_BUF), base = FW_MSG_BASE + (buf >> 16), size = buf & 0xffff;
	u32 w = rd(vxd, FW_TOMTX_WR), r, space, i, tries;

	if (!fw_ring_ok(buf, rd(vxd, FW_TOMTX_RD), w) || n >= size) {
		dev_err(vxd->dev, "to-MTX ring makes no sense (%08x, wr %u): the core lost its state\n", buf, w);
		vxd->fw_up = false;
		return -EIO;
	}
	for (tries = 0;; tries++) {
		r = rd(vxd, FW_TOMTX_RD);
		space = r > w ? r - w : r - w + size;
		/* room for the message, and for padding to the ring's end first */
		if (space > n + (w + n > size ? size - w : 0))
			break;
		if (tries == 25) {
			dev_err(vxd->dev, "to-MTX ring full (rd %u wr %u)\n", r, w);
			return -EBUSY;
		}
		usleep_range(500, 600);
	}
	if (w + n > size) {
		/* a padding message (type 0) to the end, then from the start */
		wr(vxd, base + 4 * w, ((size - w) * 4) & 0xff);
		w = 0;
	}
	for (i = 0; i < n; i++)
		wr(vxd, base + 4 * ((w + i) % size), m[i]);
	w = (w + n) % size;
	wr(vxd, FW_TOMTX_WR, w);
	wr(vxd, MTX_KICK, 1);
	return 0;
}

/* consume replies; returns 1 when a reply to seq arrived (error: *err) */
static int vxd_replies(struct vxd_dev *vxd, u16 seq, bool *err)
{
	u32 buf = rd(vxd, FW_TOHOST_BUF), base = FW_MSG_BASE + (buf >> 16), size = buf & 0xffff;
	u32 r = rd(vxd, FW_TOHOST_RD), w = rd(vxd, FW_TOHOST_WR);
	int got = 0;

	if (!fw_ring_ok(buf, r, w)) {
		if (size)
			dev_err(vxd->dev, "to-host ring makes no sense (%08x, %u/%u): the core lost its state\n",
				buf, r, w);
		vxd->fw_up = false;
		return 0;
	}
	while (r != w) {
		u32 m[8] = { 0 }, n, i, type;

		m[0] = rd(vxd, base + 4 * r);
		n = DIV_ROUND_UP(m[0] & 0xff, 4);
		type = (m[0] >> 8) & 0xff;
		if (!n || n > size) {
			dev_warn(vxd->dev, "bad reply header %08x\n", m[0]);
			r = w;
			break;
		}
		for (i = 0; i < n; i++) {
			if (i < ARRAY_SIZE(m))
				m[i] = rd(vxd, base + 4 * r);
			r = (r + 1) % size;
		}
		if (debug > 1)
			dev_info(vxd->dev, "reply %08x %08x %08x %08x\n", m[0], m[1], m[2], m[3]);
		if (type == MSG_REPLY && (m[0] >> 16) == seq) {
			got = 1;
			if ((m[0] & 0xff) != 0x0c) {
				*err = true;
				dev_warn(vxd->dev, "decode error: %08x %08x %08x %08x\n",
					 m[0], m[1], m[2], m[3]);
			}
		} else if (type && type != MSG_REPLY) {
			dev_dbg(vxd->dev, "reply type %02x: %08x %08x\n", type, m[0], m[1]);
		}
	}
	wr(vxd, FW_TOHOST_RD, r);
	return got;
}

static irqreturn_t vxd_irq(int irq, void *data)
{
	struct vxd_dev *vxd = data;
	u32 st;

	if (!vxd->powered)
		return IRQ_NONE;
	st = rd(vxd, VXD_INT_STATUS);
	if (!(st & (VXD_INT_MTX | VXD_INT_MMU)))
		return IRQ_NONE;
	wr(vxd, VXD_INT_CLEAR, st & (VXD_INT_MTX | VXD_INT_MMU));
	vxd->irq_works = true;
	complete(&vxd->msg);
	return IRQ_HANDLED;
}

/* send a DECODE message and wait for its reply */
static int vxd_decode(struct vxd_dev *vxd, const struct vxd_slice_job *job)
{
	unsigned long deadline;
	bool err = false;
	u32 m[5];
	int ret;

	if (!vxd->fw_up) {
		ret = vxd_boot(vxd);
		if (ret)
			return ret;
		m[0] = 0x14 | MSG_INIT << 8;
		m[1] = DVA_WB1;
		m[2] = DVA_WB2;
		m[3] = 0x100 | (WB2_SIZE >> 12) << 16;
		m[4] = 0;
		ret = vxd_send(vxd, m, 5);
		if (ret)
			return ret;
	}
	memcpy(vxd->cmd.cpu, job->words, 4 * job->nwords);
	vxd->seq = vxd->seq + 1 ?: 1;
	m[0] = 0x14 | MSG_DECODE << 8 | (u32)vxd->seq << 16;
	m[1] = ((vxd->first_job ? 0x4004 : 0x4000) | 0x10 | job->flags) | job->nwords << 16;
	m[2] = DVA_CMD;
	m[3] = vxd->pd.dma;
	m[4] = job->mode;
	reinit_completion(&vxd->msg);
	wmb();					/* page tables and commands before the message */
	ret = vxd_send(vxd, m, 5);
	if (ret)
		return ret;
	vxd->first_job = false;

	deadline = jiffies + msecs_to_jiffies(1000);
	for (;;) {
		if (vxd_replies(vxd, vxd->seq, &err))
			break;
		if (time_after(jiffies, deadline)) {
			dev_err(vxd->dev, "decode timeout: INT %08x MMU %08x fault %08x, rings %x/%x %x/%x\n",
				rd(vxd, VXD_INT_STATUS), rd(vxd, VXD_MMU_CONTROL0),
				rd(vxd, VXD_MMU_STATUS), rd(vxd, FW_TOHOST_RD), rd(vxd, FW_TOHOST_WR),
				rd(vxd, FW_TOMTX_RD), rd(vxd, FW_TOMTX_WR));
			err = true;
			break;
		}
		if (rd(vxd, VXD_INT_STATUS) & VXD_INT_MMU) {
			dev_err(vxd->dev, "MMU fault at %08x\n", rd(vxd, VXD_MMU_STATUS));
			err = true;
			break;
		}
		if (use_irq && vxd->irq > 0 && vxd->irq_misses < 3) {
			if (!wait_for_completion_timeout(&vxd->msg, msecs_to_jiffies(30)) &&
			    vxd_replies(vxd, vxd->seq, &err)) {
				if (++vxd->irq_misses == 3)
					dev_warn(vxd->dev, "no interrupts from the firmware: polling\n");
				break;
			}
		} else {
			usleep_range(100, 200);
		}
	}
	wr(vxd, VXD_INT_CLEAR, VXD_INT_MTX);
	if (err) {
		vxd->errors++;
		vxd->fw_up = false;		/* it takes nothing more: reboot it next time */
		vxd->recoveries++;
		return -EIO;
	}
	return 0;
}

static int vxd_power_on(struct vxd_dev *vxd)
{
	/* HPERF-NRT (and its bridges), then VDEC: in the DT's order */
	int ret = clk_bulk_prepare_enable(vxd->nclks, vxd->clks);

	if (ret)
		return ret;
	vxd->powered = true;
	return 0;
}

static void vxd_power_off(struct vxd_dev *vxd)
{
	if (vxd->powered) {
		wr(vxd, VXD_HOST_INT_EN, 0);
		wr(vxd, MTX_ENABLE, 0);
		vxd->powered = false;
		vxd->fw_up = false;
		clk_bulk_disable_unprepare(vxd->nclks, vxd->clks);
	}
}

/* ---- formats ---- */

static void vxd_set_dst_fmt(struct vxd_ctx *ctx, u32 w, u32 h)
{
	struct v4l2_pix_format_mplane *f = &ctx->dst_fmt;

	w = clamp(ALIGN(w, 16), (u32)VXD_MIN_W, (u32)VXD_MAX_W);
	h = clamp(ALIGN(h, 16), (u32)VXD_MIN_H, (u32)VXD_MAX_H);
	f->width = w;
	f->height = h;
	f->pixelformat = V4L2_PIX_FMT_NV12;
	f->field = V4L2_FIELD_NONE;
	f->num_planes = 1;
	f->plane_fmt[0].bytesperline = ALIGN(w, 64);
	f->plane_fmt[0].sizeimage = PAGE_ALIGN(ALIGN(w, 64) * h * 3 / 2);
	f->colorspace = ctx->src_fmt.colorspace;
	f->xfer_func = ctx->src_fmt.xfer_func;
	f->ycbcr_enc = ctx->src_fmt.ycbcr_enc;
	f->quantization = ctx->src_fmt.quantization;
	ctx->crop = (struct v4l2_rect){ 0, 0, w, h };
	ctx->h->bufs.stride = f->plane_fmt[0].bytesperline;
}

static int vxd_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, VXD_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Apple VXD390 H.264 decoder", sizeof(cap->card));
	strscpy(cap->bus_info, "platform:" VXD_NAME, sizeof(cap->bus_info));
	return 0;
}

static int vxd_enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	if (V4L2_TYPE_IS_OUTPUT(f->type)) {
		f->pixelformat = V4L2_PIX_FMT_H264;
		f->flags = V4L2_FMT_FLAG_COMPRESSED | V4L2_FMT_FLAG_DYN_RESOLUTION;
	} else {
		f->pixelformat = V4L2_PIX_FMT_NV12;
	}
	return 0;
}

static int vxd_enum_framesizes(struct file *file, void *priv, struct v4l2_frmsizeenum *fs)
{
	if (fs->index || (fs->pixel_format != V4L2_PIX_FMT_H264 &&
			  fs->pixel_format != V4L2_PIX_FMT_NV12))
		return -EINVAL;
	fs->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	fs->stepwise = (struct v4l2_frmsize_stepwise){
		VXD_MIN_W, VXD_MAX_W, 16, VXD_MIN_H, VXD_MAX_H, 16 };
	return 0;
}

static int vxd_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct vxd_ctx *ctx = fh_to_ctx(file);

	f->fmt.pix_mp = V4L2_TYPE_IS_OUTPUT(f->type) ? ctx->src_fmt : ctx->dst_fmt;
	return 0;
}

static void vxd_try_src(struct v4l2_pix_format_mplane *p)
{
	u32 size = p->plane_fmt[0].sizeimage;

	p->pixelformat = V4L2_PIX_FMT_H264;
	p->field = V4L2_FIELD_NONE;
	p->num_planes = 1;
	p->width = clamp(p->width, 0u, (u32)VXD_MAX_W);
	p->height = clamp(p->height, 0u, (u32)VXD_MAX_H);
	p->plane_fmt[0].bytesperline = 0;
	p->plane_fmt[0].sizeimage = size ? clamp(PAGE_ALIGN(size), (u32)VXD_BITS_DEFAULT, (u32)VXD_BITS_MAX)
					 : VXD_BITS_DEFAULT;
	memset(p->plane_fmt[0].reserved, 0, sizeof(p->plane_fmt[0].reserved));
}

static int vxd_try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct vxd_ctx *ctx = fh_to_ctx(file);

	if (V4L2_TYPE_IS_OUTPUT(f->type))
		vxd_try_src(&f->fmt.pix_mp);
	else
		f->fmt.pix_mp = ctx->dst_fmt;	/* the stream decides */
	return 0;
}

static int vxd_s_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct vxd_ctx *ctx = fh_to_ctx(file);
	struct vb2_queue *q = v4l2_m2m_get_vq(ctx->fh.m2m_ctx, f->type);

	if (vb2_is_busy(q))
		return -EBUSY;
	vxd_try_fmt(file, priv, f);
	if (V4L2_TYPE_IS_OUTPUT(f->type)) {
		ctx->src_fmt = f->fmt.pix_mp;
		/* the client's coded size is the CAPTURE format until an SPS says otherwise */
		if (ctx->state == VXD_S_HEADER && f->fmt.pix_mp.width && f->fmt.pix_mp.height)
			vxd_set_dst_fmt(ctx, f->fmt.pix_mp.width, f->fmt.pix_mp.height);
	}
	return 0;
}

static int vxd_g_selection(struct file *file, void *priv, struct v4l2_selection *s)
{
	struct vxd_ctx *ctx = fh_to_ctx(file);

	if (s->type != V4L2_BUF_TYPE_VIDEO_CAPTURE)
		return -EINVAL;
	switch (s->target) {
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:
		s->r = ctx->crop;
		return 0;
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		s->r = (struct v4l2_rect){ 0, 0, ctx->dst_fmt.width, ctx->dst_fmt.height };
		return 0;
	}
	return -EINVAL;
}

static int vxd_subscribe_event(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_EOS:
		return v4l2_event_subscribe(fh, sub, 0, NULL);
	case V4L2_EVENT_SOURCE_CHANGE:
		return v4l2_src_change_event_subscribe(fh, sub);
	default:
		return v4l2_ctrl_subscribe_event(fh, sub);
	}
}

static int vxd_try_decoder_cmd(struct file *file, void *priv, struct v4l2_decoder_cmd *dc)
{
	switch (dc->cmd) {
	case V4L2_DEC_CMD_STOP:
		dc->flags = 0;
		dc->stop.pts = 0;
		return 0;
	case V4L2_DEC_CMD_START:
		dc->flags = 0;
		dc->start.speed = 0;
		dc->start.format = V4L2_DEC_START_FMT_NONE;
		return 0;
	}
	return -EINVAL;
}

static int vxd_decoder_cmd(struct file *file, void *priv, struct v4l2_decoder_cmd *dc)
{
	struct vxd_ctx *ctx = fh_to_ctx(file);
	struct vb2_queue *dq = v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx);
	int ret = vxd_try_decoder_cmd(file, priv, dc);

	if (ret)
		return ret;
	if (dc->cmd == V4L2_DEC_CMD_STOP) {
		if (!vb2_is_streaming(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
		    !vb2_is_streaming(dq))
			return 0;		/* nothing to drain */
		ctx->draining = true;
		v4l2_m2m_try_schedule(ctx->fh.m2m_ctx);
	} else {
		ctx->draining = false;
		if (ctx->state == VXD_S_STOPPED)
			ctx->state = VXD_S_DECODING;
		vb2_clear_last_buffer_dequeued(dq);
		v4l2_m2m_try_schedule(ctx->fh.m2m_ctx);
	}
	return 0;
}

static const struct v4l2_ioctl_ops vxd_ioctl_ops = {
	.vidioc_querycap = vxd_querycap,
	.vidioc_enum_fmt_vid_cap = vxd_enum_fmt,
	.vidioc_enum_fmt_vid_out = vxd_enum_fmt,
	.vidioc_enum_framesizes = vxd_enum_framesizes,
	.vidioc_g_fmt_vid_cap_mplane = vxd_g_fmt,
	.vidioc_g_fmt_vid_out_mplane = vxd_g_fmt,
	.vidioc_try_fmt_vid_cap_mplane = vxd_try_fmt,
	.vidioc_try_fmt_vid_out_mplane = vxd_try_fmt,
	.vidioc_s_fmt_vid_cap_mplane = vxd_s_fmt,
	.vidioc_s_fmt_vid_out_mplane = vxd_s_fmt,
	.vidioc_g_selection = vxd_g_selection,

	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,

	.vidioc_try_decoder_cmd = vxd_try_decoder_cmd,
	.vidioc_decoder_cmd = vxd_decoder_cmd,
	.vidioc_subscribe_event = vxd_subscribe_event,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

/* ---- the H.264 layer's callbacks ---- */

/* a queued CAPTURE buffer whose picture is not (or no longer) a reference */
static struct vb2_v4l2_buffer *vxd_free_capture(struct vxd_ctx *ctx)
{
	struct v4l2_m2m_queue_ctx *q = &ctx->fh.m2m_ctx->cap_q_ctx;
	struct vb2_v4l2_buffer *found = NULL;
	struct v4l2_m2m_buffer *b;
	unsigned long flags;

	spin_lock_irqsave(&q->rdy_spinlock, flags);
	list_for_each_entry(b, &q->rdy_queue, list) {
		if (!container_of(b, struct vxd_buf, m2m)->pic) {
			found = &b->vb;
			break;
		}
	}
	spin_unlock_irqrestore(&q->rdy_spinlock, flags);
	return found;
}

static int vxd_mv_buffer(struct vxd_ctx *ctx, u8 slot)
{
	struct vxd_dev *vxd = ctx->vxd;
	unsigned long dva;
	int ret;

	if (ctx->mv[slot].cpu)
		return 0;
	ret = vxd_dma_alloc(vxd, &ctx->mv[slot], ctx->mv_size);
	if (ret)
		return ret;
	dva = gen_pool_alloc(vxd->va, ctx->mv_size);
	if (!dva) {
		vxd_dma_free(vxd, &ctx->mv[slot]);
		return -ENOMEM;
	}
	mutex_lock(&vxd->hw_lock);
	ret = vxd_map_contig(vxd, dva, ctx->mv[slot].dma, ctx->mv_size);
	mutex_unlock(&vxd->hw_lock);
	ctx->mv_dva[slot] = dva;
	return ret;
}

static void vxd_free_mv(struct vxd_ctx *ctx)
{
	struct vxd_dev *vxd = ctx->vxd;
	int i;

	for (i = 0; i < VXD_NSLOTS; i++) {
		if (!ctx->mv[i].cpu)
			continue;
		mutex_lock(&vxd->hw_lock);
		vxd_unmap_range(vxd, ctx->mv_dva[i], ctx->mv_size);
		mutex_unlock(&vxd->hw_lock);
		gen_pool_free(vxd->va, ctx->mv_dva[i], ctx->mv_size);
		vxd_dma_free(vxd, &ctx->mv[i]);
	}
}

static int vxd_start_pic(void *priv, struct vxd_pic *p)
{
	struct vxd_ctx *ctx = priv;
	const struct vxd_sps *s = ctx->h->cur_sps;
	struct vb2_v4l2_buffer *dst;
	struct vxd_buf *b;
	int ret;

	if (16 * s->width_mbs > ctx->dst_fmt.width || 16 * s->height_map_units > ctx->dst_fmt.height)
		return -EINVAL;
	dst = vxd_free_capture(ctx);
	if (!dst)
		return -EAGAIN;
	ret = vxd_mv_buffer(ctx, p->slot);
	if (ret)
		return ret;
	v4l2_m2m_dst_buf_remove_by_buf(ctx->fh.m2m_ctx, dst);
	b = to_vxd_buf(dst);
	vxd_trace(ctx, "pic %u slot %u poc %d -> buf %u\n", p->id, p->slot, p->poc, dst->vb2_buf.index);
	b->pic = p;
	b->held = true;
	b->error = false;
	p->priv = b;
	p->y = b->dva;
	p->c = b->dva + ctx->dst_fmt.plane_fmt[0].bytesperline * ctx->dst_fmt.height;
	p->mv = ctx->mv_dva[p->slot];
	if (ctx->src)
		v4l2_m2m_buf_copy_metadata(ctx->src, dst, true);
	return 0;
}

static void vxd_output_pic(void *priv, struct vxd_pic *p)
{
	struct vxd_ctx *ctx = priv;
	struct vxd_buf *b = p->priv;

	if (!b || !b->held)
		return;
	b->held = false;
	vxd_trace(ctx, "out pic %u buf %u%s\n", p->id, b->m2m.vb.vb2_buf.index, b->error ? " (error)" : "");
	vb2_set_plane_payload(&b->m2m.vb.vb2_buf, 0, ctx->dst_fmt.plane_fmt[0].sizeimage);
	b->m2m.vb.field = V4L2_FIELD_NONE;
	v4l2_m2m_buf_done(&b->m2m.vb, b->error ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
}

static void vxd_release_pic(void *priv, struct vxd_pic *p)
{
	struct vxd_ctx *ctx = priv;
	struct vxd_buf *b = p->priv;

	if (!b)
		return;
	p->priv = NULL;
	b->pic = NULL;
	if (b->held) {				/* never output (a reset): free again */
		b->held = false;
		v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, &b->m2m.vb);
	}
}

static const struct vxd_h264_ops vxd_h264_ops = {
	.start_pic = vxd_start_pic,
	.output_pic = vxd_output_pic,
	.release_pic = vxd_release_pic,
};

/* ---- decoding ---- */

static void vxd_source_change(struct vxd_ctx *ctx, const struct vxd_sps *s)
{
	static const struct v4l2_event ev = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};
	u32 w = 16 * s->width_mbs, h = 16 * s->height_map_units;

	vxd_h264_flush(ctx->h);
	vxd_set_dst_fmt(ctx, w, h);
	ctx->crop = (struct v4l2_rect){ s->crop_left, s->crop_top,
		w - s->crop_left - s->crop_right, h - s->crop_top - s->crop_bottom };
	ctx->min_capture = vxd_h264_dpb_frames(s) + 1;
	ctx->state = VXD_S_CAPTURE_SETUP;
	vxd_trace(ctx, "source change %ux%u\n", w, h);
	v4l2_ctrl_s_ctrl(ctx->ctrl_min_bufs, ctx->min_capture);
	v4l2_event_queue_fh(&ctx->fh, &ev);
	dev_dbg(ctx->vxd->dev, "source change: %ux%u, %u buffers\n", w, h, ctx->min_capture);
}

/* are the CAPTURE buffers big enough, and enough, for the current format? */
static bool vxd_cap_fits(struct vxd_ctx *ctx)
{
	struct vb2_queue *dq = v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx);

	return vb2_is_streaming(dq) && ctx->cap_size >= ctx->dst_fmt.plane_fmt[0].sizeimage &&
	       vb2_get_num_buffers(dq) >= ctx->min_capture;
}

/* does this SPS fit the CAPTURE buffers we have, or are about to get? */
static bool vxd_sps_fits(struct vxd_ctx *ctx, const struct vxd_sps *s)
{
	struct vb2_queue *dq = v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx);

	return 16 * s->width_mbs == ctx->dst_fmt.width &&
	       16 * s->height_map_units == ctx->dst_fmt.height && vb2_is_streaming(dq) &&
	       ctx->cap_size >= ctx->dst_fmt.plane_fmt[0].sizeimage &&
	       vxd_h264_dpb_frames(s) + 1 <= vb2_get_num_buffers(dq);
}

static int vxd_find_nal(const u8 *d, u32 len, u32 off, u32 *start, u32 *end)
{
	u32 i = off;

	while (i + 3 <= len && !(d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1))
		i++;
	if (i + 3 > len)
		return 0;
	*start = i + 3;
	for (i = *start; i + 3 <= len; i++)
		if (d[i] == 0 && d[i + 1] == 0 && (d[i + 2] == 1 || (d[i + 2] == 0 && i + 3 < len &&
								      d[i + 3] == 1)))
			break;
	*end = i + 3 <= len ? i : len;
	return 1;
}

/* the decoder reads past a slice's end: clear a little after the data */
static void vxd_pad_bits(struct vxd_ctx *ctx, struct vb2_v4l2_buffer *src, u8 *d, u32 used)
{
	u32 len = vb2_plane_size(&src->vb2_buf, 0), pad = min(len - used, 64u), o = 0;
	struct sg_table *sgt = vb2_dma_sg_plane_desc(&src->vb2_buf, 0);
	struct scatterlist *sg;
	int i;

	if (!pad)
		return;
	memset(d + used, 0, pad);
	for_each_sgtable_dma_sg(sgt, sg, i) {
		u32 n = sg_dma_len(sg), a = max(used, o), b = min(used + pad, o + n);

		if (a < b)
			dma_sync_single_for_device(ctx->vxd->dev, sg_dma_address(sg) + a - o,
						   b - a, DMA_TO_DEVICE);
		o += n;
	}
}

static void vxd_drain_done(struct vxd_ctx *ctx)
{
	static const struct v4l2_event eos = { .type = V4L2_EVENT_EOS };
	struct vb2_v4l2_buffer *dst;

	vxd_h264_flush(ctx->h);
	dst = vxd_free_capture(ctx);
	if (!dst)
		return;				/* try again with the next free buffer */
	v4l2_m2m_dst_buf_remove_by_buf(ctx->fh.m2m_ctx, dst);
	vb2_set_plane_payload(&dst->vb2_buf, 0, 0);
	dst->flags |= V4L2_BUF_FLAG_LAST;
	v4l2_m2m_buf_done(dst, VB2_BUF_STATE_DONE);
	v4l2_event_queue_fh(&ctx->fh, &eos);
	ctx->draining = false;
	ctx->state = VXD_S_STOPPED;
}

static void vxd_run_buffer(struct vxd_ctx *ctx, struct vb2_v4l2_buffer *src)
{
	struct vxd_dev *vxd = ctx->vxd;
	struct vxd_buf *sb = to_vxd_buf(src);
	u32 used = vb2_get_plane_payload(&src->vb2_buf, 0), off = ctx->src_off, start, end;
	u8 *d = vb2_plane_vaddr(&src->vb2_buf, 0);
	bool err = false;

	if (!d) {
		err = true;
		goto done;
	}
	vxd_trace(ctx, "run src %u from %u of %u, state %d\n", src->vb2_buf.index, off, used, ctx->state);
	if (off == 0)
		vxd_pad_bits(ctx, src, d, used);
	ctx->src = src;
	while (vxd_find_nal(d, used, off, &start, &end)) {
		u32 len = end - start, type = d[start] & 0x1f;
		int r;

		while (len > 1 && !d[start + len - 1])	/* trailing_zero_8bits */
			len--;
		if (type == 7) {
			/* stored by the H.264 layer; parsed into work.sps_new */
			const struct vxd_sps *s = &ctx->h->work.sps_new;

			if (!vxd_h264_nal(ctx->h, d + start, len, 0, &ctx->job)) {
				if (vxd_sps_fits(ctx, s)) {
					if (ctx->state == VXD_S_HEADER) {
						ctx->min_capture = vxd_h264_dpb_frames(s) + 1;
						ctx->state = VXD_S_DECODING;
					}
				} else {
					vxd_source_change(ctx, s);
					ctx->src_off = end;
					ctx->src = NULL;
					return;		/* until CAPTURE is set up again */
				}
			}
			off = end;
			continue;
		}
		if ((type == 1 || type == 5) && ctx->state != VXD_S_DECODING) {
			off = end;			/* slices before an SPS: skipped */
			continue;
		}
		r = vxd_h264_nal(ctx->h, d + start, len, sb->dva + start, &ctx->job);
		if (r == -EAGAIN) {
			ctx->wait_capture = true;	/* go on here with a free buffer */
			ctx->src_off = start - 3;
			ctx->src = NULL;
			return;
		}
		if (r == 1) {
			struct vxd_buf *pb = ctx->job.pic->priv;

			if (debug) {
				u32 dva = sb->dva + start, *pt = vxd->pt[dva >> 22].cpu;

				dev_info(vxd->dev, "slice at %u+%u dva %08x pte %08x [%*ph] cmd %08x %08x %08x %08x %08x\n",
					 start, len, dva, pt ? pt[(dva >> 12) & 1023] : 0, 8, d + start,
					 ctx->job.words[33], ctx->job.words[34], ctx->job.words[35],
					 ctx->job.words[36], ctx->job.words[37]);
			}

			mutex_lock(&vxd->hw_lock);
			r = vxd_decode(vxd, &ctx->job);
			mutex_unlock(&vxd->hw_lock);
			if (r && pb)
				pb->error = true;
		} else if (r < 0) {
			dev_dbg(vxd->dev, "NAL type %u: %d\n", type, r);
			err = true;
		}
		off = end;
	}
	/* the end of a buffer is the end of an access unit */
	vxd_h264_finish_pic(ctx->h);
done:
	ctx->src = NULL;
	ctx->src_off = 0;
	v4l2_m2m_src_buf_remove_by_buf(ctx->fh.m2m_ctx, src);
	v4l2_m2m_buf_done(src, err ? VB2_BUF_STATE_ERROR : VB2_BUF_STATE_DONE);
}

static void vxd_work(struct work_struct *work)
{
	struct vxd_ctx *ctx = container_of(work, struct vxd_ctx, work);
	struct vb2_v4l2_buffer *src;

	ctx->wait_capture = false;
	src = v4l2_m2m_next_src_buf(ctx->fh.m2m_ctx);
	if (src)
		vxd_run_buffer(ctx, src);
	else if (ctx->draining)
		vxd_drain_done(ctx);
	v4l2_m2m_job_finish(ctx->vxd->m2m_dev, ctx->fh.m2m_ctx);
}

static void vxd_device_run(void *priv)
{
	struct vxd_ctx *ctx = priv;

	queue_work(ctx->vxd->wq, &ctx->work);
}

/*
 * After SOURCE_CHANGE, decoding goes on once CAPTURE streams and the client
 * has dequeued the event.  STREAMON alone is not enough: FFmpeg streams
 * CAPTURE on with the format G_FMT gave it, reads the event later, and may
 * then tear CAPTURE down and up again, which would take the pictures
 * decoded meanwhile (the IDR, the reference for what follows) with it.
 */
static bool vxd_setup_done(struct vxd_ctx *ctx)
{
	if (ctx->state != VXD_S_CAPTURE_SETUP)
		return true;
	/* never into buffers too small or too few: the client must reallocate */
	if (!vxd_cap_fits(ctx))
		return false;
	if (v4l2_event_pending(&ctx->fh) && ctx->setup_tries < 500)
		return false;
	ctx->state = VXD_S_DECODING;
	return true;
}

static void vxd_setup_work(struct work_struct *work)
{
	struct vxd_ctx *ctx = container_of(work, struct vxd_ctx, setup_work.work);

	/* buffers of the old size: no polling, the client's next STREAMON
	 * (with new buffers) schedules this again */
	if (ctx->state != VXD_S_CAPTURE_SETUP || !vxd_cap_fits(ctx))
		return;
	ctx->setup_tries++;
	if (vxd_setup_done(ctx))
		v4l2_m2m_try_schedule(ctx->fh.m2m_ctx);
	else
		schedule_delayed_work(&ctx->setup_work, msecs_to_jiffies(2) ?: 1);
}

static int vxd_job_ready(void *priv)
{
	struct vxd_ctx *ctx = priv;
	struct v4l2_m2m_ctx *m = ctx->fh.m2m_ctx;
	bool src = v4l2_m2m_num_src_bufs_ready(m) > 0;

	if (!vxd_setup_done(ctx) || ctx->state == VXD_S_STOPPED)
		return 0;
	if (ctx->wait_capture)
		return vxd_free_capture(ctx) != NULL;
	if (src)
		return ctx->state == VXD_S_HEADER || vb2_is_streaming(&m->cap_q_ctx.q);
	return ctx->draining && vb2_is_streaming(&m->cap_q_ctx.q) && vxd_free_capture(ctx);
}

static const struct v4l2_m2m_ops vxd_m2m_ops = {
	.device_run = vxd_device_run,
	.job_ready = vxd_job_ready,
};

/* ---- vb2 ---- */

static int vxd_queue_setup(struct vb2_queue *q, unsigned int *nbuf, unsigned int *nplanes,
			   unsigned int sizes[], struct device *alloc_devs[])
{
	struct vxd_ctx *ctx = vb2_get_drv_priv(q);
	u32 size = V4L2_TYPE_IS_OUTPUT(q->type) ? ctx->src_fmt.plane_fmt[0].sizeimage
						: ctx->dst_fmt.plane_fmt[0].sizeimage;

	if (*nplanes) {
		if (*nplanes != 1 || sizes[0] < size)
			return -EINVAL;
	} else {
		*nplanes = 1;
		sizes[0] = size;
	}
	if (V4L2_TYPE_IS_CAPTURE(q->type)) {
		*nbuf = max_t(u32, *nbuf, ctx->min_capture);
		ctx->cap_size = sizes[0];
	}
	return 0;
}

static int vxd_buf_init(struct vb2_buffer *vb)
{
	struct vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vxd_buf *b = to_vxd_buf(to_vb2_v4l2_buffer(vb));
	struct sg_table *sgt = vb2_dma_sg_plane_desc(vb, 0);

	b->size = vb2_plane_size(vb, 0);
	b->pic = NULL;
	b->held = false;
	return vxd_map_sgt(ctx->vxd, sgt, b->size, &b->dva);
}

static void vxd_buf_cleanup(struct vb2_buffer *vb)
{
	struct vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vxd_buf *b = to_vxd_buf(to_vb2_v4l2_buffer(vb));

	if (b->dva)
		vxd_unmap_free(ctx->vxd, b->dva, b->size);
	b->dva = 0;
}

static int vxd_buf_prepare(struct vb2_buffer *vb)
{
	struct vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	u32 size = V4L2_TYPE_IS_OUTPUT(vb->type) ? ctx->src_fmt.plane_fmt[0].sizeimage
						 : ctx->dst_fmt.plane_fmt[0].sizeimage;

	if (V4L2_TYPE_IS_CAPTURE(vb->type)) {
		/* A source change may have grown the format since this queue was
		 * set up (FFmpeg queues its first buffers before it reads the
		 * event).  They are still taken; nothing is decoded into them
		 * until buffers of the new size come (vxd_cap_fits()). */
		if (vb2_plane_size(vb, 0) < ctx->cap_size)
			return -EINVAL;
		vb2_set_plane_payload(vb, 0, min_t(u32, size, vb2_plane_size(vb, 0)));
		return 0;
	}
	if (vb2_plane_size(vb, 0) < size)
		return -EINVAL;
	return 0;
}

static void vxd_buf_queue(struct vb2_buffer *vb)
{
	struct vxd_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);

	v4l2_m2m_buf_queue(ctx->fh.m2m_ctx, vbuf);
}

static int vxd_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct vxd_ctx *ctx = vb2_get_drv_priv(q);

	vxd_trace(ctx, "streamon %s (%u bufs), state %d\n", V4L2_TYPE_IS_OUTPUT(q->type) ? "out" : "cap",
		  vb2_get_num_buffers(q), ctx->state);
	if (V4L2_TYPE_IS_CAPTURE(q->type)) {
		ctx->mv_size = (ctx->dst_fmt.width / 16 * ctx->dst_fmt.height / 16 * 128 + 0x41ff) &
			       ~0xfffu;
		if (ctx->state == VXD_S_CAPTURE_SETUP) {
			ctx->setup_tries = 0;
			schedule_delayed_work(&ctx->setup_work, 1);
		}
		vb2_clear_last_buffer_dequeued(q);
	}
	return 0;
}

static void vxd_return_all(struct vxd_ctx *ctx, struct vb2_queue *q)
{
	struct vb2_v4l2_buffer *vb;

	for (;;) {
		vb = V4L2_TYPE_IS_OUTPUT(q->type) ? v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx)
						  : v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx);
		if (!vb)
			break;
		v4l2_m2m_buf_done(vb, VB2_BUF_STATE_ERROR);
	}
}

static void vxd_stop_streaming(struct vb2_queue *q)
{
	struct vxd_ctx *ctx = vb2_get_drv_priv(q);

	vxd_trace(ctx, "streamoff %s, state %d\n", V4L2_TYPE_IS_OUTPUT(q->type) ? "out" : "cap", ctx->state);
	cancel_work_sync(&ctx->work);
	cancel_delayed_work_sync(&ctx->setup_work);
	ctx->wait_capture = false;
	ctx->src_off = 0;
	ctx->draining = false;
	if (V4L2_TYPE_IS_OUTPUT(q->type)) {
		/* a seek: the next picture must be an IDR */
		vxd_h264_reset(ctx->h);
		if (ctx->state == VXD_S_STOPPED)
			ctx->state = VXD_S_DECODING;
	} else {
		/* the pictures' buffers go: forget the pictures */
		vxd_h264_reset(ctx->h);
		vxd_free_mv(ctx);
		if (ctx->state == VXD_S_DECODING || ctx->state == VXD_S_STOPPED)
			ctx->state = VXD_S_CAPTURE_SETUP;
	}
	vxd_return_all(ctx, q);
}

static const struct vb2_ops vxd_qops = {
	.queue_setup = vxd_queue_setup,
	.buf_init = vxd_buf_init,
	.buf_cleanup = vxd_buf_cleanup,
	.buf_prepare = vxd_buf_prepare,
	.buf_queue = vxd_buf_queue,
	.start_streaming = vxd_start_streaming,
	.stop_streaming = vxd_stop_streaming,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

static int vxd_queue_init(void *priv, struct vb2_queue *src, struct vb2_queue *dst)
{
	struct vxd_ctx *ctx = priv;
	int ret;

	src->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	src->io_modes = VB2_MMAP | VB2_DMABUF;
	src->drv_priv = ctx;
	src->buf_struct_size = sizeof(struct vxd_buf);
	src->ops = &vxd_qops;
	src->mem_ops = &vb2_dma_sg_memops;
	src->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	src->lock = &ctx->vxd->vfd_lock;
	src->dev = ctx->vxd->dev;
	ret = vb2_queue_init(src);
	if (ret)
		return ret;

	/* MMAP only: a requeued reference must keep its memory */
	dst->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	dst->io_modes = VB2_MMAP;
	dst->drv_priv = ctx;
	dst->buf_struct_size = sizeof(struct vxd_buf);
	dst->ops = &vxd_qops;
	dst->mem_ops = &vb2_dma_sg_memops;
	dst->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
	dst->lock = &ctx->vxd->vfd_lock;
	dst->dev = ctx->vxd->dev;
	return vb2_queue_init(dst);
}

/* ---- file ---- */

static int vxd_load_firmware(struct vxd_dev *vxd);

static int vxd_g_volatile_ctrl(struct v4l2_ctrl *c)
{
	struct vxd_ctx *ctx = container_of(c->handler, struct vxd_ctx, ctrls);

	if (c->id == V4L2_CID_MIN_BUFFERS_FOR_CAPTURE)
		c->val = ctx->min_capture;
	return 0;
}

static const struct v4l2_ctrl_ops vxd_ctrl_ops = {
	.g_volatile_ctrl = vxd_g_volatile_ctrl,
};

static int vxd_open(struct file *file)
{
	struct vxd_dev *vxd = video_drvdata(file);
	struct vxd_ctx *ctx;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->h = kvzalloc(sizeof(*ctx->h), GFP_KERNEL);
	if (!ctx->h) {
		kfree(ctx);
		return -ENOMEM;
	}
	ctx->vxd = vxd;
	INIT_WORK(&ctx->work, vxd_work);
	INIT_DELAYED_WORK(&ctx->setup_work, vxd_setup_work);
	vxd_h264_init(ctx->h, &vxd_h264_ops, ctx);
	ctx->h->bufs.intra = DVA_INTRA;
	ctx->h->bufs.ctx_a = DVA_CTX_A;
	ctx->h->bufs.ctx_b = DVA_CTX_B;
	ctx->h->low_delay = low_delay;
	ctx->src_fmt = (struct v4l2_pix_format_mplane){ .width = 1280, .height = 720 };
	vxd_try_src(&ctx->src_fmt);
	ctx->src_fmt.colorspace = V4L2_COLORSPACE_REC709;
	vxd_set_dst_fmt(ctx, 1280, 720);
	ctx->min_capture = 4;
	ctx->state = VXD_S_HEADER;

	v4l2_fh_init(&ctx->fh, video_devdata(file));
	file->private_data = &ctx->fh;
	v4l2_ctrl_handler_init(&ctx->ctrls, 1);
	ctx->ctrl_min_bufs = v4l2_ctrl_new_std(&ctx->ctrls, &vxd_ctrl_ops,
					       V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, 1, 32, 1, 4);
	if (ctx->ctrl_min_bufs)
		ctx->ctrl_min_bufs->flags |= V4L2_CTRL_FLAG_VOLATILE;
	ret = ctx->ctrls.error;
	if (ret)
		goto err;
	ctx->fh.ctrl_handler = &ctx->ctrls;

	mutex_lock(&vxd->vfd_lock);
	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(vxd->m2m_dev, ctx, vxd_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		mutex_unlock(&vxd->vfd_lock);
		goto err;
	}
	ctx->fh.m2m_ctx->out_q_ctx.buffered = true;
	ctx->fh.m2m_ctx->cap_q_ctx.buffered = true;
	ctx->fh.m2m_ctx->ignore_cap_streaming = true;
	ret = 0;
	if (!vxd->fw_loaded) {
		ret = vxd_load_firmware(vxd);
		vxd->fw_loaded = !ret;
	}
	if (ret) {
		v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
		mutex_unlock(&vxd->vfd_lock);
		goto err;
	}
	memcpy(ctx->h->const_regs, vxd->const_regs, sizeof(vxd->const_regs));
	if (vxd->users++ == 0) {
		mutex_lock(&vxd->hw_lock);
		ret = vxd_power_on(vxd);
		mutex_unlock(&vxd->hw_lock);
		if (ret) {
			vxd->users--;
			v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
			mutex_unlock(&vxd->vfd_lock);
			goto err;
		}
	}
	mutex_unlock(&vxd->vfd_lock);
	v4l2_fh_add(&ctx->fh);
	return 0;
err:
	v4l2_ctrl_handler_free(&ctx->ctrls);
	v4l2_fh_exit(&ctx->fh);
	kvfree(ctx->h);
	kfree(ctx);
	return ret;
}

static int vxd_release(struct file *file)
{
	struct vxd_ctx *ctx = fh_to_ctx(file);
	struct vxd_dev *vxd = ctx->vxd;

	v4l2_fh_del(&ctx->fh);
	mutex_lock(&vxd->vfd_lock);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	cancel_delayed_work_sync(&ctx->setup_work);
	vxd_free_mv(ctx);
	if (--vxd->users == 0) {
		mutex_lock(&vxd->hw_lock);
		vxd_power_off(vxd);
		mutex_unlock(&vxd->hw_lock);
	}
	mutex_unlock(&vxd->vfd_lock);
	v4l2_ctrl_handler_free(&ctx->ctrls);
	v4l2_fh_exit(&ctx->fh);
	kvfree(ctx->h);
	kfree(ctx);
	return 0;
}

static const struct v4l2_file_operations vxd_fops = {
	.owner = THIS_MODULE,
	.open = vxd_open,
	.release = vxd_release,
	.poll = v4l2_m2m_fop_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

/* ---- probe ---- */

static int vxd_load_firmware(struct vxd_dev *vxd)
{
	const struct firmware *fw;
	const struct vxd_fw_hdr *h;
	u32 toff, tsz, doff, dsz, xoff, nconst;
	int ret;

	ret = request_firmware(&fw, VXD_FIRMWARE, vxd->dev);
	if (ret) {
		dev_err(vxd->dev, "no %s (scripts/extract-vxd-firmware.py makes it)\n", VXD_FIRMWARE);
		return ret;
	}
	ret = -EINVAL;
	h = (const void *)fw->data;
	if (fw->size < sizeof(*h) || memcmp(h->magic, "VXD390FW", 8) || le32_to_cpu(h->version) < 2) {
		dev_err(vxd->dev, "%s: not a format-2 VXD390FW file\n", VXD_FIRMWARE);
		goto out;
	}
	toff = le32_to_cpu(h->text_off);
	tsz = le32_to_cpu(h->text_size);
	doff = le32_to_cpu(h->data_off);
	dsz = le32_to_cpu(h->data_size);
	xoff = le32_to_cpu(h->tables_off);
	vxd->vlc_size = le32_to_cpu(h->vlc_size);
	nconst = le32_to_cpu(h->nconst);
	if (toff + tsz > fw->size || doff + dsz > fw->size || nconst != 22 ||
	    vxd->vlc_size > SZ_4K || xoff + vxd->vlc_size + 4 * nconst > fw->size) {
		dev_err(vxd->dev, "%s: bad layout\n", VXD_FIRMWARE);
		goto out;
	}
	vxd->text_words = DIV_ROUND_UP(tsz, 4);
	vxd->data_words = DIV_ROUND_UP(dsz, 4);
	vxd->text = devm_kzalloc(vxd->dev, 4 * vxd->text_words, GFP_KERNEL);
	vxd->data = devm_kzalloc(vxd->dev, 4 * vxd->data_words, GFP_KERNEL);
	vxd->vlc = devm_kzalloc(vxd->dev, vxd->vlc_size, GFP_KERNEL);
	if (!vxd->text || !vxd->data || !vxd->vlc) {
		ret = -ENOMEM;
		goto out;
	}
	memcpy(vxd->text, fw->data + toff, tsz);
	memcpy(vxd->data, fw->data + doff, dsz);
	memcpy(vxd->vlc, fw->data + xoff, vxd->vlc_size);
	memcpy(vxd->ctx.cpu + SZ_4K, vxd->vlc, vxd->vlc_size);
	memcpy(vxd->const_regs, fw->data + xoff + vxd->vlc_size, sizeof(vxd->const_regs));
	vxd->data_loc = le32_to_cpu(h->data_loc);
	vxd->pc = le32_to_cpu(h->pc);
	dev_info(vxd->dev, "firmware %.24s (%.20s)\n", h->tag, h->date);
	ret = 0;
out:
	release_firmware(fw);
	return ret;
}

static int vxd_setup_memory(struct vxd_dev *vxd)
{
	int ret;

	ret = vxd_dma_alloc(vxd, &vxd->pd, SZ_4K) ?:
	      vxd_dma_alloc(vxd, &vxd->scratch, SZ_4K) ?:
	      vxd_dma_alloc(vxd, &vxd->wb1, WB1_SIZE) ?:
	      vxd_dma_alloc(vxd, &vxd->wb2, WB2_SIZE) ?:
	      vxd_dma_alloc(vxd, &vxd->intra, INTRA_SIZE) ?:
	      vxd_dma_alloc(vxd, &vxd->ctx, 2 * SZ_4K) ?:
	      vxd_dma_alloc(vxd, &vxd->cmd, SZ_4K);
	if (ret)
		return ret;
	memset(vxd->pd.cpu, 0, SZ_4K);
	memset(vxd->scratch.cpu, 0, SZ_4K);
	memset(vxd->intra.cpu, 0, INTRA_SIZE);
	memset(vxd->ctx.cpu, 0, 2 * SZ_4K);	/* the VLC table: vxd_load_firmware() */
	ret = vxd_map_page(vxd, DVA_SCRATCH, vxd->scratch.dma) ?:
	      vxd_map_contig(vxd, DVA_WB1, vxd->wb1.dma, WB1_SIZE) ?:
	      vxd_map_contig(vxd, DVA_WB2, vxd->wb2.dma, WB2_SIZE) ?:
	      vxd_map_contig(vxd, DVA_INTRA, vxd->intra.dma, INTRA_SIZE) ?:
	      vxd_map_contig(vxd, DVA_CTX_A, vxd->ctx.dma, 2 * SZ_4K) ?:
	      vxd_map_contig(vxd, DVA_CMD, vxd->cmd.dma, SZ_4K);
	if (ret)
		return ret;
	vxd->va = devm_gen_pool_create(vxd->dev, PAGE_SHIFT, NUMA_NO_NODE, VXD_NAME);
	if (IS_ERR(vxd->va))
		return PTR_ERR(vxd->va);
	return gen_pool_add(vxd->va, DVA_POOL, DVA_POOL_END - DVA_POOL, NUMA_NO_NODE);
}

static void vxd_free_memory(struct vxd_dev *vxd)
{
	int i;

	for (i = 0; i < 1024; i++)
		vxd_dma_free(vxd, &vxd->pt[i]);
	vxd_dma_free(vxd, &vxd->pd);
	vxd_dma_free(vxd, &vxd->scratch);
	vxd_dma_free(vxd, &vxd->wb1);
	vxd_dma_free(vxd, &vxd->wb2);
	vxd_dma_free(vxd, &vxd->intra);
	vxd_dma_free(vxd, &vxd->ctx);
	vxd_dma_free(vxd, &vxd->cmd);
}

static ssize_t stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct vxd_dev *vxd = dev_get_drvdata(dev);

	return sysfs_emit(buf, "powered %d firmware %d irq %s errors %u recoveries %u\n",
			  vxd->powered, vxd->fw_up,
			  vxd->irq_misses >= 3 ? "missing" : vxd->irq_works ? "ok" : "unused",
			  vxd->errors, vxd->recoveries);
}
static DEVICE_ATTR_RO(stats);

static int vxd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vxd_dev *vxd;
	int ret;

	vxd = devm_kzalloc(dev, sizeof(*vxd), GFP_KERNEL);
	if (!vxd)
		return -ENOMEM;
	vxd->dev = dev;
	platform_set_drvdata(pdev, vxd);
	mutex_init(&vxd->vfd_lock);
	mutex_init(&vxd->hw_lock);
	init_completion(&vxd->msg);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	vxd->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vxd->regs))
		return PTR_ERR(vxd->regs);
	vxd->nclks = devm_clk_bulk_get_all(dev, &vxd->clks);
	if (vxd->nclks <= 0)
		return dev_err_probe(dev, vxd->nclks ?: -ENODEV, "no power states (clocks)\n");
	vxd->irq = platform_get_irq_optional(pdev, 0);
	if (vxd->irq > 0) {
		ret = devm_request_irq(dev, vxd->irq, vxd_irq, 0, VXD_NAME, vxd);
		if (ret)
			vxd->irq = 0;
	}

	/* the firmware comes at the first open: built in, the driver probes
	 * before the root filesystem with /lib/firmware is there */
	ret = vxd_setup_memory(vxd);
	if (ret)
		goto err_mem;

	/* freezable: no decode while the system sleeps (vxd_suspend) */
	vxd->wq = alloc_ordered_workqueue(VXD_NAME, WQ_MEM_RECLAIM | WQ_FREEZABLE);
	if (!vxd->wq) {
		ret = -ENOMEM;
		goto err_mem;
	}
	ret = v4l2_device_register(dev, &vxd->v4l2_dev);
	if (ret)
		goto err_wq;
	vxd->m2m_dev = v4l2_m2m_init(&vxd_m2m_ops);
	if (IS_ERR(vxd->m2m_dev)) {
		ret = PTR_ERR(vxd->m2m_dev);
		goto err_v4l2;
	}
	vxd->vfd = (struct video_device){
		.name = VXD_NAME,
		.fops = &vxd_fops,
		.ioctl_ops = &vxd_ioctl_ops,
		.minor = -1,
		.release = video_device_release_empty,
		.lock = &vxd->vfd_lock,
		.v4l2_dev = &vxd->v4l2_dev,
		.vfl_dir = VFL_DIR_M2M,
		.device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING,
	};
	video_set_drvdata(&vxd->vfd, vxd);
	ret = video_register_device(&vxd->vfd, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;
	device_create_file(dev, &dev_attr_stats);
	dev_info(dev, "H.264 decoder at /dev/video%d\n", vxd->vfd.num);
	return 0;

err_m2m:
	v4l2_m2m_release(vxd->m2m_dev);
err_v4l2:
	v4l2_device_unregister(&vxd->v4l2_dev);
err_wq:
	destroy_workqueue(vxd->wq);
err_mem:
	vxd_free_memory(vxd);
	return ret;
}

static void vxd_remove(struct platform_device *pdev)
{
	struct vxd_dev *vxd = platform_get_drvdata(pdev);

	device_remove_file(vxd->dev, &dev_attr_stats);
	video_unregister_device(&vxd->vfd);
	v4l2_m2m_release(vxd->m2m_dev);
	v4l2_device_unregister(&vxd->v4l2_dev);
	destroy_workqueue(vxd->wq);
	mutex_lock(&vxd->hw_lock);
	vxd_power_off(vxd);
	mutex_unlock(&vxd->hw_lock);
	vxd_free_memory(vxd);
}

static const struct of_device_id vxd_of_match[] = {
	{ .compatible = "apple,s5l8940x-vxd" },
	{ }
};
MODULE_DEVICE_TABLE(of, vxd_of_match);

/*
 * Suspend to RAM powers the SoC off: the core comes back reset, its firmware
 * gone.  The decoder is powered off for the sleep (its work queue is frozen
 * by then) and on again after it if it was in use; the firmware is booted
 * again with the next decode, as after an error.
 */
static int vxd_suspend(struct device *dev)
{
	struct vxd_dev *vxd = dev_get_drvdata(dev);

	mutex_lock(&vxd->hw_lock);
	vxd->resume_power = vxd->powered;
	vxd_power_off(vxd);
	mutex_unlock(&vxd->hw_lock);
	return 0;
}

static int vxd_resume(struct device *dev)
{
	struct vxd_dev *vxd = dev_get_drvdata(dev);
	int ret = 0;

	mutex_lock(&vxd->hw_lock);
	if (vxd->resume_power)
		ret = vxd_power_on(vxd);
	vxd->fw_up = false;
	mutex_unlock(&vxd->hw_lock);
	if (ret)
		dev_err(dev, "power on after the sleep: %d\n", ret);
	return ret;
}

static DEFINE_SIMPLE_DEV_PM_OPS(vxd_pm_ops, vxd_suspend, vxd_resume);

static struct platform_driver vxd_driver = {
	.probe = vxd_probe,
	.remove = vxd_remove,
	.driver = {
		.name = VXD_NAME,
		.of_match_table = vxd_of_match,
		.pm = pm_sleep_ptr(&vxd_pm_ops),
	},
};
module_platform_driver(vxd_driver);

MODULE_DESCRIPTION("Apple A5 VXD390 H.264 decoder");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(VXD_FIRMWARE);
