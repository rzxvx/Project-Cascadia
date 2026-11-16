// SPDX-License-Identifier: GPL-2.0-only
/*
 * Apple S5L8940X (A5) PowerVR SGX543MP2 -- the hardware side: power-on,
 * register access, the GPU's MMU, the microkernel, its queues, the 2D
 * engine and the debugfs tools.  The render node (apple_sgx_drm.c) sits on
 * top of it.
 *
 * At probe this switches the SGX on, runs the initialisation iOS runs,
 * checks that the master and every core answer, registers the render node,
 * and starts the microkernel (autoboot): page tables and buffers, iOS's
 * microkernel loaded the way iOS does it, kicked, and waited for.  From then
 * on it takes commands through the kernel CCB, the DDK's command queue:
 * power and perf counters (debugfs apple-sgx/cmd), transfers -- the 2D
 * engine, which can also draw fbcon's fills and copies -- and renders, the
 * TA and 3D pass, from debugfs ("rkick") or from the render node.
 *
 * Power is two PMGR power states, GFX_SYS (0x3f101024) then GFX
 * (0x3f101028), taken as clocks from the gate driver in the order the DT
 * lists them.  Nothing else: the GFX clocks already run off PLL@0x18
 * (~102.6 and ~128 MHz in perf state 2), and HPERF-NRT is not needed.
 *
 * The register window is six 16 KiB banks (the DDK's sgx_mkif_km.h, and iOS
 * addresses the cores the same way):
 *
 *   bank 0       broadcast.  Written to reach every core at once; it has no
 *                read path, and a read HANGS THE BUS.
 *   bank 1       the master.
 *   bank 2 + n   core n.  Reads hang until MASTER_CLKGATECTL gives the core
 *                a clock.
 *
 * Every access goes through sgx_read()/sgx_write(), which refuse bank 0
 * reads and any core bank this SGX does not have, so neither mistake can be
 * made by accident.  Each freeze during bring-up was one or the other.
 *
 * Everything here is iOS 8.4.1's IMGSGX543.kext, class SGXDriver543:
 * initSGX (kernelcache 0x80bf3918) with its clock helpers (0x80bf3700,
 * 0x80bf3754), the microkernel loader and setup (0x80bf9754, 0x80bfa080) and
 * the state it fills in (0x80bfa884).  Buffers are named after the offset in
 * SGXDriver543 that iOS keeps them at, so each line can be checked against
 * the disassembly.  Register names come from TI's MIT/GPLv2 DDK (sgxmpdefs.h,
 * sgx544defs.h, sgxmmu.h) and, where the DDK has none, from iOS's register
 * dump (0x80bf9230).  docs/research/p105-gpu.md is the notebook,
 * docs/research/p105-mesa.md the plan this is a part of.
 *
 * The microkernel is Apple's and Imagination's.  It is not in this tree: the
 * build takes it out of the user's own IPSW (scripts/extract-sgx-firmware.py)
 * into /lib/firmware/apple/sgx543.fw, and the offsets below are for that
 * exact 12H321 build, which the script checks by hash.
 */

#include <linux/bits.h>
#include <linux/clk.h>
#include <linux/debugfs.h>
#include <linux/console.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fb.h>
#include <linux/firmware.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/seq_file.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/vt_kern.h>
#include <linux/workqueue.h>

#include "apple_sgx.h"

/* Per-core registers, at SGX_CORE(n) or, for writes, SGX_BCAST. */
#define SGX_CLKGATECTL			0x000
#define SGX_CLKGATECTL2			0x004
#define SGX_CLKGATESTATUS		0x008
#define SGX_POWER			0x01c
#define SGX_CORE_ID			0x020
#define SGX_CORE_REVISION		0x024
#define SGX_SOFT_RESET			0x080
#define SGX_EVENT_HOST_ENABLE2		0x110
#define SGX_EVENT_HOST_CLEAR2		0x114
#define SGX_EVENT_STATUS2		0x118
#define SGX_EVENT_STATUS		0x12c
#define SGX_EVENT_HOST_ENABLE		0x130
#define SGX_EVENT_HOST_CLEAR		0x134
#define SGX_REG_13C			0x13c
#define SGX_REG_140			0x140
#define SGX_REG_310			0x310	/* iOS writes 1; not in the DDK */
#define SGX_USE_CODE_BASE(i)		(0xa0c + 4 * (i))
#define SGX_EVENT_PDS_EXEC		0xa68	/* names guessed: exec, data, info */
#define SGX_EVENT_PDS_DATA		0xa6c
#define SGX_EVENT_PDS_INFO		0xa70
#define SGX_EVENT_KICKER		0xac4
#define SGX_EVENT_KICK			0xac8
#define SGX_EVENT_TIMER			0xacc
#define SGX_BOOT_ENTRY			0xba0	/* entry into the boot program / 8 */
#define SGX_BIF_CTRL			0xc00
#define SGX_BIF_INT_STAT		0xc04
#define SGX_BIF_FAULT			0xc08
#define SGX_BIF_TILE1			0xc10
#define SGX_BIF_TILE2			0xc14
#define SGX_BIF_CTRL_INVAL		0xc34
#define SGX_BIF_DIR_LIST_BASE(i)	((i) ? 0xc34 + 4 * (i) : 0xc84)
#define SGX_BIF_BANK_SET		0xc74
#define SGX_BIF_BANK0			0xc78
#define SGX_BIF_BANK1			0xc7c
#define SGX_BIF_MEM_REQ_STAT		0xca8
#define SGX_BIF_MMU_CTRL		0xcd0

/* Master registers, offsets into the whole window. */
#define SGX_MASTER_CORE			0x4000	/* enabled cores - 1 */
#define SGX_MASTER_CLKGATECTL		0x4004	/* 2 bits per core */
#define SGX_MASTER_CLKGATESTATUS	0x4008
#define SGX_MASTER_CORE_ID		0x4010
#define SGX_MASTER_CORE_REVISION	0x4014
#define SGX_MASTER_CLKGATECTL2		0x4020
#define SGX_MASTER_CLKGATESTATUS2	0x4024
#define SGX_MASTER_SOFT_RESET		0x4080
#define SGX_MASTER_EVENT_STATUS2	0x4118
#define SGX_MASTER_EVENT_STATUS		0x412c
#define SGX_MASTER_REG_4144		0x4144
#define SGX_MASTER_REG_414C		0x414c
#define SGX_MASTER_REG_4808		0x4808
#define SGX_MASTER_REG_4A58		0x4a58
#define SGX_MASTER_BIF_CTRL		0x4c00
#define SGX_MASTER_BIF_INT_STAT		0x4c04
#define SGX_MASTER_BIF_FAULT		0x4c08
#define SGX_MASTER_BIF_MEM_REQ_STAT	0x4ca8
#define SGX_MASTER_BIF_MMU_CTRL		0x4cd0
#define SGX_MASTER_SLC_CTRL		0x4d00
#define SGX_MASTER_SLC_CTRL_BYPASS	0x4d04

#define SGX_CORE_ID_ID(v)		((v) >> 16)
#define SGX_CORE_ID_CORES(v)		(((v) >> 8) & 0xf)
#define SGX_ID_543			0x0119
#define SGX_ID_554			0x011a	/* iPad 4 (A6X), SGX554MP4: brings up, no firmware yet */

/* MASTER_SOFT_RESET: IPF, DPM, VDM, SLC, PTLA (0x4f0), BIF (0x100), and one
 * bit per core. */
#define SGX_MASTER_RESET_ALL		0x5f0

/* iOS's values.  The bypass word is BYP_CC (0x4000000) plus, on parts with
 * erratum 31195, the USE0-3 and TA requestors (0x1e40) -- the DDK's
 * FIX_HW_BRN_31195. */
#define SGX_SLC_CTRL_VAL		0x0044c000
#define SGX_SLC_BYPASS_VAL		0x04000000
#define SGX_SLC_BYPASS_BRN_31195	0x00001e40

/* ---- the GPU's MMU (sgxmmu.h; iOS's PTE writer is 0x80bf4dc4) ---------- */

/* The page flags iOS gives each buffer.  Its allocator (0x80bf9658) takes
 * explicit flags, or else by heap: heap 1 -> cache-consistent and
 * EDM-protected, heap 0 -> read-only; the PTE writer (0x80bf4dc4) turns them
 * into these bits.  CACHECONSISTENT is not optional: without it the
 * microkernel keeps the kernel CCB's write offset in its data cache from
 * the first read on and never sees a command. */
#define PTE_RO				SGX_PTE_READONLY
#define PTE_SHARED			(SGX_PTE_CACHECONSISTENT | SGX_PTE_EDMPROTECT)
#define PTE_CC				SGX_PTE_CACHECONSISTENT

/* ---- the firmware file (scripts/extract-sgx-firmware.py) --------------- */

#define SGX_FW_NAME			"apple/sgx543.fw"
#define SGX_FW_DATA_SIZE		0x16094		/* kext __DATA,__data */
#define SGX_FW_CONST_SIZE		0x730		/* kext __TEXT,__const */

struct sgx_fw_header {
	char magic[8];			/* "SGX543FW" */
	__le32 version;			/* 1 */
	__le32 data_off, data_size;
	__le32 const_off, const_size;
	__le32 data_va, const_va;
	char build[16];			/* "12H321" */
};

/* In __data: the microkernel, its boot program, and tables. */
#define UK_CODE_OFF			0x00060
#define UK_CODE_SIZE			0x11f88
#define UK_CODE2_OFF			0x11fe8		/* more USSE code */
#define UK_CODE2_SIZE			0x3b58
#define UK_BOOT_OFF			0x15b40
#define UK_BOOT_SIZE			0x248
#define UK_TAB_BASE			0x15d90

/* The code buffer: the boot program at 0, the microkernel at 0x1000 (iOS's
 * this+0x6d0), and the entry points into the boot program for core 0 and for
 * the others (0x80bfa068, 0x80bfa06c). */
#define UK_START			0x1000

/* The SGX554's microkernel (IMGSGX554, scripts/extract-sgx554-firmware.py,
 * "apple/sgx554.fw"): the same design with a different build.  The code is
 * 0x11558 bytes, the boot program 0x148, there are no tables, and the loader
 * and setup are kext 0x80b8ae58 and 0x80b8b540.  The "data" of the file ends at
 * the boot program. */
#define SGX554_FW_NAME			"apple/sgx554.fw"
#define SGX554_FW_DATA_SIZE		0x154c8
#define SGX554_FW_CONST_SIZE		0x300
#define UK554_CODE_OFF			0x00060
#define UK554_CODE_SIZE			0x11558
#define UK554_CODE2_OFF			0x115b8
#define UK554_CODE2_SIZE		0x3dc8
#define UK554_BOOT_OFF			0x15380
#define UK554_BOOT_SIZE			0x148
#define UK554_ENTRY_CORE0		0x40
#define UK554_ENTRY_OTHERS		0x140
#define SGX554_SLC_CTRL_VAL		0x0044ce00
#define UK_ENTRY_CORE0			0x40
#define UK_ENTRY_OTHERS			0x240

/* ---- commands: the DDK's kernel CCB (sgx_mkif_km.h), as iOS uses it ---- */

/* The 0x750 buffer is the kernel CCB, 256 SGXMKIF_COMMANDs; the 0x758
 * buffer is PVRSRV_SGX_CCB_CTL, the write offset and the read offset the
 * microkernel advances as it takes each command.  iOS's
 * SGXScheduleCCBCommand (0x80bfb104) fills the slot at the write offset,
 * bumps the offset and the kicker count, and kicks core 0. */
#define SGX_CCB_SIZE			256

struct sgx_ccb_cmd {
	u32 service;		/* the handler: USE code address / 8 */
	u32 cache_control;	/* SGXMKIF_CC_INVAL_* */
	u32 data[6];
};

/* The handlers iOS hands the microkernel (this+0x72c..0x73c, computed at
 * 0x80bfa448), as offsets into the microkernel.  Which is which follows
 * from where iOS sends them: TA and TRANSFER from the submit of the
 * render and the transfer queue (slot 38 of the vtables at 0x80c02798 and
 * 0x80c02898), POWER from deinitSGX (0x80bf4048) exactly as the DDK's
 * SGXPrePowerState does it, HWPERF with the perf-counter selectors it
 * copies into the host control block (0x80bfb1f0), and 0x738 for each
 * context after a hardware recovery (0x80bf3f42), with cache control 6. */
enum sgx_cmd_type {
	SGX_CMD_TA,
	SGX_CMD_POWER,
	SGX_CMD_TRANSFER,
	SGX_CMD_RECOVER,
	SGX_CMD_HWPERF,
	SGX_CMD_NUM
};

static const struct sgx_handler {
	u32 off;
	const char *name;
} uk_handlers_543[SGX_CMD_NUM] = {
	[SGX_CMD_TA]		= { 0x1fa8, "TA" },
	[SGX_CMD_POWER]		= { 0x1bf0, "POWER" },
	[SGX_CMD_TRANSFER]	= { 0x1e80, "TRANSFER" },
	[SGX_CMD_RECOVER]	= { 0x21d0, "RECOVER" },
	[SGX_CMD_HWPERF]	= { 0x21d8, "HWPERF" },
};

/* The SGX554's (kext 0x80b8b7b0: this+0x72c..0x73c are the microkernel base
 * plus these, in the same order as the 543's: TA, POWER, TRANSFER, RECOVER,
 * HWPERF). */
static const struct sgx_handler uk_handlers_554[SGX_CMD_NUM] = {
	[SGX_CMD_TA]		= { 0x1a38, "TA" },
	[SGX_CMD_POWER]		= { 0x1680, "POWER" },
	[SGX_CMD_TRANSFER]	= { 0x1910, "TRANSFER" },
	[SGX_CMD_RECOVER]	= { 0x1c60, "RECOVER" },
	[SGX_CMD_HWPERF]	= { 0x1c68, "HWPERF" },
};

static const struct sgx_handler *sgx_handler(const struct apple_sgx *sgx,
					     enum sgx_cmd_type type)
{
	return (sgx->model == 554 ? uk_handlers_554 : uk_handlers_543) + type;
}

/* POWER's Data[1], and what the microkernel sets in the power status when
 * it is done. */
#define SGX_POWERCMD_POWEROFF		1
#define SGX_POWERCMD_IDLE		2
#define SGX_POWERCMD_RESUME		3
#define SGX_POWMAN_IDLE_COMPLETE	BIT(2)
#define SGX_POWMAN_POWEROFF_COMPLETE	BIT(3)
#define SGX_POWMAN_NO_WORK		BIT(5)

/* The host control block (0x748 buffer) is the DDK's SGXMKIF_HOST_CTL as
 * built with SUPPORT_HW_RECOVERY, without FIX_HW_BRN_28889: iOS reads and
 * writes these words at exactly these offsets.  Word indices. */
#define HOST_INIT_STATUS		0	/* bit 0: the microkernel is up */
#define HOST_POWER_STATUS		1	/* SGX_POWMAN_* */
#define HOST_CLEANUP_STATUS		2
#define HOST_UK_LOCKUPS			3
#define HOST_HWR_SAMPLE_RATE		5
#define HOST_UK_TIMER_CLOCK		6
#define HOST_APM_SAMPLE_RATE		7
#define HOST_INTERRUPT_FLAGS		8
#define HOST_INTERRUPT_CLEAR		9
#define HOST_TIME_WRAPS			12
#define HOST_HOST_CLOCK			13
#define HOST_ASSERT_FAIL		14

enum { SRC_ZERO, SRC_DATA, SRC_CONST };

static const struct sgx_buf_desc {
	const char *name;
	u32 size, align;
	u8 src;
	u8 pte;			/* PTE_RO, PTE_SHARED or 0 */
	u32 off;		/* into __data or __const */
} sgx_buf_descs_543[B_NUM] = {
	/* 0x80bf9754, the loader */
	[B_CODE]	= { "code 6d4",	UK_START + UK_CODE_SIZE, 0x1000, SRC_ZERO, PTE_RO },
	[B_PDS_6D8]	= { "pds 6d8",	0x18,	0x1000, SRC_CONST, PTE_SHARED, 0x084 },
	[B_PDS_6E0]	= { "pds 6e0",	0x38,	0x1000, SRC_CONST, PTE_SHARED, 0x09c },
	[B_PDS_6E8]	= { "pds 6e8",	0x18,	0x1000, SRC_CONST, PTE_SHARED, 0x0d4 },
	[B_PDS_6F0]	= { "pds 6f0",	0x350,	0x1000, SRC_CONST, PTE_SHARED, 0x0ec },
	[B_PDS_6F8]	= { "pds 6f8",	0x9c,	0x1000, SRC_CONST, PTE_SHARED, 0x43c },
	[B_CODE2]	= { "code 700",	UK_CODE2_SIZE, 0x1000, SRC_DATA, PTE_RO, UK_CODE2_OFF },
	[B_PDS_704]	= { "pds 704",	0x258,	0x1000, SRC_CONST, PTE_SHARED, 0x4d8 },
	[B_TAB_784]	= { "tab 784",	0xf0,	0x1000, SRC_DATA, PTE_RO, UK_TAB_BASE + 0x28 },
	[B_TAB_78C]	= { "tab 78c",	0x140,	0x1000, SRC_DATA, PTE_RO, UK_TAB_BASE + 0x118 },
	/* 0x80bfa080, the setup */
	[B_740]		= { "ctl 740",	0x1a4,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_HOST]	= { "host 748",	0xec,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_750]		= { "750",	0x2000,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_758]		= { "758",	8,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_KICKER]	= { "kicker 760", 0x1000, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_768]		= { "768",	0x1500c, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_TAB_774]	= { "tab 774",	0x28,	0x1000, SRC_DATA, PTE_RO, UK_TAB_BASE },
	[B_IDX_77C]	= { "idx 77c",	0x60,	0x1000, SRC_ZERO, PTE_RO },
	[B_794]		= { "794",	0x14000, 0x100000, SRC_ZERO },
	[B_798]		= { "798",	0x1000,	0x1000, SRC_ZERO },
	[B_79C]		= { "79c",	0x8000,	0x1000, SRC_ZERO },
	[B_7A0]		= { "7a0",	0x28000, 0x1000, SRC_ZERO },
	/* IMGSGXTQChannel (allocations at 0x80bfcf06-0x80bfcfa0, heap 1) */
	[B_TQ_CTX]	= { "tq ctx",	0x24,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_TQ_CCB]	= { "tq ccb",	0x10000, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_TQ_CTL]	= { "tq ctl",	8,	0x1000, SRC_ZERO, PTE_SHARED },
	/* the render queue (0x80bfc860: a 0x40-byte context, 64 KiB CCB) */
	[B_R_CTX]	= { "r ctx",	0x40,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_R_CCB]	= { "r ccb",	0x10000, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_R_CTL]	= { "r ctl",	8,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_SCRATCH]	= { "scratch",	0x1000,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_BLT_BLOCK]	= { "blt pds",	0x1000,	0x1000, SRC_ZERO, PTE_CC },
	[B_BLT_PARAM]	= { "blt param", 0x8000, SZ_1M, SRC_ZERO, PTE_CC },
};

