// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hard-CCU decoding: a chain of descriptors that the coordinator hands to its
 * cores. Off unless the device tree asks for it.
 *
 * Locking: the chain_lock of the coordinator, taken before any run_lock, covers
 * starting and stopping the chain.
 * Does not: affect soft-CCU decoding.  The rest of the driver knows only
 * rk_mpp_rkvdec2_hard_ccu_init() and the two tables that this sets.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_import.h"
#include "mpp_iommu.h"
#include "mpp_irq.h"
#include "mpp_job.h"
#include "mpp_power.h"
#include "mpp_regio.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_session.h"
#include "mpp_topology.h"

/*
 * The coordinator may hand a descriptor to any of its cores, so all of them must
 * see the same addresses.
 */
static bool rk_mpp_rkvdec2_hard_ccu_can_serve(struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;

	lockdep_assert_held(&core->srv->hw_lock);
	if (rk_mpp_hw_is_coordinator(core))
		return true;
	list_for_each_entry(hw, &core->srv->hw_list, admit.link) {
		if (!rk_mpp_hw_usable(hw) || hw == core ||
		    hw->ccu_node != core->ccu_node)
			continue;
		if (hw->group_ops != core->group_ops ||
		    hw->iommu.domain != core->iommu.domain)
			return false;
	}

	return true;
}

/* Is the block of the coordinator @ccu as large as the registers used here? */
static bool rk_mpp_rkvdec2_ccu_regs_ready(struct rk_mpp_hw *ccu)
{
	static const u32 regs[] = {
		RK_MPP_RKVDEC_CCU_CTRL_BASE, RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE,
		RK_MPP_RKVDEC_CCU_LINK_MODE_BASE, RK_MPP_RKVDEC_CCU_CFG_DONE_BASE,
		RK_MPP_RKVDEC_CCU_WORK_BASE, RK_MPP_RKVDEC_CCU_CORE_WORK_BASE,
		RK_MPP_RKVDEC_CCU_CORE_STA_BASE, RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE,
	};
	u32 i;

	for (i = 0; i < ARRAY_SIZE(regs); i++) {
		if (!rk_mpp_hw_reg_range_valid(ccu, 0, regs[i], sizeof(u32)))
			return false;
	}

	return true;
}

/* The coordinator picks the core, so any of them may interrupt from now on. */
static int rk_mpp_hard_ccu_open_windows(struct rk_mpp_job *job)
{
	const struct rk_mpp_core_hold *hold = &job->rkvdec2.hold;
	u32 i;
	int ret;

	if (!hold->count)
		return -ENODEV;

	for (i = 0; i < hold->count; i++) {
		ret = rk_mpp_hw_open_window(hold->cores[i], 0);
		if (ret)
			goto err_close;
	}

	return 0;

err_close:
	while (i--)
		rk_mpp_hw_close_window(hold->cores[i]);

	return ret;
}

static void rk_mpp_rkvdec2_fix_core_rcb_regs(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	void __iomem *link;
	dma_addr_t rcb_iova;
	u32 rcb_offset = 0;
	u32 irq_val;
	u32 i;

	if (!hw || !hw->rcb.size || !hw->rcb.count ||
	    !rk_mpp_rkvdec2_link_regs_ready(hw, info))
		return;

	link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
	irq_val = readl_relaxed(link + info->irq_base);
	if (irq_val & RK_MPP_RKVDEC_LINK_FIX_RCB)
		return;

	for (i = 0; i < hw->rcb.count; i++) {
		const struct rk_mpp_rcb_desc *desc = &hw->rcb.descs[i];
		u32 reg_offset;
		u32 next_offset;

		if (check_add_overflow(rcb_offset, desc->size, &next_offset) ||
		    next_offset > hw->rcb.size)
			return;
		if (check_mul_overflow(desc->index, (u32)sizeof(u32),
				       &reg_offset) ||
		    !rk_mpp_hw_reg_range_valid(hw, 0, reg_offset,
					       sizeof(u32)))
			return;
		if (check_add_overflow(hw->rcb.iova,
				       (dma_addr_t)rcb_offset, &rcb_iova))
			return;

		writel_relaxed(lower_32_bits(rcb_iova),
			       hw->regs[0] + reg_offset);
		rcb_offset = next_offset;
	}

	irq_val = readl_relaxed(link + info->irq_base);
	irq_val |= RK_MPP_RKVDEC_LINK_FIX_RCB;
	writel_relaxed(irq_val, link + info->irq_base);
}

VISIBLE_IF_KUNIT void rk_mpp_rkvdec2_prepare_core_for_ccu(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	void __iomem *link;
	u32 irq_val;

	if (!rk_mpp_rkvdec2_link_regs_ready(hw, info))
		return;

	rk_mpp_rkvdec2_fix_core_rcb_regs(hw);

	link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
	irq_val = readl_relaxed(link + info->irq_base);
	irq_val |= RK_MPP_RKVDEC_LINK_CCU_WORK_MODE;
	writel_relaxed(irq_val, link + info->irq_base);
}

static dma_addr_t rk_mpp_rkvdec2_next_unused_link_iova(struct rk_mpp_hw *hw)
{
	struct rk_mpp_hard_ccu_hw *hard = hw->hard;
	unsigned long index;

	if (!hard->node_count)
		return 0;

	index = find_first_zero_bit(hard->nodes_used, hard->node_count);
	if (index >= hard->node_count)
		return 0;

	return hard->nodes_iova + index * hard->node_size;
}

static void rk_mpp_hard_ccu_relink_locked(struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;

	lockdep_assert_held(&ccu->hard->lock);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec2.hard.node) {
		struct rk_mpp_job *next;
		struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
		dma_addr_t next_iova;
		u32 *table = job->rkvdec2.hard.desc;

		if (!table)
			continue;

		if (list_is_last(&job->rkvdec2.hard.node, &ccu->hard->jobs)) {
			next_iova = rk_mpp_rkvdec2_next_unused_link_iova(hw);
		} else {
			next = list_next_entry(job, rkvdec2.hard.node);
			next_iova = next->rkvdec2.hard.desc_iova;
		}

		table[info->next_word] = lower_32_bits(next_iova);
	}
}

static bool rk_mpp_hard_ccu_has_jobs(struct rk_mpp_hw *ccu)
{
	guard(spinlock_irqsave)(&ccu->hard->lock);

	return !list_empty(&ccu->hard->jobs);
}

/* How the hardware says that @job ended.  0: it did not get there yet. */
VISIBLE_IF_KUNIT u32 rk_mpp_hard_ccu_frame_status(const struct rk_mpp_job *job)
{
	const u32 *table = job->rkvdec2.hard.desc;
	u32 status;

	if (!table)
		return 0;

	status = READ_ONCE(table[rk_mpp_rkvdec2_vdpu381_link_info.irq_status_word]);
	/* The rest of the results are there as well. */
	if (status)
		dma_rmb();

	return status;
}

