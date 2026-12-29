// SPDX-License-Identifier: GPL-2.0-only
/*
 * The RKVDEC2 decoder on one core, alone or under the soft CCU.
 *
 * Locking: the coordinator's run_lock covers arming through START.
 * Does not: build descriptor chains (mpp_rkvdec2_hard_ccu.c).
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_image.h"
#include "mpp_iommu.h"
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_topology.h"

static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_backend_ops;
static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_ccu_ops;

/*
 * The registers that hold a buffer address.  They match the vendor driver's
 * trans_tbl_* tables in mpp_rkvdec2.c element for element: a driver that
 * translates other registers programs the hardware wrongly.  H.264, H.265 and
 * AVS2 use the same ones.
 */
static const u16 rk_mpp_rkvdec_h26x_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 161, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	173, 174, 175, 176, 177, 178, 179, 180, 181, 182, 183, 184, 185,
	186, 187, 188, 189, 190, 191, 192, 193, 194, 195, 196, 197, 198,
	199,
};

static const u16 rk_mpp_rkvdec_vp9d_regs[] = {
	128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
	141, 142, 160, 162, 164, 165, 166, 167, 168, 169, 170, 171, 172,
	180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191, 192,
	193, 194, 195, 196, 197, 198, 199,
};

static const struct rk_mpp_trans_table rk_mpp_rkvdec_tables[] = {
	[RK_MPP_RKVDEC_FMT_H265D] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_h26x_regs, 0),
	[RK_MPP_RKVDEC_FMT_H264D] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_h26x_regs, 0),
	[RK_MPP_RKVDEC_FMT_VP9D] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_vp9d_regs, 0),
	[RK_MPP_RKVDEC_FMT_AVS2] = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_h26x_regs, 0),
};

static const u16 rk_mpp_rkvdec_owned_regs[] = { RK_MPP_RKVDEC_REG_FMT };

const struct rk_mpp_codec rk_mpp_rkvdec2_codec = {
	.layout = {
		.region_count = 1,
		.regions = { { 0, RK_MPP_RKVDEC2_MIN_REG_SIZE } },
	},
	.tables = rk_mpp_rkvdec_tables,
	.table_count = ARRAY_SIZE(rk_mpp_rkvdec_tables),
	.format_word = RK_MPP_RKVDEC_REG_FMT,
	.table_per_format = true,
	.owned = RK_MPP_TRANS_TABLE(rk_mpp_rkvdec_owned_regs, 0),
	.rcb_limit = RK_MPP_MAX_RCB_ELEMS,
};

const struct rk_mpp_hw_match rk_mpp_rkvdec2_core = {
	.name = "rkvdec2",
	.alias = "rkvdec",
	.ccu_compatible = "rockchip,rkv-decoder-v2-ccu",
	.type = RK_MPP_DEVICE_RKVDEC,
	.requires_clocks = true,
	.requires_core_mask = true,
	.min_reg_size = RK_MPP_RKVDEC2_MIN_REG_SIZE,
	.codec = &rk_mpp_rkvdec2_codec,
	.expected_hw_id = RK_MPP_RKVDEC2_HW_ID,
	.ops = &rk_mpp_rkvdec2_backend_ops,
};

const struct rk_mpp_hw_match rk_mpp_rkvdec2_ccu = {
	.name = "rkvdec2-ccu",
	.type = RK_MPP_DEVICE_BUTT,
	.requires_clocks = true,
	.min_reg_size = RK_MPP_RKVDEC2_CCU_MIN_REG_SIZE,
	.ops = &rk_mpp_rkvdec2_ccu_ops,
};

VISIBLE_IF_KUNIT u32 rk_mpp_rkvdec2_ccu_timeout_threshold(u32 width, u32 height,
							  u32 bitdepth)
{
	u64 adjusted_width = width;
	u64 pixels;

	if (bitdepth > 8)
		adjusted_width = DIV_ROUND_UP_ULL((u64)width * bitdepth, 8);

	if (check_mul_overflow(adjusted_width, (u64)height, &pixels))
		return RK_MPP_RKVDEC_CCU_TIMEOUT_100MS;

	if (pixels < RK_MPP_RKVDEC_1080P_PIXELS)
		return RK_MPP_RKVDEC_CCU_TIMEOUT_20MS;
	if (pixels < RK_MPP_RKVDEC_4K_PIXELS)
		return RK_MPP_RKVDEC_CCU_TIMEOUT_50MS;

	return RK_MPP_RKVDEC_CCU_TIMEOUT_100MS;
}

