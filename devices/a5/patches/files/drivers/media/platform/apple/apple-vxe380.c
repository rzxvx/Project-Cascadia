// SPDX-License-Identifier: GPL-2.0-only
/*
 * The H.264 encoder of the Apple A6X (S5L8955X), "VXE380", as a V4L2
 * memory-to-memory device: raw YUYV, NV12 or YUV 4:2:0
 * frames in, an H.264 stream out.
 *
 * It is Imagination's PowerVR Topaz HP ("topazhp_v2"): two encoding pipes and
 * an MTX CPU with 64 KB of RAM that runs Imagination's firmware as Apple built
 * it (iOS 8.4.1's, out of AppleVXE380).  The host powers the block, points its
 * own MMU at a page table, has its DMA engine load the firmware and then talks
 * to it with four-word commands in a FIFO; the firmware answers with 64-byte
 * messages in a ring in memory.
 *
 * What the encoder sees through its MMU (4 KB pages, one level of 4 MB tables):
 *
 *   0x001000  the ring of the firmware's messages
 *   0x002000  the parameters of the commands, 16 slots of 256 bytes
 *   0x003000  where the firmware writes a command's completion value
 *   0x005000  the firmware image, only read while it is loaded
 *   0x100000  allocated as needed: the session's memory (the encoder context,
 *             the templates of the headers, the motion vectors, the two
 *             reconstructed pictures) and every frame buffer (vb2
 *             scatter-gather pages, mapped page by page)
 *
 * The firmware makes the slices and codes the headers from templates the host
 * writes; the host chooses each picture's type and quantiser, so the rate
 * control is here (vxe_rc_*), one quantiser a picture.
 *
 * The encoder is off until a job runs and off again once streaming stops.  One
 * file streams at a time.
 *
 * The register names are Imagination's, from the headers Intel (libva's
 * psb_video) and TI (the DRA7's VXE driver) published; the tables of
 * vxe_write_bias() are psb_video's, see there.
 * The commands' numbers and the context's layout are this firmware's own.
 *
 * The firmware is Apple's, so it is not in the kernel: apple/vxe380-firmware.bin,
 * see struct vxe_fw_header.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/genalloc.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/math64.h>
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
#include <media/videobuf2-v4l2.h>

#define VXE_NAME		"apple-vxe380"
#define VXE_FIRMWARE		"apple/vxe380-firmware.bin"
#define VXE_MAX_ERRORS		3

/* the block's own registers (TOPAZHP_TOP_CR_*) */
#define VXE_SRST		0x000
#define  VXE_SRST_MTX		BIT(0)
#define  VXE_SRST_IO		BIT(1)
#define  VXE_SRST_CORE		BIT(2)
#define VXE_INT_STAT		0x004
#define VXE_INT_ENABLE		0x00c
#define VXE_INT_CLEAR		0x010
#define  VXE_INT_MTX		BIT(1)
#define  VXE_INT_MTX_HALT	BIT(2)
#define  VXE_INT_MMU_FAULT	BIT(3)
#define  VXE_INT_MASTER		BIT(31)
#define VXE_MAN_CLK_GATE	0x014
#define  VXE_MAN_CLK_GATE_MTX	BIT(1)
#define VXE_MMU_STATUS		0x01c	/* a fault's page | BIT(0) for a read */
#define VXE_MMU_MEM_REQ		0x020	/* reads in flight */
#define VXE_MMU_CONTROL0	0x024
#define  VXE_MMU_PAUSE		BIT(1)
#define  VXE_MMU_FLUSH		BIT(2)
#define  VXE_MMU_BYPASS		BIT(16)
#define VXE_MMU_CONTROL2	0x02c
#define VXE_MMU_DIR_BASE	0x030
#define VXE_MTX_DEBUG		0x044	/* the arbiter of the MTX register port */
#define  VXE_MTX_DEBUG_REQ	0x6
#define  VXE_MTX_DEBUG_TAKE	0x7
#define  VXE_MTX_DEBUG_RELEASE	0x4
#define  VXE_MTX_DEBUG_BUSY	0x18
#define VXE_CORE_SEL		0x050
#define VXE_HW_CFG		0x058
#define VXE_CMD_FIFO		0x060
#define VXE_CMD_FIFO_SPACE	0x064
#define  VXE_CMD_FIFO_WORDS	GENMASK(7, 0)
#define VXE_CMD_FIFO_FLUSH	0x078
/* the two words the firmware and the host share: the ring's ends */
#define VXE_RING_PRODUCER	0x104	/* reads VXE_FW_ALIVE once it has started */
#define VXE_RING_CONSUMER	0x108
/* the bias tables, written to both pipes at once */
#define VXE_BIAS_LAMBDA		0x120
#define VXE_BIAS_DIRECT		0x124
#define VXE_BIAS_INTRA16	0x128
#define VXE_BIAS_INTER		0x12c
#define VXE_BIAS_INTRA8		0x130
#define VXE_CORE_REV		0x3d0
/* the DMA engine that loads the firmware */
#define VXE_DMA_SETUP		0x400
#define VXE_DMA_COUNT		0x404
#define  VXE_DMA_COUNT_CFG	0x20000000	/* 32-bit words, memory to device */
#define  VXE_DMA_COUNT_EN	BIT(16)
#define VXE_DMA_PERIPH		0x408
#define VXE_DMA_IRQ_STAT	0x40c
#define  VXE_DMA_IRQ_FIN	BIT(17)
#define VXE_DMA_PERIPH_ADDR	0x414
#define VXE_DMA_PER_HOLD	0x418
/* the MTX CPU */
#define VXE_MTX_ENABLE		0x800
#define VXE_MTX_KICK		0x880
#define VXE_MTX_REG_RW_DATA	0x8f8
#define VXE_MTX_REG_RW_REQ	0x8fc
#define  VXE_MTX_REG_DONE	BIT(31)
#define VXE_MTX_RAM_CONTROL	0x908
#define VXE_MTX_SOFT_RESET	0xa00
#define VXE_MTX_CDMAC		0xb40	/* the MTX's side of the DMA: its length */
#define  VXE_MTX_CDMAC_CFG	0x04010000
#define VXE_MTX_CDMAA		0xb44	/* and its address */
#define VXE_MTX_CDMAT_PORT	0xb50
/* a pipe's */
#define VXE_PIPE(n, r)		(0x1000 * ((n) + 1) + (r))
#define VXE_PIPE_SRST		0x000
#define VXE_PIPE_CLK_GATING	0x024
#define VXE_PIPE_MAN_CLK_GATING	0x028
#define VXE_PIPE_CACHE_CHUNKS	0x050
#define VXE_PIPE_SEQ_CONFIG	0x154
#define VXE_PIPE_SZ		0x184
#define VXE_PIPE_REJECT		0x344
#define VXE_PIPES		2

#define VXE_FW_ALIVE		0x0ed5
#define VXE_CORE_REV_MAJOR	GENMASK(23, 16)
#define VXE_CORE_REV_MINOR	GENMASK(15, 8)

/* the MTX's addresses of its memories */
#define MTX_CODE_BASE		0x80900000	/* where it starts */
#define MTX_RAM_BASE		0x82880000	/* the same RAM for the DMA */
#define MTX_RAM_SIZE		SZ_64K
#define MTX_REG_PC		0x05

/* the encoder's address space */
#define VA_RING			0x1000
#define VA_CMD			0x2000
#define VA_WRITEBACK		0x3000
#define VA_FIRMWARE		0x5000
#define VA_POOL			0x100000
#define VXE_TABLES		64		/* 4 MB each */
#define VA_END			(VXE_TABLES * SZ_4M)
#define VXE_PTE_VALID		BIT(0)

#define RING_ENTRIES		32
#define RING_ENTRY_WORDS	16
#define CMD_SLOTS		16
#define CMD_SLOT_SIZE		0x100

/* the commands: BIT(7) asks for them to run ahead of the queued ones */
#define CMD_ENCODE		0x03
#define CMD_SETVIDEO		0x04
#define CMD_PICMGMT		0x86
#define CMD_PROVIDE_BUFFER	0x87
#define CMD_ID			GENMASK(6, 0)
#define CMD_TAG			GENMASK(23, 16)
#define CMD_SEQ			GENMASK(31, 24)
#define CMD_SYNC(tag)		(0x50000 | (tag) << 8)	/* its completion value */

/* CMD_PICMGMT's first word */
#define PICMGMT_REF_TYPE	0
#define  FRAME_INTRA		0
#define  FRAME_INTER_P		1
#define  FRAME_IDR		3
#define PICMGMT_QUANT		4
#define PICMGMT_RATE		7
/* CMD_PROVIDE_BUFFER's */
#define BUFFER_SOURCE		0
#define BUFFER_REF0		1
#define BUFFER_RECON		3
#define BUFFER_CODED		4
#define BUFFER_NO_HEADER	0xff00

/* the messages */
#define MSG_ACK			0
#define MSG_CODED		1

/* the coded picture starts with this */
#define CODED_HEADER		64

/* the context the firmware is given for a session (IMG_MTX_VIDEO_CONTEXT) */
#define CTX_SIZE		0x2800
#define CTX_HEIGHT		0x008	/* picture height | frame height << 16 */
#define CTX_WIDTH_MBS		0x00c
#define CTX_HEIGHT_MBS		0x010
#define CTX_RECON		0x034	/* 2 */
#define CTX_COLOCATED		0x054	/* 5 */
#define CTX_MV			0x074	/* 10 */
#define CTX_WRITEBACK		0x0c4	/* 32 */
#define CTX_MVC_VIEW		0x154
#define CTX_SLICE_TEMPLATE	0x158	/* 5, by enum vxe_slice */
#define CTX_PIC_TEMPLATE	0x16c	/* 4 */
#define CTX_SLICE_MAP		0x17c	/* 9 */
#define CTX_FLAT_GOP		0x1a0
#define CTX_SEQ_TEMPLATE	0x1a4
#define CTX_SRC_STRIDE		0x284	/* luma | chroma << 16 */
#define CTX_ROW_STRIDE		0x288
#define CTX_CODED		0x28c	/* 2 */
#define CTX_ABOVE		0x2ac	/* 2 */
#define CTX_IDR_PERIOD		0x2b4
#define CTX_PIC_ON_LEVEL	0x2c0
#define CTX_INITIAL_QP		0x2cc
#define CTX_BU_SIZE		0x2d0
#define CTX_MV_IDR		0x2d4	/* struct: below, colocated, config */
#define CTX_MV_NON_B		0x2e0	/* 8 of them */
#define CTX_MV_B_TABLE		0x340
#define CTX_FORMAT		0x348
#define CTX_STANDARD		0x34c
#define  STANDARD_H264		2
#define CTX_RC_MODE		0x350
#define  RC_MODE_HOST		3
#define CTX_FIRST_PIC		0x354
#define CTX_TOP_FIELD_FIRST	0x358
#define CTX_FLAGS_360		0x360
#define CTX_FLAGS_364		0x364
#define CTX_SLICES		0x368	/* -, slices a picture, a field, pipes */
#define CTX_PRED_COMB		0x394
#define CTX_TILE_USE		0x398
#define CTX_CACHE_CHUNKS	0x39c
#define CTX_IPE_CLIPPING	0x3a0
#define CTX_COMP_CONTROL	0x3a4
#define CTX_COMP_INTRA_MODES	0x3a8
#define CTX_IPCM_0		0x3ac
#define CTX_IPCM_1		0x3b0
#define CTX_JMCOMP		0x3b8
#define CTX_DEBLOCK		0x3c0
#define CTX_VLC			0x3c8
#define CTX_ROUNDING		0x3ec
#define CTX_LTREF_HEADER	0x488	/* 9 */
#define CTX_HEADER_SLOT		0x4ac
#define CTX_PIPES		0x4b4
#define CTX_RC_MBS		0x4b8	/* a picture's MBs | a basic unit's << 16 */
#define CTX_RC_UNITS		0x4bc
#define CTX_RC_MB_ROW		0x4f4

