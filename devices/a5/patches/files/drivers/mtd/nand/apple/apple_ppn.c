// SPDX-License-Identifier: GPL-2.0-only
/*
 * PPN NAND controller (FMI/FMC) on the Apple A5, PIO only.
 *
 * Written from the behavioural specification
 * devices/a5/docs/research/p105-nand-spec.md; no DMA, no sequencer.
 *
 * Credit: that the on-media format of this package is the same on the A5 as
 * on the iPhone 5, and the write path that first proved program and erase
 * possible on it, are the work of crystal-lized (iPhone 5, S5L8950X series,
 * 2026), who allows this work to build on theirs.
 */

#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/unaligned.h>

#include "apple_ppn.h"
#include "sftl.h"

#define FMI0_BASE		0x31200000
#define FMI1_BASE		0x31300000
#define FMI_WINDOW		0x100000

/* CDMA engine (cdma-version 3 on S5L8942X; shared with s5l-audio, mapped without claiming). */
#define CDMA_BASE		0x37000000
#define CDMA_WINDOW		0x2d000
#define CDMA_CLK_ON		0x00
#define CDMA_CLK_OFF		0x08
#define CDMA_CH(ch)		(0x1000u * (ch))
#define CDMA_CSR		0x00
#define CDMA_DCR		0x04
#define CDMA_DAR		0x08
#define CDMA_DBR		0x0c
#define CDMA_MAR		0x10
#define CDMA_CAR		0x14
#define CDMA_ERR		0x18
#define CDMA_CSR_RUN		BIT(0)
#define CDMA_CSR_ABORT		BIT(1)
#define CDMA_CSR_HALT_IE	BIT(3)
#define CDMA_CSR_STATE		(BIT(16) | BIT(17))
#define CDMA_CSR_RUNNING	BIT(16)
#define CDMA_CSR_ERROR		BIT(18)
#define CDMA_CSR_HALTED		BIT(19)
#define CDMA_CSR_CLEAR		(BIT(18) | BIT(19) | BIT(20))
#define CDMA_ATTR_CSR		0x02u
#define CDMA_ATTR_RX		0x02u
#define CDMA_CSR_START		((CDMA_ATTR_CSR << 24) | CDMA_CSR_CLEAR | \
				 CDMA_CSR_HALT_IE | CDMA_CSR_RUN)
#define CDMA_CMD_MEM		0x03u
#define CDMA_CMD_LAST		BIT(8)
#define CDMA_CMD_SIZE		32u
#define CDMA_CMD_BYTES		(4u * CDMA_CMD_SIZE)
#define FMI0_DMA_CH		5u
#define FMI0_DMA_REQ		0u
#define FMI1_DMA_CH		7u
#define FMI1_DMA_REQ		2u

/* FMI registers. */
#define F_CONFIG		0x00
#define F_CONTROL		0x04
#define F_STATUS		0x0c
#define F_INT_EN		0x10
#define F_DATA			0x14
#define F_DMA_STATUS		0x1c
#define F_PIO			0x34
#define F_ECC_INIT		0x80014

#define CONTROL_RX		3
#define CONTROL_TX		5
#define CONTROL_STOP		6
#define PIO_CONFIG_DATA		5
#define PIO_CONFIG_ID		0
#define DMA_READY_BITS		0x18
#define PIO_MAX_BURST		1024u
#define STATUS_DONE		BIT(1)
#define STATUS_POLL_DONE	BIT(8)
#define FMI_ALL_EVENTS		0x10f
#define FMC_ALL_EVENTS		0x31ffff

/* FMC registers. */
#define FMC_OFF			0x40000
#define C_ON			(FMC_OFF + 0x00)
#define C_IF_CTRL		(FMC_OFF + 0x08)
#define C_CE_CTRL		(FMC_OFF + 0x0c)
#define C_RW_CTRL		(FMC_OFF + 0x10)
#define C_CMD			(FMC_OFF + 0x14)
#define C_ADDR0			(FMC_OFF + 0x18)
#define C_ADDR1			(FMC_OFF + 0x1c)
#define C_ADDRNUM		(FMC_OFF + 0x20)
#define C_DATANUM		(FMC_OFF + 0x24)
#define C_INT_MASK		(FMC_OFF + 0x40)
#define C_STATUS		(FMC_OFF + 0x44)
#define C_NAND_STATUS		(FMC_OFF + 0x48)
#define C_STATUS_MASK		(FMC_OFF + 0x4c)

#define RW_CMD1			0x01
#define RW_CMD2			0x02
#define RW_ADDR			0x08
#define RW_POLL			0x50
#define ST_MATCH		0x20

#define ON_SDR			1
#define IF_CTRL_TIMING		0x23210
#define IF_CTRL_LOW_POWER	0xffff
#define IF_CTRL_POLL_CLEAR	0x100000

/* NAND opcodes. */
#define OP_RESET		0xff
#define OP_READ_ID		0x90
#define OP_GET_FEAT		0xee
#define OP_SET_FEAT		0xef
#define OP_FEAT_CONFIRM		0xe7
#define OP_PARAM		0x92
#define OP_PARAM_CONFIRM	0x97
#define OP_READ			0x0a
#define OP_READ_CONFIRM		0x37
#define OP_DATA_OUT		0x7a
#define OP_END			0x77
#define OP_PROGRAM		0x8a
#define OP_PROG_CONFIRM		0x17
#define OP_ERASE		0x6a
#define OP_ERASE_CONFIRM	0xd7
#define OP_STATUS_WAIT		0x79
#define OP_RAW_STATUS		0x7d77

#define ST_READY		0x40
#define ST_GENERAL_ERR		0x10
#define ST_FAIL			0x01

#define FEAT_FIRMWARE		0x9080
#define FEAT_BAD_BLOCK		0x84
#define FEAT_POWER_STATE	0x0180
#define POWER_STATE_ASYNC	2

#define NBUS			2
#define BUS_CE			0		/* the one populated CE on each bus */
#define ROW_ADDR_BYTES		4		/* program and erase, PPN 1.5 and later */
/*
 * Read address = u16 byte count, u16 column, row.  The row is 4 bytes from
 * PPN 1.5.0; before, it is as wide as page, block, CAU and bits-per-cell
 * bits together, rounded up to bytes (iBEC 12H321 0x9ff084ae-0x9ff084fe).
 */
#define PPN_VERSION_1_5		0x010500
#define RAW_UNIT_BYTES		4112u		/* 4096 data + 16 metadata */
#define RAW_PAGE_MAX_BYTES	(SFTL_LBAS_PER_PAGE * RAW_UNIT_BYTES)
#define UNIT_SECTOR_BYTES	1028u
#define UNIT_SECTORS		4u
#define RAW_UNIT_DATA1		1024u
#define RAW_UNIT_META		16u
#define RAW_UNIT_DATA2		3072u

#define WAIT_PHASE_US		100000
#define WAIT_STATUS_US		2000000
#define WAIT_ERASE_US		2000000
#define WAIT_RESET_MS		50

static bool hold_probe;
module_param(hold_probe, bool, 0644);
MODULE_PARM_DESC(hold_probe, "Defer probing the hardware until cleared and bound");

