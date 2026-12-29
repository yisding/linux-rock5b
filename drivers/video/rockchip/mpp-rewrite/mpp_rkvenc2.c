// SPDX-License-Identifier: GPL-2.0-only
/*
 * The RKVENC2 encoder: registers, start, interrupt status, slices.
 *
 * Locking: the slice lock protects a job's slice lengths.
 * Does not: pair frames across cores (mpp_rkvenc2_dchs.c).
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_image.h"
#include "mpp_irq.h"
#include "mpp_poll.h"
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_reset.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_dchs.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_run.h"
#include "mpp_topology.h"

static const struct rk_mpp_backend_ops rk_mpp_rkvenc2_backend_ops;

static const u16 rk_mpp_rkvenc_pic_regs[] = {
	0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
	12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23,
};

static const u16 rk_mpp_rkvenc_osd_regs[] = {
	20, 21, 22, 23, 24, 25, 26, 27,
};

/* H.264 and H.265 encoding use the same address registers. */
static const struct rk_mpp_trans_table rk_mpp_rkvenc_tables[] = {
	RK_MPP_TRANS_TABLE(rk_mpp_rkvenc_pic_regs, RK_MPP_RKVENC_PIC_BASE_WORDS),
	RK_MPP_TRANS_TABLE(rk_mpp_rkvenc_osd_regs, RK_MPP_RKVENC_OSD_BASE_WORDS),
};

static const u16 rk_mpp_rkvenc_owned_regs[] = {
	RK_MPP_RKVENC_FMT_WORD, RK_MPP_RKVENC_DCHS_WORD,
};

const struct rk_mpp_codec rk_mpp_rkvenc2_codec = {
	.layout = {
		.region_count = 1,
		.regions = { { 0, RK_MPP_RKVENC2_MIN_REG_SIZE } },
	},
	.tables = rk_mpp_rkvenc_tables,
	.table_count = ARRAY_SIZE(rk_mpp_rkvenc_tables),
	.format_word = RK_MPP_RKVENC_FMT_WORD,
	.owned = RK_MPP_TRANS_TABLE(rk_mpp_rkvenc_owned_regs, 0),
	.rcb_limit = 4,
};

const struct rk_mpp_hw_match rk_mpp_rkvenc2_core = {
	.name = "rkvenc2",
	.alias = "rkvenc",
	.ccu_compatible = "rockchip,rkv-encoder-v2-ccu",
	.type = RK_MPP_DEVICE_RKVENC,
	.requires_clocks = true,
	.min_reg_size = RK_MPP_RKVENC2_MIN_REG_SIZE,
	.codec = &rk_mpp_rkvenc2_codec,
	.expected_hw_id = RK_MPP_RKVENC2_HW_ID,
	.ops = &rk_mpp_rkvenc2_backend_ops,
};

const struct rk_mpp_hw_match rk_mpp_rkvenc2_ccu = {
	.name = "rkvenc2-ccu",
	.type = RK_MPP_DEVICE_BUTT,
};

struct rk_mpp_rkvenc_timeout_entry {
	u32 pixels;
	u32 timeout_ms;
};

static const struct rk_mpp_rkvenc_timeout_entry
rk_mpp_rkvenc_timeout_table[] = {
	{ 1920 * 1088, 50 },
	{ 2560 * 1440, 100 },
	{ 4096 * 2304, 200 },
	{ 8192 * 8192, 400 },
	{ 15360 * 8640, RK_MPP_RKVENC_WATCHDOG_MAX_TIMEOUT_MS },
};

VISIBLE_IF_KUNIT u32
rk_mpp_rkvenc2_watchdog_threshold(u32 watchdog, u32 resolution, u64 core_rate)
{
	u32 timeout_ms = RK_MPP_RKVENC_WATCHDOG_MAX_TIMEOUT_MS;
	u32 width8;
	u32 height8;
	u64 threshold;
	u64 pixels;
	u32 i;

	width8 = (resolution & RK_MPP_RKVENC_RESOLUTION_WIDTH8_MASK) + 1;
	height8 = ((resolution & RK_MPP_RKVENC_RESOLUTION_HEIGHT8_MASK) >> 16) + 1;
	pixels = (u64)width8 * height8 * 64;

	for (i = 0; i < ARRAY_SIZE(rk_mpp_rkvenc_timeout_table); i++) {
		if (pixels <= rk_mpp_rkvenc_timeout_table[i].pixels) {
			timeout_ms = rk_mpp_rkvenc_timeout_table[i].timeout_ms;
			break;
		}
	}

	threshold = timeout_ms * (core_rate / RK_MPP_RKVENC_WATCHDOG_SCALE_HZ);
	threshold = min_t(u64, threshold, RK_MPP_RKVENC_WATCHDOG_FRAME_MASK);

	return (watchdog & RK_MPP_RKVENC_WATCHDOG_SUBMODULE_MASK) |
	       (u32)threshold;
}