#define CACHE_CHUNKS		0x0040a060
/* a slice's sequencer configuration */
#define SEQ_CONFIG		0x00030402	/* H.264, the vectors written */
#define  SEQ_FORMAT		GENMASK(5, 4)
#define  SEQ_DEBLOCK		BIT(15)

/* the elements of a header's template */
#define HDR_STARTCODE		0	/* bits, the first ones a start code */
#define HDR_BITS		2	/* bits */
#define HDR_QP			3	/* pic_init_qp_minus26 */
#define HDR_SLICE_QP		4	/* slice_qp_delta */
#define HDR_ALIGN		7	/* rbsp_trailing_bits() */
#define HDR_FIRST_MB		12
#define HDR_FRAME_NUM		13
#define HDR_IDR_PIC_ID		16
#define HDR_PIC_ORDER_CNT	17
#define HDR_REF_IDC		26
#define HDR_REF_MARKING		27
#define HDR_NUM_REF		29
#define HDR_REF_REORDER		30
#define HDR_WEIGHTS		39

/* what the firmware codes frame_num and pic_order_cnt_lsb with */
#define LOG2_MAX_FRAME_NUM	5
#define LOG2_MAX_POC_LSB	6

enum vxe_slice { SLICE_IDR, SLICE_I, SLICE_P };

#define VXE_MIN_WIDTH		128
#define VXE_MIN_HEIGHT		96
#define VXE_MAX_WIDTH		1920
#define VXE_MAX_HEIGHT		1088
#define VXE_MIN_CODED		0x18000
#define VXE_JOB_TIMEOUT		msecs_to_jiffies(500)

#define N_RECON			2
#define N_COLOCATED		5
#define N_MV			10
#define N_ABOVE			2

static bool no_deblock;
module_param(no_deblock, bool, 0644);
MODULE_PARM_DESC(no_deblock, "code without the in-loop deblocking filter, as iOS's camera does");

/* apple/vxe380-firmware.bin: this, the code and the data, all little endian */
struct vxe_fw_header {
	__le32 magic;
	__le32 text_size;	/* bytes, a multiple of 4 */
	__le32 data_size;	/* bytes, a multiple of 4 */
	__le32 data_addr;	/* where the data goes, in the MTX's RAM */
};

#define VXE_FW_MAGIC		0x33455856	/* "VXE3" */

struct vxe_fmt {
	u32 fourcc;
	u8 hw;			/* the context's, Imagination's IMG_FORMAT */
	u8 seq;			/* the sequencer's: planar, semi-planar, packed 4:2:2 */
	u8 bpp;			/* bytes a pixel in the first plane */
};

static const struct vxe_fmt vxe_fmts[] = {
	{ V4L2_PIX_FMT_NV12, 4, 1, 1 },
	{ V4L2_PIX_FMT_YUV420, 0, 0, 1 },
	{ V4L2_PIX_FMT_YUYV, 10, 2, 2 },	/* every other line's chroma */
};

struct vxe_mem {
	void *cpu;
	dma_addr_t dma;
	u32 size;
	u32 va;
};

struct vxe_buf {
	struct v4l2_m2m_buffer mb;	/* first */
	u32 va;				/* of the mapping */
	u32 size;			/* of the mapping */
};

/* rate control: a picture's bits times its quantiser step, by type */
struct vxe_rc {
	u64 cost_i, cost_p;
	s64 debt;		/* bits coded beyond the plan */
	u32 frame_bits;		/* a picture's share of the bit rate */
	int qp;			/* the last picture's, -1 before the first */
	bool seen_i, seen_p;
};

struct vxe_dev;

struct vxe_ctx {
	struct v4l2_fh fh;
	struct vxe_dev *vxe;
	struct v4l2_ctrl_handler ctrls;

	const struct vxe_fmt *fmt;	/* src's */
	struct v4l2_pix_format src, dst;
	struct v4l2_fract tpf;

	/* the controls */
	u32 bitrate, gop, qp_i, qp_p, qp_min, qp_max, profile, level;
	bool rc_enable;
	bool force_idr;

	/* the session, valid while the encoder has it */
	bool session;
	struct vxe_mem mtx, templates, recon[N_RECON], work;
	u32 frame;		/* pictures coded in this session */
	u32 since_idr;
	u32 errors;		/* pictures that failed in a row */
	struct vxe_rc rc;

	u32 src_seq, dst_seq;
	spinlock_t drain;	/* a stop command against the end of a job */
};

struct vxe_dev {
	struct device *dev;
	void __iomem *regs;
	struct clk *clk;
	int irq;
	struct v4l2_device v4l2;
	struct video_device vdev;
	struct v4l2_m2m_dev *m2m;
	struct mutex lock;		/* the ioctls and the queues */

	u32 *dir, *pt;
	dma_addr_t dir_dma, pt_dma;
	bool flush;			/* the MMU may hold old entries */
	struct gen_pool *va;
	struct vxe_mem ring, cmd, writeback, header;

	const struct firmware *fw;	/* read when somebody first streams */
	struct workqueue_struct *wq;
	struct work_struct work;
	struct vxe_ctx *cur;		/* the job's */
	struct vxe_ctx *owner;		/* who streams */

	bool up;
	u32 consumer;
	u8 seq, slot;
	wait_queue_head_t wait;
	u32 want;			/* the command word whose end is waited for */
	bool acked, coded, fault;
};

static inline u32 vxe_read(struct vxe_dev *vxe, u32 reg)
{
	return readl(vxe->regs + reg);
}

static inline void vxe_write(struct vxe_dev *vxe, u32 reg, u32 val)
{
	writel(val, vxe->regs + reg);
}

static inline struct vxe_ctx *to_ctx(struct file *file)
{
	return container_of(file->private_data, struct vxe_ctx, fh);
}

static inline struct vxe_buf *to_buf(struct vb2_buffer *vb)
{
	return container_of(to_vb2_v4l2_buffer(vb), struct vxe_buf, mb.vb);
}

/* --- the MMU --------------------------------------------------------------- */

static void vxe_map(struct vxe_dev *vxe, u32 va, dma_addr_t dma, u32 size)
{
	u32 off;

	for (off = 0; off < size; off += SZ_4K)
		vxe->pt[(va + off) >> 12] = (dma + off) | VXE_PTE_VALID;
}

static void vxe_unmap(struct vxe_dev *vxe, u32 va, u32 size)
{
	memset(&vxe->pt[va >> 12], 0, (size >> 12) * sizeof(u32));
	WRITE_ONCE(vxe->flush, true);
}

static int vxe_mmu_idle(struct vxe_dev *vxe)
{
	u32 v;

	return readl_poll_timeout(vxe->regs + VXE_MMU_MEM_REQ, v, !v, 5, 10000);
}

static int vxe_mmu_flush(struct vxe_dev *vxe)
{
	int ret;

	WRITE_ONCE(vxe->flush, false);
	wmb();		/* the table before the flush */
	vxe_write(vxe, VXE_MMU_CONTROL0, VXE_MMU_PAUSE);
	ret = vxe_mmu_idle(vxe);
	vxe_write(vxe, VXE_MMU_CONTROL0, VXE_MMU_PAUSE | VXE_MMU_FLUSH);
	vxe_write(vxe, VXE_MMU_CONTROL0, VXE_MMU_PAUSE);
	ret = ret ?: vxe_mmu_idle(vxe);
	vxe_write(vxe, VXE_MMU_CONTROL0, 0);
	if (ret)
		dev_err(vxe->dev, "the MMU does not idle: %#x\n", vxe_read(vxe, VXE_MMU_MEM_REQ));
	return ret;
}

static int vxe_mem_alloc(struct vxe_dev *vxe, struct vxe_mem *m, u32 size, u32 va)
{
	m->size = ALIGN(size, SZ_4K);
	m->cpu = dma_alloc_coherent(vxe->dev, m->size, &m->dma, GFP_KERNEL);
	if (!m->cpu)
		goto err;
	m->va = va ?: gen_pool_alloc(vxe->va, m->size);
	if (!m->va) {
		dma_free_coherent(vxe->dev, m->size, m->cpu, m->dma);
		m->cpu = NULL;
		goto err;
	}
	vxe_map(vxe, m->va, m->dma, m->size);
	WRITE_ONCE(vxe->flush, true);
	return 0;
err:
	dev_err(vxe->dev, "no memory for %u bytes\n", size);
	return -ENOMEM;
}

static void vxe_mem_free(struct vxe_dev *vxe, struct vxe_mem *m)
{
	if (!m->cpu)
		return;
	vxe_unmap(vxe, m->va, m->size);
	if (m->va >= VA_POOL)
		gen_pool_free(vxe->va, m->va, m->size);
	dma_free_coherent(vxe->dev, m->size, m->cpu, m->dma);
	memset(m, 0, sizeof(*m));
}

/* --- the firmware ---------------------------------------------------------- */

/* the MTX's register port is shared with its debugger: taken, used, released */
static int vxe_mtx_write(struct vxe_dev *vxe, u32 reg, u32 val)
{
	u32 v, ram;
	int ret;

	vxe_write(vxe, VXE_MTX_DEBUG, VXE_MTX_DEBUG_REQ);
	ret = readl_poll_timeout(vxe->regs + VXE_MTX_DEBUG, v, !(v & VXE_MTX_DEBUG_BUSY), 1, 10000);
	if (ret)
		return ret;
	vxe_write(vxe, VXE_MTX_DEBUG, VXE_MTX_DEBUG_TAKE);
	ram = vxe_read(vxe, VXE_MTX_RAM_CONTROL);
	vxe_write(vxe, VXE_MTX_REG_RW_DATA, val);
	vxe_write(vxe, VXE_MTX_REG_RW_REQ, reg);
	ret = readl_poll_timeout(vxe->regs + VXE_MTX_REG_RW_REQ, v, v & VXE_MTX_REG_DONE, 1, 10000);
	vxe_write(vxe, VXE_MTX_RAM_CONTROL, ram);
	vxe_write(vxe, VXE_MTX_DEBUG, VXE_MTX_DEBUG_RELEASE);
	return ret;
}

static int vxe_dma_load(struct vxe_dev *vxe, u32 va, u32 mtx, u32 size)
{
	u32 words = ALIGN(size, 32) / 4, v;
	int ret;

	vxe_write(vxe, VXE_DMA_IRQ_STAT, 0);
	vxe_write(vxe, VXE_MTX_CDMAA, mtx);
	vxe_write(vxe, VXE_MTX_CDMAC, VXE_MTX_CDMAC_CFG | words);
	vxe_write(vxe, VXE_DMA_PER_HOLD, 0x10);
	vxe_write(vxe, VXE_DMA_SETUP, va);
	vxe_write(vxe, VXE_DMA_COUNT, VXE_DMA_COUNT_CFG | words);
	vxe_write(vxe, VXE_DMA_PERIPH, 0x2000000);
	vxe_write(vxe, VXE_DMA_PERIPH_ADDR, VXE_MTX_CDMAT_PORT);
	vxe_write(vxe, VXE_DMA_COUNT, VXE_DMA_COUNT_CFG | VXE_DMA_COUNT_EN | words);
	ret = readl_poll_timeout(vxe->regs + VXE_DMA_IRQ_STAT, v, v & VXE_DMA_IRQ_FIN, 10, 100000);
	vxe_write(vxe, VXE_DMA_IRQ_STAT, 0);
	return ret;
}

static void vxe_power_down(struct vxe_dev *vxe)
{
	if (!vxe->up)
		return;
	vxe->up = false;
	disable_irq(vxe->irq);
	vxe_write(vxe, VXE_INT_ENABLE, 0);
	vxe_write(vxe, VXE_MTX_ENABLE, 0);
	vxe_write(vxe, VXE_SRST, VXE_SRST_MTX | VXE_SRST_IO | VXE_SRST_CORE);
	clk_disable_unprepare(vxe->clk);
	if (vxe->owner)
		vxe->owner->session = false;
}