/* The SGX554's buffers (kext 0x80b8ae58, the loader, and 0x80b8b540, the
 * setup): the same list without the tables (tab 774/784/78c, idx 77c) and the
 * four buffers they go with (794-7a0), a smaller code, PDS programs and
 * control block.  The unused ones keep a page so the ids stay valid. */
static const struct sgx_buf_desc sgx_buf_descs_554[B_NUM] = {
	[B_CODE]	= { "code 6d4",	UK_START + UK554_CODE_SIZE, 0x1000, SRC_ZERO, PTE_RO },
	[B_PDS_6D8]	= { "pds 6d8",	0x18,	0x1000, SRC_CONST, PTE_SHARED, 0x084 },
	[B_PDS_6E0]	= { "pds 6e0",	0x38,	0x1000, SRC_CONST, PTE_SHARED, 0x09c },
	[B_PDS_6E8]	= { "pds 6e8",	0x18,	0x1000, SRC_CONST, PTE_SHARED, 0x0d4 },
	[B_PDS_6F0]	= { "pds 6f0",	0x134,	0x1000, SRC_CONST, PTE_SHARED, 0x0ec },
	[B_PDS_6F8]	= { "pds 6f8",	0x9c,	0x1000, SRC_CONST, PTE_SHARED, 0x220 },
	[B_CODE2]	= { "code 700",	UK554_CODE2_SIZE, 0x1000, SRC_DATA, PTE_RO, UK554_CODE2_OFF },
	[B_PDS_704]	= { "pds 704",	0x44,	0x1000, SRC_CONST, PTE_SHARED, 0x2bc },
	[B_TAB_784]	= { "unused",	0x1000,	0x1000, SRC_ZERO, PTE_RO },
	[B_TAB_78C]	= { "unused",	0x1000,	0x1000, SRC_ZERO, PTE_RO },
	[B_740]		= { "ctl 740",	0x19c,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_HOST]	= { "host 748",	0xec,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_750]		= { "750",	0x2000,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_758]		= { "758",	8,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_KICKER]	= { "kicker 760", 0x1000, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_768]		= { "768",	0x1500c, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_TAB_774]	= { "unused",	0x1000,	0x1000, SRC_ZERO, PTE_RO },
	[B_IDX_77C]	= { "unused",	0x1000,	0x1000, SRC_ZERO, PTE_RO },
	[B_794]		= { "unused",	0x1000,	0x1000, SRC_ZERO },
	[B_798]		= { "unused",	0x1000,	0x1000, SRC_ZERO },
	[B_79C]		= { "unused",	0x1000,	0x1000, SRC_ZERO },
	[B_7A0]		= { "unused",	0x1000,	0x1000, SRC_ZERO },
	/* the rest is the SGX543's (the queues are not decoded for the 554) */
	[B_TQ_CTX]	= { "tq ctx",	0x24,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_TQ_CCB]	= { "tq ccb",	0x10000, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_TQ_CTL]	= { "tq ctl",	8,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_R_CTX]	= { "r ctx",	0x40,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_R_CCB]	= { "r ccb",	0x10000, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_R_CTL]	= { "r ctl",	8,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_SCRATCH]	= { "scratch",	0x1000,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_BLT_BLOCK]	= { "blt pds",	0x1000,	0x1000, SRC_ZERO, PTE_CC },
	[B_BLT_PARAM]	= { "blt param", 0x8000, SZ_1M, SRC_ZERO, PTE_CC },
};

static const struct sgx_buf_desc *sgx_descs(const struct apple_sgx *sgx)
{
	return sgx->model == 554 ? sgx_buf_descs_554 : sgx_buf_descs_543;
}

/* A clock-gating mode, as iOS writes it into every 2-bit field: 1 keeps the
 * clock on, 2 lets the hardware gate it.  iOS uses 2 when auto clock gating
 * is enabled; bring-up wants 1. */
static unsigned int clock_mode = 1;
module_param(clock_mode, uint, 0444);
MODULE_PARM_DESC(clock_mode, "SGX clock gating: 1 = always on (default), 2 = automatic");

/* The interrupt is taken only when asked for, from the next microkernel
 * boot on: what raises it and how it clears is still being learnt. */
static bool use_irq;
module_param_named(irq, use_irq, bool, 0644);
MODULE_PARM_DESC(irq, "take the SGX interrupt (AIC 49) from the next microkernel boot");

/* Start the microkernel at probe and put fbcon's copies and fills on the
 * GPU (the 2D engine); off leaves both to debugfs. */
static bool autoboot = true;
module_param(autoboot, bool, 0444);
MODULE_PARM_DESC(autoboot, "start the microkernel at boot and accelerate fbcon (default on)");

/* The SGX554's microkernel is new: it starts only when asked (debugfs boot)
 * until it is known to come up on every boot. */
static bool autoboot554;
module_param(autoboot554, bool, 0444);
MODULE_PARM_DESC(autoboot554, "start the SGX554 microkernel at boot (default off)");

/* fbcon's fills and copies on the GPU.  Off by default: a scroll is a copy of
 * the whole screen per line (~1 ms), no faster than fbcon redrawing the text
 * with the CPU (0.2-1.3 ms a line, measured); debugfs "fbcon" turns it on. */
static bool fbcon_gpu;
module_param(fbcon_gpu, bool, 0644);
MODULE_PARM_DESC(fbcon_gpu, "accelerate fbcon with the 2D engine at microkernel start (default off)");

/* A copy up the screen over itself (a scroll) in one job: measured exact
 * (the GPU reads each region before rows below are written); off cuts it
 * into bands like the other directions. */
static bool fast_scroll = true;
module_param(fast_scroll, bool, 0644);
MODULE_PARM_DESC(fast_scroll, "scroll up in one GPU job (default on)");

/* What a kick asks the microkernel to invalidate when page tables changed
 * since the last one, the DDK's way: the cache-control word of the kernel
 * CCB command.  The DDK's mmu.c asks for the page table and directory
 * caches and, on multi-core parts (SGX_FEATURE_MP), the system level cache
 * with them, which holds PDEs and PTEs there.  Before the first kick the
 * boot has done it. */
static unsigned int mmu_inval_cc = SGX_CC_INVAL_BIF_PT | SGX_CC_INVAL_BIF_PD |
				   SGX_CC_INVAL_BIF_SL;
module_param(mmu_inval_cc, uint, 0644);
MODULE_PARM_DESC(mmu_inval_cc, "SGXMKIF_CC_* sent with a render after the page tables changed (default 7)");

/* Debug, fault injection: 1 = the quad's pixel program at an unmapped address,
 * 2 = the region header's object pointer outside the parameter page, 4 = the
 * quad's vertex PDS pointer, 8 = the background's pixel program, 16 = the
 * end-of-tile PDS; which stage faults says how far a transfer gets. */
static unsigned int blt_dbg;
module_param(blt_dbg, uint, 0644);

/* SGXMKIF_CC_* sent with each transfer (debug: does the SGX554's system-level
 * cache need flushing for the GPU's writes to reach memory?). */
static unsigned int tq_cc;
module_param(tq_cc, uint, 0644);
MODULE_PARM_DESC(tq_cc, "SGXMKIF_CC_* sent with each transfer (default 0)");

/* Unhandled interrupts in a row before the line is switched off. */
#define SGX_IRQ_STORM			16

static int sgx_blt_init(struct apple_sgx *sgx);
static int sgx_set_power(struct apple_sgx *sgx, bool on);

/* Power the gates down after probe when no microkernel is running: an idle
 * SGX554 kept the die about 7 C warmer.  debugfs "boot" powers it up again
 * ("0" powers it down). */
static bool idle_off = true;
module_param(idle_off, bool, 0644);
MODULE_PARM_DESC(idle_off, "power the GPU off at the end of probe unless the microkernel starts (default on)");

/* The only way to a register.  A read of bank 0 or of a core bank this SGX
 * does not have would hang the bus, so it is refused -- with a warning,
 * since it can only be a bug. */
static bool sgx_readable(struct apple_sgx *sgx, u32 off)
{
	if (off >= SGX_MASTER && off < SGX_CORE(0))
		return true;
	return off >= SGX_CORE(0) && off < SGX_CORE(sgx->ncores);
}

static u32 sgx_read(struct apple_sgx *sgx, u32 off)
{
	if (WARN_ONCE(!sgx_readable(sgx, off),
		      "apple-sgx: refused read at +0x%05x\n", off))
		return ~0u;
	if (!sgx->powered)
		return ~0u;
	return readl(sgx->regs + off);
}

static void sgx_write(struct apple_sgx *sgx, u32 off, u32 val)
{
	/* Bank 0 is write-only, which is what it is for. */
	if (WARN_ONCE(off >= SGX_CORE(sgx->ncores),
		      "apple-sgx: refused write at +0x%05x\n", off))
		return;
	if (!sgx->powered)
		return;
	writel(val, sgx->regs + off);
}

/* The same mode in every 2-bit field listed by shift. */
static u32 sgx_modes(unsigned int m, const u8 *shifts, int n)
{
	u32 v = 0;

	while (n--)
		v |= m << shifts[n];
	return v;
}

static void sgx_init(struct apple_sgx *sgx)
{
	/* CLKGATECTL: ISP, ISP2, TSP, TE, MTE, DPM, VDM, PDS, IDXFIFO, TA,
	 * BIF_CORE.  CLKGATECTL2: PBE, TCU_L2, UCACHEL2, USE0, ITR0, TEX0,
	 * USE1, ITR1, TEX1, DCU_L2, DCU1_L0L1, DCU0_L0L1 (sgx544defs.h). */
	static const u8 ctl[] = { 0, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20 };
	static const u8 ctl2[] = { 0, 2, 4, 6, 8, 10, 14, 16, 18, 22, 24, 26 };
	static const u8 master2[] = { 2, 4, 6, 8 };
	unsigned int m = clock_mode, i;
	u32 cores = 0, bypass = SGX_SLC_BYPASS_VAL;

	for (i = 0; i < sgx->ncores; i++)
		cores |= m << (2 * i);
	if (sgx->brn_31195)
		bypass |= SGX_SLC_BYPASS_BRN_31195;

	/* Which cores exist, and the master's and each core's clocks.  The
	 * cores have no clock until MASTER_CLKGATECTL gives them one. */
	sgx_write(sgx, SGX_MASTER_CORE, sgx->ncores - 1);
	sgx_write(sgx, SGX_MASTER_CLKGATECTL2,
		  sgx_modes(m, master2, ARRAY_SIZE(master2)) | 1);
	sgx_write(sgx, SGX_MASTER_CLKGATECTL, cores);

	/* Reset, with the system-level cache set up while it is held. */
	sgx_write(sgx, SGX_MASTER_SOFT_RESET,
		  SGX_MASTER_RESET_ALL | GENMASK(sgx->ncores - 1, 0));
	sgx_write(sgx, SGX_MASTER_SLC_CTRL,
		  sgx->model == 554 ? SGX554_SLC_CTRL_VAL : SGX_SLC_CTRL_VAL);
	sgx_write(sgx, SGX_MASTER_SLC_CTRL_BYPASS, bypass);
	sgx_write(sgx, SGX_MASTER_SOFT_RESET, 0);
	/* The DDK waits 100 SGX clocks here: 1 us at ~100 MHz. */
	udelay(10);

	/* Every core's module clocks, through the broadcast bank.  Bit 28
	 * (SYSTEM_CLKG) goes with mode 1 only, as iOS has it. */
	sgx_write(sgx, SGX_BCAST + SGX_CLKGATECTL,
		  sgx_modes(m, ctl, ARRAY_SIZE(ctl)) |
		  (m == 1 ? BIT(28) : 0));
	sgx_write(sgx, SGX_BCAST + SGX_CLKGATECTL2,
		  sgx_modes(m, ctl2, ARRAY_SIZE(ctl2)));
	sgx_write(sgx, SGX_BCAST + SGX_REG_310, 1);
}

/* ---- the MMU ------------------------------------------------------------ */

/* Page tables are allocated as needed and kept.  A change to a live mapping
 * only reaches the GPU once its MMU caches are invalidated: before the
 * microkernel boots that is the boot, afterwards the next kick asks the
 * microkernel for it (mmu_dirty, SGX_CC_INVAL_BIF_*). */
int apple_sgx_mmu_map(struct apple_sgx *sgx, u32 va, dma_addr_t pa, size_t size,
		      u32 flags)
{
	size_t done;
	int ret = 0;

	mutex_lock(&sgx->mmu_lock);
	for (done = 0; done < size; done += SGX_PAGE_SIZE) {
		u32 v = va + done, pde = v >> 22, pte = (v >> 12) & 0x3ff;

		if (!sgx->pt[pde]) {
			sgx->pt[pde] = dmam_alloc_coherent(sgx->dev, SGX_PAGE_SIZE,
							   &sgx->pt_dma[pde], GFP_KERNEL);
			if (!sgx->pt[pde]) {
				ret = -ENOMEM;
				break;
			}
			sgx->pd[pde] = lower_32_bits(sgx->pt_dma[pde]) | SGX_PDE_VALID;
		}
		sgx->pt[pde][pte] = lower_32_bits(pa + done) | flags | SGX_PTE_VALID;
	}
	atomic_set(&sgx->mmu_dirty, 1);
	mutex_unlock(&sgx->mmu_lock);
	return ret;
}

void apple_sgx_mmu_unmap(struct apple_sgx *sgx, u32 va, size_t size)
{
	size_t done;

	mutex_lock(&sgx->mmu_lock);
	for (done = 0; done < size; done += SGX_PAGE_SIZE) {
		u32 v = va + done, pde = v >> 22, pte = (v >> 12) & 0x3ff;

		if (sgx->pt[pde])
			sgx->pt[pde][pte] = 0;
	}
	atomic_set(&sgx->mmu_dirty, 1);
	mutex_unlock(&sgx->mmu_lock);
}

static int sgx_buf_alloc(struct apple_sgx *sgx, enum sgx_buf_id id)
{
	const struct sgx_buf_desc *d = &sgx_descs(sgx)[id];
	struct sgx_buf *b = &sgx->buf[id];
	int ret;

	b->size = ALIGN(d->size, SGX_PAGE_SIZE);
	b->cpu = dmam_alloc_coherent(sgx->dev, b->size, &b->dma, GFP_KERNEL);
	if (!b->cpu)
		return -ENOMEM;
	b->va = ALIGN(sgx->va_next, d->align);
	sgx->va_next = b->va + b->size;
	ret = apple_sgx_mmu_map(sgx, b->va, b->dma, b->size, d->pte);
	if (ret)
		return ret;
	dev_dbg(sgx->dev, "%-10s va 0x%08x pa %pad size 0x%zx\n",
		d->name, b->va, &b->dma, b->size);
	return 0;
}

static int sgx_bufs_alloc(struct apple_sgx *sgx)
{
	int i, ret;

	if (sgx->bufs_ready)
		return 0;
	sgx->va_next = SGX_VA_BASE;
	for (i = 0; i < B_NUM; i++) {
		ret = sgx_buf_alloc(sgx, i);
		if (ret)
			return ret;
	}
	if (sgx->va_next - SGX_VA_BASE > SZ_8M)
		return -E2BIG;
	sgx->bufs_ready = true;
	return 0;
}

/* ---- the microkernel -------------------------------------------------- */

/* A LIMM's 32-bit immediate lives in three fields: bits 20:0 of the low
 * word, and imm[31:26] / imm[25:21] at bits 17:12 / 8:4 of the high word
 * (iOS: 0x80bfa4e0 and on). */
