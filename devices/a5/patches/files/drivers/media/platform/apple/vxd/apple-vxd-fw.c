// SPDX-License-Identifier: GPL-2.0
/*
 * Apple VXD - boot the resident DEVA firmware on the MTX core
 *
 * The DEVA image (REL_812.0_14_Deva, 97,944 bytes, built 08/11/2016) ships
 * inside the iOS AppleD5500 kext; it is loaded as apple/vxd-deva.bin
 * (sha256 bf5167652e81540471aaca141943fd33d71c3990c137f145471305f5f5ade83b).
 *
 * The sequence follows AppleD5500/CPVDECCore's call and write order:
 *
 *   PrepareCore:
 *     known state v1, core discovery (InitializeCoreConfig), firmware
 *     buffer allocation (dma + GART map + copy)
 *   LoadFirmwareAndStartCore:
 *     known state v1 (again), the clock save/quiesce/restore sequence,
 *     known state v2, ProcessorInitialise (MMU + comms rings), the MTX
 *     boot block, 0x418 = 0x100000, post-boot-init registers
 *   poll 0x2014 for 0xa5a5a5a5, then read 0x2024 / 0x2018
 */
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/slab.h>

#include "apple-vxd.h"

/*
 * PollMSVDX [E]: poll until (val & mask) == match, 1 ms steps, until the
 * millisecond timeout.
 */
static int vxd_poll_msvdx(struct apple_vxd_dev *vxd, u32 off, u32 mask,
			  u32 match, unsigned long timeout_ms)
{
	u32 val;

	return readl_poll_timeout(vxd->regs + off, val, (val & mask) == match,
				  1000, timeout_ms * 1000);
}

/*
 * SetClocks [E]: write default, verify the read-back, then write the
 * value.  The kext's read-back check is an assert-and-continue (only the
 * register polls below decide), so a mismatch is a warning here, not a
 * boot abort.
 */
static void vxd_set_clocks(struct apple_vxd_dev *vxd, u32 val)
{
	u32 readback;

	vxd_write(vxd, VXD_REG_CR_PVDEC_MAN_CLK_ENABLE, VXD_CLK_ENABLE_DEFAULT);
	readback = vxd_read(vxd, VXD_REG_CR_PVDEC_MAN_CLK_ENABLE);
	if (readback != VXD_CLK_ENABLE_DEFAULT)
		dev_warn(vxd->dev,
			 "SetClocks - core register write differs from read (wrote %#x, read %#x): core not powered/clocked?\n",
			 VXD_CLK_ENABLE_DEFAULT, readback);

	vxd_write(vxd, VXD_REG_CR_PVDEC_MAN_CLK_ENABLE, val);
}

/*
 * Known state v1 [E] (CPVDECCore fffffff006297f94) - called by both
 * PrepareCore and LoadFirmwareAndStartCore; two attempts, then the
 * epilogue writes.  Every attempt: clocks on, pipe resets, CMD_CTRL
 * pulse 0xffff0000/0/1 with a busy-clear poll, then the MTX clock select
 * poll.
 */
static int vxd_known_state_v1(struct apple_vxd_dev *vxd, const char *which)
{
	unsigned int attempt, pipe;
	int ret;

	for (attempt = 0; attempt < 2; attempt++) {
		vxd_set_clocks(vxd, VXD_CLK_ENABLE_ALL);

		for (pipe = 1; pipe <= vxd->num_pixel_pipes; pipe++) {
			vxd_write(vxd, VXD_REG_CMD_KICK, pipe);
			vxd_write(vxd, VXD_REG_PIPE_CTRL, 0xffffffff);
		}

		for (pipe = 1; pipe <= vxd->num_entropy_pipes; pipe++) {
			vxd_write(vxd, VXD_REG_CMD_KICK, pipe);
			vxd_write(vxd, VXD_REG_PIPE_SET_0, 0xffffffff);
		}

		vxd_write(vxd, VXD_REG_CMD_CTRL, VXD_CMD_CTRL_RESET);
		vxd_read(vxd, VXD_REG_CMD_CTRL);	/* APB flush read [E] */
		vxd_write(vxd, VXD_REG_CMD_CTRL, 0);
		vxd_write(vxd, VXD_REG_CMD_CTRL, 1);

		ret = vxd_poll_msvdx(vxd, VXD_REG_CMD_CTRL, 1, 0, 100);
		if (ret) {
			dev_err(vxd->dev,
				"known state v1 (%s): 0x400 busy poll attempt %u failed: %d\n",
				which, attempt, ret);
			return ret;
		}

		vxd_write(vxd, VXD_REG_MTX_MAN_CLK_ENABLE, VXD_MTX_CLK_SEL);
		ret = vxd_poll_msvdx(vxd, VXD_REG_MTX_MAN_CLK_ENABLE,
				     VXD_MTX_CLK_SEL, 0, 100);
		if (ret) {
			dev_err(vxd->dev,
				"known state v1 (%s): 0x1008 poll attempt %u failed: %d\n",
				which, attempt, ret);
			return ret;
		}
	}

	/* Epilogue [E]: host interrupt disabled, pending causes cleared. */
	vxd_write(vxd, VXD_REG_IRQ_ENABLE, 0);
	vxd_write(vxd, VXD_REG_IRQ_CLEAR, 0xffff0000);
	return 0;
}

