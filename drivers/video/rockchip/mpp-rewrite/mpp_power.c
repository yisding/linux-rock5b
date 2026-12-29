// SPDX-License-Identifier: GPL-2.0-only
/*
 * Clocks, runtime PM and the register window: when registers may be touched.
 *
 * Locking: io.lock (raw) keeps the window open while an interrupt handler reads.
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
 * The register window opens immediately before START and closes before a reset
 * line moves or the last clock stops.  An interrupt handler touches registers
 * only while it is open.
 */
static void rk_mpp_hw_close_window_locked(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->io.lock);
	hw->io.window_open = false;
	hw->io.window_generation = 0;
	hw->io.irq_status = 0;
}

void rk_mpp_hw_close_window(struct rk_mpp_hw *hw)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	rk_mpp_hw_close_window_locked(hw);
}

/*
 * This leaves the interrupt status alone: a hard-CCU core is opened again while
 * the status of an earlier frame may still wait for its thread.
 */
int
rk_mpp_hw_open_window_locked(struct rk_mpp_hw *hw, u64 generation)
{
	lockdep_assert_held(&hw->io.lock);
	if (!hw->io.count)
		return -ENODEV;

	hw->io.window_generation = generation;
	hw->io.window_open = true;

	return 0;
}

int
rk_mpp_hw_open_window(struct rk_mpp_hw *hw, u64 generation)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	return rk_mpp_hw_open_window_locked(hw, generation);
}

/*
 * Is the window open for what runs now?
 *
 * Open alone is not enough.  A soft-CCU decoder keeps the cores of its siblings
 * powered, so the window of a core can outlive its job and is then open for a
 * job that is gone.  A window with generation 0 is the exception: the
 * coordinator of a hard-CCU decoder decides which core finishes a frame, so the
 * interrupt of a core says nothing about the job in its slot.
 */
bool rk_mpp_hw_window_current_locked(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->io.lock);

	return hw->io.window_open &&
	       (!hw->io.window_generation ||
		rk_mpp_hw_runs_generation(hw, hw->io.window_generation));
}

/* Return: what the hard interrupt left for its thread, 0 for nothing */
u32 rk_mpp_hw_take_irq_status(struct rk_mpp_hw *hw)
{
	u32 status;

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	status = hw->io.irq_status;
	hw->io.irq_status = 0;

	return status;
}

/*
 * Are the clocks on?  Only a caller that holds a power reference, or keeps out
 * those who do, may rely on the answer.
 */
bool rk_mpp_hw_powered(const struct rk_mpp_hw *hw)
{
	return READ_ONCE(hw->io.count);
}

