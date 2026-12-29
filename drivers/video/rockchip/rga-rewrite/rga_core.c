// SPDX-License-Identifier: GPL-2.0-only
/*
 * One core as an object: references, power, interrupt line, reset.
 *
 * hw->job_lock protects regs_live_count.  The hard interrupt handler reads
 * registers only while that is not zero, so it goes up after the clocks are on
 * and down before they go off.
 *
 * A core whose reset fails may still be writing to memory.  It is marked with
 * recovery_failed and never used again.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

void rk_rga_hw_put(struct rk_rga_hw *hw)
{
	unsigned long flags;

	if (!hw)
		return;

	/*
	 * Publish the drop and the wake atomically.  rk_rga_hw_remove() waits
	 * for the last reference and then lets devres free the hardware
	 * object, and wait_event() evaluates its predicate before it ever
	 * touches hw->idle -- so both the drop and the wake must be invisible
	 * to rk_rga_hw_unreferenced() until this critical section ends.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	refcount_dec(&hw->refs);
	wake_up(&hw->idle);
	spin_unlock_irqrestore(&hw->job_lock, flags);
}

bool rk_rga_hw_unreferenced(struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&hw->job_lock, flags);
	idle = refcount_read(&hw->refs) == 1;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return idle;
}

int rk_rga_hw_power_on_internal(struct rk_rga_hw *hw, bool count_cycle)
{
	unsigned long flags;
	int ret;

	ret = pm_runtime_resume_and_get(hw->dev);
	if (ret)
		return ret;

	ret = clk_bulk_prepare_enable(hw->num_clks, hw->clks);
	if (ret) {
		pm_runtime_put_sync(hw->dev);
		return ret;
	}

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->regs_live_count++;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (count_cycle)
		atomic_inc(&hw->rga->stats.power_cycle_count);

	return 0;
}

int rk_rga_hw_power_on(struct rk_rga_hw *hw)
{
	return rk_rga_hw_power_on_internal(hw, true);
}

void rk_rga_hw_power_off(struct rk_rga_hw *hw)
{
	unsigned long flags;

	/*
	 * Drop the regs-live count before gating clocks.  The hard IRQ
	 * handler performs MMIO under job_lock only while this count is
	 * nonzero, so taking the lock here means no handler is mid-read
	 * when the clocks go down.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	hw->regs_live_count--;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	clk_bulk_disable_unprepare(hw->num_clks, hw->clks);
	pm_runtime_put_sync(hw->dev);
}

int rk_rga_hw_reset_controls(struct rk_rga_hw *hw)
{
	int ret;

	if (!hw->resets)
		return 0;

	ret = reset_control_assert(hw->resets);
	if (ret)
		return ret;

	udelay(1);

	return reset_control_deassert(hw->resets);
}

bool rk_rga_hw_disable_irq(struct rk_rga_hw *hw)
{
	if (!hw->irq_registered || READ_ONCE(hw->recovery_failed))
		return false;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq(hw->irq);
	return true;
}

void rk_rga_hw_quarantine_irq(struct rk_rga_hw *hw)
{
	if (!hw->irq_registered)
		return;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq_nosync(hw->irq);
}

void rk_rga_hw_enable_irq(struct rk_rga_hw *hw, bool disabled)
{
	if (!disabled || READ_ONCE(hw->recovery_failed))
		return;

	atomic_dec(&hw->irq_disable_depth);
	enable_irq(hw->irq);
}

void rk_rga_hw_restore_irq_depth(struct rk_rga_hw *hw)
{
	while (atomic_read(&hw->irq_disable_depth) > 0) {
		atomic_dec(&hw->irq_disable_depth);
		enable_irq(hw->irq);
	}
}

bool rk_rga_hw_accepting_jobs(const struct rk_rga_hw *hw)
{
	/*
	 * A core suspended for system sleep is paused, not lost: it still
	 * takes work, which rk_rga_sched_dispatch() holds queued until resume.
	 */
	return !READ_ONCE(hw->removing) &&
	       !READ_ONCE(hw->resume_failed) &&
	       !READ_ONCE(hw->recovery_failed);
}

/*
 * Put the MMU serving this core back into translation after the core's reset.
 * The MMU register bank sits inside the block that was reset, so the reset can
 * return its directory address, fault interrupt mask and paging enable to
 * their reset values while runtime PM keeps the MMU active.  An IOTLB flush
 * restores none of those and cannot fail.  Probe refuses a translated core
 * that rockchip-iommu does not serve, so there is no other provider to handle.
 *
 * run_lock serializes the restores of this core, the caller has released the
 * reset, and this driver never attaches or detaches a domain.
 */
VISIBLE_IF_KUNIT int rk_rga_hw_refresh_iommu(struct rk_rga_hw *hw)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);

	if (!hw->iommu_domain)
		return 0;

	ret = rockchip_iommu_restore(hw->dev);
	if (ret)
		return ret;
	atomic_inc(&hw->rga->stats.iommu_refresh_count);

	return 0;
}

void rk_rga_hw_mark_recovery_failed(struct rk_rga_hw *hw, int error)
{
	unsigned long flags;
	bool newly_failed = false;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (!hw->recovery_failed) {
		hw->recovery_failed = true;
		newly_failed = true;
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (!newly_failed)
		return;

	atomic_inc(&hw->rga->stats.recovery_failure_count);
	dev_err(hw->dev,
		"%s core %d quarantined after recovery reset failure: %d\n",
		hw->engine->name, hw->index, error);
}

/*
 * Finish a recovery reset that succeeded.  The reset is what stopped the
 * core's DMA, so a failed MMU restore does not turn it into a failed reset:
 * the caller still retires the job and releases its resources.  The core must
 * never be started again, though, because an MMU with paging off is bypass and
 * the next job would do DMA to physical addresses equal to its IOVAs.
 */
VISIBLE_IF_KUNIT void rk_rga_hw_restore_iommu_after_reset(struct rk_rga_hw *hw)
{
	int ret = rk_rga_hw_refresh_iommu(hw);

	if (!ret)
		return;

	dev_err(hw->dev, "%s IOMMU restore after recovery reset failed: %d\n",
		hw->engine->name, ret);
	rk_rga_hw_mark_recovery_failed(hw, ret);
}

/*
 * A nonzero return means the reset did not prove that the core's DMA stopped.
 * Zero means it did.  The core can still have been quarantined, when its MMU
 * could not be restored; dispatch and admission honour that through
 * recovery_failed, so callers treat the job itself as stopped either way.
 */
int rk_rga_hw_reset_for_recovery(struct rk_rga_hw *hw)
{
	int ret;

	ret = hw->engine->soft_reset(hw);
	if (!ret) {
		rk_rga_hw_restore_iommu_after_reset(hw);
		return 0;
	}

	dev_warn(hw->dev, "%s soft reset during recovery failed: %d\n",
		 hw->engine->name, ret);

	if (!hw->resets)
		goto failed;

	ret = rk_rga_hw_reset_controls(hw);
	if (ret) {
		dev_warn(hw->dev,
			 "%s reset-control recovery fallback failed: %d\n",
			 hw->engine->name, ret);
		goto failed;
	}

	rk_rga_hw_restore_iommu_after_reset(hw);

	return 0;

failed:
	rk_rga_hw_mark_recovery_failed(hw, ret);

	return ret;
}
