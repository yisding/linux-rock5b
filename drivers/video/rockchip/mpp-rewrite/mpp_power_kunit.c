// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_power.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_power.h"
#include "mpp_run.h"

/* What the interrupt dispatcher and a backend's handler do with @status. */
static bool rk_mpp_kunit_interrupt(struct rk_mpp_hw *hw, u32 status)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	if (!rk_mpp_hw_window_current_locked(hw))
		return false;
	hw->io.irq_status |= status;

	return true;
}

static void rk_mpp_irq_register_lease_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *job0 = rk_mpp_kunit_alloc_job(test, session, hw);
	struct rk_mpp_job *job1 = rk_mpp_kunit_alloc_job(test, session, hw);
	u64 generation;
	int ret;

	hw->srv = srv;
	hw->admit.online = true;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_open_window(hw, 0), -ENODEV);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_interrupt(hw, 0x1));

	/* The thread gets everything that came before it ran, once. */
	hw->io.count = 1;
	generation = rk_mpp_kunit_run_job(test, hw, job0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_interrupt(hw, 0x1));
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, generation), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_interrupt(hw, 0x1204));
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_interrupt(hw, 0x0030));
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_take_irq_status(hw), 0x1234U);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_take_irq_status(hw), 0U);

	/* A reset or the last power-off closes the window, status and all. */
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_interrupt(hw, 0x5678));
	rk_mpp_hw_close_window(hw);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_interrupt(hw, 0x1));
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_take_irq_status(hw), 0U);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, generation), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_take_irq_status(hw), 0U);

	/*
	 * A sibling keeps the core powered when its job has ended: the window
	 * stays open, but no handler may think that the interrupt is its own.
	 */
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_interrupt(hw, 0x9));
	rk_mpp_kunit_drop_job(test, hw, job0);
	KUNIT_EXPECT_TRUE(test, hw->io.window_open);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_interrupt(hw, 0x1));
	/* Nor may the next job, which is not started yet, get its status. */
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_begin_active_job(hw, job1, &generation);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_interrupt(hw, 0x1));
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, generation), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_interrupt(hw, 0x1));
	rk_mpp_kunit_drop_job(test, hw, job1);

	/* In a chain any core may finish a frame, whatever its slot holds. */
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, 0), 0);
	rk_mpp_hw_take_irq_status(hw);
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_interrupt(hw, 0x40));
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, 0), 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_take_irq_status(hw), 0x40U);
}

static struct kunit_case rk_mpp_power_test_cases[] = {
	KUNIT_CASE(rk_mpp_irq_register_lease_kunit),
	{}
};

static struct kunit_suite rk_mpp_power_test_suite = {
	.name = "rk_mpp_rewrite_power",
	.test_cases = rk_mpp_power_test_cases,
};

kunit_test_suite(rk_mpp_power_test_suite);