VISIBLE_IF_KUNIT bool rk_mpp_job_rkvenc_slice_mode(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	u32 enc_pic;
	u32 sli_split;

	if (job->client_type != RK_MPP_DEVICE_RKVENC)
		return false;
	if (RK_MPP_RKVENC_ENC_PIC_WORD >= image->reg_words ||
	    RK_MPP_RKVENC_SLI_SPLIT_WORD >= image->reg_words)
		return false;

	enc_pic = image->regs[RK_MPP_RKVENC_ENC_PIC_WORD];
	sli_split = image->regs[RK_MPP_RKVENC_SLI_SPLIT_WORD];

	return (enc_pic & RK_MPP_RKVENC_ENC_PIC_SLEN_FIFO) &&
	       (sli_split & RK_MPP_RKVENC_SLI_SPLIT_EN);
}

/*
 * BSP rkvenc2_check_split_task() FIXUP: VEPU580 H.264 encoding is broken when
 * the external line buffer and the slice flush are enabled together, so the
 * shipped driver clears the flush bit for that combination.  Runs on the
 * job-private register image after fd-to-IOVA translation (so word 22 holds a
 * real address rather than a packed fd) and before any MMIO write.
 */
VISIBLE_IF_KUNIT void
rk_mpp_job_rkvenc_fixup_slice_flush(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_image;

	if (RK_MPP_RKVENC_EXT_LINE_BUF_WORD >= image->reg_words)
		return;
	if (!image->regs[RK_MPP_RKVENC_EXT_LINE_BUF_WORD])
		return;
	/* H.265 is unaffected by the erratum. */
	if (image->regs[RK_MPP_RKVENC_ENC_PIC_WORD] &
	    RK_MPP_RKVENC_ENC_PIC_STND)
		return;

	image->regs[RK_MPP_RKVENC_SLI_SPLIT_WORD] &=
		~RK_MPP_RKVENC_SLI_SPLIT_FLUSH;
}

static void rk_mpp_rkvenc2_prepare(struct rk_mpp_job *job)
{
	job->rkvenc2.slice_mode = rk_mpp_job_rkvenc_slice_mode(job);
	if (job->rkvenc2.slice_mode)
		rk_mpp_job_rkvenc_fixup_slice_flush(job);
}

static int rk_mpp_rkvenc2_program_watchdog(struct rk_mpp_hw *hw)
{
	struct clk *core_clk;
	unsigned long core_rate;
	u32 resolution;
	u32 watchdog;

	core_clk = rk_mpp_hw_find_clk(hw, "clk_core");
	if (!core_clk)
		return -ENODEV;
	core_rate = clk_get_rate(core_clk);
	if (!core_rate)
		return -EINVAL;

	watchdog = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_WATCHDOG_BASE);
	resolution = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_RESOLUTION_BASE);
	watchdog = rk_mpp_rkvenc2_watchdog_threshold(watchdog, resolution, core_rate);
	writel_relaxed(watchdog, hw->regs[0] + RK_MPP_RKVENC_WATCHDOG_BASE);

	return 0;
}

static int rk_mpp_rkvenc2_validate(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	int ret;

	if (!rk_mpp_hw_find_clk(hw, "clk_core"))
		return -ENODEV;

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		return ret;

	return rk_mpp_job_validate_write_regs(job, image,
					      RK_MPP_RKVENC_START_BASE);
}

/*
 * Drain any interrupt status the encoder latched after the top half sampled
 * it, while the clocks are still running.
 *
 * INT_CLR is write-1-to-clear (BSP mpp_rkvenc2.c writes 0xffffffff to it on
 * reset), so the top half's writel(status, INT_CLR) clears exactly the bits it
 * read and nothing else. A bit the hardware raises between that read and that
 * write therefore survives, and holds the level line asserted. With
 * IRQF_ONESHOT the redelivery lands after this thread has returned -- i.e.
 * after rk_mpp_hw_power_off() -- so the line is asserted against a core whose
 * clocks are gated. The regs-live gate in rk_mpp_hw_irq() keeps that from
 * becoming MMIO, but an asserted level line nobody handles still ends in
 * "irq NN: nobody cared" and a dead encoder IRQ for the rest of the boot.
 *
 * Clearing what is actually latched, here, is the only place both facts hold:
 * the clocks are on, and the top half cannot run again until we return.
 */