/*
 * Known state v2 [E] (fffffff0062980fc) - immediately before
 * ProcessorInitialise; same reset value, but the MTX clock poll runs on
 * the first attempt only and the epilogue differs.
 */
static int vxd_known_state_v2(struct apple_vxd_dev *vxd)
{
	unsigned int attempt, pipe;
	int ret;

	for (attempt = 0; attempt < 2; attempt++) {
		vxd_set_clocks(vxd, VXD_CLK_ENABLE_ALL);

		for (pipe = 1; pipe <= vxd->num_pixel_pipes; pipe++) {
			vxd_write(vxd, VXD_REG_CMD_KICK, pipe);
			vxd_write(vxd, VXD_REG_PIPE_CTRL, 0xffffffff);
		}

		for (pipe = 1; pipe <= vxd->num_entropy_pipes; pipe++) {
			vxd_write(vxd, VXD_REG_CMD_KICK, pipe);
			vxd_write(vxd, VXD_REG_PIPE_SET_0, 0xffffffff);
		}

		vxd_write(vxd, VXD_REG_CMD_CTRL, VXD_CMD_CTRL_RESET);
		vxd_read(vxd, VXD_REG_CMD_CTRL);	/* APB flush read [E] */
		vxd_write(vxd, VXD_REG_CMD_CTRL, 0);

		if (!attempt) {
			vxd_write(vxd, VXD_REG_MTX_MAN_CLK_ENABLE,
				  VXD_MTX_CLK_SEL);
			ret = vxd_poll_msvdx(vxd, VXD_REG_MTX_MAN_CLK_ENABLE,
					     VXD_MTX_CLK_SEL, 0, 100);
			if (ret)
				return ret;
		}
	}

	vxd_read(vxd, VXD_REG_COMMS_STATE);
	vxd_write(vxd, VXD_REG_IRQ_CLEAR, 0xffffffff);
	return 0;
}

/*
 * Core discovery [E] (InitializeCoreConfig fffffff006299330, head only):
 * the entropy-pipe feature flag, a clock save-and-set to the firmware
 * value, and the per-pixel-pipe config write with the pipe status reads.
 * The kext's per-pipe register recompute (a few hundred lines of bitfield
 * algebra on the statuses) is not reproduced; the boot works with the
 * constructor defaults.
 */
static void vxd_discover_core(struct apple_vxd_dev *vxd)
{
	u32 pipe, status = 0, maxa = 0;

	vxd->cfg_flags = ((vxd->num_entropy_pipes != 0) << 21);

	/*
	 * save 0x440, set the firmware clock value [E].  The saved value is
	 * not restored in this prologue, so only the read is kept, in the
	 * kext's order.
	 */
	vxd_read(vxd, VXD_REG_CR_PVDEC_MAN_CLK_ENABLE);
	vxd_set_clocks(vxd, VXD_CLK_ENABLE_FW);

	for (pipe = 1; pipe <= vxd->num_pixel_pipes; pipe++) {
		vxd_write(vxd, VXD_REG_CMD_KICK, pipe);
		vxd_write(vxd, VXD_REG_PIPE_CTRL, 0x20000);
		status |= vxd_read(vxd, VXD_REG_PIPE_STATUS);
		maxa = max(maxa, vxd_read(vxd, VXD_REG_PIPE_STATUS_2) & 0x3);
	}
	vxd->pipe_status_cfg = status;
	vxd->pipe_status_2_max = maxa;
}

