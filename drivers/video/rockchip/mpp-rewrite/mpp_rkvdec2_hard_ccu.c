// SPDX-License-Identifier: GPL-2.0-only
/*
 * Hard-CCU decoding: a chain of descriptors that the coordinator hands to its
 * cores. Off unless the device tree asks for it.
 *
 * Locking: ccu_recovery_lock, taken before any run_lock, covers starting and stopping the chain.
 * Does not: affect soft-CCU decoding.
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
#include "mpp_slot.h"
#include "mpp_topology.h"

/*
 * The coordinator may hand a descriptor to any of its cores, so all of them must
 * see the same addresses.
 */
static bool rk_mpp_rkvdec2_hard_ccu_can_serve(struct rk_mpp_hw *core)
{
	struct rk_mpp_hw *hw;

	lockdep_assert_held(&core->srv->hw_lock);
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

VISIBLE_IF_KUNIT struct rk_mpp_activation *
rk_mpp_activation_alloc_successor(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;

	activation = kzalloc_obj(*activation, GFP_KERNEL);
	if (!activation)
		return NULL;
	rk_mpp_activation_storage_init(activation, job);

	return activation;
}

VISIBLE_IF_KUNIT void
rk_mpp_activation_free_unpublished(struct rk_mpp_activation *activation)
{
	if (!activation)
		return;
	if (WARN_ON_ONCE(!list_empty(&activation->job_link) ||
			 activation->selected_hw ||
			 activation->slot_state != RK_MPP_ACTIVATION_UNINSTALLED ||
			 activation->transition_reason != RK_MPP_END_NONE ||
			 !rk_mpp_activation_closure_pristine(activation) ||
			 !rk_mpp_activation_refs_released(activation)))
		return;
	if (WARN_ON_ONCE(!refcount_dec_and_test(&activation->refs)))
		return;
	kfree(activation);
}

bool
rk_mpp_rkvdec2_ccu_job_error(const struct rk_mpp_job *job,
			     const struct rk_mpp_rkvdec2_link_info *info)
{
	const struct rk_mpp_reg_region *region = &job->reg_result.regions[0];

	if (!rk_mpp_job_resources(job)->rkvdec_ccu_started ||
	    region->reg_words <= RK_MPP_RKVDEC_LINK_STATUS_WORD)
		return false;

	return region->regs[RK_MPP_RKVDEC_LINK_STATUS_WORD] & info->err_mask;
}

static bool rk_mpp_rkvdec2_ccu_regs_ready(struct rk_mpp_hw *ccu);

static int rk_mpp_cluster_publish_register_leases(struct rk_mpp_job *job)
{
	u32 count = rk_mpp_cluster_power_lease_core_count(job);
	u32 i;
	int ret;

	if (!count)
		return -ENODEV;

	for (i = 0; i < count; i++) {
		struct rk_mpp_hw *hw = rk_mpp_cluster_power_lease_core(job, i);

		if (!hw) {
			ret = -ENODEV;
			goto err_invalidate;
		}
		ret = rk_mpp_hw_open_window(hw, 0);
		if (ret)
			goto err_invalidate;
	}

	return 0;

err_invalidate:
	while (i--) {
		struct rk_mpp_hw *hw =
			rk_mpp_cluster_power_lease_core(job, i);

		rk_mpp_hw_close_window(hw, 0);
	}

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

static void
rk_mpp_cluster_relink_ccu_tables_locked(struct rk_mpp_cluster *cluster,
					struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;

	lockdep_assert_held(&ccu->hard->lock);
	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));

	list_for_each_entry(job, &ccu->hard->jobs, rkvdec_ccu_node) {
		struct rk_mpp_job *next;
		struct rk_mpp_hw *hw = job->current_activation->selected_hw;
		dma_addr_t next_iova;
		u32 *table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;

		if (!table)
			continue;

		if (list_is_last(&job->rkvdec_ccu_node, &ccu->hard->jobs)) {
			next_iova = rk_mpp_rkvdec2_next_unused_link_iova(hw);
		} else {
			next = list_next_entry(job, rkvdec_ccu_node);
			next_iova = rk_mpp_job_resources(next)->rkvdec_link_iova;
		}

		table[info->next_word] = lower_32_bits(next_iova);
	}
}

static bool rk_mpp_hard_ccu_has_jobs(struct rk_mpp_hw *ccu)
{
	guard(spinlock_irqsave)(&ccu->hard->lock);

	return !list_empty(&ccu->hard->jobs);
}

bool
rk_mpp_rkvdec2_ccu_job_done(const struct rk_mpp_job *job,
			    const struct rk_mpp_rkvdec2_link_info *info)
{
	const u32 *table;
	u32 status;

	if (!job || !info)
		return false;
	table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;
	if (!table || info->irq_status_word >= info->table_words)
		return false;

	status = READ_ONCE(table[info->irq_status_word]);
	if (status)
		dma_rmb();

	return status;
}

VISIBLE_IF_KUNIT u32
rk_mpp_cluster_relink_unfinished_locked(struct rk_mpp_cluster *cluster,
					struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	struct rk_mpp_job *prev = NULL;
	u32 count = 0;

	lockdep_assert_held(&ccu->hard->lock);
	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));

	list_for_each_entry(job, &ccu->hard->jobs, rkvdec_ccu_node) {
		u32 *table = rk_mpp_job_resources(job)->rkvdec_link_vaddr;

		if (!table || rk_mpp_rkvdec2_ccu_job_done(job, info))
			continue;

		if (prev) {
			u32 *prev_table = rk_mpp_job_resources(prev)->rkvdec_link_vaddr;

			prev_table[info->next_word] =
				lower_32_bits(rk_mpp_job_resources(job)->rkvdec_link_iova);
		}
		prev = job;
		count++;
	}

	if (prev) {
		u32 *table = rk_mpp_job_resources(prev)->rkvdec_link_vaddr;
		struct rk_mpp_hw *hw = prev->current_activation->selected_hw;
		dma_addr_t next_iova = hw ?
			rk_mpp_rkvdec2_next_unused_link_iova(hw) : 0;

		table[info->next_word] = lower_32_bits(next_iova);
	}

	return count;
}

u32
rk_mpp_cluster_prepare_resend_chain(struct rk_mpp_cluster *cluster,
				    struct rk_mpp_hw *ccu)
{
	unsigned long flags;
	u32 count;

	if (WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu)))
		return 0;

	spin_lock_irqsave(&ccu->hard->lock, flags);
	count = rk_mpp_cluster_relink_unfinished_locked(cluster, ccu);
	spin_unlock_irqrestore(&ccu->hard->lock, flags);

	return count;
}

VISIBLE_IF_KUNIT int
rk_mpp_cluster_collect_unfinished_jobs(struct rk_mpp_cluster *cluster,
				       struct rk_mpp_hw *ccu,
				       struct rk_mpp_job ***jobs_out,
				       u32 *count_out)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job **jobs;
	struct rk_mpp_job *job;
	unsigned long flags;
	u32 count = 0;
	u32 i = 0;

	*jobs_out = NULL;
	*count_out = 0;

	if (rk_mpp_cluster_validate_ccu(cluster, ccu))
		return -EXDEV;

	spin_lock_irqsave(&ccu->hard->lock, flags);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec_ccu_node) {
		if (!rk_mpp_rkvdec2_ccu_job_done(job, info))
			count++;
	}
	spin_unlock_irqrestore(&ccu->hard->lock, flags);
	if (!count)
		return 0;

	jobs = kcalloc(count, sizeof(*jobs), GFP_KERNEL);
	if (!jobs)
		return -ENOMEM;

	spin_lock_irqsave(&ccu->hard->lock, flags);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec_ccu_node) {
		if (rk_mpp_rkvdec2_ccu_job_done(job, info))
			continue;
		if (i >= count)
			break;
		rk_mpp_job_get(job);
		jobs[i++] = job;
	}
	spin_unlock_irqrestore(&ccu->hard->lock, flags);

	if (!i) {
		kfree(jobs);
		return 0;
	}

	*jobs_out = jobs;
	*count_out = i;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_cluster_add_ccu_job(struct rk_mpp_cluster *cluster,
						struct rk_mpp_job *job)
{
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	unsigned long flags;
	int ret;

	ret = rk_mpp_cluster_validate_job(cluster, job);
	if (ret)
		return ret;
	if (rk_mpp_job_resources(job)->rkvdec_ccu_listed)
		return 0;

	spin_lock_irqsave(&ccu->hard->lock, flags);
	list_add_tail(&job->rkvdec_ccu_node, &ccu->hard->jobs);
	rk_mpp_job_resources(job)->rkvdec_ccu_listed = true;
	rk_mpp_cluster_relink_ccu_tables_locked(cluster, ccu);
	spin_unlock_irqrestore(&ccu->hard->lock, flags);

	return 0;
}

VISIBLE_IF_KUNIT bool
rk_mpp_cluster_remove_ccu_job(struct rk_mpp_cluster *cluster,
			      struct rk_mpp_job *job,
			      struct rk_mpp_hw *ccu)
{
	unsigned long flags;
	bool empty = true;

	if (!ccu || !rk_mpp_job_resources(job)->rkvdec_ccu_listed)
		return true;
	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));
	WARN_ON_ONCE(!job->current_activation->selected_hw ||
		     READ_ONCE(job->current_activation->selected_hw->admit.cluster) != cluster);

	spin_lock_irqsave(&ccu->hard->lock, flags);
	list_del_init(&job->rkvdec_ccu_node);
	rk_mpp_job_resources(job)->rkvdec_ccu_listed = false;
	empty = list_empty(&ccu->hard->jobs);
	if (!empty)
		rk_mpp_cluster_relink_ccu_tables_locked(cluster, ccu);
	spin_unlock_irqrestore(&ccu->hard->lock, flags);

	return empty;
}