/* Turn the coordinator of @job on, until rk_mpp_rkvdec2_release(). */
int rk_mpp_rkvdec2_acquire_ccu_power(struct rk_mpp_job *job)
{
	int ret;

	if (job->rkvdec2.ccu_powered)
		return 0;

	ret = rk_mpp_hw_power_on(job->rkvdec2.ccu);
	if (!ret)
		job->rkvdec2.ccu_powered = true;

	return ret;
}

/*
 * Keep every core in @core_mask powered, the one that @job runs on included:
 * the power reference that a job has on its own core ends with the job, but the
 * hold can outlive it.  @job must not have a hold yet.
 */
int rk_mpp_core_hold_acquire(struct rk_mpp_job *job, u32 core_mask)
{
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_hw *core = rk_mpp_job_hw(job);
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;
	struct rk_mpp_core_hold hold = {};
	struct rk_mpp_hw *hw;
	u32 powered = 0;
	int ret = 0;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, admit.link) {
		if (!rk_mpp_hw_usable(hw) ||
		    hw->ccu_node != ccu->dev->of_node ||
		    hw->iommu.domain != core->iommu.domain ||
		    (hw->core_mask & core_mask) != hw->core_mask)
			continue;
		if (hold.count == ARRAY_SIZE(hold.cores)) {
			ret = -EOPNOTSUPP;
			break;
		}
		rk_mpp_hw_get(hw);
		hold.cores[hold.count++] = hw;
	}
	mutex_unlock(&srv->hw_lock);
	if (ret)
		goto err_put;

	for (; powered < hold.count; powered++) {
		ret = rk_mpp_hw_power_on(hold.cores[powered]);
		if (ret)
			goto err_power_off;
	}
	job->rkvdec2.hold = hold;

	return 0;

err_power_off:
	while (powered--)
		rk_mpp_hw_power_off(hold.cores[powered]);
err_put:
	while (hold.count--)
		rk_mpp_hw_put(hold.cores[hold.count]);
	return ret;
}

static void rk_mpp_core_hold_release(struct rk_mpp_job *job)
{
	struct rk_mpp_core_hold *hold = &job->rkvdec2.hold;
	u32 i;

	for (i = 0; i < hold->count; i++) {
		rk_mpp_hw_power_off(hold->cores[i]);
		rk_mpp_hw_put(hold->cores[i]);
	}
	hold->count = 0;
}

void rk_mpp_rkvdec2_configure_cache(struct rk_mpp_hw *hw)
{
	static const u32 cache_size_bases[] = {
		RK_MPP_RKVDEC_CACHE0_SIZE_BASE,
		RK_MPP_RKVDEC_CACHE1_SIZE_BASE,
		RK_MPP_RKVDEC_CACHE2_SIZE_BASE,
	};
	static const u32 cache_clear_bases[] = {
		RK_MPP_RKVDEC_CLR_CACHE0_BASE,
		RK_MPP_RKVDEC_CLR_CACHE1_BASE,
		RK_MPP_RKVDEC_CLR_CACHE2_BASE,
	};
	u32 i;

	rk_mpp_hw_assert_powered(hw);
	for (i = 0; i < ARRAY_SIZE(cache_size_bases); i++)
		writel_relaxed(RK_MPP_RKVDEC_CACHE_CFG,
			       hw->regs[0] + cache_size_bases[i]);
	for (i = 0; i < ARRAY_SIZE(cache_clear_bases); i++)
		writel_relaxed(1, hw->regs[0] + cache_clear_bases[i]);
	writel_relaxed(RK_MPP_RKVDEC_MAX_READS,
		       hw->regs[0] + RK_MPP_RKVDEC_MAX_READS_BASE);
}

bool
rk_mpp_rkvdec2_link_regs_ready(struct rk_mpp_hw *hw,
			       const struct rk_mpp_rkvdec2_link_info *info)
{
	return rk_mpp_hw_reg_range_valid(hw, RK_MPP_RKVDEC_LINK_REGION,
					 info->irq_base, sizeof(u32));
}

