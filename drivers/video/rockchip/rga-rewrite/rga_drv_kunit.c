// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <kunit/platform_device.h>
#include <linux/pm_domain.h>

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

static int rk_rga_kunit_resume_result;

static int rk_rga_kunit_runtime_suspend(struct device *dev)
{
	return 0;
}

static int rk_rga_kunit_runtime_resume(struct device *dev)
{
	return rk_rga_kunit_resume_result;
}

/* Power that does not have to come back. */
static struct dev_pm_domain rk_rga_kunit_pm_domain = {
	.ops = {
		.runtime_suspend = rk_rga_kunit_runtime_suspend,
		.runtime_resume = rk_rga_kunit_runtime_resume,
	},
};

/*
 * The interrupt line is masked once for as long as a core sleeps, whatever
 * happens in between.  Otherwise a good resume leaves it masked, and every job
 * from then on ends by its deadline.
 */
static void rk_rga_resume_failed_then_good_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);

	hw->regs_live_count = 0;
	rk_rga_kunit_add_line(test, hw);
	rk_rga_kunit_add_device(test, hw);
	dev_set_drvdata(hw->dev, hw);
	dev_pm_domain_set(hw->dev, &rk_rga_kunit_pm_domain);
	/* One user and the PM core: a device in use has to be resumed. */
	rk_rga_kunit_resume_result = 0;
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(hw->dev), 0);
	pm_runtime_get_noresume(hw->dev);

	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_line_masked(hw));
	KUNIT_EXPECT_TRUE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_EQ(test, rk_rga_hw_resume(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));

	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
	rk_rga_kunit_resume_result = -EIO;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_resume(hw->dev), -EIO);
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_line_masked(hw));
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(hw));

	/* The core is not dead: the next sleep can bring it back. */
	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(hw));
	rk_rga_kunit_resume_result = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_resume(hw->dev), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));

	pm_runtime_put_noidle(hw->dev);
	pm_runtime_put_noidle(hw->dev);
	dev_pm_domain_set(hw->dev, NULL);
}

static struct kunit_case rk_rga_drv_test_cases[] = {
	KUNIT_CASE(rk_rga_hw_version_kunit),
	KUNIT_CASE(rk_rga_engine_init_kunit),
	KUNIT_CASE(rk_rga_resume_failed_then_good_kunit),
	{ }
};

static struct kunit_suite rk_rga_drv_test_suite = {
	.name = "rk_rga_rewrite_drv",
	.test_cases = rk_rga_drv_test_cases,
};

kunit_test_suite(rk_rga_drv_test_suite);