static void rk_mpp_rkvenc2_drain_int_status(struct rk_mpp_hw *hw)
{
	u32 status;

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_INT_STA_BASE);
	if (status)
		writel(status, hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
}

static int rk_mpp_rkvenc2_submit(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	u32 start_value = 0;
	bool cleared;
	struct mutex *dchs_lock = NULL;
	bool finished;
	bool irq_disabled;
	bool quarantined;
	u64 generation;
	int ret;

	if (!hw)
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;

	mutex_lock(&hw->run_lock);
	if (rk_mpp_job_hw(job) != hw ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock;
	}
	ret = rk_mpp_hw_begin_active_job(hw, job, &generation);
	if (ret)
		goto err_unlock;

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		goto err_clear_active;
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	writel_relaxed(0x2, hw->regs[0] + RK_MPP_RKVENC_CLR_BASE);
	udelay(5);
	writel_relaxed(0x0, hw->regs[0] + RK_MPP_RKVENC_CLR_BASE);

	/*
	 * This job owns the active slot from here on, but the core is not
	 * running yet, so any interrupt status still asserted belongs to the
	 * previous frame and would be serviced against this job -- pushing its
	 * trailing slice records into this job's fifo and shifting every
	 * subsequent record, which userspace sees as frame-framing corruption.
	 * A trailing status can survive its own frame: read_slice_len() merges
	 * and clears a late status only when it carries INT_DONE, and the
	 * ONESHOT line stays masked until that frame's threaded handler has
	 * already completed.  Drop it now, while the core is held clear and
	 * cannot re-raise; a delivery that still arrives before the start
	 * write then reads an empty status and is ignored as IRQ_NONE.
	 */
	rk_mpp_rkvenc2_drain_int_status(hw);
	writel_relaxed(0x2, hw->regs[0] + RK_MPP_RKVENC_COUNTER_CLR_BASE);

	/*
	 * A producer completion runs on another core's IRQ thread. Keep its
	 * DCHS release, reset, and power-off outside the interval in which this
	 * consumer copies the producer's TX id and makes RXE live in hardware.
	 */
	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	ret = rk_mpp_rkvenc2_dchs_patch(job);
	if (ret)
		goto err_power_off;

	ret = rk_mpp_job_write_regs(job, image, RK_MPP_RKVENC_START_BASE,
				    &start_value);
	if (ret)
		goto err_power_off;
	ret = rk_mpp_rkvenc2_program_watchdog(hw);
	if (ret)
		goto err_power_off;
	if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ret = rk_mpp_hw_start(hw, generation, start_value,
			      RK_MPP_RKVENC_START_BASE);
	if (ret)
		goto err_power_off;
	rk_mpp_count_started_core(job);
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return 0;

err_power_off:
	rk_mpp_rkvenc2_dchs_release(job);
	/*
	 * The encoder's hard IRQ handler takes a temporary job reference and
	 * reads core MMIO.  Drain it before gating the clocks or dropping the
	 * active-slot reference: otherwise it can touch a powered-off register
	 * window, or its put can be the last one and run the sleeping dma-buf
	 * teardown from hardirq context.  _nosync is required -- disable_irq()
	 * would wait for the threaded handler, which takes the run_lock we
	 * already hold.
	 */
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	rk_mpp_hw_power_off(hw);
	cleared = rk_mpp_hw_clear_active_job(hw, job,
					     RK_MPP_END_START_FAILURE, &claim);
	if (WARN_ON_ONCE(!cleared)) {
		rk_mpp_hw_fail(hw, -EUCLEAN);
		ret = 0;
	} else {
		finished = rk_mpp_activation_finish_observed_terminal(hw, NULL,
								      &claim,
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
			0, false, 0);
		if (WARN_ON_ONCE(!finished)) {
			quarantined =
				rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
								   -EUCLEAN, 0, NULL,
								   0, NULL);
			WARN_ON_ONCE(!quarantined);
			ret = 0;
		} else {
			WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
		}
	}
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);
	return ret;
err_clear_active:
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	cleared = rk_mpp_hw_clear_active_job(hw, job,
					     RK_MPP_END_START_FAILURE, &claim);
	if (WARN_ON_ONCE(!cleared)) {
		rk_mpp_hw_fail(hw, -EUCLEAN);
		ret = 0;
	} else {
		finished = rk_mpp_activation_finish_observed_terminal(hw, NULL,
								      &claim,
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
			0, false, 0);
		if (WARN_ON_ONCE(!finished)) {
			quarantined =
				rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
								   -EUCLEAN, 0, NULL,
								   0, NULL);
			WARN_ON_ONCE(!quarantined);
			ret = 0;
		} else {
			WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
		}
	}
	rk_mpp_hw_enable_irq(hw, irq_disabled);
