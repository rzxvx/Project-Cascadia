// SPDX-License-Identifier: GPL-2.0-only
// Copyright (C) 2026 Danro / danrogit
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
 * lists them.  Nothing else: the GFX clocks already run off PLL@0x18 (the
 * core at 256.5 MHz, measured: SGX_CLOCK_KHZ), and HPERF-NRT is not needed.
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
 *
 * The A6X (iPad 4, "apple,s5l8955x-sgx") has an SGX554MP4 and iOS 8.4.1's
 * IMGSGX554.kext, class SGXDriver554, at 0x80b81000 in the 12H321 P103
 * kernelcache.  Its code is the same driver built for another core: every
 * function pairs with SGXDriver543's.  What differs is in struct sgx_variant
 * below; each value was taken from running the 554 kext's own setup
 * (0x80b8b540) and initSGX (0x80b84abc) under unicorn, the same harness
 * reproducing every 543 value this file had (docs/research/p103-gpu.md).  Its
 * microkernel is apple/sgx554.fw ("SGX554FW", extract-sgx554-firmware.py).
 * NOTHING of the 554 path has run on hardware yet.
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
#include <linux/of_device.h>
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

#include <drm/drm_rect.h>
/* Stage D hands simpledrm's turned copies to the 2D engine.  It needs a
 * simpledrm with the accel hook (<drm/simpledrm_accel.h>, the rotated
 * simpledrm of OrchardLinux); a kernel without it builds stages 0-3 only. */
#if __has_include(<drm/simpledrm_accel.h>)
#include <drm/simpledrm_accel.h>
#define SGX_HAVE_SIMPLEDRM_ACCEL 1
#else
#define SGX_HAVE_SIMPLEDRM_ACCEL 0
#endif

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
#define SGX_MASTER_EVENT_HOST_CLEAR	0x4134	/* (as the cores' banks have it) */
#define SGX_EVENT_SW_EVENT		0x4000	/* the microkernel's signal to the host */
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

static const struct {
	u32 off;
	const char *name;
} uk_handlers[SGX_CMD_NUM] = {
	[SGX_CMD_TA]		= { 0x1fa8, "TA" },
	[SGX_CMD_POWER]		= { 0x1bf0, "POWER" },
	[SGX_CMD_TRANSFER]	= { 0x1e80, "TRANSFER" },
	[SGX_CMD_RECOVER]	= { 0x21d0, "RECOVER" },
	[SGX_CMD_HWPERF]	= { 0x21d8, "HWPERF" },
};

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

/*
 * Per SoC.  "543" is the A5's (every value as this driver always had it),
 * "554" the A6X's: IMGSGX554 in the 12H321 P103 kernelcache, addresses in
 * brackets.  Microkernel offsets (uk_*) are from the start of the
 * microkernel (code buffer + UK_START), as in uk_handlers.
 */
struct sgx_uk_limm {
	u16 off;			/* the LIMM's first word, into the microkernel */
	u8 kind;			/* LIMM_* */
	u8 buf;				/* enum sgx_buf_id, for LIMM_VA* */
	u32 imm;			/* for LIMM_CONST */
};
enum { LIMM_END, LIMM_CONST, LIMM_VA, LIMM_VA_SHR4, LIMM_VA_AL16 };

struct sgx_variant {
	const char *name;		/* "SGX543" */
	u16 core_id;			/* CORE_ID[31:16]; 0: not known, not checked */
	u8 cores_add;			/* ncores = CORE_ID[11:8] + this */
	bool per_core_clkgate;		/* CLKGATECTL/2 per core bank, not broadcast */
	bool master_core_both;		/* MASTER_CORE = (n - 1) | (n - 1) << 4 */
	bool bif_mmu_ctrl;		/* MASTER/core BIF_MMU_CTRL = 2 */
	bool uk_tables;			/* tab 774/784/78c, idx 77c, 794-7a0, USE_CODE_BASE 1 */
	bool reg_ab8;			/* writes 0 to 0xab8 */
	u32 slc_ctrl;			/* MASTER_SLC_CTRL */
	u32 reg_804, reg_a74;
	u32 clock_khz;			/* default HOST_UK_TIMER_CLOCK */
	/* the firmware file */
	const char *fw_name, *fw_magic;
	u32 fw_data_size, fw_const_size;
	u32 uk_code_off, uk_code_size, uk_code2_off, uk_code2_size;
	u32 uk_boot_off, uk_boot_size;
	u32 entry_core0, entry_others;	/* into the boot program (0x80bfa068/c) */
	u32 boot_core0_word, boot_core0_target, boot_others_word;
	u32 handlers[5];		/* enum sgx_cmd_type order */
	const struct sgx_uk_limm *limm;
	/* microkernel entry points the PDS programs name */
	u32 pds_6e8, pds_6f0[5], pds_6f8[4];
	const struct sgx_buf_desc *bufs;
	/* the 0x740 block: where the 750 buffer, the page directory, the 768
	 * buffer and the duty-cycle parameters go */
	u32 c740_750, c740_pd, c740_768, c740_10, c740_duty;
	u32 duty[10];			/* KI KL KP compute texture bif 1/KL 0.8 FN FI */
	u32 duty_ticks;			/* sgx-ticks-per-timer, after duty[] (554 only) */
	u32 host_98;			/* host +0x98 / +0x9c */
	u32 tq_shift;			/* transfer command: +0xa0.. fields move by this */
	u32 tq_tail;			/* where the kext's strd puts {payload +8, 0x1800000} */
	u32 pbe_r0;			/* the 2D emit program's PBE state word 0, linear */
	u32 det_ctx0, det_ctx1, det_busy;
	/* bring-up: what a read of an address nothing answers at returns on
	 * this SoC (0: not known), and whether the driver does everything at
	 * probe as it always did (stage param -1) or nothing until asked */
	u32 dead_bus;
	bool legacy_full;
};

struct sgx_buf_desc {
	const char *name;
	u32 size, align;	/* size 0: this SoC's microkernel has no such buffer */
	u8 src;
	u8 pte;			/* PTE_RO, PTE_SHARED or 0 */
	u32 off;		/* into __data or __const */
};