VISIBLE_IF_KUNIT void
rk_mpp_cluster_transfer_power_lease(struct rk_mpp_cluster *cluster,
				    struct rk_mpp_job *from,
				    struct rk_mpp_hw *ccu)
{
	struct rk_mpp_cluster_power_lease *lease;
	struct rk_mpp_job *to;
	unsigned long flags;

	if (!ccu || !rk_mpp_cluster_power_lease_core_count(from))
		return;
	lease = READ_ONCE(rk_mpp_job_resources(from)->rkvdec_ccu_power_lease);
	WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu));
	WARN_ON_ONCE(!lease || lease->power_lease_cluster != cluster);

	spin_lock_irqsave(&ccu->hard->lock, flags);
	to = list_first_entry_or_null(&ccu->hard->jobs,
				      struct rk_mpp_job, rkvdec_ccu_node);
	if (to)
		rk_mpp_cluster_power_lease_move(from, to);
	spin_unlock_irqrestore(&ccu->hard->lock, flags);
}

VISIBLE_IF_KUNIT struct rk_mpp_job *
rk_mpp_cluster_first_done_job(struct rk_mpp_cluster *cluster,
			      struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	unsigned long flags;

	if (WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu)))
		return NULL;

	spin_lock_irqsave(&ccu->hard->lock, flags);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec_ccu_node) {
		if (rk_mpp_rkvdec2_ccu_job_done(job, info)) {
			rk_mpp_job_get(job);
			spin_unlock_irqrestore(&ccu->hard->lock, flags);
			return job;
		}
	}
	spin_unlock_irqrestore(&ccu->hard->lock, flags);

	return NULL;
}

VISIBLE_IF_KUNIT u32 rk_mpp_rkvdec2_ccu_link_mode(struct rk_mpp_job *job, bool add_mode)
{
	u32 link_mode = rk_mpp_job_resources(job)->rkvdec_ccu_link_mode;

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
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->admit.cluster);

	if (!rk_mpp_job_resources(job)->rkvdec_ccu_started) {
		rk_mpp_cluster_remove_ccu_job(cluster, job, ccu);
		return;
	}

	guard(mutex)(&ccu->run_lock);
	if (!rk_mpp_cluster_remove_ccu_job(cluster, job, ccu)) {
		rk_mpp_cluster_transfer_power_lease(cluster, job, ccu);
		return;
	}
	/*
	 * A terminally isolated coordinator has already had its clocks and
	 * runtime-PM references drained, so its register window is no longer
	 * accessible -- and it is already stopped, which is exactly what this
	 * write would assert.  Mirror the guard rk_mpp_rkvdec2_force_stop_ccu()
	 * applies before its own MMIO.  power.count is defence in depth: every
	 * job that sets rkvdec_ccu_started holds a coordinator power reference
	 * until after this point.
	 */
	if (!READ_ONCE(ccu->power.terminally_stopped) &&
	    !READ_ONCE(ccu->power.terminally_drained) &&
	    atomic_read(&ccu->power.count) > 0 &&
	    rk_mpp_rkvdec2_ccu_regs_ready(ccu))
		writel_relaxed(0, ccu->regs[0] + RK_MPP_RKVDEC_CCU_WORK_BASE);
}

VISIBLE_IF_KUNIT void rk_mpp_rkvdec2_hard_ccu_release(struct rk_mpp_job *job)
{
	struct rk_mpp_activation_resources *res = rk_mpp_job_resources(job);
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	unsigned long flags;

	if (res->rkvdec_ccu)
		rk_mpp_rkvdec2_leave_chain(job, res->rkvdec_ccu);
	rk_mpp_rkvdec2_release(job);

	/*
	 * Only return the node to the pool.  The coordinator running list
	 * owns every DMA chain rewrite: a per-core rewrite here would race
	 * rk_mpp_cluster_relink_ccu_tables_locked() on the same next-table
	 * words and could point a running cross-core chain at an unused
	 * node, silently dropping the queued jobs behind it.
	 */
	if (res->rkvdec_link_active && hw) {
		spin_lock_irqsave(&hw->hard->lock, flags);
		if (res->rkvdec_link_index < hw->hard->node_count)
			clear_bit(res->rkvdec_link_index, hw->hard->nodes_used);
		spin_unlock_irqrestore(&hw->hard->lock, flags);
	}

	res->rkvdec_link_vaddr = NULL;
	res->rkvdec_link_iova = 0;
	res->rkvdec_link_index = 0;
	res->rkvdec_link_active = false;
	res->rkvdec_ccu_listed = false;
	res->rkvdec_ccu_core_work = 0;
	res->rkvdec_ccu_cfg_addr = 0;
	res->rkvdec_ccu_link_mode = 0;
	res->rkvdec_ccu_ctrl = 0;
	res->rkvdec_ccu_work = 0;
	res->rkvdec_ccu_cfg_done = 0;
	res->rkvdec_ccu_desc_valid = false;
	res->rkvdec_ccu_started = false;
}

static int rk_mpp_rkvdec2_reserve_link_table(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hard_ccu_hw *hard = hw->hard;
	unsigned long flags;
	unsigned long index;

	if (!hard->node_count)
		return -EOPNOTSUPP;
	if (rk_mpp_job_resources(job)->rkvdec_link_active)
		return 0;
	if (hw->group_ops && !rk_mpp_job_resources(job)->rkvdec_ccu) {
		rk_mpp_job_resources(job)->rkvdec_ccu =
			rk_mpp_hw_get_ccu_for_core(job->session->srv, hw);
		if (!rk_mpp_job_resources(job)->rkvdec_ccu)
			return -ENODEV;
	}

	spin_lock_irqsave(&hard->lock, flags);
	index = find_first_zero_bit(hard->nodes_used, hard->node_count);
	if (index < hard->node_count &&
	    find_next_zero_bit(hard->nodes_used, hard->node_count,
			       index + 1) < hard->node_count)
		set_bit(index, hard->nodes_used);
	else
		index = hard->node_count;
	spin_unlock_irqrestore(&hard->lock, flags);

	if (index >= hard->node_count) {
		rk_mpp_rkvdec2_hard_ccu_release(job);
		return -ENOSPC;
	}

	rk_mpp_job_resources(job)->rkvdec_link_index = index;
	rk_mpp_job_resources(job)->rkvdec_link_vaddr = (u8 *)hard->nodes +
		index * hard->node_size;
	rk_mpp_job_resources(job)->rkvdec_link_iova = hard->nodes_iova +
		index * hard->node_size;
	rk_mpp_job_resources(job)->rkvdec_link_active = true;

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_fill_ccu_descriptor(struct rk_mpp_job *job,
							u32 core_work)
{
	if (!rk_mpp_job_resources(job)->rkvdec_link_active ||
	    !rk_mpp_job_resources(job)->rkvdec_ccu)
		return -EINVAL;
	if (!core_work)
		return -EINVAL;

	rk_mpp_job_resources(job)->rkvdec_ccu_core_work = core_work;
	rk_mpp_job_resources(job)->rkvdec_ccu_cfg_addr =
		lower_32_bits(rk_mpp_job_resources(job)->rkvdec_link_iova);
	rk_mpp_job_resources(job)->rkvdec_ccu_link_mode = RK_MPP_RKVDEC_LINK_ADD_CFG_NUM;
	rk_mpp_job_resources(job)->rkvdec_ccu_ctrl = RK_MPP_RKVDEC_CCU_AUTOGATE;
	rk_mpp_job_resources(job)->rkvdec_ccu_work = RK_MPP_RKVDEC_CCU_WORK_EN;
	rk_mpp_job_resources(job)->rkvdec_ccu_cfg_done = RK_MPP_RKVDEC_CCU_CFG_DONE;
	rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid = true;

	return 0;
}

VISIBLE_IF_KUNIT void
rk_mpp_rkvdec2_write_ccu_doorbell(struct rk_mpp_job *job,
				  void __iomem *regs)
{
	/* Fault routing must see the software owner before hardware can fault. */
	WRITE_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started, true);
	/* Ensure descriptor and ownership writes land before CFG_DONE starts it. */
	wmb();
	writel(rk_mpp_job_resources(job)->rkvdec_ccu_cfg_done,
	       regs + RK_MPP_RKVDEC_CCU_CFG_DONE_BASE);
}

static int
rk_mpp_cluster_publish_ccu_job(struct rk_mpp_cluster *cluster,
			       struct rk_mpp_job *job, void __iomem *regs)
{
	int ret;

	lockdep_assert_held(&job->current_activation->selected_hw->run_lock);
	lockdep_assert_held(&rk_mpp_job_resources(job)->rkvdec_ccu->run_lock);

	ret = rk_mpp_cluster_add_ccu_job(cluster, job);
	if (ret)
		return ret;
	rk_mpp_hw_arm_watchdog(job->current_activation->selected_hw);
	rk_mpp_rkvdec2_write_ccu_doorbell(job, regs);

	return 0;
}

VISIBLE_IF_KUNIT int rk_mpp_rkvdec2_prepare_ccu_descriptor(struct rk_mpp_job *job)
{
	u32 core_work;
	int ret;

	if (!rk_mpp_job_resources(job)->rkvdec_ccu)
		return 0;
	if (!rk_mpp_rkvdec2_ccu_regs_ready(rk_mpp_job_resources(job)->rkvdec_ccu))
		return -EOPNOTSUPP;

	ret = rk_mpp_rkvdec2_ccu_core_mask(job->session->srv,
					   rk_mpp_job_resources(job)->rkvdec_ccu,
					   job->current_activation->selected_hw,
					   &core_work);
	if (ret)
		return ret;
	if (!core_work)
		core_work = job->current_activation->selected_hw ?
			job->current_activation->selected_hw->core_mask : 0;
	if (!core_work)
		return -ENODEV;

	return rk_mpp_rkvdec2_fill_ccu_descriptor(job, core_work);
}

