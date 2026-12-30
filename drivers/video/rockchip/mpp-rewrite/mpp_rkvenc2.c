// SPDX-License-Identifier: GPL-2.0-only
/*
 * The RKVENC2 encoder: registers, start, interrupt status, slices.
 *
 * Locking: the slice lock protects a job's slice lengths.
 * Does not: pair frames across cores (mpp_rkvenc2_dchs.c).
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_image.h"
#include "mpp_import.h"
#include "mpp_poll.h"
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_dchs.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_run.h"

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

static void rk_mpp_import_sync_for_device(const struct rk_mpp_import *import)
{
	size_t offset;

	/* One IOVA span over scattered pages, so clean them one by one. */
	for (offset = 0; offset < import->dmabuf->size; offset += PAGE_SIZE)
		dma_sync_single_for_device(import->dev, import->iova + offset,
					   PAGE_SIZE, DMA_TO_DEVICE);
}

/*
 * Write the CPU's view of the source frame and of the OSD bitmaps drawn over it
 * back to memory for the encoder.
 *
 * An import is mapped, and so cleaned, only when its fd is first seen, but a
 * frame pool rewrites the same few buffers for every frame.  Mainline heaps
 * are cached, and a caller that never asked for a cacheable buffer has no
 * reason to issue DMA_BUF_IOCTL_SYNC.
 */
static void rk_mpp_rkvenc2_sync_inputs(const struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	const struct rk_mpp_import *synced = NULL;
	u32 i;

	for (i = 0; i < image->binding_count; i++) {
		const struct rk_mpp_reg_binding *binding = &image->bindings[i];

		if ((binding->index < RK_MPP_RKVENC_SRC0_WORD ||
		     binding->index > RK_MPP_RKVENC_SRC2_WORD) &&
		    binding->index < RK_MPP_RKVENC_OSD_BASE_WORDS)
			continue;
		/* Planes, and regions, are normally offsets into one buffer. */
		if (!binding->import || binding->import == synced)
			continue;
		synced = binding->import;
		rk_mpp_import_sync_for_device(synced);
	}
}

static void rk_mpp_rkvenc2_prepare(struct rk_mpp_job *job)
{
	rk_mpp_rkvenc2_sync_inputs(job);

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
	u32 start;
	int ret;

	if (!rk_mpp_hw_find_clk(rk_mpp_job_hw(job), "clk_core"))
		return -ENODEV;
	ret = rk_mpp_job_validate_regs(job, RK_MPP_RKVENC_START_BASE);
	if (ret)
		return ret;

	/*
	 * The encoder can also fetch whole register sets from a table in memory.
	 * Nobody has checked the addresses in there.
	 */
	start = job->reg_image.regs[RK_MPP_RKVENC_START_BASE / sizeof(u32)];

	return start & RK_MPP_RKVENC_START_LINK_TABLE ? -EINVAL : 0;
}

/*
 * Clear what the encoder has raised since its hard interrupt handler looked.
 *
 * INT_CLR clears the bits that are written as 1, so a bit that came between the
 * read and the write of that handler still holds the line.  When the thread
 * returns, the line is unmasked but the clocks are off, so nobody can handle that
 * interrupt any more, and after a while the kernel disables the line for good.
 * Here the clocks are on and IRQF_ONESHOT keeps the hard handler out.
 */
static void rk_mpp_rkvenc2_drain_int_status(struct rk_mpp_hw *hw)
{
	u32 status;

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVENC_INT_STA_BASE);
	if (status)
		writel(status, hw->regs[0] + RK_MPP_RKVENC_INT_CLR_BASE);
}

static int rk_mpp_rkvenc2_init(struct rk_mpp_hw *hw)
{
	if (hw->ccu_node)
		hw->pair_lock = &hw->srv->rkvenc_dchs_lock;

	return 0;
}

/*
 * Let @job wait for the frame on the other core if it needs to, and start it.
 *
 * pair_lock is held: that frame must not give up its channel, be reset or lose
 * its power between the moment this job copies its transmit number and START.
 */
static int rk_mpp_rkvenc2_pair_and_start(struct rk_mpp_hw *hw,
					 struct rk_mpp_job *job)
{
	u32 start_value = 0;
	int ret;

	ret = rk_mpp_rkvenc2_dchs_patch(job);
	if (!ret)
		ret = rk_mpp_job_write_regs(job, RK_MPP_RKVENC_START_BASE,
					    &start_value);
	if (!ret)
		ret = rk_mpp_rkvenc2_program_watchdog(hw);
	if (!ret)
		ret = rk_mpp_job_may_start(hw, job);
	if (!ret)
		ret = rk_mpp_hw_start(hw, start_value, RK_MPP_RKVENC_START_BASE);
	if (ret)
		rk_mpp_rkvenc2_dchs_release(job);

