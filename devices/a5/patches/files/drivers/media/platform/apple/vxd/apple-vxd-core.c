// SPDX-License-Identifier: GPL-2.0
/*
 * Apple VXD (Imagination MSVDX) video decoder driver - core
 *
 * Copyright (c) 2026 Berkay Kösebay <brkosebay@users.noreply.github.com>
 *
 * Probe powers the vdec domain, maps the 1 MiB register window, reads the
 * core identity and asks for the DEVA firmware file. The V4L2 decoder is
 * registered once that file is loaded; the firmware boots on demand when a
 * decode job runs and is torn down on runtime suspend (apple-vxd-fw.c).
 *
 * The A6 (S5L8950X) has no power domain for the block: its two PMGR ps
 * gates (HPERF-NRT, then VDEC) are clocks, on while the device is runtime
 * active, and the FSA firmware file is apple/vxd390-fsa.bin.
 */

#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/slab.h>

#include "apple-vxd.h"

/*
 * The job's buffers go back, CAPTURE first: returning the OUTPUT buffer
 * completes its request, and a client woken by that dequeues the CAPTURE
 * buffer at once (as v4l2_m2m_buf_done_and_job_finish() orders them).
 */
static void vxd_job_return(struct apple_vxd_dev *vxd, struct vb2_v4l2_buffer *src,
			   struct vb2_v4l2_buffer *dst, bool ok)
{
	enum vb2_buffer_state state = ok ? VB2_BUF_STATE_DONE : VB2_BUF_STATE_ERROR;

	v4l2_m2m_buf_done(dst, state);
	v4l2_m2m_buf_done(src, state);
	pm_runtime_put_autosuspend(vxd->dev);
}

/* @a was sent before @b (the order wraps) */
static bool vxd_job_before(const struct apple_vxd_job *a, const struct apple_vxd_job *b)
{
	return (s32)(a->order - b->order) < 0;
}

/*
 * A picture is decoded or has failed.  A stream's pictures end in the
 * order it sent them: GStreamer pairs OUTPUT and CAPTURE buffers with its
 * requests in that order.  One that ends before its stream's earlier
 * picture on the other pipe waits for it, and goes with it.
 */
void apple_vxd_job_end(struct apple_vxd_dev *vxd, struct apple_vxd_job *job, bool ok)
{
	struct vb2_v4l2_buffer *src, *dst, *src2 = NULL, *dst2 = NULL;
	struct apple_vxd_job *other = NULL;
	unsigned long flags;
	bool ok2 = false;
	unsigned int i;

	spin_lock_irqsave(&vxd->job_lock, flags);
	if (!job->active || job->done) {
		spin_unlock_irqrestore(&vxd->job_lock, flags);
		return;
	}
	for (i = 0; i < vxd->num_pipes; i++)
		if (&vxd->jobs[i] != job && vxd->jobs[i].active &&
		    vxd->jobs[i].ctx == job->ctx)
			other = &vxd->jobs[i];
	if (other && !other->done && vxd_job_before(other, job)) {
		job->done = true;
		job->ok = ok;
		spin_unlock_irqrestore(&vxd->job_lock, flags);
		return;
	}
	src = job->src;
	dst = job->dst;
	job->active = false;
	job->submitted = false;
	if (other && other->done) {
		src2 = other->src;
		dst2 = other->dst;
		ok2 = other->ok;
		other->active = false;
		other->submitted = false;
		other->done = false;
	}
	spin_unlock_irqrestore(&vxd->job_lock, flags);

	vxd_job_return(vxd, src, dst, ok);
	if (src2)
		vxd_job_return(vxd, src2, dst2, ok2);
	wake_up_all(&vxd->job_wq);
	schedule_work(&vxd->sched_work);
}

static bool vxd_jobs_active(struct apple_vxd_dev *vxd)
{
	unsigned long flags;
	bool active = false;
	unsigned int i;

	spin_lock_irqsave(&vxd->job_lock, flags);
	for (i = 0; i < APPLE_VXD_MAX_PIPES; i++)
		active |= vxd->jobs[i].active;
	spin_unlock_irqrestore(&vxd->job_lock, flags);
	return active;
}

static void vxd_watchdogs_cancel(struct apple_vxd_dev *vxd)
{
	unsigned int i;

	for (i = 0; i < APPLE_VXD_MAX_PIPES; i++)
		cancel_delayed_work_sync(&vxd->jobs[i].watchdog);
}