int rk_mpp_rkvdec2_stage_link_table(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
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
					     rk_mpp_job_resources(job)->rkvdec_link_vaddr,
					     rk_mpp_job_resources(job)->rkvdec_link_iova,
					     next_iova);
	if (ret) {
		dev_dbg(hw->dev, "failed to stage rkvdec link table: %d\n", ret);
		rk_mpp_rkvdec2_hard_ccu_release(job);
		return ret;
	}

	ret = rk_mpp_rkvdec2_prepare_ccu_descriptor(job);
	if (ret) {
		dev_dbg(hw->dev, "failed to prepare rkvdec ccu descriptor: %d\n",
			ret);
		rk_mpp_rkvdec2_hard_ccu_release(job);
		return ret;
	}

	return 0;
}

static bool rk_mpp_rkvdec2_ccu_regs_ready(struct rk_mpp_hw *ccu)
{
	return ccu &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CTRL_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_LINK_MODE_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CFG_DONE_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_WORK_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_WORK_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_STA_BASE,
					 sizeof(u32)) &&
	       rk_mpp_hw_reg_range_valid(ccu, 0, RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE,
					 sizeof(u32));
}

static bool
rk_mpp_hw_active_retry_matches_locked(struct rk_mpp_hw *hw,
				      struct rk_mpp_job *job,
				      struct rk_mpp_activation *old)
{
	lockdep_assert_held(&job->session->lock);
	lockdep_assert_held(&hw->slot->lock);

	return old && old == READ_ONCE(job->current_activation) &&
	       rk_mpp_activation_ref_valid(&hw->slot->active) &&
	       old == hw->slot->active.activation &&
	       old->generation == hw->slot->active.generation &&
	       old->job == job && old->selected_hw == hw && old->generation &&
	       old->slot_state == RK_MPP_ACTIVATION_SLOTTED &&
	       old->transition_reason == RK_MPP_END_NONE;
}

VISIBLE_IF_KUNIT bool rk_mpp_hw_active_retry_ready(struct rk_mpp_hw *hw,
						   struct rk_mpp_job *job,
						   struct rk_mpp_activation *old)
{
	struct rk_mpp_session *session = job->session;
	unsigned long flags;
	bool ready;

	lockdep_assert_held(&hw->run_lock);
	mutex_lock(&session->lock);
	spin_lock_irqsave(&hw->slot->lock, flags);
	ready = rk_mpp_hw_active_retry_matches_locked(hw, job, old);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	mutex_unlock(&session->lock);

	return ready;
}

VISIBLE_IF_KUNIT bool
rk_mpp_hw_commit_active_retry(struct rk_mpp_hw *hw,
			      struct rk_mpp_job *job,
			      struct rk_mpp_activation *old,
			      struct rk_mpp_activation *successor,
			      const struct rk_mpp_cluster_recovery_result *group,
			      struct rk_mpp_activation_retry_token *token)
{
	struct rk_mpp_activation_ref successor_ref = {};
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	unsigned long ccu_flags;
	bool committed = false;
	bool put_hw = false;
	u64 generation;

	lockdep_assert_held(&hw->run_lock);
	mutex_lock(&session->lock);
	if (WARN_ON_ONCE(!ccu || ccu == hw))
		goto unlock_session;
	/*
	 * Coordinator list walkers resolve the job's current activation while
	 * holding the chain's lock.  Hold that lock across the resource/current handoff
	 * so they observe either the complete predecessor or successor record.
	 */
	spin_lock_irqsave(&ccu->hard->lock, ccu_flags);
	spin_lock(&hw->slot->lock);
	if (!rk_mpp_hw_active_retry_matches_locked(hw, job, old) ||
	    !successor || successor->job != job || !group || !token ||
	    !rk_mpp_activation_ref_empty(&token->ref) || !group->quiesced ||
	    !group->reusable || successor->selected_hw ||
	    !list_empty(&successor->job_link) ||
	    successor->slot_state != RK_MPP_ACTIVATION_UNINSTALLED ||
	    old->resource_state != RK_MPP_ACTIVATION_RESOURCES_OWNED ||
	    successor->resource_state != RK_MPP_ACTIVATION_RESOURCES_PRISTINE ||
	    memchr_inv(&successor->resources, 0,
		       sizeof(successor->resources)) ||
	    successor->transition_reason != RK_MPP_END_NONE ||
	    successor->generation || successor->watchdog_deadline ||
	    successor->watchdog_deadline_valid ||
	    !rk_mpp_activation_closure_pristine(old) ||
	    !rk_mpp_activation_closure_pristine(successor))
		goto unlock;

	rk_mpp_hw_get(hw);
	successor->selected_hw = hw;
	generation = rk_mpp_activation_install_locked(hw, successor);
	if (!generation)
		goto rollback_hw;
	if (!rk_mpp_activation_ref_get(&successor_ref, successor))
		goto rollback_install;
	if (!rk_mpp_activation_ref_move(&token->ref, &hw->slot->active))
		goto rollback_successor_ref;
	if (!rk_mpp_activation_ref_move(&hw->slot->active, &successor_ref)) {
		WARN_ON_ONCE(!rk_mpp_activation_ref_move(&hw->slot->active,
							 &token->ref));
		goto rollback_successor_ref;
	}

	old->closure.group.result = *group;
	old->closure.group.status = 0;
	old->closure.group.valid = true;
	old->closure.state = RK_MPP_ACTIVATION_CLOSURE_PENDING;
	old->slot_state = RK_MPP_ACTIVATION_SUPERSEDED;
	successor->resources = old->resources;
	memset(&old->resources, 0, sizeof(old->resources));
	old->resource_state = RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF;
	successor->resource_state = RK_MPP_ACTIVATION_RESOURCES_OWNED;
	old->transition_reason = RK_MPP_END_RETRY_REPLACED;
	list_add_tail(&successor->job_link, &job->activations);
	WRITE_ONCE(job->current_activation, successor);
	rk_mpp_hw_clear_irq_record_locked(hw);
	hw->slot->fault_pending = false;
	hw->slot->fault_generation = 0;
	committed = true;
	goto unlock;

rollback_successor_ref:
	WARN_ON_ONCE(rk_mpp_activation_ref_empty(&successor_ref));
rollback_install:
	successor->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	successor->resource_state = RK_MPP_ACTIVATION_RESOURCES_PRISTINE;
	successor->transition_reason = RK_MPP_END_NONE;
	successor->generation = 0;
	successor->watchdog_deadline = 0;
	successor->watchdog_deadline_valid = false;
rollback_hw:
	successor->selected_hw = NULL;
	put_hw = true;
unlock:
	spin_unlock(&hw->slot->lock);
	spin_unlock_irqrestore(&ccu->hard->lock, ccu_flags);
unlock_session:
	mutex_unlock(&session->lock);
	if (!rk_mpp_activation_ref_empty(&successor_ref))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&successor_ref));
	if (put_hw)
		rk_mpp_hw_put(hw);

	return committed;
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_finish_retry_locked(struct rk_mpp_hw *hw,
				      struct rk_mpp_activation_retry_token *token,
				      int status,
				      const struct rk_mpp_cluster_recovery_result *core)
{
	struct rk_mpp_activation *old = token ? token->ref.activation : NULL;
	struct rk_mpp_job *job = old ? old->job : NULL;

	lockdep_assert_held(&hw->slot->lock);
	if (!job || !core || !rk_mpp_activation_ref_valid(&token->ref) ||
	    old->generation != token->ref.generation ||
	    old->selected_hw != hw || list_empty(&old->job_link) ||
	    old == READ_ONCE(job->current_activation) ||
	    old == rk_mpp_hw_active_activation_locked(hw) ||
	    old->slot_state != RK_MPP_ACTIVATION_SUPERSEDED ||
	    old->transition_reason != RK_MPP_END_RETRY_REPLACED ||
	    old->closure.state != RK_MPP_ACTIVATION_CLOSURE_PENDING ||
	    !old->closure.group.valid || old->closure.group.status ||
	    !old->closure.group.result.quiesced ||
	    !old->closure.group.result.reusable || old->closure.core.valid)
		return false;

	old->closure.core.result = *core;
	old->closure.core.status = status;
	old->closure.core.valid = true;
	old->closure.state = RK_MPP_ACTIVATION_CLOSURE_RETIRED;

	return true;
}

static bool
rk_mpp_activation_retry_quarantine(struct rk_mpp_hw *hw,
				   struct rk_mpp_activation_retry_token *token,
				   int status,
				   const struct rk_mpp_cluster_recovery_result *core)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	int error = status ?: -EUCLEAN;

	lockdep_assert_held(&hw->run_lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	job = activation->job;
	ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	if (ccu)
		lockdep_assert_held(&ccu->ccu_recovery_lock);

	mutex_lock(&srv->quarantine_lock);
	spin_lock_irqsave(&hw->slot->lock, flags);
	if (core && !activation->closure.core.valid) {
		activation->closure.core.result = *core;
		activation->closure.core.status = status;
		activation->closure.core.valid = true;
	}
	rk_mpp_activation_quarantine_locked(srv, &token->ref,
					    RK_MPP_END_RETRY_REPLACED);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	mutex_unlock(&srv->quarantine_lock);

	rk_mpp_hw_fail(hw, error);
	if (ccu && ccu != hw)
		rk_mpp_hw_fail(ccu, error);

	return true;
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_finish_retry(struct rk_mpp_hw *hw,
			       struct rk_mpp_activation_retry_token *token,
			       int status,
			       const struct rk_mpp_cluster_recovery_result *core)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *selected_hw = NULL;
	unsigned long flags;
	bool finished;

	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	session = activation->job->session;
	lockdep_assert_held(&hw->run_lock);
	mutex_lock(&session->lock);
	spin_lock_irqsave(&hw->slot->lock, flags);
	finished = rk_mpp_activation_finish_retry_locked(hw, token, status,
							 core);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	if (finished)
		finished = rk_mpp_activation_take_selected_hw_locked(activation, hw,
								     &selected_hw);
	mutex_unlock(&session->lock);
	if (finished) {
		rk_mpp_hw_put(selected_hw);
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&token->ref));
		return true;
	}
	WARN_ON_ONCE(!rk_mpp_activation_retry_quarantine(hw, token, status,
							 core));

	return false;
}