/* Like rk_mpp_job_may_start(), for a job that has a coordinator. */
static int rk_mpp_rkvdec2_may_start(const struct rk_mpp_hw *hw,
				    const struct rk_mpp_job *job)
{
	int ret = rk_mpp_job_may_start(hw, job);

	if (!ret && !rk_mpp_hw_usable(job->rkvdec2.ccu))
		ret = -ENODEV;

	return ret;
}

/*
 * Register the core with its coordinator: work mode, WORK_EN, CORE_WORK.  BSP
 * order: this comes before any setup of the core itself, so that the cache and
 * task registers are written on a core that the coordinator already tracks as
 * work-pending.
 */
VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_soft_ccu_arm(struct rk_mpp_hw *hw,
						 struct rk_mpp_job *job)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;
	void __iomem *ccu_regs;
	void __iomem *link;

	if (!rk_mpp_rkvdec2_link_regs_ready(hw, link_info))
		return -EOPNOTSUPP;
	if (!hw->core_mask)
		return -EINVAL;

	lockdep_assert_held(&ccu->run_lock);
	/* Arming writes the core's link regs and the coordinator regs. */
	rk_mpp_hw_assert_powered(hw);
	rk_mpp_hw_assert_powered(ccu);
	link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
	writel_relaxed(RK_MPP_RKVDEC_LINK_CORE_WORK_MODE |
		       RK_MPP_RKVDEC_LINK_CCU_WORK_MODE,
		       link + link_info->irq_base);

	ccu_regs = ccu->regs[0];
	writel_relaxed(RK_MPP_RKVDEC_CCU_WORK_EN,
		       ccu_regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	writel_relaxed(RK_MPP_RKVDEC_CCU_WORK_MODE,
		       ccu_regs + RK_MPP_RKVDEC_CCU_WORK_MODE_BASE);
	writel_relaxed(hw->core_mask,
		       ccu_regs + RK_MPP_RKVDEC_CCU_CORE_WORK_BASE);

	return 0;
}

/*
 * Tell the coordinator which core starts next.  As in the BSP, CORE_STA is the
 * last word that it gets before START.
 */
static int rk_mpp_rkvdec2_soft_ccu_announce(struct rk_mpp_hw *hw,
					    struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&ccu->run_lock);
	ret = rk_mpp_rkvdec2_may_start(hw, job);
	if (ret)
		return ret;
	rk_mpp_hw_assert_powered(ccu);
	writel_relaxed(hw->core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_STA_BASE);

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_publish_and_start_core(struct rk_mpp_hw *hw,
							   struct rk_mpp_job *job,
							   u32 start_value)
{
	int ret;

	rk_mpp_hw_assert_powered(hw);
	if (job->rkvdec2.ccu) {
		ret = rk_mpp_rkvdec2_soft_ccu_announce(hw, job);
		if (ret)
			return ret;
	}

	return rk_mpp_hw_start(hw, start_value | RK_MPP_RKVDEC_START_EN,
			       RK_MPP_RKVDEC_START_BASE);
}

/* Whatever @job gets here, rk_mpp_rkvdec2_release() gives back. */
static int rk_mpp_rkvdec2_acquire_soft_ccu(struct rk_mpp_hw *hw,
					   struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_hw *ccu;
	u32 ccu_cores = 0;
	int ret;

	ccu = rk_mpp_hw_get_ccu_for_core(srv, hw);
	if (!ccu)
		return -ENODEV;
	job->rkvdec2.ccu = ccu;
	ret = rk_mpp_rkvdec2_acquire_ccu_power(job);
	if (ret)
		return ret;
	if (!rk_mpp_hw_usable(ccu))
		return -ENODEV;

	/*
	 * BSP contract (rkvdec2_ccu_power_on/off): while the coordinator is in
	 * work mode, every core that it may schedule stays powered.  CORE_WORK can
	 * still name a core of an earlier job.  If that one had suspended since,
	 * the coordinator would touch registers without a clock and stall the
	 * interconnect.  So every job holds all of the cores until
	 * rk_mpp_rkvdec2_release().
	 */
	ret = rk_mpp_rkvdec2_ccu_core_mask(hw, &ccu_cores);
	if (ret)
		return ret;

	return rk_mpp_core_hold_acquire(job, ccu_cores);
}