/*
 * The clock quiesce sequence [E] (sub_fffffff0062995cc, between the second known
 * state v1 and the boot): save 0x440, set the firmware value, touch the
 * pixel pipes with 0x20000, then restore the saved value.
 */
static void vxd_quiesce_clocks(struct apple_vxd_dev *vxd)
{
	u32 saved, pipe;

	saved = vxd_read(vxd, VXD_REG_CR_PVDEC_MAN_CLK_ENABLE);
	vxd_set_clocks(vxd, VXD_CLK_ENABLE_FW);

	for (pipe = 1; pipe <= vxd->num_pixel_pipes; pipe++) {
		vxd_write(vxd, VXD_REG_CMD_KICK, pipe);
		vxd_write(vxd, VXD_REG_PIPE_CTRL, 0x20000);
	}

	vxd_set_clocks(vxd, saved);
}

/*
 * ProcessorInitialise [E]: message ring setup and MMU programming.  The
 * 0x202c flags take the !core[0xc0] branch (0x1000000); the 0x1003000
 * branch and the meaning of core[0xc0] are not known.
 */
static void vxd_processor_initialise(struct apple_vxd_dev *vxd)
{
	/* This core always programs its GART before MTX boot: there is no
	 * DART and no other address path [E].
	 */
	vxd_read(vxd, VXD_REG_MTX_MMU_CFG0);
	vxd_write(vxd, VXD_REG_MTX_MMU_0, 0);
	vxd_write(vxd, VXD_REG_MTX_MMU_DIR_ADR,
		  (u32)((u64)vxd->gart.dir_dma >> 8));
	vxd_write(vxd, VXD_REG_MTX_MMU_MODE,
		  vxd->mmu_40bit ? VXD_MTX_MMU_MODE_40BIT : 0);

	vxd_write(vxd, VXD_REG_FW_READY_MAGIC, 0);
	vxd_write(vxd, VXD_REG_COMMS_MSG_COUNT, 200);
	vxd_write(vxd, VXD_REG_FW_PC, 0);
	vxd_write(vxd, VXD_REG_TO_HOST_RD_INDEX, 0);
	vxd_write(vxd, VXD_REG_TO_HOST_WR_INDEX, 0);
	vxd_write(vxd, VXD_REG_TO_MTX_RD_INDEX, 0);
	vxd_write(vxd, VXD_REG_TO_MTX_WR_INDEX, 0);
	vxd_write(vxd, VXD_REG_COMMS_2008, 0);
	vxd_write(vxd, VXD_REG_COMMS_FLAGS, 0x1000000 | 0x60);

	vxd_read(vxd, VXD_REG_COMMS_STATE);
}

/* MTX boot block programming [E] (BootFirmware). */
static void vxd_boot_mtx(struct apple_vxd_dev *vxd, u32 fw_words)
{
	vxd_write(vxd, VXD_REG_CMD_KICK, 1);
	vxd_set_clocks(vxd, VXD_CLK_ENABLE_FW);

	vxd_write(vxd, VXD_REG_PIPE_CTRL, 0x30000);
	vxd_write(vxd, VXD_REG_ENTDEC_0_CFG, 0);
	vxd_write(vxd, VXD_REG_ENTDEC_0_SIZE,
		  (((fw_words + 15) & ~7) & ~0x10000) | 0x10000);
	vxd_write(vxd, VXD_REG_DMAC_STATUS, VXD_DMAC_STATUS_FLUSH);
	vxd_write(vxd, VXD_REG_PIPE_4004, 0);

	/* Boot block; BOOT_5 first (MTX clock enable; order is [E]). */
	vxd_write(vxd, VXD_REG_MTX_BOOT_5, VXD_MTX_BOOT_5_ENABLE);
	vxd_write(vxd, VXD_REG_MTX_BOOT_3, 0);
	vxd_write(vxd, VXD_REG_MTX_BOOT_FW_ADR, vxd->fw_dev_va);
	vxd_write(vxd, VXD_REG_MTX_BOOT_4, VXD_MTX_BOOT_4_VALUE);
	vxd_write(vxd, VXD_REG_MTX_BOOT_2, VXD_MTX_BOOT_2_VALUE);
	vxd_write(vxd, VXD_REG_MTX_BOOT_1,
		  VXD_MTX_BOOT_1_STAGE0 | fw_words);
	vxd_write(vxd, VXD_REG_MTX_BOOT_1,
		  VXD_MTX_BOOT_1_STAGE1 | fw_words);

	vxd_read(vxd, VXD_REG_COMMS_STATE);
}

