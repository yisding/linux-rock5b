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
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_run.h"
#include "mpp_topology.h"

static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_backend_ops;

const struct rk_mpp_hw_match rk_mpp_rkvdec2_core = {
	.name = "rkvdec2",
	.alias = "rkvdec",
	.ccu_compatible = "rockchip,rkv-decoder-v2-ccu",
	.type = RK_MPP_DEVICE_RKVDEC,
	.requires_clocks = true,
	.requires_core_mask = true,
	.min_reg_size = RK_MPP_RKVDEC2_MIN_REG_SIZE,
	.reg_layout = &rk_mpp_rkvdec2_reg_layout,
	.expected_hw_id = RK_MPP_RKVDEC2_HW_ID,
	.ops = &rk_mpp_rkvdec2_backend_ops,
};

const struct rk_mpp_hw_match rk_mpp_rkvdec2_ccu = {
	.name = "rkvdec2-ccu",
	.type = RK_MPP_DEVICE_BUTT,
	.requires_clocks = true,
	.min_reg_size = RK_MPP_RKVDEC2_CCU_MIN_REG_SIZE,
};

static bool rk_mpp_rkvdec2_ccu_mode_valid(u32 mode)
{
	return mode == RK_MPP_RKVDEC_CCU_MODE_SOFT ||
	       mode == RK_MPP_RKVDEC_CCU_MODE_HARD;
}

VISIBLE_IF_KUNIT u32 rk_mpp_rkvdec2_normalize_ccu_mode(u32 mode)
{
	if (rk_mpp_rkvdec2_ccu_mode_valid(mode))
		return mode;

	return RK_MPP_RKVDEC_CCU_MODE_SOFT;
}

bool rk_mpp_rkvdec2_soft_ccu_enabled(const struct rk_mpp_hw *hw)
{
	return hw && hw->ccu_node &&
	       hw->rkvdec_ccu_mode == RK_MPP_RKVDEC_CCU_MODE_SOFT;
}

bool rk_mpp_rkvdec2_hard_ccu_enabled(const struct rk_mpp_hw *hw)
{
	return hw && hw->ccu_node &&
	       hw->rkvdec_ccu_mode == RK_MPP_RKVDEC_CCU_MODE_HARD;
}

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

u32 rk_mpp_cluster_power_lease_core_count(const struct rk_mpp_job *job)
{
	struct rk_mpp_cluster_power_lease *lease =
		READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease);

	return lease ? lease->power_lease_core_count : 0;
}

bool
rk_mpp_rkvdec2_job_has_live_leases(const struct rk_mpp_job *job)
{
	return rk_mpp_job_resources(job)->rkvdec_ccu_started ||
	       rk_mpp_job_resources(job)->rkvdec_ccu_listed ||
	       rk_mpp_job_resources(job)->rkvdec_ccu_powered ||
	       READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease);
}

struct rk_mpp_hw *
rk_mpp_cluster_power_lease_core(const struct rk_mpp_job *job, u32 index)
{
	struct rk_mpp_cluster_power_lease *lease =
		READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease);

	if (WARN_ON_ONCE(!lease || index >= lease->power_lease_core_count))
		return NULL;

	return lease->power_lease_cores[index];
}

int rk_mpp_rkvdec2_acquire_ccu_power(struct rk_mpp_job *job,
				     struct rk_mpp_hw *ccu,
				     bool *acquired_now)
{
	int ret;

	if (acquired_now)
		*acquired_now = false;
	if (rk_mpp_job_resources(job)->rkvdec_ccu_powered)
		return 0;

	ret = rk_mpp_hw_power_on(ccu);
	if (ret)
		return ret;
	rk_mpp_job_resources(job)->rkvdec_ccu_powered = true;
	if (acquired_now)
		*acquired_now = true;

	return 0;
}