/* All cores that work under the coordinator of @core now, as core_mask bits. */
int rk_mpp_rkvdec2_ccu_core_mask(struct rk_mpp_hw *core, u32 *mask)
{
	struct rk_mpp_service *srv = core->srv;
	struct rk_mpp_hw *hw;

	*mask = 0;
	guard(mutex)(&srv->hw_lock);
	if (!rk_mpp_hw_group_ready_locked(core))
		return -EXDEV;
	list_for_each_entry(hw, &srv->hw_list, admit.link) {
		if (rk_mpp_hw_usable(hw) && hw->ccu_node == core->ccu_node)
			*mask |= hw->core_mask;
	}

	return 0;
}

/*
 * Stop a core that its coordinator knows about.
 *
 * The coordinator would go on to list a core that is reset behind its back as
 * busy, with the CORE_ERR that the reset raised.  While a job of the sibling keeps
 * the coordinator powered, the next job on this core would then stall until its
 * watchdog expires.  So disconnect the core, reset it, clear the error and connect
 * it again, as the BSP does.  The job must still hold the coordinator's power.
 */
static int rk_mpp_rkvdec2_stop(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;
	u32 core_mask;
	int ret;

	if (!ccu)
		return rk_mpp_hw_stop_and_recover(hw);

	core_mask = hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK;
	mutex_lock(&ccu->run_lock);
	/* CORE_IDLE/CORE_ERR deregistration writes the coordinator regs. */
	rk_mpp_hw_assert_powered(ccu);
	writel(hw->core_mask,
	       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	ret = rk_mpp_hw_stop_and_recover(hw);
	/*
	 * Reconnect every core whose reset worked, also one an unbind has taken
	 * offline: nothing else does, and a rebind would start it disconnected.
	 */
	if (!ret && !READ_ONCE(hw->admit.failed)) {
		writel(core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_ERR_BASE);
		writel(core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	}
	mutex_unlock(&ccu->run_lock);

	return ret;
}

/*
 * Wait until the core has written everything to memory: its ready status only says
 * that it is done with its task.  A timeout is counted and logged, but does not
 * fail the job.
 *
 * The caller holds run_lock and the job has not ended, so the core is powered.
 */
int rk_mpp_rkvdec2_wait_bus_idle(struct rk_mpp_hw *hw)
{
	u32 value;
	int ret;

	if (!rk_mpp_hw_powered(hw))
		return -EOPNOTSUPP;

	ret = readl_poll_timeout(hw->regs[0] + RK_MPP_RKVDEC_DEBUG_INT_BASE,
				 value, value & RK_MPP_RKVDEC_DEBUG_BUS_IDLE,
				 1, RK_MPP_CCU_STOP_TIMEOUT_US);
	if (ret) {
		atomic_inc(&hw->srv->counters.rkvdec_bus_not_idle_count);
		if (hw->dev)
			dev_warn_ratelimited(hw->dev,
					     "completing job with bus not idle after %uus\n",
					     RK_MPP_CCU_STOP_TIMEOUT_US);
	}

	return ret;
}

/*
 * What the coordinator needs in every register image: which session the frame
 * belongs to, and a timeout of its own instead of the core's.
 */
void rk_mpp_rkvdec2_prepare(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_session *session = job->session;
	u32 width;
	u32 height;
	u32 bitdepth;
	u32 timeout;
	u32 session_id;

	if (!rk_mpp_job_hw(job)->ccu_node)
		return;

	session_id = session->id & (RK_MPP_RKVDEC_FILM_IDX_MASK >>
				    RK_MPP_RKVDEC_FILM_IDX_SHIFT);
	if (image->reg_words > RK_MPP_RKVDEC_CORE_CTRL_WORD) {
		u32 val = image->regs[RK_MPP_RKVDEC_CORE_CTRL_WORD];

		val &= ~RK_MPP_RKVDEC_FILM_IDX_MASK;
		val |= (session_id << RK_MPP_RKVDEC_FILM_IDX_SHIFT) &
		       RK_MPP_RKVDEC_FILM_IDX_MASK;
		image->regs[RK_MPP_RKVDEC_CORE_CTRL_WORD] = val;
	}

	if (image->reg_words > RK_MPP_RKVDEC_EN_MODE_WORD)
		image->regs[RK_MPP_RKVDEC_EN_MODE_WORD] |=
			RK_MPP_RKVDEC_CCU_TIMEOUT_DISABLE;

	if (image->reg_words <= RK_MPP_RKVDEC_TIMEOUT_THRESHOLD_WORD)
		return;

	width = lower_32_bits(job->codec_info[RK_MPP_DEC_INFO_WIDTH]);
	height = lower_32_bits(job->codec_info[RK_MPP_DEC_INFO_HEIGHT]);
	bitdepth = lower_32_bits(job->codec_info[RK_MPP_DEC_INFO_BITDEPTH]);

	timeout = rk_mpp_rkvdec2_ccu_timeout_threshold(width, height, bitdepth);
	image->regs[RK_MPP_RKVDEC_TIMEOUT_THRESHOLD_WORD] = timeout;
}

VISIBLE_IF_KUNIT u32 rk_mpp_rkvdec2_decoded_length(u32 dec_get, u32 stream_addr)
{
	return (dec_get - stream_addr) << 10;
}

/*
 * Give back what a job borrowed from its coordinator: the coordinator's power,
 * the power of the sibling cores and the reference.
 */
void rk_mpp_rkvdec2_release(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;

	job->rkvdec2.ccu = NULL;
	if (job->rkvdec2.ccu_powered)
		rk_mpp_hw_power_off(ccu);
	job->rkvdec2.ccu_powered = false;
	rk_mpp_core_hold_release(job);
	rk_mpp_hw_put(ccu);
}

static int rk_mpp_rkvdec2_program_and_start(struct rk_mpp_hw *hw,
					    struct rk_mpp_job *job)
{
	u32 start_value = 0;
	int ret;

	rk_mpp_rkvdec2_configure_cache(hw);
	/*
	 * Match rkvdec2_soft_ccu_enqueue(): invalidate the shared IOTLB after
	 * cache setup and before the task-register writes, CORE_STA, and START.
	 */
	if (job->rkvdec2.ccu)
		rk_mpp_iommu_flush(hw);
	ret = rk_mpp_job_write_regs(job, RK_MPP_RKVDEC_START_BASE, &start_value);
	if (ret)
		return ret;

	return rk_mpp_rkvdec2_publish_and_start_core(hw, job, start_value);
}

/*
 * An armed core did not start: disconnect it from the coordinator and connect it
 * again, as rk_mpp_rkvdec2_stop() does around a reset.  The upper half of CORE_IDLE
 * says which bits of the lower half are written: the first write sets the bit of
 * the core, the second one clears it.
 *
 * If it stayed disconnected while a job of the sibling keeps the coordinator
 * powered, the next job would program and start a core without a clock.
 */
static void rk_mpp_rkvdec2_soft_ccu_disarm(struct rk_mpp_hw *hw,
					   struct rk_mpp_hw *ccu)
{
	void __iomem *core_idle = ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE;

	lockdep_assert_held(&ccu->run_lock);
	writel(hw->core_mask, core_idle);
	writel(hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK, core_idle);
}

/*
 * BSP contract (rkvdec2_soft_ccu_enqueue): arming the coordinator, setting up the
 * cache and the registers of the core, CORE_STA and START are one sequence.  In
 * work mode the coordinator gates the clocks of its cores, and if a job of the
 * sibling started or ended in between, it could gate this core again.  The next
 * write to the core would then stall the interconnect: the machine hangs silently.
 * The BSP does all of this in a single worker, here ccu->run_lock is held.
 */
static int rk_mpp_rkvdec2_soft_ccu_start(struct rk_mpp_hw *hw,
					 struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu;
	int ret;

	ret = rk_mpp_rkvdec2_acquire_soft_ccu(hw, job);
	if (ret)
		return ret;
	ccu = job->rkvdec2.ccu;

	guard(mutex)(&ccu->run_lock);
	ret = rk_mpp_rkvdec2_may_start(hw, job);
	if (ret)
		return ret;
	ret = rk_mpp_rkvdec2_soft_ccu_arm(hw, job);
	if (ret)
		return ret;
	ret = rk_mpp_rkvdec2_program_and_start(hw, job);
	if (ret)
		rk_mpp_rkvdec2_soft_ccu_disarm(hw, ccu);

	return ret;
}

static int rk_mpp_rkvdec2_start(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				struct rk_mpp_hw *group)
{
	int ret;

	ret = rk_mpp_hw_install_job(hw, job);
	if (ret)
		return ret;
	ret = rk_mpp_job_power_on(hw, job);
	if (ret)
		return ret;
	if (hw->ccu_node)
		return rk_mpp_rkvdec2_soft_ccu_start(hw, job);

	return rk_mpp_rkvdec2_program_and_start(hw, job);
}

int rk_mpp_rkvdec2_validate(struct rk_mpp_job *job)
{
	return rk_mpp_job_validate_regs(job, RK_MPP_RKVDEC_START_BASE);
}

irqreturn_t rk_mpp_rkvdec2_irq(struct rk_mpp_hw *hw)
{
	u32 status;

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_INT_STA_BASE);
	if (!(status & RK_MPP_RKVDEC_IRQ_RAW))
		return IRQ_NONE;
	atomic_inc(&hw->srv->counters.irq_count);

	writel(0, hw->regs[0] + RK_MPP_RKVDEC_INT_STA_BASE);
	hw->io.irq_status |= status;

	return IRQ_WAKE_THREAD;
}

static int rk_mpp_rkvdec2_collect(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				  u32 status, bool *stop)
{
	const struct rk_mpp_reg_region *results = &job->reg_result.regions[0];
	int ret = rk_mpp_job_read_regs(job, RK_MPP_RKVDEC_INT_STA_BASE, status);

	if (!ret && results->reg_words > RK_MPP_RKVDEC_RLC_WORD) {
		u32 end = readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_RLC_BASE);
		u32 start = job->reg_image.regs[RK_MPP_RKVDEC_RLC_WORD];

		results->regs[RK_MPP_RKVDEC_RLC_WORD] =
			rk_mpp_rkvdec2_decoded_length(end, start);
	}

	*stop = status & rk_mpp_rkvdec2_vdpu381_link_info.err_mask;
	if (!*stop)
		rk_mpp_rkvdec2_wait_bus_idle(hw);

	return ret;
}