static int vxe_start_firmware(struct vxe_dev *vxe, const struct firmware *fw)
{
	static const u8 mtx_regs[] = { 0x51, 0x61, 0x71, 0x52, 0x62, 0x72 };
	const struct vxe_fw_header *h = (const void *)fw->data;
	u32 text, data, data_addr, data_off, v;
	struct vxe_mem image = {};
	unsigned int i;
	int ret;

	if (fw->size < sizeof(*h) || le32_to_cpu(h->magic) != VXE_FW_MAGIC)
		goto bad;
	text = le32_to_cpu(h->text_size);
	data = le32_to_cpu(h->data_size);
	data_addr = le32_to_cpu(h->data_addr);
	if (text > MTX_RAM_SIZE || data > MTX_RAM_SIZE || (text | data | data_addr) & 3 ||
	    fw->size != sizeof(*h) + text + data || data_addr < MTX_RAM_BASE + text ||
	    data_addr + ALIGN(data, 32) > MTX_RAM_BASE + MTX_RAM_SIZE)
		goto bad;
	data_off = ALIGN(text, SZ_4K);
	ret = vxe_mem_alloc(vxe, &image, data_off + ALIGN(data, 32), VA_FIRMWARE);
	if (ret)
		return ret;
	memset(image.cpu, 0, image.size);
	memcpy(image.cpu, fw->data + sizeof(*h), text);
	memcpy(image.cpu + data_off, fw->data + sizeof(*h) + text, data);

	ret = vxe_mmu_flush(vxe);
	if (ret)
		goto out;
	vxe_write(vxe, VXE_SRST, VXE_SRST_MTX | VXE_SRST_IO | VXE_SRST_CORE);
	vxe_write(vxe, VXE_SRST, 0);
	vxe_write(vxe, VXE_MMU_CONTROL0, VXE_MMU_BYPASS);
	vxe_write(vxe, VXE_MMU_DIR_BASE, vxe->dir_dma);
	vxe_write(vxe, VXE_MMU_CONTROL0, 0);
	vxe_write(vxe, VXE_MMU_CONTROL2, 0);
	for (i = 0; i < VXE_PIPES; i++) {
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_SRST), 0x1ff);
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_SRST), 0);
	}
	vxe_write(vxe, VXE_INT_ENABLE,
		  VXE_INT_MASTER | VXE_INT_MMU_FAULT | VXE_INT_MTX_HALT | VXE_INT_MTX);
	vxe_write(vxe, VXE_RING_PRODUCER, 0);
	vxe_write(vxe, VXE_RING_CONSUMER, 0);
	vxe_write(vxe, VXE_MAN_CLK_GATE, VXE_MAN_CLK_GATE_MTX);
	vxe_write(vxe, VXE_MAN_CLK_GATE, 0);
	vxe_write(vxe, VXE_SRST, VXE_SRST_MTX | VXE_SRST_CORE);
	vxe_write(vxe, VXE_SRST, 0);
	for (i = 0; i < VXE_PIPES; i++) {
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_CLK_GATING), 0x3eff);
		v = vxe_read(vxe, VXE_PIPE(i, VXE_PIPE_MAN_CLK_GATING));
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_MAN_CLK_GATING), v | BIT(14));
	}

	vxe_write(vxe, VXE_CORE_SEL, 0);
	vxe_write(vxe, VXE_MTX_SOFT_RESET, 1);
	ret = vxe_dma_load(vxe, image.va, MTX_RAM_BASE, text) ?:
	      vxe_dma_load(vxe, image.va + data_off, data_addr, data);
	if (ret) {
		dev_err(vxe->dev, "the firmware does not load\n");
		goto out;
	}
	for (i = 0; i < ARRAY_SIZE(mtx_regs) && !ret; i++)
		ret = vxe_mtx_write(vxe, mtx_regs[i], 0);
	ret = ret ?: vxe_mtx_write(vxe, MTX_REG_PC, MTX_CODE_BASE);
	if (ret) {
		dev_err(vxe->dev, "the MTX's registers do not answer\n");
		goto out;
	}
	vxe_write(vxe, VXE_CMD_FIFO_FLUSH, 1);
	vxe_write(vxe, VXE_MTX_ENABLE, 1);
	vxe_write(vxe, VXE_CORE_SEL, 0);
	vxe_write(vxe, VXE_MTX_KICK, 1);
	ret = readl_poll_timeout(vxe->regs + VXE_RING_PRODUCER, v, v == VXE_FW_ALIVE, 100, 500000);
	if (ret)
		dev_err(vxe->dev, "the firmware does not start: %#x\n", v);
	vxe_write(vxe, VXE_RING_PRODUCER, 0);
out:
	vxe_mem_free(vxe, &image);
	return ret ?: vxe_mmu_flush(vxe);
bad:
	dev_err(vxe->dev, "%s is not this encoder's firmware\n", VXE_FIRMWARE);
	return -EINVAL;
}

static int vxe_power_up(struct vxe_dev *vxe)
{
	u32 rev, cfg;
	int ret;

	if (vxe->up)
		return 0;
	ret = clk_prepare_enable(vxe->clk);
	if (ret)
		return ret;
	rev = vxe_read(vxe, VXE_CORE_REV);
	cfg = vxe_read(vxe, VXE_HW_CFG);
	if (FIELD_GET(VXE_CORE_REV_MAJOR, rev) != 3) {
		dev_err(vxe->dev, "not the encoder: revision %#x, configuration %#x\n", rev, cfg);
		ret = -ENODEV;
		goto out_clk;
	}
	vxe->consumer = 0;
	vxe->seq = 1;
	vxe->slot = 0;
	vxe->fault = false;
	ret = vxe_start_firmware(vxe, vxe->fw);
	if (ret)
		goto out_clk;
	vxe_write(vxe, VXE_INT_CLEAR, VXE_INT_MTX | VXE_INT_MMU_FAULT);
	vxe->up = true;
	enable_irq(vxe->irq);
	dev_dbg(vxe->dev, "revision %#x, configuration %#x, up\n", rev, cfg);
	return 0;

out_clk:
	clk_disable_unprepare(vxe->clk);
	return ret;
}

/* --- commands and messages ------------------------------------------------- */

static int vxe_cmd(struct vxe_dev *vxe, u32 word, const u32 *par, unsigned int n, u32 par_va,
		   u32 sync)
{
	u32 v;
	int ret;

	ret = readl_poll_timeout(vxe->regs + VXE_CMD_FIFO_SPACE, v,
				 FIELD_GET(VXE_CMD_FIFO_WORDS, v) >= 4, 10, 100000);
	if (ret) {
		dev_err(vxe->dev, "the firmware takes no command: %#x\n", v);
		return ret;
	}
	if (par) {
		u32 off = vxe->slot++ % CMD_SLOTS * CMD_SLOT_SIZE;

		memset(vxe->cmd.cpu + off, 0, 64);
		memcpy(vxe->cmd.cpu + off, par, n * sizeof(u32));
		par_va = vxe->cmd.va + off;
	}
	wmb();		/* the parameters before the command */
	vxe_write(vxe, VXE_CMD_FIFO, word);
	vxe_write(vxe, VXE_CMD_FIFO, par_va);
	vxe_write(vxe, VXE_CMD_FIFO, vxe->writeback.va);
	vxe_write(vxe, VXE_CMD_FIFO, sync);
	vxe_write(vxe, VXE_CORE_SEL, 0);
	vxe_write(vxe, VXE_MTX_KICK, 1);
	return 0;
}

/* one of a picture's commands, numbered */
#define vxe_pic_cmd(vxe, tag, id, ...) ({						\
	const u32 par[] = { __VA_ARGS__ };						\
	u32 seq = FIELD_PREP(CMD_SEQ, (vxe)->seq++);					\
	vxe_cmd(vxe, seq | FIELD_PREP(CMD_TAG, tag) | (id), par, ARRAY_SIZE(par), 0, seq);	\
})

static void vxe_ring(struct vxe_dev *vxe)
{
	u32 producer, *msg;

	while (producer = vxe_read(vxe, VXE_RING_PRODUCER) % RING_ENTRIES,
	       producer != vxe->consumer) {
		rmb();		/* the message after its number */
		msg = vxe->ring.cpu + vxe->consumer * RING_ENTRY_WORDS * sizeof(u32);
		dev_dbg(vxe->dev, "message %u: %*ph\n", vxe->consumer, 32, msg);
		if ((msg[0] & 0xff) == MSG_CODED)
			vxe->coded = true;
		else if ((msg[0] & 0xff) == MSG_ACK && msg[3] == vxe->want)
			vxe->acked = true;
		vxe->consumer = (vxe->consumer + 1) % RING_ENTRIES;
		vxe_write(vxe, VXE_RING_CONSUMER, vxe->consumer);
	}
}

static irqreturn_t vxe_irq(int irq, void *data)
{
	struct vxe_dev *vxe = data;
	u32 st = vxe_read(vxe, VXE_INT_STAT);

	if (st & VXE_INT_MMU_FAULT) {
		u32 a = vxe_read(vxe, VXE_MMU_STATUS);

		dev_err_ratelimited(vxe->dev, "MMU fault: %s of %#x\n",
				    a & 1 ? "read" : "write", a & PAGE_MASK);
		vxe_write(vxe, VXE_INT_CLEAR, VXE_INT_MMU_FAULT);
		vxe->fault = true;
		wake_up(&vxe->wait);
	}
	if (st & VXE_INT_MTX_HALT)
		vxe_write(vxe, VXE_INT_CLEAR, VXE_INT_MTX_HALT);
	if (!(st & VXE_INT_MTX))
		return st & (VXE_INT_MMU_FAULT | VXE_INT_MTX_HALT) ? IRQ_HANDLED : IRQ_NONE;
	vxe_write(vxe, VXE_INT_CLEAR, VXE_INT_MTX);
	vxe_ring(vxe);
	wake_up(&vxe->wait);
	return IRQ_HANDLED;
}

static int vxe_wait(struct vxe_dev *vxe, bool coded)
{
#define VXE_DONE (vxe->acked && (vxe->coded || !coded))
	wait_event_timeout(vxe->wait, VXE_DONE || vxe->fault, VXE_JOB_TIMEOUT);
	if (VXE_DONE && !vxe->fault)
		return 0;
	dev_err(vxe->dev, "command %#x %s: status %#x, MMU %#x, FIFO %#x, ring %u/%u\n",
		vxe->want, vxe->fault ? "faulted" : "timed out", vxe_read(vxe, VXE_INT_STAT),
		vxe_read(vxe, VXE_MMU_STATUS), vxe_read(vxe, VXE_CMD_FIFO_SPACE),
		vxe_read(vxe, VXE_RING_PRODUCER), vxe->consumer);
	return vxe->fault ? -EFAULT : -ETIMEDOUT;
#undef VXE_DONE
}

static void vxe_expect(struct vxe_dev *vxe, u32 word)
{
	vxe->acked = false;
	vxe->coded = false;
	WRITE_ONCE(vxe->want, word);
}

/* --- the headers' templates ------------------------------------------------ */

struct vxe_hdr {
	u8 *p;			/* the element being written */
	u32 *count;
	u8 *bits;		/* its size in bits, or NULL */
};

static void hdr_begin(struct vxe_hdr *h, u32 *count)
{
	h->count = count;
	h->p = (u8 *)(count + 1);
	h->bits = NULL;
	*count = 0;
}

static void hdr_add(struct vxe_hdr *h, u32 type)
{
	if (h->bits)
		h->p = PTR_ALIGN(h->bits + 1 + DIV_ROUND_UP(*h->bits, 8), 4);
	*(u32 *)h->p = type;
	h->p += 4;
	h->bits = NULL;
	(*h->count)++;
	if (type <= HDR_BITS) {
		h->bits = h->p;
		*(u32 *)h->p = 0;
	}
}