static int
rk_mpp_cluster_dma_set_add(struct rk_mpp_cluster_dma_set *set,
			   struct rk_mpp_hw *hw)
{
	struct rk_mpp_dma_group *group = READ_ONCE(hw->iommu.group);
	struct iommu_domain *domain = READ_ONCE(hw->iommu.domain);
	u32 i;

	if (!domain)
		return group ? -EXDEV : 0;
	if (!group || READ_ONCE(group->dma_domain) != domain)
		return -EXDEV;

	for (i = 0; i < set->count; i++) {
		if (set->groups[i] != group)
			continue;
		if (set->owners[i]->iommu.provider != hw->iommu.provider)
			return -EXDEV;
		return 0;
	}
	if (WARN_ON_ONCE(set->count >= ARRAY_SIZE(set->groups)))
		return -E2BIG;

	set->groups[set->count] = group;
	set->owners[set->count] = hw;
	set->count++;

	return 0;
}

VISIBLE_IF_KUNIT int
rk_mpp_cluster_collect_dma(const struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_dma_set *set)
{
	int ret;
	u32 i;

	lockdep_assert_held(&request->ccu->ccu_recovery_lock);
	lockdep_assert_held(&request->ccu->run_lock);
	memset(set, 0, sizeof(*set));

	ret = rk_mpp_cluster_dma_set_add(set, request->ccu);
	if (ret)
		return ret;
	for (i = 0; i < request->count; i++) {
		ret = rk_mpp_cluster_dma_set_add(set, request->cores[i].hw);
		if (ret)
			return ret;
	}

	return 0;
}

/*
 * Refresh every reset participant attached to @group. The members share one
 * domain, but each one's MMU was reset with its own core and has to be
 * reprogrammed individually; refreshing the group owner alone leaves its
 * siblings without translation. The group still counts as one refresh.
 */
static int
rk_mpp_cluster_refresh_dma_group(const struct rk_mpp_cluster_reset_request *request,
				 const struct rk_mpp_dma_group *group,
				 struct rk_mpp_hw *owner,
				 struct rk_mpp_hw **failed_hw)
{
	int ret;
	u32 i;

	lockdep_assert_held(&owner->srv->dma_group_lock);
	ret = __rk_mpp_hw_refresh_iommu(owner, owner->srv, true);
	if (ret) {
		*failed_hw = owner;
		return ret;
	}
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_hw *hw = request->cores[i].hw;

		if (hw == owner || READ_ONCE(hw->iommu.group) != group)
			continue;
		ret = __rk_mpp_hw_refresh_iommu(hw, NULL, true);
		if (ret) {
			*failed_hw = hw;
			return ret;
		}
	}

	return 0;
}

VISIBLE_IF_KUNIT int
rk_mpp_cluster_refresh_dma(const struct rk_mpp_cluster_reset_request *request,
			   const struct rk_mpp_cluster_dma_set *set,
			   struct rk_mpp_cluster_recovery_result *result,
			   struct rk_mpp_hw **failed_hw)
{
	u32 i;

	lockdep_assert_held(&request->ccu->ccu_recovery_lock);
	lockdep_assert_held(&request->ccu->run_lock);
	*failed_hw = NULL;

	for (i = 0; i < set->count; i++) {
		struct rk_mpp_dma_group *group = set->groups[i];
		struct rk_mpp_hw *owner = set->owners[i];
		int ret;

		mutex_lock(&owner->srv->dma_group_lock);
		if (READ_ONCE(owner->iommu.group) != group ||
		    READ_ONCE(owner->iommu.domain) !=
			    READ_ONCE(group->dma_domain) ||
		    READ_ONCE(group->isolated) ||
		    READ_ONCE(owner->power.terminally_stopped) ||
		    READ_ONCE(owner->power.terminally_drained)) {
			mutex_unlock(&owner->srv->dma_group_lock);
			*failed_hw = owner;
			return -EIO;
		}
		if (owner->dev &&
		    iommu_get_domain_for_dev(owner->dev) != group->dma_domain) {
			mutex_unlock(&owner->srv->dma_group_lock);
			*failed_hw = owner;
			return -EBUSY;
		}

		ret = rk_mpp_cluster_refresh_dma_group(request, group, owner,
						       failed_hw);
		mutex_unlock(&owner->srv->dma_group_lock);
		if (ret)
			return ret;
		result->dma_group_refresh_count++;
	}

	return 0;
}

VISIBLE_IF_KUNIT u32
rk_mpp_cluster_isolated_dma_count(const struct rk_mpp_cluster_dma_set *set)
{
	u32 count = 0;
	u32 i;

	for (i = 0; i < set->count; i++) {
		if (READ_ONCE(set->groups[i]->isolated))
			count++;
	}

	return count;
}

static bool
rk_mpp_cluster_reset_usable(const struct rk_mpp_cluster_reset_request *request)
{
	u32 i;

	if (!rk_mpp_hw_usable(request->ccu))
		return false;
	for (i = 0; i < request->count; i++) {
		if (!rk_mpp_hw_usable(request->cores[i].hw))
			return false;
	}

	return true;
}

int rk_mpp_cluster_start_ccu_job(struct rk_mpp_job *job)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *hw = job->current_activation->selected_hw;
	struct rk_mpp_hw *ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	struct rk_mpp_cluster *cluster = ccu ? READ_ONCE(ccu->admit.cluster) : NULL;
	void __iomem *ccu_regs;
	u32 ccu_en;
	u32 i;
	bool add_mode;
	bool ccu_powered_now = false;
	bool cores_powered_now = false;
	int ret;

	ret = rk_mpp_cluster_validate_job(cluster, job);
	if (ret)
		return ret;
	if (!rk_mpp_job_resources(job)->rkvdec_ccu_desc_valid ||
	    !rk_mpp_job_resources(job)->rkvdec_link_active)
		return -EOPNOTSUPP;
	if (!rk_mpp_rkvdec2_link_regs_ready(hw, link_info) ||
	    !rk_mpp_rkvdec2_ccu_regs_ready(ccu))
		return -EOPNOTSUPP;
	if (!rk_mpp_job_resources(job)->rkvdec_ccu_core_work)
		return -EINVAL;

	lockdep_assert_held(&ccu->ccu_recovery_lock);

	ret = rk_mpp_rkvdec2_acquire_ccu_power(job, ccu, &ccu_powered_now);
	if (ret)
		return ret;

	if (!rk_mpp_hw_usable(ccu) || !rk_mpp_hw_usable(hw) ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_power_off;
	}

	ccu_regs = ccu->regs[0];
	mutex_lock(&ccu->run_lock);
	if (!rk_mpp_hw_usable(ccu) || !rk_mpp_hw_usable(hw) ||
	    READ_ONCE(job->canceled)) {
		ret = READ_ONCE(job->canceled) ? -ECANCELED : -ENODEV;
		goto err_unlock_ccu;
	}
	ccu_en = readl_relaxed(ccu_regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	add_mode = ccu_en && rk_mpp_hard_ccu_has_jobs(ccu);
	if (ccu_en && !add_mode) {
		ret = -EBUSY;
		goto err_unlock_ccu;
	}

	if (!add_mode) {
		if (!rk_mpp_cluster_power_lease_core_count(job)) {
			ret = rk_mpp_cluster_power_lease_acquire(job,
				rk_mpp_job_resources(job)->rkvdec_ccu_core_work);
			if (ret)
				goto err_unlock_ccu;
			cores_powered_now = true;
		}

		rk_mpp_rkvdec2_configure_cache(hw);
		rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
		for (i = 0; i < rk_mpp_cluster_power_lease_core_count(job); i++) {
			struct rk_mpp_hw *core =
				rk_mpp_cluster_power_lease_core(job, i);

			if (core == hw)
				continue;
			rk_mpp_rkvdec2_configure_cache(core);
			rk_mpp_rkvdec2_prepare_core_for_ccu(core);
		}

		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_core_work,
			       ccu_regs + RK_MPP_RKVDEC_CCU_CORE_WORK_BASE);
		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_ctrl,
			       ccu_regs + RK_MPP_RKVDEC_CCU_CTRL_BASE);
		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_cfg_addr,
			       ccu_regs + RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE);
		writel_relaxed(rk_mpp_job_resources(job)->rkvdec_ccu_work,
			       ccu_regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	}
	writel_relaxed(rk_mpp_rkvdec2_ccu_link_mode(job, add_mode),
		       ccu_regs + RK_MPP_RKVDEC_CCU_LINK_MODE_BASE);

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
	if (!add_mode) {
		ret = rk_mpp_cluster_publish_register_leases(job);
		if (ret)
			goto err_unlock_ccu;
	}

	ret = rk_mpp_cluster_publish_ccu_job(cluster, job, ccu_regs);
	if (ret)
		goto err_unlock_ccu;
	rk_mpp_count_started_core(job);
	mutex_unlock(&ccu->run_lock);

	return 0;

err_unlock_ccu:
	mutex_unlock(&ccu->run_lock);
err_power_off:
	if (cores_powered_now)
		rk_mpp_cluster_power_lease_release(job);
	if (ccu_powered_now)
		rk_mpp_rkvdec2_release_ccu_power(job, ccu);
	return ret;
}

static int rk_mpp_rkvdec2_restart_ccu_job(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	int ret;

	if (!hw)
		return -EINVAL;
	if (!mutex_trylock(&hw->run_lock)) {
		ret = -EBUSY;
		goto out_put;
	}
	if (!READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started) ||
	    !rk_mpp_job_resources(job)->rkvdec_ccu) {
		ret = -EINVAL;
		goto out_unlock;
	}
	if (!rk_mpp_hw_active_job_is(hw, job)) {
		ret = -ENOENT;
		goto out_unlock;
	}

	rk_mpp_hw_disarm_watchdog(hw);
	ret = rk_mpp_cluster_start_ccu_job(job);