/* How the device tree wants the cores of this coordinator to be scheduled. */
static u32 rk_mpp_rkvdec2_read_ccu_mode(struct rk_mpp_hw *hw)
{
	u32 mode;

	if (of_property_read_u32(rk_mpp_hw_ccu_node(hw), "rockchip,ccu-mode",
				 &mode))
		return RK_MPP_RKVDEC_CCU_MODE_DEFAULT;
	if (mode != RK_MPP_RKVDEC_CCU_MODE_SOFT &&
	    mode != RK_MPP_RKVDEC_CCU_MODE_HARD) {
		dev_warn(hw->dev, "invalid rkvdec ccu-mode %u; using soft mode\n",
			 mode);
		return RK_MPP_RKVDEC_CCU_MODE_DEFAULT;
	}

	return mode;
}

/* For a core and for a coordinator. */
static int rk_mpp_rkvdec2_init(struct rk_mpp_hw *hw)
{
	if (!rk_mpp_hw_ccu_node(hw))
		return 0;
	if (rk_mpp_rkvdec2_read_ccu_mode(hw) == RK_MPP_RKVDEC_CCU_MODE_HARD)
		return rk_mpp_rkvdec2_hard_ccu_init(hw);

	if (!rk_mpp_hw_is_coordinator(hw))
		hw->ccu_mode = "soft";

	return 0;
}

static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_backend_ops = {
	.init = rk_mpp_rkvdec2_init,
	.prepare = rk_mpp_rkvdec2_prepare,
	.validate = rk_mpp_rkvdec2_validate,
	.start = rk_mpp_rkvdec2_start,
	.stop = rk_mpp_rkvdec2_stop,
	.release = rk_mpp_rkvdec2_release,
	.irq = rk_mpp_rkvdec2_irq,
	.collect = rk_mpp_rkvdec2_collect,
};

static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_ccu_ops = {
	.init = rk_mpp_rkvdec2_init,
};