void rk_mpp_rkvdec2_release_ccu_power(struct rk_mpp_job *job,
				      struct rk_mpp_hw *ccu)
{
	if (!rk_mpp_job_resources(job)->rkvdec_ccu_powered)
		return;
	if (ccu)
		rk_mpp_hw_power_off(ccu);
	rk_mpp_job_resources(job)->rkvdec_ccu_powered = false;
}

static void
rk_mpp_cluster_power_lease_put(struct rk_mpp_cluster_power_lease *lease)
{
	u32 i;

	if (!lease || !refcount_dec_and_test(&lease->power_lease_refs))
		return;

	for (i = 0; i < lease->power_lease_core_count; i++) {
		struct rk_mpp_hw *hw = lease->power_lease_cores[i];

		rk_mpp_hw_power_off(hw);
		rk_mpp_hw_put(hw);
	}
	kfree(lease);
}

void rk_mpp_cluster_power_lease_release(struct rk_mpp_job *job)
{
	struct rk_mpp_cluster_power_lease *lease;

	lease = xchg(&rk_mpp_job_resources(job)->rkvdec_ccu_power_lease, NULL);
	rk_mpp_cluster_power_lease_put(lease);
}

bool
rk_mpp_cluster_power_lease_move(struct rk_mpp_job *from,
				struct rk_mpp_job *to)
{
	struct rk_mpp_cluster_power_lease *lease;

	if (!from || !to || from == to)
		return false;
	lease = READ_ONCE(rk_mpp_job_resources(from)->rkvdec_ccu_power_lease);
	if (!lease || READ_ONCE(rk_mpp_job_resources(to)->rkvdec_ccu_power_lease))
		return false;

	if (WARN_ON_ONCE(!refcount_inc_not_zero(&lease->power_lease_refs)))
		return false;

	WRITE_ONCE(rk_mpp_job_resources(to)->rkvdec_ccu_power_lease, lease);
	WRITE_ONCE(rk_mpp_job_resources(from)->rkvdec_ccu_power_lease, NULL);
	refcount_dec(&lease->power_lease_refs);

	return true;
}

int rk_mpp_cluster_power_lease_acquire(struct rk_mpp_job *job,
				       u32 core_mask)
{
	struct rk_mpp_cluster_power_lease *lease;
	struct rk_mpp_hw *cores[RK_MPP_RKVDEC_MAX_CCU_CORES];
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *hw;
	u32 count = 0;
	u32 i;
	int ret;

	if (!srv || !ccu || !ccu->dev)
		return 0;
	if (READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease))
		return 0;

	cluster = READ_ONCE(ccu->cluster);
	if (!cluster || READ_ONCE(job->current_activation->selected_hw->cluster) != cluster)
		return -EXDEV;

	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (!rk_mpp_hw_usable(hw) ||
		    hw->ccu_node != ccu->dev->of_node ||
		    hw->iommu_domain != job->current_activation->selected_hw->iommu_domain ||
		    (hw->core_mask & core_mask) != hw->core_mask)
			continue;
		if (count >= ARRAY_SIZE(cores)) {
			ret = -EOPNOTSUPP;
			goto err_put_locked;
		}
		if (READ_ONCE(hw->cluster) != cluster) {
			ret = -EXDEV;
			goto err_put_locked;
		}
		rk_mpp_hw_get(hw);
		cores[count++] = hw;
	}
	mutex_unlock(&srv->hw_lock);
	if (!count)
		return 0;

	lease = kzalloc(struct_size(lease, power_lease_cores, count), GFP_KERNEL);
	if (!lease) {
		ret = -ENOMEM;
		goto err_put;
	}
	refcount_set(&lease->power_lease_refs, 1);
	lease->power_lease_cluster = cluster;

	/*
	 * Hold a chain-owned power reference for every work-mask core, including
	 * the submitter.  Its per-job reference is released at completion, while
	 * this refcounted lease follows the remaining HARD-CCU chain.
	 */
	for (i = 0; i < count; i++) {
		ret = rk_mpp_hw_power_on(cores[i]);
		if (ret)
			goto err_power_off;
		lease->power_lease_cores[i] = cores[i];
		lease->power_lease_core_count++;
	}
	WRITE_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_power_lease, lease);

	return 0;