out_unlock:
	mutex_unlock(&hw->run_lock);
out_put:
	rk_mpp_hw_put(hw);
	return ret;
}

static int
rk_mpp_rkvdec2_prepare_ccu_retry_job(struct rk_mpp_job *job,
				     struct rk_mpp_activation *successor,
				     const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	struct rk_mpp_activation *old;
	struct rk_mpp_activation_retry_token token = {};
	struct rk_mpp_cluster_recovery_result recovery;
	bool irq_disabled;
	int ret = 0;

	if (!hw)
		return -EINVAL;
	/*
	 * recovery_lock is held by every caller. Do not synchronously wait for
	 * a threaded hard-CCU IRQ that can itself be waiting on that mutex.
	 */
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	if (!mutex_trylock(&hw->run_lock)) {
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		ret = -EBUSY;
		goto out_put;
	}
	if (!READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started) ||
	    !rk_mpp_job_resources(job)->rkvdec_ccu) {
		ret = -EINVAL;
		goto out_unlock;
	}
	mutex_lock(&job->session->lock);
	old = READ_ONCE(job->current_activation);
	mutex_unlock(&job->session->lock);
	if (!rk_mpp_hw_active_retry_ready(hw, job, old)) {
		ret = -ENOENT;
		goto out_unlock;
	}
	if (!rk_mpp_hw_commit_active_retry(hw, job, old, successor, group,
					   &token)) {
		ret = -EAGAIN;
		goto out_unlock;
	}

	rk_mpp_hw_disarm_watchdog(hw);
	ret = rk_mpp_hw_stop_and_recover(hw, job, &recovery);
	if (!rk_mpp_activation_finish_retry(hw, &token, ret, &recovery)) {
		ret = ret ?: -EUCLEAN;
		goto out_unlock;
	}
	if (ret)
		goto out_unlock;
	if (!recovery.quiesced || !recovery.reusable) {
		ret = -EIO;
		goto out_unlock;
	}

out_unlock:
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
out_put:
	rk_mpp_hw_put(hw);
	return ret;
}

int
rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(struct rk_mpp_hw *ccu,
					   const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->admit.cluster);
	struct rk_mpp_activation **successors;
	struct rk_mpp_job **jobs;
	u32 count;
	u32 i;
	int ret;

	if (!group || !group->quiesced || !group->reusable)
		return -EINVAL;
	ret = rk_mpp_cluster_collect_unfinished_jobs(cluster, ccu,
						     &jobs, &count);
	if (ret || !count)
		return ret;
	successors = kcalloc(count, sizeof(*successors), GFP_KERNEL);
	if (!successors) {
		ret = -ENOMEM;
		goto out_put_jobs;
	}
	for (i = 0; i < count; i++) {
		successors[i] = rk_mpp_activation_alloc_successor(jobs[i]);
		if (!successors[i]) {
			ret = -ENOMEM;
			goto out_free_successors;
		}
	}

	for (i = 0; i < count; i++) {
		struct rk_mpp_activation *successor = successors[i];

		ret = rk_mpp_rkvdec2_prepare_ccu_retry_job(jobs[i], successor, group);
		if (!list_empty(&successor->job_link))
			successors[i] = NULL;
		if (ret)
			goto out_free_successors;
	}

	for (i = 0; i < count; i++) {
		ret = rk_mpp_rkvdec2_restart_ccu_job(jobs[i]);
		if (ret)
			break;
	}

out_free_successors:
	for (i = 0; i < count; i++)
		rk_mpp_activation_free_unpublished(successors[i]);
	kfree(successors);
out_put_jobs:
	for (i = 0; i < count; i++)
		rk_mpp_job_put(jobs[i]);
	kfree(jobs);

	return ret ?: (int)count;
}

u32 rk_mpp_rkvdec2_drain_ccu_done_jobs(struct rk_mpp_hw *ccu)
{
	const struct rk_mpp_rkvdec2_link_info *link_info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->admit.cluster);
	u32 completed = 0;

	while ((job = rk_mpp_cluster_first_done_job(cluster, ccu))) {
		struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
		struct rk_mpp_activation_claim_token claim = {};
		struct rk_mpp_cluster_recovery_result ccu_recovery;
		struct rk_mpp_cluster_recovery_result recovery;
		enum rk_mpp_activation_terminal_observation observation =
			RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED;
		bool bus_idle_checked = false;
		bool ccu_error;
		bool finished;
		bool quarantined;
		void *link_vaddr;
		u32 completed_status;
		u32 irq_status = 0;
		int bus_idle_status;
		int reset_ret = 0;
		int stop_ret = 0;
		int ret;

		if (!hw || !READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started)) {
			rk_mpp_hw_put(hw);
			rk_mpp_job_put(job);
			break;
		}
		mutex_lock(&hw->run_lock);

		if (!rk_mpp_hw_take_active_if(hw, job, &irq_status, &claim)) {
			mutex_unlock(&hw->run_lock);
			rk_mpp_hw_put(hw);
			rk_mpp_job_put(job);
			break;
		}

		rk_mpp_hw_disarm_watchdog(hw);
		link_vaddr = rk_mpp_job_resources(job)->rkvdec_link_vaddr;
		completed_status = rk_mpp_rkvdec2_link_table_irq_status(link_info,
									link_vaddr, irq_status);
		ret = rk_mpp_rkvdec2_read_ccu_link_table(job, link_info,
							 irq_status);
		if (!ret &&
		    job->reg_result.regions[0].reg_words >
			RK_MPP_RKVDEC_LINK_STATUS_WORD)
			completed_status =
				job->reg_result.regions[0].regs[
					RK_MPP_RKVDEC_LINK_STATUS_WORD];
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_IRQ, ret,
					completed_status, 0);
		ccu_error = !!(completed_status & link_info->err_mask);
		if (ccu_error)
			stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (stop_ret) {
			/*
			 * The descriptor may still be DMA-visible. Transfer the
			 * detached active reference back to the slot and retain
			 * every resource that makes that descriptor valid.
			 */
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim, false,
							stop_ret, 0, NULL, stop_ret,
							&ccu_recovery);
			mutex_unlock(&hw->run_lock);
			rk_mpp_job_put(job);
			rk_mpp_hw_put(hw);
			break;
		}

		if (ccu_error)
			reset_ret =
				rk_mpp_hw_stop_and_recover(hw, job, &recovery);
		if (!ret)
			ret = stop_ret ?: reset_ret;
		if (ccu_error &&
		    WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, ccu,
								    &claim,
								       reset_ret,
								       &recovery,
								       stop_ret,
								       &ccu_recovery))) {
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim, false,
							-EUCLEAN, reset_ret, &recovery,
							stop_ret, &ccu_recovery);
			mutex_unlock(&hw->run_lock);
			rk_mpp_job_put(job);
			rk_mpp_hw_put(hw);
			break;
		}
		/*
		 * The CCU can run a descriptor on a core other than its
		 * software owner. Preserve the owner's advisory BUS_IDLE result
		 * as observation data; it is not cross-core quiescence proof.
		 */
		bus_idle_status =
			rk_mpp_rkvdec2_wait_bus_idle(hw, &bus_idle_checked);
		finished = ccu_error ||
			rk_mpp_activation_finish_observed_terminal(hw, ccu, &claim,
								   observation, completed_status,
				bus_idle_checked, bus_idle_status);
		if (WARN_ON_ONCE(!finished)) {
			quarantined =
				rk_mpp_activation_claim_quarantine(hw, ccu, &claim,
								   -EUCLEAN,
					0, NULL, 0, NULL);
			WARN_ON_ONCE(!quarantined);
			mutex_unlock(&hw->run_lock);
			rk_mpp_job_put(job);
			rk_mpp_hw_put(hw);
			break;
		}
		rk_mpp_hw_power_off(hw);
		WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, ret));
		mutex_unlock(&hw->run_lock);
		rk_mpp_job_put(job);
		completed++;
		if (ccu_error)
			rk_mpp_hw_abort_ccu_active_dependents(ccu, hw, -EIO,
							      &ccu_recovery);
		rk_mpp_hw_put(hw);
		if (ccu_error)
			break;
	}

	return completed;
}

VISIBLE_IF_KUNIT u32 rk_mpp_rkvdec2_stop_command(u32 core_work)
{
	u32 low = core_work & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;

	return low | (low << 16);
}

static bool
rk_mpp_rkvdec2_add_stop_core(struct rk_mpp_rkvdec2_stop_core *cores,
			     u32 *count, struct rk_mpp_hw *hw)
{
	u32 i;

	if (!hw)
		return true;
	for (i = 0; i < *count; i++) {
		if (cores[i].hw == hw)
			return true;
	}
	if (WARN_ON_ONCE(*count >= RK_MPP_RKVDEC_MAX_CCU_CORES))
		return false;

	rk_mpp_hw_get(hw);
	cores[*count].hw = hw;
	(*count)++;
	return true;
}

static bool
rk_mpp_cluster_collect_stop_cores(struct rk_mpp_cluster *cluster,
				  struct rk_mpp_hw *ccu,
				  struct rk_mpp_rkvdec2_stop_core *cores,
				  u32 *count, u32 *core_work)
{
	struct rk_mpp_job *job;
	unsigned long flags;
	bool complete = true;
	u32 i;

	*count = 0;
	*core_work = 0;
	if (WARN_ON_ONCE(rk_mpp_cluster_validate_ccu(cluster, ccu)))
		return false;
	spin_lock_irqsave(&ccu->hard->lock, flags);
	list_for_each_entry(job, &ccu->hard->jobs, rkvdec_ccu_node) {
		*core_work |= rk_mpp_job_resources(job)->rkvdec_ccu_core_work;
		complete &= rk_mpp_rkvdec2_add_stop_core(cores, count,
							 job->current_activation->selected_hw);
		for (i = 0; i < rk_mpp_cluster_power_lease_core_count(job); i++)
			complete &= rk_mpp_rkvdec2_add_stop_core(
				cores, count,
				rk_mpp_cluster_power_lease_core(job, i));
	}
	spin_unlock_irqrestore(&ccu->hard->lock, flags);

	return complete;
}