/*
 * Post-boot-init [E]: comms flags, MTX_CTRL read-modify-write (bits 0 and
 * 16 come from core flags, zero on a fresh core) and the per-pipe
 * registers.  The pipe configuration values are the CPVDECCore constructor
 * defaults recovered from __TEXT.__const (the per-pipe recompute in
 * InitializeCoreConfig is not reproduced).
 */
static void vxd_post_boot_init(struct apple_vxd_dev *vxd)
{
	unsigned int pipe;
	u32 val;

	vxd_write(vxd, VXD_REG_COMMS_FLAGS, 0x1000000 | 0x60);

	val = vxd_read(vxd, VXD_REG_MTX_CTRL);
	val &= VXD_MTX_CTRL_KEEP_MASK;
	vxd_write(vxd, VXD_REG_MTX_CTRL, val);

	/* 0x460 selects the pipe (from 1) the per-pipe registers address. */
	for (pipe = 1; pipe <= vxd->num_pipes; pipe++) {
		vxd_write(vxd, VXD_REG_CMD_KICK, pipe);
		vxd_write(vxd, VXD_REG_PIPE_CR0, 0);
		vxd_write(vxd, VXD_REG_PIPE_CR1, 0x4ce);
		vxd_write(vxd, VXD_REG_PIPE_CR2, 0);
		vxd_write(vxd, VXD_REG_PIPE_CR3, 0x2008);
	}
	vxd_write(vxd, VXD_REG_CMD_KICK, 1);
	vxd_write(vxd, VXD_REG_PIPE_SET_1, 0);
	vxd_write(vxd, VXD_REG_PIPE_SET_2, 0x334);
}

/* --- A6 VXD390 (MSVDX family) ------------------------------------------- */

/*
 * VXD390_PollReg [E]: up to @tries reads, @delay_us apart, until
 * (val & mask) == match.
 */
static int vxd390_poll(struct apple_vxd_dev *vxd, u32 off, u32 mask, u32 match,
		       unsigned int tries, unsigned int delay_us)
{
	u32 val;

	return readl_poll_timeout(vxd->regs + off, val, (val & mask) == match,
				  delay_us, (u64)tries * delay_us);
}

/*
 * The MTX debug slave guards the core-register and RAM ports
 * (VXD390_acquireMtxDebugSlave 0x80621c68 [E]): take it, wait until it is
 * idle, keep 0x108; release restores 0x108 and gives it back.
 */
static int vxd390_debug_take(struct apple_vxd_dev *vxd)
{
	int ret;

	vxd_write(vxd, VXD390_MTX_DEBUG, VXD390_MTX_DEBUG_TAKE);
	ret = vxd390_poll(vxd, VXD390_MTX_DEBUG, VXD390_MTX_DEBUG_BUSY, 0, 100, 100);
	vxd->vxd390_ram_ctl = vxd_read(vxd, VXD390_MTX_RAM_CONTROL);
	return ret;
}

static void vxd390_debug_release(struct apple_vxd_dev *vxd)
{
	vxd_write(vxd, VXD390_MTX_RAM_CONTROL, vxd->vxd390_ram_ctl);
	vxd_write(vxd, VXD390_MTX_DEBUG, VXD390_MTX_DEBUG_RELEASE);
}

/* VXD390_writeMtxCoreReg / readMtxCoreReg 0x80621d20 / 0x80621cc4 [E]. */
static int vxd390_core_reg_write(struct apple_vxd_dev *vxd, u32 unit, u32 val)
{
	int ret;

	ret = vxd390_debug_take(vxd);
	vxd_write(vxd, VXD390_MTX_REG_DATA, val);
	vxd_write(vxd, VXD390_MTX_REG_REQUEST, unit);
	ret = ret ?: vxd390_poll(vxd, VXD390_MTX_REG_REQUEST, VXD390_MTX_REG_READY,
				 VXD390_MTX_REG_READY, 100, 100);
	vxd390_debug_release(vxd);
	return ret;
}

static int vxd390_core_reg_read(struct apple_vxd_dev *vxd, u32 unit, u32 *val)
{
	int ret;

	ret = vxd390_debug_take(vxd);
	vxd_write(vxd, VXD390_MTX_REG_REQUEST, unit | VXD390_MTX_REG_READ);
	ret = ret ?: vxd390_poll(vxd, VXD390_MTX_REG_REQUEST, VXD390_MTX_REG_READY,
				 VXD390_MTX_REG_READY, 100, 100);
	*val = vxd_read(vxd, VXD390_MTX_REG_DATA);
	vxd390_debug_release(vxd);
	return ret;
}