/* A free pipe for @ctx's next picture, or NULL. */
struct apple_vxd_job *apple_vxd_job_reserve(struct apple_vxd_ctx *ctx,
					    struct vb2_v4l2_buffer *src,
					    struct vb2_v4l2_buffer *dst)
{
	struct apple_vxd_dev *vxd = ctx->vxd;
	struct apple_vxd_job *job = NULL;
	unsigned long flags;
	unsigned int i;

	spin_lock_irqsave(&vxd->job_lock, flags);
	for (i = 0; i < vxd->num_pipes && !job; i++) {
		if (vxd->jobs[i].active)
			continue;
		job = &vxd->jobs[i];
		job->ctx = ctx;
		job->src = src;
		job->dst = dst;
		job->order = ++vxd->job_order;
		job->nfences = 0;
		job->active = true;
		job->submitted = false;
		job->done = false;
	}
	spin_unlock_irqrestore(&vxd->job_lock, flags);
	return job;
}

/*
 * A hung picture or a firmware panic leaves the firmware unusable, and
 * the hung picture's command buffer quarantined: eight of them and no
 * picture could be sent any more.  Once nothing is in flight, take the
 * firmware down, which reclaims every command buffer, and the next job
 * starts it again.  A picture the firmware answered with error flags
 * restarts nothing, since the firmware still runs.
 */
void apple_vxd_restart_hung(struct apple_vxd_dev *vxd)
{
	if (!READ_ONCE(vxd->fw_restart) && !READ_ONCE(vxd->fw_panicked))
		return;
	wait_event_timeout(vxd->job_wq, !vxd_jobs_active(vxd),
			   msecs_to_jiffies(2 * APPLE_VXD_JOB_TIMEOUT_MS));
	if (vxd_jobs_active(vxd))
		return;
	WRITE_ONCE(vxd->fw_restart, false);
	dev_info(vxd->dev, "starting the firmware again\n");
	apple_vxd_fw_cleanup(vxd);
}

/* Whether a picture of @ctx is still in flight. */
bool apple_vxd_ctx_busy(struct apple_vxd_ctx *ctx)
{
	struct apple_vxd_dev *vxd = ctx->vxd;
	unsigned long flags;
	bool busy = false;
	unsigned int i;

	spin_lock_irqsave(&vxd->job_lock, flags);
	for (i = 0; i < vxd->num_pipes; i++)
		busy |= vxd->jobs[i].active && vxd->jobs[i].ctx == ctx;
	spin_unlock_irqrestore(&vxd->job_lock, flags);
	return busy;
}

/* A pipe came free: try the contexts job_ready() held back (not from device_run()). */
void apple_vxd_sched(struct work_struct *work)
{
	struct apple_vxd_dev *vxd = container_of(work, struct apple_vxd_dev, sched_work);
	struct apple_vxd_ctx *ctx;

	mutex_lock(&vxd->ctx_lock);
	list_for_each_entry(ctx, &vxd->ctxs, node)
		v4l2_m2m_try_schedule(ctx->fh.m2m_ctx);
	mutex_unlock(&vxd->ctx_lock);
}

/*
 * A stream's firmware context number, in the low byte of every message's
 * MMU context word: H.264 streams take 1..0x7f, HEVC streams 0x81..0xff,
 * so two streams in flight at once never share one.
 */
u8 apple_vxd_next_hw_ctx(struct apple_vxd_dev *vxd, bool hevc)
{
	unsigned long flags;
	u8 n;

	spin_lock_irqsave(&vxd->job_lock, flags);
	n = vxd->next_hw_ctx[hevc] % 0x7f + 1;
	vxd->next_hw_ctx[hevc] = n;
	spin_unlock_irqrestore(&vxd->job_lock, flags);
	return hevc ? 0x80 | n : n;
}

/*
 * Take @job's fences if its last one has signalled (the completion path)
 * or unconditionally (the watchdog).  job_lock makes the two paths
 * exclusive: exactly one of them ends a submitted job.
 */
static bool vxd_job_take(struct apple_vxd_dev *vxd, struct apple_vxd_job *job,
			 bool need_signal, struct apple_vxd_job *copy)
{
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&vxd->job_lock, flags);
	if (job->active && job->submitted && !job->done && job->nfences &&
	    (!need_signal ||
	     READ_ONCE(job->fences[job->nfences - 1]->state) ==
			APPLE_VXD_FENCE_SIGNALLED)) {
		*copy = *job;
		job->submitted = false;
		job->nfences = 0;
		taken = true;
	}
	spin_unlock_irqrestore(&vxd->job_lock, flags);
	return taken;
}