static void uk_set_limm(u32 *insn, u32 imm)
{
	insn[0] = (insn[0] & ~GENMASK(20, 0)) | (imm & GENMASK(20, 0));
	insn[1] = (insn[1] & 0xfffc0e0f) | ((imm >> 14) & 0x3f000) |
		  ((imm >> 17) & 0x1f0);
}

/* A USE code address as the PDS programs take it: relative to the code
 * buffer, in 8-byte units, shifted (0x80bfaa82). */
static u32 uk_use(struct apple_sgx *sgx, u32 va)
{
	return ((va - sgx->buf[B_CODE].va) << 1) & 0xfffff0;
}

static u32 uk_at(struct apple_sgx *sgx, u32 off)
{
	return sgx->buf[B_CODE].va + UK_START + off;
}

static void sgx_uk_fill(struct apple_sgx *sgx, const u8 *data, const u8 *cnst)
{
	struct sgx_buf *b = sgx->buf;
	u32 *code = b[B_CODE].cpu, *uk = code + UK_START / 4;
	u32 *pds, *t, i;
	static const struct { u32 off; u32 imm; } consts[] = {
		{ 0x0000, 0x01001000 }, { 0x0058, 0x00800900 }, { 0x00f0, 7 },
		{ 0x7f98, 0x02800900 }, { 0x86c8, 0x02800900 },
	};

	/* Contents, as the loader and setup leave them. */
	for (i = 0; i < B_NUM; i++) {
		const struct sgx_buf_desc *d = &sgx_descs(sgx)[i];

		memset(b[i].cpu, 0, b[i].size);
		if (d->src == SRC_DATA)
			memcpy(b[i].cpu, data + d->off, d->size);
		else if (d->src == SRC_CONST)
			memcpy(b[i].cpu, cnst + d->off, d->size);
	}
	memcpy(code, data + UK_BOOT_OFF, UK_BOOT_SIZE);
	memcpy(uk, data + UK_CODE_OFF, UK_CODE_SIZE);
	for (i = 0; i < 24; i++)
		b[B_IDX_77C].cpu[i] = i;

	/* The microkernel's LIMMs that carry addresses and constants
	 * (0x80bfa4e0-0x80bfa72c, 0x80bfac20-0x80bfad1c, 0x80bfae48-). */
	for (i = 0; i < ARRAY_SIZE(consts); i++)
		uk_set_limm(uk + consts[i].off / 4, consts[i].imm);
	uk_set_limm(uk + 0x010 / 4, b[B_PDS_6E0].va >> 4);
	uk_set_limm(uk + 0x018 / 4, b[B_740].va);
	uk_set_limm(uk + 0x060 / 4, b[B_PDS_6E8].va >> 4);
	uk_set_limm(uk + 0x0e0 / 4, b[B_PDS_6F0].va & ~0xfu);
	uk_set_limm(uk + 0x2b0 / 4, b[B_7A0].va);
	uk_set_limm(uk + 0x340 / 4, b[B_79C].va);
	uk_set_limm(uk + 0x390 / 4, b[B_794].va);
	uk_set_limm(uk + 0x3b0 / 4, b[B_798].va);
	uk_set_limm(uk + 0x588 / 4, b[B_TAB_774].va);
	uk_set_limm(uk + 0x7fb0 / 4, b[B_PDS_6F8].va >> 4);
	uk_set_limm(uk + 0x86e0 / 4, b[B_PDS_6F8].va >> 4);

	/* The boot program: where core 0 continues in the microkernel, and
	 * where the others go into the second code buffer. */
	code[0x70 / 4] |= ((UK_START + 0x9d40) >> 3) & 0xfffff;
	code[0x240 / 4] |= ((b[B_CODE2].va + 0x70 - b[B_CODE].va) >> 3) & 0xfffff;

	/* The PDS programs, pointed at microkernel entry points (0x80bfaa6a-). */
	pds = b[B_PDS_6D8].cpu;
	pds[0] = uk_use(sgx, uk_at(sgx, 0));
	pds[1] = 1;
	pds[2] = 0;
	pds = b[B_PDS_6E0].cpu;
	pds[0] = b[B_740].va;
	pds[1] = 0x3f;
	pds[2] = 0;
	pds[4] = uk_use(sgx, uk_at(sgx, 0x90));
	pds[5] = 1;
	pds = b[B_PDS_6E8].cpu;
	pds[0] = uk_use(sgx, uk_at(sgx, 0xc0));
	pds[1] = 1;
	pds[2] = 0;
	pds = b[B_PDS_6F0].cpu;
	pds[0] = 0;
	pds[1] = 0x100;
	pds[2] = uk_use(sgx, uk_at(sgx, 0x10d20));
	pds[3] = uk_use(sgx, uk_at(sgx, 0xd0d0));
	pds[4] = 0x200;
	pds[6] = uk_use(sgx, uk_at(sgx, 0x4340));
	pds[7] = uk_use(sgx, uk_at(sgx, 0xac50));
	pds[8] = 1;
	pds[9] = 0;
	pds[10] = uk_use(sgx, uk_at(sgx, 0x1470));
	pds = b[B_PDS_6F8].cpu;
	pds[0] = 0;
	pds[1] = 0x200;
	pds[2] = 0;
	pds[3] = 0x8000f;
	pds[4] = uk_use(sgx, uk_at(sgx, 0xd3f0));
	pds[5] = 1;
	pds[6] = 0x240100;
	pds[7] = 0x420000;
	pds[8] = uk_use(sgx, uk_at(sgx, 0x4510));
	pds[9] = 1;
	pds[12] = uk_use(sgx, uk_at(sgx, 0x11190));
	pds[13] = 1;
	pds[16] = uk_use(sgx, uk_at(sgx, 0xad20));
	pds[17] = 1;
	pds = b[B_PDS_704].cpu;
	pds[0] = 0;
	pds[1] = 0x100;
	pds[2] = 0;
	pds[4] = b[B_740].va;
	pds[5] = 0x200;
	pds[8] = uk_use(sgx, b[B_CODE2].va + 0x30) | 0x8000000;
	pds[9] = 1;

	/* The blob's tables, linked up (0x80bfadde-0x80bfae20). */
	t = b[B_TAB_774].cpu;
	t[0] |= b[B_TAB_784].va >> 4;
	t[5] |= (b[B_TAB_784].va + 0x50) >> 4;
	t[7] |= (b[B_TAB_784].va + 0xa0) >> 4;
	t[3] |= b[B_IDX_77C].va;
	t = b[B_TAB_784].cpu;
	t[0x20 / 4] = 0x1000001;
	t[0x70 / 4] = 0x1000101;
	t[0xc0 / 4] = 0x1000231;

	/* The block the microkernel finds through the LIMM at +0x18: the other
	 * buffers and the page directory (0x80bfa898-).  The timing and duty
	 * cycle parameters iOS puts at +0xb0..+0xd8 come from ADT properties;
	 * they stay zero here, but for the 0.8 iOS always writes. */
	t = b[B_740].cpu;
	t[0] = b[B_740].va;
	t[1] = b[B_HOST].va;
	t[2] = b[B_758].va;
	t[0x14 / 4] = 2;
	/* iOS's defaults when the ADT has no sgx-duty-* / sgx-*-scale /
	 * sgx-ticks-per-timer properties, which this one has not
	 * (SGXDriver543::start 0x80bf1e32-, copied here at 0x80bfa908-). */
	t[0xb0 / 4] = 0x3aba40d9;	/* this+0x84c */
	t[0xb4 / 4] = 0x44af0000;	/* this+0x850, 1400.0 */
	t[0xb8 / 4] = 0x3f628c7a;	/* this+0x854 */
	t[0xbc / 4] = 0x42451141;	/* this+0x844 */
	t[0xc0 / 4] = 0x41c2f9f9;	/* this+0x840 */
	t[0xc4 / 4] = 0x428c79f8;	/* this+0x83c */
	t[0xc8 / 4] = 0x3a3b3ee7;	/* 1 / 1400.0 */
	t[0xcc / 4] = 0x3f4ccccd;
	t[0xd0 / 4] = 0x3f7f9724;	/* this+0x858 */
	t[0xd4 / 4] = 0x3ad1b717;	/* this+0x85c */
	t[0xe0 / 4] = 0x10;
	t[0xf4 / 4] = b[B_750].va;
	t[0xf8 / 4] = lower_32_bits(sgx->pd_dma);
	t[0x154 / 4] = b[B_768].va;

	/* The transfer queue's hardware context (0x80bfd074): valid, the
	 * channel's number (this+0x34, set by the base class; 0 here), the
	 * page directory, its CCB and the CCB's control words. */
	t = b[B_TQ_CTX].cpu;
	t[0] = 1;
	t[1] = 0;
	t[2] = lower_32_bits(sgx->pd_dma);
	t[3] = b[B_TQ_CCB].va;
	t[4] = b[B_TQ_CTL].va;

	/* The render queue's context: the same, plus word 6 = the parameter
	 * buffer descriptor ("rkick" sets it). */
	t = b[B_R_CTX].cpu;
	t[0] = 1;
	t[1] = 0;
	t[2] = lower_32_bits(sgx->pd_dma);
	t[3] = b[B_R_CCB].va;
	t[4] = b[B_R_CTL].va;

	/* Host control parameters (0x80bfa96c-0x80bfaa12).  The microkernel's
	 * timer period is "hclk" / 1000 -- ticks per millisecond -- and the
	 * lockup check runs every 16 periods; active power management and duty
	 * management stay off (sample rate 0, enable byte 0). */
	t = b[B_HOST].cpu;
	t[HOST_HWR_SAMPLE_RATE] = 0x10;
	t[HOST_UK_TIMER_CLOCK] = SGX_CLOCK_KHZ;
	t[0x98 / 4] = 0x44af2000;	/* this+0x848, 1401.0 */
	t[0x9c / 4] = 0x44af2000;

	/* Everything above is in write-combined memory; it has to be out
	 * before the GPU is told to look. */
	wmb();
}

/* The SGX554's loader and setup (kext 0x80b8ae58 .. 0x80b8c08a), as for the
 * SGX543 above.  What the microkernel needs from the host is the same list
 * with fewer entries: seven LIMMs instead of sixteen, six PDS programs, the
 * control block, no tables. */
static void sgx_uk_fill_554(struct apple_sgx *sgx, const u8 *data, const u8 *cnst)
{
	struct sgx_buf *b = sgx->buf;
	u32 *code = b[B_CODE].cpu, *uk = code + UK_START / 4;
	u32 *pds, *t, i;

	for (i = 0; i < B_NUM; i++) {
		const struct sgx_buf_desc *d = &sgx_buf_descs_554[i];

		memset(b[i].cpu, 0, b[i].size);
		if (d->src == SRC_DATA)
			memcpy(b[i].cpu, data + d->off, d->size);
		else if (d->src == SRC_CONST)
			memcpy(b[i].cpu, cnst + d->off, d->size);
	}
	memcpy(code, data + UK554_BOOT_OFF, UK554_BOOT_SIZE);
	memcpy(uk, data + UK554_CODE_OFF, UK554_CODE_SIZE);

	/* The LIMMs (0x80b8b79e-0x80b8ba14, 0x80b8bec2-0x80b8bfbe). */
	uk_set_limm(uk + 0x0000 / 4, 0x01001000);
	uk_set_limm(uk + 0x0010 / 4, b[B_PDS_6E0].va >> 4);
	uk_set_limm(uk + 0x0018 / 4, b[B_740].va);
	uk_set_limm(uk + 0x0058 / 4, 0x00800900);
	uk_set_limm(uk + 0x0060 / 4, b[B_PDS_6E8].va >> 4);
	uk_set_limm(uk + 0x00c0 / 4, b[B_PDS_6F0].va & ~0xfu);
	uk_set_limm(uk + 0x00d0 / 4, 6);
	uk_set_limm(uk + 0x7ce8 / 4, 0x02800900);
	uk_set_limm(uk + 0x7d00 / 4, b[B_PDS_6F8].va >> 4);
	uk_set_limm(uk + 0x8418 / 4, 0x02800900);
	uk_set_limm(uk + 0x8430 / 4, b[B_PDS_6F8].va >> 4);

	/* The boot program: core 0 continues in the microkernel, the others in
	 * the second code buffer (0x80b8c034, 0x80b8c06c). */
	code[0x60 / 4] |= ((UK_START + 0x9a80) >> 3) & 0xfffff;
	code[0x140 / 4] |= ((b[B_CODE2].va + 0x70 - b[B_CODE].va) >> 3) & 0xfffff;

	/* The PDS programs (0x80b8bd32-0x80b8bffe). */
	pds = b[B_PDS_6D8].cpu;
	pds[0] = uk_use(sgx, uk_at(sgx, 0));
	pds[1] = 1;
	pds[2] = 0;
	pds = b[B_PDS_6E0].cpu;
	pds[0] = b[B_740].va;
	pds[1] = 0x3f;
	pds[2] = 0;
	pds[4] = uk_use(sgx, uk_at(sgx, 0x90));
	pds[5] = 1;
	pds = b[B_PDS_6E8].cpu;
	pds[0] = uk_use(sgx, uk_at(sgx, 0xa0));
	pds[1] = 1;
	pds[2] = 0;
	pds = b[B_PDS_6F0].cpu;
	pds[0] = 0;
	pds[1] = 0x100;
	pds[2] = uk_use(sgx, uk_at(sgx, 0x10640));
	pds[3] = uk_use(sgx, uk_at(sgx, 0xca90));
	pds[4] = 0x200;
	pds[6] = uk_use(sgx, uk_at(sgx, 0x3dd0));
	pds[7] = uk_use(sgx, uk_at(sgx, 0xa9b0));
	pds[8] = 1;
	pds[9] = 0;
	pds[10] = uk_use(sgx, uk_at(sgx, 0xf50));
	pds = b[B_PDS_6F8].cpu;
	pds[0] = 0;
	pds[1] = 0x200;
	pds[2] = 0;
	pds[3] = 0x8000f;
	pds[4] = uk_use(sgx, uk_at(sgx, 0xcdb0));
	pds[5] = 1;
	pds[6] = 0x240100;
	pds[7] = 0x420000;
	pds[8] = uk_use(sgx, uk_at(sgx, 0x3fa0));
	pds[9] = 1;
	pds[12] = uk_use(sgx, uk_at(sgx, 0x107f0));
	pds[13] = 1;
	pds[16] = uk_use(sgx, uk_at(sgx, 0xaa80));
	pds[17] = 1;
	pds = b[B_PDS_704].cpu;
	pds[0] = 0;
	pds[1] = 0x100;
	pds[2] = 0;
	pds[4] = b[B_740].va;
	pds[5] = 0x200;
	pds[8] = uk_use(sgx, b[B_CODE2].va + 0x30) | 0x8000000;
	pds[9] = 1;

	/* The control block (0x80b8bb50-0x80b8bc3e): the 543's, 8 bytes
	 * shorter from 0xac on, plus the ticks-per-timer word.  The
	 * duty-cycle values are iOS's defaults for an ADT without them. */
	t = b[B_740].cpu;
	t[0] = b[B_740].va;
	t[1] = b[B_HOST].va;
	t[2] = b[B_758].va;
	t[0x14 / 4] = 2;
	t[0xac / 4] = 0x3aba40d9;
	t[0xb0 / 4] = 0x44af0000;	/* 1400.0 */
	t[0xb4 / 4] = 0x3f628c7a;
	t[0xb8 / 4] = 0x42451141;
	t[0xbc / 4] = 0x41c2f9f9;
	t[0xc0 / 4] = 0x428c79f8;
	t[0xc4 / 4] = 0x3a3b3ee7;	/* 1 / 1400.0 */
	t[0xc8 / 4] = 0x3f4ccccd;
	t[0xcc / 4] = 0x3f7f9724;
	t[0xd0 / 4] = 0x3ad1b717;
	t[0xd4 / 4] = 0x3e80;		/* sgx-ticks-per-timer */
	t[0xdc / 4] = 0x10;
	t[0xf0 / 4] = b[B_750].va;
	t[0xf4 / 4] = lower_32_bits(sgx->pd_dma);
	t[0x14c / 4] = b[B_768].va;

	/* The queues' contexts, as for the 543 (the 554's are not decoded). */
	t = b[B_TQ_CTX].cpu;
	t[0] = 1;
	t[1] = 0;
	t[2] = lower_32_bits(sgx->pd_dma);
	t[3] = b[B_TQ_CCB].va;
	t[4] = b[B_TQ_CTL].va;
	t = b[B_R_CTX].cpu;
	t[0] = 1;
	t[1] = 0;
	t[2] = lower_32_bits(sgx->pd_dma);
	t[3] = b[B_R_CCB].va;
	t[4] = b[B_R_CTL].va;

	/* Host control (0x80b8bc3a-0x80b8bce8). */
	t = b[B_HOST].cpu;
	t[HOST_HWR_SAMPLE_RATE] = 0x10;
	t[HOST_UK_TIMER_CLOCK] = SGX_CLOCK_KHZ;
	t[0x98 / 4] = 0x44af2000;
	t[0x9c / 4] = 0x44af2000;

	wmb();
}

