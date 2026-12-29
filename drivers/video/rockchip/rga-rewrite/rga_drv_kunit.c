// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_clock_count_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_rga_validate_clock_count(-EPROBE_DEFER),
			-EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, rk_rga_validate_clock_count(0), -EINVAL);
	KUNIT_EXPECT_EQ(test, rk_rga_validate_clock_count(3), 3);
}

static void rk_rga_mmio_size_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA2_MIN_REG_SIZE,
						  RK_RGA2_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA2_MIN_REG_SIZE,
						  RK_RGA2_MIN_REG_SIZE),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA3_MIN_REG_SIZE,
						  RK_RGA3_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_mmio_size(RK_RGA3_MIN_REG_SIZE,
						  RK_RGA3_MIN_REG_SIZE),
			0);
}

static void rk_rga_hw_version_kunit(struct kunit *test)
{
	const struct rk_rga_hw_match rga2_match = {
		.type = RK_RGA_HW_RGA2,
		.version_major = 3,
		.version_minor = 2,
		.version_revision = 0x63318,
	};
	const struct rk_rga_hw_match rga3_match = {
		.type = RK_RGA_HW_RGA3,
		.version_major = 3,
		.version_minor = 0,
		.version_revision = 0x76831,
	};
	struct rga_version_t version = {};

	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga2_match, 0x03263318,
						   &version),
			0);
	KUNIT_EXPECT_STREQ(test, version.str, "3.2.63318");
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga3_match, 0x30076831,
						   &version),
			0);
	KUNIT_EXPECT_STREQ(test, version.str, "3.0.76831");

	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga2_match, 0x03363318,
						   &version),
			-ENODEV);
	KUNIT_EXPECT_STREQ(test, version.str, "3.3.63318");
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga3_match, 0x30176831,
						   &version),
			-ENODEV);
	KUNIT_EXPECT_STREQ(test, version.str, "3.1.76831");
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_hw_version(&rga2_match, 0, &version),
			-ENODEV);
}

static void rk_rga_iommu_fault_match_kunit(struct kunit *test)
{
	struct rk_rga_iommu_fault_match_fixture {
		struct iommu_domain domain0;
		struct iommu_domain domain1;
		struct iommu_domain domain2;
		struct device_node node0;
		struct device_node node1;
		struct device_node node2;
		struct device iommu_dev;
		struct device unknown_dev;
		struct rk_rga_hw hw0;
		struct rk_rga_hw hw1;
		struct rk_rga_hw hw2;
	} *fixture;
	struct device *iommu_dev;
	struct rk_rga_hw *hw0;
	struct rk_rga_hw *hw1;
	struct rk_rga_hw *hw2;
	LIST_HEAD(fault_hws);

	fixture = kunit_kzalloc(test, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);

	iommu_dev = &fixture->iommu_dev;
	iommu_dev->of_node = &fixture->node1;

	hw0 = &fixture->hw0;
	hw0->iommu_domain = &fixture->domain0;
	hw0->iommu_node = &fixture->node0;
	hw1 = &fixture->hw1;
	hw1->iommu_domain = &fixture->domain0;
	hw1->iommu_node = &fixture->node1;
	hw2 = &fixture->hw2;
	hw2->iommu_domain = &fixture->domain1;
	hw2->iommu_node = &fixture->node1;

	INIT_LIST_HEAD(&hw0->fault_node);
	INIT_LIST_HEAD(&hw1->fault_node);
	INIT_LIST_HEAD(&hw2->fault_node);
	list_add_tail(&hw0->fault_node, &fault_hws);
	list_add_tail(&hw1->fault_node, &fault_hws);
	list_add_tail(&hw2->fault_node, &fault_hws);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    hw1);

	iommu_dev->of_node = &fixture->node2;
	hw0->dev = iommu_dev;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       iommu_dev),
			    hw0);

	fixture->unknown_dev.of_node = &fixture->node2;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       &fixture->unknown_dev),
			    NULL);

	iommu_dev->of_node = &fixture->node1;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain1,
						       iommu_dev),
			    hw2);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain0,
						       NULL),
			    hw0);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_iommu_find_fault_hw(&fault_hws,
						       &fixture->domain2,
						       iommu_dev),
			    NULL);
}

static struct kunit_case rk_rga_drv_test_cases[] = {
	KUNIT_CASE(rk_rga_clock_count_kunit),
	KUNIT_CASE(rk_rga_mmio_size_kunit),
	KUNIT_CASE(rk_rga_hw_version_kunit),
	KUNIT_CASE(rk_rga_iommu_fault_match_kunit),
	{ }
};

static struct kunit_suite rk_rga_drv_test_suite = {
	.name = "rk_rga_rewrite_drv",
	.test_cases = rk_rga_drv_test_cases,
};

kunit_test_suite(rk_rga_drv_test_suite);