/* VXD390_softReset 0x8062180c [E]. */
static int vxd390_soft_reset(struct apple_vxd_dev *vxd)
{
	int ret;

	vxd_write(vxd, VXD390_CONTROL, VXD390_CONTROL_SOFT_RESET);
	ret = vxd390_poll(vxd, VXD390_CONTROL, VXD390_CONTROL_RESET_BUSY, 0, 100, 1000);
	vxd_write(vxd, VXD390_CONTROL, 0);
	if (!ret) {
		vxd_write(vxd, VXD390_IRQ_ENABLE, 0);
		vxd_write(vxd, VXD390_IRQ_CLEAR, 0xffffffff);
	}
	return ret;
}

/*
 * VXD390_dmaFirmwareToMtx 0x806220e0 [E]: the image goes from its GART VA
 * into MTX RAM 0 by DMAC channel 0, through the MTX system DMA target.
 */
static int vxd390_dma_firmware(struct apple_vxd_dev *vxd, u32 words)
{
	int ret, ret2;

	ret = vxd390_debug_take(vxd);
	vxd_write(vxd, VXD390_MTX_CDMAA, 0);
	vxd_write(vxd, VXD390_MTX_CDMAC, words | VXD390_MTX_CDMAC_ENABLE);
	vxd_write(vxd, VXD390_CONTROL,
		  vxd_read(vxd, VXD390_CONTROL) & ~VXD390_CONTROL_DMA_GATE);
	vxd_write(vxd, VXD390_DMAC_IRQ_STAT, 0);
	vxd_write(vxd, VXD390_MMU_BANK_INDEX, 0);
	vxd_write(vxd, VXD390_MMU_DIR_LIST_BASE, (u32)vxd->gart.dir_dma);
	vxd_write(vxd, VXD390_DMAC_SETUP, vxd->fw_dev_va);
	vxd_write(vxd, VXD390_DMAC_COUNT, words & 0xffff);
	vxd_write(vxd, VXD390_DMAC_PERIPH, VXD390_DMAC_PERIPH_VALUE);
	vxd_write(vxd, VXD390_DMAC_PERIPH_ADDR, VXD390_DMAC_PERIPH_ADDR_CDMAT);
	vxd_write(vxd, VXD390_DMAC_COUNT, (words & 0xffff) | VXD390_DMAC_COUNT_ENABLE);
	ret2 = vxd390_poll(vxd, VXD390_DMAC_IRQ_STAT, VXD390_DMAC_IRQ_DONE,
			   VXD390_DMAC_IRQ_DONE, 1000, 1000);
	if (ret2)
		dev_err(vxd->dev, "firmware DMA did not finish: 0x50c %#x\n",
			vxd_read(vxd, VXD390_DMAC_IRQ_STAT));
	ret = ret ?: ret2;
	/* The kext polls this once and goes on either way. */
	if (vxd390_poll(vxd, VXD390_MTX_CDMAS0, VXD390_MTX_CDMAS0_DONE,
			VXD390_MTX_CDMAS0_DONE, 1, 1))
		dev_dbg(vxd->dev, "CDMAS0 %#x after the firmware DMA\n",
			vxd_read(vxd, VXD390_MTX_CDMAS0));
	vxd390_debug_release(vxd);
	return ret;
}

/*
 * Quiesce an MSVDX core that may be running: stop the MMU taking requests,
 * let the outstanding ones drain (AppleVXD390_recoverMMUFaultAndReboot
 * 0x8061eec4 [E] waits up to ~100 ms for 0x6d0), then hold the core in
 * soft reset with its clocks off (VXD390_shutdownCore 0x80621870 [E]).
 * A reset with bus requests in flight is what could hurt the SoC.
 */
static void vxd390_shutdown(struct apple_vxd_dev *vxd)
{
	u32 st = vxd_read(vxd, VXD390_IRQ_STATUS);

	if (st & VXD390_IRQ_MMU_FAULT)
		dev_warn(vxd->dev, "MMU fault at shutdown: status %#x, VA %#x\n",
			 st, vxd_read(vxd, VXD390_MMU_STATUS));
	vxd_write(vxd, VXD390_MMU_CONTROL0, VXD390_MMU_CONTROL0_PAUSE);
	if (vxd390_poll(vxd, VXD390_MMU_MEM_REQ, 0xffffffff, 0, 100, 1000))
		dev_warn(vxd->dev, "MMU requests still pending at shutdown: %#x\n",
			 vxd_read(vxd, VXD390_MMU_MEM_REQ));
	vxd390_soft_reset(vxd);
	vxd_write(vxd, VXD390_MAN_CLK_ENABLE, VXD390_MAN_CLK_OFF);
}