static int rk_mpp_rkvdec2_poll_reset_bus_idle(struct rk_mpp_hw *hw)
{
	void __iomem *debug;
	u32 value;

	if (atomic_read(&hw->power.count) <= 0 ||
	    !rk_mpp_hw_reg_range_valid(hw, 0,
				       RK_MPP_RKVDEC_DEBUG_INT_BASE,
				       sizeof(u32)))
		return -ENODEV;

	debug = hw->regs[0] + RK_MPP_RKVDEC_DEBUG_INT_BASE;
	return readl_poll_timeout(debug, value,
				  value & RK_MPP_RKVDEC_DEBUG_BUS_IDLE, 1,
				  RK_MPP_CCU_STOP_TIMEOUT_US);
}

int
rk_mpp_cluster_reset_valid_locked(struct rk_mpp_reset_domain *domain,
				  const struct rk_mpp_cluster_reset_request *request)
{
	struct rk_mpp_cluster *cluster;
	u32 i;

	lockdep_assert_held(&domain->lock);
	if (!request || !request->ccu || !request->cluster ||
	    !request->cores ||
	    request->count > RK_MPP_RKVDEC_MAX_CCU_CORES)
		return -EINVAL;

	lockdep_assert_held(&request->ccu->ccu_recovery_lock);
	lockdep_assert_held(&request->ccu->run_lock);
	cluster = READ_ONCE(request->ccu->admit.cluster);
	if (cluster != request->cluster ||
	    READ_ONCE(cluster->coordinator) != request->ccu ||
	    READ_ONCE(cluster->reset_domain) != domain ||
	    READ_ONCE(request->ccu->power.reset_domain) != domain ||
	    list_empty(&request->ccu->power.reset_domain_link))
		return -EXDEV;

	for (i = 0; i < request->count; i++) {
		struct rk_mpp_hw *hw = request->cores[i].hw;

		if (!hw || READ_ONCE(hw->admit.cluster) != cluster ||
		    READ_ONCE(hw->power.reset_domain) != domain ||
		    list_empty(&hw->power.reset_domain_link))
			return -EXDEV;
	}

	return 0;
}

/*
 * Own one physical HARD-CCU reset pulse. The caller keeps the existing
 * reference-pinned participant subset and order; the cluster only validates
 * those participants and the common reset authority. The domain mutex spans
 * reset writes and the single 10us delay. Register leases are revoked under
 * their raw spinlocks before the first reset write; logging, failure
 * publication, IOMMU isolation, and every other lock remain outside this
 * innermost sleepable leaf.
 */
VISIBLE_IF_KUNIT int
rk_mpp_cluster_reset_group(struct rk_mpp_cluster_reset_request *request,
			   struct rk_mpp_cluster_reset_result *result)
{
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_hw *ccu = request->ccu;
	bool ccu_pulse_active = false;
	int transaction_error = 0;
	u32 i;
	int ret;

	memset(result, 0, sizeof(*result));
	result->ccu_assert_ret = -ENODEV;
	ret = rk_mpp_reset_domain_begin(ccu, RK_MPP_RESET_DOMAIN_RESETTING,
					request);
	if (ret)
		return ret;

	domain = READ_ONCE(ccu->power.reset_domain);
	result->epoch = domain->reset_domain_epoch;
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_hw *hw = request->cores[i].hw;

		rk_mpp_hw_close_window(hw, result->epoch);
	}
	rk_mpp_hw_close_window(ccu, result->epoch);
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_rkvdec2_stop_core *core = &request->cores[i];
		struct rk_mpp_hw *hw = core->hw;

		core->reset_assert_ret = -ENODEV;
		core->reset_attempted = !READ_ONCE(hw->power.terminally_stopped);
		if (!core->reset_attempted)
			continue;
		if (hw->power.resets) {
			atomic_inc(&hw->srv->counters.reset_count);
			atomic_inc(&hw->power.reset_pulse_active);
			core->reset_pulse_active = true;
			core->reset_assert_ret = rk_mpp_reset_domain_assert(hw);
			core->reset_asserted = !core->reset_assert_ret;
		}
		if (core->reset_assert_ret && !transaction_error)
			transaction_error = core->reset_assert_ret;
	}

	if (ccu->power.resets) {
		atomic_inc(&ccu->srv->counters.reset_count);
		atomic_inc(&ccu->power.reset_pulse_active);
		ccu_pulse_active = true;
		result->ccu_assert_ret = rk_mpp_reset_domain_assert(ccu);
		result->ccu_reset_asserted = !result->ccu_assert_ret;
	}
	if (result->ccu_assert_ret && !transaction_error)
		transaction_error = result->ccu_assert_ret;

	fsleep(10);
	for (i = 0; i < request->count; i++) {
		struct rk_mpp_rkvdec2_stop_core *core = &request->cores[i];
		struct rk_mpp_hw *hw = core->hw;

		if (!core->reset_asserted ||
		    READ_ONCE(hw->power.terminally_stopped))
			continue;
		core->reset_deassert_ret = rk_mpp_reset_domain_deassert(hw);
		if (core->reset_deassert_ret && !transaction_error)
			transaction_error = core->reset_deassert_ret;
	}
	if (result->ccu_reset_asserted &&
	    !READ_ONCE(ccu->power.terminally_stopped)) {
		result->ccu_deassert_ret = rk_mpp_reset_domain_deassert(ccu);
		if (result->ccu_deassert_ret && !transaction_error)
			transaction_error = result->ccu_deassert_ret;
	}

	for (i = 0; i < request->count; i++) {
		struct rk_mpp_rkvdec2_stop_core *core = &request->cores[i];

		if (core->reset_pulse_active) {
			atomic_dec(&core->hw->power.reset_pulse_active);
			core->reset_pulse_active = false;
		}
	}
	if (ccu_pulse_active)
		atomic_dec(&ccu->power.reset_pulse_active);
	rk_mpp_reset_domain_finish(ccu, transaction_error);

	return 0;
}

/*
 * Stop one HARD-CCU chain and complete the reset's DMA disposition before
 * returning. The caller-pinned participants define the affected set; a zero
 * return proves cleanup-safe quiescence, while only result->reusable permits
 * descriptor resend or later admission through this recovery transaction.
 */
int
rk_mpp_rkvdec2_force_stop_ccu(struct rk_mpp_hw *ccu,
			      struct rk_mpp_cluster_recovery_result *result)
{
	struct rk_mpp_rkvdec2_stop_core cores[RK_MPP_RKVDEC_MAX_CCU_CORES] = {};
	struct rk_mpp_cluster_dma_set dma_set;
	struct rk_mpp_cluster_reset_request reset_request;
	struct rk_mpp_cluster_reset_result reset_result;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *refresh_failed_hw = NULL;
	void __iomem *regs;
	u32 core_command;
	u32 covered = 0;
	u32 core_work;
	u32 uncovered_work;
	u32 count;
	u32 value;
	u32 i;
	bool ccu_reset_asserted = false;
	bool collection_complete;
	bool coverage_failed;
	bool register_quiesced = false;
	bool reset_failed = false;
	bool reset_quiesced = false;
	bool terminal = false;
	int ccu_assert_ret = -ENODEV;
	int ccu_deassert_ret = 0;
	int dma_collect_ret = 0;
	int group_reset_ret;
	int refresh_ret = 0;
	int status_ret = -ENODEV;
	int terminal_ret = 0;
	int work_ret = -ENODEV;
	int error = -EIO;

	if (WARN_ON_ONCE(!result))
		return -EINVAL;
	rk_mpp_recovery_result_init(result);
	if (!ccu) {
		result->quiesced = true;
		result->reusable = true;
		return 0;
	}
	lockdep_assert_held(&ccu->ccu_recovery_lock);

	cluster = READ_ONCE(ccu->admit.cluster);
	if (rk_mpp_cluster_validate_ccu(cluster, ccu)) {
		result->reset_error = -EXDEV;
		return -EXDEV;
	}
	if (!rk_mpp_hard_ccu_has_jobs(ccu)) {
		result->quiesced = true;
		result->reusable = rk_mpp_hw_usable(ccu);
		return 0;
	}

	collection_complete =
		rk_mpp_cluster_collect_stop_cores(cluster, ccu, cores, &count,
						  &core_work);
	if (!collection_complete)
		terminal = true;
	for (i = 0; i < count; i++) {
		covered |= cores[i].hw->core_mask &
			   RK_MPP_RKVDEC_CCU_CORE_LOW_MASK;
	}
	uncovered_work = (core_work & RK_MPP_RKVDEC_CCU_CORE_LOW_MASK) &
			 ~covered;
	if (uncovered_work)
		terminal = true;
	coverage_failed = !collection_complete || uncovered_work;
	reset_request.cluster = cluster;
	reset_request.ccu = ccu;
	reset_request.cores = cores;
	reset_request.count = count;

	/*
	 * Once a previous terminal attempt drained coordinator power, MMIO is
	 * no longer safe. Recheck every descriptor-bearing core group and the
	 * coordinator power proof without touching registers. CCU-local state
	 * alone is never an aggregate proof for the shared chain.
	 */
	if (READ_ONCE(ccu->power.terminally_drained) ||
	    READ_ONCE(ccu->power.terminally_stopped)) {
		int ret;

		mutex_lock(&ccu->run_lock);
		dma_collect_ret =
			rk_mpp_cluster_collect_dma(&reset_request, &dma_set);
		mutex_unlock(&ccu->run_lock);
		result->dma_group_count = dma_set.count;
		result->refresh_error = dma_collect_ret;
		if (!collection_complete || uncovered_work)
			terminal_ret = -ENODEV;
		for (i = 0; i < count; i++) {
			ret = rk_mpp_hw_terminal_isolate(cores[i].hw);
			if (ret && !terminal_ret)
				terminal_ret = ret;
		}
		ret = rk_mpp_hw_terminal_isolate(ccu);
		if (ret && !terminal_ret)
			terminal_ret = ret;
		result->dma_group_isolation_count =
			rk_mpp_cluster_isolated_dma_count(&dma_set);
		if (!terminal_ret &&
		    result->dma_group_isolation_count != result->dma_group_count)
			terminal_ret = -EIO;
		result->isolation_error = terminal_ret;
		if (!terminal_ret)
			rk_mpp_recovery_result_terminal(result);
		for (i = 0; i < count; i++)
			rk_mpp_hw_put(cores[i].hw);

		return terminal_ret;
	}