static bool allow_write;
module_param(allow_write, bool, 0444);
MODULE_PARM_DESC(allow_write, "Permit program and erase operations");

static bool use_dma;
module_param_named(dma, use_dma, bool, 0644);
MODULE_PARM_DESC(dma, "Read page data by CDMA instead of PIO (default 0; auto-verifies first 64 pages/bus)");

static unsigned int dma_verify = 64;
module_param(dma_verify, uint, 0444);
MODULE_PARM_DESC(dma_verify, "CDMA pages per bus cross-checked against PIO");

static unsigned long dma_verified;
static unsigned long dma_fallbacks;
module_param(dma_verified, ulong, 0444);
module_param(dma_fallbacks, ulong, 0444);

#if defined(CONFIG_APPLE_PPN_FAULT_INJECT) && !defined(SFTL_NO_WRITE)
#define PPN_INJECT	1
/*
 * Test only (CONFIG_APPLE_PPN_FAULT_INJECT): make the media look as if a
 * program or an erase failed.  Release kernels leave this out.
 */
static int inject_program = -1;
module_param(inject_program, int, 0644);
MODULE_PARM_DESC(inject_program, "Test only: the Nth page program from now fails (-1 off)");
static int inject_mode = 1;
module_param(inject_mode, int, 0644);
MODULE_PARM_DESC(inject_mode, "Test only: 1 = the failing page is not programmed, 2 = programmed then reported failed");
static int inject_erase = -1;
module_param(inject_erase, int, 0644);
MODULE_PARM_DESC(inject_erase, "Test only: the Nth block erase from now fails (-1 off)");

static bool inject_erase_now(void)
{
	return inject_erase >= 0 && inject_erase-- == 0;
}

/* 0: no failure; 1: fail without programming; 2: program, then report a failure. */
static int inject_program_now(void)
{
	if (inject_program < 0 || inject_program-- != 0)
		return 0;
	return inject_mode == 2 ? 2 : 1;
}
#else
#define PPN_INJECT	0

static inline bool inject_erase_now(void)
{
	return false;
}

static inline int inject_program_now(void)
{
	return 0;
}
#endif

struct ppn_bus {
	void __iomem *fmi;
	u32 if_ctrl;			/* what a software reset writes back */
	u32 fifo;			/* physical address of F_DATA */
	u32 dma_ch;
	u32 dma_req;
	__le32 *cmds;			/* coherent CDMA command list */
	dma_addr_t cmds_bus;
	u8 *dma_buf;			/* RAW_PAGE_MAX_BYTES bounce buffer for CDMA */
	u8 *vdata;			/* PIO verify data buffer */
	u8 *vmeta;			/* PIO verify meta buffer */
	unsigned int verify_left;
};

struct apple_ppn {
	struct device *dev;
	struct ppn_bus bus[NBUS];
	void __iomem *cdma;		/* shared CDMA block, mapped without claiming */
	bool dma_off;			/* latched true if any CDMA error/mismatch occurs */
	struct mutex lock;
	bool gone;
	struct apple_ppn_geo geo;	/* from the device parameters at bring-up */
};

/*
 * The row layout follows the package's device parameters.  Program and erase
 * are for supported packages only: the reference one (040472P_HYNIX_B_,
 * 1064 x 256) and 030800P (2088 x 128); any other probes read-only, and the
 * FTL mounts only a package it has a profile for.
 */
#define BBT_MAX_BYTES		512u

static struct apple_ppn *ppn_singleton;
static DEFINE_MUTEX(ppn_global_lock);

static inline u32 rd(const struct ppn_bus *b, unsigned long reg)
{
	return readl(b->fmi + reg);
}

static inline void wr(const struct ppn_bus *b, unsigned long reg, u32 v)
{
	writel(v, b->fmi + reg);
}

static int wait_phase(const struct ppn_bus *b, u32 bits)
{
	u32 v;
	int ret;

	ret = readl_poll_timeout(b->fmi + C_STATUS, v,
				 (v & bits) == bits, 1, WAIT_PHASE_US);
	if (ret)
		return ret;
	wr(b, C_STATUS, bits);
	return 0;
}

static void clear_events(const struct ppn_bus *b)
{
	wr(b, C_INT_MASK, 0);
	wr(b, F_INT_EN, 0);
	wr(b, C_STATUS, FMC_ALL_EVENTS);
	wr(b, F_STATUS, FMI_ALL_EVENTS);
}

/* Software reset of a bus: no NAND reset. */
static void bus_soft_reset(const struct ppn_bus *b)
{
	wr(b, F_CONTROL, CONTROL_STOP);
	wr(b, C_ON, ON_SDR);
	wr(b, C_IF_CTRL, b->if_ctrl);
}

static void ce_select(const struct ppn_bus *b)
{
	wr(b, C_CE_CTRL, BIT(BUS_CE));
}

static void ce_deselect(const struct ppn_bus *b)
{
	wr(b, C_CE_CTRL, 0);
}

static int cmd_only(const struct ppn_bus *b, u32 op)
{
	wr(b, C_CMD, op);
	wr(b, C_RW_CTRL, RW_CMD1);
	return wait_phase(b, RW_CMD1);
}

static void set_addr(const struct ppn_bus *b, u32 addr, unsigned int nbytes)
{
	wr(b, C_ADDR0, addr);
	wr(b, C_ADDRNUM, (nbytes + 7) & 7);
}

static int cmd_addr_cmd(const struct ppn_bus *b, u32 op1, u32 op2, u32 addr,
			unsigned int nbytes)
{
	wr(b, C_CMD, op1 | op2 << 8);
	set_addr(b, addr, nbytes);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_CMD2 | RW_ADDR);
	return wait_phase(b, RW_CMD1 | RW_CMD2 | RW_ADDR);
}

static int cmd_addr(const struct ppn_bus *b, u32 op, u32 addr, unsigned int nbytes)
{
	wr(b, C_CMD, op);
	set_addr(b, addr, nbytes);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_ADDR);
	return wait_phase(b, RW_CMD1 | RW_ADDR);
}

/* Read command with the full address: byte count, byte column, row. */
static int cmd_read_full(const struct ppn_bus *b, u32 row, unsigned int units,
			 unsigned int full_addr_bytes)
{
	wr(b, C_CMD, OP_READ | OP_READ_CONFIRM << 8);
	wr(b, C_ADDR0, units * RAW_UNIT_BYTES);
	wr(b, C_ADDR1, row);
	wr(b, C_ADDRNUM, (full_addr_bytes + 7) & 7);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_CMD2 | RW_ADDR);
	return wait_phase(b, RW_CMD1 | RW_CMD2 | RW_ADDR);
}

/*
 * Arm a status poll on the bus.  Separated from waiting for it so the program
 * path can have one poll running per bus.
 */
static void poll_start(const struct ppn_bus *b)
{
	clear_events(b);
	wr(b, C_IF_CTRL, b->if_ctrl & ~IF_CTRL_POLL_CLEAR);
	wr(b, C_STATUS_MASK, 0x4040);
	wr(b, C_DATANUM, 0);
	wr(b, C_INT_MASK, ST_MATCH);
	wr(b, C_RW_CTRL, RW_POLL);
}

