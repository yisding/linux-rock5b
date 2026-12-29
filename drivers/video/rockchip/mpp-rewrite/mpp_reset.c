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
void rk_mpp_reset_pulse(struct rk_mpp_service *srv,
			struct rk_mpp_reset_line *lines, u32 count)
{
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

void
rk_mpp_recovery_result_init(struct rk_mpp_cluster_recovery_result *result)
{
	memset(result, 0, sizeof(*result));
}

void
rk_mpp_recovery_result_terminal(struct rk_mpp_cluster_recovery_result *result)
{
	result->reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED;
	result->quiesced = true;
	result->reusable = false;
}

static int
rk_mpp_hw_reset_active(struct rk_mpp_hw *hw,
		       struct rk_mpp_cluster_recovery_result *result)
{
	struct rk_mpp_reset_line line = { .hw = hw };
	int ret;

	rk_mpp_count_core(hw->srv->counters.reset_core_count, hw);
	rk_mpp_reset_pulse(hw->srv, &line, 1);
	ret = line.assert_ret ?: line.deassert_ret;
	if (!ret) {
		result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
		result->quiesced = true;
		return 0;
	}

	result->reset_error = ret;
	dev_err_ratelimited(hw->dev, "hardware reset failed: %d\n", ret);
	rk_mpp_hw_fail(hw, ret);
	return ret;
}

static int
rk_mpp_hw_stop_active(struct rk_mpp_hw *hw,
		      struct rk_mpp_cluster_recovery_result *result)
{
	int isolate_ret;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	rk_mpp_recovery_result_init(result);
	if (READ_ONCE(hw->power.terminally_stopped)) {
		rk_mpp_recovery_result_terminal(result);
		return 0;
	}
	if (READ_ONCE(hw->power.terminally_drained)) {
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret;
	}

	rk_mpp_hw_deactivate_aux_irqs(hw);
	if (!hw->power.resets) {
		ret = -EOPNOTSUPP;
		result->reset_error = ret;
		rk_mpp_hw_fail(hw, ret);
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret ?: 0;
	}

	ret = rk_mpp_hw_reset_active(hw, result);
	if (!ret && !hw->match->reset_requires_terminal_isolation)
		return 0;
	if (!ret) {
		/*
		 * AV1 exposes no documented idle handshake proving that its
		 * reset pulse has retired every VCD/AFBC DMA transaction.  Keep
		 * abnormal recovery fail-closed until hardware evidence supplies
		 * such a proof.
		 */
		atomic_inc(&hw->srv->counters.av1_reset_idle_unproven_count);
		rk_mpp_hw_fail(hw, -EOPNOTSUPP);
		isolate_ret = rk_mpp_hw_terminal_isolate(hw);
		result->isolation_error = isolate_ret;
		if (!isolate_ret)
			rk_mpp_recovery_result_terminal(result);
		return isolate_ret;
	}

	isolate_ret = rk_mpp_hw_terminal_isolate(hw);
	result->isolation_error = isolate_ret;
	if (!isolate_ret)
		rk_mpp_recovery_result_terminal(result);
	return isolate_ret ?: 0;
}

/*
 * Complete the DMA side of one reset before any caller may report the core as
 * reusable. A failed refresh permanently closes admission and attempts
 * terminal isolation, but a successful physical reset remains sufficient to
 * retire the current job even when that final isolation proof also fails.
 * @core_reset says whether this recovery pulsed @hw's reset lines itself.
 */
static int
rk_mpp_hw_finish_recovery(struct rk_mpp_hw *hw,
			  struct rk_mpp_cluster_recovery_result *result,
			  bool core_reset)
{
	int isolate_ret;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (result->reset_effect == RK_MPP_RESET_TERMINALLY_ISOLATED)
		return 0;
	if (WARN_ON_ONCE(result->reset_effect !=
			 RK_MPP_RESET_TRANSLATIONS_LOST ||
			 !result->quiesced))
		return -EIO;

	ret = rk_mpp_iommu_refresh(hw, core_reset);
	if (!ret) {
		result->reusable = rk_mpp_hw_usable(hw);
		return 0;
	}

	result->refresh_error = ret;
	rk_mpp_hw_fail(hw, ret);
	isolate_ret = rk_mpp_hw_terminal_isolate(hw);
	result->isolation_error = isolate_ret;
	if (!isolate_ret)
		rk_mpp_recovery_result_terminal(result);

	return 0;
}

int
rk_mpp_hw_stop_and_recover(struct rk_mpp_hw *hw,
			   struct rk_mpp_cluster_recovery_result *result)
{
	int ret;

	ret = rk_mpp_hw_stop_active(hw, result);
	if (ret)
		return ret;

	return rk_mpp_hw_finish_recovery(hw, result, true);
}

/*
 * Refresh for a provider fault whose job was retired before the fault worker
 * could claim it. No reset is issued here; the effect is recorded only so the
 * common refresh and failure handling apply.
 */
int
rk_mpp_hw_recover_iommu_fault(struct rk_mpp_hw *hw,
			      struct rk_mpp_cluster_recovery_result *result)
{
	rk_mpp_recovery_result_init(result);
	result->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
	result->quiesced = true;

	return rk_mpp_hw_finish_recovery(hw, result, false);
}
