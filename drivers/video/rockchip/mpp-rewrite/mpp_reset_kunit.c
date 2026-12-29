// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_reset.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_regs.h"

static void rk_mpp_hw_stop_and_recover_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *ccu_regs;
	int ret;

	trace = rk_mpp_kunit_trace_resets(test);
	srv = rk_mpp_kunit_alloc_service(test);
	hw = rk_mpp_kunit_alloc_hw(test, false);

	hw->srv = srv;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	rk_mpp_kunit_add_reset(trace, hw);
	hw->admit.online = true;

	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_stop_and_recover(hw);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, trace->count, 2U);
	KUNIT_EXPECT_FALSE(test, hw->io.window_open);

	/* An unbind resets the core offline; the coordinator still gets it back. */
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	ccu_regs = kunit_kzalloc(test, RK_MPP_RKVDEC_CCU_CORE_ERR_BASE +
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);
	ccu->regs[0] = (void __iomem *)ccu_regs;
	ccu->reg_size[0] = RK_MPP_RKVDEC_CCU_CORE_ERR_BASE + sizeof(*ccu_regs);
	ccu->io.count = 1;
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	job->rkvdec2.ccu = ccu;
	hw->core_mask = 0x00030000;
	hw->admit.online = false;
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_rkvdec2_stop(hw, job);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, trace->count, 4U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_ERR_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);
	hw->admit.online = true;

	/* A core that was cut off from memory has stopped, reset or not. */
	WRITE_ONCE(hw->power.terminally_stopped, true);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_stop_and_recover(hw);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, trace->count, 4U);
}

static int rk_mpp_kunit_recover(struct rk_mpp_hw *hw)
{
	guard(mutex)(&hw->run_lock);
	hw->admit.failed = false;
	hw->power.terminally_drained = false;

	return rk_mpp_hw_stop_and_recover(hw);
}

/* What stops a core, what makes it work again, and what of it can fail. */
static void rk_mpp_hw_recovery_failure_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	const struct iommu_domain_ops domain_ops = {};
	struct iommu_domain domain = { .ops = &domain_ops };
	atomic_t *refreshes = &srv->counters.iommu_refresh_count;

	hw->srv = srv;
	hw->admit.online = true;
	hw->iommu.domain = &domain;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	rk_mpp_kunit_add_reset(trace, hw);

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_recover(hw), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 1);

	/*
	 * This provider cannot serve a core without a device.  The job may go,
	 * because the core has stopped, but it is the last one.
	 */
	hw->iommu.provider = RK_MPP_IOMMU_ROCKCHIP;
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_recover(hw), 0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_TRUE(test, hw->power.terminally_drained);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 1);
	hw->iommu.provider = RK_MPP_IOMMU_NONE;

	/* It stays in reset, and here nothing else can prove that it stopped. */
	rk_mpp_kunit_restart_trace(trace, 1);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_recover(hw), -EIO);
	KUNIT_EXPECT_EQ(test, trace->count, 2U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_TRUE(test, hw->power.terminally_drained);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 1);
}