static const struct sgx_buf_desc sgx_buf_descs_543[B_NUM] = {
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

/* IMGSGX554: the loader (0x80b8ae58) and setup (0x80b8b540) allocate only
 * these; there are no tables and no 794-7a0 buffers (the kext's alloc,
 * 0x80b8ad58, has no other callers in setup).  Sizes, alignment, heap and
 * source offsets as the emulated kext passed them. */
static const struct sgx_buf_desc sgx_buf_descs_554[B_NUM] = {
	[B_CODE]	= { "code 6d4",	UK_START + 0x11558, 0x1000, SRC_ZERO, PTE_RO },
	[B_PDS_6D8]	= { "pds 6d8",	0x18,	0x1000, SRC_CONST, PTE_SHARED, 0x084 },
	[B_PDS_6E0]	= { "pds 6e0",	0x38,	0x1000, SRC_CONST, PTE_SHARED, 0x09c },
	[B_PDS_6E8]	= { "pds 6e8",	0x18,	0x1000, SRC_CONST, PTE_SHARED, 0x0d4 },
	[B_PDS_6F0]	= { "pds 6f0",	0x134,	0x1000, SRC_CONST, PTE_SHARED, 0x0ec },
	[B_PDS_6F8]	= { "pds 6f8",	0x9c,	0x1000, SRC_CONST, PTE_SHARED, 0x220 },
	[B_CODE2]	= { "code 700",	0x3dc8,	0x1000, SRC_DATA, PTE_RO, 0x115b8 },
	[B_PDS_704]	= { "pds 704",	0x44,	0x1000, SRC_CONST, PTE_SHARED, 0x2bc },
	[B_740]		= { "ctl 740",	0x19c,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_HOST]	= { "host 748",	0xec,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_750]		= { "750",	0x2000,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_758]		= { "758",	8,	0x1000, SRC_ZERO, PTE_SHARED },
	[B_KICKER]	= { "kicker 760", 0x1000, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_768]		= { "768",	0x1500c, 0x1000, SRC_ZERO, PTE_SHARED },
	[B_TAB_784]	= { "-" }, [B_TAB_78C] = { "-" }, [B_TAB_774] = { "-" },
	[B_IDX_77C]	= { "-" }, [B_794] = { "-" }, [B_798] = { "-" },
	[B_79C]		= { "-" }, [B_7A0] = { "-" },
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

/* The microkernel's LIMMs that carry addresses and constants. */
static const struct sgx_uk_limm sgx_limm_543[] = {
	{ 0x0000, LIMM_CONST, 0, 0x01001000 }, { 0x0058, LIMM_CONST, 0, 0x00800900 },
	{ 0x00f0, LIMM_CONST, 0, 7 }, { 0x7f98, LIMM_CONST, 0, 0x02800900 },
	{ 0x86c8, LIMM_CONST, 0, 0x02800900 },
	{ 0x0010, LIMM_VA_SHR4, B_PDS_6E0 }, { 0x0018, LIMM_VA, B_740 },
	{ 0x0060, LIMM_VA_SHR4, B_PDS_6E8 }, { 0x00e0, LIMM_VA_AL16, B_PDS_6F0 },
	{ 0x02b0, LIMM_VA, B_7A0 }, { 0x0340, LIMM_VA, B_79C }, { 0x0390, LIMM_VA, B_794 },
	{ 0x03b0, LIMM_VA, B_798 }, { 0x0588, LIMM_VA, B_TAB_774 },
	{ 0x7fb0, LIMM_VA_SHR4, B_PDS_6F8 }, { 0x86e0, LIMM_VA_SHR4, B_PDS_6F8 },
	{ }
};

/* 554: the code buffer after the emulated setup, against the blob: these
 * eleven pairs and nothing else changed (0x80b8b7d4-0x80b8ba0a). */
static const struct sgx_uk_limm sgx_limm_554[] = {
	{ 0x0000, LIMM_CONST, 0, 0x01001000 }, { 0x0058, LIMM_CONST, 0, 0x00800900 },
	{ 0x00d0, LIMM_CONST, 0, 6 }, { 0x7ce8, LIMM_CONST, 0, 0x02800900 },
	{ 0x8418, LIMM_CONST, 0, 0x02800900 },
	{ 0x0010, LIMM_VA_SHR4, B_PDS_6E0 }, { 0x0018, LIMM_VA, B_740 },
	{ 0x0060, LIMM_VA_SHR4, B_PDS_6E8 }, { 0x00c0, LIMM_VA_AL16, B_PDS_6F0 },
	{ 0x7d00, LIMM_VA_SHR4, B_PDS_6F8 }, { 0x8430, LIMM_VA_SHR4, B_PDS_6F8 },
	{ }
};

static const struct sgx_variant sgx_543 = {
	.name = "SGX543", .core_id = SGX_ID_543, .cores_add = 0,
	.bif_mmu_ctrl = true, .uk_tables = true,
	.slc_ctrl = SGX_SLC_CTRL_VAL, .reg_804 = 0x5e0, .reg_a74 = 0x0da08200,
	.clock_khz = SGX_CLOCK_KHZ,
	.fw_name = SGX_FW_NAME, .fw_magic = "SGX543FW",
	.fw_data_size = SGX_FW_DATA_SIZE, .fw_const_size = SGX_FW_CONST_SIZE,
	.uk_code_off = UK_CODE_OFF, .uk_code_size = UK_CODE_SIZE,
	.uk_code2_off = UK_CODE2_OFF, .uk_code2_size = UK_CODE2_SIZE,
	.uk_boot_off = UK_BOOT_OFF, .uk_boot_size = UK_BOOT_SIZE,
	.entry_core0 = UK_ENTRY_CORE0, .entry_others = UK_ENTRY_OTHERS,
	.boot_core0_word = 0x70, .boot_core0_target = 0x9d40, .boot_others_word = 0x240,
	.handlers = { 0x1fa8, 0x1bf0, 0x1e80, 0x21d0, 0x21d8 },
	.limm = sgx_limm_543,
	.pds_6e8 = 0xc0, .pds_6f0 = { 0x10d20, 0xd0d0, 0x4340, 0xac50, 0x1470 },
	.pds_6f8 = { 0xd3f0, 0x4510, 0x11190, 0xad20 },
	.bufs = sgx_buf_descs_543,
	.c740_750 = 0xf4, .c740_pd = 0xf8, .c740_768 = 0x154, .c740_10 = 0xe0,
	.c740_duty = 0xb0,
	/* iOS's defaults: the P105 ADT has no sgx-duty-* (SGXDriver543::start
	 * 0x80bf1e32-, copied at 0x80bfa908-) */
	.duty = { 0x3aba40d9, 0x44af0000, 0x3f628c7a, 0x42451141, 0x41c2f9f9,
		  0x428c79f8, 0x3a3b3ee7, 0x3f4ccccd, 0x3f7f9724, 0x3ad1b717 },
	.host_98 = 0x44af2000,
	.tq_shift = 0,
	.tq_tail = 0x104,		/* strd r0, r1, [r8, #0x104] (0x80bfd2d8) */
	.pbe_r0 = 0x00110000,
	.det_ctx0 = 0x20, .det_ctx1 = 0xa4, .det_busy = 0x24,
	.legacy_full = true,
};

/*
 * SGX554MP4 (A6X).  start() (0x80b82600) counts cores as CORE_ID[11:8] + 1,
 * the 543 kext as CORE_ID[11:8].  initSGX writes CLKGATECTL/CLKGATECTL2 into
 * each core's bank (0x80b84890), SLC_CTRL 0x44ce00 and the bypass word
 * without any erratum bits (0x80b84c92-0x80b84ca6), never BIF_MMU_CTRL, and
 * 0x804/0xa74/0xab8 differently (0x80b84dbc-0x80b84ddc).  The duty values
 * are the P103 ADT's (sgx-duty-KI ... sgx-ticks-per-timer), laid out as
 * the state fill puts them (0x80b8bbd4-0x80b8bc2a); duty management itself
 * stays off (host +0x94 = 0), as on the A5.
 */
static const struct sgx_variant sgx_554 = {
	/* measured on P103 (2026-12-06): MASTER_CORE_ID 0x011a4301 (4 cores:
	 * bits 11:8 = 3, plus one), MASTER_CORE_REVISION 0x00010205 (1.2.5),
	 * MASTER_CORE 0x73 at power-on; a read of nothing (0x38000000) gives
	 * 0x0015006b. */
	.name = "SGX554", .core_id = 0x011a, .cores_add = 1,
	.dead_bus = 0x0015006b,
	.per_core_clkgate = true, .master_core_both = true, .reg_ab8 = true,
	.slc_ctrl = 0x0044ce00, .reg_804 = 0xc00, .reg_a74 = 0x11a08200,
	/* The A6X GPU clock: iOS takes it from the clock provider ("hclk")
	 * at run time.  Stage B's heartbeat on a P103 puts the core at about
	 * 330 MHz; the default below is the value stages A-D were validated
	 * with (the timer tick only), apple_sgx.clock_khz overrides it. */
	.clock_khz = 266000,
	.fw_name = "apple/sgx554.fw", .fw_magic = "SGX554FW",
	/* the microkernel and its boot program end at 0x154c8; the kext's
	 * __data runs on 0xac bytes (its own object pointers), which
	 * scripts/extract-sgx554-firmware.py leaves out */
	.fw_data_size = 0x154c8, .fw_const_size = 0x300,
	.uk_code_off = 0x60, .uk_code_size = 0x11558,
	.uk_code2_off = 0x115b8, .uk_code2_size = 0x3dc8,
	.uk_boot_off = 0x15380, .uk_boot_size = 0x148,
	.entry_core0 = 0x40, .entry_others = 0x140,	/* 0x80b8b528, 0x80b8b52c */
	.boot_core0_word = 0x60, .boot_core0_target = 0x9a80, .boot_others_word = 0x140,
	/* this+0x72c..0x73c as setup computes them (0x80b8b7aa-0x80b8b7d0) */
	.handlers = { 0x1a38, 0x1680, 0x1910, 0x1c60, 0x1c68 },
	.limm = sgx_limm_554,
	.pds_6e8 = 0xa0, .pds_6f0 = { 0x10640, 0xca90, 0x3dd0, 0xa9b0, 0xf50 },
	.pds_6f8 = { 0xcdb0, 0x3fa0, 0x107f0, 0xaa80 },
	.bufs = sgx_buf_descs_554,
	.c740_750 = 0xf0, .c740_pd = 0xf4, .c740_768 = 0x14c, .c740_10 = 0xdc,
	.c740_duty = 0xac,
	.duty = { 0x3ad1b717, 0x44d34000, 0x3f800000, 0x429665ab, 0x41ec9ce3,
		  0x42a901c8, 0x3a1b1d63, 0x3f4ccccd, 0x3f7f9724, 0x3ad1b717 },
	.duty_ticks = 20625,
	.host_98 = 0x44d34000,				/* sgx-max-power */
	/* IMGSGXTQChannel's command (0x80b8e27c): +0xa0.. at +0xac.. */
	.tq_shift = 0xc,
	/* strd r0, r1, [r8, #0x114] (0x80b8e3bc): this pair moved by 0x10,
	 * not 0xc.  +0x114 is the payload's word 2 -- non-zero: a second
	 * register chunk (+0x84..) follows -- and +0x118 is 0x1800000.  gpu1
	 * put 0x1800000 at +0x114: every 2D job hung (lockups 1). */
	.tq_tail = 0x114,
	/* the pixel back end's state word for a linear surface: bits 8-16 are
	 * the pixels a tile writes, 0x80 on the 554 (0x100 on the 543).  From
	 * an iOS 8.4.1 capture on the iPad 4 (Project-Cascadia PR #80,
	 * docs/research/p102-gpu.md, 2026-11-16).  With the 543's word every
	 * job finished and wrote nothing (gpu2 stage C, 2026-12-07). */
	.pbe_r0 = 0x00108000,
	/* 0x80b88f80: the context at +0x18 and +0x9c; +0x1c by the same
	 * shift (not yet seen on hardware) */
	.det_ctx0 = 0x18, .det_ctx1 = 0x9c, .det_busy = 0x1c,
	.legacy_full = false,
};

/* A clock-gating mode, as iOS writes it into every 2-bit field: 1 keeps the
 * clock on, 2 lets the hardware gate it.  iOS uses 2 when auto clock gating
 * is enabled; bring-up wants 1. */
static unsigned int clock_mode = 1;
module_param(clock_mode, uint, 0444);
MODULE_PARM_DESC(clock_mode, "SGX clock gating: 1 = always on (default), 2 = automatic");

/* The microkernel's timer clock, kHz (HOST_UK_TIMER_CLOCK); 0: the SoC's
 * default (A5: 256500, measured; A6X: a guess until measured). */
static unsigned int clock_khz;
module_param(clock_khz, uint, 0444);
MODULE_PARM_DESC(clock_khz, "SGX core clock in kHz for the microkernel's timer (0 = SoC default)");

/* The interrupt is taken only when asked for, from the next microkernel
 * boot on.  It is the microkernel's SW_EVENT, two a render (2026-11-12),
 * and the render node looks at its render on each (apple_sgx_drm_irq):
 * a render of nothing 0.47 -> 0.35-0.45 ms against the 200 us poll, which
 * a game did not show, so it stays off by default. */
static bool use_irq;
module_param_named(irq, use_irq, bool, 0644);
MODULE_PARM_DESC(irq, "take the SGX interrupt (AIC 49) from the next microkernel boot");

/* Start the microkernel at probe and put fbcon's copies and fills on the
 * GPU (the 2D engine); off leaves both to debugfs. */
static bool autoboot = true;
module_param(autoboot, bool, 0444);
MODULE_PARM_DESC(autoboot, "start the microkernel at boot and accelerate fbcon (default on)");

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

/* Unhandled interrupts in a row before the line is switched off. */
#define SGX_IRQ_STORM			16

static int sgx_blt_init(struct apple_sgx *sgx);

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
	return readl(sgx->regs + off);
}

static void sgx_write(struct apple_sgx *sgx, u32 off, u32 val)
{
	/* Bank 0 is write-only, which is what it is for. */
	if (WARN_ONCE(off >= SGX_CORE(sgx->ncores),
		      "apple-sgx: refused write at +0x%05x\n", off))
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
	const struct sgx_variant *var = sgx->var;
	u32 last = sgx->ncores - 1;

	for (i = 0; i < sgx->ncores; i++)
		cores |= m << (2 * i);
	if (sgx->brn_31195)
		bypass |= SGX_SLC_BYPASS_BRN_31195;

	/* Which cores exist, and the master's and each core's clocks.  The
	 * cores have no clock until MASTER_CLKGATECTL gives them one.  (554:
	 * the count in both nibbles, 0x80b84c2c-0x80b84c3a.) */
	sgx_write(sgx, SGX_MASTER_CORE, var->master_core_both ? last | last << 4 : last);
	sgx_write(sgx, SGX_MASTER_CLKGATECTL2,
		  sgx_modes(m, master2, ARRAY_SIZE(master2)) | 1);
	sgx_write(sgx, SGX_MASTER_CLKGATECTL, cores);

	/* Reset, with the system-level cache set up while it is held. */
	sgx_write(sgx, SGX_MASTER_SOFT_RESET,
		  SGX_MASTER_RESET_ALL | GENMASK(sgx->ncores - 1, 0));
	sgx_write(sgx, SGX_MASTER_SLC_CTRL, var->slc_ctrl);
	sgx_write(sgx, SGX_MASTER_SLC_CTRL_BYPASS, bypass);
	sgx_write(sgx, SGX_MASTER_SOFT_RESET, 0);
	/* The DDK waits 100 SGX clocks here: 1 us at ~100 MHz. */
	udelay(10);

	/* Every core's module clocks, through the broadcast bank (543) or
	 * each core's own (554, 0x80b84908-0x80b84924: the same values).  Bit
	 * 28 (SYSTEM_CLKG) goes with mode 1 only, as iOS has it. */
	if (var->per_core_clkgate) {
		for (i = 0; i < sgx->ncores; i++) {
			sgx_write(sgx, SGX_CORE(i) + SGX_CLKGATECTL,
				  sgx_modes(m, ctl, ARRAY_SIZE(ctl)) |
				  (m == 1 ? BIT(28) : 0));
			sgx_write(sgx, SGX_CORE(i) + SGX_CLKGATECTL2,
				  sgx_modes(m, ctl2, ARRAY_SIZE(ctl2)));
		}
	} else {
		sgx_write(sgx, SGX_BCAST + SGX_CLKGATECTL,
			  sgx_modes(m, ctl, ARRAY_SIZE(ctl)) |
			  (m == 1 ? BIT(28) : 0));
		sgx_write(sgx, SGX_BCAST + SGX_CLKGATECTL2,
			  sgx_modes(m, ctl2, ARRAY_SIZE(ctl2)));
	}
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
	const struct sgx_buf_desc *d = &sgx->var->bufs[id];
	struct sgx_buf *b = &sgx->buf[id];
	int ret;

	if (!d->size)		/* not in this SoC's microkernel */
		return 0;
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

static void uk_apply_limms(struct apple_sgx *sgx, u32 *uk)
{
	const struct sgx_uk_limm *l;

	for (l = sgx->var->limm; l->kind != LIMM_END; l++) {
		u32 va = sgx->buf[l->buf].va, imm;

		switch (l->kind) {
		case LIMM_CONST:	imm = l->imm; break;
		case LIMM_VA:		imm = va; break;
		case LIMM_VA_SHR4:	imm = va >> 4; break;
		default:		imm = va & ~0xfu; break;
		}
		uk_set_limm(uk + l->off / 4, imm);
	}
}

static void sgx_uk_fill(struct apple_sgx *sgx, const u8 *data, const u8 *cnst)
{
	struct sgx_buf *b = sgx->buf;
	const struct sgx_variant *var = sgx->var;
	u32 *code = b[B_CODE].cpu, *uk = code + UK_START / 4;
	u32 *pds, *t, i;

	/* Contents, as the loader and setup leave them. */
	for (i = 0; i < B_NUM; i++) {
		const struct sgx_buf_desc *d = &var->bufs[i];

		if (!d->size)
			continue;
		memset(b[i].cpu, 0, b[i].size);
		if (d->src == SRC_DATA)
			memcpy(b[i].cpu, data + d->off, d->size);
		else if (d->src == SRC_CONST)
			memcpy(b[i].cpu, cnst + d->off, d->size);
	}
	memcpy(code, data + var->uk_boot_off, var->uk_boot_size);
	memcpy(uk, data + var->uk_code_off, var->uk_code_size);
	if (var->uk_tables)
		for (i = 0; i < 24; i++)
			b[B_IDX_77C].cpu[i] = i;

	/* The microkernel's LIMMs that carry addresses and constants
	 * (543: 0x80bfa4e0-0x80bfa72c, 0x80bfac20-0x80bfad1c, 0x80bfae48-). */
	uk_apply_limms(sgx, uk);

	/* The boot program: where core 0 continues in the microkernel, and
	 * where the others go into the second code buffer. */
	code[var->boot_core0_word / 4] |= ((UK_START + var->boot_core0_target) >> 3) & 0xfffff;
	code[var->boot_others_word / 4] |=
		((b[B_CODE2].va + 0x70 - b[B_CODE].va) >> 3) & 0xfffff;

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
	pds[0] = uk_use(sgx, uk_at(sgx, var->pds_6e8));
	pds[1] = 1;
	pds[2] = 0;
	pds = b[B_PDS_6F0].cpu;
	pds[0] = 0;
	pds[1] = 0x100;
	pds[2] = uk_use(sgx, uk_at(sgx, var->pds_6f0[0]));
	pds[3] = uk_use(sgx, uk_at(sgx, var->pds_6f0[1]));
	pds[4] = 0x200;
	pds[6] = uk_use(sgx, uk_at(sgx, var->pds_6f0[2]));
	pds[7] = uk_use(sgx, uk_at(sgx, var->pds_6f0[3]));
	pds[8] = 1;
	pds[9] = 0;
	pds[10] = uk_use(sgx, uk_at(sgx, var->pds_6f0[4]));
	pds = b[B_PDS_6F8].cpu;
	pds[0] = 0;
	pds[1] = 0x200;
	pds[2] = 0;
	pds[3] = 0x8000f;
	pds[4] = uk_use(sgx, uk_at(sgx, var->pds_6f8[0]));
	pds[5] = 1;
	pds[6] = 0x240100;
	pds[7] = 0x420000;
	pds[8] = uk_use(sgx, uk_at(sgx, var->pds_6f8[1]));
	pds[9] = 1;
	pds[12] = uk_use(sgx, uk_at(sgx, var->pds_6f8[2]));
	pds[13] = 1;
	pds[16] = uk_use(sgx, uk_at(sgx, var->pds_6f8[3]));
	pds[17] = 1;
	pds = b[B_PDS_704].cpu;
	pds[0] = 0;
	pds[1] = 0x100;
	pds[2] = 0;
	pds[4] = b[B_740].va;
	pds[5] = 0x200;
	pds[8] = uk_use(sgx, b[B_CODE2].va + 0x30) | 0x8000000;
	pds[9] = 1;

	/* The blob's tables, linked up (0x80bfadde-0x80bfae20; the 554's
	 * microkernel has none). */
	if (var->uk_tables) {
		t = b[B_TAB_774].cpu;
		t[0] |= b[B_TAB_784].va >> 4;
		t[5] |= (b[B_TAB_784].va + 0x50) >> 4;
		t[7] |= (b[B_TAB_784].va + 0xa0) >> 4;
		t[3] |= b[B_IDX_77C].va;
		t = b[B_TAB_784].cpu;
		t[0x20 / 4] = 0x1000001;
		t[0x70 / 4] = 0x1000101;
		t[0xc0 / 4] = 0x1000231;
	}

	/* The block the microkernel finds through the LIMM at +0x18: the other
	 * buffers and the page directory (0x80bfa898-).  The timing and duty
	 * cycle parameters iOS puts at +0xb0..+0xd8 come from ADT properties;
	 * they stay zero here, but for the 0.8 iOS always writes. */
	t = b[B_740].cpu;
	t[0] = b[B_740].va;
	t[1] = b[B_HOST].va;
	t[2] = b[B_758].va;
	t[0x14 / 4] = 2;
	/* The duty-cycle parameters: sgx-duty-KI, -KL, -KP, the compute,
	 * texture and BIF cycle scales, 1 / KL, 0.8, -FN, -FI (543: iOS's
	 * defaults, the P105 ADT has none -- SGXDriver543::start 0x80bf1e32-,
	 * copied at 0x80bfa908-; 554: the P103 ADT's, 0x80b8bbd4-), and on the
	 * 554 sgx-ticks-per-timer after them. */
	for (i = 0; i < ARRAY_SIZE(var->duty); i++)
		t[var->c740_duty / 4 + i] = var->duty[i];
	if (var->duty_ticks)
		t[var->c740_duty / 4 + ARRAY_SIZE(var->duty)] = var->duty_ticks;
	t[var->c740_10 / 4] = 0x10;
	t[var->c740_750 / 4] = b[B_750].va;
	t[var->c740_pd / 4] = lower_32_bits(sgx->pd_dma);
	t[var->c740_768 / 4] = b[B_768].va;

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
	t[HOST_UK_TIMER_CLOCK] = sgx->clock_khz;
	t[0x98 / 4] = var->host_98;	/* 543: this+0x848, 1401.0; 554: sgx-max-power */
	t[0x9c / 4] = var->host_98;

	/* Everything above is in write-combined memory; it has to be out
	 * before the GPU is told to look. */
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
	/* (the 554 kext does not write these: 0x80b84d46-0x80b84d52) */
	if (sgx->var->bif_mmu_ctrl) {
		sgx_write(sgx, SGX_MASTER_BIF_MMU_CTRL, 2);
		for (n = 0; n < sgx->ncores; n++)
			sgx_write(sgx, SGX_CORE(n) + SGX_BIF_MMU_CTRL, 2);
	}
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
	sgx_write(sgx, SGX_BCAST + 0x804, sgx->var->reg_804);
	sgx_write(sgx, SGX_BCAST + 0x814, 0xffff);
	sgx_write(sgx, SGX_BCAST + 0xa74, sgx->var->reg_a74);
	if (sgx->var->reg_ab8)
		sgx_write(sgx, SGX_BCAST + 0xab8, 0);
	sgx_write(sgx, SGX_BCAST + 0xb30, 0x100);
	sgx_write(sgx, SGX_MASTER_REG_4808, 4);
	sgx_write(sgx, SGX_MASTER_REG_4144, 1000);
	sgx_write(sgx, SGX_MASTER_REG_414C, 0);
	for (n = 0; n < sgx->ncores; n++) {
		sgx_write(sgx, SGX_CORE(n) + SGX_BOOT_ENTRY,
			  (n ? sgx->var->entry_others : sgx->var->entry_core0) >> 3);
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
	if (sgx->var->uk_tables)	/* (no such write in the 554 kext) */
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
	const struct sgx_variant *var = sgx->var;
	int ret;

	ret = request_firmware(&fw, var->fw_name, sgx->dev);
	if (ret) {
		dev_err(sgx->dev, "no %s (from the user's own 12H321 kernelcache): %d\n",
			var->fw_name, ret);
		return ret;
	}
	h = (const void *)fw->data;
	if (fw->size < sizeof(*h) || memcmp(h->magic, var->fw_magic, 8) ||
	    le32_to_cpu(h->version) != 1 ||
	    le32_to_cpu(h->data_size) < var->fw_data_size ||
	    le32_to_cpu(h->const_size) != var->fw_const_size ||
	    le32_to_cpu(h->data_off) + var->fw_data_size > fw->size ||
	    le32_to_cpu(h->const_off) + var->fw_const_size > fw->size ||
	    strncmp(h->build, "12H321", sizeof(h->build))) {
		dev_err(sgx->dev, "%s is not the 12H321 microkernel\n", var->fw_name);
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
	sgx_uk_fill(sgx, fw->data + le32_to_cpu(h->data_off),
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
 * so this reads the master's bank, where the event shows, and each core's
 * own.  If the source is somewhere else, the line would never drop: after
 * SGX_IRQ_STORM unhandled interrupts in a row it is switched off. */
static irqreturn_t sgx_irq_handler(int irq, void *data)
{
	struct apple_sgx *sgx = data;
	bool handled = false, cleared = true;
	unsigned int n;
	u32 ms;

	/* The microkernel's SW_EVENT shows in the master's bank, not in the
	 * cores' own (MASTER_EVENT_STATUS 0xa0004000 after renders, the line
	 * up and every core bank empty, 2026-11-12): cleared through the
	 * broadcast bank as iOS's handler does, else the master's own. */
	ms = sgx_read(sgx, SGX_MASTER_EVENT_STATUS) & SGX_EVENT_SW_EVENT;
	if (ms) {
		sgx_write(sgx, SGX_BCAST + SGX_EVENT_HOST_CLEAR, ms | BIT(31));
		if (sgx_read(sgx, SGX_MASTER_EVENT_STATUS) & ms)
			sgx_write(sgx, SGX_MASTER_EVENT_HOST_CLEAR, ms | BIT(31));
		sgx->irq_events_master |= ms;
		handled = true;
		if (sgx_read(sgx, SGX_MASTER_EVENT_STATUS) & ms)
			cleared = false;
	}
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
	/* a render may be done: the render node looks now, not at its next
	 * poll */
	apple_sgx_drm_irq(sgx);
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
	cmd->service = (UK_START + sgx->var->handlers[type]) >> 3;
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
		 uk_handlers[type].name, cache_control, data0, data1,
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

/* where {payload word 2, 0x1800000} go in a transfer command; -1: the
 * SoC's (543 0x104, 554 0x114) -- for experiments only */
static unsigned int pbe_r0;
module_param(pbe_r0, uint, 0644);
MODULE_PARM_DESC(pbe_r0, "2D emit PBE state word 0 (0: SoC default; 554 0x00108000, 543 0x00110000)");

static int tq_tail = -1;
module_param(tq_tail, int, 0644);
MODULE_PARM_DESC(tq_tail, "transfer command offset of {0, 0x1800000} (-1: SoC default; 554 0x114)");

static u32 sgx_tq_tail(struct apple_sgx *sgx)
{
	int t = READ_ONCE(tq_tail);

	return t >= 0 && t <= SGX_TQ_CMD_SIZE - 8 && !(t & 3) ? t : sgx->var->tq_tail;
}
#define SGX_TQ_CCB_SIZE			0x10000

/* A TA command: 0x120 bytes for this SGX (rgen.py's CMD_SIZE); the render
 * node takes up to SGX_R_CMD_MAX (apple_sgx_drm.h's APPLE_SGX_TA_CMD_*). */
#define SGX_R_CMD_MIN			0x11c
#define SGX_R_CMD_MAX			0x200

static int sgx_tq_cmd(struct apple_sgx *sgx, u32 flags, u32 val)
{
	u32 *ctl = sgx->buf[B_TQ_CTL].cpu, *scratch = sgx->buf[B_SCRATCH].cpu;
	u32 sva = sgx->buf[B_SCRATCH].va, *ctx = sgx->buf[B_TQ_CTX].cpu;
	u32 wo, *cmd, got, s = sgx->var->tq_shift;
	int ret;

	if (sgx->boot_result != 1)
		return -ENODEV;
	wo = READ_ONCE(ctl[0]);
	if (wo + SGX_TQ_CMD_SIZE > SGX_TQ_CCB_SIZE)
		return -ENOSPC;		/* no wrap-around; boot again */

	cmd = sgx->buf[B_TQ_CCB].cpu + wo / 4;
	memset(cmd, 0, SGX_TQ_CMD_SIZE);
	/* (554: each of these 0xc further on, the dependencies too) */
	cmd[(0xa0 + s) / 4] = SGX_TQ_CMD_SIZE;
	cmd[(0xa4 + s) / 4] = flags;
	cmd[(0xac + s) / 4] = sva;
	cmd[(0xb0 + s) / 4] = val;
	cmd[sgx_tq_tail(sgx) / 4 + 1] = 0x01800000;
	WRITE_ONCE(scratch[0], 0);
	wmb();
	WRITE_ONCE(ctl[0], wo + SGX_TQ_CMD_SIZE);
	WRITE_ONCE(ctx[0], 1);
	wmb();

	ret = sgx_send_cmd(sgx, SGX_CMD_TRANSFER, 0, 0, sgx->buf[B_TQ_CTX].va);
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
	ret = sgx_send_cmd(sgx, SGX_CMD_TRANSFER, 0, 0, sgx->buf[B_TQ_CTX].va);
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
	details[sgx->det_ctx0 / 4] = cva;
	details[sgx->det_ctx1 / 4] = cva;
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
	       !READ_ONCE(details[sgx->det_busy / 4]);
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
 *                         object, the quad (and the overlay's), one region
 *                         header for the box
 *   command               0x140 bytes in the transfer CCB
 *
 * Surfaces are linear BGRA8888.  One job at a time: each is waited for.
 */
#define SGX_BLT_CODE_VA		0x00001000u
#define SGX_BLT_PROG_COPY	0x1400u		/* o0 = the sampled texel */
#define SGX_BLT_PROG_FILL	0x1500u		/* o0 = a constant */
#define SGX_BLT_PROG_BLEND	0x1600u		/* o0 = the texel over o0, by its alpha */
#define SGX_BLT_PROG_EOT0	0x1c00u
#define SGX_BLT_PROG_EOT1	0x1c40u
#define SGX_BLT_PROG_EMIT	0x1d40u		/* loads the six PBE words, emits */
#define SGX_BLT_BG_OFF		0x6000u		/* in the parameter page */
#define SGX_BLT_QUAD_OFF	0x6100u
#define SGX_BLT_QUAD2_OFF	0x6180u		/* the overlay's quad */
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

/* the overlay's quad's ISP word: every transfer's, 0x01d80000, and bit 25,
 * blending, as sgx2d's translucent quads have it.  Without it the ISP keeps
 * only the front object at each pixel (it is a deferred renderer): the
 * overlay was shaded and the copy under it dropped. */
static unsigned int overlay_isp = 0x03d80000;
module_param(overlay_isp, uint, 0644);
MODULE_PARM_DESC(overlay_isp, "ISP word of the screen overlay's quad (0x03d80000)");

/* what a job with the overlay asks the microkernel to invalidate first
 * (SGX_CC_*).  Its buffer is written by the CPU between jobs; none was
 * needed so far -- the blends read back exact, presses showed at once */
static unsigned int overlay_cc;
module_param(overlay_cc, uint, 0644);
MODULE_PARM_DESC(overlay_cc, "cache control with each overlay job (8: data caches)");

/* A quad over the w x h box at x, y, its PDS program at pds; its vertices'
 * order is the texture's corners' (top-left, bottom-left, bottom-right,
 * top-right): a quarter turn anticlockwise puts the source's top-left at
 * the box's bottom-left, and so on round. */
static void blt_quad(u32 *q, u32 pds, u32 x, u32 y, u32 w, u32 h, unsigned int rot,
		     u32 isp)
{
	const u32 corner[4] = { blt_xy(x, y), blt_xy(x, y + h), blt_xy(x + w, y + h),
				blt_xy(x + w, y) };
	int i;

	q[0] = blt_pds_ptr(pds, 0);
	q[1] = 0x0801e000;
	q[2] = blt_pds_ptr(pds + 0x20, 1);
	q[6] = q[7] = q[8] = q[9] = 0x3f800000;
	q[11] = isp;
	q[12] = 0x4e504a30;
	q[13] = 2;
	for (i = 0; i < 4; i++) {
		q[15 + 2 * i] = corner[(i + rot) % 4];
		q[16 + 2 * i] = 0x3f800000;
	}
}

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
	/* SOP2, as sgx2d's pixel_blend: o0 = pa0 * a + o0 * (1 - a), a the
	 * texel's alpha (tools/sgx/programs.py) -- o0 being what the quad under
	 * it drew */
	u64 blend[] = { USSE_PHAS, 0x809482dd90000000ull };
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
	blt_put_prog(sgx, SGX_BLT_PROG_BLEND, blend, ARRAY_SIZE(blend));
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
 * onto dst, scaled -- turned rot quarter turns anticlockwise (DRM's sense);
 * over: the overlay blended over that, by its alpha, at its place in the
 * box, in the same job.  Builds the pieces and queues the command: *seq
 * is the job's, written to the scratch word when it is done (sgx_blt_run
 * waits).  Under blt_lock, with no job of the engine's still running.
 *
 * (The overlay is not blended over what the screen already has: the
 * background object, the one thing that reads dst, does not read it pixel
 * for pixel -- its triangle takes the texture's corners as the quad does,
 * a squeezed, sheared copy.  A copy or a fill covers it whole, so it never
 * showed.) */
static int __sgx_blt_submit(struct apple_sgx *sgx, const struct sgx_surf *src, u32 fill,
			    const struct sgx_surf *dst, unsigned int rot,
			    const struct apple_sgx_over *over, u32 cc, u32 *seqp)
{
	u32 *blk = sgx->buf[B_BLT_BLOCK].cpu, *par = sgx->buf[B_BLT_PARAM].cpu;
	u32 bva = sgx->buf[B_BLT_BLOCK].va, pva = sgx->buf[B_BLT_PARAM].va;
	u32 *ctl = sgx->buf[B_TQ_CTL].cpu, *ctx = sgx->buf[B_TQ_CTX].cpu;
	u32 *scratch = sgx->buf[B_SCRATCH].cpu, *bg, *q, *r, *c, wo, seq, size;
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
	emit[4] = usse_limm(0, 0, pbe_r0 ? pbe_r0 : sgx->var->pbe_r0, false);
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
	memset(blk, 0, 0x220);
	blk[0x00 / 4] = blt_doutu(SGX_BLT_PROG_EOT1);
	blk[0x08 / 4] = blt_doutu(SGX_BLT_PROG_EMIT);
	blk[0x10 / 4] = blt_doutu(SGX_BLT_PROG_EOT0);
	memcpy(&blk[0x1c / 4], blt_pds_const, sizeof(blt_pds_const));
	memcpy(&blk[0x50 / 4], blt_pds_main, sizeof(blt_pds_main));
	/* 0: the background (reads dst), 1: the quad, 2: the overlay */
	for (i = 0; i < (over ? 3 : 2); i++) {
		u32 *o = &blk[(0x100 + 0x60 * i) / 4];
		struct sgx_surf ov;

		o[0] = 0xaf000000;
		o[8] = blt_doutu(i == 0 ? SGX_BLT_PROG_COPY : i == 2 ? SGX_BLT_PROG_BLEND :
				 !src ? SGX_BLT_PROG_FILL : SGX_BLT_PROG_COPY);
		o[9] = 0xa;
		o[11] = 0xf800;
		if (i == 2) {
			ov = (struct sgx_surf){ .va = over->va, .w = over->w, .h = over->h,
						.stride = over->stride };
			blt_tex(&o[12], &ov);
		} else {
			blt_tex(&o[12], i && src ? src : dst);
		}
		memcpy(&o[16], blt_pds_tex, sizeof(blt_pds_tex));
	}

	/* the parameter page: background triangle over the box, the quad (or
	 * two), one region header */
	bg = &par[SGX_BLT_BG_OFF / 4];
	q = &par[SGX_BLT_QUAD_OFF / 4];
	r = &par[SGX_BLT_RGN_OFF / 4];
	memset(bg, 0, 0x220);
	bg[0] = blt_pds_ptr(bva + 0x100, 0);
	bg[1] = 0x0801e000;
	bg[2] = blt_pds_ptr(bva + 0x120, 1);
	bg[5] = bg[8] = bg[12] = bg[14] = bg[16] = 0x3f800000;
	bg[9] = 2;
	bg[11] = blt_xy(0, 0);
	bg[13] = blt_xy(0, 2 * dst->h);
	bg[15] = blt_xy(2 * dst->w, 0);
	blt_quad(q, bva + 0x160, 0, 0, dst->w, dst->h, rot, 0x01d80000);
	r[0] = 0x80000000;		/* last region */
	r[1] = 0x46400f03;		/* both triangles of the quad */
	r[2] = 0x0c000000 | SGX_BLT_QUAD_OFF >> 2 | 0xb;
	if (over) {			/* and the overlay's */
		blt_quad(&par[SGX_BLT_QUAD2_OFF / 4], bva + 0x1c0, over->x, over->y, over->dw,
			 over->dh, rot, overlay_isp);
		r[3] = 0x46400f03;
		r[4] = 0x0c000000 | SGX_BLT_QUAD2_OFF >> 2 | 0xb;
		r[5] = 0xc0000000;	/* end of the stream */
	} else {
		r[3] = 0xc0000000;
	}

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
	c[0x24 / 4] = bva;				/* end-of-tile PDS */
	c[0x28 / 4] = 5;
	c[0x2c / 4] = 0x4000;
	c[0x34 / 4] = ((dst->w - 1) / 32) << 16 | (dst->h - 1) / 32;	/* region box */
	c[0x38 / 4] = 0x80;
	/* the kernel's part, 0xc further on on the 554 (0x80b8e3a0-0x80b8e3bc).
	 * The register words above are the GL payload's, copied to the same
	 * place by both kexts; whether the SGX554's 2D pass wants the same
	 * values is not known yet. */
	c[(0xa0 + sgx->var->tq_shift) / 4] = size;
	c[(0xac + sgx->var->tq_shift) / 4] = sgx->buf[B_SCRATCH].va;	/* completion */
	c[(0xb0 + sgx->var->tq_shift) / 4] = seq;
	c[sgx_tq_tail(sgx) / 4] = 0;			/* no second register chunk */
	c[sgx_tq_tail(sgx) / 4 + 1] = 0x01800000;
	if (!sgx->blt_dumped) {
		sgx->blt_dumped = true;
		dev_info(sgx->dev, "2D job: first command at tq CCB +0x%x (size 0x%x, tail +0x%x):\n",
			 wo, size, sgx_tq_tail(sgx));
		print_hex_dump(KERN_INFO, "apple-sgx tq: ", DUMP_PREFIX_OFFSET, 16, 4, c,
			       SGX_TQ_CMD_SIZE, false);
		print_hex_dump(KERN_INFO, "apple-sgx param: ", DUMP_PREFIX_OFFSET, 16, 4,
			       r, 0x20, false);
	}
	WRITE_ONCE(scratch[0], 0);
	wmb();
	WRITE_ONCE(ctl[0], (wo + size) & (SGX_TQ_CCB_SIZE - 1));
	WRITE_ONCE(ctx[0], 1);
	wmb();
	/* page tables changed since the last kick (a source mapped for this
	 * job): the MMU's caches go first, as the render path does it */
	cc |= over ? overlay_cc : 0;
	if (atomic_xchg(&sgx->mmu_dirty, 0))
		cc |= mmu_inval_cc;
	sgx->quiet = true;
	ret = sgx_send_cmd(sgx, SGX_CMD_TRANSFER, cc, 0, sgx->buf[B_TQ_CTX].va);
	sgx->quiet = false;
	if (ret) {
		if (cc & mmu_inval_cc)
			atomic_set(&sgx->mmu_dirty, 1);
		return ret;
	}
	sgx->blt_pending = seq;
	sgx->blt_since = jiffies;
	*seqp = seq;
	return 0;
}

/* How long a job may take: the microkernel runs it after the 3D render it
 * is busy with, and a render may take render_timeout_ms (2 s) before the
 * render node restarts it all.  fbcon, which cannot sleep, gives up after
 * 200 ms and draws on the CPU. */
static unsigned int blt_timeout_ms = 3000;
module_param(blt_timeout_ms, uint, 0644);
MODULE_PARM_DESC(blt_timeout_ms, "a 2D job (a copy onto the screen) not done after this puts the engine out of service until it is done");

/* The job queued last, if it is done now -- even one that ran out of time:
 * the engine is back then; one past its time takes the engine out of
 * service until it is done after all, or the microkernel is started again.
 * Under blt_lock. */
/* Everything that says where a stuck job is (atomic context is fine). */
static void sgx_diag(struct apple_sgx *sgx, const char *why)
{
	u32 *h = sgx->buf[B_HOST].cpu, *ctx = sgx->buf[B_TQ_CTX].cpu;
	unsigned int n;

	dev_info(sgx->dev, "diag (%s): host %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x | %08x %08x %08x %08x\n",
		 why, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7], h[8], h[9], h[10], h[11],
		 h[12], h[13], h[14], h[15]);
	dev_info(sgx->dev, "diag: kernel CCB w %u r %u, tq w 0x%x r 0x%x, tq ctx %08x %08x %08x %08x %08x %08x, scratch %08x %08x\n",
		 READ_ONCE(sgx->buf[B_758].cpu[0]), READ_ONCE(sgx->buf[B_758].cpu[1]),
		 READ_ONCE(sgx->buf[B_TQ_CTL].cpu[0]), READ_ONCE(sgx->buf[B_TQ_CTL].cpu[1]),
		 ctx[0], ctx[1], ctx[2], ctx[3], ctx[4], ctx[5],
		 READ_ONCE(sgx->buf[B_SCRATCH].cpu[0]), READ_ONCE(sgx->buf[B_SCRATCH].cpu[1]));
	dev_info(sgx->dev, "diag: master EVENT_STATUS %08x STATUS2 %08x BIF_INT_STAT %08x BIF_FAULT %08x MEM_REQ %08x CLKGATESTATUS %08x/%08x\n",
		 sgx_read(sgx, SGX_MASTER_EVENT_STATUS), sgx_read(sgx, SGX_MASTER_EVENT_STATUS2),
		 sgx_read(sgx, SGX_MASTER_BIF_INT_STAT), sgx_read(sgx, SGX_MASTER_BIF_FAULT),
		 sgx_read(sgx, SGX_MASTER_BIF_MEM_REQ_STAT),
		 sgx_read(sgx, SGX_MASTER_CLKGATESTATUS), sgx_read(sgx, SGX_MASTER_CLKGATESTATUS2));
	for (n = 0; n < sgx->ncores; n++)
		dev_info(sgx->dev, "diag: core%u EVENT_STATUS %08x STATUS2 %08x BIF_INT_STAT %08x BIF_FAULT %08x MEM_REQ %08x CLKGATESTATUS %08x\n",
			 n, sgx_read(sgx, SGX_CORE(n) + SGX_EVENT_STATUS),
			 sgx_read(sgx, SGX_CORE(n) + SGX_EVENT_STATUS2),
			 sgx_read(sgx, SGX_CORE(n) + SGX_BIF_INT_STAT),
			 sgx_read(sgx, SGX_CORE(n) + SGX_BIF_FAULT),
			 sgx_read(sgx, SGX_CORE(n) + SGX_BIF_MEM_REQ_STAT),
			 sgx_read(sgx, SGX_CORE(n) + SGX_CLKGATESTATUS));
}

static void sgx_blt_reap(struct apple_sgx *sgx)
{
	u32 *scratch = sgx->buf[B_SCRATCH].cpu;

	if (!sgx->blt_pending)
		return;
	if (READ_ONCE(scratch[0]) == sgx->blt_pending) {
		if (sgx->blt_broken)
			dev_info(sgx->dev, "2D job %u done after all: the engine is back\n",
				 sgx->blt_pending);
		sgx->blt_pending = 0;
		sgx->blt_broken = false;
	} else if (!sgx->blt_broken &&
		   time_after(jiffies, sgx->blt_since + msecs_to_jiffies(blt_timeout_ms))) {
		sgx->blt_broken = true;
		dev_err(sgx->dev, "2D job %u not done after %u ms: completion 0x%08x, tq read "
			"0x%x, BIF_FAULT core0 0x%08x master 0x%08x, lockups %u\n",
			sgx->blt_pending, blt_timeout_ms, READ_ONCE(scratch[0]),
			READ_ONCE(sgx->buf[B_TQ_CTL].cpu[1]),
			sgx_read(sgx, SGX_CORE(0) + SGX_BIF_FAULT),
			sgx_read(sgx, SGX_MASTER_BIF_FAULT),
			READ_ONCE(sgx->buf[B_HOST].cpu[HOST_UK_LOCKUPS]));
		sgx_diag(sgx, "2D job timeout");
	}
}

/* Until the engine has no job running, sleeping: 0, or -EIO when it is out
 * of service.  What a caller does before memory a job may read goes (the
 * render node's screen: a framebuffer or the overlay let go). */
int apple_sgx_blt_sync(struct apple_sgx *sgx)
{
	unsigned long flags;
	int ret;

	for (;;) {
		spin_lock_irqsave(&sgx->blt_lock, flags);
		sgx_blt_reap(sgx);
		ret = sgx->blt_broken ? -EIO : sgx->blt_pending ? -EAGAIN : 0;
		spin_unlock_irqrestore(&sgx->blt_lock, flags);
		if (ret != -EAGAIN)
			return ret;
		usleep_range(100, 300);
	}
}

/* One job at a time, from any context, the job before waited for -- by a
 * caller that may sleep, sleeping, interrupts on.  It used to spin with them
 * off for as long as the job took, 200 ms at most: a copy queued behind a
 * long render of dEQP's took longer, and that put the engine out of service
 * for good, the screen frozen.  BLT_ASYNC (the render node's copies onto
 * the screen) returns once the job is queued: the X server goes on drawing
 * while the GPU copies.  BLT_SYNC waits for it, sleeping (debugfs);
 * BLT_ATOMIC (fbcon) spins for it, 200 ms at most, and does not wait for
 * another's: -EBUSY, and fbcon draws on the CPU. */
enum sgx_blt_wait { BLT_ATOMIC, BLT_SYNC, BLT_ASYNC };

static int sgx_blt_run(struct apple_sgx *sgx, const struct sgx_surf *src, u32 fill,
		       const struct sgx_surf *dst, unsigned int rot,
		       const struct apple_sgx_over *over, enum sgx_blt_wait wait, u32 cc)
{
	u32 *scratch = sgx->buf[B_SCRATCH].cpu;
	unsigned long flags;
	u32 seq = 0, got;
	bool raced;
	int ret;

	do {
		if (wait != BLT_ATOMIC) {
			ret = apple_sgx_blt_sync(sgx);
			if (ret)
				return ret;
		}
		spin_lock_irqsave(&sgx->blt_lock, flags);
		sgx_blt_reap(sgx);
		raced = !sgx->blt_broken && sgx->blt_pending;
		ret = sgx->blt_broken ? -EIO : raced ? -EBUSY :
		      __sgx_blt_submit(sgx, src, fill, dst, rot, over, cc, &seq);
		spin_unlock_irqrestore(&sgx->blt_lock, flags);
		/* (another's job got in between: wait for it too) */
	} while (raced && wait != BLT_ATOMIC);
	if (ret || wait == BLT_ASYNC)
		return ret;
	if (wait == BLT_SYNC)
		return apple_sgx_blt_sync(sgx);
	ret = read_poll_timeout_atomic(READ_ONCE, got, got == seq, 1, 200000, false, scratch[0]);
	spin_lock_irqsave(&sgx->blt_lock, flags);
	sgx_blt_reap(sgx);
	if (ret && sgx->blt_pending == seq && !sgx->blt_broken) {
		sgx->blt_broken = true;
		dev_err(sgx->dev, "2D job %u (fbcon's) not done after 200 ms: completion 0x%08x\n",
			seq, got);
	}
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
static int sgx_fb_fill(struct apple_sgx *sgx, u32 x, u32 y, u32 w, u32 h, u32 argb,
		       enum sgx_blt_wait wait)
{
	struct sgx_surf d;

	if (!sgx_fb_rect_ok(sgx, x, y, w, h))
		return -EINVAL;
	sgx_fb_surf(sgx, &d, x, y, w, h);
	/* the pixel program's output is ABGR */
	return sgx_blt_run(sgx, NULL, (argb & 0xff00ff00) | (argb & 0xff) << 16 |
			   (argb >> 16 & 0xff), &d, 0, NULL, wait, 0);
}

/* "copy SX SY DX DY W H" within the framebuffer */
static int sgx_fb_copy(struct apple_sgx *sgx, u32 sx, u32 sy, u32 dx, u32 dy, u32 w, u32 h,
		       enum sgx_blt_wait wait)
{
	struct sgx_surf s, d;

	if (!sgx_fb_rect_ok(sgx, sx, sy, w, h) || !sgx_fb_rect_ok(sgx, dx, dy, w, h))
		return -EINVAL;
	sgx_fb_surf(sgx, &s, sx, sy, w, h);
	sgx_fb_surf(sgx, &d, dx, dy, w, h);
	return sgx_blt_run(sgx, &s, 0, &d, 0, NULL, wait, 0);
}

/* The render node's screen (apple_sgx_kms.c): a w x h rectangle of a
 * linear BGRA surface -- va its first pixel, stride in pixels -- onto the
 * screen at x, y, turned rot quarter turns anticlockwise (h x w on the
 * screen for an odd number).  Queued, once the copy before is done: the
 * surface must stay until apple_sgx_blt_sync() says so. */
int apple_sgx_fb_show(struct apple_sgx *sgx, u32 va, u32 stride, u32 w, u32 h, u32 x, u32 y,
		      unsigned int rot, const struct apple_sgx_over *over)
{
	struct sgx_surf s = { .va = va, .w = w, .h = h, .stride = stride }, d;

	if (rot & 1)
		swap(w, h);
	if (!sgx_fb_rect_ok(sgx, x, y, w, h))
		return -EINVAL;
	if (over && (!over->dw || !over->dh || over->x + over->dw > w || over->y + over->dh > h))
		return -EINVAL;
	sgx_fb_surf(sgx, &d, x, y, w, h);
	return sgx_blt_run(sgx, &s, 0, &d, rot & 3, over, BLT_ASYNC, 0);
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
		return sgx_fb_copy(sgx, sx, sy, dx, dy, w, h, BLT_ATOMIC);
	if (dy != sy) {
		d = dy > sy ? dy - sy : sy - dy;
		n = DIV_ROUND_UP(h, d);
		for (i = 0; i < n && !ret; i++) {
			u32 k = dy > sy ? n - 1 - i : i;	/* down: last band first */
			u32 y = k * d, bh = min(d, h - y);

			ret = sgx_fb_copy(sgx, sx, sy + y, dx, dy + y, w, bh, BLT_ATOMIC);
		}
		return ret;
	}
	d = dx > sx ? dx - sx : sx - dx;
	n = DIV_ROUND_UP(w, d);
	for (i = 0; i < n && !ret; i++) {
		u32 k = dx > sx ? n - 1 - i : i;		/* right: last band first */
		u32 x = k * d, bw = min(d, w - x);

		ret = sgx_fb_copy(sgx, sx + x, sy, dx + x, dy, bw, h, BLT_ATOMIC);
	}
	return ret;
}

/* fbcon on the GPU: simplefb's operations, with fills and copies replaced;
 * whatever the engine cannot do goes back to simplefb's (CPU) versions. */
extern struct fb_info *registered_fb[FB_MAX];	/* fbmem.c; both built in */
static struct apple_sgx *sgx_fbcon;
static struct fb_ops sgx_fbcon_ops __maybe_unused;
static const struct fb_ops *sgx_fbcon_cpu;

static void __maybe_unused sgx_fbcon_fillrect(struct fb_info *info, const struct fb_fillrect *r)
{
	u32 c = r->color;

	if (info->fix.visual == FB_VISUAL_TRUECOLOR || info->fix.visual == FB_VISUAL_DIRECTCOLOR)
		c = ((u32 *)info->pseudo_palette)[r->color];
	if (r->rop != ROP_COPY ||
	    sgx_fb_fill(sgx_fbcon, r->dx, r->dy, r->width, r->height, c, BLT_ATOMIC))
		sgx_fbcon_cpu->fb_fillrect(info, r);
}

static void __maybe_unused sgx_fbcon_copyarea(struct fb_info *info, const struct fb_copyarea *a)
{
	/* glyphs the CPU drew must be in memory before the GPU reads them */
	wmb();
	if (sgx_fb_copy_safe(sgx_fbcon, a->sx, a->sy, a->dx, a->dy, a->width, a->height))
		sgx_fbcon_cpu->fb_copyarea(info, a);
}

static void sgx_fbcon_hook(struct apple_sgx *sgx)
{
#if IS_BUILTIN(CONFIG_DRM_APPLE_SGX)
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
#else
	/* registered_fb is not exported: only the built-in driver can */
	dev_info(sgx->dev, "fbcon: on the GPU only when the driver is built in\n");
#endif
}

/* "bench N": N fills of 64x64 in the top-left corner, timed */
static int sgx_fb_bench(struct apple_sgx *sgx, u32 n)
{
	ktime_t t0 = ktime_get();
	s64 us;
	u32 i;
	int ret = 0;

	for (i = 0; i < n && !ret; i++)
		ret = sgx_fb_fill(sgx, 0, 0, 64, 64, 0xff000000 | (i * 0x0a1f3d), BLT_SYNC);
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
				   sgx->var->bufs[i].name, sgx->buf[i].va,
				   &sgx->buf[i].dma, sgx->buf[i].size);
		for (i = 0; i < sgx->nextra; i++)
			seq_printf(s, "mapped            va 0x%08x pa %pad size 0x%zx\n",
				   sgx->extra[i].va, &sgx->extra[i].dma, sgx->extra[i].size);
	}
	seq_printf(s, "interrupt %d: %s, %u handled, %u unhandled; events master 0x%08x core0 0x%08x core1 0x%08x; host interrupt flags 0x%08x\n",
		   sgx->irq, sgx->irq_on ? "on" : "off", sgx->irq_count,
		   sgx->irq_unhandled, sgx->irq_events_master, sgx->irq_events[0],
		   sgx->irq_events[1], sgx->irq_host_flags);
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
	ret = sgx_boot_ukernel(sgx);
	spin_lock_irqsave(&sgx->blt_lock, flags);
	sgx->boot_result = ret ? ret : 1;
	sgx->boots++;
	sgx->blt_broken = false;
	sgx->blt_pending = 0;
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

	mutex_lock(&sgx->lock);
	ret = apple_sgx_drm_busy(sgx) ? -EBUSY : sgx_boot(sgx);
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
		ret = sgx_fb_fill(sgx, arg, arg2, a[0], a[1], a[2], BLT_SYNC);
	else if (!strcmp(word, "copy"))
		ret = sgx_fb_copy(sgx, arg, arg2, a[0], a[1], a[2], a[3], BLT_SYNC);
	else if (!strcmp(word, "bench"))
		ret = sgx_fb_bench(sgx, arg);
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

/* ---- staged bring-up (iPad 4) ----------------------------------------------- */

/*
 * What probe does, so that the GPU can be brought up a step at a time with
 * insmod/rmmod and no reboot (docs/research/p103-gpu.md):
 *
 *   0  nothing: the driver binds and touches no register (the default on
 *      the A6X, so that an automatic load is harmless)
 *   1  A: power states on, MASTER_CORE_ID/REVISION, clock gating, soft reset,
 *      the 4-core init (sgx_init), every core's ID read back; debugfs regs
 *   2  B: the microkernel loaded and started, its heartbeat (the timer's
 *      wraps over a second: the GPU's clock) and a no-op transfer through
 *      the kernel CCB and the transfer queue
 *   3  C: the 2D engine: fills and copies into GPU-mapped test memory (never
 *      the screen), checked by the CPU, timed
 *   4  D: simpledrm's turned and zoomed copy on the 2D engine
 *
 * -1 picks the SoC's default: 0 on the A6X; on the A5 everything at once,
 * render node included, as the driver always did.  rmmod stops the
 * microkernel, holds the GPU in reset and powers it off.
 */
static int stage = -1;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "bring-up stage: 0 idle, 1 power+init, 2 +microkernel, 3 +2D test, 4 +simpledrm copies (-1: SoC default)");

/* The render node and its KMS screen: on the A5 always; on the A6X off, since
 * simpledrm drives the screen there. */
static int render_node = -1;
module_param(render_node, int, 0444);
MODULE_PARM_DESC(render_node, "register the render node (-1: SoC default; A6X: off)");

/* stage D: what each copy asks the microkernel to invalidate (SGX_CC_*).
 * The source is rewritten by the CPU between copies, at the same addresses,
 * so the texture/data caches go by default. */
static unsigned int accel_cc = SGX_CC_INVAL_DATA;
module_param(accel_cc, uint, 0644);
MODULE_PARM_DESC(accel_cc, "cache control with each simpledrm copy (default 8: data caches)");

/* stage D: the 2D engine's rot value for simpledrm's 90 degrees; -1: what
 * stage C measured (3 unless the test found the other sense). */
static int accel_rot90 = -1;
module_param(accel_rot90, int, 0444);
MODULE_PARM_DESC(accel_rot90, "2D engine quarter turns for simpledrm rotation 90 (-1: as stage C measured)");

#define SGX_STAGE_MAX		4

/* stage C: which cases run (bit n = case n of the 9, in the order logged;
 * 0x1 = the fill alone).  A skipped case counts as passed. */
static unsigned int selftest_mask = 0x1ff;
module_param(selftest_mask, uint, 0444);
MODULE_PARM_DESC(selftest_mask, "stage C cases to run, bit per case (default 0x1ff = all 9)");

/* stage B: the microkernel's timer, over a second.  It ticks once each
 * HOST_UK_TIMER_CLOCK cycles of the core clock, so ticks a second times that
 * is the core clock (the A5's 2500 x 102600 = 256.5 MHz). */
static void sgx_heartbeat(struct apple_sgx *sgx)
{
	u32 *host = sgx->buf[B_HOST].cpu, w0, w1, rate, i;
	ktime_t t0;
	s64 us;

	w0 = READ_ONCE(host[HOST_TIME_WRAPS]);
	t0 = ktime_get();
	msleep(1000);
	w1 = READ_ONCE(host[HOST_TIME_WRAPS]);
	us = ktime_us_delta(ktime_get(), t0);
	rate = us > 0 ? div64_u64((u64)(w1 - w0) * USEC_PER_SEC, (u64)us) : 0;
	if (w1 == w0)
		dev_err(sgx->dev, "stage B: NO heartbeat: time wraps stayed 0x%08x over %lld us\n",
			w0, us);
	else
		dev_info(sgx->dev, "stage B: heartbeat %u ticks in %lld us = %u/s at HOST_UK_TIMER_CLOCK %u kHz: GPU core clock ~%llu kHz (clock_khz=%llu gives a 1 ms tick)\n",
			 w1 - w0, us, rate, sgx->clock_khz,
			 div_u64((u64)rate * sgx->clock_khz, 1000),
			 div_u64((u64)rate * sgx->clock_khz, 1000));
	for (i = 0; i < 16; i += 4)
		dev_info(sgx->dev, "stage B: host +0x%02x: %08x %08x %08x %08x\n", i * 4,
			 READ_ONCE(host[i]), READ_ONCE(host[i + 1]), READ_ONCE(host[i + 2]),
			 READ_ONCE(host[i + 3]));
}

/* ---- stage C: the 2D engine against the CPU ---------------------------------- */

#define SGX_TEST_SRC_VA		0xb0000000u
#define SGX_TEST_SRC_W		768
#define SGX_TEST_SRC_H		1024
#define SGX_TEST_DST_VA		0xb1000000u
#define SGX_TEST_DST_W		2048
#define SGX_TEST_DST_H		1536
#define SGX_TEST_CLEAR		0x11111111u
#define SGX_TEST_MARGIN		4

/* every source pixel different, alpha 0xa5 (which shows whether the engine
 * keeps alpha) */
static u32 sgx_test_pat(u32 x, u32 y)
{
	return 0xa5000000 | (y & 0x3ff) << 12 | (x & 0xfff);
}

/* before the microkernel starts, so the first job needs no MMU invalidation */
static int sgx_test_map(struct apple_sgx *sgx)
{
	int ret;

	ret = sgx_map_extra(sgx, SGX_TEST_SRC_VA, SGX_TEST_SRC_W * SGX_TEST_SRC_H * 4);
	if (ret && ret != -EEXIST)
		return ret;
	ret = sgx_map_extra(sgx, SGX_TEST_DST_VA, SGX_TEST_DST_W * SGX_TEST_DST_H * 4);
	return ret == -EEXIST ? 0 : ret;
}

struct sgx_test {
	const char *name;
	bool fill;
	u32 argb;			/* fill */
	u32 sx, sy, sw, sh;		/* source rectangle */
	u32 dx, dy;			/* the box's corner */
	unsigned int rot, zoom;
	bool full;			/* clear and check all of dst */
};

/* Where box pixel (bx, by) comes from, for quarter turns r (see blt_quad:
 * r = 1 puts the source's top-left at the box's bottom-left), the box
 * bw x bh in source pixels. */
static void sgx_test_from(unsigned int r, u32 bx, u32 by, u32 bw, u32 bh, u32 *x, u32 *y)
{
	switch (r & 3) {
	case 0: *x = bx;		*y = by;		break;
	case 1: *x = bh - 1 - by;	*y = bx;		break;
	case 2: *x = bw - 1 - bx;	*y = bh - 1 - by;	break;
	default: *x = by;		*y = bw - 1 - bx;	break;
	}
}

/* One case: clear, run, check.  Returns 0 when every pixel is right; *alt
 * counts box pixels matching the other odd turn (a turn the other way). */
static int sgx_test_one(struct apple_sgx *sgx, const struct sgx_test *t, u32 *src, u32 *dst,
			u32 *alt_out)
{
	u32 z = t->zoom ? t->zoom : 1;
	u32 bw = (t->rot & 1) ? t->sh : t->sw, bh = (t->rot & 1) ? t->sw : t->sh;
	u32 dw = bw * z, dh = bh * z, x, y, x0, y0, x1, y1, bad = 0, bad_out = 0, alt = 0;
	u32 rgb_only = 0, first_got = 0, first_want = 0, first_x = 0, first_y = 0;
	struct sgx_surf s, d;
	ktime_t t0;
	s64 us;
	int ret;

	x0 = t->full ? 0 : max_t(int, (int)t->dx - SGX_TEST_MARGIN, 0);
	y0 = t->full ? 0 : max_t(int, (int)t->dy - SGX_TEST_MARGIN, 0);
	x1 = t->full ? SGX_TEST_DST_W : min_t(u32, t->dx + dw + SGX_TEST_MARGIN, SGX_TEST_DST_W);
	y1 = t->full ? SGX_TEST_DST_H : min_t(u32, t->dy + dh + SGX_TEST_MARGIN, SGX_TEST_DST_H);
	for (y = y0; y < y1; y++)
		for (x = x0; x < x1; x++)
			dst[y * SGX_TEST_DST_W + x] = SGX_TEST_CLEAR;
	wmb();

	s = (struct sgx_surf){ .va = SGX_TEST_SRC_VA + (t->sy * SGX_TEST_SRC_W + t->sx) * 4,
			       .w = t->sw, .h = t->sh, .stride = SGX_TEST_SRC_W };
	d = (struct sgx_surf){ .va = SGX_TEST_DST_VA + (t->dy * SGX_TEST_DST_W + t->dx) * 4,
			       .w = dw, .h = dh, .stride = SGX_TEST_DST_W };
	t0 = ktime_get();
	/* (the fill colour goes in as fbcon's does: ARGB to the program's ABGR) */
	ret = sgx_blt_run(sgx, t->fill ? NULL : &s,
			  (t->argb & 0xff00ff00) | (t->argb & 0xff) << 16 | (t->argb >> 16 & 0xff),
			  &d, (t->rot & 1) && sgx->blt_rot90 != 3 ? t->rot ^ 2 : t->rot & 3,
			  NULL, BLT_SYNC, SGX_CC_INVAL_DATA);
	us = ktime_us_delta(ktime_get(), t0);
	if (ret) {
		dev_err(sgx->dev, "stage C: %-22s FAIL: the job did not finish: %d\n", t->name, ret);
		return ret;
	}
	rmb();

	for (y = y0; y < y1; y++)
		for (x = x0; x < x1; x++) {
			u32 got = dst[y * SGX_TEST_DST_W + x], want, sx2, sy2;
			bool in = x >= t->dx && x < t->dx + dw && y >= t->dy && y < t->dy + dh;

			if (!in) {
				want = SGX_TEST_CLEAR;
			} else if (t->fill) {
				want = t->argb;
			} else {
				sgx_test_from(t->rot, (x - t->dx) / z, (y - t->dy) / z, bw, bh,
					      &sx2, &sy2);
				want = src[(t->sy + sy2) * SGX_TEST_SRC_W + t->sx + sx2];
				if (t->rot & 1) {
					sgx_test_from(t->rot ^ 2, (x - t->dx) / z, (y - t->dy) / z,
						      bw, bh, &sx2, &sy2);
					if (got == src[(t->sy + sy2) * SGX_TEST_SRC_W + t->sx + sx2])
						alt++;
				}
			}
			if (got == want)
				continue;
			if (in && (got & 0xffffff) == (want & 0xffffff)) {
				rgb_only++;
				continue;
			}
			if (!bad && !bad_out) {
				first_got = got;
				first_want = want;
				first_x = x;
				first_y = y;
			}
			if (in)
				bad++;
			else
				bad_out++;
		}
	if (alt_out)
		*alt_out = alt;
	if (!bad && !bad_out)
		dev_info(sgx->dev, "stage C: %-22s PASS %ux%u in %lld us%s\n", t->name, dw, dh, us,
			 rgb_only ? " (alpha not kept: colour exact)" : "");
	else
		dev_err(sgx->dev, "stage C: %-22s FAIL %ux%u in %lld us: %u of %u box pixels wrong, %u written outside, alpha-only %u, %u match the other turn; first (%u,%u) 0x%08x, want 0x%08x\n",
			t->name, dw, dh, us, bad, dw * dh, bad_out, rgb_only, alt, first_x,
			first_y, first_got, first_want);
	return bad || bad_out ? -EIO : 0;
}

/* After a failed case: where did anything change?  All of dst (cleared to
 * SGX_TEST_CLEAR before each case is run with this) and all of src against
 * its pattern; then dst is cleared again for the next case. */
static void sgx_test_scan(struct apple_sgx *sgx, const struct sgx_test *t, u32 *src, u32 *dst)
{
	u32 x, y, nd = 0, ns = 0, shown = 0;

	rmb();
	for (y = 0; y < SGX_TEST_DST_H; y++)
		for (x = 0; x < SGX_TEST_DST_W; x++) {
			u32 v = dst[y * SGX_TEST_DST_W + x];

			if (v == SGX_TEST_CLEAR)
				continue;
			if (nd++ < 4)
				dev_info(sgx->dev, "stage C scan (%s): dst (%u,%u) GPU 0x%08x = 0x%08x\n",
					 t->name, x, y, SGX_TEST_DST_VA + (y * SGX_TEST_DST_W + x) * 4, v);
		}
	for (y = 0; y < SGX_TEST_SRC_H; y++)
		for (x = 0; x < SGX_TEST_SRC_W; x++) {
			u32 v = src[y * SGX_TEST_SRC_W + x];

			if (v == sgx_test_pat(x, y))
				continue;
			if (ns++ < 4 && shown++ < 4)
				dev_info(sgx->dev, "stage C scan (%s): src (%u,%u) = 0x%08x, was 0x%08x\n",
					 t->name, x, y, v, sgx_test_pat(x, y));
			src[y * SGX_TEST_SRC_W + x] = sgx_test_pat(x, y);
		}
	dev_info(sgx->dev, "stage C scan (%s): %u dst pixels not 0x%08x (whole 2048x1536), %u src pixels changed\n",
		 t->name, nd, SGX_TEST_CLEAR, ns);
	for (y = 0; y < SGX_TEST_DST_H * SGX_TEST_DST_W; y++)
		dst[y] = SGX_TEST_CLEAR;
	wmb();
}

static int sgx_selftest(struct apple_sgx *sgx)
{
	static const struct sgx_test tests[] = {
		{ "fill 64x32",		true, 0xff336699, 0, 0, 64, 32, 16, 16, 0, 1 },
		{ "copy 128x96",	false, 0, 0, 0, 128, 96, 8, 120, 0, 1 },
		{ "copy odd 61x33",	false, 0, 3, 5, 61, 33, 301, 121, 0, 1 },
		{ "turn rot1 64x32",	false, 0, 0, 0, 64, 32, 400, 8, 1, 1 },
		{ "turn rot3 64x32",	false, 0, 0, 0, 64, 32, 480, 8, 3, 1 },
		{ "zoom2 32x32",	false, 0, 0, 0, 32, 32, 560, 8, 0, 2 },
		{ "zoom2 rot3 48x32",	false, 0, 5, 7, 48, 32, 640, 8, 3, 2 },
	};
	static const struct sgx_test big[] = {
		{ "screen rot3 zoom2",	false, 0, 0, 0, SGX_TEST_SRC_W, SGX_TEST_SRC_H, 0, 0, 3, 2, true },
		{ "screen rot1 zoom2",	false, 0, 0, 0, SGX_TEST_SRC_W, SGX_TEST_SRC_H, 0, 0, 1, 2, true },
	};
	size_t avail;
	u32 *src, *dst, x, y, alt1 = 0, alt3 = 0, i, pass = 0, n = 0;
	ktime_t t0;
	s64 us;
	int ret = 0;

	src = (u32 *)sgx_va_cpu(sgx, SGX_TEST_SRC_VA, &avail);
	if (!src || avail < SGX_TEST_SRC_W * SGX_TEST_SRC_H * 4)
		return -ENOMEM;
	dst = (u32 *)sgx_va_cpu(sgx, SGX_TEST_DST_VA, &avail);
	if (!dst || avail < SGX_TEST_DST_W * SGX_TEST_DST_H * 4)
		return -ENOMEM;
	if (!sgx->blt_ready)
		return -ENODEV;
	for (y = 0; y < SGX_TEST_SRC_H; y++)
		for (x = 0; x < SGX_TEST_SRC_W; x++)
			src[y * SGX_TEST_SRC_W + x] = sgx_test_pat(x, y);
	for (y = 0; y < SGX_TEST_DST_H * SGX_TEST_DST_W; y++)
		dst[y] = SGX_TEST_CLEAR;
	wmb();
	dev_info(sgx->dev, "stage C: cases 0x%03x, transfer tail at +0x%x, tq_shift 0x%x, PBE word 0x%08x\n",
		 selftest_mask, sgx_tq_tail(sgx), sgx->var->tq_shift,
		 pbe_r0 ? pbe_r0 : sgx->var->pbe_r0);

	for (i = 0; i < ARRAY_SIZE(tests); i++, n++) {
		u32 alt = 0;

		if (!(selftest_mask & BIT(i))) {
			pass++;		/* skipped: counted as not failed */
			continue;
		}

		ret = sgx_test_one(sgx, &tests[i], src, dst, &alt);
		if (ret == -EIO)
			sgx_test_scan(sgx, &tests[i], src, dst);
		if (ret == -EIO || !ret)
			pass += !ret;
		else
			goto out;	/* the engine is out of service */
		if (tests[i].rot == 1 && tests[i].zoom == 1)
			alt1 = alt;
		if (tests[i].rot == 3 && tests[i].zoom == 1)
			alt3 = alt;
	}
	/* blt_quad's sense, as measured: both small turns matched the other
	 * way round -> swap them for simpledrm */
	if (alt1 == 64 * 32 && alt3 == 64 * 32) {
		sgx->blt_rot90 = 1;
		dev_warn(sgx->dev, "stage C: the engine turns the other way: simpledrm's 90 is rot 1\n");
	}
	for (i = 0; i < ARRAY_SIZE(big); i++, n++) {
		if (!(selftest_mask & BIT(ARRAY_SIZE(tests) + i))) {
			pass++;
			continue;
		}
		ret = sgx_test_one(sgx, &big[i], src, dst, NULL);
		if (ret == -EIO)
			sgx_test_scan(sgx, &big[i], src, dst);
		if (ret && ret != -EIO)
			goto out;
		pass += !ret;
	}

	/* the speed of a full-screen copy as stage D does it, 20 times */
	if (pass != n || (selftest_mask & 0x180) != 0x180)
		goto out;
	t0 = ktime_get();
	for (i = 0; i < 20; i++) {
		struct sgx_surf s = { .va = SGX_TEST_SRC_VA, .w = SGX_TEST_SRC_W,
				      .h = SGX_TEST_SRC_H, .stride = SGX_TEST_SRC_W };
		struct sgx_surf d = { .va = SGX_TEST_DST_VA, .w = SGX_TEST_DST_W,
				      .h = SGX_TEST_DST_H, .stride = SGX_TEST_DST_W };

		ret = sgx_blt_run(sgx, &s, 0, &d, sgx->blt_rot90, NULL, BLT_SYNC, accel_cc);
		if (ret)
			break;
	}
	us = ktime_us_delta(ktime_get(), t0);
	if (!ret)
		dev_info(sgx->dev, "stage C: full screen 768x1024 -> 2048x1536 turned, zoom 2: %lld us a copy (20 copies)\n",
			 div_s64(us, 20));
out:
	sgx->test_ok = pass == ARRAY_SIZE(tests) + ARRAY_SIZE(big) && (selftest_mask & 0x1ff) == 0x1ff;
	dev_info(sgx->dev, "stage C: %s: %u of %zu cases passed (engine %s); simpledrm 90 = rot %u\n",
		 sgx->test_ok ? "PASS" : "FAIL", pass, ARRAY_SIZE(tests) + ARRAY_SIZE(big),
		 ret && ret != -EIO ? "out of service" : "working", sgx->blt_rot90);
	return sgx->test_ok ? 0 : -EIO;
}

#if SGX_HAVE_SIMPLEDRM_ACCEL
/* ---- stage D: simpledrm's turned copy on the 2D engine ----------------------- */

/* simpledrm's framebuffers (the compositor's dumb buffers, shmem pages),
 * mapped into the GPU 16 MiB apiece, kept while the same pages come back
 * (a compositor flips between two or three) */
#define SGX_ACCEL_VA		0xb8000000u
#define SGX_ACCEL_SLOTS		4
#define SGX_ACCEL_SLOT_SIZE	SZ_16M
#define SGX_ACCEL_MAX_PAGES	(SGX_ACCEL_SLOT_SIZE >> PAGE_SHIFT)

struct sgx_accel_slot {
	struct page **pages;
	dma_addr_t *dma;
	unsigned int n;
	u64 used;
};

struct sgx_accel {
	struct mutex lock;
	struct sgx_accel_slot slot[SGX_ACCEL_SLOTS];
	struct page **tmp;
	u64 tick, copies, fails, remaps, pixels, ns, max_ns;
	bool registered;
};

static void sgx_accel_slot_clear(struct apple_sgx *sgx, unsigned int i)
{
	struct sgx_accel_slot *sl = &sgx->accel->slot[i];
	unsigned int k;

	if (!sl->n)
		return;
	apple_sgx_mmu_unmap(sgx, SGX_ACCEL_VA + i * SGX_ACCEL_SLOT_SIZE, sl->n * PAGE_SIZE);
	for (k = 0; k < sl->n; k++)
		if (sl->dma[k])
			dma_unmap_page(sgx->dev, sl->dma[k], PAGE_SIZE, DMA_TO_DEVICE);
	memset(sl->dma, 0, SGX_ACCEL_MAX_PAGES * sizeof(*sl->dma));
	sl->n = 0;
}

/* the slot holding these pages, mapping them into the least used if none */
static int sgx_accel_slot(struct apple_sgx *sgx, unsigned int n)
{
	struct sgx_accel *a = sgx->accel;
	unsigned int i, k, lru = 0;
	int ret;

	for (i = 0; i < SGX_ACCEL_SLOTS; i++) {
		if (a->slot[i].n == n && !memcmp(a->slot[i].pages, a->tmp, n * sizeof(*a->tmp))) {
			a->slot[i].used = ++a->tick;
			return i;
		}
		if (a->slot[i].used < a->slot[lru].used)
			lru = i;
	}
	sgx_accel_slot_clear(sgx, lru);
	for (k = 0; k < n; k++) {
		dma_addr_t dma = dma_map_page(sgx->dev, a->tmp[k], 0, PAGE_SIZE, DMA_TO_DEVICE);

		if (dma_mapping_error(sgx->dev, dma)) {
			ret = -ENOMEM;
			goto fail;
		}
		a->slot[lru].dma[k] = dma;
		a->slot[lru].pages[k] = a->tmp[k];
		a->slot[lru].n = k + 1;
		ret = apple_sgx_mmu_map(sgx, SGX_ACCEL_VA + lru * SGX_ACCEL_SLOT_SIZE + k * PAGE_SIZE,
					dma, PAGE_SIZE, SGX_PTE_CACHECONSISTENT);
		if (ret)
			goto fail;
	}
	a->slot[lru].used = ++a->tick;
	a->remaps++;
	return lru;
fail:
	sgx_accel_slot_clear(sgx, lru);
	return ret;
}

static int sgx_accel_copy(void *priv, const struct simpledrm_accel_copy *c)
{
	struct apple_sgx *sgx = priv;
	struct sgx_accel *a = sgx->accel;
	unsigned long base = (unsigned long)c->src & PAGE_MASK;
	u32 off = (unsigned long)c->src & ~PAGE_MASK, z = c->zoom, n, k;
	u32 w = drm_rect_width(&c->clip), h = drm_rect_height(&c->clip), dx, dy, rot;
	struct sgx_surf s, d;
	ktime_t t0 = ktime_get();
	u64 ns;
	int ret, slot;

	if (!apple_sgx_up(sgx) || !sgx->fb_w)
		return -ENODEV;
	if (c->scan_width != sgx->fb_w || c->scan_height != sgx->fb_h ||
	    c->scan_pitch != sgx->fb_stride * 4 || (z != 1 && z != 2) ||
	    (c->rotation != 90 && c->rotation != 270) || (c->src_pitch & 15) ||
	    c->clip.x1 < 0 || c->clip.y1 < 0 || !w || !h ||
	    c->clip.x2 > (int)c->fb_width || c->clip.y2 > (int)c->fb_height)
		return -EINVAL;
	n = DIV_ROUND_UP(off + c->src_pitch * c->fb_height, PAGE_SIZE);
	if (n > SGX_ACCEL_MAX_PAGES || h * z > 2048 || w * z > 2048)
		return -E2BIG;
	/* the box on the scanout, as simpledrm_blit_rotated_c places it */
	if (c->rotation == 90) {
		dx = sgx->fb_w - c->clip.y2 * z;
		dy = c->clip.x1 * z;
		rot = sgx->blt_rot90;
	} else {
		dx = c->clip.y1 * z;
		dy = sgx->fb_h - c->clip.x2 * z;
		rot = sgx->blt_rot90 ^ 2;
	}
	if (!sgx_fb_rect_ok(sgx, dx, dy, h * z, w * z))
		return -EINVAL;

	mutex_lock(&a->lock);
	for (k = 0; k < n; k++) {
		const void *p = (const void *)(base + k * PAGE_SIZE);

		a->tmp[k] = is_vmalloc_addr(p) ? vmalloc_to_page(p) :
			    virt_addr_valid(p) ? virt_to_page(p) : NULL;
		if (!a->tmp[k]) {
			ret = -EFAULT;
			goto out;
		}
	}
	slot = sgx_accel_slot(sgx, n);
	if (slot < 0) {
		ret = slot;
		goto out;
	}
	s.va = SGX_ACCEL_VA + slot * SGX_ACCEL_SLOT_SIZE + off +
	       c->clip.y1 * c->src_pitch + c->clip.x1 * 4;
	s.w = w;
	s.h = h;
	s.stride = c->src_pitch / 4;
	sgx_fb_surf(sgx, &d, dx, dy, h * z, w * z);
	ret = sgx_blt_run(sgx, &s, 0, &d, rot, NULL, BLT_SYNC, READ_ONCE(accel_cc));
out:
	ns = ktime_to_ns(ktime_sub(ktime_get(), t0));
	if (ret) {
		a->fails++;
		dev_err_ratelimited(sgx->dev, "stage D: copy %ux%u failed: %d (CPU copies it)\n",
				    w, h, ret);
	} else {
		a->copies++;
		a->pixels += w * h;
		a->ns += ns;
		a->max_ns = max(a->max_ns, ns);
	}
	mutex_unlock(&a->lock);
	return ret;
}

static const struct simpledrm_accel_ops sgx_accel_ops = {
	.copy = sgx_accel_copy,
};

static int sgx_accel_show(struct seq_file *m, void *unused)
{
	struct apple_sgx *sgx = m->private;
	struct sgx_accel *a = sgx->accel;
	unsigned int i;

	mutex_lock(&a->lock);
	seq_printf(m, "registered %d copies %llu fails %llu remaps %llu upright_pixels %llu\n",
		   a->registered, a->copies, a->fails, a->remaps, a->pixels);
	if (a->copies)
		seq_printf(m, "avg_us %llu max_us %llu ns_per_pixel %llu\n",
			   div_u64(a->ns, a->copies * 1000), div_u64(a->max_ns, 1000),
			   a->pixels ? div64_u64(a->ns, a->pixels) : 0);
	for (i = 0; i < SGX_ACCEL_SLOTS; i++)
		seq_printf(m, "slot %u va 0x%08x pages %u\n", i,
			   SGX_ACCEL_VA + i * SGX_ACCEL_SLOT_SIZE, a->slot[i].n);
	seq_printf(m, "rot90 %u accel_cc 0x%x\n", sgx->blt_rot90, READ_ONCE(accel_cc));
	mutex_unlock(&a->lock);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(sgx_accel);

static int sgx_accel_init(struct apple_sgx *sgx)
{
	struct sgx_accel *a;
	unsigned int i;
	int ret;

	a = devm_kzalloc(sgx->dev, sizeof(*a), GFP_KERNEL);
	if (!a)
		return -ENOMEM;
	mutex_init(&a->lock);
	a->tmp = devm_kcalloc(sgx->dev, SGX_ACCEL_MAX_PAGES, sizeof(*a->tmp), GFP_KERNEL);
	if (!a->tmp)
		return -ENOMEM;
	for (i = 0; i < SGX_ACCEL_SLOTS; i++) {
		a->slot[i].pages = devm_kcalloc(sgx->dev, SGX_ACCEL_MAX_PAGES,
						sizeof(*a->slot[i].pages), GFP_KERNEL);
		a->slot[i].dma = devm_kcalloc(sgx->dev, SGX_ACCEL_MAX_PAGES,
					      sizeof(*a->slot[i].dma), GFP_KERNEL);
		if (!a->slot[i].pages || !a->slot[i].dma)
			return -ENOMEM;
	}
	sgx->accel = a;
	if (!sgx->fb_w)
		return -ENODEV;
	ret = simpledrm_accel_register(&sgx_accel_ops, sgx);
	if (ret)
		return ret;
	a->registered = true;
	debugfs_create_file("accel", 0400, sgx->debugfs, sgx, &sgx_accel_fops);
	return 0;
}

/* simpledrm first (waits for a copy in progress), then the mappings */
static void sgx_accel_stop(struct apple_sgx *sgx)
{
	struct sgx_accel *a = sgx->accel;

	if (!a)
		return;
	if (a->registered) {
		simpledrm_accel_unregister(&sgx_accel_ops);
		a->registered = false;
	}
}

static void sgx_accel_free(struct apple_sgx *sgx)
{
	unsigned int i;

	if (!sgx->accel)
		return;
	mutex_lock(&sgx->accel->lock);
	for (i = 0; i < SGX_ACCEL_SLOTS; i++)
		sgx_accel_slot_clear(sgx, i);
	mutex_unlock(&sgx->accel->lock);
}

#else /* !SGX_HAVE_SIMPLEDRM_ACCEL */

static int sgx_accel_init(struct apple_sgx *sgx)
{
	return -EOPNOTSUPP;
}

static void sgx_accel_stop(struct apple_sgx *sgx) { }
static void sgx_accel_free(struct apple_sgx *sgx) { }

#endif /* SGX_HAVE_SIMPLEDRM_ACCEL */

/* rmmod: nothing of the GPU's may run once its buffers are freed (devres,
 * after remove).  The microkernel is asked to power off, as iOS's deinit
 * does; then every core and the master's modules are held in soft reset;
 * the power states go off after the buffers (devres order). */
static void sgx_shutdown(struct apple_sgx *sgx)
{
	int ret;

	mutex_lock(&sgx->lock);
	if (sgx->irq_on) {
		disable_irq(sgx->irq);
		sgx->irq_on = false;
	}
	if (sgx->boot_result == 1) {
		ret = sgx_power_cmd(sgx, SGX_POWERCMD_POWEROFF);
		if (ret)
			dev_warn(sgx->dev, "microkernel did not power off (%d); resetting anyway\n",
				 ret);
	}
	sgx_write(sgx, SGX_MASTER_SOFT_RESET,
		  SGX_MASTER_RESET_ALL | GENMASK(sgx->ncores - 1, 0));
	udelay(10);
	sgx->boot_result = 0;
	mutex_unlock(&sgx->lock);
	dev_info(sgx->dev, "GPU held in reset; power states off next\n");
}

/* stages B to D, after stage A's probe.  Each failure is reported and stops
 * there, the driver staying bound so that debugfs can be read and rmmod
 * cleans up. */
static void sgx_stages(struct apple_sgx *sgx)
{
	int ret;

	if (sgx->stage >= 3) {
		mutex_lock(&sgx->lock);
		ret = sgx_bufs_alloc(sgx);
		if (!ret)
			ret = sgx_test_map(sgx);
		mutex_unlock(&sgx->lock);
		if (ret) {
			dev_err(sgx->dev, "stage C: test memory: %d; stopping at stage B\n", ret);
			sgx->stage = 2;
		}
	}

	mutex_lock(&sgx->lock);
	ret = sgx_boot(sgx);
	mutex_unlock(&sgx->lock);
	if (ret) {
		dev_err(sgx->dev, "stage B: FAIL: microkernel did not start (%d); see apple-sgx/regs, then rmmod\n",
			ret);
		return;
	}
	sgx_heartbeat(sgx);
	mutex_lock(&sgx->lock);
	/* DUMMYTRANSFER: the microkernel only writes the completion */
	ret = sgx_tq_cmd(sgx, 0x20, 0x5a5a0b0b);
	mutex_unlock(&sgx->lock);
	if (ret) {
		dev_err(sgx->dev, "stage B: FAIL: no-op transfer not completed (%d)\n", ret);
		return;
	}
	dev_info(sgx->dev, "stage B: PASS: microkernel up, kernel CCB and transfer queue answer\n");
	if (sgx->stage < 3)
		return;

	ret = sgx_selftest(sgx);
	if (ret || sgx->stage < 4)
		return;

	if (accel_rot90 == 1 || accel_rot90 == 3)
		sgx->blt_rot90 = accel_rot90;
	ret = sgx_accel_init(sgx);
	if (ret)
		dev_err(sgx->dev, "stage D: not registered with simpledrm: %d\n", ret);
	else
		dev_info(sgx->dev, "stage D: simpledrm's turned copies now on the 2D engine (simpledrm.accel=0 to stop; debugfs apple-sgx/accel)\n");
}

/* ---- the device ----------------------------------------------------------- */

static void sgx_power_off(void *data)
{
	struct apple_sgx *sgx = data;

	clk_bulk_disable_unprepare(sgx->num_clks, sgx->clks);
}

static int apple_sgx_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct apple_sgx *sgx;
	struct resource *res;
	u32 id, rev, cid, crev, mc;
	unsigned int n, cores;
	bool legacy;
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
	sgx->var = of_device_get_match_data(dev);
	if (!sgx->var)
		return -ENODEV;
	sgx->clock_khz = clock_khz ? clock_khz : sgx->var->clock_khz;
	sgx->blt_rot90 = 3;
	legacy = stage < 0 && sgx->var->legacy_full;
	sgx->stage = legacy ? SGX_STAGE_MAX : clamp(stage, 0, SGX_STAGE_MAX);
	sgx->det_ctx0 = sgx->var->det_ctx0;
	sgx->det_ctx1 = sgx->var->det_ctx1;
	sgx->det_busy = sgx->var->det_busy;
	/* (the P103 ADT has no brn_* property, and the 554 kext sets no
	 * bypass bits; the property stays an A5 thing) */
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
	platform_set_drvdata(pdev, sgx);

	/* stage 0: bound, and not one access to the GPU or its power */
	if (sgx->stage == 0) {
		dev_info(dev, "%s: stage 0, GPU untouched (rmmod, then insmod with stage=1 power+init, 2 +microkernel, 3 +2D test, 4 +simpledrm copies)\n",
			 sgx->var->name);
		return 0;
	}
	dev_info(dev, "%s: stage %d%s\n", sgx->var->name, sgx->stage, legacy ? " (all, the A5's default)" : "");

	/* GFX_SYS, then GFX: clk_bulk enables in DT order. */
	sgx->num_clks = devm_clk_bulk_get_all(dev, &sgx->clks);
	if (sgx->num_clks < 0)
		return dev_err_probe(dev, sgx->num_clks, "no power-state clocks\n");
	ret = clk_bulk_prepare_enable(sgx->num_clks, sgx->clks);
	if (ret)
		return dev_err_probe(dev, ret, "cannot power the GPU on\n");
	ret = devm_add_action_or_reset(dev, sgx_power_off, sgx);
	if (ret)
		return ret;
	sgx->powered = true;

	/* The master answers as soon as it has power.  ncores is still 0, so
	 * only master reads get through. */
	mc = sgx_read(sgx, SGX_MASTER_CORE);
	id = sgx_read(sgx, SGX_MASTER_CORE_ID);
	rev = sgx_read(sgx, SGX_MASTER_CORE_REVISION);
	cores = SGX_CORE_ID_CORES(id) + sgx->var->cores_add;
	dev_info(dev, "stage A: MASTER_CORE 0x%08x CORE_ID 0x%08x CORE_REVISION 0x%08x (rev %u.%u.%u, %u cores)\n",
		 mc, id, rev, (rev >> 16) & 0xff, (rev >> 8) & 0xff, rev & 0xff, cores);
	/* A dead or unclocked block reads back all ones or zeros, or what
	 * this SoC's bus gives where nothing answers. */
	if (id == 0 || id == ~0u || (sgx->var->dead_bus && id == sgx->var->dead_bus))
		return dev_err_probe(dev, -ENODEV, "stage A: FAIL: CORE_ID 0x%08x -- powered?\n", id);
	if (sgx->var->core_id && SGX_CORE_ID_ID(id) != sgx->var->core_id)
		return dev_err_probe(dev, -ENODEV,
				     "CORE_ID 0x%08x is not an %s -- powered?\n", id,
				     sgx->var->name);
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
				"stage A: FAIL: core %u: CORE_ID 0x%08x rev 0x%08x, master 0x%08x 0x%08x\n",
				n, cid, crev, id, rev);
		dev_info(dev, "stage A: core %u: CORE_ID 0x%08x CLKGATECTL 0x%08x CLKGATECTL2 0x%08x CLKGATESTATUS 0x%08x\n",
			 n, cid, sgx_read(sgx, SGX_CORE(n) + SGX_CLKGATECTL),
			 sgx_read(sgx, SGX_CORE(n) + SGX_CLKGATECTL2),
			 sgx_read(sgx, SGX_CORE(n) + SGX_CLKGATESTATUS));
	}
	dev_info(dev, "stage A: MASTER_CORE 0x%08x CLKGATECTL 0x%08x CLKGATESTATUS 0x%08x CLKGATECTL2 0x%08x CLKGATESTATUS2 0x%08x SOFT_RESET 0x%08x SLC_CTRL 0x%08x\n",
		 sgx_read(sgx, SGX_MASTER_CORE), sgx_read(sgx, SGX_MASTER_CLKGATECTL),
		 sgx_read(sgx, SGX_MASTER_CLKGATESTATUS), sgx_read(sgx, SGX_MASTER_CLKGATECTL2),
		 sgx_read(sgx, SGX_MASTER_CLKGATESTATUS2), sgx_read(sgx, SGX_MASTER_SOFT_RESET),
		 sgx_read(sgx, SGX_MASTER_SLC_CTRL));

	/* Requested now, switched on only by a microkernel boot with irq=1. */
	sgx->irq = platform_get_irq_optional(pdev, 0);
	if (sgx->irq > 0) {
		ret = devm_request_irq(dev, sgx->irq, sgx_irq_handler,
				       IRQF_NO_AUTOEN, dev_name(dev), sgx);
		if (ret)
			return dev_err_probe(dev, ret, "interrupt %d\n", sgx->irq);
	}

	dev_info(dev, "%sMP%u rev %u.%u.%u, %u core(s) up, clocks %s, timer %u kHz\n",
		 sgx->var->name, sgx->ncores, (rev >> 16) & 0xff, (rev >> 8) & 0xff,
		 rev & 0xff, sgx->ncores, clock_mode == 1 ? "on" : "auto", sgx->clock_khz);

	sgx->debugfs = debugfs_create_dir("apple-sgx", NULL);
	debugfs_create_file("regs", 0400, sgx->debugfs, sgx, &sgx_regs_fops);
	debugfs_create_file("boot", 0200, sgx->debugfs, sgx, &sgx_boot_fops);
	debugfs_create_file("cmd", 0200, sgx->debugfs, sgx, &sgx_cmd_fops);
	debugfs_create_file("mem", 0600, sgx->debugfs, sgx, &sgx_mem_fops);
	dev_info(dev, "stage A: PASS%s\n", sgx->stage > 1 ? "" : " (stage=2 next: the microkernel)");

	if (render_node > 0 || (render_node < 0 && sgx->var->legacy_full)) {
		ret = apple_sgx_drm_init(sgx);
		if (ret) {
			debugfs_remove_recursive(sgx->debugfs);
			return dev_err_probe(dev, ret, "render node\n");
		}
	}
	if (legacy) {
		if (autoboot)
			schedule_work(&sgx->boot_work);
		return 0;
	}
	if (sgx->stage >= 2)
		sgx_stages(sgx);
	return 0;
}

static void apple_sgx_remove(struct platform_device *pdev)
{
	struct apple_sgx *sgx = platform_get_drvdata(pdev);

	if (!sgx->powered)	/* stage 0: nothing was touched */
		return;
	sgx_accel_stop(sgx);
	cancel_work_sync(&sgx->boot_work);
	apple_sgx_drm_fini(sgx);
	debugfs_remove_recursive(sgx->debugfs);
	sgx_shutdown(sgx);
	sgx_accel_free(sgx);
}

static const struct of_device_id apple_sgx_of_match[] = {
	{ .compatible = "apple,s5l8940x-sgx", .data = &sgx_543 },
	{ .compatible = "apple,s5l8955x-sgx", .data = &sgx_554 },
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

MODULE_DESCRIPTION("Apple S5L8940X/S5L8955X PowerVR SGX543MP2/SGX554MP4: microkernel, queues, render node");
MODULE_FIRMWARE(SGX_FW_NAME);
MODULE_FIRMWARE("apple/sgx554.fw");
MODULE_LICENSE("GPL");