/*
 * Every fence of the job goes back to the pool.  A packet whose 0xc0 did
 * not arrive (the firmware answers only the 0x4004 message) is simply
 * released; a fault on any armed packet that did answer fails the picture.
 */
static void vxd_job_complete(struct apple_vxd_dev *vxd, struct apple_vxd_job *job,
			     const struct apple_vxd_job *copy, bool timed_out)
{
	struct apple_vxd_fence *last = copy->fences[copy->nfences - 1];
	unsigned int i, answered = 0;
	bool error = timed_out;
	u32 status = 0;

	for (i = 0; i < copy->nfences; i++) {
		struct apple_vxd_fence *f = copy->fences[i];

		if (READ_ONCE(f->state) == APPLE_VXD_FENCE_SIGNALLED) {
			answered++;
			error |= f->error;
			status |= f->status;
		}
	}
	dev_dbg(vxd->dev,
		"decode: %s: pipe %u fence %#x (seq %#x), %u of %u packets answered, status %#x, %lld us -> %s\n",
		timed_out ? "TIMEOUT" : "completion", copy->pipe, last->id, copy->seq,
		answered, copy->npackets, status,
		ktime_us_delta(ktime_get(), copy->submit_time),
		error ? "ERROR" : "DONE");
	for (i = 0; i < copy->nfences; i++)
		apple_vxd_fence_release(vxd, copy->fences[i]);
	apple_vxd_job_end(vxd, job, !error);
}

void apple_vxd_job_done(struct work_struct *work)
{
	struct apple_vxd_dev *vxd = container_of(work, struct apple_vxd_dev,
						 job_done_work);
	struct apple_vxd_job copy[APPLE_VXD_MAX_PIPES];
	bool taken[APPLE_VXD_MAX_PIPES] = { };
	unsigned int i, first = 0;

	for (i = 0; i < vxd->num_pipes; i++) {
		taken[i] = vxd_job_take(vxd, &vxd->jobs[i], true, &copy[i]);
		if (taken[i])
			cancel_delayed_work(&vxd->jobs[i].watchdog);
	}
	/* the earlier picture first, so a stream's order holds */
	if (vxd->num_pipes > 1 && taken[0] && taken[1] && vxd_job_before(&copy[1], &copy[0]))
		first = 1;
	for (i = 0; i < vxd->num_pipes; i++) {
		unsigned int k = (first + i) % vxd->num_pipes;

		if (taken[k])
			vxd_job_complete(vxd, &vxd->jobs[k], &copy[k], false);
	}
}

/*
 * No 0xc0 for the last packet in APPLE_VXD_JOB_TIMEOUT_MS: fail the
 * picture.  The command buffer stays quarantined (the core may still
 * read it) until the firmware is stopped.
 */
void apple_vxd_watchdog(struct work_struct *work)
{
	struct apple_vxd_job *job = container_of(work, struct apple_vxd_job,
						 watchdog.work);
	struct apple_vxd_dev *vxd = job->vxd;
	struct apple_vxd_job copy;

	if (!vxd_job_take(vxd, job, false, &copy))
		return;

	WRITE_ONCE(vxd->fw_restart, true);
	dev_warn(vxd->dev,
		 "decode job timed out: no completion for pipe %u fence %#x in %u ms (TO_MTX rd %u wr %u, TO_HOST rd %u wr %u, 0x200c %#x, irq status %#x)\n",
		 copy.pipe, copy.fences[copy.nfences - 1]->id, APPLE_VXD_JOB_TIMEOUT_MS,
		 vxd_read(vxd, vxd_comms(vxd, VXD_REG_TO_MTX_RD_INDEX)),
		 vxd_read(vxd, vxd_comms(vxd, VXD_REG_TO_MTX_WR_INDEX)),
		 vxd_read(vxd, vxd_comms(vxd, VXD_REG_TO_HOST_RD_INDEX)),
		 vxd_read(vxd, vxd_comms(vxd, VXD_REG_TO_HOST_WR_INDEX)),
		 vxd_read(vxd, vxd_comms(vxd, VXD_REG_FW_PC)),
		 vxd_read(vxd, vxd->variant->regs->irq_status));
	/*
	 * The A6 kext checks the MMU fault bits on a timeout and reboots the
	 * core (AppleVXD390_recoverMMUFaultAndReboot); the restart above does
	 * that, through vxd390_shutdown().
	 */
	if (vxd_is_msvdx(vxd))
		dev_warn(vxd->dev,
			 "VXD390 at timeout: MTX enable %#x status %#x, MMU fault VA %#x, mem req %#x, control %#x\n",
			 vxd_read(vxd, VXD390_MTX_ENABLE),
			 vxd_read(vxd, VXD390_MTX_STATUS),
			 vxd_read(vxd, VXD390_MMU_STATUS),
			 vxd_read(vxd, VXD390_MMU_MEM_REQ),
			 vxd_read(vxd, VXD390_CONTROL));
	vxd_job_complete(vxd, job, &copy, true);
}