/*
 * VXD390_bootCore 0x8062178c + loadFirmwareAndInitComms 0x80621fb8 [E], up
 * to the ready signature; the mailbox then reads the ring geometry and
 * sends the init message (apple_vxd_mbox_open/start).
 */
static int vxd390_boot_core(struct apple_vxd_dev *vxd, u32 words)
{
	u32 pc = 0;
	int ret;

	ret = vxd390_soft_reset(vxd);
	if (ret) {
		dev_err(vxd->dev, "soft reset did not finish: 0x600 %#x\n",
			vxd_read(vxd, VXD390_CONTROL));
		return ret;
	}
	vxd_write(vxd, VXD390_MAN_CLK_ENABLE, VXD390_MAN_CLK_BOOT);
	vxd_write(vxd, VXD390_IRQ_CLEAR, VXD390_IRQ_FW_MSG);
	vxd_write(vxd, VXD390_MMU_CONTROL0, 0);
	vxd_write(vxd, VXD390_MMU_TILE_6D4, VXD390_MMU_TILE_6D4_BOOT);
	vxd_write(vxd, VXD390_MMU_CONTROL2, 0);
	vxd_write(vxd, vxd_comms(vxd, VXD_REG_COMMS_MSG_COUNT), 0);

	vxd_write(vxd, VXD390_MTX_SOFT_RESET, 1);
	vxd_write(vxd, vxd_comms(vxd, VXD_REG_FW_READY_MAGIC), 0);
	vxd_write(vxd, vxd_comms(vxd, VXD_REG_TO_HOST_RD_INDEX), 0);
	vxd_write(vxd, vxd_comms(vxd, VXD_REG_TO_HOST_WR_INDEX), 0);
	vxd_write(vxd, vxd_comms(vxd, VXD_REG_TO_MTX_RD_INDEX), 0);
	vxd_write(vxd, vxd_comms(vxd, VXD_REG_TO_MTX_WR_INDEX), 0);
	vxd_write(vxd, vxd_comms(vxd, VXD_REG_COMMS_FLAGS), VXD390_COMMS_FLAGS_BOOT);

	ret = vxd390_dma_firmware(vxd, words);
	if (ret)
		return ret;

	ret = vxd390_core_reg_write(vxd, VXD390_MTX_REG_PC, VXD390_MTX_PC_BOOT);
	if (!ret)
		ret = vxd390_core_reg_read(vxd, VXD390_MTX_REG_PC, &pc);
	if (ret || pc != VXD390_MTX_PC_BOOT) {
		dev_err(vxd->dev, "MTX PC write: %d, read back %#x\n", ret, pc);
		return ret ?: -EIO;
	}
	vxd_write(vxd, VXD390_MTX_ENABLE, 1);

	ret = vxd390_poll(vxd, vxd_comms(vxd, VXD_REG_FW_READY_MAGIC), 0xffffffff,
			  VXD_FW_READY_MAGIC, 100, 1000);
	if (ret)
		dev_err(vxd->dev,
			"firmware did not come up: signature %#x, MTX enable %#x status %#x, irq %#x\n",
			vxd_read(vxd, vxd_comms(vxd, VXD_REG_FW_READY_MAGIC)),
			vxd_read(vxd, VXD390_MTX_ENABLE),
			vxd_read(vxd, VXD390_MTX_STATUS),
			vxd_read(vxd, VXD390_IRQ_STATUS));
	return ret;
}

static void vxd390_work_free(struct apple_vxd_dev *vxd)
{
	apple_vxd_dev_buf_free(vxd, &vxd->vxd390_work[1]);
	apple_vxd_dev_buf_free(vxd, &vxd->vxd390_work[0]);
}