err_power_off:
	i = lease->power_lease_core_count;
	while (i--) {
		rk_mpp_hw_power_off(lease->power_lease_cores[i]);
		rk_mpp_hw_put(lease->power_lease_cores[i]);
	}
	for (i = lease->power_lease_core_count; i < count; i++)
		rk_mpp_hw_put(cores[i]);
	kfree(lease);
	return ret;

err_put:
	while (count--)
		rk_mpp_hw_put(cores[count]);
	return ret;

err_put_locked:
	while (count--)
		rk_mpp_hw_put(cores[count]);
	mutex_unlock(&srv->hw_lock);
	return ret;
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

VISIBLE_IF_KUNIT int rk_mpp_cluster_arm_soft_ccu(struct rk_mpp_job *job)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster;
	void __iomem *ccu_regs;
	void __iomem *link;

	if (!hw || !ccu || !rk_mpp_rkvdec2_link_regs_ready(hw, link_info))
		return -EOPNOTSUPP;
	cluster = READ_ONCE(ccu->cluster);
	if (rk_mpp_cluster_validate_job(cluster, job))
		return -EXDEV;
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
 * BSP contract (rkvdec2_soft_ccu_enqueue): CORE_STA is the last CCU word
 * before the start doorbell, written back-to-back with it, and the whole
 * arm -> core cache/task-register setup -> CORE_STA -> START sequence is
 * one critical section. The BSP gets both from its single taskqueue
 * worker; the submit path's continuous ccu->run_lock hold is this
 * driver's substitute. The coordinator gates core clocks in CCU work
 * mode: leaving a core registered across a sibling transition lets the
 * CCU re-gate it, and any later write to the gated register file stalls
 * the interconnect (silent dual-core mpi_dec_mt START wedge, 2026-07-29;
 * mpi_dec_h265 first-submit wedge through the then-unlocked cache and
 * task-register window, 2026-07-30). The caller holds ccu->run_lock from
 * before rk_mpp_cluster_arm_soft_ccu() until this helper returns.
 */
static int
rk_mpp_cluster_publish_soft_ccu_job(struct rk_mpp_job *job, u64 generation,
				    u32 start_value)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->cluster);

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&ccu->run_lock);
	if (rk_mpp_cluster_validate_job(cluster, job))
		return -EXDEV;
	if (!rk_mpp_hw_usable(ccu) || !rk_mpp_hw_usable(hw) ||
	    READ_ONCE(job->canceled))
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
	/* CORE_STA hits the coordinator; START hits the core. */
	rk_mpp_hw_assert_powered(ccu);
	rk_mpp_hw_assert_powered(hw);
	writel_relaxed(hw->core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_STA_BASE);
	rk_mpp_hw_schedule_timeout(hw);
	if (rk_mpp_hw_publish_register_lease(hw, generation)) {
		rk_mpp_hw_cancel_timeout(hw);
		return -ENODEV;
	}
	/* Publish the register image and watchdog generation before START. */
	wmb();
	writel(start_value | RK_MPP_RKVDEC_START_EN,
	       hw->regs[0] + RK_MPP_RKVDEC_START_BASE);

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_publish_and_start_core(struct rk_mpp_job *job,
							   u64 generation,
							   u32 start_value)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;

	lockdep_assert_held(&hw->run_lock);
	if (rk_mpp_job_resources(job)->rkvdec_ccu)
		return rk_mpp_cluster_publish_soft_ccu_job(job, generation,
							   start_value);

	rk_mpp_hw_assert_powered(hw);
	rk_mpp_hw_schedule_timeout(hw);
	if (rk_mpp_hw_publish_register_lease(hw, generation)) {
		rk_mpp_hw_cancel_timeout(hw);
		return -ENODEV;
	}
	/* Publish the register image and watchdog generation before START. */
	wmb();
	writel(start_value | RK_MPP_RKVDEC_START_EN,
	       hw->regs[0] + RK_MPP_RKVDEC_START_BASE);

	return 0;
}

