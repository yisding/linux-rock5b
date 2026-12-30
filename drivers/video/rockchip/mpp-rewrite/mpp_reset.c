// SPDX-License-Identifier: GPL-2.0-only
/*
 * Reset lines, and proving that a core has stopped.
 *
 * Locking: reset_lock covers each pulse, and each deassert before the clocks
 * start.  Of the driver's locks only io.lock is taken under it, to close
 * register windows.
 * Does not: decide what happens to the job.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_iommu.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_topology.h"

#include <kunit/static_stub.h>	/* after mpp.h, which has our pr_fmt() */

/* Nothing else in the driver may move a reset line. */
VISIBLE_IF_KUNIT int rk_mpp_reset_line_assert(struct rk_mpp_hw *hw)
{
	KUNIT_STATIC_STUB_REDIRECT(rk_mpp_reset_line_assert, hw);
	lockdep_assert_held(&hw->srv->reset_lock);

	return reset_control_assert(hw->power.resets);
}

VISIBLE_IF_KUNIT int rk_mpp_reset_line_deassert(struct rk_mpp_hw *hw)
{
	KUNIT_STATIC_STUB_REDIRECT(rk_mpp_reset_line_deassert, hw);
	lockdep_assert_held(&hw->srv->reset_lock);

	return reset_control_deassert(hw->power.resets);
}

/*
 * Pulse the resets of all @lines together.  Every register window closes before
 * the first line moves, so no interrupt handler can touch a core in reset.
 */
void rk_mpp_reset_pulse(struct rk_mpp_reset_line *lines, u32 count)
{
	struct rk_mpp_service *srv = lines[0].hw->srv;
	bool asserted = false;
	u32 i;

	guard(mutex)(&srv->reset_lock);
	for (i = 0; i < count; i++)
		rk_mpp_hw_close_window(lines[i].hw);

	for (i = 0; i < count; i++) {
		struct rk_mpp_hw *hw = lines[i].hw;

		lines[i].assert_ret = -ENODEV;
		lines[i].deassert_ret = 0;
		if (!hw->power.resets)
			continue;
		atomic_inc(&srv->counters.reset_count);
		WRITE_ONCE(hw->power.reset_pulse_active, true);
		lines[i].assert_ret = rk_mpp_reset_line_assert(hw);
		if (!lines[i].assert_ret)
			asserted = true;
	}
	if (asserted)
		fsleep(10);

	for (i = 0; i < count; i++) {
		if (!lines[i].assert_ret)
			lines[i].deassert_ret =
				rk_mpp_reset_line_deassert(lines[i].hw);
	}
	for (i = 0; i < count; i++)
		WRITE_ONCE(lines[i].hw->power.reset_pulse_active, false);
}

/*
 * Make sure that @hw is not held in reset, before its clocks start.
 *
 * This runs even if the core is powered already: a decoder job also powers the
 * sibling cores, and holds none of their locks.  Without reset_lock it could
 * end the pulse of a sibling that is being recovered after a microsecond or
 * two.  That recovery would report success, but the core would still have the
 * error and the DMA state that the reset was for.
 *
 * reset_deassert_contended_count therefore has to stay zero.  Read under the
 * lock, anything else means that a pulse ran without it.
 */
int rk_mpp_hw_leave_reset(struct rk_mpp_hw *hw)
{
	guard(mutex)(&hw->srv->reset_lock);
	if (READ_ONCE(hw->power.reset_pulse_active))
		atomic_inc(&hw->srv->counters.reset_deassert_contended_count);

	return rk_mpp_reset_line_deassert(hw);
}

/* Reset one core.  Return: 0 if that proves that it stopped and can go on. */
static int rk_mpp_hw_reset(struct rk_mpp_hw *hw)
{
	struct rk_mpp_reset_line line = { .hw = hw };
	int ret;

	if (!hw->power.resets)
		return -EOPNOTSUPP;

	rk_mpp_count_core(hw->srv->counters.reset_core_count, hw);
	rk_mpp_reset_pulse(&line, 1);
	ret = line.assert_ret ?: line.deassert_ret;
	if (ret) {
		dev_err_ratelimited(hw->dev, "hardware reset failed: %d\n", ret);
		return ret;
	}
	if (hw->match->reset_requires_terminal_isolation) {
		/*
		 * AV1 exposes no documented idle handshake proving that its
		 * reset pulse has retired every VCD/AFBC DMA transaction.  Keep
		 * abnormal recovery fail-closed until hardware evidence supplies
		 * such a proof.
		 */
		atomic_inc(&hw->srv->counters.av1_reset_idle_unproven_count);
		return -EOPNOTSUPP;
	}

	return 0;
}

/**
 * rk_mpp_hw_refresh_iommu() - drop the translations of a job that has ended
 * @hw: a core that does not access memory now; its run_lock is held
 * @core_reset: its reset lines were pulsed for this
 *
 * A core whose translations cannot be refreshed runs no more jobs.  That does
 * not keep the ended job: the core has stopped already.
 */
void rk_mpp_hw_refresh_iommu(struct rk_mpp_hw *hw, bool core_reset)
{
	int ret;

	ret = rk_mpp_iommu_refresh(hw, core_reset);
	if (!ret)
		return;

	dev_err_ratelimited(hw->dev, "IOMMU refresh failed: %d\n", ret);
	rk_mpp_hw_fail(hw, ret);
	rk_mpp_hw_terminal_isolate(hw);
}

/**
 * rk_mpp_hw_stop_and_recover() - make sure that a core does not access memory
 * @hw: the core; its run_lock is held
 *
 * Resets the core, or cuts it off from memory for good if that does not work.
 * rk_mpp_hw_usable() tells afterwards whether it can run another job.
 *
 * Return: 0 if the core has stopped, so that its job can be ended; otherwise it
 * may still use the job's buffers
 */
int rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (READ_ONCE(hw->power.terminally_stopped))
		return 0;
	if (READ_ONCE(hw->power.terminally_drained))
		return rk_mpp_hw_terminal_isolate(hw);

	rk_mpp_hw_deactivate_aux_irq(hw);
	ret = rk_mpp_hw_reset(hw);
	if (ret) {
		rk_mpp_hw_fail(hw, ret);
		return rk_mpp_hw_terminal_isolate(hw);
	}
	rk_mpp_hw_refresh_iommu(hw, true);

	return 0;
}