err_unlock:
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);
	return ret;
}

/*
 * Queue one slice record, by the vendor driver's rule: the last free slot is
 * kept for the final record, of which there is one per frame, and a record that
 * finds no room is merged into the next one stored.  A slow reader then gets
 * coarser slices, but the byte count stays exact and the stream always ends.
 */
VISIBLE_IF_KUNIT void rk_mpp_job_push_rkvenc_slice(struct rk_mpp_job *job, u32 value)
{
	unsigned long flags;
	bool last;

	spin_lock_irqsave(&job->rkvenc2.slice_lock, flags);
	last = (value & RK_MPP_RKVENC_SLICE_LAST) && !job->rkvenc2.slice_done;
	value = (value & ~RK_MPP_RKVENC_SLICE_LAST) + job->rkvenc2.slice_carry;
	if (last || kfifo_avail(&job->rkvenc2.slice_fifo) > 1) {
		job->rkvenc2.slice_carry = 0;
		if (last) {
			job->rkvenc2.slice_done = true;
			value |= RK_MPP_RKVENC_SLICE_LAST;
		}
		kfifo_in(&job->rkvenc2.slice_fifo, &value, 1);
	} else {
		job->rkvenc2.slice_carry = value;
	}
	spin_unlock_irqrestore(&job->rkvenc2.slice_lock, flags);
}

VISIBLE_IF_KUNIT bool rk_mpp_rkvenc2_read_slice_len(struct rk_mpp_hw *hw,
						    struct rk_mpp_job *job,
						    u32 *irq_status)
{
	u32 sli_num;
	u32 new_irq_status;
	bool last;
	bool queued = false;
	u32 i;

	if (!job->rkvenc2.slice_mode)
		return false;

	sli_num = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_SLICE_NUM_BASE) &
		  RK_MPP_RKVENC_SLICE_NUM_MASK;
	new_irq_status = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_INT_STA_BASE);
	if (new_irq_status != *irq_status &&
	    (new_irq_status & RK_MPP_RKVENC_INT_DONE)) {
		*irq_status |= new_irq_status;
		sli_num = readl_relaxed(hw->regs[0] +
					RK_MPP_RKVENC_SLICE_NUM_BASE) &
			  RK_MPP_RKVENC_SLICE_NUM_MASK;
		writel(new_irq_status, hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
	}

	last = *irq_status & RK_MPP_RKVENC_INT_END;
	for (i = 0; i < sli_num; i++) {
		u32 value = readl_relaxed(hw->regs[0] +
					  RK_MPP_RKVENC_SLICE_LEN_BASE);

		last |= value & RK_MPP_RKVENC_SLICE_LAST;
		if (last && i == sli_num - 1)
			value |= RK_MPP_RKVENC_SLICE_LAST;

		rk_mpp_job_push_rkvenc_slice(job, value);
		queued = true;
	}

	if (last && !rk_mpp_job_rkvenc_slice_done(job)) {
		u32 value = RK_MPP_RKVENC_SLICE_LAST;

		rk_mpp_job_push_rkvenc_slice(job, value);
		queued = true;
	}

	return queued || rk_mpp_job_rkvenc_slice_ready(job);
}

VISIBLE_IF_KUNIT u32 rk_mpp_rkvenc2_advance_bs_write(u32 write, u32 top, u32 bottom)
{
	u32 next;

	if (check_add_overflow(write, 128U, &next) || next >= top)
		return bottom;

	return next;
}

VISIBLE_IF_KUNIT bool rk_mpp_rkvenc2_irq_needs_reset(u32 irq_status)
{
	return irq_status & RK_MPP_RKVENC_RESET_MASK;
}

static void
rk_mpp_rkvenc2_handle_bs_overflow(struct rk_mpp_hw *hw,
				  struct rk_mpp_job *job)
{
	u32 bottom;
	u32 read;
	u32 state;
	u32 top;
	u32 write;

	read = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_READ_BASE);
	state = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_STATE_BASE);
	top = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_TOP_BASE);
	bottom = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_BS_BOTTOM_BASE);
	write = rk_mpp_rkvenc2_advance_bs_write(state, top, bottom);
	writel_relaxed(write, hw->regs[0] + RK_MPP_RKVENC_BS_WRITE_BASE);

	dev_warn_ratelimited(hw->dev,
			     "job %u bitstream overflow [%#x %#x %#x %#x]\n",
			     job->id, top, bottom, write, read);
}