static void sgx_uk_regs(struct apple_sgx *sgx)
{
	struct sgx_buf *b = sgx->buf;
	unsigned int n;
	int i;

	/* The BIF: one page directory for every requestor, then the MMU on
	 * (initSGX 0x80bf3ac6-0x80bf3b7a). */
	sgx_write(sgx, SGX_BCAST + SGX_BIF_CTRL, 0);
	udelay(10);
	sgx_write(sgx, SGX_BCAST + SGX_BIF_BANK0, 0x77077);
	sgx_write(sgx, SGX_BCAST + SGX_BIF_BANK1, 0);
	sgx_write(sgx, SGX_BCAST + SGX_BIF_BANK_SET, 0);
	for (i = 0; i < 8; i++)
		sgx_write(sgx, SGX_BCAST + SGX_BIF_DIR_LIST_BASE(i),
			  lower_32_bits(sgx->pd_dma));
	/* Tiled windows, as the DDK lays the register out (sgx543defs.h):
	 * first MiB in 11:0, last in 23:12, configuration in 27:24.  0xb is
	 * stride 4096 -- measured on 2026-10-04: within each 64 KiB, address
	 * bits 11:8 and 15:12 trade places, 256-byte x 16-line tiles -- and
	 * 0xc presumably 8192.  The render node keeps its buffers out of
	 * them (apple_sgx.h). */
	sgx_write(sgx, SGX_BCAST + SGX_BIF_TILE1, 0xbeffe00);	/* 0xe0000000-0xefffffff */
	sgx_write(sgx, SGX_BCAST + SGX_BIF_TILE2, 0xcffff00);	/* 0xf0000000-0xffffffff */
	sgx_write(sgx, SGX_BCAST + SGX_BIF_CTRL_INVAL, 8);
	sgx_write(sgx, SGX_MASTER_BIF_MMU_CTRL, 2);
	for (n = 0; n < sgx->ncores; n++)
		sgx_write(sgx, SGX_CORE(n) + SGX_BIF_MMU_CTRL, 2);
	sgx_write(sgx, SGX_MASTER_BIF_CTRL, 0);
	udelay(10);

	/* The rest, in iOS's order (0x80bf3b7e-0x80bf3c6a); names unknown
	 * for most. */
	sgx_write(sgx, SGX_BCAST + 0xa58, 0);
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_TIMER, 0);
	sgx_write(sgx, SGX_BCAST + SGX_POWER, 0);
	sgx_write(sgx, SGX_BCAST + 0xa7c, 0);
	sgx_write(sgx, SGX_BCAST + 0xa80, 0);
	sgx_write(sgx, SGX_BCAST + 0xa00, 0x7c000);
	sgx_write(sgx, SGX_BCAST + 0xabc, 0x4c);
	sgx_write(sgx, SGX_BCAST + 0xaa0, 0x7fffffff);
	sgx_write(sgx, SGX_BCAST + 0x818, 0);
	sgx_write(sgx, SGX_BCAST + 0x804, sgx->model == 554 ? 0xc00 : 0x5e0);
	sgx_write(sgx, SGX_BCAST + 0x814, 0xffff);
	sgx_write(sgx, SGX_BCAST + 0xa74, sgx->model == 554 ? 0x11a08200 : 0x0da08200);
	if (sgx->model == 554)
		sgx_write(sgx, SGX_BCAST + 0xab8, 0);
	sgx_write(sgx, SGX_BCAST + 0xb30, 0x100);
	sgx_write(sgx, SGX_MASTER_REG_4808, 4);
	sgx_write(sgx, SGX_MASTER_REG_4144, 1000);
	sgx_write(sgx, SGX_MASTER_REG_414C, 0);
	for (n = 0; n < sgx->ncores; n++) {
		sgx_write(sgx, SGX_CORE(n) + SGX_BOOT_ENTRY,
			  (sgx->model == 554 ? (n ? UK554_ENTRY_OTHERS : UK554_ENTRY_CORE0) :
			   (n ? UK_ENTRY_OTHERS : UK_ENTRY_CORE0)) >> 3);
		sgx_write(sgx, SGX_CORE(n) + SGX_BOOT_ENTRY + 0x14, 0);
	}

	/* Events, code bases, the event PDS programs (0x80bf3d98-0x80bf3eac). */
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_HOST_CLEAR, ~0u);
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_HOST_CLEAR2, ~0u);
	sgx_write(sgx, SGX_BCAST + SGX_REG_140, ~0u);
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_HOST_ENABLE, 0x4000);
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_HOST_ENABLE2, 0);
	sgx_write(sgx, SGX_BCAST + SGX_REG_13C, 0);
	for (i = 2; i <= 14; i++)
		sgx_write(sgx, SGX_BCAST + SGX_USE_CODE_BASE(i), 0);
	sgx_write(sgx, SGX_BCAST + SGX_USE_CODE_BASE(0),
		  0x0c000000 | (b[B_CODE].va >> 6));
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_PDS_EXEC, b[B_PDS_704].va & ~0xfu);
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_PDS_DATA, 3);
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_PDS_INFO, 0x12001);
	sgx_write(sgx, SGX_CORE(0) + SGX_EVENT_PDS_EXEC, b[B_PDS_6D8].va & ~0xfu);
	sgx_write(sgx, SGX_CORE(0) + SGX_EVENT_PDS_DATA, 1);
	sgx_write(sgx, SGX_CORE(0) + SGX_EVENT_PDS_INFO, 0x12001);
	if (sgx->model != 554)
		sgx_write(sgx, SGX_BCAST + SGX_USE_CODE_BASE(1), b[B_TAB_78C].va >> 6);
	sgx_write(sgx, SGX_BCAST + SGX_EVENT_KICKER, b[B_KICKER].va);
	sgx_write(sgx, SGX_BCAST + 0x630, 2);
	sgx_write(sgx, SGX_CORE(0) + 0xa58, 0x2200c000);
	sgx_write(sgx, SGX_MASTER_REG_4A58, 0x0804300f);
}

static int sgx_boot_ukernel(struct apple_sgx *sgx)
{
	const struct firmware *fw;
	const struct sgx_fw_header *h;
	u32 *host, val;
	unsigned int n;
	int ret;

	const bool mp4 = sgx->model == 554;
	const char *fw_name = mp4 ? SGX554_FW_NAME : SGX_FW_NAME;
	const u32 data_size = mp4 ? SGX554_FW_DATA_SIZE : SGX_FW_DATA_SIZE;
	const u32 const_size = mp4 ? SGX554_FW_CONST_SIZE : SGX_FW_CONST_SIZE;

	ret = request_firmware(&fw, fw_name, sgx->dev);
	if (ret) {
		dev_err(sgx->dev, "no %s (./cascadia firmware): %d\n",
			fw_name, ret);
		return ret;
	}
	h = (const void *)fw->data;
	if (fw->size < sizeof(*h) || memcmp(h->magic, mp4 ? "SGX554FW" : "SGX543FW", 8) ||
	    le32_to_cpu(h->version) != 1 ||
	    le32_to_cpu(h->data_size) != data_size ||
	    le32_to_cpu(h->const_size) != const_size ||
	    le32_to_cpu(h->data_off) + data_size > fw->size ||
	    le32_to_cpu(h->const_off) + const_size > fw->size ||
	    strncmp(h->build, "12H321", sizeof(h->build))) {
		dev_err(sgx->dev, "%s is not the 12H321 microkernel\n", fw_name);
		ret = -EINVAL;
		goto out;
	}

	ret = sgx_bufs_alloc(sgx);
	if (ret) {
		dev_err(sgx->dev, "GPU buffers: %d\n", ret);
		goto out;
	}
	ret = sgx_blt_init(sgx);
	if (ret) {
		dev_err(sgx->dev, "2D engine: %d\n", ret);
		goto out;
	}

	/* Quiet while the GPU is reset under it; back on once it is up. */
	if (sgx->irq_on) {
		disable_irq(sgx->irq);
		sgx->irq_on = false;
	}

	/* From a clean GPU: clocks and master reset again, then load. */
	sgx_init(sgx);
	(mp4 ? sgx_uk_fill_554 : sgx_uk_fill)(sgx, fw->data + le32_to_cpu(h->data_off),
					     fw->data + le32_to_cpu(h->const_off));
	/* sgx_uk_regs() invalidates the MMU's caches (BIF_CTRL_INVAL): what
	 * was mapped until now needs nothing more from the first kick */
	atomic_set(&sgx->mmu_dirty, 0);
	sgx_uk_regs(sgx);

	/* The buffers sit at GPU addresses from 0x80000000, which is also where
	 * this machine's RAM is: a requestor left in MMU bypass (the reset value
	 * of MASTER_BIF_CTRL has VDM, IPF and DPM in bypass, bits 17-19) would
	 * write straight into the kernel.  So nothing is kicked unless the MMU
	 * is on for everyone. */
	for (n = 0; n <= sgx->ncores; n++) {
		u32 off = n ? SGX_CORE(n - 1) + SGX_BIF_CTRL : SGX_MASTER_BIF_CTRL;

		val = sgx_read(sgx, off);
		if (val & GENMASK(31, 16)) {
			dev_err(sgx->dev, "MMU bypass still on (+0x%05x = 0x%08x), not starting\n",
				off, val);
			ret = -EIO;
			goto out;
		}
	}
	dev_info(sgx->dev, "starting the microkernel: code at GPU 0x%08x, page directory %pad\n",
		 sgx->buf[B_CODE].va, &sgx->pd_dma);

	/* The handshake: host-control word 0 cleared, the kick count bumped,
	 * core 0 kicked; the microkernel sets bit 0 when it is up
	 * (0x80bf3eae-0x80bf3f08). */
	host = sgx->buf[B_HOST].cpu;
	WRITE_ONCE(host[0], 0);
	WRITE_ONCE(sgx->buf[B_KICKER].cpu[0], 1);
	wmb();
	sgx_write(sgx, SGX_CORE(0) + SGX_EVENT_KICK, 1);

	ret = read_poll_timeout(READ_ONCE, val, val & 1, 100, 500000, false,
				host[0]);
	if (ret) {
		dev_err(sgx->dev, "microkernel did not answer: host[0] 0x%08x, "
			"core0 EVENT_STATUS 0x%08x BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x, "
			"master BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x\n",
			READ_ONCE(host[0]),
			sgx_read(sgx, SGX_CORE(0) + SGX_EVENT_STATUS),
			sgx_read(sgx, SGX_CORE(0) + SGX_BIF_INT_STAT),
			sgx_read(sgx, SGX_CORE(0) + SGX_BIF_FAULT),
			sgx_read(sgx, SGX_MASTER_BIF_INT_STAT),
			sgx_read(sgx, SGX_MASTER_BIF_FAULT));
		ret = -ETIMEDOUT;
	} else {
		dev_info(sgx->dev, "microkernel is up: host[0] 0x%08x\n",
			 READ_ONCE(host[0]));
		/* The code base the render node's programs are relative to:
		 * the two iOS's GL driver uses (its are 0, code at 0x1000).
		 * Set once the microkernel runs, as sgx2d's packs did. */
		sgx_write(sgx, SGX_BCAST + SGX_USE_CODE_BASE(3), SGX_CODE_BASE >> 6);
		sgx_write(sgx, SGX_BCAST + SGX_USE_CODE_BASE(5), SGX_CODE_BASE >> 6);
		if (use_irq && sgx->irq > 0) {
			sgx->irq_run = 0;
			sgx->irq_on = true;
			enable_irq(sgx->irq);
			dev_info(sgx->dev, "interrupt %d on\n", sgx->irq);
		}
	}
out:
	release_firmware(fw);
	return ret;
}

/* The microkernel signals the host with SW_EVENT (EVENT_HOST_ENABLE is
 * 0x4000, as initSGX sets it).  iOS's handler (0x80bf2168) reads
 * EVENT_STATUS in the broadcast bank and clears through EVENT_HOST_CLEAR
 * with MASTER_INTERRUPT (bit 31) added, as the DDK's SGX_ISRHandler does.
 * Bank 0 reads hung the bus during bring-up (before the cores had clocks),
 * so this reads each core's own bank instead and clears it there.  If the
 * source is somewhere else, the line would never drop: after
 * SGX_IRQ_STORM unhandled interrupts in a row it is switched off. */
static irqreturn_t sgx_irq_handler(int irq, void *data)
{
	struct apple_sgx *sgx = data;
	bool handled = false, cleared = true;
	unsigned int n;

	for (n = 0; n < sgx->ncores; n++) {
		u32 base = SGX_CORE(n), st;

		st = sgx_read(sgx, base + SGX_EVENT_STATUS) &
		     sgx_read(sgx, base + SGX_EVENT_HOST_ENABLE);
		if (!st)
			continue;
		sgx_write(sgx, base + SGX_EVENT_HOST_CLEAR, st | BIT(31));
		sgx->irq_events[n] |= st;
		handled = true;
		if (sgx_read(sgx, base + SGX_EVENT_STATUS) & st)
			cleared = false;
	}
	if (!handled)
		sgx->irq_unhandled++;
	/* No event found, or one that does not clear: either way the line
	 * would stay up forever. */
	if (!handled || !cleared) {
		if (++sgx->irq_run >= SGX_IRQ_STORM) {
			disable_irq_nosync(irq);
			sgx->irq_on = false;
			dev_err(sgx->dev, "interrupt: %u in a row %s, switched off\n",
				sgx->irq_run, handled ? "with an event that does not clear" :
				"with no core event");
		}
		if (!handled)
			return IRQ_NONE;
	} else {
		sgx->irq_run = 0;
	}
	sgx->irq_count++;
	if (sgx->bufs_ready)
		sgx->irq_host_flags =
			READ_ONCE(sgx->buf[B_HOST].cpu[HOST_INTERRUPT_FLAGS]);
	return IRQ_HANDLED;
}

/* One command through the kernel CCB, the way 0x80bfb104 does it, then wait
 * for the microkernel to take it (its read offset reaches ours). */
static int sgx_send_cmd(struct apple_sgx *sgx, enum sgx_cmd_type type,
			u32 cache_control, u32 data0, u32 data1)
{
	u32 *ctl = sgx->buf[B_758].cpu, *kicker = sgx->buf[B_KICKER].cpu;
	struct sgx_ccb_cmd *cmd;
	u32 wo, ro, val;
	ktime_t start;
	int ret;

	unsigned long flags;

	if (sgx->boot_result != 1)
		return -ENODEV;
	spin_lock_irqsave(&sgx->ccb_lock, flags);
	wo = READ_ONCE(ctl[0]);
	ro = READ_ONCE(ctl[1]);
	if (wo >= SGX_CCB_SIZE || ro >= SGX_CCB_SIZE) {
		spin_unlock_irqrestore(&sgx->ccb_lock, flags);
		dev_err(sgx->dev, "CCB offsets out of range: write %u read %u\n",
			wo, ro);
		return -EIO;
	}
	if (((wo + 1) & (SGX_CCB_SIZE - 1)) == ro) {
		spin_unlock_irqrestore(&sgx->ccb_lock, flags);
		return -EBUSY;
	}

	cmd = (struct sgx_ccb_cmd *)sgx->buf[B_750].cpu + wo;
	memset(cmd, 0, sizeof(*cmd));
	cmd->service = (UK_START + sgx_handler(sgx, type)->off) >> 3;
	cmd->cache_control = cache_control;
	cmd->data[0] = data0;
	cmd->data[1] = data1;
	wmb();

	wo = (wo + 1) & (SGX_CCB_SIZE - 1);
	WRITE_ONCE(ctl[0], wo);
	WRITE_ONCE(kicker[0], (READ_ONCE(kicker[0]) + 1) & 0xff);
	wmb();
	start = ktime_get();
	sgx_write(sgx, SGX_CORE(0) + SGX_EVENT_KICK, 1);

	/* taken in tens of microseconds; never sleeps (fbcon) */
	ret = read_poll_timeout_atomic(READ_ONCE, val, val == wo, 1, 500000, false,
				       ctl[1]);
	spin_unlock_irqrestore(&sgx->ccb_lock, flags);
	if (!sgx->quiet || ret)
	dev_info(sgx->dev,
		 "command %s (cc 0x%x, data 0x%x 0x%x): %s after %lld us, CCB write %u read %u, "
		 "core0 EVENT_STATUS 0x%08x\n",
		 sgx_handler(sgx, type)->name, cache_control, data0, data1,
		 ret ? "NOT TAKEN" : "taken",
		 ktime_us_delta(ktime_get(), start), wo, READ_ONCE(ctl[1]),
		 sgx_read(sgx, SGX_CORE(0) + SGX_EVENT_STATUS));
	return ret;
}

/* POWER, and for power-off and idle the answer in the power status
 * (deinitSGX 0x80bf4048, the DDK's SGXPrePowerState).  After a power-off
 * the microkernel has stopped; only a new boot starts it again. */
static int sgx_power_cmd(struct apple_sgx *sgx, u32 powercmd)
{
	u32 *host = sgx->buf[B_HOST].cpu, done = 0, val;
	int ret;

	if (powercmd == SGX_POWERCMD_POWEROFF)
		done = SGX_POWMAN_POWEROFF_COMPLETE;
	else if (powercmd == SGX_POWERCMD_IDLE)
		done = SGX_POWMAN_IDLE_COMPLETE;
	else if (powercmd != SGX_POWERCMD_RESUME)
		return -EINVAL;

	ret = sgx_send_cmd(sgx, SGX_CMD_POWER, 0, 0, powercmd);
	if (ret || !done)
		return ret;
	ret = read_poll_timeout(READ_ONCE, val, val & done, 10, 500000, false,
				host[HOST_POWER_STATUS]);
	dev_info(sgx->dev, "power status 0x%08x: %s\n", val,
		 ret ? "no answer" : powercmd == SGX_POWERCMD_POWEROFF ?
		 "powered off" : "idle");
	if (ret)
		return ret;
	/* iOS keeps NO_WORK and clears the status for the next request. */
	WRITE_ONCE(host[HOST_POWER_STATUS], 0);
	wmb();
	if (powercmd == SGX_POWERCMD_POWEROFF)
		sgx->boot_result = 0;
	return 0;
}