int apple_vxd_boot_firmware(struct apple_vxd_dev *vxd)
{
	const struct firmware *fw = vxd->fw;
	u32 fw_words;
	int ret;

	mutex_lock(&vxd->power_lock);
	if (vxd->fw_loaded) {
		/* Up, but a mailbox that never took the init message stays an error. */
		ret = vxd->hw_ready ? 0 : -EIO;
		mutex_unlock(&vxd->power_lock);
		return ret;
	}

	/*
	 * Caller holds a runtime PM reference, so the vdec domain is powered.
	 * AllocateFirmwareBuffer [E]: a 4-byte-aligned coherent buffer of
	 * blob_size, GART-mapped (the MTX fetches through its own MMU).  The
	 * image was loaded and checked before the video node was registered
	 * (apple_vxd_fw_request()).
	 */
	fw_words = fw->size / sizeof(u32);
	vxd->fw_blob_size = fw->size;

	vxd->fw_size = PAGE_ALIGN(fw->size);
	vxd->fw_vaddr = dma_alloc_coherent(vxd->dev, vxd->fw_size,
					   &vxd->fw_dma, GFP_KERNEL);
	if (!vxd->fw_vaddr) {
		ret = -ENOMEM;
		goto out_unlock;
	}

	/*
	 * D5500: device VA = low 32 bits of the DMA address (identity GART).
	 * MSVDX: a VA from the window's allocator.
	 */
	if (vxd_is_msvdx(vxd)) {
		ret = apple_vxd_gart_map(vxd, vxd->fw_dma, vxd->fw_size, &vxd->fw_map);
		vxd->fw_dev_va = vxd->fw_map.va;
	} else {
		vxd->fw_dev_va = (u32)vxd->fw_dma;
		ret = apple_vxd_gart_map_at(vxd, vxd->fw_dma, vxd->fw_size,
					    vxd->fw_dev_va, &vxd->fw_map);
	}
	if (ret) {
		dev_err(vxd->dev,
			"failed to GART-map the firmware buffer (va %#x): %d\n",
			vxd->fw_dev_va, ret);
		goto out_fwbuf;
	}

	memcpy(vxd->fw_vaddr, fw->data, fw->size);

	/*
	 * The eight command buffers are mapped now, before the MTX and its
	 * MMU start, so no mapping changes under a running core.
	 */
	ret = apple_vxd_cmdbufs_init(vxd);
	if (ret) {
		dev_err(vxd->dev, "command buffers: %d\n", ret);
		goto out_unmap;
	}

	if (vxd_is_msvdx(vxd)) {
		/* The init message's work buffers (VXD390_createCoreContext). */
		ret = apple_vxd_dev_buf_alloc(vxd, VXD390_INIT_WORK0_BYTES,
					      &vxd->vxd390_work[0]);
		if (!ret)
			ret = apple_vxd_dev_buf_alloc(vxd, VXD390_INIT_WORK1_BYTES,
						      &vxd->vxd390_work[1]);
		if (!ret)
			ret = vxd390_boot_core(vxd, fw_words);
		if (ret) {
			vxd390_shutdown(vxd);
			goto out_cmdbufs;
		}
		goto mbox;
	}

	/* PrepareCore [E], in the kext's order. */
	ret = vxd_known_state_v1(vxd, "PrepareCore");
	if (ret)
		goto out_cmdbufs;

	vxd_discover_core(vxd);

	/* LoadFirmwareAndStartCore [E], in the kext's order. */
	ret = vxd_known_state_v1(vxd, "LoadFirmwareAndStartCore");
	if (ret)
		goto out_cmdbufs;

	vxd_quiesce_clocks(vxd);

	ret = vxd_known_state_v2(vxd);
	if (ret)
		goto out_cmdbufs;

	vxd_processor_initialise(vxd);
	vxd_boot_mtx(vxd, fw_words);

	vxd_write(vxd, VXD_REG_IRQ_ENABLE, VXD_IRQ_FW_MSG);
	vxd_post_boot_init(vxd);

	ret = vxd_poll_msvdx(vxd, VXD_REG_FW_READY_MAGIC, 0xffffffff,
			     VXD_FW_READY_MAGIC, 1000);
	if (ret) {
		dev_err(vxd->dev, "firmware did not come up: %d\n", ret);
		goto out_cmdbufs;
	}

mbox:
	/* 0x2024/0x2018: the ring geometry the firmware publishes with the magic. */
	ret = apple_vxd_mbox_open(vxd);
	if (ret) {
		if (vxd_is_msvdx(vxd))
			vxd390_shutdown(vxd);
		goto out_cmdbufs;
	}

	/*
	 * The MTX runs from here on: keep the image and its mapping until
	 * apple_vxd_fw_cleanup() (on runtime/system suspend or unbind),
	 * whatever the mailbox does.
	 */
	vxd->fw_loaded = true;

	ret = apple_vxd_mbox_start(vxd);
	if (ret) {
		dev_err(vxd->dev,
			"firmware did not take the init message: %d\n", ret);
		mutex_unlock(&vxd->power_lock);
		return ret;
	}

	vxd->hw_ready = true;
	mutex_unlock(&vxd->power_lock);
	return 0;

out_cmdbufs:
	vxd390_work_free(vxd);
	apple_vxd_cmdbufs_fini(vxd);
out_unmap:
	apple_vxd_gart_unmap(vxd, &vxd->fw_map);
out_fwbuf:
	dma_free_coherent(vxd->dev, vxd->fw_size, vxd->fw_vaddr, vxd->fw_dma);
	vxd->fw_vaddr = NULL;
out_unlock:
	mutex_unlock(&vxd->power_lock);
	return ret;
}