/*
 * Debug-build contract guard for the wedge class where a store to a
 * clock-gated register file stalls the AXI/AHB interconnect and the CPU hangs
 * mid-write — the 2026-07-29 soft-CCU arm/start split and the 2026-07-30
 * group-power/autosuspend races both ended this way, silently, with no panic
 * or trace. io.count is nonzero exactly while a block's clocks are enabled
 * (rk_mpp_hw_power_on/off bracket it), so MMIO with a zero count is the
 * precondition of that stall. Assert it loudly at the point of the write
 * instead of hanging one store later. One read; WARN_ONCE keeps a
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
	WARN_ONCE(!rk_mpp_hw_powered(hw),
		  KBUILD_MODNAME ": MMIO to %s with clocks gated (power_count=0)\n",
		  hw->dev ? dev_name(hw->dev) : "<unbound>");
#endif
}

int rk_mpp_hw_read_clk_rates(struct rk_mpp_hw *hw)
{
	struct device *dev = hw->dev;
	int count;
	int ret;

	if (!hw->power.num_clks)
		return 0;

	count = device_property_count_u32(dev, "rockchip,normal-rates");
	if (count == -EINVAL || count == -ENODATA)
		return 0;
	if (count < 0)
		return count;
	if (!count)
		return 0;

	if (count != hw->power.num_clks) {
		dev_warn(dev, "ignoring %d normal clock rates for %d clocks\n",
			 count, hw->power.num_clks);
		return 0;
	}

	hw->power.normal_rates = devm_kcalloc(dev, count,
					      sizeof(*hw->power.normal_rates),
					      GFP_KERNEL);
	if (!hw->power.normal_rates)
		return -ENOMEM;

	ret = device_property_read_u32_array(dev, "rockchip,normal-rates",
					     hw->power.normal_rates, count);
	if (ret)
		return ret;

	return 0;
}

static void rk_mpp_hw_apply_clk_rates(struct rk_mpp_hw *hw)
{
	int i;

	for (i = 0; hw->power.normal_rates && i < hw->power.num_clks; i++) {
		u32 rate = hw->power.normal_rates[i];
		int ret;

		if (!rate)
			continue;

		ret = clk_set_rate(hw->power.clks[i].clk, rate);
		if (ret)
			dev_warn_ratelimited(hw->dev,
					     "failed to set %s to %u Hz: %d\n",
					     hw->power.clks[i].id ?: "clock",
					     rate, ret);
	}
}

struct clk *rk_mpp_hw_find_clk(struct rk_mpp_hw *hw, const char *id)
{
	int i;

	for (i = 0; i < hw->power.num_clks; i++) {
		if (hw->power.clks[i].id && !strcmp(hw->power.clks[i].id, id))
			return hw->power.clks[i].clk;
	}

	return NULL;
}

int rk_mpp_hw_power_on(struct rk_mpp_hw *hw)
{
	int ret;

	if (READ_ONCE(hw->power.terminally_stopped) ||
	    READ_ONCE(hw->power.terminally_drained))
		return -EIO;

	ret = pm_runtime_resume_and_get(hw->dev);
	if (ret < 0)
		return ret;
	if (READ_ONCE(hw->power.terminally_stopped) ||
	    READ_ONCE(hw->power.terminally_drained)) {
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
	atomic_inc(&hw->srv->counters.reset_deassert_count);
	rk_mpp_count_core(hw->srv->counters.reset_deassert_core_count, hw);

	ret = rk_mpp_reset_domain_power_deassert(hw);
	if (ret) {
		rk_mpp_hw_fail(hw, ret);
		goto err_pm_put;
	}

	ret = clk_bulk_prepare_enable(hw->power.num_clks, hw->power.clks);
	if (ret)
		goto err_pm_put;
	scoped_guard(raw_spinlock_irqsave, &hw->io.lock)
		WRITE_ONCE(hw->io.count, hw->io.count + 1);

	return 0;

err_pm_put:
	pm_runtime_put_sync_suspend(hw->dev);
	return ret;
}

/*
 * Drop one power reference, if there is one; the caller then stops the clocks
 * once.  An interrupt handler runs under io.lock from its look at the window to
 * its last register access, so none is at work any more when this returns.
 */
static bool rk_mpp_hw_drop_power_ref(struct rk_mpp_hw *hw)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	if (!hw->io.count)
		return false;

	WRITE_ONCE(hw->io.count, hw->io.count - 1);
	if (!hw->io.count)
		rk_mpp_hw_close_window_locked(hw);

	return true;
}

void rk_mpp_hw_power_off(struct rk_mpp_hw *hw)
{
	if (!rk_mpp_hw_powered(hw))
		return;

	rk_mpp_hw_deactivate_aux_irqs(hw);
	if (!rk_mpp_hw_drop_power_ref(hw))
		return;

	clk_bulk_disable_unprepare(hw->power.num_clks, hw->power.clks);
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
	if (!hw->power.genpd_attached)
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
	int ret;

	rk_mpp_hw_deactivate_aux_irqs(hw);
	while (rk_mpp_hw_drop_power_ref(hw)) {
		clk_bulk_disable_unprepare(hw->power.num_clks, hw->power.clks);
		ret = pm_runtime_put_sync_suspend(hw->dev);
		if (ret < 0)
			dev_warn_ratelimited(hw->dev,
					     "terminal runtime suspend failed: %d\n",
					     ret);
	}
	WRITE_ONCE(hw->power.terminally_drained, true);

	return rk_mpp_hw_genpd_is_off(hw);
}