/* Power on and read the identity and feature registers.  Read-only. */
static int apple_vxd_probe_hw(struct apple_vxd_dev *vxd)
{
	u32 memcfg, id, rev;
	int ret;

	ret = pm_runtime_resume_and_get(vxd->dev);
	if (ret) {
		dev_err_probe(vxd->dev, ret, "failed to power the vdec domain\n");
		return ret;
	}

	if (vxd_is_msvdx(vxd)) {
		/*
		 * The A6 kext never reads these (spec section 6): log them, as
		 * the stage-0 probe does, and decide nothing from them.
		 */
		vxd->core_id = vxd_read(vxd, VXD390_CORE_ID);
		vxd->core_rev = vxd_read(vxd, VXD390_CORE_REV);
		vxd->num_pipes = 1;
		dev_info(vxd->dev,
			 "VXD390: 0x630 %#x, 0x640 %#x, control %#x, irq status %#x, clocks %#x\n",
			 vxd->core_id, vxd->core_rev, vxd_read(vxd, VXD390_CONTROL),
			 vxd_read(vxd, VXD390_IRQ_STATUS),
			 vxd_read(vxd, VXD390_MAN_CLK_ENABLE));
		pm_runtime_put_autosuspend(vxd->dev);
		return 0;
	}

	rev = vxd_read(vxd, VXD_REG_CORE_REV);
	id = vxd_read(vxd, VXD_REG_CORE_ID);
	vxd->core_rev = rev;
	vxd->core_id = id;

	/*
	 * AppleD5500::GetCoreRev rejects MSVDX cores whose coreId high half
	 * is <= 6 ("MSVDX is unsupported").  Note the register semantics:
	 * the gate value is the high u16 of 0x630 (on this A9: 0x0303 = 771,
	 * well above 6), while the ADT's "vxd-version 7" most plausibly
	 * matches the 0x7 nibble of coreRev 0x70b00.  AppleD5500 itself
	 * never parses coreRev further; feature gating in iOS uses the ADT
	 * vxd-version property.  (j71t device run 1, 2026-10-23.)
	 */
	if ((id >> VXD_CORE_ID_MAJOR_SH) <= 6) {
		dev_err(vxd->dev, "MSVDX is unsupported (coreId %#x)\n", id);
		pm_runtime_put_autosuspend(vxd->dev);
		return -ENODEV;
	}

	vxd->num_entropy_pipes = id & VXD_CORE_ID_ENT_PIPES;
	vxd->num_pixel_pipes = FIELD_GET(VXD_CORE_ID_PIX_PIPES, id);
	vxd->num_pipes = clamp(min(vxd->num_pixel_pipes, vxd->variant->pipes), 1U,
			       (unsigned int)APPLE_VXD_MAX_PIPES);

	memcfg = vxd_read(vxd, VXD_REG_MTX_MEM_CFG);
	vxd->mtx_mem_size = (u32)((FIELD_GET(VXD_MTX_MEM_BANK_COUNT, memcfg) - 1) *
				  (4 << FIELD_GET(VXD_MTX_MEM_BANK_SIZE, memcfg))) +
			    (4 << FIELD_GET(VXD_MTX_MEM_LAST_BANK, memcfg));

	vxd->mmu_40bit = ((vxd_read(vxd, VXD_REG_MTX_MMU_CFG0) & 0xf0) ==
			  VXD_MTX_MMU_CFG0_40BIT);
	vxd->mmu_tiling_ctx = !!(vxd_read(vxd, VXD_REG_MTX_MMU_CFG1) &
				 VXD_MTX_MMU_CFG1_TILING_CTX);

	/* Raw pipe status; per-pipe selection (0x460) needs a write. */
	vxd->pipe_status = vxd_read(vxd, VXD_REG_PIPE_STATUS);

	dev_dbg(vxd->dev,
		"coreId %#x, coreRev %#x, entropy pipes %u, pixel pipes %u, mtx mem %u KiB, mmu40 %u, tiling-ctx %u, pipe status %#x\n",
		id, rev, vxd->num_entropy_pipes, vxd->num_pixel_pipes,
		vxd->mtx_mem_size, vxd->mmu_40bit, vxd->mmu_tiling_ctx,
		vxd->pipe_status);

	pm_runtime_put_autosuspend(vxd->dev);
	return 0;
}