static int rk_mpp_rkvdec2_acquire_soft_ccu(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu;
	int ret;

	if (!rk_mpp_rkvdec2_soft_ccu_enabled(hw))
		return 0;

	if (!rk_mpp_job_resources(job)->rkvdec_ccu) {
		rk_mpp_job_resources(job)->rkvdec_ccu =
			rk_mpp_hw_get_ccu_for_core(job->session->srv, hw);
		if (!rk_mpp_job_resources(job)->rkvdec_ccu)
			return -ENODEV;
	}
	ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	ret = rk_mpp_rkvdec2_acquire_ccu_power(job, ccu, NULL);
	if (ret)
		return ret;
	if (!rk_mpp_hw_usable(ccu))
		return -ENODEV;

	/*
	 * BSP contract (rkvdec2_ccu_power_on/off): while the coordinator is
	 * in work mode, every core it may schedule stays powered; cores and
	 * coordinator power off together only when the queue idles. Without
	 * the group hold, a sibling left registered in CORE_WORK by the
	 * previous session autosuspends ~200 ms after that session closes —
	 * inside the next session's first-frame window — and the coordinator
	 * poke at the gated register file stalls the interconnect
	 * (mpi_dec_mt_h264 -> mpi_dec_h265 first-submit wedge, 2026-07-30;
	 * mpi_dec_h265 alone passes on a fresh boot). The refcounted cluster
	 * lease is attached to one listed job at a time
	 * and released with the final job's coordinator reference in the common
	 * CCU-release path.
	 */
	if (!rk_mpp_cluster_power_lease_core_count(job)) {
		u32 ccu_cores = 0;

		ret = rk_mpp_rkvdec2_ccu_core_mask(job->session->srv, ccu,
						   hw, &ccu_cores);
		if (ret)
			return ret;
		ret = rk_mpp_cluster_power_lease_acquire(job, ccu_cores);
		if (ret)
			return ret;
	}

	return 0;
}

int rk_mpp_rkvdec2_ccu_core_mask(struct rk_mpp_service *srv,
				 struct rk_mpp_hw *ccu,
				 struct rk_mpp_hw *core,
				 u32 *mask)
{
	struct rk_mpp_hw *hw;
	u32 core_mask = 0;
	int ret = 0;

	if (!srv || !ccu || !ccu->dev || !core || !mask)
		return -EINVAL;

	mutex_lock(&srv->hw_lock);
	if (!rk_mpp_rkvdec2_hard_ccu_dma_ready_locked(srv, core)) {
		ret = -EXDEV;
		goto unlock;
	}
	list_for_each_entry(hw, &srv->hw_list, link) {
		if (rk_mpp_hw_usable(hw) &&
		    hw->ccu_node == ccu->dev->of_node)
			core_mask |= hw->core_mask;
	}

unlock:
	mutex_unlock(&srv->hw_lock);
	if (ret)
		return ret;

	*mask = core_mask;
	return 0;
}