/* A transfer command, as IMGSGXTQChannel builds it (0x80bfd19c): 0x140
 * bytes in the channel's CCB, whose write offset counts bytes.  From the
 * GL payload (type 2, 0x7c bytes) come the register words at +0x00..+0x43
 * and +0x78..+0x9f; the kernel adds +0xa0 the size, +0xa4 a word the payload
 * must leave 0 (validateTransferCommand, 0x80bf6508) -- by elimination the
 * DDK's SGXMKIF_TQFLAGS_* --, +0xa8 from the command descriptor, and:
 *
 *   +0xac/+0xb0   {address, value}: written by the microkernel when the
 *                 command is done
 *   +0xb4         number of dependencies, then from +0xb8 {address, value}
 *                 pairs: the command waits until (s32)(*address - value) >= 0
 *   +0x108        0x1800000
 *
 * (Both measured: a dependency that is not met stalls the queue until the
 * word changes AND the microkernel is kicked again; it does not poll.)
 * Then TRANSFER goes through the kernel CCB with Data[1] = the hardware
 * context, whose word 0 the microkernel clears when the queue is empty.
 *
 * "tq FLAGS VAL" sends one with no register words and no dependencies, its
 * completion written to the scratch buffer, and waits for VAL there.  With
 * FLAGS = 0x20 (DUMMYTRANSFER in the DDK: "uKernel only updates syncobjects
 * / status values") that is all the microkernel does. */
#define SGX_TQ_CMD_SIZE			0x140
#define SGX_TQ_CCB_SIZE			0x10000

/* Where the kernel's words sit in a transfer command.  The SGX554's has 12
 * more bytes of register words before them (kext 0x80b8e27c; measured: the
 * microkernel takes its size from +0xac, completes through the pair at
 * +0xb8/+0xbc, and its dependency count is at +0xc0), and the tail is at
 * +0x118. */
struct sgx_tq_layout { u16 size, flags, done, tail; };
static const struct sgx_tq_layout tq543 = { 0xa0, 0xa4, 0xac, 0x108 };
static const struct sgx_tq_layout tq554 = { 0xac, 0xb0, 0xb8, 0x118 };

static const struct sgx_tq_layout *sgx_tq(const struct apple_sgx *sgx)
{
	return sgx->model == 554 ? &tq554 : &tq543;
}

/* A TA command: 0x120 bytes for this SGX (rgen.py's CMD_SIZE); the render
 * node takes up to SGX_R_CMD_MAX (apple_sgx_drm.h's APPLE_SGX_TA_CMD_*). */
#define SGX_R_CMD_MIN			0x11c
#define SGX_R_CMD_MAX			0x200

static int sgx_tq_cmd(struct apple_sgx *sgx, u32 flags, u32 val)
{
	u32 *ctl = sgx->buf[B_TQ_CTL].cpu, *scratch = sgx->buf[B_SCRATCH].cpu;
	u32 sva = sgx->buf[B_SCRATCH].va, *ctx = sgx->buf[B_TQ_CTX].cpu;
	u32 wo, *cmd, got;
	int ret;

	if (sgx->boot_result != 1)
		return -ENODEV;
	wo = READ_ONCE(ctl[0]);
	if (wo + SGX_TQ_CMD_SIZE > SGX_TQ_CCB_SIZE)
		return -ENOSPC;		/* no wrap-around; boot again */

	cmd = sgx->buf[B_TQ_CCB].cpu + wo / 4;
	memset(cmd, 0, SGX_TQ_CMD_SIZE);
	cmd[sgx_tq(sgx)->size / 4] = SGX_TQ_CMD_SIZE;
	cmd[sgx_tq(sgx)->flags / 4] = flags;
	cmd[sgx_tq(sgx)->done / 4] = sva;
	cmd[sgx_tq(sgx)->done / 4 + 1] = val;
	cmd[sgx_tq(sgx)->tail / 4] = 0x01800000;
	WRITE_ONCE(scratch[0], 0);
	wmb();
	WRITE_ONCE(ctl[0], wo + SGX_TQ_CMD_SIZE);
	WRITE_ONCE(ctx[0], 1);
	wmb();

	ret = sgx_send_cmd(sgx, SGX_CMD_TRANSFER, tq_cc, 0, sgx->buf[B_TQ_CTX].va);
	if (ret)
		return ret;
	ret = read_poll_timeout(READ_ONCE, got, got == val, 10, 500000, false,
				scratch[0]);
	dev_info(sgx->dev,
		 "transfer (flags 0x%x): scratch 0x%08x 0x%08x (%s), tq write 0x%x read 0x%x ctx 0x%x, "
		 "BIF_FAULT core0 0x%08x master 0x%08x, host lockups %u assert 0x%08x\n",
		 flags, READ_ONCE(scratch[0]), READ_ONCE(scratch[1]),
		 ret ? "NOT WRITTEN" : "written", READ_ONCE(ctl[0]), READ_ONCE(ctl[1]),
		 READ_ONCE(ctx[0]),
		 sgx_read(sgx, SGX_CORE(0) + SGX_BIF_FAULT),
		 sgx_read(sgx, SGX_MASTER_BIF_FAULT),
		 READ_ONCE(sgx->buf[B_HOST].cpu[HOST_UK_LOCKUPS]),
		 READ_ONCE(sgx->buf[B_HOST].cpu[HOST_ASSERT_FAIL]));
	return ret;
}

/* ---- replay tools: memory at chosen GPU addresses ------------------------ */

static void sgx_extra_free(void *data)
{
	struct sgx_buf *b = data;
	unsigned int i, n = b->size >> PAGE_SHIFT;

	if (b->cpu)
		vunmap(b->cpu);
	for (i = 0; i < n && b->pages[i]; i++) {
		if (b->page_dma[i])
			dma_unmap_page(b->dev, b->page_dma[i], PAGE_SIZE, DMA_BIDIRECTIONAL);
		__free_page(b->pages[i]);
	}
	kvfree(b->pages);
	kvfree(b->page_dma);
}

/* "map VA SIZE": fresh zeroed memory at GPU address VA, cache-consistent
 * like the shared buffers but without EDMPROTECT: on an EDM-protected page
 * only the microkernel may write, and the pixel back end's write of a
 * render target faults (BIF_INT_STAT 0x000b0020).  Mappings stay until
 * reboot; the next microkernel boot invalidates the MMU's caches, so map
 * first and boot after.
 *
 * The memory comes page by page: the GPU's MMU maps every page on its own,
 * so nothing here needs to be contiguous (the CMA pool is only 64 MiB, and
 * textures and the parameter buffer want more).  The CPU sees the pages
 * through one write-combining mapping, as it does dma_alloc_coherent
 * memory; the pages are cleaned out of the cache when they are mapped for
 * the device and never touched cached again. */
static int sgx_map_extra(struct apple_sgx *sgx, u32 va, u32 size)
{
	struct sgx_buf *b;
	unsigned int i, n;
	int i2, ret;

	if (!sgx->bufs_ready)
		return -ENODEV;
	size = ALIGN(size, SGX_PAGE_SIZE);
	if ((va & (SGX_PAGE_SIZE - 1)) || !size || va + size < va ||
	    (va < sgx->va_next && va + size > SGX_VA_BASE))
		return -EINVAL;
	for (i2 = 0; i2 < sgx->nextra; i2++)
		if (va < sgx->extra[i2].va + sgx->extra[i2].size &&
		    va + size > sgx->extra[i2].va)
			return -EEXIST;
	if (sgx->nextra == ARRAY_SIZE(sgx->extra))
		return -ENOSPC;
	/* the render node's buffers live in the same address space */
	ret = apple_sgx_drm_reserve(sgx, sgx->nextra, va, size);
	if (ret)
		return ret;
	b = &sgx->extra[sgx->nextra];
	memset(b, 0, sizeof(*b));
	b->size = size;
	b->dev = sgx->dev;
	n = size >> PAGE_SHIFT;
	b->pages = kvcalloc(n, sizeof(*b->pages), GFP_KERNEL);
	b->page_dma = kvcalloc(n, sizeof(*b->page_dma), GFP_KERNEL);
	if (!b->pages || !b->page_dma) {
		kvfree(b->pages);
		kvfree(b->page_dma);
		apple_sgx_drm_unreserve(sgx, sgx->nextra);
		return -ENOMEM;
	}
	ret = devm_add_action_or_reset(sgx->dev, sgx_extra_free, b);
	if (ret) {
		apple_sgx_drm_unreserve(sgx, sgx->nextra);
		return ret;
	}
	for (i = 0; i < n; i++) {
		dma_addr_t dma;

		ret = -ENOMEM;
		b->pages[i] = alloc_page(GFP_KERNEL | __GFP_ZERO);
		if (!b->pages[i])
			goto fail;
		dma = dma_map_page(sgx->dev, b->pages[i], 0, PAGE_SIZE, DMA_BIDIRECTIONAL);
		if (dma_mapping_error(sgx->dev, dma))
			goto fail;
		b->page_dma[i] = dma;
		ret = apple_sgx_mmu_map(sgx, va + i * PAGE_SIZE, dma, PAGE_SIZE,
				  SGX_PTE_CACHECONSISTENT);
		if (ret)
			goto fail;
	}
	ret = -ENOMEM;
	b->cpu = vmap(b->pages, n, VM_MAP, pgprot_writecombine(PAGE_KERNEL));
	if (!b->cpu)
		goto fail;
	b->va = va;
	b->dma = b->page_dma[0];
	sgx->nextra++;
	dev_info(sgx->dev, "mapped GPU 0x%08x-0x%08x (%u pages)\n", va, va + size, n);
	return 0;

fail:	/* the PTEs written so far point at pages freed here */
	apple_sgx_mmu_unmap(sgx, va, size);
	devm_release_action(sgx->dev, sgx_extra_free, b);
	apple_sgx_drm_unreserve(sgx, sgx->nextra);
	return ret;
}

/* The CPU side of GPU address va, and how many bytes follow it there. */
static u8 *sgx_va_cpu(struct apple_sgx *sgx, u32 va, size_t *avail)
{
	int i;

	for (i = 0; sgx->bufs_ready && i < B_NUM + sgx->nextra; i++) {
		struct sgx_buf *b = i < B_NUM ? &sgx->buf[i] : &sgx->extra[i - B_NUM];

		if (va >= b->va && va - b->va < b->size) {
			*avail = b->size - (va - b->va);
			return (u8 *)b->cpu + (va - b->va);
		}
	}
	return NULL;
}

/* apple-sgx/mem: the file offset is the GPU address. */
static ssize_t sgx_mem_rw(struct file *file, char __user *ubuf, const char __user *wbuf,
			  size_t len, loff_t *ppos)
{
	struct apple_sgx *sgx = file->private_data;
	size_t done = 0, avail, n;
	u8 *p;

	if (*ppos < 0 || *ppos > U32_MAX)
		return -EINVAL;
	mutex_lock(&sgx->lock);
	while (done < len) {
		p = sgx_va_cpu(sgx, *ppos + done, &avail);
		if (!p)
			break;
		n = min(len - done, avail);
		if (ubuf ? copy_to_user(ubuf + done, p, n) :
			   copy_from_user(p, wbuf + done, n)) {
			mutex_unlock(&sgx->lock);
			return -EFAULT;
		}
		done += n;
	}
	wmb();
	mutex_unlock(&sgx->lock);
	if (!done && len)
		return -EFAULT;		/* nothing mapped there */
	*ppos += done;
	return done;
}

static ssize_t sgx_mem_read(struct file *file, char __user *ubuf, size_t len, loff_t *ppos)
{
	return sgx_mem_rw(file, ubuf, NULL, len, ppos);
}

static ssize_t sgx_mem_write(struct file *file, const char __user *ubuf, size_t len,
			     loff_t *ppos)
{
	return sgx_mem_rw(file, NULL, ubuf, len, ppos);
}

static const struct file_operations sgx_mem_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.read = sgx_mem_read,
	.write = sgx_mem_write,
	.llseek = default_llseek,
};

/* "tqkick": the 0x140-byte command at the transfer CCB's write offset has
 * been put there through apple-sgx/mem; queue it and send TRANSFER.  Waits
 * for scratch word 0 to change (point the completion write there). */
static int sgx_tq_kick(struct apple_sgx *sgx)
{
	u32 *ctl = sgx->buf[B_TQ_CTL].cpu, *ctx = sgx->buf[B_TQ_CTX].cpu;
	u32 *scratch = sgx->buf[B_SCRATCH].cpu, wo, got;
	unsigned int n;
	int ret;

	if (sgx->boot_result != 1)
		return -ENODEV;
	wo = READ_ONCE(ctl[0]);
	if (wo + SGX_TQ_CMD_SIZE > SGX_TQ_CCB_SIZE)
		return -ENOSPC;
	WRITE_ONCE(scratch[0], 0);
	wmb();
	WRITE_ONCE(ctl[0], wo + SGX_TQ_CMD_SIZE);
	WRITE_ONCE(ctx[0], 1);
	wmb();
	ret = sgx_send_cmd(sgx, SGX_CMD_TRANSFER, tq_cc, 0, sgx->buf[B_TQ_CTX].va);
	if (ret)
		return ret;
	ret = read_poll_timeout(READ_ONCE, got, got, 10, 500000, false, scratch[0]);
	dev_info(sgx->dev, "tqkick at 0x%x: scratch 0x%08x (%s), tq read 0x%x ctx 0x%x; "
		 "master BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x\n",
		 wo, READ_ONCE(scratch[0]), ret ? "not done" : "done",
		 READ_ONCE(ctl[1]), READ_ONCE(ctx[0]),
		 sgx_read(sgx, SGX_MASTER_BIF_INT_STAT), sgx_read(sgx, SGX_MASTER_BIF_FAULT));
	for (n = 0; n < sgx->ncores; n++)
		dev_info(sgx->dev, "  core%u EVENT_STATUS 0x%08x BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x\n",
			 n, sgx_read(sgx, SGX_CORE(n) + SGX_EVENT_STATUS),
			 sgx_read(sgx, SGX_CORE(n) + SGX_BIF_INT_STAT),
			 sgx_read(sgx, SGX_CORE(n) + SGX_BIF_FAULT));
	return ret;
}

/* One render into the render queue: the TA command (LEN bytes, word 0 its
 * size) copied into the render CCB, the parameter buffer descriptor PB
 * into the render context (word 6), the context into the render target's
 * "render details" (DETAILS, +0x20 and +0xa4, as 0x80bf7d2a does), the
 * command's completion (+0x64 flag, +0x68 address, +0x6c value) pointed
 * at DONE_VA/SEQ -- written when the TA is done -- and TA sent through the
 * kernel CCB with Data1 = the context.  sgx->lock held.
 *
 * The CCB wraps the way iOS's does: offsets are 16-bit, and a command after
 * which a command as large as any (SGX_R_CMD_MAX) would not fit is
 * stretched to the end, so the next one starts at 0. */
int apple_sgx_render_queue(struct apple_sgx *sgx, const u32 *src, u32 len, u32 pb,
			   u32 *details, u32 done_va, u32 seq, u32 cache_control, u32 *at)
{
	u32 *ctl = sgx->buf[B_R_CTL].cpu, *ctx = sgx->buf[B_R_CTX].cpu;
	u32 cva = sgx->buf[B_R_CTX].va, *cmd, wo, size;
	int ret;

	if (sgx->boot_result != 1)
		return -ENODEV;
	if (len < SGX_R_CMD_MIN || len > SGX_R_CMD_MAX || (len & 7))
		return -EINVAL;
	wo = READ_ONCE(ctl[0]);
	if (wo + len > SGX_TQ_CCB_SIZE)
		return -EIO;		/* the last command did not wrap */
	size = len;
	if (SGX_TQ_CCB_SIZE - wo - len < SGX_R_CMD_MAX)
		size = SGX_TQ_CCB_SIZE - wo;
	if (((READ_ONCE(ctl[1]) + 0xffff - wo) & 0xffff) <= size)
		return -EBUSY;

	if (at)
		*at = wo;
	cmd = sgx->buf[B_R_CCB].cpu + wo / 4;
	memcpy(cmd, src, len);
	memset(cmd + len / 4, 0, size - len);
	cmd[0] = size;
	cmd[0x64 / 4] |= 1;
	cmd[0x68 / 4] = done_va;
	cmd[0x6c / 4] = seq;
	if (sgx->model == 554) {
		/* The 554's details entry (payload w55) is at +0x18, not +0x20:
		 * the entry's first word is the hardware render context, the
		 * microkernel dereferences it at the 3D start (a zero there
		 * is the BIF fault at page 0). */
		details[0x18 / 4] = cva;
		details[0x9c / 4] = cva;
	} else {
		details[0x20 / 4] = cva;
		details[0xa4 / 4] = cva;
	}
	ctx[6] = pb;
	wmb();
	WRITE_ONCE(ctl[0], (wo + size) & (SGX_TQ_CCB_SIZE - 1));
	WRITE_ONCE(ctx[0], 1);
	wmb();
	if (atomic_xchg(&sgx->mmu_dirty, 0))
		cache_control |= mmu_inval_cc;
	sgx->quiet = true;
	ret = sgx_send_cmd(sgx, SGX_CMD_TA, cache_control, 0, cva);
	sgx->quiet = false;
	return ret;
}

