// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <kunit/platform_device.h>

static void rk_rga_hw_version_kunit(struct kunit *test)
{
	static const struct {
		const struct rk_rga_engine *engine;
		u32 offset;
		u32 raw;
		int ret;
		const char *str;
	} cases[] = {
		{ &rk_rga2_engine, RK_RGA2_VERSION_NUM, 0x03263318, 0,
		  "3.2.63318" },
		{ &rk_rga3_engine, RK_RGA3_VERSION_NUM, 0x30076831, 0,
		  "3.0.76831" },
		{ &rk_rga2_engine, RK_RGA2_VERSION_NUM, 0x03363318, -ENODEV,
		  "3.3.63318" },
		{ &rk_rga3_engine, RK_RGA3_VERSION_NUM, 0x30176831, -ENODEV,
		  "3.1.76831" },
		{ &rk_rga2_engine, RK_RGA2_VERSION_NUM, 0, -ENODEV,
		  "0.0.00000" },
	};
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	u32 raw;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs = (void __iomem *)regs;

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		hw->engine = cases[i].engine;
		regs[cases[i].offset / 4] = cases[i].raw;
		KUNIT_EXPECT_EQ(test, rk_rga_hw_read_version(hw, &raw),
				cases[i].ret);
		KUNIT_EXPECT_EQ(test, raw, cases[i].raw);
		KUNIT_EXPECT_STREQ(test, hw->version.str, cases[i].str);
	}
}

/* What the DMA API must know about each engine before the first mapping. */
static void rk_rga_engine_init_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct platform_device *pdev;
	u8 *sink;

	pdev = kunit_platform_device_alloc(test, "rga2-kunit",
					   PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	KUNIT_ASSERT_EQ(test, kunit_platform_device_add(test, pdev), 0);
	hw->dev = &pdev->dev;
	hw->engine = &rk_rga2_engine;
	KUNIT_ASSERT_EQ(test, rk_rga2_engine.init(hw), 0);
	KUNIT_EXPECT_EQ(test, dma_get_min_align_mask(hw->dev),
			(unsigned int)PAGE_SIZE - 1);
	sink = hw->rga2_mmu_sink;
	KUNIT_ASSERT_NOT_NULL(test, sink);
	KUNIT_EXPECT_EQ(test, sink[0], RK_RGA2_MMU_SINK_POISON);
	KUNIT_EXPECT_EQ(test, sink[RK_RGA2_MMU_SINK_PAGES * PAGE_SIZE - 1],
			RK_RGA2_MMU_SINK_POISON);

	pdev = kunit_platform_device_alloc(test, "rga3-kunit",
					   PLATFORM_DEVID_NONE);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	hw->dev = &pdev->dev;
	hw->engine = &rk_rga3_engine;
	KUNIT_ASSERT_EQ(test, rk_rga3_engine.init(hw), 0);
	KUNIT_EXPECT_EQ(test, dma_get_min_align_mask(hw->dev), 0U);
	KUNIT_EXPECT_EQ(test, hw->dev->bus_dma_limit, RK_RGA_IOMMU_DMA_LIMIT);

	/* A bus that reaches less keeps its limit. */
	hw->dev->bus_dma_limit = SZ_1G;
	KUNIT_ASSERT_EQ(test, rk_rga3_engine.init(hw), 0);
	KUNIT_EXPECT_EQ(test, hw->dev->bus_dma_limit, (u64)SZ_1G);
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
	KUNIT_CASE(rk_rga_hw_version_kunit),
	KUNIT_CASE(rk_rga_engine_init_kunit),
	KUNIT_CASE(rk_rga_iommu_fault_match_kunit),
	{ }
};

static struct kunit_suite rk_rga_drv_test_suite = {
	.name = "rk_rga_rewrite_drv",
	.test_cases = rk_rga_drv_test_cases,
};

kunit_test_suite(rk_rga_drv_test_suite);
