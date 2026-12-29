// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clocks, runtime PM and the register window: when registers may be touched.
 *
 * Locking: regs_lock (raw) keeps the window open while an interrupt handler reads.
 * Does not: pulse resets (mpp_reset.c).
 */

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_run.h"
#include "mpp_topology.h"

/*
 * The raw register lease is published immediately before a START doorbell and
 * invalidated before any reset write or final clock gate. Hard IRQ may only
 * touch MMIO while this snapshot is live; a nonzero generation additionally
 * binds a direct-core interrupt to the active slot that published it. HARD CCU
 * members use generation zero because descriptor ownership belongs to the
 * coordinator chain rather than to the physical core that raises the IRQ.
 */
static void
rk_mpp_hw_invalidate_register_lease_locked(struct rk_mpp_hw *hw, u64 epoch)
{
	lockdep_assert_held(&hw->regs_lock);

	if (epoch)
		hw->register_reset_epoch = epoch;
	hw->register_lease_live = false;
	hw->register_lease_epoch = hw->register_reset_epoch;
	hw->register_lease_generation = 0;
}

void rk_mpp_hw_invalidate_register_lease(struct rk_mpp_hw *hw,
					 u64 epoch)
{
	unsigned long flags;

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	rk_mpp_hw_invalidate_register_lease_locked(hw, epoch);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
}

int
rk_mpp_hw_publish_register_lease_locked(struct rk_mpp_hw *hw, u64 generation)
{
	lockdep_assert_held(&hw->regs_lock);

	if (!hw->regs_live_count)
		return -ENODEV;

	hw->register_lease_epoch = hw->register_reset_epoch;
	hw->register_lease_generation = generation;
	hw->register_lease_live = true;

	return 0;
}

int
rk_mpp_hw_publish_register_lease(struct rk_mpp_hw *hw, u64 generation)
{
	unsigned long flags;
	int ret;

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	ret = rk_mpp_hw_publish_register_lease_locked(hw, generation);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	return ret;
}

bool
rk_mpp_hw_irq_register_lease_snapshot_locked(struct rk_mpp_hw *hw,
					     struct rk_mpp_irq_register_lease *lease)
{
	unsigned long flags;
	bool lease_current = true;

	lockdep_assert_held(&hw->regs_lock);
	if (!hw->regs_live_count || !hw->register_lease_live)
		return false;

	lease->register_epoch = hw->register_lease_epoch;
	lease->register_generation = hw->register_lease_generation;
	if (!lease->register_generation)
		return true;

	spin_lock_irqsave(&hw->lock, flags);
	if (!rk_mpp_hw_active_job_locked(hw) ||
	    rk_mpp_hw_active_generation_locked(hw) !=
		    lease->register_generation)
		lease_current = false;
	spin_unlock_irqrestore(&hw->lock, flags);

	return lease_current;
}

void rk_mpp_hw_clear_irq_record_locked(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->lock);

	hw->irq_status = 0;
	hw->irq_lease_recorded = false;
	hw->irq_reset_epoch = 0;
	hw->irq_generation = 0;
}

bool
rk_mpp_hw_irq_record_current_locked(const struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->regs_lock);
	lockdep_assert_held(&hw->lock);

	if (!hw->irq_lease_recorded)
		return false;
	if (!hw->regs_live_count || !hw->register_lease_live ||
	    hw->irq_reset_epoch != hw->register_lease_epoch ||
	    hw->irq_generation != hw->register_lease_generation)
		return false;
	if (hw->irq_generation &&
	    (!rk_mpp_hw_active_job_locked(hw) ||
	     rk_mpp_hw_active_generation_locked(hw) != hw->irq_generation))
		return false;

	return true;
}

void
rk_mpp_hw_record_irq_status(struct rk_mpp_hw *hw,
			    const struct rk_mpp_irq_register_lease *lease,
			    u32 status)
{
	unsigned long flags;

	lockdep_assert_held(&hw->regs_lock);
	if (!status)
		return;

	spin_lock_irqsave(&hw->lock, flags);
	if (hw->irq_status && hw->irq_lease_recorded &&
	    (hw->irq_reset_epoch != lease->register_epoch ||
	     hw->irq_generation != lease->register_generation))
		rk_mpp_hw_clear_irq_record_locked(hw);
	hw->irq_status |= status;
	hw->irq_lease_recorded = true;
	hw->irq_reset_epoch = lease->register_epoch;
	hw->irq_generation = lease->register_generation;
	spin_unlock_irqrestore(&hw->lock, flags);
}