static void hdr_u(struct vxe_hdr *h, unsigned int n, u32 val)
{
	while (n--) {
		u8 at = (*h->bits)++;

		if (!(at % 8))
			h->bits[1 + at / 8] = 0;
		if (val >> n & 1)
			h->bits[1 + at / 8] |= 0x80 >> at % 8;
	}
}

static void hdr_ue(struct vxe_hdr *h, u32 val)
{
	unsigned int n = fls(val + 1);

	hdr_u(h, 2 * n - 1, val + 1);
}

static const struct {
	u32 idc, max_mbps, max_mbs, max_kbps;
	u32 ctrl;
} vxe_levels[] = {
	{ 20, 11880, 396, 2000, V4L2_MPEG_VIDEO_H264_LEVEL_2_0 },
	{ 21, 19800, 792, 4000, V4L2_MPEG_VIDEO_H264_LEVEL_2_1 },
	{ 22, 20250, 1620, 4000, V4L2_MPEG_VIDEO_H264_LEVEL_2_2 },
	{ 30, 40500, 1620, 10000, V4L2_MPEG_VIDEO_H264_LEVEL_3_0 },
	{ 31, 108000, 3600, 14000, V4L2_MPEG_VIDEO_H264_LEVEL_3_1 },
	{ 32, 216000, 5120, 20000, V4L2_MPEG_VIDEO_H264_LEVEL_3_2 },
	{ 40, 245760, 8192, 20000, V4L2_MPEG_VIDEO_H264_LEVEL_4_0 },
	{ 41, 245760, 8192, 50000, V4L2_MPEG_VIDEO_H264_LEVEL_4_1 },
};

static u32 vxe_level(struct vxe_ctx *ctx, u32 mbs)
{
	u32 mbps = mbs * DIV_ROUND_UP(ctx->tpf.denominator, ctx->tpf.numerator);
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(vxe_levels) - 1; i++)
		if (mbs <= vxe_levels[i].max_mbs && mbps <= vxe_levels[i].max_mbps &&
		    ctx->bitrate / 1000 <= vxe_levels[i].max_kbps &&
		    vxe_levels[i].ctrl >= ctx->level)
			break;
	return vxe_levels[i].idc;
}

/* constrained baseline: one slice, one reference, no reordering */
static void vxe_write_sps(struct vxe_ctx *ctx, u32 *t, u32 mbw, u32 mbh)
{
	u32 right = (mbw * 16 - ctx->src.width) / 2, bottom = (mbh * 16 - ctx->src.height) / 2;
	struct vxe_hdr h;

	hdr_begin(&h, t);
	hdr_add(&h, HDR_STARTCODE);
	hdr_u(&h, 32, 1);
	hdr_u(&h, 8, 0x67);
	hdr_u(&h, 8, 66);
	hdr_u(&h, 8, 0xc0);			/* constraint_set0 and 1 */
	hdr_u(&h, 8, vxe_level(ctx, mbw * mbh));
	hdr_ue(&h, 0);				/* seq_parameter_set_id */
	hdr_ue(&h, LOG2_MAX_FRAME_NUM - 4);
	hdr_ue(&h, 0);				/* pic_order_cnt_type */
	hdr_ue(&h, LOG2_MAX_POC_LSB - 4);
	hdr_ue(&h, 1);				/* max_num_ref_frames */
	hdr_u(&h, 1, 0);
	hdr_ue(&h, mbw - 1);
	hdr_ue(&h, mbh - 1);
	hdr_u(&h, 1, 1);			/* frame_mbs_only */
	hdr_u(&h, 1, 1);			/* direct_8x8_inference */
	hdr_u(&h, 1, right || bottom);
	if (right || bottom) {
		hdr_ue(&h, 0);
		hdr_ue(&h, right);
		hdr_ue(&h, 0);
		hdr_ue(&h, bottom);
	}
	/* the VUI says that nothing is reordered: no decoder need wait */
	hdr_u(&h, 1, 1);
	hdr_u(&h, 4, 0);			/* aspect, overscan, signal, chroma */
	hdr_u(&h, 4, 0);			/* timing, NAL and VCL HRD, pic_struct */
	hdr_u(&h, 1, 1);			/* bitstream_restriction */
	hdr_u(&h, 1, 1);
	hdr_ue(&h, 0);
	hdr_ue(&h, 0);
	hdr_ue(&h, 10);
	hdr_ue(&h, 10);
	hdr_ue(&h, 0);				/* max_num_reorder_frames */
	hdr_ue(&h, 1);				/* max_dec_frame_buffering */
	hdr_add(&h, HDR_ALIGN);
}

static void vxe_write_pps(u32 *t)
{
	struct vxe_hdr h;

	hdr_begin(&h, t);
	hdr_add(&h, HDR_STARTCODE);
	hdr_u(&h, 32, 1);
	hdr_u(&h, 8, 0x68);
	hdr_ue(&h, 0);				/* pic_parameter_set_id */
	hdr_ue(&h, 0);				/* seq_parameter_set_id */
	hdr_u(&h, 2, 0);			/* CAVLC, no field order counts */
	hdr_ue(&h, 0);				/* one slice group */
	hdr_ue(&h, 0);				/* num_ref_idx_l0 */
	hdr_ue(&h, 0);				/* num_ref_idx_l1 */
	hdr_u(&h, 3, 0);			/* no weighted prediction */
	hdr_add(&h, HDR_QP);
	hdr_add(&h, HDR_BITS);
	hdr_ue(&h, 0);				/* pic_init_qs */
	hdr_ue(&h, 0);				/* chroma_qp_index_offset */
	hdr_u(&h, 1, 1);			/* deblocking_filter_control_present */
	hdr_u(&h, 2, 0);
	hdr_add(&h, HDR_ALIGN);
}

static void vxe_write_slice(u32 *t, enum vxe_slice type, u32 seq_config)
{
	bool deblock = seq_config & SEQ_DEBLOCK;
	struct vxe_hdr h;

	t[0] = type == SLICE_P ? 1 : 0;
	t[1] = type == SLICE_P ? 0x10000 : 0;	/* the slice's type */
	t[2] = 0x140;				/* IPE control */
	t[3] = seq_config;
	t[4] = type;
	hdr_begin(&h, &t[5]);
	hdr_add(&h, HDR_STARTCODE);
	hdr_u(&h, 32, 1);
	hdr_u(&h, 1, 0);
	hdr_add(&h, HDR_REF_IDC);
	hdr_add(&h, HDR_BITS);
	hdr_u(&h, 5, type == SLICE_IDR ? 5 : 1);
	hdr_add(&h, HDR_FIRST_MB);
	hdr_add(&h, HDR_BITS);
	hdr_ue(&h, type == SLICE_P ? 0 : 2);
	hdr_ue(&h, 0);
	hdr_add(&h, HDR_FRAME_NUM);
	if (type == SLICE_IDR) {
		hdr_add(&h, HDR_BITS);
		hdr_add(&h, HDR_IDR_PIC_ID);
	}
	hdr_add(&h, HDR_PIC_ORDER_CNT);
	if (type == SLICE_P) {
		hdr_add(&h, HDR_NUM_REF);
		hdr_add(&h, HDR_REF_REORDER);
	}
	hdr_add(&h, HDR_WEIGHTS);
	hdr_add(&h, HDR_BITS);
	hdr_add(&h, HDR_REF_MARKING);
	hdr_add(&h, HDR_BITS);
	hdr_add(&h, HDR_SLICE_QP);
	hdr_add(&h, HDR_BITS);
	hdr_ue(&h, deblock ? 0 : 1);		/* disable_deblocking_filter_idc */
	if (deblock) {
		hdr_ue(&h, 0);
		hdr_ue(&h, 0);
	}
}

/* --- a session ------------------------------------------------------------- */

/*
 * The quantiser's costs.  The values are those of psb_video's
 * tng__H264ES_generate_bias_tables() (tng_hostbias.c), which came with this
 * notice:
 *
 * Copyright (c) 2011 Intel Corporation. All Rights Reserved.
 * Copyright (c) Imagination Technologies Limited, UK
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
static void vxe_write_bias(struct vxe_dev *vxe)
{
	static const u8 lambda_sad[40] = {
		2, 2, 2, 2, 3, 3, 4, 4, 4, 5, 5, 5, 5, 5, 6, 6, 6, 7, 7, 7,
		8, 8, 9, 11, 13, 14, 15, 17, 20, 23, 27, 31, 36, 41, 51, 62, 74, 79, 85, 91,
	};
	static const u8 lambda_satd[52] = {
		8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13,
		13, 14, 14, 15, 15, 16, 17, 18, 20, 21, 23, 25, 27, 30, 32, 38, 44, 50, 56, 63, 67,
		72, 77, 82, 87, 92,
	};
	static const u8 chroma_qp[52] = {
		0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
		24, 25, 26, 27, 28, 29, 29, 30, 31, 32, 32, 33, 34, 34, 35, 35, 36, 36, 37, 37, 37,
		38, 38, 38, 39, 39, 39, 39,
	};
	static const u16 direct[27] = {
		24, 24, 24, 24, 24, 24, 24, 24, 36, 48, 48, 60, 60, 72, 72, 84, 96, 108, 200, 324,
		384, 528, 672, 804, 924, 1044, 1104,
	};
	static const u16 inter[27] = {
		20, 20, 20, 20, 20, 20, 50, 100, 210, 420, 420, 445, 470, 495, 520, 535, 550, 570,
		715, 860, 900, 1000, 1200, 1400, 1600, 1800, 2000,
	};
	static const u8 intra8[27] = {
		7, 6, 6, 6, 6, 5, 5, 5, 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5, 5, 5, 6, 6,
	};
	int i;

	for (i = 51; i >= 0; i--)
		vxe_write(vxe, VXE_BIAS_LAMBDA,
			  lambda_sad[max(i - 12, 0)] << 16 | lambda_satd[i] << 8 | chroma_qp[i]);
	for (i = 26; i >= 0; i--) {
		vxe_write(vxe, VXE_BIAS_INTER, inter[i]);
		vxe_write(vxe, VXE_BIAS_DIRECT, direct[i]);
		vxe_write(vxe, VXE_BIAS_INTRA16, 0);
		vxe_write(vxe, VXE_BIAS_INTRA8, intra8[i]);
	}
	for (i = 0; i < VXE_PIPES; i++) {
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_REJECT), 0);
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_SZ), 0);
	}
}

static void vxe_session_free(struct vxe_ctx *ctx)
{
	struct vxe_dev *vxe = ctx->vxe;
	unsigned int i;

	ctx->session = false;
	vxe_mem_free(vxe, &ctx->mtx);
	vxe_mem_free(vxe, &ctx->templates);
	vxe_mem_free(vxe, &ctx->work);
	for (i = 0; i < N_RECON; i++)
		vxe_mem_free(vxe, &ctx->recon[i]);
}

static void vxe_write_context(struct vxe_ctx *ctx, u32 mbw, u32 mbh)
{
	/* the vector search of an IDR and of pictures 1 to 8 */
	static const u8 mv_config[] = { 0x40, 0x44, 0x41, 0x42, 0x43, 0x43, 0x43, 0x43, 0x43 };
	const struct vxe_fmt *fmt = ctx->fmt;
	bool planar = fmt->fourcc == V4L2_PIX_FMT_YUV420;
	u32 seq = SEQ_CONFIG | FIELD_PREP(SEQ_FORMAT, fmt->seq) | (no_deblock ? 0 : SEQ_DEBLOCK);
	u32 stride = ctx->src.bytesperline;
	u32 above = ALIGN(mbw, 64) * 0x60, vectors = ALIGN(mbw, 64) * mbh * 16;
	struct vxe_dev *vxe = ctx->vxe;
	u8 *tpl = ctx->templates.cpu;
	u32 va = ctx->templates.va, w, i;
	u32 *c = ctx->mtx.cpu;
	u16 *gop;

	/* the templates' page: 0x140 bytes each of the slices', then the rest, 0xf00 stays empty */
	memset(tpl, 0, ctx->templates.size);
	for (i = SLICE_IDR; i <= SLICE_P; i++)
		vxe_write_slice((u32 *)(tpl + 0x140 * i), i, seq);
	vxe_write_sps(ctx, (u32 *)(tpl + 0x800), mbw, mbh);
	vxe_write_pps((u32 *)(tpl + 0x900));
	*(u32 *)(tpl + 0xa00) = mbh << 16 | 1;	/* the slice map: one, of all the rows */
	gop = (u16 *)(tpl + 0xb00);		/* no hierarchy: each picture refers to the last */
	gop[0] = 0x3d;
	for (i = 0; i < 7; i++)
		gop[1 + i] = 0x1002 + 8 * i;