void apple_vxd_fw_cleanup(struct apple_vxd_dev *vxd)
{
	mutex_lock(&vxd->power_lock);
	/* IRQ off and every fence waiter woken before the buffers go. */
	apple_vxd_mbox_stop(vxd);
	/* The A6 core and its DMA stop before the memory goes. */
	if (vxd->fw_loaded && vxd_is_msvdx(vxd))
		vxd390_shutdown(vxd);
	vxd390_work_free(vxd);
	apple_vxd_cmdbufs_fini(vxd);
	if (vxd->fw_vaddr) {
		apple_vxd_gart_unmap(vxd, &vxd->fw_map);
		dma_free_coherent(vxd->dev, vxd->fw_size, vxd->fw_vaddr,
				  vxd->fw_dma);
		vxd->fw_vaddr = NULL;
	}
	vxd->fw_loaded = false;
	vxd->hw_ready = false;
	mutex_unlock(&vxd->power_lock);
}

/*
 * The firmware file is in (or is not there): the decoder becomes visible to
 * userspace only now and only with a usable image, so that a registered
 * video node can always be opened.  The image is kept until the driver is
 * unbound; the MTX boots from it on demand when a decode job runs.
 */
static void apple_vxd_fw_ready(const struct firmware *fw, void *context)
{
	struct apple_vxd_dev *vxd = context;

	const char *name = vxd->fw_name;
	size_t max = vxd_is_msvdx(vxd) ? VXD390_FW_IMAGE_BYTES :
		     (APPLE_VXD_FW_MAX_WORDS - 1) * sizeof(u32);

	if (!fw) {
		dev_warn(vxd->dev,
			 "firmware %s not found, not registering the video decoder\n",
			 name);
		goto out;
	}

	/*
	 * D5500: the image must fit under 0x10000 MTX words [E].  MSVDX: the
	 * 0xa000-byte image the kext DMAs (its text, data and padding).
	 */
	if (!fw->size || (fw->size & 3) || fw->size > max) {
		dev_err(vxd->dev,
			"firmware %s: size %zu is not usable (at most %zu bytes, whole words), not registering the video decoder\n",
			name, fw->size, max);
		goto err_release;
	}

	vxd->fw = fw;
	if (apple_vxd_v4l2_init(vxd))
		goto err_clear;

	goto out;

err_clear:
	vxd->fw = NULL;
err_release:
	release_firmware(fw);
out:
	complete_all(&vxd->fw_req_done);
}

/*
 * Ask for the firmware file without holding up probe.  The video node is
 * registered from the callback, when the file is there.
 */
int apple_vxd_fw_request(struct apple_vxd_dev *vxd)
{
	init_completion(&vxd->fw_req_done);
	vxd->fw_name = vxd->variant->fw_name;
	of_property_read_string(vxd->dev->of_node, "firmware-name", &vxd->fw_name);
	return firmware_request_nowait_nowarn(THIS_MODULE, vxd->fw_name,
					      vxd->dev, GFP_KERNEL, vxd,
					      apple_vxd_fw_ready);
}

/*
 * Wait for the request's callback (it always runs once the request was
 * queued); afterwards vxd->fw and the V4L2 registration no longer change.
 */
void apple_vxd_fw_request_cancel(struct apple_vxd_dev *vxd)
{
	wait_for_completion(&vxd->fw_req_done);
}

/* After apple_vxd_fw_cleanup(): nothing boots from the image any more. */
void apple_vxd_fw_release(struct apple_vxd_dev *vxd)
{
	release_firmware(vxd->fw);
	vxd->fw = NULL;
}