bool rk_mpp_hw_take_irq_status(struct rk_mpp_hw *hw, u32 *irq_status)
{
	unsigned long regs_flags;
	unsigned long flags;
	bool lease_current;

	raw_spin_lock_irqsave(&hw->regs_lock, regs_flags);
	spin_lock_irqsave(&hw->lock, flags);
	lease_current = rk_mpp_hw_irq_record_current_locked(hw);
	if (irq_status)
		*irq_status = lease_current ? hw->irq_status : 0;
	rk_mpp_hw_clear_irq_record_locked(hw);
	spin_unlock_irqrestore(&hw->lock, flags);
	raw_spin_unlock_irqrestore(&hw->regs_lock, regs_flags);

	return lease_current;
}

/*
 * Debug-build contract guard for the wedge class where a store to a
 * clock-gated register file stalls the AXI/AHB interconnect and the CPU hangs
 * mid-write — the 2026-07-29 soft-CCU arm/start split and the 2026-07-30
 * group-power/autosuspend races both ended this way, silently, with no panic
 * or trace. power_count is nonzero exactly while a block's clocks are enabled
 * (rk_mpp_hw_power_on/off bracket it), so MMIO with power_count <= 0 is the
 * precondition of that stall. Assert it loudly at the point of the write
 * instead of hanging one store later. One atomic read; WARN_ONCE keeps a
 * regressed hot path from flooding. Compiled only where the rewrite KUnit or
 * lockdep debug config is on, so production builds carry no overhead.
 */
void rk_mpp_hw_assert_powered(const struct rk_mpp_hw *hw)
{
#if IS_ENABLED(CONFIG_ROCKCHIP_MPP_REWRITE_KUNIT_TEST) || \
	IS_ENABLED(CONFIG_PROVE_LOCKING)
	if (!hw)
		return;
	/* WARN bypasses pr_fmt, so spell the module prefix out to match. */
	WARN_ONCE(atomic_read(&hw->power_count) <= 0,
		  KBUILD_MODNAME ": MMIO to %s with clocks gated (power_count=%d)\n",
		  hw->dev ? dev_name(hw->dev) : "<unbound>",
		  atomic_read(&hw->power_count));
#endif
}

int rk_mpp_hw_read_clk_rates(struct rk_mpp_hw *hw)
{
	struct device *dev = hw->dev;
	int count;
	int ret;

	if (!hw->num_clks)
		return 0;

	count = device_property_count_u32(dev, "rockchip,normal-rates");
	if (count == -EINVAL || count == -ENODATA)
		return 0;
	if (count < 0)
		return count;
	if (!count)
		return 0;

	if (count != hw->num_clks) {
		dev_warn(dev, "ignoring %d normal clock rates for %d clocks\n",
			 count, hw->num_clks);
		return 0;
	}

	hw->normal_rates = devm_kcalloc(dev, count, sizeof(*hw->normal_rates),
					GFP_KERNEL);
	if (!hw->normal_rates)
		return -ENOMEM;

	ret = device_property_read_u32_array(dev, "rockchip,normal-rates",
					     hw->normal_rates, count);
	if (ret)
		return ret;

	return 0;
}

static void rk_mpp_hw_apply_clk_rates(struct rk_mpp_hw *hw)
{
	int i;

	for (i = 0; hw->normal_rates && i < hw->num_clks; i++) {
		u32 rate = hw->normal_rates[i];
		int ret;

		if (!rate)
			continue;

		ret = clk_set_rate(hw->clks[i].clk, rate);
		if (ret)
			dev_warn_ratelimited(hw->dev,
					     "failed to set %s to %u Hz: %d\n",
					     hw->clks[i].id ?: "clock", rate, ret);
	}
}

struct clk *rk_mpp_hw_find_clk(struct rk_mpp_hw *hw, const char *id)
{
	int i;

	for (i = 0; i < hw->num_clks; i++) {
		if (hw->clks[i].id && !strcmp(hw->clks[i].id, id))
			return hw->clks[i].clk;
	}

	return NULL;
}