/* @run's buffers and pipe come from device_run(). */
void apple_vxd_run_preamble(struct apple_vxd_ctx *ctx,
			    struct apple_vxd_run *run)
{
	struct media_request *src_req;

	/* Apply request(s) controls if needed. */
	src_req = run->src->vb2_buf.req_obj.req;
	if (src_req)
		v4l2_ctrl_request_setup(src_req, &ctx->ctrl_hdl);

	v4l2_m2m_buf_copy_metadata(run->src, run->dst, true);
}

void apple_vxd_run_postamble(struct apple_vxd_ctx *ctx,
			     struct apple_vxd_run *run)
{
	struct media_request *src_req = run->src->vb2_buf.req_obj.req;

	if (src_req)
		v4l2_ctrl_request_complete(src_req, &ctx->ctrl_hdl);
}

/* The domain is on again: enable the core before anything reads it. */
static void apple_vxd_integ_enable(struct apple_vxd_dev *vxd)
{
	if (vxd->integ) {
		writel(readl(vxd->integ + VXD_INTEG_CTRL) | VXD_INTEG_CTRL_ENABLE,
		       vxd->integ + VXD_INTEG_CTRL);
		udelay(VXD_INTEG_ENABLE_DELAY_US);
	}
}

/*
 * Runtime PM: on the A9/A10 the genpd (ps_vdec) does all the work.  On the
 * A6 the ps gates are clocks, parent first; off loses the firmware, which
 * is safe after the firmware has shut down in runtime suspend.
 */
static int apple_vxd_runtime_resume(struct device *dev)
{
	struct apple_vxd_dev *vxd = dev_get_drvdata(dev);

	if (vxd->num_clks)
		return clk_bulk_prepare_enable(vxd->num_clks, vxd->clks);
	apple_vxd_integ_enable(vxd);
	return 0;
}

/*
 * Tear down the MTX firmware before genpd removes power from vdec; the next
 * decode job will cold-boot it from the kept firmware image.
 */
static int apple_vxd_runtime_suspend(struct device *dev)
{
	struct apple_vxd_dev *vxd = dev_get_drvdata(dev);

	apple_vxd_fw_cleanup(vxd);
	if (vxd->num_clks)
		clk_bulk_disable_unprepare(vxd->num_clks, vxd->clks);
	return 0;
}

/*
 * System sleep turns the vdec domain off whatever the runtime PM state, and
 * the MTX loses the firmware with it: after a wake every message went to
 * rings that no longer existed ("TO_MTX indices out of range") and every
 * decode failed.  AppleD5500 starts the core again from the next
 * submission: submitCommandInternal (0xfffffff00628a8d4) powers an
 * unpowered core up (PowerUpDeviceInternal, 0xfffffff00628baf8) and loads
 * and starts the firmware again (0xfffffff00628d340) before it queues the
 * command.  Do the same: stop taking jobs, let the one in flight finish,
 * and take the firmware down with the domain; the next job (or open) boots
 * it from the kept image.
 */
static int apple_vxd_suspend(struct device *dev)
{
	struct apple_vxd_dev *vxd = dev_get_drvdata(dev);

	if (vxd->m2m_dev)
		v4l2_m2m_suspend(vxd->m2m_dev);
	/*
	 * A mem2mem job ends at its submit, so wait for the pictures in
	 * flight: the watchdog ends one that never completes.
	 */
	wait_event_timeout(vxd->job_wq, !vxd_jobs_active(vxd),
			   msecs_to_jiffies(2 * APPLE_VXD_JOB_TIMEOUT_MS));
	flush_work(&vxd->job_done_work);
	vxd_watchdogs_cancel(vxd);
	apple_vxd_fw_cleanup(vxd);
	return 0;
}

static int apple_vxd_resume(struct device *dev)
{
	struct apple_vxd_dev *vxd = dev_get_drvdata(dev);

	/*
	 * Runtime PM still counts the device active across the sleep, so its
	 * resume callback does not run: the domain came back on without the
	 * core enabled.
	 */
	if (!pm_runtime_status_suspended(dev))
		apple_vxd_integ_enable(vxd);
	if (vxd->m2m_dev)
		v4l2_m2m_resume(vxd->m2m_dev);
	return 0;
}

