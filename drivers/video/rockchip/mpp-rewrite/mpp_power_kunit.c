// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_power.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_power.h"
#include "mpp_run.h"

static void rk_mpp_irq_register_lease_kunit(struct kunit *test)
{
	struct rk_mpp_irq_register_lease lease = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	unsigned long flags;
	bool lease_current;
	u32 irq_status = 0;
	u64 generation;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	hw->io.count = 1;
	generation = rk_mpp_kunit_run_job(test, hw, job);

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, generation), 0);
	raw_spin_lock_irqsave(&hw->io.lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_TRUE(test, lease_current);
	KUNIT_EXPECT_EQ(test, lease.register_epoch, 0ULL);
	KUNIT_EXPECT_EQ(test, lease.register_generation, generation);
	rk_mpp_hw_record_irq_status(hw, &lease, 0x1234);
	raw_spin_unlock_irqrestore(&hw->io.lock, flags);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));
	KUNIT_EXPECT_EQ(test, irq_status, 0x1234U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));

	raw_spin_lock_irqsave(&hw->io.lock, flags);
	rk_mpp_hw_record_irq_status(hw, &lease, 0x5678);
	raw_spin_unlock_irqrestore(&hw->io.lock, flags);
	rk_mpp_hw_close_window(hw, 3);
	irq_status = U32_MAX;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));
	KUNIT_EXPECT_EQ(test, irq_status, 0U);
	KUNIT_EXPECT_EQ(test, hw->io.reset_epoch, 3ULL);

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, generation + 1), 0);
	raw_spin_lock_irqsave(&hw->io.lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_FALSE(test, lease_current);
	raw_spin_unlock_irqrestore(&hw->io.lock, flags);

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(hw, 0), 0);
	raw_spin_lock_irqsave(&hw->io.lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_TRUE(test, lease_current);
	KUNIT_EXPECT_EQ(test, lease.register_epoch, 3ULL);
	KUNIT_EXPECT_EQ(test, lease.register_generation, 0ULL);
	raw_spin_unlock_irqrestore(&hw->io.lock, flags);

	rk_mpp_kunit_drop_job(test, hw, job);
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
