// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_iommu_refresh_kunit(struct kunit *test)
{
	static const struct rk_rga_engine engine = { .name = "kunit" };
	struct rk_rga_service *rga;
	struct rk_rga_hw hw = {
		.engine = &engine,
		.irq = IRQ_NOTCONNECTED,
	};

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw.rga = rga;
	mutex_init(&hw.run_lock);
	spin_lock_init(&hw.job_lock);
	atomic_set(&rga->stats.iommu_refresh_count, 0);
	atomic_set(&rga->stats.recovery_failure_count, 0);

	/* A core without translation has nothing to restore after a reset. */
	mutex_lock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_refresh_iommu(&hw), 0);
	rk_rga_hw_restore_iommu_after_reset(&hw);
	mutex_unlock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.iommu_refresh_count), 0);
	KUNIT_EXPECT_FALSE(test, hw.recovery_failed);

	/*
	 * The fixture core has no struct device, so no Rockchip MMU serves it
	 * and the provider refuses the restore.  A restore that fails must not
	 * be counted, and must quarantine the core instead of leaving it
	 * startable behind an MMU that may not translate.
	 */
	hw.has_iommu = true;
	mutex_lock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_refresh_iommu(&hw), -ENODEV);
	KUNIT_EXPECT_FALSE(test, hw.recovery_failed);
	rk_rga_hw_restore_iommu_after_reset(&hw);
	mutex_unlock(&hw.run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.iommu_refresh_count), 0);
	KUNIT_EXPECT_TRUE(test, hw.recovery_failed);
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(&hw));
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.recovery_failure_count),
			1);
}

/*
 * Whoever ends the run that a core dies of, and whether its engine or its MMU
 * did not come back: the line stays masked, once.
 */
static void rk_rga_dead_core_line_masked_kunit(struct kunit *test)
{
	for (enum rk_rga_claim why = 0; why <= RK_RGA_CLAIM_ABORT; why++) {
		for (u32 stopped = 0; stopped < 2; stopped++) {
			struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
			struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
			struct rk_rga_kunit_engine *engine =
				rk_rga_kunit_engine_of(hw);
			int failures;

			rk_rga_kunit_add_line(test, hw);
			KUNIT_ASSERT_FALSE(test, rk_rga_kunit_line_masked(hw));
			/* No Rockchip MMU serves it, so none is restored. */
			hw->has_iommu = true;
			engine->reset_result = stopped ? 0 : -ETIMEDOUT;
			engine->irq.error = -EFAULT;
			rk_rga_kunit_install(hw, job);

			switch (why) {
			case RK_RGA_CLAIM_IRQ:
				KUNIT_EXPECT_EQ(test, rk_rga_irq_handler(0, hw),
						IRQ_WAKE_THREAD);
				rk_rga_irq_thread(0, hw);
				break;
			case RK_RGA_CLAIM_RECOVER:
				rk_rga_hw_note_fault(hw);
				flush_delayed_work(&hw->recover_work);
				break;
			case RK_RGA_CLAIM_ABORT:
				hw->removing = true;
				rk_rga_sched_abort(hw, NULL, -ENODEV);
			}

			/* Only the interrupt thread cannot wait for itself. */
			KUNIT_EXPECT_EQ(test, engine->reset_masked,
					why != RK_RGA_CLAIM_IRQ);
			KUNIT_EXPECT_TRUE(test, hw->recovery_failed);
			KUNIT_EXPECT_EQ(test, job->done, (bool)stopped);
			KUNIT_EXPECT_TRUE_MSG(test, rk_rga_kunit_line_masked(hw),
					      "reason %d stopped %u", why,
					      stopped);
			KUNIT_EXPECT_EQ(test, rk_rga_irq_handler(0, hw),
					IRQ_HANDLED);

			/* A later abort, as remove does it, masks it no more. */
			engine->reset_result = 0;
			hw->removing = true;
			KUNIT_EXPECT_EQ(test,
					rk_rga_sched_abort(hw, NULL, -ENODEV), 0);
			KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
			KUNIT_EXPECT_TRUE(test, rk_rga_kunit_line_masked(hw));
			if (rk_rga_kunit_line_masked(hw))
				enable_irq(hw->irq);
			KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));
			failures = atomic_read(&hw->rga->stats.recovery_failure_count);
			KUNIT_EXPECT_EQ(test, failures, 1);
		}
	}
}

/* The gate against every combination of what can shut it. */
static void rk_rga_gate_table_kunit(struct kunit *test)
{
	/* By the highest bit of the state; the two failures are alike. */
	static const int expected[] = { 0, -EAGAIN, -EIO, -EIO, -ENODEV };
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);

	for (u32 state = 0; state < BIT(4); state++) {
		int gate;

		hw->suspended = state & BIT(0);
		hw->resume_failed = state & BIT(1);
		hw->recovery_failed = state & BIT(2);
		hw->removing = state & BIT(3);

		spin_lock_irq(&hw->job_lock);
		gate = rk_rga_hw_gate_locked(hw);
		spin_unlock_irq(&hw->job_lock);
		KUNIT_EXPECT_EQ_MSG(test, gate, expected[fls(state)],
				    "state %#x", state);
		/* Only sleep and nothing else lets jobs wait. */
		KUNIT_EXPECT_EQ_MSG(test, rk_rga_hw_accepting_jobs(hw),
				    state < BIT(1), "state %#x", state);
	}
}

static struct kunit_case rk_rga_core_test_cases[] = {
	KUNIT_CASE(rk_rga_iommu_refresh_kunit),
	KUNIT_CASE(rk_rga_dead_core_line_masked_kunit),
	KUNIT_CASE(rk_rga_gate_table_kunit),
	{ }
};

static struct kunit_suite rk_rga_core_test_suite = {
	.name = "rk_rga_rewrite_core",
	.test_cases = rk_rga_core_test_cases,
};

kunit_test_suite(rk_rga_core_test_suite);