static bool poll_ready(const struct ppn_bus *b)
{
	return rd(b, F_STATUS) & STATUS_POLL_DONE;
}

static u8 poll_finish(const struct ppn_bus *b)
{
	u8 status = (u8)rd(b, C_NAND_STATUS);

	wr(b, F_STATUS, STATUS_POLL_DONE);
	wr(b, C_RW_CTRL, 0);
	wr(b, C_IF_CTRL, b->if_ctrl);
	return status;
}

static void poll_abort(const struct ppn_bus *b)
{
	wr(b, C_RW_CTRL, 0);
	wr(b, C_IF_CTRL, b->if_ctrl);
}

static int poll_wait(const struct ppn_bus *b, unsigned int timeout_us, u8 *status)
{
	ktime_t end = ktime_add_us(ktime_get(), timeout_us);

	poll_start(b);
	while (!poll_ready(b)) {
		if (ktime_after(ktime_get(), end)) {
			poll_abort(b);
			return -ETIMEDOUT;
		}
		cpu_relax();
	}
	*status = poll_finish(b);
	return 0;
}

/* Operation status: 0x77 0x7d, then poll. */
static int op_status(const struct ppn_bus *b, u8 *status)
{
	int ret;

	wr(b, C_CMD, OP_RAW_STATUS);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_CMD2);
	ret = wait_phase(b, RW_CMD1 | RW_CMD2);
	if (ret)
		return ret;
	return poll_wait(b, WAIT_STATUS_US, status);
}

static int wait_fifo(const struct ppn_bus *b)
{
	u32 v;

	return readl_poll_timeout(b->fmi + F_DMA_STATUS, v, v & DMA_READY_BITS,
				  1, WAIT_PHASE_US);
}

/* One PIO burst, n bytes (multiple of 4, at most PIO_MAX_BURST). */
static int rx_burst(const struct ppn_bus *b, u8 *buf, unsigned int n)
{
	int ret;

	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, ((n << 8) & 0x7fc00) | 1);
	wr(b, F_CONTROL, CONTROL_RX);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(b->fmi + F_DATA, buf, n / 4);
	return 0;
}

static int wait_tx_done(const struct ppn_bus *b)
{
	u32 v;
	int ret;

	ret = readl_poll_timeout(b->fmi + F_STATUS, v, v & STATUS_DONE, 1, WAIT_PHASE_US);
	if (!ret)
		wr(b, F_STATUS, STATUS_DONE);
	return ret;
}

static int tx_burst(const struct ppn_bus *b, const u8 *buf, unsigned int n)
{
	int ret;

	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, ((n << 8) & 0x7fc00) | 1);
	wr(b, F_CONTROL, CONTROL_TX);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(b->fmi + F_DATA, buf, n / 4);
	return wait_tx_done(b);
}

/*
 * One 4112-byte unit, one start, four sectors of 1028 bytes.  The stream is
 * 1024 data, 16 metadata, 3072 data, so the metadata straddles sectors 0 and 1.
 */
static int rx_unit(const struct ppn_bus *b, u8 *data, u8 *meta)
{
	void __iomem *fifo = b->fmi + F_DATA;
	int ret;

	clear_events(b);
	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, (UNIT_SECTOR_BYTES << 8) | UNIT_SECTORS);
	wr(b, F_CONTROL, CONTROL_RX);

	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, data, 256);
	ioread32_rep(fifo, meta, 1);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, meta + 4, 3);
	ioread32_rep(fifo, data + 1024, 254);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, data + 2040, 257);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	ioread32_rep(fifo, data + 3068, 257);
	return 0;
}

#ifndef SFTL_NO_WRITE
/*
 * Transmit one 4112-byte unit the way a unit is received: one start, four
 * sectors of 1028 bytes, the 16 metadata bytes 1024 bytes into the stream.
 * The end of the unit is the done bit, as on the set-feature transmit.
 */
static int tx_unit(const struct ppn_bus *b, const u8 *data, const u8 *meta)
{
	void __iomem *fifo = b->fmi + F_DATA;
	int ret;

	clear_events(b);
	wr(b, F_CONFIG, PIO_CONFIG_DATA);
	wr(b, F_PIO, (UNIT_SECTOR_BYTES << 8) | UNIT_SECTORS);
	wr(b, F_CONTROL, CONTROL_TX);

	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, data, 256);
	iowrite32_rep(fifo, meta, 1);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, meta + 4, 3);
	iowrite32_rep(fifo, data + 1024, 254);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, data + 2040, 257);
	ret = wait_fifo(b);
	if (ret)
		return ret;
	iowrite32_rep(fifo, data + 3068, 257);
	return wait_tx_done(b);
}

static unsigned int tx_shape;
module_param(tx_shape, uint, 0644);
MODULE_PARM_DESC(tx_shape, "Page transmit: 0 = one start per 4112-byte unit, 1 = bursts of up to 1024 bytes");

/* The burst form: one start per piece of at most 1024 bytes. */
static int tx_unit_bursts(const struct ppn_bus *b, const u8 *data, const u8 *meta)
{
	unsigned int off;
	int ret;

	ret = tx_burst(b, data, RAW_UNIT_DATA1);
	if (ret)
		return ret;
	ret = tx_burst(b, meta, RAW_UNIT_META);
	for (off = 0; !ret && off < RAW_UNIT_DATA2; off += PIO_MAX_BURST)
		ret = tx_burst(b, data + RAW_UNIT_DATA1 + off,
			       min(RAW_UNIT_DATA2 - off, PIO_MAX_BURST));
	return ret;
}

static int tx_page(const struct ppn_bus *b, const u8 *data, const u8 *meta)
{
	unsigned int u;
	int ret = 0;

	for (u = 0; !ret && u < SFTL_LBAS_PER_PAGE; u++) {
		const u8 *d = data + u * SFTL_LBA_SIZE, *m = meta + u * SFTL_META_LBA;

		ret = tx_shape ? tx_unit_bursts(b, d, m) : tx_unit(b, d, m);
	}
	return ret;
}
#endif

/*
 * The row as iBEC builds it: page, then block, then CAU, then the SLC bit,
 * each field as wide as the device parameters say.  On the reference package
 * (8 + 11 + 4 bits) this is page | block << 8 | cau << 19 | slc << 23.
 */
static u32 make_row(const struct apple_ppn *p, unsigned int cau, unsigned int block,
		    unsigned int page, bool slc)
{
	const struct apple_ppn_geo *g = &p->geo;
	unsigned int cau_shift = g->page_bits + g->block_bits;

	return page | block << g->page_bits | cau << cau_shift |
	       (slc ? BIT(cau_shift + g->cau_bits) : 0);
}

static int nand_reset(const struct ppn_bus *b)
{
	int ret;

	ce_select(b);
	udelay(10);
	ret = cmd_only(b, OP_RESET);
	ce_deselect(b);
	return ret;
}