#define C(off) c[(off) / 4]
	memset(c, 0, ctx->mtx.size);
	C(CTX_HEIGHT) = mbh * 16 << 16 | mbw * 16;
	C(CTX_WIDTH_MBS) = mbw;
	C(CTX_HEIGHT_MBS) = mbh;
	for (i = 0; i < N_RECON; i++)
		C(CTX_RECON + 4 * i) = ctx->recon[i].va;
	w = ctx->work.va;
	for (i = 0; i < N_ABOVE; i++, w += ALIGN(above, SZ_4K))
		C(CTX_ABOVE + 4 * i) = w;
	for (i = 0; i < N_COLOCATED; i++, w += ALIGN(vectors, SZ_4K))
		C(CTX_COLOCATED + 4 * i) = w;
	for (i = 0; i < N_MV; i++, w += ALIGN(vectors, SZ_4K))
		C(CTX_MV + 4 * i) = w;
	for (i = 0; i < RING_ENTRIES; i++)
		C(CTX_WRITEBACK + 4 * i) = vxe->ring.va + i * RING_ENTRY_WORDS * sizeof(u32);
	C(CTX_MVC_VIEW) = 0xffff0000;
	for (i = 0; i < 5; i++)
		C(CTX_SLICE_TEMPLATE + 4 * i) = va + (i <= SLICE_P ? 0x140 * i : 0xe00);
	C(CTX_PIC_TEMPLATE) = va + 0x900;
	for (i = 1; i < 4; i++)
		C(CTX_PIC_TEMPLATE + 4 * i) = va + 0xe00;
	for (i = 0; i < 9; i++) {
		C(CTX_SLICE_MAP + 4 * i) = va + 0xa00;
		C(CTX_LTREF_HEADER + 4 * i) = va + 0xe00;
	}
	C(CTX_FLAT_GOP) = va + 0xb00;
	C(CTX_SEQ_TEMPLATE) = va + 0x800;
	C(CTX_SRC_STRIDE) = stride >> planar << 16 | stride;
	C(CTX_ROW_STRIDE) = stride >> planar << 16 | stride;
	C(CTX_IDR_PERIOD) = 30;			/* the host asks for its IDRs itself */
	C(CTX_PIC_ON_LEVEL) = 0x1000000;
	C(CTX_INITIAL_QP) = 26;
	C(CTX_BU_SIZE) = mbw;
	for (i = 0; i < ARRAY_SIZE(mv_config); i++) {
		C(CTX_MV_IDR + 12 * i) = 0x1000100;
		C(CTX_MV_IDR + 12 * i + 4) = 0x100000;
		C(CTX_MV_IDR + 12 * i + 8) = mv_config[i] << 24 | 0x830d07;
	}
	C(CTX_MV_B_TABLE) = va + 0xe00;
	C(CTX_FORMAT) = fmt->hw;
	C(CTX_STANDARD) = STANDARD_H264;
	C(CTX_RC_MODE) = RC_MODE_HOST;
	C(CTX_FIRST_PIC) = 1;
	C(CTX_TOP_FIELD_FIRST) = 0x10000;
	C(CTX_FLAGS_360) = 0x10000;
	C(CTX_FLAGS_364) = 1;
	C(CTX_SLICES) = 0x01010100;
	C(CTX_PRED_COMB) = 0x3000;
	C(CTX_TILE_USE) = 0x3f3f3f3f;
	C(CTX_CACHE_CHUNKS) = CACHE_CHUNKS;
	C(CTX_IPE_CLIPPING) = 0x1ffff;
	C(CTX_COMP_CONTROL) = 4;
	C(CTX_COMP_INTRA_MODES) = 0x3ffff;
	C(CTX_IPCM_0) = 0x1900000;
	C(CTX_IPCM_1) = 0xc80;
	C(CTX_JMCOMP) = 0x8000;
	C(CTX_DEBLOCK) = no_deblock;
	C(CTX_VLC) = 1;
	C(CTX_ROUNDING) = 1;
	C(CTX_HEADER_SLOT) = 0xff0000;
	C(CTX_PIPES) = 0x100;
	C(CTX_RC_MBS) = mbw << 16 | mbw * mbh;
	C(CTX_RC_UNITS) = mbh;
	C(CTX_RC_MB_ROW) = mbw << 24 | 26;
#undef C
}

static int vxe_session_start(struct vxe_ctx *ctx)
{
	u32 mbw = DIV_ROUND_UP(ctx->src.width, 16), mbh = DIV_ROUND_UP(ctx->src.height, 16);
	u32 above = ALIGN(ALIGN(mbw, 64) * 0x60, SZ_4K);
	u32 vectors = ALIGN(ALIGN(mbw, 64) * mbh * 16, SZ_4K);
	struct vxe_dev *vxe = ctx->vxe;
	u32 tag = 0xa5, word = FIELD_PREP(CMD_TAG, tag) | CMD_SETVIDEO;
	unsigned int i;
	int ret;

	if (!ctx->mtx.cpu) {
		ret = vxe_mem_alloc(vxe, &ctx->mtx, CTX_SIZE, 0);
		ret = ret ?: vxe_mem_alloc(vxe, &ctx->templates, SZ_4K, 0);
		ret = ret ?: vxe_mem_alloc(vxe, &ctx->work, N_ABOVE * above +
					   (N_COLOCATED + N_MV) * vectors, 0);
		for (i = 0; i < N_RECON && !ret; i++)
			ret = vxe_mem_alloc(vxe, &ctx->recon[i],
					    ALIGN(mbw * 16, 64) * ALIGN(mbh * 16, 64) * 3 / 2, 0);
		if (ret) {
			vxe_session_free(ctx);
			return ret;
		}
	}
	vxe_write_context(ctx, mbw, mbh);
	ret = vxe_mmu_flush(vxe);
	if (ret)
		return ret;
	vxe_write(vxe, VXE_MAN_CLK_GATE, VXE_MAN_CLK_GATE_MTX);
	vxe_write(vxe, VXE_MAN_CLK_GATE, 0);
	for (i = 0; i < VXE_PIPES; i++) {
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_SEQ_CONFIG), SEQ_CONFIG);
		vxe_write(vxe, VXE_PIPE(i, VXE_PIPE_CACHE_CHUNKS), CACHE_CHUNKS);
	}
	vxe_write_bias(vxe);
	vxe_expect(vxe, word);
	ret = vxe_cmd(vxe, word, NULL, 0, ctx->mtx.va, CMD_SYNC(tag));
	ret = ret ?: vxe_wait(vxe, false);
	if (ret)
		return ret;
	ctx->session = true;
	ctx->frame = 0;
	ctx->since_idr = 0;
	return 0;
}

/* --- the rate control ------------------------------------------------------ */

/* the quantiser's step, 256 for 0: it doubles every six */
static u32 vxe_qstep(int qp)
{
	static const u16 step[] = { 256, 287, 323, 362, 406, 456 };

	return step[qp % 6] << qp / 6;
}

static void vxe_rc_init(struct vxe_ctx *ctx)
{
	u32 mbs = DIV_ROUND_UP(ctx->src.width, 16) * DIV_ROUND_UP(ctx->src.height, 16);

	memset(&ctx->rc, 0, sizeof(ctx->rc));
	ctx->rc.qp = -1;
	/* a guess for the first pictures: bits a macroblock at quantiser 26 */
	ctx->rc.cost_i = (u64)mbs * 110 * vxe_qstep(26);
	ctx->rc.cost_p = (u64)mbs * 20 * vxe_qstep(26);
}

/* the bits a picture of a GOP is planned to have, all at one quantiser */
static u32 vxe_rc_plan(struct vxe_ctx *ctx, bool intra)
{
	u32 gop = clamp(ctx->gop, 1U, 300U);
	struct vxe_rc *rc = &ctx->rc;
	u64 sum = rc->cost_i + rc->cost_p * (gop - 1);

	/* the costs in units that keep the product within 64 bits */
	return div64_u64((u64)rc->frame_bits * gop * ((intra ? rc->cost_i : rc->cost_p) >> 12),
			 (sum >> 12) ?: 1);
}

static int vxe_rc_quantiser(struct vxe_ctx *ctx, bool intra)
{
	u32 fps = max(ctx->tpf.denominator / ctx->tpf.numerator, 1U);
	struct vxe_rc *rc = &ctx->rc;
	u32 target, plan;
	s64 repay;
	u64 cost;
	int qp;

	if (!ctx->rc_enable)
		return intra ? ctx->qp_i : ctx->qp_p;
	rc->frame_bits = max_t(u32, div_u64((u64)ctx->bitrate * ctx->tpf.numerator,
					    ctx->tpf.denominator), 1);
	plan = max(vxe_rc_plan(ctx, intra), 1U);
	/* what was over or under the plan is made up for in a second */
	repay = div_s64(rc->debt, fps);
	repay = clamp_t(s64, repay, -(s64)(rc->frame_bits / 2), rc->frame_bits / 2);
	target = plan - div_s64(repay * plan, rc->frame_bits * 2);
	target = max(target, plan / 4);
	cost = intra ? rc->cost_i : rc->cost_p;
	for (qp = ctx->qp_min; qp < ctx->qp_max; qp++)
		if ((u64)target * vxe_qstep(qp) >= cost)
			break;
	if (rc->qp >= 0 && rc->seen_p)
		qp = clamp(qp, rc->qp - 2, rc->qp + 4);
	return clamp(qp, (int)ctx->qp_min, (int)ctx->qp_max);
}

/*
 * A picture of a new scene can take many times its plan.  Such a one is not
 * sent: it is coded again as an IDR, for a quarter of a second's bits.  Returns
 * that quantiser, or 0 when the picture is fine.
 */
static int vxe_rc_again(struct vxe_ctx *ctx, bool intra, int qp, u32 bytes)
{
	u64 bits = (u64)bytes * 8, limit = max(ctx->bitrate / 4, 1U);
	struct vxe_rc *rc = &ctx->rc;
	u64 cost = bits * vxe_qstep(qp);
	int again;

	if (!ctx->rc_enable || bits < 2 * limit || bits < 4ULL * vxe_rc_plan(ctx, intra))
		return 0;
	for (again = qp; again < ctx->qp_max; again++)
		if (limit * vxe_qstep(again) >= cost)
			break;
	if (again < qp + 3)
		return 0;
	/* what is known of the old scene is worth nothing */
	rc->cost_i = cost;
	rc->cost_p = cost / 5;
	rc->seen_p = false;
	return again;
}

static void vxe_rc_update(struct vxe_ctx *ctx, bool intra, int qp, u32 bytes)
{
	struct vxe_rc *rc = &ctx->rc;
	u64 cost = (u64)bytes * 8 * vxe_qstep(qp);
	s64 limit = (s64)ctx->bitrate * 2;

	rc->qp = qp;
	if (!ctx->rc_enable)
		return;
	rc->debt = clamp(rc->debt + (s64)bytes * 8 - vxe_rc_plan(ctx, intra), -limit, limit);
	if (intra) {
		rc->cost_i = cost;
		rc->seen_i = true;
	} else {
		rc->cost_p = rc->seen_p ? (rc->cost_p * 3 + cost) / 4 : cost;
		rc->seen_p = true;
	}
}