static const struct dev_pm_ops apple_vxd_pm_ops = {
	SYSTEM_SLEEP_PM_OPS(apple_vxd_suspend, apple_vxd_resume)
	RUNTIME_PM_OPS(apple_vxd_runtime_suspend, apple_vxd_runtime_resume, NULL)
};

/*
 * HEVC: AppleD5500 keys its per-SoC HEVC choices on the ADT vxd-version
 * (VACreateDecodeDeviceHEVC 0xfffffff006293f2c): the buffer multiplier
 * (2 for versions 9 and 10), the 0x7474 pair after each slice structure
 * (versions 7 and 9) and the 0x701c line split base (0x1800 from 10 on).
 */
static const struct apple_vxd_regmap d5500_vxd_regs = {
	.irq_status	= VXD_REG_IRQ_STATUS,
	.irq_clear	= VXD_REG_IRQ_CLEAR,
	.irq_enable	= VXD_REG_IRQ_ENABLE,
	.irq_fw_msg	= VXD_IRQ_FW_MSG,
	.doorbell	= VXD_REG_MTX_DOORBELL,
	.comms		= 0,
};

static const struct apple_vxd_regmap msvdx_vxd_regs = {
	.irq_status	= VXD390_IRQ_STATUS,
	.irq_clear	= VXD390_IRQ_CLEAR,
	.irq_enable	= VXD390_IRQ_ENABLE,
	.irq_fw_msg	= VXD390_IRQ_FW_MSG,
	.doorbell	= VXD390_MTX_KICK,
	.comms		= VXD390_COMMS_DELTA,
};

/*
 * A5 (S5L8940X/S5L8942X): same VXD390 MSVDX core and FSA firmware as A6,
 * H.264 4:2:0 8-bit up to level 4.1 (ADT h264-playback-level 0x29), no HEVC,
 * ADT vxd-version 2.
 */
static const struct apple_vxd_variant s5l8940x_vxd_variant = {
	.family		= APPLE_VXD_FAMILY_MSVDX,
	.regs		= &msvdx_vxd_regs,
	.fw_name	= APPLE_VXD390_FW_NAME,
	.vxd_version	= 2,
	.num_gart_pts	= 0x80,
	.va_start	= 0x1000,
	.va_end		= 0x20000000,
	.pipes		= 1,
};

/*
 * A6: one pipe, H.264 4:2:0 8-bit up to level 4.1 (ADT
 * h264-playback-level 0x29), no HEVC.  The GART backs 0x80 page tables,
 * and the IORangeAllocator of AppleVXD390_initGART hands out
 * [0x1000, 0x20000000) [E].
 */
static const struct apple_vxd_variant s5l8950x_vxd_variant = {
	.family		= APPLE_VXD_FAMILY_MSVDX,
	.regs		= &msvdx_vxd_regs,
	.fw_name	= APPLE_VXD390_FW_NAME,
	.vxd_version	= 3,
	.num_gart_pts	= 0x80,
	.va_start	= 0x1000,
	.va_end		= 0x20000000,
	.pipes		= 1,
};

static const struct apple_vxd_variant s8000_vxd_variant = {
	.family		= APPLE_VXD_FAMILY_D5500,
	.regs		= &d5500_vxd_regs,
	.fw_name	= APPLE_VXD_FW_NAME,
	.h264_ext	= true,
	.vxd_version	= 7,
	.num_gart_pts	= VXD_GART_DIR_ENTRIES,
	/*
	 * One picture at a time: whether this core takes six-word messages on
	 * its second pipe, as the A10's does, is not known.
	 */
	.pipes		= 1,
	/* HEVCSupported = ((rev - 7) < 4) && ((0xD >> (rev - 7)) & 1) [E] */
	.hevc_supported	= true,
	.hevc = {
		.buf_mult	= 1,
		.tail_7474	= true,
		.cache_base	= 0xc00,
	},
};

/* The S8001 (A9X) core reports vxd-version 9 and has the integration block. */
static const struct apple_vxd_variant s8001_vxd_variant = {
	.family		= APPLE_VXD_FAMILY_D5500,
	.regs		= &d5500_vxd_regs,
	.fw_name	= APPLE_VXD_FW_NAME,
	.h264_ext	= true,
	.vxd_version	= 9,
	.num_gart_pts	= VXD_GART_DIR_ENTRIES,
	.pipes		= 2,
	.hevc_supported	= true,
	.has_integration = true,
	.hevc = {
		.buf_mult	= 2,
		.tail_7474	= true,
		.cache_base	= 0xc00,
	},
};