static int read_id(const struct ppn_bus *b, u8 *id)
{
	u32 words[2], v;
	int ret;

	ce_select(b);
	clear_events(b);
	wr(b, C_CMD, OP_READ_ID);
	set_addr(b, 0, 1);
	wr(b, C_RW_CTRL, RW_CMD1 | RW_ADDR);
	ret = wait_phase(b, RW_CMD1 | RW_ADDR);
	if (ret)
		goto out;
	wr(b, F_CONFIG, PIO_CONFIG_ID);
	wr(b, F_PIO, (8 << 8) | 1);
	wr(b, F_CONTROL, CONTROL_RX);
	ret = readl_poll_timeout(b->fmi + F_STATUS, v, v & STATUS_DONE, 1, WAIT_PHASE_US);
	if (ret)
		goto out;
	words[0] = rd(b, F_DATA);
	words[1] = rd(b, F_DATA);
	memcpy(id, words, 8);
out:
	ce_deselect(b);
	bus_soft_reset(b);
	return ret;
}

/*
 * Get feature: data in bursts of up to 1024 bytes; a tail shorter than a word
 * goes as one last 4-byte burst.
 */
static int get_feature(const struct ppn_bus *b, u32 feature, u8 *buf, unsigned int n)
{
	unsigned int done = 0;
	u8 st;
	int ret;

	ce_select(b);
	clear_events(b);
	ret = cmd_addr_cmd(b, OP_GET_FEAT, OP_FEAT_CONFIRM, feature, 2);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret && st != ST_READY)
		ret = -EIO;
	if (!ret)
		ret = cmd_only(b, OP_DATA_OUT);
	while (!ret && done < n) {
		unsigned int left = n - done;

		if (left >= 4) {
			unsigned int chunk = min(left, PIO_MAX_BURST) & ~3u;

			ret = rx_burst(b, buf + done, chunk);
			done += chunk;
		} else {
			u8 tail[4];

			ret = rx_burst(b, tail, 4);
			memcpy(buf + done, tail, left);
			done = n;
		}
	}
	wr(b, F_CONTROL, CONTROL_STOP);
	if (!ret)
		ret = cmd_only(b, OP_END);
	ce_deselect(b);
	return ret;
}

/* Set feature: one 4-byte word out. */
static int set_feature(const struct ppn_bus *b, u32 feature, u32 value)
{
	__le32 v = cpu_to_le32(value);
	u8 st;
	int ret;

	ce_select(b);
	wr(b, F_CONTROL, CONTROL_STOP);
	ret = cmd_addr(b, OP_SET_FEAT, feature, 2);
	if (!ret) {
		clear_events(b);
		ret = tx_burst(b, (const u8 *)&v, 4);
	}
	if (!ret)
		ret = cmd_only(b, OP_FEAT_CONFIRM);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret && st != ST_READY)
		ret = -EIO;
	if (!ret)
		ret = cmd_only(b, OP_END);
	wr(b, F_CONTROL, CONTROL_STOP);
	ce_deselect(b);
	bus_soft_reset(b);
	return ret;
}

static int read_params(const struct ppn_bus *b, u8 *buf)
{
	u8 st;
	int ret;

	ce_select(b);
	clear_events(b);
	ret = cmd_addr_cmd(b, OP_PARAM, OP_PARAM_CONFIRM, 0, 1);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret && st != ST_READY)
		ret = -EIO;
	if (!ret)
		ret = cmd_only(b, OP_DATA_OUT);
	if (!ret)
		ret = rx_burst(b, buf, 512);
	if (!ret)
		ret = cmd_only(b, OP_END);
	ce_deselect(b);
	return ret;
}

static int check_params(struct apple_ppn *p, const u8 *buf)
{
	struct apple_ppn_geo *g = &p->geo;
	u32 caus = get_unaligned_le32(buf + 0x10);
	u32 raw_page = get_unaligned_le32(buf + 0x34);

	/*
	 * Raw page: 16448 bytes (16 KiB of data) on the iPad mini's packages,
	 * 8224 (8 KiB) on the iPad 2's 010900P and 020076P.  CAUs per package:
	 * 2, or 4 on some 020076P (a 16 GB iPad2,1's 020076P has 2).
	 */
	if (memcmp(buf, "PPN Device Info", 15) || (caus != 2 && caus != 4) ||
	    (raw_page != 4 * RAW_UNIT_BYTES && raw_page != 2 * RAW_UNIT_BYTES)) {
		dev_err(p->dev, "unexpected device parameters: %*ph\n", 64, buf);
		return -ENODEV;
	}
	g->caus = caus;
	g->units = raw_page / RAW_UNIT_BYTES;
	g->blocks = get_unaligned_le32(buf + 0x18);
	g->mlc_pages = get_unaligned_le32(buf + 0x20);
	g->slc_pages = get_unaligned_le32(buf + 0x24);
	g->cau_bits = get_unaligned_le32(buf + 0x14);
	g->block_bits = get_unaligned_le32(buf + 0x1c);
	g->page_bits = get_unaligned_le32(buf + 0x28);
	if (g->version >= PPN_VERSION_1_5)
		g->full_addr_bytes = 8;
	else
		g->full_addr_bytes = 4 + DIV_ROUND_UP(g->page_bits + g->block_bits + g->cau_bits +
						      get_unaligned_le32(buf + 0x2c), 8);
	/* sane field widths: the row, SLC bit included, fits in 32 bits */
	if (!g->blocks || !g->mlc_pages || !g->slc_pages ||
	    g->blocks > BIT(g->block_bits) || g->mlc_pages > BIT(g->page_bits) ||
	    g->caus > BIT(g->cau_bits) ||
	    g->page_bits + g->block_bits + g->cau_bits >= 32 ||
	    DIV_ROUND_UP(g->blocks, 8) > BBT_MAX_BYTES) {
		dev_err(p->dev, "device parameters out of range: %*ph\n", 64, buf);
		return -ENODEV;
	}
	/*
	 * Literal values: SFTL_BLOCKS and friends read sftl_geo, which apple_ftl
	 * fills only when it mounts, after this probe (#69).
	 */
	g->reference = g->blocks == 1064 && g->mlc_pages == 256 &&
		       g->slc_pages == 128 && g->page_bits == 8 &&
		       g->block_bits == 11 && g->cau_bits == 4;
	if (!g->reference)
		dev_info(p->dev, "package geometry %u CAUs x %u blocks x %u pages (SLC %u) of %u KiB, row bits page %u block %u cau %u, PPN %06x, read address %u bytes: not the reference package\n",
			 g->caus, g->blocks, g->mlc_pages, g->slc_pages, g->units * 4,
			 g->page_bits, g->block_bits, g->cau_bits, g->version,
			 g->full_addr_bytes);
	return 0;
}

/*
 * Full bring-up of both buses, used at probe and to recover from a general
 * error.  The order is the one that works on this package; only the populated
 * chip enable of each bus is touched.
 */