	for (i = 0; i < count; i++) {
		cores[i].irq_disabled =
			rk_mpp_hw_disable_irq_nosync(cores[i].hw);
		rk_mpp_hw_synchronize_hardirq(cores[i].hw);
	}

	/*
	 * Core masks are hiword-update pairs. CORE_IDLE needs both the low
	 * values and their high write enables, while CORE_STA reports the low
	 * status bits. Include every pinned core even if a damaged descriptor
	 */
	core_command = rk_mpp_rkvdec2_stop_command(core_work | covered);

	mutex_lock(&ccu->run_lock);
	if (rk_mpp_rkvdec2_ccu_regs_ready(ccu) && core_command) {
		regs = ccu->regs[0];
		writel(core_command,
		       regs + RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE);
		writel(0, regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
		work_ret = readl_poll_timeout(
			regs + RK_MPP_RKVDEC_CCU_WORK_BASE, value,
			!(value & RK_MPP_RKVDEC_CCU_WORK_EN), 1,
			RK_MPP_CCU_STOP_TIMEOUT_US);
		status_ret = readl_poll_timeout(
			regs + RK_MPP_RKVDEC_CCU_CORE_STA_BASE, value,
			!(value & (core_command &
				   RK_MPP_RKVDEC_CCU_CORE_LOW_MASK)),
			1, RK_MPP_CCU_STOP_TIMEOUT_US);
		register_quiesced = !work_ret && !status_ret;
	}

	/*
	 * The coordinator reset does not reset decoder cores. Assert every
	 * involved core reset independently; BUS_IDLE is an additional proof,
	 * not a substitute for resetting a core that should be reusable. Poll
	 * every participant before beginning the indivisible physical pulse.
	 */
	for (i = 0; i < count; i++) {
		struct rk_mpp_hw *hw = cores[i].hw;

		if (READ_ONCE(hw->power.terminally_stopped))
			continue;
		cores[i].bus_ret = rk_mpp_rkvdec2_poll_reset_bus_idle(hw);
	}

	dma_collect_ret =
		rk_mpp_cluster_collect_dma(&reset_request, &dma_set);
	result->dma_group_count = dma_set.count;
	if (dma_collect_ret) {
		result->refresh_error = dma_collect_ret;
		error = dma_collect_ret;
		terminal = true;
	}
	group_reset_ret =
		rk_mpp_cluster_reset_group(&reset_request, &reset_result);
	if (group_reset_ret) {
		ccu_assert_ret = group_reset_ret;
		result->reset_error = group_reset_ret;
		error = group_reset_ret;
		reset_failed = true;
		for (i = 0; i < count; i++) {
			struct rk_mpp_hw *hw = cores[i].hw;

			if (!READ_ONCE(hw->power.terminally_stopped))
				rk_mpp_hw_fail(hw, group_reset_ret);
		}
		rk_mpp_hw_fail(ccu, group_reset_ret);
		terminal = true;
	} else {
		ccu_assert_ret = reset_result.ccu_assert_ret;
		ccu_deassert_ret = reset_result.ccu_deassert_ret;
		ccu_reset_asserted = reset_result.ccu_reset_asserted;
		result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
		result->reset_epoch = reset_result.epoch;
	}

	for (i = 0; !group_reset_ret && i < count; i++) {
		struct rk_mpp_hw *hw = cores[i].hw;
		int reset_ret = cores[i].reset_assert_ret;

		if (cores[i].reset_attempted && reset_ret) {
			/*
			 * BUS_IDLE can prove current quiescence, but without a
			 * successful reset future reuse is unsafe. Poison the
			 * core; the group-wide isolation below is the terminal
			 * DMA proof.
			 */
			error = reset_ret != -ENODEV ? reset_ret :
				cores[i].bus_ret ?: -EOPNOTSUPP;
			if (!result->reset_error)
				result->reset_error = error;
			rk_mpp_hw_fail(hw, error);
			terminal = true;
			reset_failed = true;
		}
	}

	if (!group_reset_ret && ccu_assert_ret) {
		error = ccu_assert_ret != -ENODEV ? ccu_assert_ret :
			work_ret ?: status_ret ?: -EOPNOTSUPP;
		if (!result->reset_error)
			result->reset_error = error;
		rk_mpp_hw_fail(ccu, error);
		terminal = true;
		reset_failed = true;
	}

	for (i = 0; !group_reset_ret && i < count; i++) {
		struct rk_mpp_hw *hw = cores[i].hw;
		int ret = cores[i].reset_deassert_ret;

		if (ret) {
			error = ret;
			if (!result->reset_error)
				result->reset_error = ret;
			rk_mpp_hw_fail(hw, ret);
			terminal = true;
			reset_failed = true;
		}
	}
	if (!group_reset_ret && ccu_deassert_ret) {
		error = ccu_deassert_ret;
		if (!result->reset_error)
			result->reset_error = ccu_deassert_ret;
		rk_mpp_hw_fail(ccu, ccu_deassert_ret);
		terminal = true;
		reset_failed = true;
	}
	if (reset_failed && !result->reset_error)
		result->reset_error = error;
	reset_quiesced = !coverage_failed && !reset_failed;
	result->quiesced = reset_quiesced;

	if (!terminal) {
		refresh_ret =
			rk_mpp_cluster_refresh_dma(&reset_request, &dma_set,
						   result, &refresh_failed_hw);
		if (refresh_ret) {
			result->refresh_error = refresh_ret;
			error = refresh_ret;
			if (refresh_failed_hw)
				rk_mpp_hw_fail(refresh_failed_hw, refresh_ret);
			terminal = true;
		}
	}

	if (terminal) {
		int ret;

		/*
		 * An empty domain is attached per complete decoder IOMMU group,
		 * permanently blocking every known DMA client before descriptors
		 * can be released. Drain core power references first so the CCU's
		 * shared genpd can turn off when it has no IOMMU of its own.
		 */
		if (!READ_ONCE(ccu->admit.failed))
			rk_mpp_hw_fail(ccu, error);
		for (i = 0; i < count; i++) {
			ret = rk_mpp_hw_terminal_isolate(cores[i].hw);
			if (ret && !terminal_ret)
				terminal_ret = ret;
		}
		ret = rk_mpp_hw_terminal_isolate(ccu);
		if (ret && !terminal_ret)
			terminal_ret = ret;
		result->dma_group_isolation_count =
			rk_mpp_cluster_isolated_dma_count(&dma_set);
		if (uncovered_work && !register_quiesced && !terminal_ret)
			terminal_ret = -ENODEV;
		if (!terminal_ret &&
		    result->dma_group_isolation_count != result->dma_group_count)
			terminal_ret = -EIO;
		result->isolation_error = terminal_ret;
		if (!terminal_ret)
			rk_mpp_recovery_result_terminal(result);
		dev_err_ratelimited(
			ccu->dev,
			"CCU recovery used terminal isolation (work %d status %d assert %d deassert %d isolate %d)\n",
			work_ret, status_ret, ccu_assert_ret, ccu_deassert_ret,
			terminal_ret);
	}
	if (!terminal)
		result->reusable = result->quiesced &&
			result->dma_group_refresh_count ==
				result->dma_group_count &&
			rk_mpp_cluster_reset_usable(&reset_request);
	mutex_unlock(&ccu->run_lock);

	for (i = 0; i < count; i++) {
		rk_mpp_hw_enable_irq(cores[i].hw, cores[i].irq_disabled);
		rk_mpp_hw_put(cores[i].hw);
	}

	WARN_ON_ONCE(!result->quiesced && !terminal && !register_quiesced &&
		     !ccu_reset_asserted && !count);
	if (terminal_ret && reset_quiesced)
		return 0;

	return terminal_ret;
}

static u32
rk_mpp_hw_collect_ccu_dependents(struct rk_mpp_hw *ccu,
				 struct rk_mpp_hw **deps, u32 capacity)
{
	struct rk_mpp_service *srv = ccu->srv;
	struct rk_mpp_hw *hw;
	u32 count = 0;

	if (WARN_ON_ONCE(!srv))
		return 0;

	/*
	 * Core identity allocation limits each hardware type to this fixed
	 * capacity, while CCU compatibility validation prevents unlike types
	 * from sharing a CCU node.  Snapshot references into the caller's
	 * bounded stack array so recovery remains available under memory
	 * pressure.  Abort/completion work must run after dropping hw_lock.
	 */
	mutex_lock(&srv->hw_lock);
	list_for_each_entry(hw, &srv->hw_list, admit.link) {
		if (!hw->admit.online || hw->ccu_node != ccu->dev->of_node)
			continue;
		if (WARN_ON_ONCE(count >= capacity))
			break;

		rk_mpp_hw_get(hw);
		deps[count++] = hw;
	}
	mutex_unlock(&srv->hw_lock);

	return count;
}

int
rk_mpp_hw_abort_ccu_dependents(struct rk_mpp_hw *ccu,
			       const struct rk_mpp_cluster_recovery_result *group,
			       int result,
			       enum rk_mpp_end_reason reason)
{
	struct rk_mpp_hw *deps[RK_MPP_CORE_COUNTER_COUNT];
	u32 count;
	u32 i;
	int ret = 0;

	lockdep_assert_held(&ccu->ccu_recovery_lock);
	count = rk_mpp_hw_collect_ccu_dependents(ccu, deps,
						 ARRAY_SIZE(deps));