static void rk_mpp_reset_pulse_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_reset_line lines[3];
	u32 i;

	for (i = 0; i < ARRAY_SIZE(lines); i++) {
		lines[i].hw = rk_mpp_kunit_alloc_hw(test, false);
		lines[i].hw->srv = srv;
		rk_mpp_kunit_add_reset(trace, lines[i].hw);
	}

	/* All of them go into reset before the first one leaves it. */
	rk_mpp_reset_pulse(srv, lines, ARRAY_SIZE(lines));
	KUNIT_ASSERT_EQ(test, trace->count, 6U);
	for (i = 0; i < trace->count; i++) {
		KUNIT_EXPECT_PTR_EQ(test, trace->targets[i], lines[i % 3].hw);
		KUNIT_EXPECT_EQ(test, trace->deassert[i], i >= 3);
	}
	for (i = 0; i < ARRAY_SIZE(lines); i++) {
		KUNIT_EXPECT_EQ(test, lines[i].assert_ret, 0);
		KUNIT_EXPECT_EQ(test, lines[i].deassert_ret, 0);
		KUNIT_EXPECT_FALSE(test, lines[i].hw->power.reset_pulse_active);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.reset_count), 3);

	/* One that did not go into reset has none to leave. */
	rk_mpp_kunit_restart_trace(trace, 1);
	rk_mpp_reset_pulse(srv, lines, ARRAY_SIZE(lines));
	KUNIT_ASSERT_EQ(test, trace->count, 5U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[3], lines[0].hw);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[4], lines[2].hw);
	KUNIT_EXPECT_EQ(test, lines[0].assert_ret, 0);
	KUNIT_EXPECT_EQ(test, lines[1].assert_ret, -EIO);
	KUNIT_EXPECT_EQ(test, lines[1].deassert_ret, 0);
	KUNIT_EXPECT_EQ(test, lines[2].assert_ret, 0);
	KUNIT_EXPECT_FALSE(test, lines[1].hw->power.reset_pulse_active);

	/* One that stays in reset does not keep the others there. */
	rk_mpp_kunit_restart_trace(trace, 3);
	rk_mpp_reset_pulse(srv, lines, ARRAY_SIZE(lines));
	KUNIT_EXPECT_EQ(test, trace->count, 6U);
	KUNIT_EXPECT_EQ(test, lines[0].deassert_ret, -EIO);
	KUNIT_EXPECT_EQ(test, lines[1].assert_ret, 0);
	KUNIT_EXPECT_EQ(test, lines[1].deassert_ret, 0);
	KUNIT_EXPECT_EQ(test, lines[2].deassert_ret, 0);
	KUNIT_EXPECT_FALSE(test, lines[0].hw->power.reset_pulse_active);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.reset_count), 9);

	/* A device without a reset line is not counted, but it is closed. */
	rk_mpp_kunit_restart_trace(trace, U32_MAX);
	lines[1].hw->power.resets = NULL;
	lines[1].hw->io.window_open = true;
	rk_mpp_reset_pulse(srv, lines, ARRAY_SIZE(lines));
	KUNIT_EXPECT_EQ(test, trace->count, 4U);
	KUNIT_EXPECT_EQ(test, lines[0].assert_ret, 0);
	KUNIT_EXPECT_EQ(test, lines[1].assert_ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, lines[2].assert_ret, 0);
	KUNIT_EXPECT_FALSE(test, lines[1].hw->io.window_open);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.reset_count), 11);
}

static void rk_mpp_hw_leave_reset_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	atomic_t *contended = &srv->counters.reset_deassert_contended_count;

	hw->srv = srv;
	rk_mpp_kunit_add_reset(trace, hw);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_leave_reset(hw), 0);
	KUNIT_ASSERT_EQ(test, trace->count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[0], hw);
	KUNIT_EXPECT_TRUE(test, trace->deassert[0]);
	/* The core may be running: only a pulse closes the window. */
	KUNIT_EXPECT_TRUE(test, hw->io.window_open);
	KUNIT_EXPECT_EQ(test, atomic_read(contended), 0);

	/* A pulse that does not hold the lock is what the counter is for. */
	hw->power.reset_pulse_active = true;
	rk_mpp_kunit_restart_trace(trace, 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_leave_reset(hw), -EIO);
	KUNIT_EXPECT_EQ(test, atomic_read(contended), 1);
}

static struct kunit_case rk_mpp_reset_test_cases[] = {
	KUNIT_CASE(rk_mpp_hw_stop_and_recover_kunit),
	KUNIT_CASE(rk_mpp_hw_recovery_failure_kunit),
	KUNIT_CASE(rk_mpp_reset_pulse_kunit),
	KUNIT_CASE(rk_mpp_hw_leave_reset_kunit),
	{}
};

static struct kunit_suite rk_mpp_reset_test_suite = {
	.name = "rk_mpp_rewrite_reset",
	.test_cases = rk_mpp_reset_test_cases,
};

kunit_test_suite(rk_mpp_reset_test_suite);
