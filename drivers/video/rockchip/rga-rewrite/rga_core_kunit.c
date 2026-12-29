// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_iommu_refresh_kunit(struct kunit *test)
{
	static const struct rk_rga_engine engine = { .name = "kunit" };
	struct rk_rga_service *rga;
	struct iommu_domain domain = {};
	struct rk_rga_hw hw = {
		.engine = &engine,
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
	hw.iommu_domain = &domain;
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

static struct kunit_case rk_rga_core_test_cases[] = {
	KUNIT_CASE(rk_rga_iommu_refresh_kunit),
	{ }
};

static struct kunit_suite rk_rga_core_test_suite = {
	.name = "rk_rga_rewrite_core",
	.test_cases = rk_rga_core_test_cases,
};

kunit_test_suite(rk_rga_core_test_suite);