/* --- a picture ------------------------------------------------------------- */

static int vxe_encode(struct vxe_ctx *ctx, struct vb2_v4l2_buffer *src,
		      struct vb2_v4l2_buffer *dst, bool idr, int qp)
{
	struct vxe_dev *vxe = ctx->vxe;
	u32 luma = to_buf(&src->vb2_buf)->va;
	u32 cb = luma, cr;
	struct vxe_buf *out = to_buf(&dst->vb2_buf);
	u32 *hdr = vxe->header.cpu + vxe->header.size - CODED_HEADER;
	u32 size = vb2_plane_size(&dst->vb2_buf, 0);
	u32 tag = (0xa5 + ctx->frame) & 0xff, next = (tag + 1) & 0xff;
	u32 word = FIELD_PREP(CMD_TAG, next) | CMD_ENCODE, bytes;
	int ret;

	if (ctx->fmt->fourcc != V4L2_PIX_FMT_YUYV)
		cb += ctx->src.bytesperline * ctx->src.height;
	cr = cb;
	if (ctx->fmt->fourcc == V4L2_PIX_FMT_YUV420)
		cr += ctx->src.bytesperline / 2 * (ctx->src.height / 2);
	if (READ_ONCE(vxe->flush)) {
		ret = vxe_mmu_flush(vxe);
		if (ret)
			return ret;
	}
	memset(hdr, 0, CODED_HEADER);
	vxe_expect(vxe, word);
	/* the buffer's mapping starts with a page of ours, for the coded picture's header */
	ret = vxe_pic_cmd(vxe, tag, CMD_PROVIDE_BUFFER, BUFFER_CODED,
			  out->va + SZ_4K - CODED_HEADER, ALIGN_DOWN(size, SZ_4K), 0);
	ret = ret ?: vxe_pic_cmd(vxe, tag, CMD_PICMGMT, PICMGMT_REF_TYPE,
				 idr ? FRAME_IDR : FRAME_INTER_P);
	ret = ret ?: vxe_pic_cmd(vxe, tag, CMD_PICMGMT, PICMGMT_RATE, 0, ctx->bitrate);
	ret = ret ?: vxe_pic_cmd(vxe, tag, CMD_PICMGMT, PICMGMT_QUANT, 0x20, 0, qp << 16);
	if (ret)
		return ret;
	vxe_write_bias(vxe);
	ret = vxe_pic_cmd(vxe, tag, CMD_PROVIDE_BUFFER, BUFFER_SOURCE, 0, luma, cb, cr,
			  luma, cb, cr, ctx->frame & 0xff);
	ret = ret ?: vxe_pic_cmd(vxe, tag, CMD_PROVIDE_BUFFER, BUFFER_RECON,
				 ctx->recon[ctx->frame % 2].va, BUFFER_NO_HEADER);
	ret = ret ?: vxe_pic_cmd(vxe, tag, CMD_PROVIDE_BUFFER, BUFFER_REF0,
				 ctx->recon[(ctx->frame + 1) % 2].va, BUFFER_NO_HEADER);
	ret = ret ?: vxe_cmd(vxe, word, NULL, 0, 0, CMD_SYNC(next));
	ret = ret ?: vxe_wait(vxe, true);
	if (ret)
		return ret;
	ctx->frame++;
	rmb();		/* the header after its message */
	bytes = hdr[0];
	if (!bytes || bytes > size) {
		dev_err(vxe->dev, "picture %u: %u bytes in a buffer of %u\n", ctx->frame, bytes,
			size);
		return -EIO;
	}
	dev_dbg(vxe->dev, "picture %u: %s, quantiser %d, %u bytes\n", ctx->frame,
		idr ? "IDR" : "P", qp, bytes);
	vb2_set_plane_payload(&dst->vb2_buf, 0, bytes);
	return bytes;
}

static const struct v4l2_event vxe_eos = { .type = V4L2_EVENT_EOS };

static void vxe_work(struct work_struct *work)
{
	struct vxe_dev *vxe = container_of(work, struct vxe_dev, work);
	struct vxe_ctx *ctx = vxe->cur;
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;
	struct vb2_v4l2_buffer *src, *dst;
	enum vb2_buffer_state state = VB2_BUF_STATE_DONE;
	int ret, qp, again;
	bool idr;

	/* they stay queued meanwhile: a stop command looks for the last picture there */
	src = v4l2_m2m_next_src_buf(m2m);
	dst = v4l2_m2m_next_dst_buf(m2m);
	ret = vxe_power_up(vxe);
	if (!ret && !ctx->session)
		ret = vxe_session_start(ctx);
	idr = xchg(&ctx->force_idr, false);
	idr |= !ctx->frame || ctx->since_idr >= max(ctx->gop, 1U);
	if (!ret) {
		qp = vxe_rc_quantiser(ctx, idr);
		ret = vxe_encode(ctx, src, dst, idr, qp);
	}
	if (ret > 0) {
		again = vxe_rc_again(ctx, idr, qp, ret);
		if (again) {
			idr = true;
			qp = again;
			ret = vxe_encode(ctx, src, dst, idr, qp);
		}
	}
	if (ret > 0)
		vxe_rc_update(ctx, idr, qp, ret);

	v4l2_m2m_buf_copy_metadata(src, dst, true);
	dst->flags &= ~(V4L2_BUF_FLAG_KEYFRAME | V4L2_BUF_FLAG_PFRAME | V4L2_BUF_FLAG_BFRAME);
	dst->flags |= idr ? V4L2_BUF_FLAG_KEYFRAME : V4L2_BUF_FLAG_PFRAME;
	dst->field = V4L2_FIELD_NONE;
	src->sequence = ctx->src_seq++;
	dst->sequence = ctx->dst_seq++;
	if (ret < 0) {
		/* start over with the next picture */
		vxe_power_down(vxe);
		ctx->session = false;
		ctx->frame = 0;
		vb2_set_plane_payload(&dst->vb2_buf, 0, 0);
		state = VB2_BUF_STATE_ERROR;
		ctx->errors++;
	} else {
		ctx->errors = 0;
		ctx->since_idr = idr ? 1 : ctx->since_idr + 1;
	}
	/*
	 * A stop command must find the picture either still queued or already
	 * given back.  The event has to be there when the last picture is, and
	 * ffmpeg stops reading at the event: see vxe_poll().
	 */
	spin_lock(&ctx->drain);
	v4l2_m2m_src_buf_remove(m2m);
	v4l2_m2m_dst_buf_remove(m2m);
	if (v4l2_m2m_is_last_draining_src_buf(m2m, src)) {
		dst->flags |= V4L2_BUF_FLAG_LAST;
		v4l2_m2m_mark_stopped(m2m);
		v4l2_event_queue_fh(&ctx->fh, &vxe_eos);
	}
	v4l2_m2m_buf_done(src, state);
	v4l2_m2m_buf_done(dst, state);
	spin_unlock(&ctx->drain);
	if (ctx->errors >= VXE_MAX_ERRORS) {
		/* it does not recover: tell the program instead of failing every picture */
		dev_err(vxe->dev, "%u pictures failed in a row, giving up\n", ctx->errors);
		vb2_queue_error(v4l2_m2m_get_src_vq(m2m));
		vb2_queue_error(v4l2_m2m_get_dst_vq(m2m));
	}
	v4l2_m2m_job_finish(vxe->m2m, m2m);
}

static void vxe_device_run(void *priv)
{
	struct vxe_ctx *ctx = priv;

	ctx->vxe->cur = ctx;
	queue_work(ctx->vxe->wq, &ctx->vxe->work);
}

static const struct v4l2_m2m_ops vxe_m2m_ops = {
	.device_run = vxe_device_run,
};

/* --- the queues ------------------------------------------------------------ */

static struct v4l2_pix_format *vxe_pix(struct vxe_ctx *ctx, u32 type)
{
	return V4L2_TYPE_IS_OUTPUT(type) ? &ctx->src : &ctx->dst;
}

static int vxe_queue_setup(struct vb2_queue *q, unsigned int *nbufs, unsigned int *nplanes,
			   unsigned int sizes[], struct device *alloc_devs[])
{
	u32 size = vxe_pix(vb2_get_drv_priv(q), q->type)->sizeimage;

	if (*nplanes)
		return sizes[0] < size ? -EINVAL : 0;
	*nplanes = 1;
	sizes[0] = size;
	return 0;
}

static int vxe_buf_init(struct vb2_buffer *vb)
{
	struct vxe_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct sg_table *sgt = vb2_dma_sg_plane_desc(vb, 0);
	struct vxe_dev *vxe = ctx->vxe;
	struct vxe_buf *buf = to_buf(vb);
	u32 size = ALIGN(vb2_plane_size(vb, 0), SZ_4K), off = 0;
	struct sg_dma_page_iter it;

	/* a coded picture's header goes into a page ahead of its buffer */
	if (V4L2_TYPE_IS_CAPTURE(vb->type))
		off = SZ_4K;
	if (sgt->sgl->offset)
		return -EINVAL;
	buf->size = size + off;
	buf->va = gen_pool_alloc(vxe->va, buf->size);
	if (!buf->va)
		return -ENOMEM;
	if (off)
		vxe_map(vxe, buf->va, vxe->header.dma, SZ_4K);
	for_each_sgtable_dma_page(sgt, &it, 0) {
		if (off >= buf->size)
			break;
		vxe_map(vxe, buf->va + off, sg_page_iter_dma_address(&it), SZ_4K);
		off += SZ_4K;
	}
	WRITE_ONCE(vxe->flush, true);
	return 0;
}

static void vxe_buf_cleanup(struct vb2_buffer *vb)
{
	struct vxe_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vxe_buf *buf = to_buf(vb);

	if (!buf->va)
		return;
	vxe_unmap(ctx->vxe, buf->va, buf->size);
	gen_pool_free(ctx->vxe->va, buf->va, buf->size);
	buf->va = 0;
}

static int vxe_buf_out_validate(struct vb2_buffer *vb)
{
	to_vb2_v4l2_buffer(vb)->field = V4L2_FIELD_NONE;
	return 0;
}

static int vxe_buf_prepare(struct vb2_buffer *vb)
{
	struct vxe_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	u32 size = vxe_pix(ctx, vb->type)->sizeimage;

	if (vb2_plane_size(vb, 0) < size)
		return -EINVAL;
	if (V4L2_TYPE_IS_CAPTURE(vb->type))
		vb2_set_plane_payload(vb, 0, 0);
	return 0;
}

static void vxe_buf_queue(struct vb2_buffer *vb)
{
	struct vxe_ctx *ctx = vb2_get_drv_priv(vb->vb2_queue);
	struct vb2_v4l2_buffer *vbuf = to_vb2_v4l2_buffer(vb);
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;

	if (V4L2_TYPE_IS_CAPTURE(vb->type) && vb2_is_streaming(vb->vb2_queue) &&
	    v4l2_m2m_dst_buf_is_last(m2m)) {
		vbuf->field = V4L2_FIELD_NONE;
		vbuf->sequence = ctx->dst_seq++;
		v4l2_m2m_last_buffer_done(m2m, vbuf);
		v4l2_event_queue_fh(&ctx->fh, &vxe_eos);
		return;
	}
	v4l2_m2m_buf_queue(m2m, vbuf);
}

static void vxe_return_all(struct vxe_ctx *ctx, u32 type, enum vb2_buffer_state state)
{
	struct vb2_v4l2_buffer *vbuf;

	while ((vbuf = V4L2_TYPE_IS_OUTPUT(type) ? v4l2_m2m_src_buf_remove(ctx->fh.m2m_ctx) :
						   v4l2_m2m_dst_buf_remove(ctx->fh.m2m_ctx)))
		v4l2_m2m_buf_done(vbuf, state);
}