	return ret;
}

static int rk_mpp_rkvenc2_start(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				struct rk_mpp_hw *group)
{
	int ret;

	ret = rk_mpp_hw_install_job(hw, job);
	if (ret)
		return ret;
	ret = rk_mpp_job_power_on(hw, job);
	if (ret)
		return ret;

	writel_relaxed(0x2, hw->regs[0] + RK_MPP_RKVENC_CLR_BASE);
	udelay(5);
	writel_relaxed(0x0, hw->regs[0] + RK_MPP_RKVENC_CLR_BASE);

	/*
	 * The job is in the slot, but the core does not run yet: what is raised now
	 * belongs to the frame before.  The handler would put the last slices of
	 * that frame into the fifo of this job, and userspace would count every
	 * later slice to the wrong frame.  Drop it while the core is held clear and
	 * cannot raise anything new.
	 */
	rk_mpp_rkvenc2_drain_int_status(hw);
	writel_relaxed(0x2, hw->regs[0] + RK_MPP_RKVENC_COUNTER_CLR_BASE);

	if (hw->pair_lock)
		mutex_lock(hw->pair_lock);
	ret = rk_mpp_rkvenc2_pair_and_start(hw, job);
	if (hw->pair_lock)
		mutex_unlock(hw->pair_lock);

	return ret;
}

VISIBLE_IF_KUNIT bool rk_mpp_job_rkvenc_slice_ready(struct rk_mpp_job *job)
{
	guard(spinlock_irqsave)(&job->rkvenc2.slice_lock);

	return !kfifo_is_empty(&job->rkvenc2.slice_fifo);
}

VISIBLE_IF_KUNIT bool rk_mpp_job_rkvenc_slice_done(struct rk_mpp_job *job)
{
	guard(spinlock_irqsave)(&job->rkvenc2.slice_lock);

	return job->rkvenc2.slice_done;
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

static irqreturn_t rk_mpp_rkvenc2_irq(struct rk_mpp_hw *hw)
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

	hw->io.irq_status |= status;

	/* Slice/overflow processing may notify or log, so it belongs in thread. */
	return IRQ_WAKE_THREAD;
}

/* Slices come before the end of the frame, and so does an overflow. */
static bool rk_mpp_rkvenc2_progress(struct rk_mpp_hw *hw,
				    struct rk_mpp_job *job, u32 *status)
{
	bool slice_ready = false;

	if (*status & (RK_MPP_RKVENC_INT_SLICE_DONE | RK_MPP_RKVENC_INT_END))
		slice_ready = rk_mpp_rkvenc2_read_slice_len(hw, job, status);
	if (*status & RK_MPP_RKVENC_INT_BS_OVERFLOW) {
		rk_mpp_rkvenc2_handle_bs_overflow(hw, job);
		job->rkvenc2.bs_overflow = true;
	}
	if (slice_ready)
		rk_mpp_session_poll_notify(job->session);

	/*
	 * An overflow restarts the write at the bottom of the buffer, so the
	 * head of this bitstream is gone.  It usually has an interrupt of its
	 * own; report it with the one that ends the frame.
	 */
	if (job->rkvenc2.bs_overflow)
		*status |= RK_MPP_RKVENC_INT_BS_OVERFLOW;

	return *status & RK_MPP_RKVENC_INT_END;
}

static int rk_mpp_rkvenc2_collect(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				  u32 status, bool *stop)
{
	int ret = rk_mpp_job_read_regs(job, RK_MPP_RKVENC_INT_STA_BASE, status);

	/* A reset clears the status, and it may leave the clocks off. */
	*stop = status & RK_MPP_RKVENC_RESET_MASK;
	if (!*stop)
		rk_mpp_rkvenc2_drain_int_status(hw);

	return ret;
}

static const struct rk_mpp_backend_ops rk_mpp_rkvenc2_backend_ops = {
	.init = rk_mpp_rkvenc2_init,
	.prepare = rk_mpp_rkvenc2_prepare,
	.validate = rk_mpp_rkvenc2_validate,
	.start = rk_mpp_rkvenc2_start,
	.release = rk_mpp_rkvenc2_dchs_release,
	.irq = rk_mpp_rkvenc2_irq,
	.progress = rk_mpp_rkvenc2_progress,
	.collect = rk_mpp_rkvenc2_collect,
};