/* The T8010 core has two pixel pipes; it reports them in CORE_ID. */
static const struct apple_vxd_variant t8010_vxd_variant = {
	.family		= APPLE_VXD_FAMILY_D5500,
	.regs		= &d5500_vxd_regs,
	.fw_name	= APPLE_VXD_FW_NAME,
	.h264_ext	= true,
	.vxd_version	= 10,
	.num_gart_pts	= VXD_GART_DIR_ENTRIES,
	.pipes		= 2,
	.hevc_supported	= true,
	.has_integration = true,
	.hevc = {
		.buf_mult	= 2,
		.tail_7474	= false,
		.cache_base	= 0x1800,
	},
};

static const struct of_device_id apple_vxd_of_match[] = {
	{ .compatible = "apple,s5l8940x-vxd", .data = &s5l8940x_vxd_variant },
	{ .compatible = "apple,s5l8950x-vxd", .data = &s5l8950x_vxd_variant },
	{ .compatible = "apple,s8000-vxd", .data = &s8000_vxd_variant },
	{ .compatible = "apple,s8001-vxd", .data = &s8001_vxd_variant },
	{ .compatible = "apple,t8010-vxd", .data = &t8010_vxd_variant },
	{ }
};
MODULE_DEVICE_TABLE(of, apple_vxd_of_match);

static int apple_vxd_probe(struct platform_device *pdev)
{
	const struct apple_vxd_variant *variant;
	struct apple_vxd_dev *vxd;
	struct resource *res;
	unsigned int i;
	int ret, irq;

	variant = of_device_get_match_data(&pdev->dev);
	if (!variant)
		return -EINVAL;

	vxd = devm_kzalloc(&pdev->dev, sizeof(*vxd), GFP_KERNEL);
	if (!vxd)
		return -ENOMEM;

	vxd->dev = &pdev->dev;
	vxd->variant = variant;
	platform_set_drvdata(pdev, vxd);

	mutex_init(&vxd->vdev_lock);
	mutex_init(&vxd->power_lock);
	spin_lock_init(&vxd->job_lock);
	spin_lock_init(&vxd->mbox_lock);
	for (i = 0; i < APPLE_VXD_NUM_FENCES; i++)
		init_completion(&vxd->fences[i].done);
	for (i = 0; i < APPLE_VXD_MAX_PIPES; i++) {
		vxd->jobs[i].vxd = vxd;
		vxd->jobs[i].pipe = i;
		INIT_DELAYED_WORK(&vxd->jobs[i].watchdog, apple_vxd_watchdog);
	}
	vxd->num_pipes = 1;
	init_waitqueue_head(&vxd->job_wq);
	INIT_WORK(&vxd->job_done_work, apple_vxd_job_done);
	INIT_WORK(&vxd->sched_work, apple_vxd_sched);
	mutex_init(&vxd->ctx_lock);
	INIT_LIST_HEAD(&vxd->ctxs);

	vxd->regs = devm_platform_get_and_ioremap_resource(pdev, 0, &res);
	if (IS_ERR(vxd->regs))
		return dev_err_probe(&pdev->dev, PTR_ERR(vxd->regs),
				     "failed to map the vxd registers\n");
	vxd->regs_size = resource_size(res);

	if (variant->has_integration) {
		vxd->integ = devm_platform_ioremap_resource(pdev, 1);
		if (IS_ERR(vxd->integ))
			return dev_err_probe(&pdev->dev, PTR_ERR(vxd->integ),
					     "failed to map the integration registers\n");
	}

	/* The block has no DART; DMA addresses are physical and the core's
	 * own GART translates the low 32 bits into device address space.
	 * GART entries hold PA >> 8 in 32 bits: 40-bit physical addresses.
	 * The A6's hold the page address itself: 32 bits.
	 */
	ret = dma_set_mask_and_coherent(&pdev->dev,
					DMA_BIT_MASK(variant->family == APPLE_VXD_FAMILY_MSVDX ?
						     32 : VXD_GART_PA_BITS));
	if (ret) {
		dev_err_probe(&pdev->dev, ret,
			      "failed to set the DMA mask\n");
		return ret;
	}

	if (variant->family == APPLE_VXD_FAMILY_MSVDX) {
		ret = devm_clk_bulk_get_all(&pdev->dev, &vxd->clks);
		if (ret < 0)
			return dev_err_probe(&pdev->dev, ret, "failed to get the ps clocks\n");
		if (!ret)
			return dev_err_probe(&pdev->dev, -ENODEV,
					     "no ps clocks: the core would be read unpowered\n");
		vxd->num_clks = ret;
	}

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;
	vxd->irq = irq;

	/*
	 * Level interrupt, enabled only once the firmware has taken its init
	 * message (apple_vxd_mbox_start()).
	 */
	ret = devm_request_irq(&pdev->dev, irq, apple_vxd_irq, IRQF_NO_AUTOEN,
			       dev_name(&pdev->dev), vxd);
	if (ret) {
		dev_err_probe(&pdev->dev, ret, "failed to request vxd IRQ\n");
		return ret;
	}

	pm_runtime_set_autosuspend_delay(&pdev->dev, 1000);
	pm_runtime_use_autosuspend(&pdev->dev);
	pm_runtime_enable(&pdev->dev);

	ret = apple_vxd_probe_hw(vxd);
	if (ret)
		goto err_disable_runtime_pm;

	ret = apple_vxd_gart_init(vxd);
	if (ret)
		goto err_disable_runtime_pm;

	ret = apple_vxd_h264_register(vxd);
	if (!ret)
		ret = apple_vxd_hevc_register(vxd);
	if (!ret)
		ret = apple_vxd_fw_request(vxd);
	if (ret)
		goto err_gart_fini;

	return 0;

err_gart_fini:
	apple_vxd_gart_fini(vxd);
err_disable_runtime_pm:
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
	return ret;
}