/* Whether the render queued at AT is still where it was put: the
 * microkernel has not read it (its read offset is AT) and has not started
 * it (the render details' +0x24, set when the TA starts, is 0). */
bool apple_sgx_render_waiting(struct apple_sgx *sgx, u32 at, const u32 *details)
{
	return READ_ONCE(sgx->buf[B_R_CTL].cpu[1]) == at &&
	       !READ_ONCE(details[(sgx->model == 554 ? 0x1c : 0x24) / 4]);
}

/* TA again for the render queue.  Now and then the microkernel takes the
 * TA command from the kernel CCB and leaves the render it names in the
 * queue -- seen on the first render after a start, about one in three --
 * and nothing makes it look again; iOS too kicks pending work again
 * (0x80bfafe8, after a power-up).  The context is marked as having work,
 * as for the first kick. */
int apple_sgx_render_rekick(struct apple_sgx *sgx)
{
	u32 *ctx = sgx->buf[B_R_CTX].cpu;
	int ret;

	if (sgx->boot_result != 1)
		return -ENODEV;
	WRITE_ONCE(ctx[0], 1);
	wmb();
	sgx->quiet = true;
	ret = sgx_send_cmd(sgx, SGX_CMD_TA, 0, 0, sgx->buf[B_R_CTX].va);
	sgx->quiet = false;
	return ret;
}

/* What the GPU was doing, for a render that did not finish. */
void apple_sgx_report(struct apple_sgx *sgx, const char *why)
{
	unsigned int n;

	if (!sgx->bufs_ready)
		return;
	dev_err(sgx->dev, "%s: r CCB write 0x%x read 0x%x, ctx0 0x%x, lockups %u, "
		"master BIF_INT_STAT 0x%08x BIF_FAULT 0x%08x\n", why,
		READ_ONCE(sgx->buf[B_R_CTL].cpu[0]), READ_ONCE(sgx->buf[B_R_CTL].cpu[1]),
		READ_ONCE(sgx->buf[B_R_CTX].cpu[0]),
		READ_ONCE(sgx->buf[B_HOST].cpu[HOST_UK_LOCKUPS]),
		sgx_read(sgx, SGX_MASTER_BIF_INT_STAT), sgx_read(sgx, SGX_MASTER_BIF_FAULT));
	for (n = 0; n < sgx->ncores; n++)
		dev_err(sgx->dev, "  core%u EVENT_STATUS 0x%08x STATUS2 0x%08x BIF_INT_STAT 0x%08x "
			"BIF_FAULT 0x%08x\n", n,
			sgx_read(sgx, SGX_CORE(n) + SGX_EVENT_STATUS),
			sgx_read(sgx, SGX_CORE(n) + SGX_EVENT_STATUS2),
			sgx_read(sgx, SGX_CORE(n) + SGX_BIF_INT_STAT),
			sgx_read(sgx, SGX_CORE(n) + SGX_BIF_FAULT));
}

/* "rkick PB DET CMD [CC]": one render (TA, then 3D) from memory put in place
 * through apple-sgx/mem.  PB = the parameter buffer descriptor (context word
 * 6), DET = the render target's "render details" (its two entries get the
 * context's address at +0x20 and +0xa4, as 0x80bf7d2a does), CMD = a TA
 * command (word 0 = its size) to copy into the render CCB.  Its completion
 * (+0x68/+0x6c, written when the TA is done) goes to scratch word 0 and is
 * waited for.  Quiet unless something fails. */
static int sgx_r_kick(struct apple_sgx *sgx, u32 pb, u32 det, u32 cmdva, u32 cc)
{
	u32 *scratch = sgx->buf[B_SCRATCH].cpu, *src, *d, got, seq;
	size_t avail;
	int ret;

	if (sgx->boot_result != 1)
		return -ENODEV;
	src = (u32 *)sgx_va_cpu(sgx, cmdva, &avail);
	if (!src || avail < SGX_R_CMD_MIN || src[0] > avail)
		return -EFAULT;
	d = (u32 *)sgx_va_cpu(sgx, det, &avail);
	if (!d || avail < 0xa8 || !sgx_va_cpu(sgx, pb, &avail))
		return -EFAULT;
	seq = ++sgx->r_seq ? sgx->r_seq : ++sgx->r_seq;
	WRITE_ONCE(scratch[0], 0);
	ret = apple_sgx_render_queue(sgx, src, src[0], pb, d, sgx->buf[B_SCRATCH].va,
				     seq, cc, NULL);
	if (ret)
		return ret;
	ret = read_poll_timeout(READ_ONCE, got, got == seq, 10, 500000, false, scratch[0]);
	if (ret)
		apple_sgx_report(sgx, "render not done");
	return ret;
}

/* ---- the 2D engine: blits and fills through the transfer queue ---------- */

/*
 * A transfer is the GPU's blit: the 3D pipe draws one quad whose texture is
 * the source, and the pixel back end writes the result.  Everything it needs
 * is built here; tools/sgx/tqgen.py is the same in Python and
 * docs/research/p105-gpu.md how each word was found.
 *
 *   code    GPU 0x1000    five tiny USSE programs; USE code base 10 is 0
 *   block   B_BLT_BLOCK   the end-of-tile PDS program, and per object a PDS
 *                         program with its data: pixel program + texture
 *   param   B_BLT_PARAM   at BIF_3D_REQ_BASE (1 MiB aligned): the background
 *                         object, the quad, one region header for the box
 *   command               0x140 bytes in the transfer CCB
 *
 * Surfaces are linear BGRA8888.  One job at a time: each is waited for.
 */
#define SGX_BLT_CODE_VA		0x00001000u
#define SGX_BLT_PROG_COPY	0x1400u		/* o0 = the sampled texel */
#define SGX_BLT_PROG_FILL	0x1500u		/* o0 = a constant */
#define SGX_BLT_PROG_EOT0	0x1c00u
#define SGX_BLT_PROG_EOT1	0x1c40u
#define SGX_BLT_PROG_EMIT	0x1d40u		/* loads the six PBE words, emits */
#define SGX_BLT_BG_OFF		0x6000u		/* in the parameter page */
#define SGX_BLT_QUAD_OFF	0x6100u
#define SGX_BLT_RGN_OFF		0x6200u
#define USSE_PHAS		0xfa44070000000000ull

/* The end-of-tile PDS program and its constants, and the per-object one
 * (DOUTU the pixel program, DOUTT the texture state), from the GL driver. */
static const u32 blt_pds_main[] = {
	0x9380000c, 0xcf800630, 0xcf800870, 0xf7700070, 0xcf086070, 0xc7606030,
	0xcf800a70, 0xf7700070, 0xcf0a6070, 0xc7606030, 0x07600b05, 0xaf000000,
	0x94800014, 0xcf0c8270, 0x8700c100, 0xcf800c70, 0xc70e6070, 0x100010e0,
	0x07018185, 0xaf000000, 0x07041185, 0xaf000000,
};
static const u32 blt_pds_const[] = {
	0xffff0000, 0x000000ff, 0x0000ff00, 0x000000ff, 0x0000ff00,
	0x00000100, 0x00020000, 0xfffeffff, 0x00000000, 0x00030000,
};
static const u32 blt_pds_tex[] = { 0x07000185, 0x07000c02, 0x07041004, 0xaf000000 };

/* LIMM: bank 0 temporaries, 1 outputs, 2 primary attributes */
static u64 usse_limm(unsigned int bank, unsigned int reg, u32 imm, bool end)
{
	u64 w = 0xfca0000000000000ull | (u64)(bank & 3) << 32 | (u64)(reg & 0x7f) << 21;

	w |= (u64)((imm >> 26) & 0x3f) << 44 | (u64)((imm >> 21) & 0x1f) << 36;
	w |= imm & 0x1fffff;
	return end ? w | 1ull << 50 : w;
}

static u32 blt_doutu(u32 va)	{ return (va / 8) << 4 | 0xa; }
static u32 blt_pds_ptr(u32 va, u32 flag) { return flag << 28 | (va - SGX_VA_BASE) >> 4; }
/* vertex coordinates: 16-bit fixed point, 4 fraction bits, 1024-px guard band */
static u32 blt_xy(u32 x, u32 y) { return (0x4000 + x * 16) << 16 | (0x4000 + y * 16); }

struct sgx_surf {		/* a rectangle of a linear BGRA8888 surface */
	u32 va;			/* its first pixel */
	u32 w, h, stride;	/* pixels */
};

/* texture state for a linear BGRA source (from iOS sampling an IOSurface) */
static void blt_tex(u32 *t, const struct sgx_surf *s)
{
	t[0] = (s->stride / 4 - 2) << 16 | 0x0e90;
	t[1] = 0xcc000000 | (s->w - 1) << 12 | (s->h - 1);
	t[2] = s->va;
	t[3] = 0x10000000;
}

static void blt_put_prog(struct apple_sgx *sgx, u32 va, const u64 *p, int n)
{
	memcpy(sgx->blt_code + (va - SGX_BLT_CODE_VA) / 8, p, n * sizeof(*p));
}

/* The framebuffer simplefb drives, from the device tree. */
int apple_sgx_fb_find(struct apple_sgx *sgx, struct resource *res)
{
	struct device_node *np, *mem;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "simple-framebuffer");
	if (!np)
		return -ENODEV;
	mem = of_parse_phandle(np, "memory-region", 0);
	ret = of_address_to_resource(mem ? mem : np, 0, res);
	of_node_put(mem);
	if (!ret && (of_property_read_u32(np, "width", &sgx->fb_w) ||
		     of_property_read_u32(np, "height", &sgx->fb_h) ||
		     of_property_read_u32(np, "stride", &sgx->fb_stride)))
		ret = -EINVAL;
	of_node_put(np);
	sgx->fb_stride /= 4;
	return ret;
}

/* Once the buffers exist and before the microkernel starts (the MMU caches
 * are clean from its boot): the code page, the fixed programs, and the
 * framebuffer at GPU 0x90000000. */
static int sgx_blt_init(struct apple_sgx *sgx)
{
	u64 eot0[] = { USSE_PHAS, 0xf834800000000000ull };
	u64 eot1[] = { USSE_PHAS, usse_limm(0, 0, 0, false), usse_limm(0, 1, 0, false),
		       0xfb26000081200000ull, 0, 0, 0, 0,
		       USSE_PHAS, usse_limm(2, 1, 0, false), usse_limm(2, 2, 1, false),
		       usse_limm(2, 4, 2, false), usse_limm(2, 8, 3, true) };
	u64 copy[] = { USSE_PHAS, 0x50850009a0000000ull };
	struct resource fb;
	size_t avail;
	int ret;

	if (sgx->blt_ready)
		return 0;
	ret = sgx_map_extra(sgx, SGX_BLT_CODE_VA, SGX_PAGE_SIZE);
	if (ret && ret != -EEXIST)
		return ret;
	sgx->blt_code = (u64 *)sgx_va_cpu(sgx, SGX_BLT_CODE_VA, &avail);
	if (!sgx->blt_code || avail < SGX_PAGE_SIZE)
		return -ENOMEM;
	memset(sgx->blt_code, 0, SGX_PAGE_SIZE);
	blt_put_prog(sgx, SGX_BLT_PROG_COPY, copy, ARRAY_SIZE(copy));
	blt_put_prog(sgx, SGX_BLT_PROG_EOT0, eot0, ARRAY_SIZE(eot0));
	blt_put_prog(sgx, SGX_BLT_PROG_EOT1, eot1, ARRAY_SIZE(eot1));

	ret = apple_sgx_fb_find(sgx, &fb);
	if (ret)
		dev_warn(sgx->dev, "no framebuffer for the 2D engine: %d\n", ret);
	else
		ret = apple_sgx_mmu_map(sgx, SGX_FB_VA, fb.start, resource_size(&fb), 0);
	sgx->fb_pa = fb.start;
	if (ret)
		sgx->fb_w = 0;
	else
		dev_info(sgx->dev, "2D engine: framebuffer %ux%u, %u px lines, at GPU 0x%08x\n",
			 sgx->fb_w, sgx->fb_h, sgx->fb_stride, SGX_FB_VA);
	sgx->blt_ready = true;
	return 0;
}

/* One job: src (or a fill colour, ABGR as the pixel program writes it)
 * onto dst, scaled.  Builds the pieces, queues the command, waits. */
static int __sgx_blt_run(struct apple_sgx *sgx, const struct sgx_surf *src, u32 fill,
			 const struct sgx_surf *dst)
{
	u32 *blk = sgx->buf[B_BLT_BLOCK].cpu, *par = sgx->buf[B_BLT_PARAM].cpu;
	u32 bva = sgx->buf[B_BLT_BLOCK].va, pva = sgx->buf[B_BLT_PARAM].va;
	u32 *ctl = sgx->buf[B_TQ_CTL].cpu, *ctx = sgx->buf[B_TQ_CTX].cpu;
	u32 *scratch = sgx->buf[B_SCRATCH].cpu, *bg, *q, *r, *c, wo, got, seq, size;
	u64 emit[11], fillp[2];
	int i, ret;

	if (sgx->boot_result != 1 || !sgx->blt_ready)
		return -ENODEV;
	if (!dst->w || !dst->h || dst->w > 2048 || dst->h > 2048)
		return -EINVAL;

	/* the pixel back end: linear BGRA, stride, size */
	emit[0] = USSE_PHAS;
	emit[1] = 0x488b0281a00c0000ull;
	emit[2] = 0xe9a30084a0000000ull;
	emit[3] = 0xf920000000000000ull;
	/* r0 of the pixel back end: the 543 writes 0x100 pixels per tile (0x00110000), the
	 * 554 0x80 (0x00108000; iOS 8.4.1 on the iPad 4, gltrace linear: logs/ios/ipad4/linear.txt) */
	emit[4] = usse_limm(0, 0, sgx->model == 554 ? 0x00108000 : 0x00110000, false);
	emit[5] = usse_limm(0, 1, dst->va, false);
	emit[6] = usse_limm(0, 2, dst->stride / 2 - 1, false);
	emit[7] = usse_limm(0, 3, 0, false);
	emit[8] = usse_limm(0, 4, 0, false);
	emit[9] = usse_limm(0, 5, (dst->h - 1) << 12 | (dst->w - 1), false);
	emit[10] = 0xfb24000003200082ull;
	blt_put_prog(sgx, SGX_BLT_PROG_EMIT, emit, ARRAY_SIZE(emit));
	if (!src) {
		fillp[0] = USSE_PHAS;
		fillp[1] = usse_limm(1, 0, fill, true);
		blt_put_prog(sgx, SGX_BLT_PROG_FILL, fillp, ARRAY_SIZE(fillp));
	}

	/* the PDS block */
	memset(blk, 0, 0x1c0);
	blk[0x00 / 4] = blt_doutu(SGX_BLT_PROG_EOT1);
	blk[0x08 / 4] = blt_doutu(SGX_BLT_PROG_EMIT);
	blk[0x10 / 4] = blt_doutu(SGX_BLT_PROG_EOT0);
	memcpy(&blk[0x1c / 4], blt_pds_const, sizeof(blt_pds_const));
	memcpy(&blk[0x50 / 4], blt_pds_main, sizeof(blt_pds_main));
	for (i = 0; i < 2; i++) {	/* 0: background (reads dst), 1: the quad */
		u32 *o = &blk[(0x100 + 0x60 * i) / 4];

		o[0] = 0xaf000000;
		o[8] = blt_doutu((i && !src ? SGX_BLT_PROG_FILL : SGX_BLT_PROG_COPY) +
				 ((i && (blt_dbg & 1)) || (!i && (blt_dbg & 8)) ? 0x00400000 : 0));
		o[9] = 0xa;
		o[11] = 0xf800;
		blt_tex(&o[12], i && src ? src : dst);
		memcpy(&o[16], blt_pds_tex, sizeof(blt_pds_tex));
	}

	/* the parameter page: background triangle over the box, the quad
	 * (top-left, bottom-left, bottom-right, top-right), one region header */
	bg = &par[SGX_BLT_BG_OFF / 4];
	q = &par[SGX_BLT_QUAD_OFF / 4];
	r = &par[SGX_BLT_RGN_OFF / 4];
	memset(bg, 0, 0x210);
	bg[0] = blt_pds_ptr(bva + 0x100, 0);
	bg[1] = 0x0801e000;
	bg[2] = blt_pds_ptr(bva + 0x120, 1);
	bg[5] = bg[8] = bg[12] = bg[14] = bg[16] = 0x3f800000;
	bg[9] = 2;
	bg[11] = blt_xy(0, 0);
	bg[13] = blt_xy(0, 2 * dst->h);
	bg[15] = blt_xy(2 * dst->w, 0);
	q[0] = blt_pds_ptr(bva + 0x160 + ((blt_dbg & 4) ? 0x100000 : 0), 0);
	q[1] = 0x0801e000;
	q[2] = blt_pds_ptr(bva + 0x180, 1);
	q[6] = q[7] = q[8] = q[9] = 0x3f800000;
	q[11] = 0x01d80000;
	q[12] = 0x4e504a30;
	q[13] = 2;
	q[15] = blt_xy(0, 0);
	q[17] = blt_xy(0, dst->h);
	q[19] = blt_xy(dst->w, dst->h);
	q[21] = blt_xy(dst->w, 0);
	q[16] = q[18] = q[20] = q[22] = 0x3f800000;
	r[0] = 0x80000000;		/* last region */
	r[1] = 0x46400f03;		/* both triangles of the quad */
	r[2] = 0x0c000000 | (SGX_BLT_QUAD_OFF + ((blt_dbg & 2) ? 0x100000 : 0)) >> 2 | 0xb;
	r[3] = 0xc0000000;		/* end of the stream */

	/* the command, as iOS places it (0x80bfd364): 16-bit offsets, and the
	 * last command before the end is stretched to reach it, so the next
	 * one starts at 0 */
	wo = READ_ONCE(ctl[0]);
	size = SGX_TQ_CMD_SIZE;
	if (SGX_TQ_CCB_SIZE - SGX_TQ_CMD_SIZE - wo < SGX_TQ_CMD_SIZE)
		size = SGX_TQ_CCB_SIZE - wo;
	if (((READ_ONCE(ctl[1]) + 0xffff - wo) & 0xffff) <= size)
		return -EBUSY;
	seq = ++sgx->blt_seq ? sgx->blt_seq : ++sgx->blt_seq;
	c = sgx->buf[B_TQ_CCB].cpu + wo / 4;
	memset(c, 0, size);
	c[0x00 / 4] = 0x02000000 | SGX_BLT_BG_OFF >> 4;	/* background object */
	c[0x04 / 4] = 0x300;
	c[0x08 / 4] = 0x3f800000;
	c[0x0c / 4] = 2;
	c[0x10 / 4] = SGX_BLT_RGN_OFF;			/* ISP_RGN_BASE */
	c[0x14 / 4] = 0x100;
	c[0x18 / 4] = pva;				/* BIF_3D_REQ_BASE */
	c[0x20 / 4] = 0x88;
	c[0x24 / 4] = bva + ((blt_dbg & 16) ? 0x100000 : 0);	/* end-of-tile PDS */
	c[0x28 / 4] = 5;
	c[0x2c / 4] = 0x4000;
	c[0x34 / 4] = ((dst->w - 1) / 32) << 16 | (dst->h - 1) / 32;	/* region box */
	c[0x38 / 4] = 0x80;
	c[sgx_tq(sgx)->size / 4] = size;
	c[sgx_tq(sgx)->done / 4] = sgx->buf[B_SCRATCH].va;	/* completion */
	c[sgx_tq(sgx)->done / 4 + 1] = seq;
	c[sgx_tq(sgx)->tail / 4] = 0x01800000;
	WRITE_ONCE(scratch[0], 0);
	wmb();
	WRITE_ONCE(ctl[0], (wo + size) & (SGX_TQ_CCB_SIZE - 1));
	WRITE_ONCE(ctx[0], 1);
	wmb();
	sgx->quiet = true;
	ret = sgx_send_cmd(sgx, SGX_CMD_TRANSFER, tq_cc, 0, sgx->buf[B_TQ_CTX].va);
	sgx->quiet = false;
	if (ret)
		return ret;
	ret = read_poll_timeout_atomic(READ_ONCE, got, got == seq, 1, 200000, false,
				       scratch[0]);
	if (ret)
		dev_err(sgx->dev, "2D job %u not done: completion 0x%08x, tq read 0x%x, "
			"BIF_FAULT core0 0x%08x master 0x%08x, lockups %u\n", seq, got,
			READ_ONCE(ctl[1]), sgx_read(sgx, SGX_CORE(0) + SGX_BIF_FAULT),
			sgx_read(sgx, SGX_MASTER_BIF_FAULT),
			READ_ONCE(sgx->buf[B_HOST].cpu[HOST_UK_LOCKUPS]));
	return ret;
}

