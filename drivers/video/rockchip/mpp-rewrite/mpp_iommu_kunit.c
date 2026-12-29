// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_iommu.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_iommu.h"

static void rk_mpp_iommu_fault_match_kunit(struct kunit *test)
{
	struct rk_mpp_iommu_fault_match_fixture {
		struct iommu_domain domain0;
		struct iommu_domain domain1;
		struct iommu_domain domain2;
		struct device_node node0;
		struct device_node node1;
		struct device_node node2;
		struct device iommu_dev;
		struct device master_dev0;
		struct device master_dev1;
		struct rk_mpp_hw hw0;
		struct rk_mpp_hw hw1;
		struct rk_mpp_hw hw2;
	} *fixture;
	struct device *iommu_dev;
	struct rk_mpp_hw *hw0;
	struct rk_mpp_hw *hw1;
	struct rk_mpp_hw *hw2;
	LIST_HEAD(fault_hws);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);

	iommu_dev = &fixture->iommu_dev;
	iommu_dev->of_node = &fixture->node1;

	hw0 = &fixture->hw0;
	hw0->dev = &fixture->master_dev0;
	hw0->iommu.domain = &fixture->domain0;
	hw0->iommu.node = &fixture->node0;
	hw1 = &fixture->hw1;
	hw1->dev = &fixture->master_dev1;
	hw1->iommu.domain = &fixture->domain0;
	hw1->iommu.node = &fixture->node1;
	hw2 = &fixture->hw2;
	hw2->iommu.domain = &fixture->domain1;
	hw2->iommu.node = &fixture->node1;

	INIT_LIST_HEAD(&hw0->iommu.fault_link);
	INIT_LIST_HEAD(&hw1->iommu.fault_link);
	INIT_LIST_HEAD(&hw2->iommu.fault_link);
	list_add_tail(&hw0->iommu.fault_link, &fault_hws);
	list_add_tail(&hw1->iommu.fault_link, &fault_hws);
	list_add_tail(&hw2->iommu.fault_link, &fault_hws);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    hw1);

	iommu_dev->of_node = &fixture->node2;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    NULL);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       &fixture->master_dev1),
			    hw1);

	iommu_dev->of_node = &fixture->node1;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain1,
						       iommu_dev),
			    hw2);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       NULL),
			    hw0);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_mpp_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain2,
						       iommu_dev),
			    NULL);
}

static void rk_mpp_iommu_refresh_kunit(struct kunit *test)
{
	static const struct iommu_domain_ops iommu_ops;
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	atomic_t *refreshes = &srv->counters.iommu_refresh_count;
	struct iommu_domain domain = { .ops = &iommu_ops };

	hw->srv = srv;
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh(hw, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 0);

	hw->iommu.domain = &domain;
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh(hw, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 1);

	/*
	 * Only a reset of the core may replay the Rockchip enable sequence,
	 * which takes the MMU through paging off. The provider rejects the
	 * device-less core, so the restore shows as -ENODEV and its absence
	 * as the counted flush.
	 */
	hw->iommu.provider = RK_MPP_IOMMU_ROCKCHIP;
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh(hw, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 1);
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh(hw, false), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 2);
	/* A core that was cut off from memory must not get its MMU back. */
	hw->power.terminally_stopped = true;
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh(hw, true), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 2);
	mutex_unlock(&hw->run_lock);
}

static struct kunit_case rk_mpp_iommu_test_cases[] = {
	KUNIT_CASE(rk_mpp_iommu_fault_match_kunit),
	KUNIT_CASE(rk_mpp_iommu_refresh_kunit),
	{}
};

static struct kunit_suite rk_mpp_iommu_test_suite = {
	.name = "rk_mpp_rewrite_iommu",
	.test_cases = rk_mpp_iommu_test_cases,
};

kunit_test_suite(rk_mpp_iommu_test_suite);