static int vxe_start_streaming(struct vb2_queue *q, unsigned int count)
{
	struct vxe_ctx *ctx = vb2_get_drv_priv(q);
	struct vxe_dev *vxe = ctx->vxe;
	int ret;

	if (vxe->owner && vxe->owner != ctx) {
		vxe_return_all(ctx, q->type, VB2_BUF_STATE_QUEUED);
		return -EBUSY;
	}
	if (!vxe->fw) {
		ret = request_firmware(&vxe->fw, VXE_FIRMWARE, vxe->dev);
		if (ret) {
			vxe->fw = NULL;
			vxe_return_all(ctx, q->type, VB2_BUF_STATE_QUEUED);
			return ret;
		}
	}
	vxe->owner = ctx;
	ctx->errors = 0;
	v4l2_m2m_update_start_streaming_state(ctx->fh.m2m_ctx, q);
	if (V4L2_TYPE_IS_OUTPUT(q->type)) {
		ctx->src_seq = 0;
		vxe_rc_init(ctx);
	} else {
		ctx->dst_seq = 0;
	}
	return 0;
}

/* no job runs now: v4l2-mem2mem has waited for it */
static void vxe_stop_streaming(struct vb2_queue *q)
{
	struct vxe_ctx *ctx = vb2_get_drv_priv(q);
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;
	struct vxe_dev *vxe = ctx->vxe;
	struct vb2_queue *other = v4l2_m2m_get_vq(m2m, V4L2_TYPE_IS_OUTPUT(q->type) ?
						  V4L2_BUF_TYPE_VIDEO_CAPTURE :
						  V4L2_BUF_TYPE_VIDEO_OUTPUT);

	v4l2_m2m_update_stop_streaming_state(m2m, q);
	vxe_return_all(ctx, q->type, VB2_BUF_STATE_ERROR);
	if (V4L2_TYPE_IS_OUTPUT(q->type) && v4l2_m2m_has_stopped(m2m))
		v4l2_event_queue_fh(&ctx->fh, &vxe_eos);
	if (vxe->owner != ctx)
		return;
	vxe_power_down(vxe);
	vxe_session_free(ctx);
	ctx->frame = 0;
	if (!vb2_is_streaming(other))
		vxe->owner = NULL;
}

static const struct vb2_ops vxe_vb2_ops = {
	.queue_setup = vxe_queue_setup,
	.buf_init = vxe_buf_init,
	.buf_cleanup = vxe_buf_cleanup,
	.buf_out_validate = vxe_buf_out_validate,
	.buf_prepare = vxe_buf_prepare,
	.buf_queue = vxe_buf_queue,
	.start_streaming = vxe_start_streaming,
	.stop_streaming = vxe_stop_streaming,
	.wait_prepare = vb2_ops_wait_prepare,
	.wait_finish = vb2_ops_wait_finish,
};

static int vxe_queue_init(void *priv, struct vb2_queue *src, struct vb2_queue *dst)
{
	struct vxe_ctx *ctx = priv;
	struct vb2_queue *q[] = { src, dst };
	unsigned int i;
	int ret;

	src->type = V4L2_BUF_TYPE_VIDEO_OUTPUT;
	dst->type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
	for (i = 0; i < ARRAY_SIZE(q); i++) {
		q[i]->io_modes = VB2_MMAP | VB2_DMABUF;
		q[i]->drv_priv = ctx;
		q[i]->buf_struct_size = sizeof(struct vxe_buf);
		q[i]->ops = &vxe_vb2_ops;
		q[i]->mem_ops = &vb2_dma_sg_memops;
		q[i]->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
		q[i]->lock = &ctx->vxe->lock;
		q[i]->dev = ctx->vxe->dev;
		ret = vb2_queue_init(q[i]);
		if (ret)
			return ret;
	}
	return 0;
}

/* --- the ioctls ------------------------------------------------------------ */

static int vxe_querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, VXE_NAME, sizeof(cap->driver));
	strscpy(cap->card, "Apple VXE380 H.264 encoder", sizeof(cap->card));
	return 0;
}

static int vxe_enum_fmt_cap(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index)
		return -EINVAL;
	f->pixelformat = V4L2_PIX_FMT_H264;
	return 0;
}

static int vxe_enum_fmt_out(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->index >= ARRAY_SIZE(vxe_fmts))
		return -EINVAL;
	f->pixelformat = vxe_fmts[f->index].fourcc;
	return 0;
}

static const struct vxe_fmt *vxe_find_fmt(u32 fourcc)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(vxe_fmts); i++)
		if (vxe_fmts[i].fourcc == fourcc)
			return &vxe_fmts[i];
	return NULL;
}

static const struct vxe_fmt *vxe_fill_src(struct v4l2_pix_format *p)
{
	const struct vxe_fmt *fmt = vxe_find_fmt(p->pixelformat) ?: &vxe_fmts[0];

	v4l_bound_align_image(&p->width, VXE_MIN_WIDTH, VXE_MAX_WIDTH, 1,
			      &p->height, VXE_MIN_HEIGHT, VXE_MAX_HEIGHT, 1, 0);
	p->pixelformat = fmt->fourcc;
	p->field = V4L2_FIELD_NONE;
	/* each plane's lines are multiples of 64 bytes */
	p->bytesperline = ALIGN(p->width * fmt->bpp,
				fmt->fourcc == V4L2_PIX_FMT_YUV420 ? 128 : 64);
	/* the encoder reads whole macroblocks: the last rows' too */
	if (fmt->fourcc == V4L2_PIX_FMT_YUYV)
		p->sizeimage = p->bytesperline * ALIGN(p->height, 16);
	else
		p->sizeimage = p->bytesperline * (p->height + ALIGN(p->height, 16) / 2);
	return fmt;
}

static void vxe_fill_dst(struct vxe_ctx *ctx, struct v4l2_pix_format *p)
{
	p->width = ctx->src.width;
	p->height = ctx->src.height;
	p->pixelformat = V4L2_PIX_FMT_H264;
	p->field = V4L2_FIELD_NONE;
	p->bytesperline = 0;
	p->sizeimage = PAGE_ALIGN(clamp_t(u32, p->sizeimage,
					  max(VXE_MIN_CODED, p->width * p->height * 3 / 2),
					  SZ_8M));
	p->colorspace = ctx->src.colorspace;
	p->ycbcr_enc = ctx->src.ycbcr_enc;
	p->quantization = ctx->src.quantization;
	p->xfer_func = ctx->src.xfer_func;
}

static int vxe_g_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	f->fmt.pix = *vxe_pix(to_ctx(file), f->type);
	return 0;
}

static int vxe_try_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	vxe_fill_src(&f->fmt.pix);
	return 0;
}

static int vxe_try_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	vxe_fill_dst(to_ctx(file), &f->fmt.pix);
	return 0;
}

static int vxe_s_fmt_out(struct file *file, void *priv, struct v4l2_format *f)
{
	struct vxe_ctx *ctx = to_ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_src_vq(ctx->fh.m2m_ctx)) ||
	    vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;
	ctx->fmt = vxe_fill_src(&f->fmt.pix);
	ctx->src = f->fmt.pix;
	ctx->dst.sizeimage = 0;
	vxe_fill_dst(ctx, &ctx->dst);
	return 0;
}

static int vxe_s_fmt_cap(struct file *file, void *priv, struct v4l2_format *f)
{
	struct vxe_ctx *ctx = to_ctx(file);

	if (vb2_is_busy(v4l2_m2m_get_dst_vq(ctx->fh.m2m_ctx)))
		return -EBUSY;
	vxe_fill_dst(ctx, &f->fmt.pix);
	ctx->dst = f->fmt.pix;
	return 0;
}

static int vxe_g_parm(struct file *file, void *priv, struct v4l2_streamparm *p)
{
	struct vxe_ctx *ctx = to_ctx(file);

	if (!V4L2_TYPE_IS_OUTPUT(p->type))
		return -EINVAL;
	p->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
	p->parm.output.timeperframe = ctx->tpf;
	return 0;
}

static int vxe_s_parm(struct file *file, void *priv, struct v4l2_streamparm *p)
{
	struct v4l2_fract *t = &p->parm.output.timeperframe;

	if (!V4L2_TYPE_IS_OUTPUT(p->type))
		return -EINVAL;
	/* 1 to 120 pictures a second */
	if (!t->numerator || !t->denominator || t->denominator < t->numerator ||
	    t->denominator / t->numerator > 120)
		*t = (struct v4l2_fract){ 1, 30 };
	to_ctx(file)->tpf = *t;
	return vxe_g_parm(file, priv, p);
}

static int vxe_enum_framesizes(struct file *file, void *priv, struct v4l2_frmsizeenum *f)
{
	if (f->index)
		return -EINVAL;
	if (f->pixel_format != V4L2_PIX_FMT_H264 && !vxe_find_fmt(f->pixel_format))
		return -EINVAL;
	f->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	f->stepwise = (struct v4l2_frmsize_stepwise){
		VXE_MIN_WIDTH, VXE_MAX_WIDTH, 2, VXE_MIN_HEIGHT, VXE_MAX_HEIGHT, 2
	};
	return 0;
}

static int vxe_subscribe(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_EOS)
		return v4l2_event_subscribe(fh, sub, 0, NULL);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

static int vxe_encoder_cmd(struct file *file, void *priv, struct v4l2_encoder_cmd *cmd)
{
	struct vxe_ctx *ctx = container_of(file->private_data, struct vxe_ctx, fh);
	struct v4l2_m2m_ctx *m2m = ctx->fh.m2m_ctx;
	bool stopped;
	int ret;

	ret = v4l2_m2m_ioctl_try_encoder_cmd(file, priv, cmd);
	if (ret)
		return ret;
	/* nothing to stop or to start before that */
	if (!vb2_is_streaming(v4l2_m2m_get_src_vq(m2m)))
		return 0;
	spin_lock(&ctx->drain);
	ret = v4l2_m2m_ioctl_encoder_cmd(file, priv, cmd);
	stopped = v4l2_m2m_has_stopped(m2m);
	spin_unlock(&ctx->drain);
	if (ret)
		return ret;
	if (cmd->cmd == V4L2_ENC_CMD_STOP && stopped)
		v4l2_event_queue_fh(&ctx->fh, &vxe_eos);
	return 0;
}