/* One job at a time, from any context.  A job that does not finish takes
 * the engine out of service (callers fall back to the CPU) until the next
 * microkernel boot. */
static int sgx_blt_run(struct apple_sgx *sgx, const struct sgx_surf *src, u32 fill,
		       const struct sgx_surf *dst)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&sgx->blt_lock, flags);
	ret = sgx->blt_broken ? -EIO : __sgx_blt_run(sgx, src, fill, dst);
	if (ret == -ETIMEDOUT)
		sgx->blt_broken = true;
	spin_unlock_irqrestore(&sgx->blt_lock, flags);
	return ret;
}

static bool sgx_fb_rect_ok(struct apple_sgx *sgx, u32 x, u32 y, u32 w, u32 h)
{
	return sgx->fb_w && w && h && x < sgx->fb_w && y < sgx->fb_h &&
	       w <= sgx->fb_w - x && h <= sgx->fb_h - y;
}

static void sgx_fb_surf(struct apple_sgx *sgx, struct sgx_surf *s, u32 x, u32 y,
			u32 w, u32 h)
{
	s->va = SGX_FB_VA + (y * sgx->fb_stride + x) * 4;
	s->w = w;
	s->h = h;
	s->stride = sgx->fb_stride;
}

/* "fill X Y W H ARGB" on the framebuffer */
static int sgx_fb_fill(struct apple_sgx *sgx, u32 x, u32 y, u32 w, u32 h, u32 argb)
{
	struct sgx_surf d;

	if (!sgx_fb_rect_ok(sgx, x, y, w, h))
		return -EINVAL;
	sgx_fb_surf(sgx, &d, x, y, w, h);
	/* the pixel program's output is ABGR */
	return sgx_blt_run(sgx, NULL, (argb & 0xff00ff00) | (argb & 0xff) << 16 |
			   (argb >> 16 & 0xff), &d);
}

/* "copy SX SY DX DY W H" within the framebuffer */
static int sgx_fb_copy(struct apple_sgx *sgx, u32 sx, u32 sy, u32 dx, u32 dy, u32 w, u32 h)
{
	struct sgx_surf s, d;

	if (!sgx_fb_rect_ok(sgx, sx, sy, w, h) || !sgx_fb_rect_ok(sgx, dx, dy, w, h))
		return -EINVAL;
	sgx_fb_surf(sgx, &s, sx, sy, w, h);
	sgx_fb_surf(sgx, &d, dx, dy, w, h);
	return sgx_blt_run(sgx, &s, 0, &d);
}

/* The render node's screen (apple_sgx_kms.c): a rectangle of a linear
 * BGRA surface -- va its first pixel, stride in pixels -- onto the screen
 * at x, y. */
int apple_sgx_fb_show(struct apple_sgx *sgx, u32 va, u32 stride, u32 x, u32 y, u32 w, u32 h)
{
	struct sgx_surf s = { .va = va, .w = w, .h = h, .stride = stride }, d;

	if (!sgx_fb_rect_ok(sgx, x, y, w, h))
		return -EINVAL;
	sgx_fb_surf(sgx, &d, x, y, w, h);
	return sgx_blt_run(sgx, &s, 0, &d);
}

/* fbcon moves rectangles over themselves.  Up the screen is one job (see
 * fast_scroll); otherwise the move goes in bands no taller -- or wider --
 * than the distance, in the order that never reads a written band. */
static int sgx_fb_copy_safe(struct apple_sgx *sgx, u32 sx, u32 sy, u32 dx, u32 dy,
			    u32 w, u32 h)
{
	bool overlap = sx < dx + w && dx < sx + w && sy < dy + h && dy < sy + h;
	u32 d, i, n;
	int ret = 0;

	if (!overlap || (fast_scroll && dx == sx && dy < sy))
		return sgx_fb_copy(sgx, sx, sy, dx, dy, w, h);
	if (dy != sy) {
		d = dy > sy ? dy - sy : sy - dy;
		n = DIV_ROUND_UP(h, d);
		for (i = 0; i < n && !ret; i++) {
			u32 k = dy > sy ? n - 1 - i : i;	/* down: last band first */
			u32 y = k * d, bh = min(d, h - y);

			ret = sgx_fb_copy(sgx, sx, sy + y, dx, dy + y, w, bh);
		}
		return ret;
	}
	d = dx > sx ? dx - sx : sx - dx;
	n = DIV_ROUND_UP(w, d);
	for (i = 0; i < n && !ret; i++) {
		u32 k = dx > sx ? n - 1 - i : i;		/* right: last band first */
		u32 x = k * d, bw = min(d, w - x);

		ret = sgx_fb_copy(sgx, sx + x, sy, dx + x, dy, bw, h);
	}
	return ret;
}

/* fbcon on the GPU: simplefb's operations, with fills and copies replaced;
 * whatever the engine cannot do goes back to simplefb's (CPU) versions. */
extern struct fb_info *registered_fb[FB_MAX];	/* fbmem.c; both built in */
static struct apple_sgx *sgx_fbcon;
static struct fb_ops sgx_fbcon_ops;
static const struct fb_ops *sgx_fbcon_cpu;

static void sgx_fbcon_fillrect(struct fb_info *info, const struct fb_fillrect *r)
{
	u32 c = r->color;

	if (info->fix.visual == FB_VISUAL_TRUECOLOR || info->fix.visual == FB_VISUAL_DIRECTCOLOR)
		c = ((u32 *)info->pseudo_palette)[r->color];
	if (r->rop != ROP_COPY || sgx_fb_fill(sgx_fbcon, r->dx, r->dy, r->width, r->height, c))
		sgx_fbcon_cpu->fb_fillrect(info, r);
}

static void sgx_fbcon_copyarea(struct fb_info *info, const struct fb_copyarea *a)
{
	/* glyphs the CPU drew must be in memory before the GPU reads them */
	wmb();
	if (sgx_fb_copy_safe(sgx_fbcon, a->sx, a->sy, a->dx, a->dy, a->width, a->height))
		sgx_fbcon_cpu->fb_copyarea(info, a);
}

static void sgx_fbcon_hook(struct apple_sgx *sgx)
{
	struct fb_info *info = registered_fb[0];

	if (sgx->fb_hooked || !sgx->fb_w || !info || info->fix.smem_start != sgx->fb_pa)
		return;
	sgx_fbcon_cpu = info->fbops;
	sgx_fbcon_ops = *info->fbops;
	sgx_fbcon_ops.fb_fillrect = sgx_fbcon_fillrect;
	sgx_fbcon_ops.fb_copyarea = sgx_fbcon_copyarea;
	sgx_fbcon = sgx;
	console_lock();
	info->fbops = &sgx_fbcon_ops;
	info->flags |= FBINFO_HWACCEL_COPYAREA | FBINFO_HWACCEL_FILLRECT;
	/* fbcon picks its scroll mode on a switch: copies instead of redraws */
	if (vc_cons[fg_console].d)
		redraw_screen(vc_cons[fg_console].d, 0);
	console_unlock();
	sgx->fb_hooked = true;
	dev_info(sgx->dev, "fbcon: fills and copies on the GPU\n");
}

/* Back to the CPU's fills and copies (A/B measurements). */
static void sgx_fbcon_unhook(struct apple_sgx *sgx)
{
	struct fb_info *info = registered_fb[0];

	if (!sgx->fb_hooked || !info)
		return;
	console_lock();
	info->fbops = sgx_fbcon_cpu;
	info->flags &= ~(FBINFO_HWACCEL_COPYAREA | FBINFO_HWACCEL_FILLRECT);
	if (vc_cons[fg_console].d)
		redraw_screen(vc_cons[fg_console].d, 0);
	console_unlock();
	sgx->fb_hooked = false;
	dev_info(sgx->dev, "fbcon: back on the CPU\n");
}

/* "bench N": N fills of 64x64 in the top-left corner, timed */
static int sgx_fb_bench(struct apple_sgx *sgx, u32 n)
{
	ktime_t t0 = ktime_get();
	s64 us;
	u32 i;
	int ret = 0;

	for (i = 0; i < n && !ret; i++)
		ret = sgx_fb_fill(sgx, 0, 0, 64, 64, 0xff000000 | (i * 0x0a1f3d));
	us = ktime_us_delta(ktime_get(), t0);
	dev_info(sgx->dev, "bench: %u of %u fills done in %lld us (%lld us each)%s\n",
		 ret ? i - 1 : i, n, us, i ? div_s64(us, i) : 0, ret ? ", stopped on an error" : "");
	return ret;
}

/* ---- debugfs -------------------------------------------------------------- */

static const struct {
	u32 off;
	const char *name;
} sgx_master_regs[] = {
	{ SGX_MASTER_CORE,		"MASTER_CORE" },
	{ SGX_MASTER_CLKGATECTL,	"MASTER_CLKGATECTL" },
	{ SGX_MASTER_CLKGATESTATUS,	"MASTER_CLKGATESTATUS" },
	{ SGX_MASTER_CORE_ID,		"MASTER_CORE_ID" },
	{ SGX_MASTER_CORE_REVISION,	"MASTER_CORE_REVISION" },
	{ SGX_MASTER_CLKGATECTL2,	"MASTER_CLKGATECTL2" },
	{ SGX_MASTER_CLKGATESTATUS2,	"MASTER_CLKGATESTATUS2" },
	{ SGX_MASTER_SOFT_RESET,	"MASTER_SOFT_RESET" },
	{ SGX_MASTER_EVENT_STATUS,	"MASTER_EVENT_STATUS" },
	{ SGX_MASTER_EVENT_STATUS2,	"MASTER_EVENT_STATUS2" },
	{ SGX_MASTER_BIF_CTRL,		"MASTER_BIF_CTRL" },
	{ SGX_MASTER_BIF_INT_STAT,	"MASTER_BIF_INT_STAT" },
	{ SGX_MASTER_BIF_FAULT,		"MASTER_BIF_FAULT" },
	{ SGX_MASTER_BIF_MEM_REQ_STAT,	"MASTER_BIF_MEM_REQ_STAT" },
	{ SGX_MASTER_SLC_CTRL,		"MASTER_SLC_CTRL" },
	{ SGX_MASTER_SLC_CTRL_BYPASS,	"MASTER_SLC_CTRL_BYPASS" },
}, sgx_core_regs[] = {
	{ SGX_CLKGATECTL,		"CLKGATECTL" },
	{ SGX_CLKGATECTL2,		"CLKGATECTL2" },
	{ SGX_CLKGATESTATUS,		"CLKGATESTATUS" },
	{ SGX_CORE_ID,			"CORE_ID" },
	{ SGX_CORE_REVISION,		"CORE_REVISION" },
	{ SGX_SOFT_RESET,		"SOFT_RESET" },
	{ SGX_EVENT_STATUS,		"EVENT_STATUS" },
	{ SGX_EVENT_STATUS2,		"EVENT_STATUS2" },
	{ SGX_BIF_CTRL,			"BIF_CTRL" },
	{ SGX_BIF_INT_STAT,		"BIF_INT_STAT" },
	{ SGX_BIF_FAULT,		"BIF_FAULT" },
	{ SGX_BIF_MEM_REQ_STAT,		"BIF_MEM_REQ_STAT" },
};