static irqreturn_t
rk_mpp_rkvenc2_irq(struct rk_mpp_hw *hw,
		   const struct rk_mpp_irq_register_lease *lease)
{
	u32 status;

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_INT_STA_BASE);
	if (!status)
		return IRQ_NONE;
	atomic_inc(&hw->srv->counters.irq_count);

	writel(status, hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
	if (status & RK_MPP_RKVENC_INT_WATCHDOG)
		writel(RK_MPP_RKVENC_INT_WATCHDOG,
		       hw->regs[0] + RK_MPP_RKVENC_INT_MASK_BASE);

	rk_mpp_hw_record_irq_status(hw, lease, status);

	/* Slice/overflow processing may notify or log, so it belongs in thread. */
	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_mpp_rkvenc2_thread(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED;
	struct mutex *dchs_lock = NULL;
	bool fault_pending = false;
	bool finished;
	bool quarantined;
	bool slice_ready = false;
	u32 irq_status = 0;
	int reset_ret;
	int ret;

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_peek_irq_job(hw, &irq_status, NULL,
				     &fault_pending);
	if (!job) {
		if (fault_pending) {
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		atomic_inc(&hw->srv->counters.spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVENC,
					   -ENOENT, irq_status, 0);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}

	if (irq_status & (RK_MPP_RKVENC_INT_SLICE_DONE |
			  RK_MPP_RKVENC_INT_END))
		slice_ready = rk_mpp_rkvenc2_read_slice_len(hw, job, &irq_status);
	if (irq_status & RK_MPP_RKVENC_INT_BS_OVERFLOW) {
		rk_mpp_rkvenc2_handle_bs_overflow(hw, job);
		job->rkvenc2.bs_overflow = true;
	}
	if (slice_ready)
		rk_mpp_session_poll_notify(job->session);

	if (!(irq_status & RK_MPP_RKVENC_INT_END)) {
		rk_mpp_hw_take_irq_status(hw, NULL);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}

	/*
	 * An overflow restarts the write at the bottom of the buffer, so the
	 * head of this bitstream is gone.  It usually has an interrupt of its
	 * own; report it with the one that ends the frame.
	 */
	if (job->rkvenc2.bs_overflow)
		irq_status |= RK_MPP_RKVENC_INT_BS_OVERFLOW;

	job = rk_mpp_hw_take_irq_job(hw, NULL, &fault_pending, &claim);
	if (!job) {
		if (!fault_pending) {
			atomic_inc(&hw->srv->counters.spurious_irq_count);
			rk_mpp_debug_record_values(hw->srv, hw,
						   RK_MPP_DEBUG_SPURIOUS_IRQ,
						   0, 0,
						   RK_MPP_DEVICE_RKVENC,
						   -ENOENT, irq_status, 0);
		}
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, 0, irq_status, 0);
	rk_mpp_hw_disarm_watchdog(hw);

	ret = rk_mpp_job_read_regs(job);
	if (!ret)
		ret = rk_mpp_job_store_result_word(job,
						   RK_MPP_RKVENC_INT_STA_BASE,
						   irq_status);

	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	if (rk_mpp_rkvenc2_irq_needs_reset(irq_status)) {
		reset_ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							reset_ret, reset_ret,
							&recovery, 0,
							NULL);
			rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
								    &claim,
								       reset_ret,
								       &recovery, 0,
								       NULL))) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							-EUCLEAN, reset_ret,
							&recovery, 0,
							NULL);
			rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
	} else {
		/*
		 * Not after a reset: that cleared the status, and one that
		 * ended in terminal isolation has gated the clocks as well.
		 */
		rk_mpp_rkvenc2_drain_int_status(hw);
	}
	finished = rk_mpp_rkvenc2_irq_needs_reset(irq_status) ||
		rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							   observation, irq_status,
								   false, 0);
	if (WARN_ON_ONCE(!finished)) {
		quarantined =
			rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
							   -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	mutex_unlock(&hw->run_lock);

	return IRQ_HANDLED;
}

static const struct rk_mpp_backend_ops rk_mpp_rkvenc2_backend_ops = {
	.prepare = rk_mpp_rkvenc2_prepare,
	.validate = rk_mpp_rkvenc2_validate,
	.submit = rk_mpp_rkvenc2_submit,
	.release = rk_mpp_rkvenc2_dchs_release,
	.irq = rk_mpp_rkvenc2_irq,
	.thread = rk_mpp_rkvenc2_thread,
};