static const struct v4l2_ioctl_ops vxe_ioctl_ops = {
	.vidioc_querycap = vxe_querycap,
	.vidioc_enum_fmt_vid_cap = vxe_enum_fmt_cap,
	.vidioc_enum_fmt_vid_out = vxe_enum_fmt_out,
	.vidioc_g_fmt_vid_cap = vxe_g_fmt,
	.vidioc_g_fmt_vid_out = vxe_g_fmt,
	.vidioc_try_fmt_vid_cap = vxe_try_fmt_cap,
	.vidioc_try_fmt_vid_out = vxe_try_fmt_out,
	.vidioc_s_fmt_vid_cap = vxe_s_fmt_cap,
	.vidioc_s_fmt_vid_out = vxe_s_fmt_out,
	.vidioc_g_parm = vxe_g_parm,
	.vidioc_s_parm = vxe_s_parm,
	.vidioc_enum_framesizes = vxe_enum_framesizes,
	.vidioc_reqbufs = v4l2_m2m_ioctl_reqbufs,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_prepare_buf = v4l2_m2m_ioctl_prepare_buf,
	.vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf,
	.vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon,
	.vidioc_streamoff = v4l2_m2m_ioctl_streamoff,
	.vidioc_try_encoder_cmd = v4l2_m2m_ioctl_try_encoder_cmd,
	.vidioc_encoder_cmd = vxe_encoder_cmd,
	.vidioc_subscribe_event = vxe_subscribe,
	.vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static int vxe_s_ctrl(struct v4l2_ctrl *ctrl)
{
	struct vxe_ctx *ctx = container_of(ctrl->handler, struct vxe_ctx, ctrls);

	switch (ctrl->id) {
	case V4L2_CID_MPEG_VIDEO_BITRATE:
		ctx->bitrate = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_GOP_SIZE:
		ctx->gop = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE:
		ctx->rc_enable = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP:
		ctx->qp_i = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP:
		ctx->qp_p = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_MIN_QP:
		ctx->qp_min = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_MAX_QP:
		ctx->qp_max = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_H264_LEVEL:
		ctx->level = ctrl->val;
		break;
	case V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME:
		ctx->force_idr = true;
		break;
	}
	return 0;
}

static const struct v4l2_ctrl_ops vxe_ctrl_ops = {
	.s_ctrl = vxe_s_ctrl,
};

static int vxe_ctrls_init(struct vxe_ctx *ctx)
{
	static const struct {
		u32 id;
		s32 min, max, step, def;
	} std[] = {
		{ V4L2_CID_MPEG_VIDEO_BITRATE, 64000, 20000000, 1, 2000000 },
		{ V4L2_CID_MPEG_VIDEO_GOP_SIZE, 1, 600, 1, 30 },
		{ V4L2_CID_MPEG_VIDEO_FRAME_RC_ENABLE, 0, 1, 1, 1 },
		{ V4L2_CID_MPEG_VIDEO_H264_I_FRAME_QP, 1, 51, 1, 26 },
		{ V4L2_CID_MPEG_VIDEO_H264_P_FRAME_QP, 1, 51, 1, 28 },
		{ V4L2_CID_MPEG_VIDEO_H264_MIN_QP, 1, 51, 1, 20 },
		{ V4L2_CID_MPEG_VIDEO_H264_MAX_QP, 1, 51, 1, 48 },
		{ V4L2_CID_MPEG_VIDEO_B_FRAMES, 0, 0, 1, 0 },
		{ V4L2_CID_MPEG_VIDEO_FORCE_KEY_FRAME, 0, 0, 0, 0 },
		{ V4L2_CID_MIN_BUFFERS_FOR_OUTPUT, 1, 1, 1, 1 },
	};
	struct v4l2_ctrl_handler *h = &ctx->ctrls;
	unsigned int i;

	v4l2_ctrl_handler_init(h, ARRAY_SIZE(std) + 4);
	for (i = 0; i < ARRAY_SIZE(std); i++)
		v4l2_ctrl_new_std(h, &vxe_ctrl_ops, std[i].id, std[i].min, std[i].max, std[i].step,
				  std[i].def);
	v4l2_ctrl_new_std_menu(h, &vxe_ctrl_ops, V4L2_CID_MPEG_VIDEO_H264_PROFILE,
			       V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE,
			       ~BIT(V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE),
			       V4L2_MPEG_VIDEO_H264_PROFILE_CONSTRAINED_BASELINE);
	v4l2_ctrl_new_std_menu(h, &vxe_ctrl_ops, V4L2_CID_MPEG_VIDEO_H264_LEVEL,
			       V4L2_MPEG_VIDEO_H264_LEVEL_4_1, 0, V4L2_MPEG_VIDEO_H264_LEVEL_1_0);
	v4l2_ctrl_new_std_menu(h, &vxe_ctrl_ops, V4L2_CID_MPEG_VIDEO_HEADER_MODE,
			       V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME,
			       ~BIT(V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME),
			       V4L2_MPEG_VIDEO_HEADER_MODE_JOINED_WITH_1ST_FRAME);
	v4l2_ctrl_new_std_menu(h, &vxe_ctrl_ops, V4L2_CID_MPEG_VIDEO_BITRATE_MODE,
			       V4L2_MPEG_VIDEO_BITRATE_MODE_CBR,
			       ~BIT(V4L2_MPEG_VIDEO_BITRATE_MODE_CBR),
			       V4L2_MPEG_VIDEO_BITRATE_MODE_CBR);
	if (h->error)
		return h->error;
	return v4l2_ctrl_handler_setup(h);
}

static int vxe_open(struct file *file)
{
	struct vxe_dev *vxe = video_drvdata(file);
	struct vxe_ctx *ctx;
	int ret;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	ctx->vxe = vxe;
	spin_lock_init(&ctx->drain);
	ctx->tpf = (struct v4l2_fract){ 1, 30 };
	ctx->src = (struct v4l2_pix_format){
		.width = 1280, .height = 720, .pixelformat = V4L2_PIX_FMT_NV12,
		.colorspace = V4L2_COLORSPACE_REC709,
	};
	ctx->fmt = vxe_fill_src(&ctx->src);
	vxe_fill_dst(ctx, &ctx->dst);
	v4l2_fh_init(&ctx->fh, &vxe->vdev);
	ret = vxe_ctrls_init(ctx);
	if (ret)
		goto err;
	ctx->force_idr = false;
	ctx->fh.ctrl_handler = &ctx->ctrls;
	ctx->fh.m2m_ctx = v4l2_m2m_ctx_init(vxe->m2m, ctx, vxe_queue_init);
	if (IS_ERR(ctx->fh.m2m_ctx)) {
		ret = PTR_ERR(ctx->fh.m2m_ctx);
		goto err;
	}
	file->private_data = &ctx->fh;
	v4l2_fh_add(&ctx->fh);
	return 0;
err:
	v4l2_ctrl_handler_free(&ctx->ctrls);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
	return ret;
}

static int vxe_release(struct file *file)
{
	struct vxe_ctx *ctx = to_ctx(file);
	struct vxe_dev *vxe = ctx->vxe;

	mutex_lock(&vxe->lock);
	v4l2_m2m_ctx_release(ctx->fh.m2m_ctx);
	mutex_unlock(&vxe->lock);
	v4l2_ctrl_handler_free(&ctx->ctrls);
	v4l2_fh_del(&ctx->fh);
	v4l2_fh_exit(&ctx->fh);
	kfree(ctx);
	return 0;
}

/* the end-of-stream event is not to be seen without the last picture */
static __poll_t vxe_poll(struct file *file, poll_table *wait)
{
	struct vxe_ctx *ctx = container_of(file->private_data, struct vxe_ctx, fh);
	__poll_t ret = v4l2_m2m_fop_poll(file, wait);

	if ((ret & EPOLLPRI) && !(ret & EPOLLIN)) {
		/* let the job that sent it finish giving the picture back */
		spin_lock(&ctx->drain);
		spin_unlock(&ctx->drain);
		ret = v4l2_m2m_fop_poll(file, NULL);
	}
	return ret;
}

static const struct v4l2_file_operations vxe_fops = {
	.owner = THIS_MODULE,
	.open = vxe_open,
	.release = vxe_release,
	.poll = vxe_poll,
	.unlocked_ioctl = video_ioctl2,
	.mmap = v4l2_m2m_fop_mmap,
};

/* --- the platform device --------------------------------------------------- */

static int vxe_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct vxe_dev *vxe;
	unsigned int i;
	int ret;

	vxe = devm_kzalloc(dev, sizeof(*vxe), GFP_KERNEL);
	if (!vxe)
		return -ENOMEM;
	vxe->dev = dev;
	platform_set_drvdata(pdev, vxe);
	mutex_init(&vxe->lock);
	init_waitqueue_head(&vxe->wait);
	INIT_WORK(&vxe->work, vxe_work);

	vxe->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(vxe->regs))
		return PTR_ERR(vxe->regs);
	vxe->irq = platform_get_irq(pdev, 0);
	if (vxe->irq < 0)
		return vxe->irq;
	vxe->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(vxe->clk))
		return dev_err_probe(dev, PTR_ERR(vxe->clk), "no power state\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	dma_set_max_seg_size(dev, UINT_MAX);
	vxe->dir = dmam_alloc_coherent(dev, SZ_4K, &vxe->dir_dma, GFP_KERNEL);
	vxe->pt = dmam_alloc_coherent(dev, VXE_TABLES * SZ_4K, &vxe->pt_dma, GFP_KERNEL);
	if (!vxe->dir || !vxe->pt)
		return -ENOMEM;
	for (i = 0; i < VXE_TABLES; i++)
		vxe->dir[i] = (vxe->pt_dma + i * SZ_4K) | VXE_PTE_VALID;
	vxe->va = devm_gen_pool_create(dev, 12, NUMA_NO_NODE, VXE_NAME);
	if (IS_ERR(vxe->va))
		return PTR_ERR(vxe->va);
	ret = gen_pool_add(vxe->va, VA_POOL, VA_END - VA_POOL, NUMA_NO_NODE);
	if (ret)
		return ret;
	ret = devm_request_irq(dev, vxe->irq, vxe_irq, IRQF_NO_AUTOEN, VXE_NAME, vxe);
	if (ret)
		return ret;

	vxe->wq = alloc_ordered_workqueue(VXE_NAME, 0);
	if (!vxe->wq)
		return -ENOMEM;
	ret = vxe_mem_alloc(vxe, &vxe->ring, SZ_4K, VA_RING);
	ret = ret ?: vxe_mem_alloc(vxe, &vxe->cmd, SZ_4K, VA_CMD);
	ret = ret ?: vxe_mem_alloc(vxe, &vxe->writeback, SZ_4K, VA_WRITEBACK);
	ret = ret ?: vxe_mem_alloc(vxe, &vxe->header, SZ_4K, 0);
	if (ret)
		goto err_mem;

	ret = v4l2_device_register(dev, &vxe->v4l2);
	if (ret)
		goto err_mem;
	vxe->m2m = v4l2_m2m_init(&vxe_m2m_ops);
	if (IS_ERR(vxe->m2m)) {
		ret = PTR_ERR(vxe->m2m);
		goto err_v4l2;
	}
	strscpy(vxe->vdev.name, VXE_NAME, sizeof(vxe->vdev.name));
	vxe->vdev.fops = &vxe_fops;
	vxe->vdev.ioctl_ops = &vxe_ioctl_ops;
	vxe->vdev.release = video_device_release_empty;
	vxe->vdev.lock = &vxe->lock;
	vxe->vdev.v4l2_dev = &vxe->v4l2;
	vxe->vdev.vfl_dir = VFL_DIR_M2M;
	vxe->vdev.device_caps = V4L2_CAP_VIDEO_M2M | V4L2_CAP_STREAMING;
	video_set_drvdata(&vxe->vdev, vxe);
	ret = video_register_device(&vxe->vdev, VFL_TYPE_VIDEO, -1);
	if (ret)
		goto err_m2m;
	dev_info(dev, "H.264 encoder %s\n", video_device_node_name(&vxe->vdev));
	return 0;

err_m2m:
	v4l2_m2m_release(vxe->m2m);
err_v4l2:
	v4l2_device_unregister(&vxe->v4l2);
err_mem:
	vxe_mem_free(vxe, &vxe->header);
	vxe_mem_free(vxe, &vxe->writeback);
	vxe_mem_free(vxe, &vxe->cmd);
	vxe_mem_free(vxe, &vxe->ring);
	destroy_workqueue(vxe->wq);
	return ret;
}

static void vxe_remove(struct platform_device *pdev)
{
	struct vxe_dev *vxe = platform_get_drvdata(pdev);

	video_unregister_device(&vxe->vdev);
	v4l2_m2m_release(vxe->m2m);
	v4l2_device_unregister(&vxe->v4l2);
	destroy_workqueue(vxe->wq);
	vxe_power_down(vxe);
	release_firmware(vxe->fw);
	vxe_mem_free(vxe, &vxe->header);
	vxe_mem_free(vxe, &vxe->writeback);
	vxe_mem_free(vxe, &vxe->cmd);
	vxe_mem_free(vxe, &vxe->ring);
}

static const struct of_device_id vxe_of_match[] = {
	{ .compatible = "apple,s5l8955x-vxe380" },
	{ }
};
MODULE_DEVICE_TABLE(of, vxe_of_match);

static struct platform_driver vxe_driver = {
	.probe = vxe_probe,
	.remove = vxe_remove,
	.driver = {
		.name = VXE_NAME,
		.of_match_table = vxe_of_match,
	},
};
module_platform_driver(vxe_driver);

MODULE_DESCRIPTION("Apple A6X (S5L8955X) VXE380 H.264 encoder");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(VXE_FIRMWARE);