	for (i = 0; i < count; i++) {
		int abort_ret;

		rk_mpp_hw_abort_queued(deps[i], result, reason);
		abort_ret =
			rk_mpp_hw_abort_active_recovery_locked(deps[i], ccu,
							       result, reason,
							       group);
		if (abort_ret && !ret)
			ret = abort_ret;
		rk_mpp_hw_put(deps[i]);
	}

	return ret;
}

void
rk_mpp_hw_abort_ccu_active_dependents(struct rk_mpp_hw *ccu,
				      struct rk_mpp_hw *skip, int result,
				      const struct rk_mpp_cluster_recovery_result *group)
{
	const enum rk_mpp_end_reason reason =
		RK_MPP_END_CCU_DEPENDENT_ABORT;
	struct rk_mpp_hw *deps[RK_MPP_CORE_COUNTER_COUNT];
	u32 count;
	u32 i;

	lockdep_assert_held(&ccu->ccu_recovery_lock);
	count = rk_mpp_hw_collect_ccu_dependents(ccu, deps,
						 ARRAY_SIZE(deps));

	for (i = 0; i < count; i++) {
		if (deps[i] != skip)
			rk_mpp_hw_abort_active_recovery_locked(deps[i], ccu,
							       result, reason, group);
		rk_mpp_hw_put(deps[i]);
	}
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
	 * The IOMMU callback races completion and timeout power-off.  Reading a
	 * gated RK3588 register file can stall the interconnect, so hold the same
	 * live-MMIO gate as the normal hard-IRQ dispatcher.
	 */
	raw_spin_lock_irqsave(&hw->io.lock, flags);
	if (hw->io.count) {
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
		struct rk_mpp_job *job;
		unsigned long flags;
		bool active;
		bool exact;

		if (hw->iommu.domain != source->iommu.domain ||
		    hw->ccu_node != source->ccu_node ||
		    hw->group_ops != source->group_ops)
			continue;

		spin_lock_irqsave(&hw->slot->lock, flags);
		job = rk_mpp_hw_active_job_locked(hw);
		active = job && READ_ONCE(rk_mpp_job_resources(job)->rkvdec_ccu_started);
		exact = active && known &&
			lower_32_bits(rk_mpp_job_resources(job)->rkvdec_link_iova) ==
			*descriptor;
		spin_unlock_irqrestore(&hw->slot->lock, flags);

		if (!active)
			continue;
		if (exact)
			return hw;
		if (!fallback)
			fallback = hw;
	}

	/* Any active peer will force-stop and abort the whole HARD coordinator. */
	return fallback ?: source;
}

static irqreturn_t
rk_mpp_rkvdec2_hard_ccu_irq(struct rk_mpp_hw *hw,
			    const struct rk_mpp_irq_register_lease *lease)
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
		return rk_mpp_rkvdec2_irq(hw, lease);

	atomic_inc(&hw->srv->counters.irq_count);
	writel(rk_mpp_rkvdec2_link_irq_ack(irq_val), link + link_info->irq_base);
	rk_mpp_hw_record_irq_status(hw, lease, status);

	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_mpp_rkvdec2_hard_ccu_thread(struct rk_mpp_hw *hw)
{
	struct rk_mpp_hw *ccu;
	u32 completed = 0;
	u32 irq_status = 0;

	if (!rk_mpp_hw_take_irq_status(hw, &irq_status) || !irq_status) {
		atomic_inc(&hw->srv->counters.spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ESTALE, 0, 0);
		return IRQ_HANDLED;
	}

	ccu = rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	if (!ccu) {
		atomic_inc(&hw->srv->counters.spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ENODEV, irq_status, 0);
		return IRQ_HANDLED;
	}

	/*
	 * The CCU can finish a table on a core other than its software owner.
	 * Serialize error stop/reset and dependent aborts with admission.
	 * Every HARD-CCU owner takes recovery before a core run lock, so the
	 * drain can wait for the descriptor owner without an ABBA cycle.
	 */
	mutex_lock(&ccu->ccu_recovery_lock);
	completed = rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
	mutex_unlock(&ccu->ccu_recovery_lock);
	if (!completed) {
		atomic_inc(&hw->srv->counters.spurious_irq_count);
		rk_mpp_debug_record_values(hw->srv, hw,
					   RK_MPP_DEBUG_SPURIOUS_IRQ,
					   0, 0, RK_MPP_DEVICE_RKVDEC,
					   -ENOENT, irq_status, 0);
	}
	rk_mpp_hw_put(ccu);

	return IRQ_HANDLED;
}

VISIBLE_IF_KUNIT const struct rk_mpp_backend_ops rk_mpp_rkvdec2_hard_ccu_ops = {
	.prepare = rk_mpp_rkvdec2_prepare,
	.validate = rk_mpp_rkvdec2_validate,
	.submit = rk_mpp_rkvdec2_submit,
	.release = rk_mpp_rkvdec2_hard_ccu_release,
	.irq = rk_mpp_rkvdec2_hard_ccu_irq,
	.thread = rk_mpp_rkvdec2_hard_ccu_thread,
};

VISIBLE_IF_KUNIT const struct rk_mpp_group_ops
rk_mpp_rkvdec2_hard_ccu_group_ops = {
	.can_serve = rk_mpp_rkvdec2_hard_ccu_can_serve,
	.fault_owner = rk_mpp_rkvdec2_hard_ccu_fault_owner,
};

VISIBLE_IF_KUNIT void rk_mpp_hard_ccu_hw_init(struct rk_mpp_hard_ccu_hw *hard)
{
	spin_lock_init(&hard->lock);
	INIT_LIST_HEAD(&hard->jobs);
}

/**
 * rk_mpp_rkvdec2_hard_ccu_init_chain() - prepare a coordinator for a chain
 * @ccu: a decoder's coordinator that is being probed
 *
 * The chain stays empty unless its cores choose hard CCU.
 *
 * Return: 0 or -ENOMEM
 */
int rk_mpp_rkvdec2_hard_ccu_init_chain(struct rk_mpp_hw *ccu)
{
	ccu->hard = devm_kzalloc(ccu->dev, sizeof(*ccu->hard), GFP_KERNEL);
	if (!ccu->hard)
		return -ENOMEM;
	rk_mpp_hard_ccu_hw_init(ccu->hard);

	return 0;
}

/**
 * rk_mpp_rkvdec2_hard_ccu_init() - let the coordinator schedule this core
 * @hw: a decoder core that is being probed
 *
 * Allocates the descriptors and replaces the core's hooks.
 *
 * Return: 0, -EOPNOTSUPP without a link register block, or another error that
 * fails the probe
 */
int rk_mpp_rkvdec2_hard_ccu_init(struct rk_mpp_hw *hw)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hard_ccu_hw *hard;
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

	hard = devm_kzalloc(dev, sizeof(*hard), GFP_KERNEL);
	if (!hard)
		return -ENOMEM;
	rk_mpp_hard_ccu_hw_init(hard);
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
	hw->hard = hard;
	hw->ops = &rk_mpp_rkvdec2_hard_ccu_ops;
	hw->group_ops = &rk_mpp_rkvdec2_hard_ccu_group_ops;
	hw->ccu_mode = "hard";

	return 0;
}

/*
 * Is a HARD-CCU descriptor chain in flight on this coordinator?  Only HARD
 * jobs are ever listed on one, and a job stays listed until it is retired.
 */
bool rk_mpp_hw_has_ccu_chain(struct rk_mpp_hw *ccu)
{
	struct rk_mpp_cluster *cluster = READ_ONCE(ccu->admit.cluster);

	lockdep_assert_held(&ccu->ccu_recovery_lock);

	return ccu->hard && !rk_mpp_cluster_validate_ccu(cluster, ccu) &&
	       rk_mpp_hard_ccu_has_jobs(ccu);
}

/*
 * A HARD-CCU chain is one DMA engine spanning every core its coordinator may
 * dispatch to, including a peer whose software active slot is empty.  The
 * per-core abort only pulses the owner core's reset, which proves nothing
 * about the peer executing the descriptor, so shutting down any member has to
 * end the whole chain first: stop the coordinator and reset the group as
 * remove and recovery do, then retire every listed job on that group proof.
 *
 * Only HARD jobs are ever listed on a coordinator and a job stays listed
 * until it has been retired, so an empty list means no chain is in flight.
 * Nothing is touched then: with @hw already offline no later chain can start
 * on it or include it in a work mask, and the remaining members repeat this
 * from their own shutdown.  SOFT and direct cores never list a job and keep
 * the plain per-core abort.
 */
int rk_mpp_hw_shutdown_hard_ccu(struct rk_mpp_hw *hw)
{
	struct rk_mpp_cluster_recovery_result group;
	struct rk_mpp_hw *ccu = NULL;
	int ret = 0;

	if (rk_mpp_hw_is_coordinator(hw)) {
		ccu = hw;
		rk_mpp_hw_get(ccu);
	} else if (hw->group_ops) {
		/* An active job pins its exact coordinator even once offline. */
		ccu = rk_mpp_hw_get_active_ccu_if(hw, NULL, 0);
		if (!ccu)
			ccu = rk_mpp_hw_get_ccu_for_core(hw->srv, hw);
	}
	if (!ccu)
		return 0;

	mutex_lock(&ccu->ccu_recovery_lock);
	if (rk_mpp_hw_has_ccu_chain(ccu)) {
		ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &group);
		if (!ret)
			ret = rk_mpp_hw_abort_ccu_dependents(ccu, &group,
							     -ESHUTDOWN,
							     RK_MPP_END_SHUTDOWN);
		/* @hw is offline, so it is not among those dependents. */
		if (!ret && ccu != hw)
			ret = rk_mpp_hw_abort_active_recovery_locked(hw, ccu,
								     -ESHUTDOWN,
								     RK_MPP_END_SHUTDOWN,
								     &group);
	}
	mutex_unlock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_put(ccu);

	return ret;
}