static void apple_vxd_remove(struct platform_device *pdev)
{
	struct apple_vxd_dev *vxd = platform_get_drvdata(pdev);

	/* No video node appears from here on. */
	apple_vxd_fw_request_cancel(vxd);
	vxd_watchdogs_cancel(vxd);
	apple_vxd_v4l2_cleanup(vxd);
	apple_vxd_fw_cleanup(vxd);
	apple_vxd_fw_release(vxd);
	/* fw_cleanup failed every fence: let a pending job finish first. */
	flush_work(&vxd->job_done_work);
	vxd_watchdogs_cancel(vxd);
	cancel_work_sync(&vxd->sched_work);
	apple_vxd_gart_fini(vxd);
	pm_runtime_dont_use_autosuspend(&pdev->dev);
	pm_runtime_disable(&pdev->dev);
}

/*
 * Reboot and kexec: stop the decoder's firmware and keep jobs from starting
 * it again, so a kernel started next (kexec) finds the coprocessor idle and
 * probes it afresh. User space may still run (kexec does not freeze it), so
 * the video node and the GART stay for its open file handles. This is
 * OrchardLinux/linux ad6c31f; e65da1e is the suppress_bind_attrs below.
 */
static void apple_vxd_shutdown(struct platform_device *pdev)
{
	struct apple_vxd_dev *vxd = platform_get_drvdata(pdev);

	if (!vxd)
		return;
	apple_vxd_fw_request_cancel(vxd);
	/*
	 * As in apple_vxd_suspend(): no job may start the firmware again.
	 * Hold off a last close, which frees the context this waits on.
	 */
	if (vxd->m2m_dev) {
		mutex_lock(&vxd->mdev.req_queue_mutex);
		v4l2_m2m_suspend(vxd->m2m_dev);
		mutex_unlock(&vxd->mdev.req_queue_mutex);
	}
	vxd_watchdogs_cancel(vxd);
	apple_vxd_fw_cleanup(vxd);
	flush_work(&vxd->job_done_work);
	vxd_watchdogs_cancel(vxd);
	cancel_work_sync(&vxd->sched_work);
}

static struct platform_driver apple_vxd_driver = {
	.probe = apple_vxd_probe,
	.remove = apple_vxd_remove,
	.shutdown = apple_vxd_shutdown,
	.driver = {
		.name = APPLE_VXD_DRV_NAME,
		.pm = &apple_vxd_pm_ops,
		.of_match_table = apple_vxd_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(apple_vxd_driver);

MODULE_DESCRIPTION("Apple VXD (PowerVR MSVDX) video decoder driver");
MODULE_FIRMWARE(APPLE_VXD_FW_NAME);
MODULE_FIRMWARE(APPLE_VXD390_FW_NAME);
MODULE_AUTHOR("Berkay Kösebay <brkosebay@users.noreply.github.com>");
MODULE_LICENSE("GPL");