/* Leave out what is done, so that the chain can be started again. */
VISIBLE_IF_KUNIT void
rk_mpp_hard_ccu_relink_unfinished(struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	struct rk_mpp_job *prev = NULL;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec2.hard.node) {
		u32 *table = job->rkvdec2.hard.desc;

		if (!table || rk_mpp_hard_ccu_frame_status(job))
			continue;

		if (prev) {
			u32 *prev_table = prev->rkvdec2.hard.desc;

			prev_table[info->next_word] =
				lower_32_bits(job->rkvdec2.hard.desc_iova);
		}
		prev = job;
	}

	if (prev) {
		u32 *table = prev->rkvdec2.hard.desc;
		struct rk_mpp_hw *hw = rk_mpp_job_hw(prev);
		dma_addr_t next_iova = hw ?
			rk_mpp_rkvdec2_next_unused_link_iova(hw) : 0;

		table[info->next_word] = lower_32_bits(next_iova);
	}
}

/*
 * Take a reference on every job of the chain, or on those that are not done.
 * Each has a core of its own, so @jobs has room for all.  Return: how many
 */
VISIBLE_IF_KUNIT u32
rk_mpp_hard_ccu_get_jobs(struct rk_mpp_hw *ccu, bool unfinished_only,
			 struct rk_mpp_job *jobs[RK_MPP_RKVDEC_MAX_CCU_CORES])
{
	struct rk_mpp_job *job;
	u32 count = 0;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec2.hard.node) {
		if (unfinished_only && rk_mpp_hard_ccu_frame_status(job))
			continue;
		if (WARN_ON_ONCE(count == RK_MPP_RKVDEC_MAX_CCU_CORES))
			break;
		rk_mpp_job_get(job);
		jobs[count++] = job;
	}

	return count;
}

VISIBLE_IF_KUNIT void rk_mpp_hard_ccu_add_job(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;

	if (job->rkvdec2.hard.listed)
		return;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	list_add_tail(&job->rkvdec2.hard.node, &ccu->hard->jobs);
	job->rkvdec2.hard.listed = true;
	rk_mpp_hard_ccu_relink_locked(ccu);
}

/* Return: nothing is left in the chain, or @job was not in it */
VISIBLE_IF_KUNIT bool rk_mpp_hard_ccu_remove_job(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;

	if (!job->rkvdec2.hard.listed)
		return true;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	list_del_init(&job->rkvdec2.hard.node);
	job->rkvdec2.hard.listed = false;
	if (list_empty(&ccu->hard->jobs))
		return true;
	rk_mpp_hard_ccu_relink_locked(ccu);

	return false;
}

/* @from has left the chain.  The next job in it keeps the cores powered now. */
static void rk_mpp_hard_ccu_pass_on_hold(struct rk_mpp_job *from,
					 struct rk_mpp_hw *ccu)
{
	struct rk_mpp_job *to;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	to = list_first_entry_or_null(&ccu->hard->jobs, struct rk_mpp_job,
				      rkvdec2.hard.node);
	if (!to || to->rkvdec2.hold.count)
		return;
	to->rkvdec2.hold = from->rkvdec2.hold;
	from->rkvdec2.hold.count = 0;
}

/* The first job whose descriptor says that it is done; the caller puts it. */
VISIBLE_IF_KUNIT struct rk_mpp_job *
rk_mpp_hard_ccu_first_done(struct rk_mpp_hw *ccu)
{
	struct rk_mpp_job *job;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec2.hard.node) {
		if (rk_mpp_hard_ccu_frame_status(job)) {
			rk_mpp_job_get(job);
			return job;
		}
	}

	return NULL;
}

VISIBLE_IF_KUNIT u32 rk_mpp_rkvdec2_ccu_link_mode(struct rk_mpp_job *job, bool add_mode)
{
	u32 link_mode = job->rkvdec2.hard.link_mode;

	if (add_mode)
		link_mode |= RK_MPP_RKVDEC_CCU_ADD_MODE;

	return link_mode;
}

/*
 * Take a job off the chain.  The last one stops the coordinator; otherwise the
 * next job inherits the hold on the sibling cores' power.
 */
static void rk_mpp_rkvdec2_leave_chain(struct rk_mpp_job *job,
				       struct rk_mpp_hw *ccu)
{
	if (!job->rkvdec2.hard.started) {
		rk_mpp_hard_ccu_remove_job(job);
		return;
	}

	guard(mutex)(&ccu->run_lock);
	if (!rk_mpp_hard_ccu_remove_job(job)) {
		rk_mpp_hard_ccu_pass_on_hold(job, ccu);
		return;
	}
	/*
	 * A terminally isolated coordinator has already had its clocks and
	 * runtime-PM references drained, so its register window is no longer
	 * accessible -- and it is already stopped, which is exactly what this
	 * write would assert.  Mirror the guard rk_mpp_rkvdec2_force_stop_ccu()
	 * applies before its own MMIO.  The power check is defence in depth: every
	 * job that sets rkvdec2.hard.started holds a coordinator power reference
	 * until after this point.
	 */
	if (!READ_ONCE(ccu->power.terminally_stopped) &&
	    !READ_ONCE(ccu->power.terminally_drained) &&
	    rk_mpp_hw_powered(ccu) &&
	    rk_mpp_rkvdec2_ccu_regs_ready(ccu))
		writel_relaxed(0, ccu->regs[0] + RK_MPP_RKVDEC_CCU_WORK_BASE);
}

VISIBLE_IF_KUNIT void rk_mpp_rkvdec2_hard_ccu_release(struct rk_mpp_job *job)
{
	struct rk_mpp_hard_ccu_job *hard = &job->rkvdec2.hard;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	unsigned long flags;

	if (job->rkvdec2.ccu)
		rk_mpp_rkvdec2_leave_chain(job, job->rkvdec2.ccu);
	rk_mpp_rkvdec2_release(job);

	/*
	 * Only return the node to the pool.  The coordinator running list
	 * owns every DMA chain rewrite: a per-core rewrite here would race
	 * rk_mpp_hard_ccu_relink_locked() on the same next-table
	 * words and could point a running cross-core chain at an unused
	 * node, silently dropping the queued jobs behind it.
	 */
	if (hard->has_desc && hw) {
		WRITE_ONCE(hw->hard->running_desc, 0);
		spin_lock_irqsave(&hw->hard->lock, flags);
		if (hard->desc_index < hw->hard->node_count)
			clear_bit(hard->desc_index, hw->hard->nodes_used);
		spin_unlock_irqrestore(&hw->hard->lock, flags);
	}

	hard->desc = NULL;
	hard->desc_iova = 0;
	hard->desc_index = 0;
	hard->has_desc = false;
	hard->listed = false;
	hard->core_work = 0;
	hard->cfg_addr = 0;
	hard->link_mode = 0;
	hard->ctrl = 0;
	hard->work = 0;
	hard->cfg_done = 0;
	hard->desc_valid = false;
	hard->started = false;
}