static int ppn_bringup(struct apple_ppn *p)
{
	u8 *buf;
	u8 fw[16], id[8];
	int fw_len;
	unsigned int bbt_bytes;
	unsigned int n, c;
	int ret;

	buf = kmalloc(512, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	for (n = 0; n < NBUS; n++) {
		struct ppn_bus *b = &p->bus[n];

		b->if_ctrl = 0;
		bus_soft_reset(b);
		wr(b, F_ECC_INIT, 0);
	}

	for (n = 0; n < NBUS; n++) {
		struct ppn_bus *b = &p->bus[n];

		ret = nand_reset(b);
		if (ret) {
			dev_err(p->dev, "bus %u: reset command timed out\n", n);
			goto out;
		}
		msleep(WAIT_RESET_MS);
		b->if_ctrl = IF_CTRL_LOW_POWER;
		wr(b, C_IF_CTRL, b->if_ctrl);

		ret = read_id(b, id);
		/*
		 * PPN version, bytes 3-5: 1.5.5 on the iPad mini's packages, 1.0.3
		 * on the iPad 2's 010900P, 1.0.6 on its 020076P.
		 */
		if (ret || memcmp(id, "PPN", 3) || id[3] != 1 ||
		    !((id[4] == 5 && id[5] == 5) || (id[4] == 0 && (id[5] == 3 || id[5] == 6)))) {
			dev_err(p->dev, "bus %u: id %*ph (ret %d)\n", n, 8, id, ret);
			ret = ret ? ret : -ENODEV;
			goto out;
		}
		p->geo.version = id[3] << 16 | id[4] << 8 | id[5];
	}

	ret = read_params(&p->bus[0], buf);
	if (!ret)
		ret = check_params(p, buf);
	if (ret)
		goto out;

	for (n = 0; n < NBUS; n++) {
		ret = set_feature(&p->bus[n], FEAT_POWER_STATE, POWER_STATE_ASYNC);
		if (ret) {
			dev_err(p->dev, "bus %u: power state: %d\n", n, ret);
			goto out;
		}
	}

	for (n = 0; n < NBUS; n++) {
		p->bus[n].if_ctrl = IF_CTRL_TIMING;
		wr(&p->bus[n], C_IF_CTRL, IF_CTRL_TIMING);
	}

	ret = get_feature(&p->bus[0], FEAT_FIRMWARE, fw, sizeof(fw));
	if (ret)
		goto out;
	memcpy(p->geo.firmware, fw, 16);
	p->geo.firmware[16] = 0;
	/* the name is NUL-padded to 16 bytes, or fills them */
	fw_len = strnlen(p->geo.firmware, 16);
	if (memcmp(fw, "040472P_HYNIX_B_", 16))
		p->geo.reference = false;
	/*
	 * Writable: the reference package, or a package whose FTL layout has
	 * been read off its own media and checked offline (030800P, 2088 x 128:
	 * spec dump 2026-11-21, nand-offline read/write/fault/LwVM tests).
	 */
	p->geo.supported = p->geo.reference ||
		(!memcmp(fw, "030800P\0\0\0\0\0\0\0\0\0", 16) && p->geo.blocks == 2088 &&
		 p->geo.mlc_pages == 128 && p->geo.slc_pages == 64 && p->geo.page_bits == 7 &&
		 p->geo.block_bits == 12 && p->geo.cau_bits == 1);
	if (!p->geo.supported && allow_write) {
		dev_err(p->dev, "package %*pE is not a supported one: refusing allow_write\n",
			fw_len, fw);
		ret = -ENODEV;
		goto out;
	}
	if (!p->geo.supported)
		dev_warn(p->dev, "package firmware %*pE: unsupported, read-only\n",
			 fw_len, fw);
	else if (!p->geo.reference)
		dev_info(p->dev, "package firmware %*pE: supported (not the reference package)\n",
			 fw_len, fw);

	/* The bad-block tables are not used, but are always read here. */
	bbt_bytes = DIV_ROUND_UP(p->geo.blocks, 8);
	for (n = 0; n < NBUS; n++) {
		for (c = 0; c < p->geo.caus; c++) {
			ret = get_feature(&p->bus[n], FEAT_BAD_BLOCK | c << 8, buf, bbt_bytes);
			if (ret) {
				dev_err(p->dev, "bus %u cau %u: bad-block table: %d\n", n, c, ret);
				goto out;
			}
		}
	}
out:
	kfree(buf);
	return ret;
}

/*
 * An 8 KiB page crosses the bus as 1024 data, 16 metadata, 7168 data and 16
 * spare bytes, not as two of the 16 KiB packages' 4 KiB units (010900P: the
 * FTL's logical page numbers sit in that metadata; the spare bytes are not
 * data and are not decoded).  rx_unit() has stored data bytes 5120-5135 at
 * meta + 16 and the spare bytes in the last 16 bytes of data: put the data in
 * order, and return the spare bytes at meta + 16.
 */
static void page_8k_order(u8 *data, u8 *meta)
{
	u8 spare[SFTL_META_LBA];

	memcpy(spare, data + SFTL_LBA_SIZE * 2 - SFTL_META_LBA, SFTL_META_LBA);
	memmove(data + 5136, data + 5120, SFTL_LBA_SIZE * 2 - 5136);
	memcpy(data + 5120, meta + SFTL_META_LBA, SFTL_META_LBA);
	memcpy(meta + SFTL_META_LBA, spare, SFTL_META_LBA);
}

static void cdma_clock(const struct apple_ppn *p, u32 ch, bool on)
{
	writel(BIT(ch % 32), p->cdma + (on ? CDMA_CLK_ON : CDMA_CLK_OFF) + 4 * (ch / 32));
}

static int cdma_cancel(const struct apple_ppn *p, u32 ch_num)
{
	void __iomem *ch = p->cdma + CDMA_CH(ch_num);
	u32 v;
	int ret = 0;

	cdma_clock(p, ch_num, true);
	if ((readl(ch + CDMA_CSR) & CDMA_CSR_STATE) == CDMA_CSR_RUNNING) {
		writel(CDMA_CSR_ABORT, ch + CDMA_CSR);
		ret = readl_poll_timeout(ch + CDMA_CSR, v,
					 (v & CDMA_CSR_STATE) != CDMA_CSR_RUNNING, 0, 10000);
		if (ret)
			dev_err(p->dev, "CDMA ch %u did not stop: CSR %08x\n", ch_num, v);
	}
	cdma_clock(p, ch_num, false);
	return ret;
}

static int cdma_run(struct apple_ppn *p, const struct ppn_bus *b,
		    u32 dst_bus, u32 len, u32 fmi_cfg, u32 fmi_pio, u32 burst_bits)
{
	void __iomem *ch = p->cdma + CDMA_CH(b->dma_ch);
	u32 dcr = (b->dma_req << 16) | burst_bits | 0x08u; /* 4-byte word, dev->mem */
	u32 csr = 0, v;
	int ret;

	memset(b->cmds, 0, CDMA_CMD_BYTES);
	b->cmds[0] = cpu_to_le32((u32)b->cmds_bus + CDMA_CMD_SIZE);
	b->cmds[1] = cpu_to_le32((CDMA_ATTR_RX << 24) | CDMA_CMD_LAST | CDMA_CMD_MEM);
	b->cmds[2] = cpu_to_le32(dst_bus);
	b->cmds[3] = cpu_to_le32(len);
	b->cmds[8] = cpu_to_le32((u32)b->cmds_bus + 2 * CDMA_CMD_SIZE);
	b->cmds[9] = 0;

	cdma_clock(p, b->dma_ch, true);
	writel(CDMA_CSR_CLEAR, ch + CDMA_CSR);
	writel(CDMA_CSR_ABORT, ch + CDMA_CSR);
	writel(dcr, ch + CDMA_DCR);
	if ((readl(ch + CDMA_DCR) & 0x003f00feu) != dcr) {
		dev_err(p->dev, "CDMA ch %u DCR locked (%08x != %08x)\n",
			b->dma_ch, readl(ch + CDMA_DCR), dcr);
		cdma_clock(p, b->dma_ch, false);
		return -EBUSY;
	}
	writel(b->fifo & 0x00ffffffu, ch + CDMA_DAR);
	writel(len, ch + CDMA_DBR);
	dma_wmb();
	writel((u32)b->cmds_bus, ch + CDMA_CAR);
	writel(CDMA_CSR_START, ch + CDMA_CSR);

	wr(b, F_STATUS, STATUS_DONE);
	wr(b, F_CONFIG, fmi_cfg);
	wr(b, F_PIO, fmi_pio);
	wr(b, F_CONTROL, CONTROL_RX);

	ret = readl_poll_timeout(b->fmi + F_STATUS, v, v & STATUS_DONE, 0, WAIT_PHASE_US);
	if (!ret) {
		wr(b, F_STATUS, STATUS_DONE);
		ret = readl_poll_timeout(ch + CDMA_CSR, csr,
					 csr & (CDMA_CSR_ERROR | CDMA_CSR_HALTED),
					 0, WAIT_STATUS_US);
	}
	if (!ret && ((csr & CDMA_CSR_ERROR) || readl(ch + CDMA_DBR)))
		ret = -EIO;
	if (ret) {
		dev_err(p->dev,
			"CDMA ch %u len %u failed (%d): CSR=%08x DCR=%08x DBR=%08x MAR=%08x CAR=%08x ERR=%08x FMI_ST=%08x FIFO=%08x\n",
			b->dma_ch, len, ret, readl(ch + CDMA_CSR), readl(ch + CDMA_DCR),
			readl(ch + CDMA_DBR), readl(ch + CDMA_MAR), readl(ch + CDMA_CAR),
			readl(ch + CDMA_ERR), rd(b, F_STATUS), rd(b, F_DMA_STATUS));
		cdma_cancel(p, b->dma_ch);
		return -EAGAIN;
	}
	writel(CDMA_CSR_HALTED, ch + CDMA_CSR);
	cdma_clock(p, b->dma_ch, false);
	return 0;
}

static int cdma_read_page(struct apple_ppn *p, const struct ppn_bus *b, u8 *data, u8 *meta)
{
	unsigned int body_bytes = p->geo.units * SFTL_LBA_SIZE;
	unsigned int tail_bytes = p->geo.units * SFTL_META_LBA;
	unsigned int raw_bytes = body_bytes + tail_bytes;
	dma_addr_t addr;
	unsigned int u;
	int ret;

	addr = dma_map_single(p->dev, b->dma_buf, raw_bytes, DMA_FROM_DEVICE);
	if (dma_mapping_error(p->dev, addr))
		return -EAGAIN;

	/* Run 1: body_bytes/1024 x 1024-byte sectors (32-word bursts, burst_bits=0x50, F_CONFIG=5). */
	ret = cdma_run(p, b, (u32)addr, body_bytes, PIO_CONFIG_DATA,
		       (1024u << 8) | (body_bytes / 1024u), 0x50u);
	/* Run 2: tail_bytes tail (1-word bursts, burst_bits=0x00, F_CONFIG=0). */
	if (!ret)
		ret = cdma_run(p, b, (u32)addr + body_bytes, tail_bytes,
			       PIO_CONFIG_ID, (tail_bytes << 8) | 1u, 0x00u);

	dma_unmap_single(p->dev, addr, raw_bytes, DMA_FROM_DEVICE);
	if (ret)
		return ret;

	for (u = 0; u < p->geo.units; u++) {
		const u8 *src = b->dma_buf + u * (RAW_UNIT_DATA1 + RAW_UNIT_META + RAW_UNIT_DATA2);

		memcpy(data + u * SFTL_LBA_SIZE, src, RAW_UNIT_DATA1);
		memcpy(meta + u * SFTL_META_LBA, src + RAW_UNIT_DATA1, RAW_UNIT_META);
		memcpy(data + u * SFTL_LBA_SIZE + RAW_UNIT_DATA1,
		       src + RAW_UNIT_DATA1 + RAW_UNIT_META, RAW_UNIT_DATA2);
	}
	return 0;
}

static int read_page_pio(struct apple_ppn *p, unsigned int bank, unsigned int block,
			 unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	const struct ppn_bus *b = &p->bus[bank & 1];
	u8 st;
	int ret;

	bus_soft_reset(b);
	ce_select(b);
	clear_events(b);
	ret = cmd_read_full(b, make_row(p, bank >> 1, block, page, slc), p->geo.units,
			    p->geo.full_addr_bytes);
	if (!ret)
		ret = op_status(b, &st);
	if (ret)
		goto out;
	*status = st;
	/* The package has committed to the data; a general error ends it here. */
	if (!(st & ST_GENERAL_ERR)) {
		unsigned int u;

		ret = cmd_only(b, OP_DATA_OUT);
		for (u = 0; !ret && u < p->geo.units; u++)
			ret = rx_unit(b, data + u * SFTL_LBA_SIZE, meta + u * SFTL_META_LBA);
		if (!ret)
			ret = cmd_only(b, OP_END);
		if (!ret && p->geo.units == 2)
			page_8k_order(data, meta);
	}
out:
	ce_deselect(b);
	bus_soft_reset(b);
	return ret;
}

static int read_page_once(struct apple_ppn *p, unsigned int bank, unsigned int block,
			  unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	struct ppn_bus *b = &p->bus[bank & 1];
	bool want_dma = READ_ONCE(use_dma) && !p->dma_off && p->cdma && b->cmds;
	u8 st;
	int ret;

	if (!want_dma)
		return read_page_pio(p, bank, block, page, slc, data, meta, status);

	bus_soft_reset(b);
	ce_select(b);
	clear_events(b);
	ret = cmd_read_full(b, make_row(p, bank >> 1, block, page, slc), p->geo.units,
			    p->geo.full_addr_bytes);
	if (!ret)
		ret = op_status(b, &st);
	if (ret) {
		ce_deselect(b);
		bus_soft_reset(b);
		return ret;
	}
	*status = st;
	if (!(st & ST_GENERAL_ERR)) {
		ret = cmd_only(b, OP_DATA_OUT);
		if (!ret)
			ret = cdma_read_page(p, b, data, meta);
		wr(b, F_CONTROL, CONTROL_STOP);
		if (!ret)
			ret = cmd_only(b, OP_END);
		else
			cmd_only(b, OP_END);
		if (!ret && p->geo.units == 2)
			page_8k_order(data, meta);
	}
	ce_deselect(b);
	bus_soft_reset(b);

	if (ret == -EAGAIN || ret == -EBUSY) {
		dev_warn(p->dev, "bus %u: CDMA read failed (%d); disabling CDMA and falling back to PIO\n",
			 bank & 1, ret);
		p->dma_off = true;
		dma_fallbacks++;
		return read_page_pio(p, bank, block, page, slc, data, meta, status);
	}
	if (ret)
		return ret;

	/* Cross-check first dma_verify good pages per bus against PIO. */
	if (st == SFTL_ST_OK && b->verify_left > 0) {
		unsigned int data_bytes = p->geo.units * SFTL_LBA_SIZE;
		unsigned int meta_bytes = p->geo.units * SFTL_META_LBA;
		u8 vst = 0;
		int vr = read_page_pio(p, bank, block, page, slc, b->vdata, b->vmeta, &vst);

		if (vr || vst != st ||
		    memcmp(data, b->vdata, data_bytes) ||
		    memcmp(meta, b->vmeta, meta_bytes)) {
			unsigned int off;

			for (off = 0; off < data_bytes && data[off] == b->vdata[off]; off++)
				;
			dev_err(p->dev,
				"bus %u: CDMA verify mismatch on bank %u blk %u pg %u (vr=%d st=%#x vst=%#x first_data_diff=%u meta_diff=%d); disabling CDMA\n",
				bank & 1, bank, block, page, vr, st, vst, off,
				memcmp(meta, b->vmeta, meta_bytes) != 0);
			p->dma_off = true;
			dma_fallbacks++;
			if (!vr && !(vst & ST_GENERAL_ERR)) {
				memcpy(data, b->vdata, data_bytes);
				memcpy(meta, b->vmeta, meta_bytes);
				*status = vst;
				return 0;
			}
			return vr ? vr : -EIO;
		}
		b->verify_left--;
		dma_verified++;
		if (b->verify_left == 0)
			dev_info(p->dev, "bus %u: CDMA verified against PIO on %u pages\n",
				 bank & 1, dma_verify);
	}
	return 0;
}

int apple_ppn_read_page(struct apple_ppn *p, unsigned int bank, unsigned int block,
			unsigned int page, bool slc, u8 *data, u8 *meta, u8 *status)
{
	int ret, attempt;

	mutex_lock(&p->lock);
	if (p->gone) {
		ret = -ENODEV;
		goto out;
	}
	for (attempt = 0; attempt < 2; attempt++) {
		*status = 0;
		ret = read_page_once(p, bank, block, page, slc, data, meta, status);
		if (!ret && !(*status & ST_GENERAL_ERR))
			break;
		dev_warn(p->dev, "read bank %u block %u page %u slc %d: ret %d status %#x\n",
			 bank, block, page, slc, ret, *status);
		if (attempt == 0 && ppn_bringup(p)) {
			ret = -EIO;
			break;
		}
	}
	if (!ret && (*status & ST_GENERAL_ERR))
		ret = -EIO;
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_ppn_read_page);

#ifdef SFTL_NO_WRITE
/* The read-only build carries no program or erase sequence at all. */
int apple_ppn_erase(struct apple_ppn *p, unsigned int bank, unsigned int block)
{
	return -EPERM;
}
EXPORT_SYMBOL_GPL(apple_ppn_erase);

int apple_ppn_program(struct apple_ppn *p, const struct sftl_prog *pages, unsigned int n)
{
	return -EPERM;
}
EXPORT_SYMBOL_GPL(apple_ppn_program);

#else
int apple_ppn_erase(struct apple_ppn *p, unsigned int bank, unsigned int block)
{
	const struct ppn_bus *b = &p->bus[bank & 1];
	u8 st;
	int ret;

	if (!allow_write || !p->geo.supported)
		return -EPERM;
	if (inject_erase_now()) {
		dev_warn(p->dev, "erase bank %u block %u: injected failure\n", bank, block);
		return -EIO;
	}
	mutex_lock(&p->lock);
	if (p->gone) {
		ret = -ENODEV;
		goto out;
	}
	bus_soft_reset(b);
	ce_select(b);
	clear_events(b);
	ret = cmd_addr_cmd(b, OP_ERASE, OP_ERASE_CONFIRM,
			   make_row(p, bank >> 1, block, 0, false), ROW_ADDR_BYTES);
	if (!ret)
		ret = cmd_only(b, OP_STATUS_WAIT);
	if (!ret)
		ret = poll_wait(b, WAIT_ERASE_US, &st);
	if (!ret)
		ret = op_status(b, &st);
	if (!ret)
		ret = cmd_only(b, OP_END);
	ce_deselect(b);
	bus_soft_reset(b);
	if (!ret && st != ST_READY) {
		dev_err(p->dev, "erase bank %u block %u status %#x\n", bank, block, st);
		ret = -EIO;
	}
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_ppn_erase);

/* Issue a program on the bus up to its confirm, then arm the status poll. */
static int program_start(const struct apple_ppn *p, const struct ppn_bus *b,
			 const struct sftl_prog *pg)
{
	int ret;

	bus_soft_reset(b);
	ce_select(b);
	clear_events(b);
	ret = cmd_addr(b, OP_PROGRAM, make_row(p, pg->bank >> 1, pg->block, pg->page, pg->slc),
		       ROW_ADDR_BYTES);
	if (ret)
		return ret;
	/* As on the set-feature transmit, the confirm follows with no stop. */
	ret = tx_page(b, pg->data, pg->meta);
	if (!ret)
		ret = cmd_only(b, OP_PROG_CONFIRM);
	if (!ret)
		ret = cmd_only(b, OP_STATUS_WAIT);
	if (ret)
		return ret;
	poll_start(b);
	return 0;
}

/*
 * Program a batch.  Pages are programmed one per CE at a time; the two buses
 * overlap, which is what gives the write speed.
 */
int apple_ppn_program(struct apple_ppn *p, const struct sftl_prog *pages, unsigned int n)
{
	unsigned int i, next[NBUS] = { 0, 0 }, count[NBUS] = { 0, 0 };
	const struct sftl_prog *busy[NBUS] = { NULL, NULL };
	bool inject_fail[NBUS] = { false, false };
	ktime_t started[NBUS] = { 0, 0 };
	int ret = 0;

	if (!allow_write || !p->geo.supported)
		return -EPERM;
	for (i = 0; i < n; i++)
		count[pages[i].bank & 1]++;

	mutex_lock(&p->lock);
	if (p->gone) {
		ret = -ENODEV;
		goto out;
	}
	while (!ret && (next[0] < count[0] || next[1] < count[1] || busy[0] || busy[1])) {
		for (i = 0; i < NBUS; i++) {
			const struct ppn_bus *b = &p->bus[i];

			if (busy[i]) {
				u8 st;

				if (!poll_ready(b)) {
					if (ktime_us_delta(ktime_get(), started[i]) >
					    WAIT_STATUS_US) {
						dev_err(p->dev, "program timeout bus %u\n", i);
						ret = -ETIMEDOUT;
					}
					continue;
				}
				st = poll_finish(b);
				ce_deselect(b);
				bus_soft_reset(b);
				if (PPN_INJECT && inject_fail[i]) {
					dev_warn(p->dev, "program bank %u block %u page %u: injected failure (programmed)\n",
						 busy[i]->bank, busy[i]->block, busy[i]->page);
					st |= ST_FAIL;
					inject_fail[i] = false;
				}
				if (st & (ST_GENERAL_ERR | ST_FAIL)) {
					dev_err(p->dev, "program bank %u block %u page %u: status %#x\n",
						busy[i]->bank, busy[i]->block, busy[i]->page, st);
					ret = -EIO;
				}
				busy[i] = NULL;
			}
			if (!ret && !busy[i] && next[i] < count[i]) {
				/* This bus's next page, in batch order. */
				unsigned int k, seen = 0;

				for (k = 0; k < n; k++) {
					if ((pages[k].bank & 1) != i)
						continue;
					if (seen++ == next[i])
						break;
				}
				switch (inject_program_now()) {
				case 1:
					dev_warn(p->dev, "program bank %u block %u page %u: injected failure (not programmed)\n",
						 pages[k].bank, pages[k].block, pages[k].page);
					ret = -EIO;
					break;
				case 2:
					inject_fail[i] = true;
					break;
				}
				if (ret)
					break;
				ret = program_start(p, b, &pages[k]);
				if (ret) {
					dev_err(p->dev, "program start bus %u: %d\n", i, ret);
					break;
				}
				busy[i] = &pages[k];
				started[i] = ktime_get();
				next[i]++;
			}
		}
		cpu_relax();
	}
	/* Leave nothing armed behind us. */
	for (i = 0; i < NBUS; i++) {
		if (busy[i]) {
			poll_abort(&p->bus[i]);
			ce_deselect(&p->bus[i]);
			bus_soft_reset(&p->bus[i]);
		}
	}
	if (ret == -EIO) {
		int r = ppn_bringup(p);

		if (r)
			dev_err(p->dev, "recovery failed: %d\n", r);
	}
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(apple_ppn_program);
#endif

bool apple_ppn_write_allowed(struct apple_ppn *p)
{
	return allow_write && p->geo.supported;
}
EXPORT_SYMBOL_GPL(apple_ppn_write_allowed);

void apple_ppn_geometry(struct apple_ppn *p, struct apple_ppn_geo *geo)
{
	*geo = p->geo;
}
EXPORT_SYMBOL_GPL(apple_ppn_geometry);

struct apple_ppn *apple_ppn_get(void)
{
	struct apple_ppn *p;

	mutex_lock(&ppn_global_lock);
	p = ppn_singleton;
	if (p && !try_module_get(THIS_MODULE))
		p = NULL;
	if (p)
		get_device(p->dev);
	mutex_unlock(&ppn_global_lock);
	return p;
}
EXPORT_SYMBOL_GPL(apple_ppn_get);

void apple_ppn_put(struct apple_ppn *p)
{
	put_device(p->dev);
	module_put(THIS_MODULE);
}
EXPORT_SYMBOL_GPL(apple_ppn_put);

static int apple_ppn_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_ppn *p;
	int ret;

	if (hold_probe)
		return -ENXIO;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->dev = dev;
	mutex_init(&p->lock);
	/*
	 * Claim both register windows, so nothing else maps them while the
	 * driver owns the controller: another driver's request fails, and with
	 * CONFIG_IO_STRICT_DEVMEM neither can /dev/mem.
	 */
	if (!devm_request_mem_region(dev, FMI0_BASE, FMI_WINDOW, "apple-ppn bus 0") ||
	    !devm_request_mem_region(dev, FMI1_BASE, FMI_WINDOW, "apple-ppn bus 1")) {
		dev_err(dev, "PPN register windows are in use by something else\n");
		return -EBUSY;
	}
	p->bus[0].fmi = devm_ioremap(dev, FMI0_BASE, FMI_WINDOW);
	p->bus[1].fmi = devm_ioremap(dev, FMI1_BASE, FMI_WINDOW);
	if (!p->bus[0].fmi || !p->bus[1].fmi)
		return -ENOMEM;

	/* Optional CDMA read engine: shared with s5l-audio, so map without claiming. */
	if (!dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32))) {
		p->cdma = devm_ioremap(dev, CDMA_BASE, CDMA_WINDOW);
		if (p->cdma) {
			static const u32 chs[NBUS] = { FMI0_DMA_CH, FMI1_DMA_CH };
			static const u32 reqs[NBUS] = { FMI0_DMA_REQ, FMI1_DMA_REQ };
			static const u32 fifos[NBUS] = { FMI0_BASE + F_DATA, FMI1_BASE + F_DATA };
			unsigned int i;

			for (i = 0; i < NBUS; i++) {
				struct ppn_bus *b = &p->bus[i];

				b->fifo = fifos[i];
				b->dma_ch = chs[i];
				b->dma_req = reqs[i];
				b->verify_left = dma_verify;
				b->dma_buf = devm_kmalloc(dev, RAW_PAGE_MAX_BYTES, GFP_KERNEL);
				b->vdata = devm_kmalloc(dev, SFTL_PAGE_SIZE, GFP_KERNEL);
				b->vmeta = devm_kmalloc(dev, SFTL_META_PAGE, GFP_KERNEL);
				b->cmds = dmam_alloc_coherent(dev, CDMA_CMD_BYTES,
							      &b->cmds_bus, GFP_KERNEL);
				if (!b->dma_buf || !b->vdata || !b->vmeta || !b->cmds) {
					p->bus[0].cmds = NULL;
					p->bus[1].cmds = NULL;
					p->cdma = NULL;
					dev_warn(dev, "CDMA alloc failed: PIO only\n");
					break;
				}
			}
			if (p->cdma)
				dev_info(dev, "CDMA ready (bus0 ch%u/req%u, bus1 ch%u/req%u, dma=%d)\n",
					 FMI0_DMA_CH, FMI0_DMA_REQ, FMI1_DMA_CH, FMI1_DMA_REQ,
					 READ_ONCE(use_dma));
		}
	}

	ret = ppn_bringup(p);
	if (ret)
		return ret;

	mutex_lock(&ppn_global_lock);
	ppn_singleton = p;
	mutex_unlock(&ppn_global_lock);
	platform_set_drvdata(pdev, p);
	dev_info(dev, "PPN controller ready (PIO%s)\n",
		 allow_write ? ", program/erase enabled" : ", read-only");
	return 0;
}

static void apple_ppn_remove(struct platform_device *pdev)
{
	struct apple_ppn *p = platform_get_drvdata(pdev);

	mutex_lock(&ppn_global_lock);
	ppn_singleton = NULL;
	mutex_unlock(&ppn_global_lock);
	mutex_lock(&p->lock);
	p->gone = true;
	mutex_unlock(&p->lock);
}

static const struct of_device_id apple_ppn_of_match[] = {
	{ .compatible = "apple,s5l8942-ppn" },
	{ .compatible = "apple,s5l8940x-ppn" },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_ppn_of_match);

static struct platform_driver apple_ppn_driver = {
	.probe = apple_ppn_probe,
	.remove_new = apple_ppn_remove,
	.driver = {
		.name = "apple-ppn",
		.of_match_table = apple_ppn_of_match,
	},
};
module_platform_driver(apple_ppn_driver);

MODULE_DESCRIPTION("Apple A5 PPN NAND controller (PIO)");
MODULE_AUTHOR("Project Cascadia; hardware findings by crystal-lized");
MODULE_LICENSE("GPL");