static int sgx_regs_show(struct seq_file *s, void *unused)
{
	struct apple_sgx *sgx = s->private;
	unsigned int i, n;

	mutex_lock(&sgx->lock);
	for (i = 0; i < ARRAY_SIZE(sgx_master_regs); i++)
		seq_printf(s, "+0x%05x  %-24s 0x%08x\n", sgx_master_regs[i].off,
			   sgx_master_regs[i].name,
			   sgx_read(sgx, sgx_master_regs[i].off));
	for (n = 0; n < sgx->ncores; n++)
		for (i = 0; i < ARRAY_SIZE(sgx_core_regs); i++) {
			u32 off = SGX_CORE(n) + sgx_core_regs[i].off;

			seq_printf(s, "+0x%05x  core%u %-18s 0x%08x\n", off, n,
				   sgx_core_regs[i].name, sgx_read(sgx, off));
		}
	if (sgx->bufs_ready) {
		static const struct { u8 w; const char *name; } hw[] = {
			{ HOST_INIT_STATUS, "init status" },
			{ HOST_POWER_STATUS, "power status" },
			{ HOST_CLEANUP_STATUS, "cleanup status" },
			{ HOST_UK_LOCKUPS, "ukernel lockups" },
			{ HOST_UK_TIMER_CLOCK, "ukernel timer clock" },
			{ HOST_INTERRUPT_FLAGS, "interrupt flags" },
			{ HOST_INTERRUPT_CLEAR, "interrupt clear" },
			{ HOST_TIME_WRAPS, "time wraps" },
			{ HOST_ASSERT_FAIL, "assert fail" },
		};
		u32 *host = sgx->buf[B_HOST].cpu, *ctl = sgx->buf[B_758].cpu;

		seq_printf(s, "page directory pa %pad\n", &sgx->pd_dma);
		for (i = 0; i < ARRAY_SIZE(hw); i++)
			seq_printf(s, "host +0x%02x %-20s 0x%08x\n", hw[i].w * 4,
				   hw[i].name, READ_ONCE(host[hw[i].w]));
		seq_printf(s, "CCB write %u read %u, kicker %u\n",
			   READ_ONCE(ctl[0]), READ_ONCE(ctl[1]),
			   READ_ONCE(sgx->buf[B_KICKER].cpu[0]));
		seq_printf(s, "tq CCB write 0x%x read 0x%x; scratch 0x%08x 0x%08x\n",
			   READ_ONCE(sgx->buf[B_TQ_CTL].cpu[0]),
			   READ_ONCE(sgx->buf[B_TQ_CTL].cpu[1]),
			   READ_ONCE(sgx->buf[B_SCRATCH].cpu[0]),
			   READ_ONCE(sgx->buf[B_SCRATCH].cpu[1]));
		seq_printf(s, "r CCB write 0x%x read 0x%x; r ctx 0x%08x word0 0x%x; renders %u\n",
			   READ_ONCE(sgx->buf[B_R_CTL].cpu[0]),
			   READ_ONCE(sgx->buf[B_R_CTL].cpu[1]),
			   sgx->buf[B_R_CTX].va, READ_ONCE(sgx->buf[B_R_CTX].cpu[0]),
			   sgx->r_seq);
		for (i = 0; i < B_NUM; i++)
			seq_printf(s, "buffer %-10s va 0x%08x pa %pad size 0x%zx\n",
				   sgx_descs(sgx)[i].name, sgx->buf[i].va,
				   &sgx->buf[i].dma, sgx->buf[i].size);
		for (i = 0; i < sgx->nextra; i++)
			seq_printf(s, "mapped            va 0x%08x pa %pad size 0x%zx\n",
				   sgx->extra[i].va, &sgx->extra[i].dma, sgx->extra[i].size);
	}
	seq_printf(s, "interrupt %d: %s, %u handled, %u unhandled; events core0 0x%08x core1 0x%08x; host interrupt flags 0x%08x\n",
		   sgx->irq, sgx->irq_on ? "on" : "off", sgx->irq_count,
		   sgx->irq_unhandled, sgx->irq_events[0], sgx->irq_events[1],
		   sgx->irq_host_flags);
	seq_printf(s, "microkernel: %s (%d)\n",
		   sgx->boot_result == 1 ? "up" :
		   sgx->boot_result ? "failed" : "not started", sgx->boot_result);
	mutex_unlock(&sgx->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(sgx_regs);

/* Any write starts the microkernel, from a reset GPU each time. */
/* Start (or restart) the microkernel; sgx->lock held.  The 2D engine is out
 * of service meanwhile -- fbcon draws with the CPU. */
static int sgx_boot(struct apple_sgx *sgx)
{
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&sgx->blt_lock, flags);
	sgx->boot_result = 0;
	spin_unlock_irqrestore(&sgx->blt_lock, flags);
	ret = sgx_set_power(sgx, true);
	if (ret)
		return ret;
	ret = sgx_boot_ukernel(sgx);
	spin_lock_irqsave(&sgx->blt_lock, flags);
	sgx->boot_result = ret ? ret : 1;
	sgx->boots++;
	sgx->blt_broken = false;
	spin_unlock_irqrestore(&sgx->blt_lock, flags);
	if (!ret && fbcon_gpu)
		sgx_fbcon_hook(sgx);
	return ret;
}

static void sgx_boot_work(struct work_struct *work)
{
	struct apple_sgx *sgx = container_of(work, struct apple_sgx, boot_work);
	int ret;

	mutex_lock(&sgx->lock);
	ret = sgx_boot(sgx);
	mutex_unlock(&sgx->lock);
	if (ret)
		dev_err(sgx->dev, "microkernel did not start: %d\n", ret);
}

bool apple_sgx_up(struct apple_sgx *sgx)
{
	return READ_ONCE(sgx->boot_result) == 1;
}

/* A new start of the microkernel, from a reset GPU: every queue empty, every
 * mapping kept.  For the render node, after a render that never ended. */
int apple_sgx_restart(struct apple_sgx *sgx)
{
	int ret;

	mutex_lock(&sgx->lock);
	ret = sgx_boot(sgx);
	mutex_unlock(&sgx->lock);
	return ret;
}

/* A boot from debugfs would pull the queues out from under the render
 * node's clients. */
static ssize_t sgx_boot_write(struct file *file, const char __user *ubuf,
			      size_t len, loff_t *ppos)
{
	struct apple_sgx *sgx = file->private_data;
	int ret;

	char c = 0;

	if (len && get_user(c, ubuf))
		return -EFAULT;
	mutex_lock(&sgx->lock);
	if (apple_sgx_drm_busy(sgx)) {
		ret = -EBUSY;
	} else if (c == '0') {
		/* power down: the microkernel is gone with it */
		sgx->boot_result = 0;
		sgx->irq_on = false;
		if (sgx->irq > 0)
			disable_irq(sgx->irq);
		ret = sgx_set_power(sgx, false);
	} else {
		ret = sgx_boot(sgx);
	}
	mutex_unlock(&sgx->lock);
	return ret ? ret : len;
}

static const struct file_operations sgx_boot_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = sgx_boot_write,
	.llseek = noop_llseek,
};

/* Commands that need nothing but the microkernel itself (those that touch
 * the queues or the address map are refused while the render node is open):
 *   "hwperf N"   SETHWPERFSTATUS with status N (0 = counters off)
 *   "power N"    POWER: 1 power off, 2 idle, 3 resume (after idle)
 *   "tq F [V]"   a transfer with flags F and no work but two writes of V
 *   "map VA SZ"  memory at GPU address VA (see apple-sgx/mem)
 *   "tqkick"     send the transfer command placed at the transfer CCB
 *   "rkick PB DET CMD [CC]"  one render (see sgx_r_kick)
 * and the 2D engine, on the framebuffer:
 *   "fill X Y W H ARGB", "copy SX SY DX DY W H", "bench N" (N timed fills),
 *   "fbcon" (put fbcon's fills and copies on the GPU from now on) */
static ssize_t sgx_cmd_write(struct file *file, const char __user *ubuf,
			     size_t len, loff_t *ppos)
{
	struct apple_sgx *sgx = file->private_data;
	char buf[96], word[8];
	u32 arg = 0, arg2 = 0x1234, a[4] = { 0 };
	int ret;

	if (len >= sizeof(buf))
		return -EINVAL;
	if (copy_from_user(buf, ubuf, len))
		return -EFAULT;
	buf[len] = 0;
	if (sscanf(buf, "%7s %i %i %i %i %i %i", word, &arg, &arg2,
		   &a[0], &a[1], &a[2], &a[3]) < 1)
		return -EINVAL;

	mutex_lock(&sgx->lock);
	if (apple_sgx_drm_busy(sgx) &&
	    (!strcmp(word, "power") || !strcmp(word, "tq") || !strcmp(word, "tqkick") ||
	     !strcmp(word, "rkick") || !strcmp(word, "map")))
		ret = -EBUSY;	/* the render node has clients */
	else if (!strcmp(word, "rd")) {
		/* rd OFF [COUNT]: COUNT registers from OFF to the log (debug) */
		u32 i, count = arg2 == 0x1234 ? 1 : min(arg2, 64u);

		for (i = 0; i < count; i++)
			dev_info(sgx->dev, "rd +0x%05x = 0x%08x\n", arg + 4 * i,
				 sgx_read(sgx, arg + 4 * i));
		ret = 0;
	} else if (!strcmp(word, "fillv")) {
		/* fillv VA W H STRIDE COLOR: a fill anywhere in GPU memory (debug) */
		struct sgx_surf d = { .va = arg, .w = arg2, .h = a[0], .stride = a[1] };

		ret = sgx_blt_run(sgx, NULL, a[2], &d);
	} else if (!strcmp(word, "wr")) {
		sgx_write(sgx, arg, arg2);
		ret = 0;
	}
	else if (!strcmp(word, "hwperf"))
		ret = sgx_send_cmd(sgx, SGX_CMD_HWPERF, 0, arg, 0);
	else if (!strcmp(word, "power"))
		ret = sgx_power_cmd(sgx, arg);
	else if ((!strcmp(word, "tq") || !strcmp(word, "tqkick")) && sgx->fb_hooked)
		ret = -EBUSY;	/* the transfer queue belongs to fbcon now */
	else if (!strcmp(word, "tq"))
		ret = sgx_tq_cmd(sgx, arg, arg2);
	else if (!strcmp(word, "map"))
		ret = sgx_map_extra(sgx, arg, arg2);
	else if (!strcmp(word, "tqkick"))
		ret = sgx_tq_kick(sgx);
	else if (!strcmp(word, "rkick"))
		ret = sgx_r_kick(sgx, arg, arg2, a[0], a[1]);
	else if (!strcmp(word, "fill"))
		ret = sgx_fb_fill(sgx, arg, arg2, a[0], a[1], a[2]);
	else if (!strcmp(word, "copy"))
		ret = sgx_fb_copy(sgx, arg, arg2, a[0], a[1], a[2], a[3]);
	else if (!strcmp(word, "bench"))
		ret = sgx_fb_bench(sgx, arg);
	else if (!strcmp(word, "unfbcon")) {
		sgx_fbcon_unhook(sgx);
		ret = 0;
	}
	else if (!strcmp(word, "fbcon")) {
		ret = sgx->boot_result == 1 ? 0 : -ENODEV;
		if (!ret)
			sgx_fbcon_hook(sgx);
	}
	else
		ret = -EINVAL;
	mutex_unlock(&sgx->lock);
	return ret ? ret : len;
}

static const struct file_operations sgx_cmd_fops = {
	.owner = THIS_MODULE,
	.open = simple_open,
	.write = sgx_cmd_write,
	.llseek = noop_llseek,
};

/* ---- the device ----------------------------------------------------------- */

/* The GPU's two power-state gates.  Every register access needs them on (an
 * access with them off is a bus error or a hang), so callers hold sgx->lock. */
static int sgx_set_power(struct apple_sgx *sgx, bool on)
{
	int ret = 0;

	if (on && !sgx->powered)
		ret = clk_bulk_prepare_enable(sgx->num_clks, sgx->clks);
	else if (!on && sgx->powered)
		clk_bulk_disable_unprepare(sgx->num_clks, sgx->clks);
	if (!ret)
		sgx->powered = on;
	return ret;
}

static void sgx_power_off(void *data)
{
	struct apple_sgx *sgx = data;

	sgx_set_power(sgx, false);
}

static int apple_sgx_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_sgx *sgx;
	struct resource *res;
	u32 id, rev, cid, crev;
	unsigned int n, cores;
	int ret;

	if (clock_mode != 1 && clock_mode != 2)
		return dev_err_probe(dev, -EINVAL, "clock_mode must be 1 or 2\n");

	sgx = devm_kzalloc(dev, sizeof(*sgx), GFP_KERNEL);
	if (!sgx)
		return -ENOMEM;
	sgx->dev = dev;
	mutex_init(&sgx->lock);
	mutex_init(&sgx->mmu_lock);
	spin_lock_init(&sgx->ccb_lock);
	spin_lock_init(&sgx->blt_lock);
	INIT_WORK(&sgx->boot_work, sgx_boot_work);
	sgx->brn_31195 = of_property_read_bool(dev->of_node, "apple,brn-31195");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	/* one page directory for everything, from the start: the render node
	 * maps buffers before the microkernel's first boot too */
	sgx->pd = dmam_alloc_coherent(dev, SGX_PAGE_SIZE, &sgx->pd_dma, GFP_KERNEL);
	if (!sgx->pd)
		return -ENOMEM;

	sgx->regs = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(sgx->regs))
		return PTR_ERR(sgx->regs);
	sgx->size = resource_size(res);
	if (sgx->size < SGX_CORE(1))
		return dev_err_probe(dev, -EINVAL, "register window too small\n");

	/* GFX_SYS, then GFX: clk_bulk enables in DT order. */
	sgx->num_clks = devm_clk_bulk_get_all(dev, &sgx->clks);
	if (sgx->num_clks < 0)
		return dev_err_probe(dev, sgx->num_clks, "no power-state clocks\n");
	ret = sgx_set_power(sgx, true);
	if (ret)
		return dev_err_probe(dev, ret, "cannot power the GPU on\n");
	ret = devm_add_action_or_reset(dev, sgx_power_off, sgx);
	if (ret)
		return ret;

	/* The master answers as soon as it has power.  ncores is still 0, so
	 * only master reads get through. */
	id = sgx_read(sgx, SGX_MASTER_CORE_ID);
	rev = sgx_read(sgx, SGX_MASTER_CORE_REVISION);
	cores = SGX_CORE_ID_CORES(id);
	if (SGX_CORE_ID_ID(id) != SGX_ID_543 && SGX_CORE_ID_ID(id) != SGX_ID_554)
		return dev_err_probe(dev, -ENODEV,
				     "CORE_ID 0x%08x is not an SGX543 or SGX554 -- powered?\n", id);
	sgx->model = SGX_CORE_ID_ID(id) == SGX_ID_554 ? 554 : 543;
	/* The SGX554's CORE_ID core-count field reads 3 on the iPad 4, an MP4; the DT says how many cores to bring up
	 * (every core's own ID and revision are checked below, so a wrong count shows up as an error, not a hang). */
	if (!of_property_read_u32(dev->of_node, "apple,cores", &n) && n != cores) {
		dev_warn(dev, "CORE_ID says %u cores, the device tree says %u: using %u\n", cores, n, n);
		cores = n;
	}
	if (!cores || cores > SGX_MAX_CORES || SGX_CORE(cores) > sgx->size)
		return dev_err_probe(dev, -ENODEV,
				     "CORE_ID 0x%08x says %u cores\n", id, cores);
	sgx->ncores = cores;
	sgx->core_id = id;
	sgx->core_rev = rev;

	sgx_init(sgx);

	/* Now the cores have clocks and can be read.  Each reports the same
	 * ID and revision as the master, or something is wrong. */
	for (n = 0; n < sgx->ncores; n++) {
		cid = sgx_read(sgx, SGX_CORE(n) + SGX_CORE_ID);
		crev = sgx_read(sgx, SGX_CORE(n) + SGX_CORE_REVISION);
		if (cid != id || crev != rev)
			return dev_err_probe(dev, -EIO,
				"core %u: CORE_ID 0x%08x rev 0x%08x, master 0x%08x 0x%08x\n",
				n, cid, crev, id, rev);
	}

	/* Requested now, switched on only by a microkernel boot with irq=1. */
	sgx->irq = platform_get_irq_optional(pdev, 0);
	if (sgx->irq > 0) {
		ret = devm_request_irq(dev, sgx->irq, sgx_irq_handler,
				       IRQF_NO_AUTOEN, dev_name(dev), sgx);
		if (ret)
			return dev_err_probe(dev, ret, "interrupt %d\n", sgx->irq);
	}

	dev_info(dev, "SGX%uMP%u rev %u.%u.%u, %u core(s) up, clocks %s\n",
		 sgx->model, sgx->ncores, (rev >> 16) & 0xff, (rev >> 8) & 0xff, rev & 0xff,
		 sgx->ncores, clock_mode == 1 ? "on" : "auto");

	sgx->debugfs = debugfs_create_dir("apple-sgx", NULL);
	debugfs_create_file("regs", 0400, sgx->debugfs, sgx, &sgx_regs_fops);
	debugfs_create_file("boot", 0200, sgx->debugfs, sgx, &sgx_boot_fops);
	debugfs_create_file("cmd", 0200, sgx->debugfs, sgx, &sgx_cmd_fops);
	debugfs_create_file("mem", 0600, sgx->debugfs, sgx, &sgx_mem_fops);
	platform_set_drvdata(pdev, sgx);

	ret = apple_sgx_drm_init(sgx);
	if (ret) {
		debugfs_remove_recursive(sgx->debugfs);
		return dev_err_probe(dev, ret, "render node\n");
	}
	/* The microkernel and the kernel's per-frame data: sgx543.fw (scripts/extract-sgx-firmware.py) or
	 * sgx554.fw (scripts/extract-sgx554-firmware.py). */
	if (autoboot && (sgx->model == 543 || autoboot554)) {
		schedule_work(&sgx->boot_work);
	} else {
		if (idle_off) {
			mutex_lock(&sgx->lock);
			sgx_set_power(sgx, false);
			mutex_unlock(&sgx->lock);
		}
		dev_info(dev, "SGX%u: microkernel not started, GPU %s (echo 1 > /sys/kernel/debug/apple-sgx/boot)\n",
			 sgx->model, sgx->powered ? "powered" : "powered off");
	}
	return 0;
}

static void apple_sgx_remove(struct platform_device *pdev)
{
	struct apple_sgx *sgx = platform_get_drvdata(pdev);

	cancel_work_sync(&sgx->boot_work);
	apple_sgx_drm_fini(sgx);
	debugfs_remove_recursive(sgx->debugfs);
}

static const struct of_device_id apple_sgx_of_match[] = {
	{ .compatible = "apple,s5l8940x-sgx" },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_sgx_of_match);

static struct platform_driver apple_sgx_driver = {
	.probe = apple_sgx_probe,
	.remove = apple_sgx_remove,
	.driver = {
		.name = "apple-sgx",
		.of_match_table = apple_sgx_of_match,
		/* the render node's buffers outlive an unbind */
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(apple_sgx_driver);

MODULE_DESCRIPTION("Apple S5L8940X PowerVR SGX543MP2: microkernel, queues, render node");
MODULE_FIRMWARE(SGX_FW_NAME);
MODULE_FIRMWARE(SGX554_FW_NAME);
MODULE_LICENSE("GPL");
