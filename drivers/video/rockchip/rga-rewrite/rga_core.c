// SPDX-License-Identifier: GPL-2.0-only
/*
 * One core as an object: references, power, interrupt line, reset.
 *
 * hw->job_lock protects regs_live_count.  The hard interrupt handler reads
 * registers only while that is not zero, so it goes up after the clocks are on
 * and down before they go off.
 *
 * A core whose reset fails may still be writing to memory, and one whose MMU
 * does not come back after a reset would write anywhere.  Such a core is dead:
 * rk_rga_hw_mark_dead() sees to it that it is never used again.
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

/* For as long as a core sleeps or is shut down. */
bool rk_rga_hw_disable_irq(struct rk_rga_hw *hw)
{
	if (!hw->irq_registered)
		return false;

	atomic_inc(&hw->irq_disable_depth);
	disable_irq(hw->irq);
	return true;
}

void rk_rga_hw_enable_irq(struct rk_rga_hw *hw, bool disabled)
{
	if (!disabled)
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

/*
 * May a job start on @hw?  0: yes.  -EAGAIN: it is asleep, and jobs wait for it.
 * Any other error: never, and that is what a job gets.
 */
int rk_rga_hw_gate_locked(const struct rk_rga_hw *hw)
{
	lockdep_assert_held(&hw->job_lock);

	if (hw->removing)
		return -ENODEV;
	if (hw->recovery_failed || hw->resume_failed)
		return -EIO;

	return hw->suspended ? -EAGAIN : 0;
}

/* May a job be queued?  A core that sleeps is paused, not lost. */
bool rk_rga_hw_accepting_jobs(struct rk_rga_hw *hw)
{
	int gate;

	guard(spinlock_irqsave)(&hw->job_lock);
	gate = rk_rga_hw_gate_locked(hw);

	return !gate || gate == -EAGAIN;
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

	if (!hw->has_iommu)
		return 0;

	ret = rockchip_iommu_restore(hw->dev);
	if (ret)
		return ret;
	atomic_inc(&hw->rga->stats.iommu_refresh_count);

	return 0;
}

/*
 * Take @hw out of service for good.  Nobody is left to answer its interrupt, so
 * the line stays masked, by a disable of its own that only remove takes back.
 * It does not wait for the interrupt thread, which may be what calls this.
 */
static void rk_rga_hw_mark_dead(struct rk_rga_hw *hw, int error)
{
	unsigned long flags;

	lockdep_assert_held(&hw->run_lock);
	if (hw->recovery_failed)
		return;

	spin_lock_irqsave(&hw->job_lock, flags);
	WRITE_ONCE(hw->recovery_failed, true);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	disable_irq_nosync(hw->irq);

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
	rk_rga_hw_mark_dead(hw, ret);
}

/*
 * A nonzero return means the reset did not prove that the core's DMA stopped.
 * Zero means it did, although the core can be dead then, too, when its MMU could
 * not be restored.  The gate keeps other jobs off it; the caller need not care.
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
	rk_rga_hw_mark_dead(hw, ret);

	return ret;
}