static int rk_mpp_rkvdec2_reserve_link_table(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	struct rk_mpp_hard_ccu_hw *pool = hw->hard;
	struct rk_mpp_hard_ccu_job *hard = &job->rkvdec2.hard;
	unsigned long flags;
	unsigned long index;

	if (!pool->node_count)
		return -EOPNOTSUPP;
	if (hard->has_desc)
		return 0;
	if (hw->group_ops && !job->rkvdec2.ccu) {
		job->rkvdec2.ccu =
			rk_mpp_hw_get_ccu_for_core(job->session->srv, hw);
		if (!job->rkvdec2.ccu)
			return -ENODEV;
	}

	spin_lock_irqsave(&pool->lock, flags);
	index = find_first_zero_bit(pool->nodes_used, pool->node_count);
	if (index < pool->node_count &&
	    find_next_zero_bit(pool->nodes_used, pool->node_count,
			       index + 1) < pool->node_count)
		set_bit(index, pool->nodes_used);
	else
		index = pool->node_count;
	spin_unlock_irqrestore(&pool->lock, flags);

	if (index >= pool->node_count)
		return -ENOSPC;

	hard->desc_index = index;
	hard->desc = (u8 *)pool->nodes + index * pool->node_size;
	hard->desc_iova = pool->nodes_iova + index * pool->node_size;
	hard->has_desc = true;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_fill_ccu_descriptor(struct rk_mpp_job *job,
							u32 core_work)
{
	struct rk_mpp_hard_ccu_job *hard = &job->rkvdec2.hard;

	if (!hard->has_desc || !job->rkvdec2.ccu)
		return -EINVAL;
	if (!core_work)
		return -EINVAL;

	hard->core_work = core_work;
	hard->cfg_addr = lower_32_bits(hard->desc_iova);
	hard->link_mode = RK_MPP_RKVDEC_LINK_ADD_CFG_NUM;
	hard->ctrl = RK_MPP_RKVDEC_CCU_AUTOGATE;
	hard->work = RK_MPP_RKVDEC_CCU_WORK_EN;
	hard->cfg_done = RK_MPP_RKVDEC_CCU_CFG_DONE;
	hard->desc_valid = true;

	return 0;
}

VISIBLE_IF_KUNIT void
rk_mpp_rkvdec2_write_ccu_doorbell(struct rk_mpp_job *job,
				  void __iomem *regs)
{
	/* Fault routing must see the software owner before hardware can fault. */
	WRITE_ONCE(job->rkvdec2.hard.started, true);
	WRITE_ONCE(rk_mpp_job_hw(job)->hard->running_desc,
		   lower_32_bits(job->rkvdec2.hard.desc_iova));
	/* Ensure descriptor and ownership writes land before CFG_DONE starts it. */
	wmb();
	writel(job->rkvdec2.hard.cfg_done,
	       regs + RK_MPP_RKVDEC_CCU_CFG_DONE_BASE);
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_prepare_ccu_descriptor(struct rk_mpp_job *job)
{
	u32 core_work;
	int ret;

	if (!job->rkvdec2.ccu)
		return 0;
	if (!rk_mpp_rkvdec2_ccu_regs_ready(job->rkvdec2.ccu))
		return -EOPNOTSUPP;

	ret = rk_mpp_rkvdec2_ccu_core_mask(job->session->srv, job->rkvdec2.ccu,
					   rk_mpp_job_hw(job), &core_work);
	if (ret)
		return ret;
	if (!core_work)
		core_work = rk_mpp_job_hw(job) ?
			rk_mpp_job_hw(job)->core_mask : 0;
	if (!core_work)
		return -ENODEV;

	return rk_mpp_rkvdec2_fill_ccu_descriptor(job, core_work);
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_stage_link_table(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	dma_addr_t next_iova;
	unsigned long flags;
	int ret;

	ret = rk_mpp_rkvdec2_reserve_link_table(job);
	if (ret == -EOPNOTSUPP)
		return ret;
	if (ret) {
		dev_dbg(hw->dev, "failed to reserve rkvdec link table: %d\n", ret);
		return ret;
	}

	/*
	 * Prelink the staged table to an unused node so it never names an
	 * active sibling table.  This value is advisory: the coordinator
	 * relink rewrites it when the job enters the running chain, and
	 * reservation always keeps one spare node, so it cannot be zero.
	 */
	spin_lock_irqsave(&hw->hard->lock, flags);
	next_iova = rk_mpp_rkvdec2_next_unused_link_iova(hw);
	spin_unlock_irqrestore(&hw->hard->lock, flags);
	ret = rk_mpp_rkvdec2_fill_link_table(&job->reg_image,
					     &rk_mpp_rkvdec2_vdpu381_link_info,
					     job->rkvdec2.hard.desc,
					     job->rkvdec2.hard.desc_iova,
					     next_iova);
	if (ret) {
		dev_dbg(hw->dev, "failed to stage rkvdec link table: %d\n", ret);
		return ret;
	}

	ret = rk_mpp_rkvdec2_prepare_ccu_descriptor(job);
	if (ret)
		dev_dbg(hw->dev, "failed to prepare rkvdec ccu descriptor: %d\n",
			ret);

	return ret;
}

static void rk_mpp_hard_ccu_configure_core(struct rk_mpp_hw *hw)
{
	rk_mpp_rkvdec2_configure_cache(hw);
	rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
}

/* @job is the first of a chain: turn on and set up all that may work for it. */
static int rk_mpp_hard_ccu_configure_chain(struct rk_mpp_job *job)
{
	const struct rk_mpp_hard_ccu_job *hard = &job->rkvdec2.hard;
	const struct rk_mpp_core_hold *hold = &job->rkvdec2.hold;
	void __iomem *regs = job->rkvdec2.ccu->regs[0];
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	u32 i;
	int ret;

	if (!hold->count) {
		ret = rk_mpp_core_hold_acquire(job, hard->core_work);
		if (ret)
			return ret;
	}

	rk_mpp_hard_ccu_configure_core(hw);
	for (i = 0; i < hold->count; i++) {
		if (hold->cores[i] != hw)
			rk_mpp_hard_ccu_configure_core(hold->cores[i]);
	}

	writel_relaxed(hard->core_work, regs + RK_MPP_RKVDEC_CCU_CORE_WORK_BASE);
	writel_relaxed(hard->ctrl, regs + RK_MPP_RKVDEC_CCU_CTRL_BASE);
	writel_relaxed(hard->cfg_addr, regs + RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE);
	writel_relaxed(hard->work, regs + RK_MPP_RKVDEC_CCU_WORK_BASE);

	return 0;
}

/*
 * Give the descriptor of @job to the coordinator, behind the ones that it is
 * working on.  Whatever @job got when this fails, its release gives back.
 */
static int rk_mpp_hard_ccu_start_job(struct rk_mpp_job *job)
{
	const struct rk_mpp_hard_ccu_job *hard = &job->rkvdec2.hard;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	struct rk_mpp_hw *ccu = job->rkvdec2.ccu;
	void __iomem *regs = ccu->regs[0];
	bool running;
	int ret;

	lockdep_assert_held(&ccu->hard->chain_lock);
	lockdep_assert_held(&hw->run_lock);

	if (!hard->desc_valid || !hard->has_desc)
		return -EOPNOTSUPP;
	if (!rk_mpp_rkvdec2_link_regs_ready(hw, &rk_mpp_rkvdec2_vdpu381_link_info) ||
	    !rk_mpp_rkvdec2_ccu_regs_ready(ccu))
		return -EOPNOTSUPP;

	ret = rk_mpp_rkvdec2_acquire_ccu_power(job);
	if (ret)
		return ret;

	guard(mutex)(&ccu->run_lock);
	if (READ_ONCE(job->canceled))
		return -ECANCELED;
	if (!rk_mpp_hw_usable(ccu) || !rk_mpp_hw_usable(hw))
		return -ENODEV;

	running = readl_relaxed(regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	if (running && !rk_mpp_hard_ccu_has_jobs(ccu))
		return -EBUSY;
	if (!running) {
		ret = rk_mpp_hard_ccu_configure_chain(job);
		if (ret)
			return ret;
	}
	writel_relaxed(rk_mpp_rkvdec2_ccu_link_mode(job, running),
		       regs + RK_MPP_RKVDEC_CCU_LINK_MODE_BASE);

	/*
	 * Match rkvdec2_hard_ccu_enqueue(): invalidate the IOTLB before every
	 * CFG_DONE, in add mode too, so the descriptor the CCU is about to
	 * fetch and the task's buffers cannot be resolved through stale
	 * translations left over from a previous job's mappings.  Admission
	 * (rk_mpp_rkvdec2_hard_ccu_can_serve) has proved every sibling
	 * core shares this domain, so one flush covers whichever core the CCU
	 * dispatches the descriptor to.
	 */
	rk_mpp_iommu_flush(hw);
	if (!running) {
		ret = rk_mpp_hard_ccu_open_windows(job);
		if (ret)
			return ret;
	}

	rk_mpp_hard_ccu_add_job(job);
	rk_mpp_hw_arm_watchdog(hw);
	rk_mpp_rkvdec2_write_ccu_doorbell(job, regs);

	return 0;
}

static int rk_mpp_rkvdec2_hard_ccu_start(struct rk_mpp_hw *hw,
					 struct rk_mpp_job *job,
					 struct rk_mpp_hw *ccu)
{
	int ret;

	if (!ccu)
		return -ENODEV;
	/*
	 * Before the job is in the slot: whoever finds it there needs the lock of
	 * its coordinator to end it.
	 */
	rk_mpp_hw_get(ccu);
	job->rkvdec2.ccu = ccu;
	ret = rk_mpp_hw_install_job(hw, job);
	if (ret)
		return ret;
	ret = rk_mpp_job_power_on(hw, job);
	if (ret)
		return ret;
	ret = rk_mpp_rkvdec2_stage_link_table(job);
	if (ret)
		return ret;

	return rk_mpp_hard_ccu_start_job(job);
}

/* Is @job on @hw, with a descriptor that the hardware knew? */
static bool rk_mpp_hard_ccu_job_was_started(struct rk_mpp_hw *hw,
					    struct rk_mpp_job *job)
{
	lockdep_assert_held(&hw->run_lock);

	return READ_ONCE(job->rkvdec2.hard.started) &&
	       rk_mpp_hw_runs_job(hw, job);
}

/* The chain has been stopped.  Reset the core of @job and renew the job. */
static int rk_mpp_hard_ccu_renew_job(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	bool irq_paused;
	int ret = -ENOENT;

	if (!hw)
		return ret;

	/* The interrupt thread may be waiting for the chain, so do not wait for it. */
	irq_paused = rk_mpp_hw_pause_irq_nosync(hw);
	mutex_lock(&hw->run_lock);
	if (rk_mpp_hard_ccu_job_was_started(hw, job)) {
		rk_mpp_hw_renew_job(hw);
		ret = rk_mpp_hw_stop_and_recover(hw);
		if (!ret && !rk_mpp_hw_usable(hw))
			ret = -EIO;
	}
	rk_mpp_hw_resume_irq(hw, irq_paused);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return ret;
}

static int rk_mpp_hard_ccu_restart_job(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	int ret = -ENOENT;

	if (!hw)
		return ret;

	mutex_lock(&hw->run_lock);
	if (rk_mpp_hard_ccu_job_was_started(hw, job))
		ret = rk_mpp_hard_ccu_start_job(job);
	if (!ret)
		rk_mpp_count_started_core(job);
	mutex_unlock(&hw->run_lock);
	rk_mpp_hw_put(hw);

	return ret;
}

/* Do the coordinator and every core that its chain can use still work? */
VISIBLE_IF_KUNIT bool rk_mpp_hard_ccu_usable(struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_core_hold *hold;
	struct rk_mpp_job *job;
	u32 i;

	if (!rk_mpp_hw_usable(ccu))
		return false;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec2.hard.node) {
		if (!rk_mpp_hw_usable(rk_mpp_job_hw(job)))
			return false;
		hold = &job->rkvdec2.hold;
		for (i = 0; i < hold->count; i++) {
			if (!rk_mpp_hw_usable(hold->cores[i]))
				return false;
		}
	}

	return true;
}

/* Send what is left in the stopped chain again.  All or nothing. */
static int rk_mpp_hard_ccu_resend(struct rk_mpp_hw *ccu)
{
	struct rk_mpp_job *jobs[RK_MPP_RKVDEC_MAX_CCU_CORES];
	u32 count;
	int ret = 0;
	u32 i;

	lockdep_assert_held(&ccu->hard->chain_lock);
	if (!rk_mpp_hard_ccu_usable(ccu))
		return -EIO;

	rk_mpp_hard_ccu_relink_unfinished(ccu);
	count = rk_mpp_hard_ccu_get_jobs(ccu, true, jobs);
	for (i = 0; !ret && i < count; i++)
		ret = rk_mpp_hard_ccu_renew_job(jobs[i]);
	for (i = 0; !ret && i < count; i++)
		ret = rk_mpp_hard_ccu_restart_job(jobs[i]);
	for (i = 0; i < count; i++)
		rk_mpp_job_put(jobs[i]);

	return ret;
}

/*
 * The chain has been stopped.  End its jobs, but not the one of @skip.
 * Return: 0, or why one of them could not be ended
 */
VISIBLE_IF_KUNIT int rk_mpp_hard_ccu_end_jobs(struct rk_mpp_hw *ccu,
					      struct rk_mpp_hw *skip,
					      const struct rk_mpp_end *end)
{
	struct rk_mpp_job *jobs[RK_MPP_RKVDEC_MAX_CCU_CORES];
	struct rk_mpp_end own = *end;
	u32 count;
	int error = 0;
	int ret;
	u32 i;

	lockdep_assert_held(&ccu->hard->chain_lock);
	count = rk_mpp_hard_ccu_get_jobs(ccu, false, jobs);
	for (i = 0; i < count; i++) {
		struct rk_mpp_hw *hw = rk_mpp_job_get_hw(jobs[i]);

		own.job = jobs[i];
		if (hw && hw != skip) {
			ret = rk_mpp_hw_end_job_nosync(hw, &own);
			if (ret && ret != -ENOENT && !error)
				error = ret;
		}
		rk_mpp_hw_put(hw);
		rk_mpp_job_put(jobs[i]);
	}

	return error;
}

/* The same for a chain that had to stop because of the job of @hw. */
static void rk_mpp_hard_ccu_end_peers(struct rk_mpp_hw *ccu,
				      struct rk_mpp_hw *hw, int result)
{
	const struct rk_mpp_end end = {
		.reason = RK_MPP_END_CCU_DEPENDENT_ABORT, .result = result,
	};

	rk_mpp_hard_ccu_end_jobs(ccu, hw, &end);
}

VISIBLE_IF_KUNIT u32 rk_mpp_rkvdec2_stop_command(u32 core_work)
{
	u32 low = core_work & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;

	return low | (low << 16);
}

/**
 * struct rk_mpp_ccu_stop - stopping a chain
 * @hws: the coordinator, and then every core that can be working for the chain
 * @count: how many of them
 * @cores: which cores to stop, as in rk_mpp_hw.core_mask
 * @incomplete: a core that can be working is not in @hws
 * @work_ret: 0 if the coordinator says that it has stopped
 * @status_ret: 0 if it says that the cores have stopped
 */
struct rk_mpp_ccu_stop {
	struct rk_mpp_hw *hws[RK_MPP_RKVDEC_MAX_CCU_CORES + 1];
	u32 count;
	u32 cores;
	bool incomplete;
	int work_ret;
	int status_ret;
};

static void rk_mpp_ccu_stop_add_core(struct rk_mpp_ccu_stop *stop,
				     struct rk_mpp_hw *hw)
{
	u32 i;

	for (i = 1; i < stop->count; i++) {
		if (stop->hws[i] == hw)
			return;
	}
	if (WARN_ON_ONCE(stop->count == ARRAY_SIZE(stop->hws))) {
		stop->incomplete = true;
		return;
	}

	rk_mpp_hw_get(hw);
	stop->hws[stop->count++] = hw;
	stop->cores |= hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;
}

/* Find out who has to stop.  The caller puts the cores. */
static void rk_mpp_ccu_stop_collect(struct rk_mpp_ccu_stop *stop,
				    struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_core_hold *hold;
	struct rk_mpp_job *job;
	u32 core_work = 0;
	u32 i;

	stop->hws[0] = ccu;
	stop->count = 1;

	guard(spinlock_irqsave)(&ccu->hard->lock);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec2.hard.node) {
		core_work |= job->rkvdec2.hard.core_work &
			     RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;
		rk_mpp_ccu_stop_add_core(stop, rk_mpp_job_hw(job));
		hold = &job->rkvdec2.hold;
		for (i = 0; i < hold->count; i++)
			rk_mpp_ccu_stop_add_core(stop, hold->cores[i]);
	}
	/* The coordinator may use one that nobody holds. */
	if (core_work & ~stop->cores)
		stop->incomplete = true;
	stop->cores |= core_work;
}

static int rk_mpp_rkvdec2_poll_reset_bus_idle(struct rk_mpp_hw *hw)
{
	void __iomem *debug;
	u32 value;

	if (!rk_mpp_hw_powered(hw) ||
	    !rk_mpp_hw_reg_range_valid(hw, 0,
				       RK_MPP_RKVDEC_DEBUG_INT_BASE,
				       sizeof(u32)))
		return -ENODEV;

	debug = hw->regs[0] + RK_MPP_RKVDEC_DEBUG_INT_BASE;
	return readl_poll_timeout(debug, value,
				  value & RK_MPP_RKVDEC_DEBUG_BUS_IDLE, 1,
				  RK_MPP_CCU_STOP_TIMEOUT_US);
}

/*
 * Cut the cores and their coordinator off from memory for good.  The cores drop
 * their power references first: a coordinator without an IOMMU of its own is
 * cut off only when the power domain that it shares with them turns off.
 *
 * Return: 0 if that is proved for every one of them, or the first error.
 */
static int rk_mpp_ccu_stop_isolate(const struct rk_mpp_ccu_stop *stop)
{
	int first_error = 0;
	int ret;
	u32 i;

	for (i = 1; i < stop->count; i++) {
		ret = rk_mpp_hw_terminal_isolate(stop->hws[i]);
		if (ret && !first_error)
			first_error = ret;
	}
	ret = rk_mpp_hw_terminal_isolate(stop->hws[0]);

	return first_error ?: ret;
}

/* Tell the coordinator to stop itself and its cores, and wait for that. */
static void rk_mpp_ccu_stop_command(struct rk_mpp_ccu_stop *stop)
{
	struct rk_mpp_hw *ccu = stop->hws[0];
	void __iomem *regs = ccu->regs[0];
	/*
	 * Core masks are hiword-update pairs. CORE_IDLE needs both the low
	 * values and their high write enables, while CORE_STA reports the low
	 * status bits. A sibling that is only kept powered is stopped as well.
	 */
	u32 command = rk_mpp_rkvdec2_stop_command(stop->cores);
	u32 value;

	stop->work_ret = -ENODEV;
	stop->status_ret = -ENODEV;
	if (!command || !rk_mpp_rkvdec2_ccu_regs_ready(ccu))
		return;

	writel(command, regs + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
	writel(0, regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	stop->work_ret = readl_poll_timeout(regs + RK_MPP_RKVDEC_CCU_WORK_BASE,
					    value,
					    !(value & RK_MPP_RKVDEC_CCU_WORK_EN),
					    1, RK_MPP_CCU_STOP_TIMEOUT_US);
	stop->status_ret = readl_poll_timeout(regs + RK_MPP_RKVDEC_CCU_CORE_STA_BASE,
					      value, !(value & stop->cores),
					      1, RK_MPP_CCU_STOP_TIMEOUT_US);
}

/*
 * Reset the cores and the coordinator with one pulse.  @ccu_line tells how that
 * went for the coordinator.  Whoever was not reset cannot be used again.
 *
 * Return: 0 if all of them were reset, or an error
 */
static int rk_mpp_ccu_stop_reset(const struct rk_mpp_ccu_stop *stop,
				 struct rk_mpp_reset_line *ccu_line)
{
	struct rk_mpp_reset_line lines[ARRAY_SIZE(stop->hws)];
	int idle_ret[ARRAY_SIZE(lines)];
	u32 num_lines = 0;
	int error = 0;
	int ret;
	u32 i;

	/*
	 * The coordinator's reset does not reset the decoder cores, so each core
	 * is reset as well.  An idle bus is one more proof that a core stands
	 * still, not a substitute: only a reset makes it usable again.  Look at
	 * all of them before the one pulse for all.
	 */
	for (i = 1; i < stop->count; i++) {
		if (READ_ONCE(stop->hws[i]->power.terminally_stopped))
			continue;
		idle_ret[num_lines] =
			rk_mpp_rkvdec2_poll_reset_bus_idle(stop->hws[i]);
		lines[num_lines++].hw = stop->hws[i];
	}
	idle_ret[num_lines] = stop->work_ret ?: stop->status_ret;
	lines[num_lines++].hw = stop->hws[0];

	rk_mpp_reset_pulse(stop->hws[0]->srv, lines, num_lines);
	for (i = 0; i < num_lines; i++) {
		ret = lines[i].assert_ret;
		if (!ret)
			continue;
		/*
		 * It may stand still, but it was not reset.  Isolating it is what
		 * proves that its DMA stopped.
		 */
		error = ret != -ENODEV ? ret : idle_ret[i] ?: -EOPNOTSUPP;
		rk_mpp_hw_fail(lines[i].hw, error);
	}
	for (i = 0; i < num_lines; i++) {
		if (!lines[i].deassert_ret)
			continue;
		error = lines[i].deassert_ret;
		rk_mpp_hw_fail(lines[i].hw, error);
	}
	*ccu_line = lines[num_lines - 1];

	return error;
}

/* The coordinator has power and is locked.  Return: as for the function below */
static int rk_mpp_ccu_stop_locked(struct rk_mpp_ccu_stop *stop)
{
	struct rk_mpp_hw *ccu = stop->hws[0];
	struct rk_mpp_reset_line ccu_line;
	struct rk_mpp_hw *failed;
	int error = -EIO;
	int reset_ret;
	int ret;

	rk_mpp_ccu_stop_command(stop);
	reset_ret = rk_mpp_ccu_stop_reset(stop, &ccu_line);
	if (reset_ret) {
		error = reset_ret;
	} else if (!stop->incomplete) {
		error = rk_mpp_iommu_refresh_group(stop->hws, stop->count, &failed);
		if (!error)
			return 0;
		rk_mpp_hw_fail(failed, error);
	}

	/* Only after this may the descriptors be freed. */
	if (!READ_ONCE(ccu->admit.failed))
		rk_mpp_hw_fail(ccu, error);
	ret = rk_mpp_ccu_stop_isolate(stop);
	if (!ret && stop->incomplete && (stop->work_ret || stop->status_ret))
		ret = -ENODEV;
	dev_err_ratelimited(
		ccu->dev,
		"CCU recovery used terminal isolation (work %d status %d assert %d deassert %d isolate %d)\n",
		stop->work_ret, stop->status_ret, ccu_line.assert_ret,
		ccu_line.deassert_ret, ret);

	/* Cores that were all reset have stopped, isolated or not. */
	return stop->incomplete || reset_ret ? ret : 0;
}

/*
 * Stop one HARD-CCU chain, reset its cores and refresh their translations.
 *
 * Return: 0 if none of them accesses memory any more, so that the jobs can be
 * ended.  Whether the chain can run again is what rk_mpp_hard_ccu_usable() says.
 */
VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_force_stop_ccu(struct rk_mpp_hw *ccu)
{
	bool irq_paused[RK_MPP_RKVDEC_MAX_CCU_CORES + 1];
	struct rk_mpp_ccu_stop stop = {};
	int ret;
	u32 i;

	lockdep_assert_held(&ccu->hard->chain_lock);

	if (!rk_mpp_hard_ccu_has_jobs(ccu))
		return 0;
	rk_mpp_ccu_stop_collect(&stop, ccu);

	/*
	 * Once a previous terminal attempt drained coordinator power, MMIO is
	 * no longer safe. Recheck every descriptor-bearing core group and the
	 * coordinator power proof without touching registers. CCU-local state
	 * alone is never an aggregate proof for the shared chain.
	 */
	if (READ_ONCE(ccu->power.terminally_drained) ||
	    READ_ONCE(ccu->power.terminally_stopped)) {
		ret = rk_mpp_ccu_stop_isolate(&stop);
		if (stop.incomplete)
			ret = -ENODEV;
	} else {
		for (i = 1; i < stop.count; i++)
			irq_paused[i] = rk_mpp_hw_pause_irq_nosync(stop.hws[i]);
		scoped_guard(mutex, &ccu->run_lock)
			ret = rk_mpp_ccu_stop_locked(&stop);
		for (i = 1; i < stop.count; i++)
			rk_mpp_hw_resume_irq(stop.hws[i], irq_paused[i]);
	}
	for (i = 1; i < stop.count; i++)
		rk_mpp_hw_put(stop.hws[i]);

	return ret;
}

/*
 * The hardware has finished @job, which @hw holds.  Read its results and retire
 * it.  After a decode error, that takes a stop of the whole chain first; @stopped
 * says that this worked.
 *
 * Return: 0 if the job is gone
 */
static int rk_mpp_hard_ccu_finish_job(struct rk_mpp_hw *ccu,
				      struct rk_mpp_hw *hw,
				      struct rk_mpp_job *job, bool *stopped)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_end end = { .reason = RK_MPP_END_IRQ, .job = job };
	bool decode_error;
	u32 status;
	int ret;

	guard(mutex)(&hw->run_lock);
	if (IS_ERR(rk_mpp_slot_claim(hw, &end)))
		return -ENOENT;
	rk_mpp_hw_disarm_watchdog(hw);

	status = rk_mpp_hard_ccu_frame_status(job);
	end.result = rk_mpp_rkvdec2_read_link_table(job, link_info,
						    job->rkvdec2.hard.desc);
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, end.result, status, 0);

	decode_error = status & link_info->err_mask;
	if (decode_error) {
		ret = rk_mpp_rkvdec2_force_stop_ccu(ccu);
		if (ret) {
			rk_mpp_slot_unclaim(hw, &end);
			return ret;
		}
		*stopped = true;
	} else {
		/*
		 * The CCU can run a descriptor on a core other than its
		 * software owner, so this says nothing about the other core.
		 */
		rk_mpp_rkvdec2_wait_bus_idle(hw);
	}

	return rk_mpp_hw_retire(hw, job, &end, decode_error);
}

/*
 * Complete what the hardware has finished.  A decode error ends the rest of the
 * chain as well.  Return: how many jobs the hardware had finished
 */
static u32 rk_mpp_rkvdec2_drain_ccu_done_jobs(struct rk_mpp_hw *ccu)
{
	struct rk_mpp_job *job;
	bool stopped = false;
	u32 completed = 0;

	while (!stopped && (job = rk_mpp_hard_ccu_first_done(ccu))) {
		struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
		int ret = -ENOENT;

		if (hw)
			ret = rk_mpp_hard_ccu_finish_job(ccu, hw, job, &stopped);
		if (stopped)
			rk_mpp_hard_ccu_end_peers(ccu, hw, -EIO);
		rk_mpp_hw_put(hw);
		rk_mpp_job_put(job);
		if (ret)
			break;
		completed++;
	}

	return completed;
}

/*
 * Lock the chain that @hw works for.  A job that is on a core keeps its
 * coordinator, also when that is offline already.
 *
 * Return: the coordinator, or NULL if there is none
 */
static struct rk_mpp_hw *rk_mpp_hard_ccu_lock(struct rk_mpp_hw *hw)
{
	struct rk_mpp_hw *ccu;

	if (rk_mpp_hw_is_coordinator(hw)) {
		rk_mpp_hw_get(hw);
		ccu = hw;
	} else {
		ccu = rk_mpp_hw_get_active_ccu(hw) ?:
		      rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	}
	if (ccu)
		mutex_lock(&ccu->hard->chain_lock);

	return ccu;
}

static void rk_mpp_hard_ccu_unlock(struct rk_mpp_hw *ccu)
{
	mutex_unlock(&ccu->hard->chain_lock);
	rk_mpp_hw_put(ccu);
}

/* What the other jobs of a chain get if ending one of them ends them as well. */
static int rk_mpp_hard_ccu_peer_result(const struct rk_mpp_end *end)
{
	switch (end->reason) {
	case RK_MPP_END_TIMEOUT:
		return -ETIMEDOUT;
	case RK_MPP_END_IOMMU_FAULT:
		return -EIO;
	default:
		return -ECANCELED;
	}
}

/* May the frames behind the one that ended be sent again? */
static bool rk_mpp_hard_ccu_may_resend(enum rk_mpp_end_reason reason)
{
	return reason == RK_MPP_END_TIMEOUT ||
	       reason == RK_MPP_END_SESSION_RESET ||
	       reason == RK_MPP_END_SESSION_CLOSE;
}

/*
 * Stop the chain, to end @job.  A job whose watchdog expired may turn out to be
 * finished, and only its interrupt is missing: then it gets its real result.
 */
static int rk_mpp_hard_ccu_stop(struct rk_mpp_hw *ccu, struct rk_mpp_job *job,
				struct rk_mpp_end *end)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	int ret;

	lockdep_assert_held(&ccu->hard->chain_lock);
	if (!job->rkvdec2.hard.started)
		return 0;
	ret = rk_mpp_rkvdec2_force_stop_ccu(ccu);
	if (ret)
		return ret;
	ccu->hard->peer_result = rk_mpp_hard_ccu_peer_result(end);

	if ((end->reason != RK_MPP_END_TIMEOUT &&
	     end->reason != RK_MPP_END_IOMMU_FAULT) ||
	    !rk_mpp_hard_ccu_frame_status(job))
		return 0;
	ret = rk_mpp_rkvdec2_read_link_table(job, link_info,
					     job->rkvdec2.hard.desc);
	if (end->reason != RK_MPP_END_TIMEOUT)
		return 0;

	end->result = ret;
	if (ret)
		dev_err_ratelimited(rk_mpp_job_hw(job)->dev,
				    "client %u job %u hard-CCU readback failed: %d\n",
				    job->client_type, job->id, ret);
	else if (rk_mpp_hard_ccu_frame_status(job) & link_info->err_mask)
		ccu->hard->peer_result = -EIO;

	return 0;
}

/*
 * Ending the job of @hw is over.  If the chain was stopped for it, complete what
 * was done by then, and send the rest again or end it.
 */
static void rk_mpp_hard_ccu_ended(struct rk_mpp_hw *ccu, struct rk_mpp_hw *hw,
				  const struct rk_mpp_end *end, int ret)
{
	int peer_result = ccu->hard->peer_result;

	lockdep_assert_held(&ccu->hard->chain_lock);
	if (!peer_result)
		return;
	ccu->hard->peer_result = 0;

	rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
	if (!ret && rk_mpp_hard_ccu_may_resend(end->reason) &&
	    rk_mpp_hw_usable(hw) && !rk_mpp_hard_ccu_resend(ccu))
		return;
	if (!rk_mpp_rkvdec2_force_stop_ccu(ccu))
		rk_mpp_hard_ccu_end_peers(ccu, hw, peer_result);
}

/*
 * A core may work on the job of another one, so the whole chain has to stop before
 * the first of its jobs is ended.  No later chain can use @hw, because it is
 * offline.
 */
static int rk_mpp_hard_ccu_leave(struct rk_mpp_hw *hw,
				 const struct rk_mpp_end *end)
{
	struct rk_mpp_hw *ccu = rk_mpp_hard_ccu_lock(hw);
	int ret;

	if (!ccu)
		return 0;

	ret = rk_mpp_rkvdec2_force_stop_ccu(ccu);
	/* On unbind, @hw is off the list where the coordinator finds its cores. */
	if (ret)
		rk_mpp_hw_fail(hw, ret);
	else
		ret = rk_mpp_hard_ccu_end_jobs(ccu, NULL, end);
	rk_mpp_hard_ccu_unlock(ccu);

	return ret;
}

/* The descriptor that @hw is working on, if its registers can be read now. */
static bool rk_mpp_rkvdec2_current_descriptor(struct rk_mpp_hw *hw,
					      u32 *descriptor)
{
	unsigned long flags;
	bool valid = false;

	if (!rk_mpp_hw_reg_range_valid(hw, RK_MPP_RKVDEC_LINK_REGION,
				       RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE,
				       sizeof(u32)))
		return false;

	/*
	 * The IOMMU callback races completion, reset and power-off, and nobody
	 * disables the interrupt line of the IOMMU for them.  So it may read a
	 * register only as every other interrupt handler does.
	 */
	raw_spin_lock_irqsave(&hw->io.lock, flags);
	if (hw->io.window_open) {
		*descriptor = readl_relaxed(hw->regs[RK_MPP_RKVDEC_LINK_REGION] +
					    RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE);
		valid = true;
	}
	raw_spin_unlock_irqrestore(&hw->io.lock, flags);

	return valid;
}

/*
 * The coordinator picks the core that decodes a descriptor, so the core that
 * faulted need not be the one that holds the job.  Look for the job with the
 * descriptor the faulting core was working on.
 */
static struct rk_mpp_hw *
rk_mpp_rkvdec2_hard_ccu_fault_owner(struct rk_mpp_hw *source,
				    struct list_head *fault_hws,
				    u32 *descriptor)
{
	bool known = rk_mpp_rkvdec2_current_descriptor(source, descriptor);
	struct rk_mpp_hw *fallback = NULL;
	struct rk_mpp_hw *hw;

	list_for_each_entry(hw, fault_hws, iommu.fault_link) {
		struct rk_mpp_hw_activity activity;
		u32 running;

		if (hw->iommu.domain != source->iommu.domain ||
		    hw->ccu_node != source->ccu_node ||
		    hw->group_ops != source->group_ops)
			continue;

		rk_mpp_hw_get_activity(hw, &activity);
		running = READ_ONCE(hw->hard->running_desc);
		if (activity.client_type == RK_MPP_DEVICE_BUTT || !running)
			continue;
		if (known && running == *descriptor)
			return hw;
		if (!fallback)
			fallback = hw;
	}

	/* Any active peer will force-stop and abort the whole HARD coordinator. */
	return fallback ?: source;
}

static irqreturn_t rk_mpp_rkvdec2_hard_ccu_irq(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	void __iomem *link = hw->regs[RK_MPP_RKVDEC_LINK_REGION];
	u32 core_status;
	u32 irq_val;
	u32 status;

	irq_val = readl_relaxed(link + link_info->irq_base);
	core_status = readl_relaxed(hw->regs[0] + RK_MPP_RKVDEC_INT_STA_BASE);
	if (!rk_mpp_rkvdec2_link_irq_decode(irq_val, core_status, &status))
		return rk_mpp_rkvdec2_irq(hw);

	atomic_inc(&hw->srv->counters.irq_count);
	writel(rk_mpp_rkvdec2_link_irq_ack(irq_val), link + link_info->irq_base);
	hw->io.irq_status |= status;

	return IRQ_WAKE_THREAD;
}

/*
 * The coordinator can finish a frame on another core than the one that holds its
 * job, so look at the whole chain.  Its lock comes before the run_lock of a core.
 */
static void rk_mpp_hard_ccu_handle_irq(struct rk_mpp_hw *hw)
{
	u32 status = rk_mpp_hw_take_irq_status(hw);
	struct rk_mpp_hw *ccu = NULL;
	u32 completed = 0;

	if (status)
		ccu = rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	if (ccu) {
		mutex_lock(&ccu->hard->chain_lock);
		completed = rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
		mutex_unlock(&ccu->hard->chain_lock);
		rk_mpp_hw_put(ccu);
	}
	if (!completed)
		rk_mpp_count_spurious_irq(hw, status);
}

VISIBLE_IF_KUNIT const struct rk_mpp_backend_ops rk_mpp_rkvdec2_hard_ccu_ops = {
	.prepare = rk_mpp_rkvdec2_prepare,
	.validate = rk_mpp_rkvdec2_validate,
	.start = rk_mpp_rkvdec2_hard_ccu_start,
	.release = rk_mpp_rkvdec2_hard_ccu_release,
	.irq = rk_mpp_rkvdec2_hard_ccu_irq,
};

VISIBLE_IF_KUNIT const struct rk_mpp_group_ops
rk_mpp_rkvdec2_hard_ccu_group_ops = {
	.can_serve = rk_mpp_rkvdec2_hard_ccu_can_serve,
	.fault_owner = rk_mpp_rkvdec2_hard_ccu_fault_owner,
	.lock = rk_mpp_hard_ccu_lock,
	.unlock = rk_mpp_hard_ccu_unlock,
	.handle_irq = rk_mpp_hard_ccu_handle_irq,
	.stop = rk_mpp_hard_ccu_stop,
	.ended = rk_mpp_hard_ccu_ended,
	.leave = rk_mpp_hard_ccu_leave,
};

VISIBLE_IF_KUNIT void rk_mpp_hard_ccu_hw_init(struct rk_mpp_hard_ccu_hw *hard)
{
	mutex_init(&hard->chain_lock);
	spin_lock_init(&hard->lock);
	INIT_LIST_HEAD(&hard->jobs);
}

/* Allocate the descriptors of the core @hw. */
static int rk_mpp_hard_ccu_alloc_nodes(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hard_ccu_hw *hard = hw->hard;
	struct device *dev = hw->dev;
	u32 capacity = 0;
	size_t node_size;
	size_t size;
	int ret;

	if (!rk_mpp_rkvdec2_link_regs_ready(hw, info)) {
		dev_err(dev, "rkvdec link MMIO unavailable in hard-CCU mode\n");
		return -EOPNOTSUPP;
	}

	of_property_read_u32(dev->of_node, "rockchip,task-capacity", &capacity);
	if (capacity < 2)
		return dev_err_probe(dev, -EINVAL,
				     "hard-CCU link pool needs at least two nodes\n");
	node_size = rk_mpp_rkvdec2_link_node_size(info);
	if (check_mul_overflow((size_t)capacity, node_size, &size))
		return -EOVERFLOW;

	hard->nodes = dmam_alloc_coherent(dev, size, &hard->nodes_iova,
					  GFP_KERNEL);
	if (!hard->nodes)
		return -ENOMEM;
	ret = rk_mpp_dma_u32_span(hard->nodes_iova, size);
	if (ret) {
		dev_err(dev, "reject RKVDEC link DMA span %pad size %zu: %d\n",
			&hard->nodes_iova, size, ret);
		return ret;
	}
	hard->nodes_used = devm_bitmap_zalloc(dev, capacity, GFP_KERNEL);
	if (!hard->nodes_used)
		return -ENOMEM;
	hard->node_size = node_size;
	hard->node_count = capacity;

	dev_info(dev, "rkvdec link table dma %pad nodes %u node_size %zu\n",
		 &hard->nodes_iova, hard->node_count, node_size);

	return 0;
}

/**
 * rk_mpp_rkvdec2_hard_ccu_init() - let the coordinator schedule the decoder
 * @hw: a decoder core or its coordinator, which is being probed
 *
 * Return: 0, -EOPNOTSUPP for a core without a link register block, or another
 * error that fails the probe
 */
int rk_mpp_rkvdec2_hard_ccu_init(struct rk_mpp_hw *hw)
{
	int ret;

	hw->hard = devm_kzalloc(hw->dev, sizeof(*hw->hard), GFP_KERNEL);
	if (!hw->hard)
		return -ENOMEM;
	rk_mpp_hard_ccu_hw_init(hw->hard);
	if (!rk_mpp_hw_is_coordinator(hw)) {
		ret = rk_mpp_hard_ccu_alloc_nodes(hw);
		if (ret)
			return ret;
		hw->ops = &rk_mpp_rkvdec2_hard_ccu_ops;
		hw->ccu_mode = "hard";
	}
	hw->group_ops = &rk_mpp_rkvdec2_hard_ccu_group_ops;

	return 0;
}