int
rk_mpp_rkvdec2_reset_soft_ccu_job(struct rk_mpp_job *job,
				  struct rk_mpp_cluster_recovery_result *result)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	u32 core_mask;
	int ret;

	if (!hw)
		return -EINVAL;
	if (!ccu)
		return rk_mpp_hw_stop_and_recover(hw, job, result);

	core_mask = hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK;
	mutex_lock(&ccu->run_lock);
	/* CORE_IDLE/CORE_ERR deregistration writes the coordinator regs. */
	rk_mpp_hw_assert_powered(ccu);
	writel(hw->core_mask,
	       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	ret = rk_mpp_hw_stop_and_recover(hw, job, result);
	/*
	 * Reconnect every core whose reset worked, also one an unbind has taken
	 * offline: nothing else does, and a rebind would start it disconnected.
	 */
	if (!ret && !READ_ONCE(hw->recovery_failed) &&
	    result->reset_effect != RK_MPP_RESET_TERMINALLY_ISOLATED) {
		writel(core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_ERR_BASE);
		writel(core_mask,
		       ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	}
	mutex_unlock(&ccu->run_lock);

	return ret;
}

/*
 * Ready status only proves the core finished consuming the task; its write
 * channel can still hold reconstruction data on the bus.  Poll the BUS_IDLE
 * flag before a completion is acted on, so completing a job also proves its
 * writeback drained -- the same proof the recovery path demands before it
 * reuses a core.  A timeout is counted and reported but does not fail the
 * job: the data race it indicates is already the caller's status quo.
 *
 * Callers hold the core's run_lock with the completing job still accounted
 * as in flight, so the register window is provably powered.
 */
int rk_mpp_rkvdec2_wait_bus_idle(struct rk_mpp_hw *hw, bool *checked)
{
	u32 value;
	int ret;

	if (checked)
		*checked = false;
	if (atomic_read(&hw->power_count) <= 0)
		return -EOPNOTSUPP;
	if (checked)
		*checked = true;

	ret = readl_poll_timeout(hw->regs[0] + RK_MPP_RKVDEC_DEBUG_INT_BASE,
				 value, value & RK_MPP_RKVDEC_DEBUG_BUS_IDLE,
				 1, RK_MPP_CCU_STOP_TIMEOUT_US);
	if (ret) {
		atomic_inc(&hw->srv->rkvdec_bus_not_idle_count);
		if (hw->dev)
			dev_warn_ratelimited(hw->dev,
					     "completing job with bus not idle after %uus\n",
					     RK_MPP_CCU_STOP_TIMEOUT_US);
	}

	return ret;
}

void rk_mpp_rkvdec2_read_perf_sel(struct rk_mpp_job *job,
				  const struct rk_mpp_request *req)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	u32 *values = job->reg_result.rkvdec_perf_sel;
	u32 start = (req->offset - RK_MPP_RKVDEC_PERF_SEL_OFFSET) / sizeof(u32);
	u32 end = start + req->size / sizeof(u32);
	u32 i;

	for (i = start; i < end; i += 3) {
		u32 sel0 = i;
		u32 sel1 = i + 1 < end ? i + 1 : 0;
		u32 sel2 = i + 2 < end ? i + 2 : 0;
		u32 val = RK_MPP_RKVDEC_SET_PERF_SEL(sel0, sel1, sel2);

		writel_relaxed(val, hw->regs[0] + RK_MPP_RKVDEC_PERF_SEL_BASE);
		values[sel0] =
			readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_SEL_VAL0_BASE);
		if (sel1)
			values[sel1] =
				readl_relaxed(hw->regs[0] +
					      RK_MPP_RKVDEC_SEL_VAL1_BASE);
		if (sel2)
			values[sel2] =
				readl_relaxed(hw->regs[0] +
					      RK_MPP_RKVDEC_SEL_VAL2_BASE);
	}
}

