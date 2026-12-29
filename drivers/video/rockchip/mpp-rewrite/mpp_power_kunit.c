// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_power.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_power.h"
#include "mpp_run.h"

static void rk_mpp_irq_register_lease_kunit(struct kunit *test)
{
	struct rk_mpp_activation_ref active_ref = {};
	struct rk_mpp_irq_register_lease lease = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	unsigned long flags;
	bool lease_current;
	bool moved;
	u32 irq_status = 0;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	hw->regs_live_count = 1;
	job->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	job->current_activation->generation = 7;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->active_ref,
						    job->current_activation));

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_publish_register_lease(hw, 7), 0);
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_TRUE(test, lease_current);
	KUNIT_EXPECT_EQ(test, lease.register_epoch, 0ULL);
	KUNIT_EXPECT_EQ(test, lease.register_generation, 7ULL);
	rk_mpp_hw_record_irq_status(hw, &lease, 0x1234);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));
	KUNIT_EXPECT_EQ(test, irq_status, 0x1234U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));

	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	rk_mpp_hw_record_irq_status(hw, &lease, 0x5678);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	rk_mpp_hw_invalidate_register_lease(hw, 3);
	irq_status = U32_MAX;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_take_irq_status(hw, &irq_status));
	KUNIT_EXPECT_EQ(test, irq_status, 0U);
	KUNIT_EXPECT_EQ(test, hw->register_reset_epoch, 3ULL);

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_publish_register_lease(hw, 8), 0);
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_FALSE(test, lease_current);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);

	KUNIT_ASSERT_EQ(test, rk_mpp_hw_publish_register_lease(hw, 0), 0);
	raw_spin_lock_irqsave(&hw->regs_lock, flags);
	lease_current =
		rk_mpp_hw_irq_register_lease_snapshot_locked(hw, &lease);
	KUNIT_EXPECT_TRUE(test, lease_current);
	KUNIT_EXPECT_EQ(test, lease.register_epoch, 3ULL);
	KUNIT_EXPECT_EQ(test, lease.register_generation, 0ULL);
	raw_spin_unlock_irqrestore(&hw->regs_lock, flags);
	spin_lock_irqsave(&hw->lock, flags);
	moved = rk_mpp_activation_ref_move(&active_ref, &hw->active_ref);
	spin_unlock_irqrestore(&hw->lock, flags);
	KUNIT_ASSERT_TRUE(test, moved);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&active_ref));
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