int rk_mpp_hw_power_on(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	int ret;

	if (READ_ONCE(hw->terminally_stopped) ||
	    READ_ONCE(hw->terminal_power_drained))
		return -EIO;

	ret = pm_runtime_resume_and_get(hw->dev);
	if (ret < 0)
		return ret;
	if (READ_ONCE(hw->terminally_stopped) ||
	    READ_ONCE(hw->terminal_power_drained)) {
		ret = -EIO;
		goto err_pm_put;
	}

	rk_mpp_hw_apply_clk_rates(hw);

	/*
	 * This deassert is unconditional -- it runs even when the core is
	 * already powered.  rk_mpp_cluster_power_lease_acquire() reaches here
	 * for *sibling* cores holding only the submitting core's run_lock,
	 * while a sibling's own recovery pulses its reset under its own
	 * run_lock; no lock was common to the two, so this deassert could land
	 * inside the pulse's udelay, end it a couple of microseconds in, and
	 * leave the peer's own deassert to no-op.  Its reset then reported
	 * success without the core having been reset, and the job completed as
	 * recovered with the latched error and DMA state still live.
	 *
	 * The domain lock closes that.  A pulse now lands either wholly before
	 * this deassert (and re-asserts afterwards) or wholly after it (a
	 * redundant deassert of an already-deasserted line); both are correct.
	 * Holding it across the contended check as well is what keeps that
	 * counter meaningful as a regression signal -- reset_pulse_active is
	 * only ever set under this same lock, so any non-zero afterwards means
	 * the serialization broke, not that the reader raced the pulse.
	 *
	 * Count the deassert itself too, per core: the expected number of
	 * overlaps is (pulses on this core) x (deasserts on this core per
	 * second) x (pulse width), and without this term a harness has to
	 * guess it from the submit rate, which guesses high because a job
	 * inheriting a coordinator power hold issues none.
	 */
	atomic_inc(&hw->srv->reset_deassert_count);
	rk_mpp_count_core(hw->srv->reset_deassert_core_count, hw);

	ret = rk_mpp_reset_domain_power_deassert(hw);
	if (ret) {
		rk_mpp_hw_handle_reset_failure(hw, ret);
		goto err_pm_put;
	}

	ret = clk_bulk_prepare_enable(hw->num_clks, hw->clks);
	if (ret)
		goto err_pm_put;
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	hw->regs_live_count++;
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	atomic_inc(&hw->power_count);

	return 0;

err_pm_put:
	pm_runtime_put_sync_suspend(hw->dev);
	return ret;
}

void rk_mpp_hw_power_off(struct rk_mpp_hw *hw)
{
	unsigned long flags;

	if (atomic_read(&hw->power_count) <= 0)
		return;

	rk_mpp_hw_deactivate_aux_irqs(hw);
	if (atomic_dec_if_positive(&hw->power_count) < 0)
		return;

	/*
	 * Retract the regs-live publication before gating the clocks. The hard
	 * IRQ dispatcher runs the backend handler entirely under regs_lock, so
	 * acquiring it here means no handler is mid-MMIO when they go down.
	 */
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	if (WARN_ON_ONCE(!hw->regs_live_count))
		hw->regs_live_count = 0;
	else
		hw->regs_live_count--;
	if (!hw->regs_live_count)
		rk_mpp_hw_invalidate_register_lease_locked(hw, hw->register_reset_epoch);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	clk_bulk_disable_unprepare(hw->num_clks, hw->clks);
	pm_runtime_mark_last_busy(hw->dev);
	pm_runtime_put_autosuspend(hw->dev);
}

static bool rk_mpp_hw_genpd_is_off(struct rk_mpp_hw *hw)
{
	/*
	 * Every supported device is OF-backed. A populated power-domains
	 * phandle is attached by the OF genpd core, so this stored probe-time
	 * predicate distinguishes a real generic domain from an arbitrary
	 * custom dev_pm_domain for which dev_pm_genpd_is_on() also returns
	 * false.
	 */
	if (!hw->genpd_attached)
		return false;

	return !dev_pm_genpd_is_on(hw->dev);
}

/*
 * Every successful power-on owns one clock/runtime-PM reference. Drain those
 * references as cleanup, but accept power as an isolation proof only when the
 * associated generic power domain is physically reported off.
 */
bool rk_mpp_hw_terminal_drain_power(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	int ret = 0;

	rk_mpp_hw_deactivate_aux_irqs(hw);
	while (atomic_dec_if_positive(&hw->power_count) >= 0) {
		/* Match normal power-off: retract MMIO before gating clocks. */
		raw_spin_lock_irqsave(&hw->regs_lock, flags);
		if (WARN_ON_ONCE(!hw->regs_live_count))
			hw->regs_live_count = 0;
		else
			hw->regs_live_count--;
		if (!hw->regs_live_count)
			rk_mpp_hw_invalidate_register_lease_locked(hw, hw->register_reset_epoch);
		raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
		clk_bulk_disable_unprepare(hw->num_clks, hw->clks);
		ret = pm_runtime_put_sync_suspend(hw->dev);
		if (ret < 0)
			dev_warn_ratelimited(hw->dev,
					     "terminal runtime suspend failed: %d\n",
					     ret);
	}
	WRITE_ONCE(hw->terminal_power_drained, true);

	return rk_mpp_hw_genpd_is_off(hw);
}