void rk_mpp_rkvdec2_prepare_ccu_regs(struct rk_mpp_job *job)
{
	struct rk_mpp_reg_image *image = &job->reg_image;
	struct rk_mpp_session *session = job->session;
	u32 width;
	u32 height;
	u32 bitdepth;
	u32 timeout;
	u32 session_id;

	if (job->client_type != RK_MPP_DEVICE_RKVDEC || !job->current_activation->selected_hw ||
	    !job->current_activation->selected_hw->ccu_node)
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

static int rk_mpp_rkvdec2_submit(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_hw *soft_ccu = NULL;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED;
	u32 start_value = 0;
	bool cleared;
	bool finished;
	bool hard_ccu;
	bool quarantined;
	u64 generation;
	int ret;

	if (!hw)
		return READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;

	hard_ccu = rk_mpp_rkvdec2_hard_ccu_enabled(hw);

	if (image->reg_words > RK_MPP_RKVDEC_RLC_WORD)
		rk_mpp_job_resources(job)->rkvdec_stream_addr =
			image->regs[RK_MPP_RKVDEC_RLC_WORD];

	if (hard_ccu) {
		ccu = rk_mpp_hw_get_ccu_for_core(job->session->srv, hw);
		if (!ccu) {
			ret = -ENODEV;
			goto out_put_hw;
		}
		mutex_lock(&ccu->ccu_recovery_lock);
	}

	mutex_lock(&hw->run_lock);
	if (READ_ONCE(job->current_activation->selected_hw) != hw ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock;
	}
	if (hard_ccu) {
		/*
		 * Keep one coordinator reference in the job and one in this
		 * submit transaction. Publish the active activation only after its
		 * coordinator association exists, so abort/fault recovery can
		 * never observe a hard job without the serialization target.
		 */
		rk_mpp_hw_get(ccu);
		rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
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

	if (hard_ccu) {
		if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
			ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
			goto err_power_off;
		}
		ret = rk_mpp_rkvdec2_stage_link_table(job);
		if (ret)
			goto err_power_off;
		ret = rk_mpp_cluster_start_ccu_job(job);
		if (ret)
			goto err_power_off;
		mutex_unlock(&hw->run_lock);
		mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		rk_mpp_hw_put(hw);
		return 0;
	}

	ret = rk_mpp_rkvdec2_acquire_soft_ccu(job);
	if (ret)
		goto err_power_off;
	soft_ccu = rk_mpp_job_resources(job)->rkvdec_ccu;

	/*
	 * BSP contract (rkvdec2_soft_ccu_enqueue): coordinator arming, core
	 * cache and task-register setup, CORE_STA, and the START doorbell
	 * form one serialized sequence — the BSP's single taskqueue worker
	 * guarantees no sibling completion or teardown re-gates an armed
	 * core mid-setup. Holding ccu->run_lock across the whole sequence
	 * is this driver's equivalent. The 2026-07-29 fix serialized only
	 * the arm and the CORE_STA/START pair; the core-side MMIO between
	 * them ran unlocked, and a sibling transition in that window
	 * re-gated the armed core and stalled the interconnect on the next
	 * write (silent mpi_dec_h265 first-submit wedge, 2026-07-30).
	 */
	if (soft_ccu) {
		mutex_lock(&soft_ccu->run_lock);
		if (!rk_mpp_hw_usable(soft_ccu) || !rk_mpp_hw_usable(hw) ||
		    READ_ONCE(job->canceled)) {
			ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
			goto err_unlock_soft_ccu;
		}
		/*
		 * BSP order: register the core with the coordinator (work
		 * mode, WORK_EN, CORE_WORK) before any core-side setup, so
		 * cache and task-register writes land on a core the CCU
		 * already tracks as work-pending.
		 */
		ret = rk_mpp_cluster_arm_soft_ccu(job);
		if (ret)
			goto err_unlock_soft_ccu;
	} else if (!rk_mpp_hw_usable(hw) || READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}
	rk_mpp_rkvdec2_configure_cache(hw);
	/*
	 * Match rkvdec2_soft_ccu_enqueue(): invalidate the shared IOTLB after
	 * cache setup and before the task-register writes, CORE_STA, and START.
	 */
	if (soft_ccu && hw->iommu_domain && hw->iommu_domain->ops)
		iommu_flush_iotlb_all(hw->iommu_domain);
	ret = rk_mpp_job_write_regs(job, image, RK_MPP_RKVDEC_START_BASE,
				    &start_value);
	if (ret)
		goto err_deregister_soft_ccu;

	ret = rk_mpp_rkvdec2_publish_and_start_core(job, generation, start_value);
	if (ret)
		goto err_deregister_soft_ccu;
	if (soft_ccu)
		mutex_unlock(&soft_ccu->run_lock);
	rk_mpp_count_started_core(job);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return 0;

err_deregister_soft_ccu:
	/*
	 * Deregister the armed-but-unstarted core so the coordinator
	 * returns to BSP-provable idle state (the soft-path error unwind
	 * deferred from the 2026-07-29 review).
	 *
	 * CORE_IDLE is a hiword-masked pair: writing core_mask sets the bit,
	 * which force-idles the core and disconnects it from the coordinator,
	 * and writing only the write-enable half clears it again to reconnect.
	 * Both halves are required here, exactly as the reset path brackets a
	 * core it stops.  Leaving the core disconnected in a coordinator that
	 * a sibling job keeps powered would make the next job on this core
	 * program and start a clock-gated register file -- a silent AXI stall
	 * or, at best, a watchdog timeout per frame until something resets it.
	 */
	if (soft_ccu) {
		writel(hw->core_mask,
		       soft_ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
		writel(hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK,
		       soft_ccu->regs[0] + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	}
err_unlock_soft_ccu:
	if (soft_ccu)
		mutex_unlock(&soft_ccu->run_lock);
err_power_off:
	rk_mpp_hw_power_off(hw);
err_clear_active:
	cleared = rk_mpp_hw_clear_active_job(hw, job,
					     RK_MPP_TRANSITION_START_FAILURE, &claim);
	if (WARN_ON_ONCE(!cleared)) {
		rk_mpp_hw_handle_reset_failure(hw, -EUCLEAN);
		ret = 0;
		goto err_retain_active;
	}
	finished = rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							      observation, 0, false, 0);
	if (WARN_ON_ONCE(!finished)) {
		quarantined = rk_mpp_activation_claim_quarantine(hw, ccu, &claim,
								 -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		ret = 0;
		goto err_retain_active;
	}
	rk_mpp_rkvdec2_release_link_table(job);
	WARN_ON_ONCE(!rk_mpp_activation_claim_put(&claim));
	goto err_retain_active;
err_unlock:
	/*
	 * Resolve descriptor/CCU ownership before the active activation becomes
	 * externally absent. The scheduler worker that called this submit is
	 * the job's only completer, and its completion drain then finds
	 * nothing left to tear down.
	 */
	rk_mpp_rkvdec2_release_link_table(job);
err_retain_active:
	mutex_unlock(&hw->run_lock);
	if (ccu)
		mutex_unlock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_put(ccu);
	rk_mpp_hw_put(hw);
	return ret;
out_put_hw:
	rk_mpp_hw_put(hw);
	return ret;
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_validate(
	struct rk_mpp_job *job, const struct rk_mpp_reg_image *image)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	int ret;

	ret = rk_mpp_job_validate_readbacks(job, image, hw);
	if (ret)
		return ret;

	return rk_mpp_job_validate_write_regs(job, image,
					      RK_MPP_RKVDEC_START_BASE);
}

static irqreturn_t
rk_mpp_rkvdec2_irq(struct rk_mpp_hw *hw,
		   const struct rk_mpp_irq_register_lease *lease)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	u32 status;

	if (rk_mpp_rkvdec2_hard_ccu_enabled(hw) &&
	    rk_mpp_rkvdec2_link_regs_ready(hw, link_info)) {
		void __iomem *link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
		u32 irq_val = readl_relaxed(link + link_info->irq_base);
		u32 core_status = readl_relaxed(hw->regs[0] +
						RK_MPP_RKVDEC_INT_STA_BASE);

		if (rk_mpp_rkvdec2_link_irq_decode(irq_val, core_status,
						   &status)) {
			atomic_inc(&hw->srv->irq_count);
			writel(rk_mpp_rkvdec2_link_irq_ack(irq_val),
			       link + link_info->irq_base);
			rk_mpp_hw_record_irq_status(hw, lease, status);

			return IRQ_WAKE_THREAD;
		}
	}

	status = readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_INT_STA_BASE);
	if (!(status & RK_MPP_RKVDEC_IRQ_RAW))
		return IRQ_NONE;
	atomic_inc(&hw->srv->irq_count);

	writel(0, hw->regs[0] + RK_MPP_RKVDEC_INT_STA_BASE);
	rk_mpp_hw_record_irq_status(hw, lease, status);

	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_mpp_rkvdec2_thread(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_cluster_recovery_result recovery;
	enum rk_mpp_activation_terminal_observation observation =
		RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED;
	bool bus_idle_checked = false;
	bool fault_pending = false;
	bool finished;
	bool quarantined;
	u32 irq_status = 0;
	int bus_idle_status;
	int reset_ret;
	int ret;

	if (rk_mpp_rkvdec2_hard_ccu_enabled(hw))
		return rk_mpp_rkvdec2_hard_ccu_thread(hw);

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_irq_job(hw, &irq_status, &fault_pending, &claim);
	if (!job) {
		if (fault_pending) {
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		atomic_inc(&hw->srv->spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ENOENT, irq_status, 0);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, 0, irq_status, 0);
	rk_mpp_hw_cancel_timeout(hw);
	ret = rk_mpp_job_read_regs(job);
	if (!ret)
		ret = rk_mpp_job_store_result_word(job,
						   RK_MPP_RKVDEC_INT_STA_BASE,
						   irq_status);
	if (!ret &&
	    job->reg_result.regions[0].reg_words > RK_MPP_RKVDEC_RLC_WORD) {
		u32 dec_get = readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_RLC_BASE);
		u32 stream_addr = rk_mpp_job_resources(job)->rkvdec_stream_addr;
		u32 dec_length;

		dec_length = rk_mpp_rkvdec2_decoded_length(dec_get, stream_addr);
		job->reg_result.regions[0].regs[RK_MPP_RKVDEC_RLC_WORD] = dec_length;
	}

	if (irq_status & link_info->err_mask) {
		reset_ret = rk_mpp_rkvdec2_reset_soft_ccu_job(job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							reset_ret, reset_ret,
							&recovery, 0,
							NULL);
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
			mutex_unlock(&hw->run_lock);
			return IRQ_HANDLED;
		}
		if (!ret)
			ret = reset_ret;
	}
	bus_idle_status =
		rk_mpp_rkvdec2_wait_bus_idle(hw, &bus_idle_checked);
	finished = !!(irq_status & link_info->err_mask) ||
		rk_mpp_activation_finish_observed_terminal(hw, NULL, &claim,
							   observation, irq_status,
								   bus_idle_checked,
								   bus_idle_status);
	if (WARN_ON_ONCE(!finished)) {
		quarantined =
			rk_mpp_activation_claim_quarantine(hw, NULL, &claim,
							   -EUCLEAN, 0, NULL, 0, NULL);
		WARN_ON_ONCE(!quarantined);
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
	mutex_unlock(&hw->run_lock);

	return IRQ_HANDLED;
}

static const struct rk_mpp_backend_ops rk_mpp_rkvdec2_backend_ops = {
	.validate = rk_mpp_rkvdec2_validate,
	.submit = rk_mpp_rkvdec2_submit,
	.irq = rk_mpp_rkvdec2_irq,
	.thread = rk_mpp_rkvdec2_thread,
};

void rk_mpp_hw_read_rkvdec_ccu_mode(struct rk_mpp_hw *hw)
{
	struct device *dev = hw->dev;
	u32 mode = RK_MPP_RKVDEC_CCU_MODE_SOFT;
	u32 requested;

	if (hw->match->type != RK_MPP_DEVICE_RKVDEC || !hw->ccu_node)
		return;

	requested = mode;
	if (of_property_read_u32(hw->ccu_node, "rockchip,ccu-mode", &requested))
		requested = mode;

	mode = rk_mpp_rkvdec2_normalize_ccu_mode(requested);
	if (mode != requested)
		dev_warn(dev, "invalid rkvdec ccu-mode %u; using soft mode\n",
			 requested);
	hw->rkvdec_ccu_mode = mode;
}
