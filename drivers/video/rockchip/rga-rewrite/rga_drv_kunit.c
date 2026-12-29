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

static int rk_rga_kunit_suspend_result;
static int rk_rga_kunit_resume_result;

static int rk_rga_kunit_runtime_suspend(struct device *dev)
{
	return rk_rga_kunit_suspend_result;
}

static int rk_rga_kunit_runtime_resume(struct device *dev)
{
	return rk_rga_kunit_resume_result;
}

/* Power that does not have to go or to come back. */
static struct dev_pm_domain rk_rga_kunit_pm_domain = {
	.ops = {
		.runtime_suspend = rk_rga_kunit_runtime_suspend,
		.runtime_resume = rk_rga_kunit_runtime_resume,
	},
};

/* A fake core that is idle and in use, so that sleep has to ask its power. */
static struct rk_rga_hw *rk_rga_kunit_sleeper(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);

	hw->regs_live_count = 0;
	rk_rga_kunit_bind(test, hw);
	dev_pm_domain_set(hw->dev, &rk_rga_kunit_pm_domain);
	rk_rga_kunit_suspend_result = 0;
	rk_rga_kunit_resume_result = 0;
	/* One user and the PM core. */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(hw->dev), 0);
	pm_runtime_get_noresume(hw->dev);

	return hw;
}

static void rk_rga_kunit_wake_up(struct rk_rga_hw *hw)
{
	pm_runtime_put_noidle(hw->dev);
	pm_runtime_put_noidle(hw->dev);
	dev_pm_domain_set(hw->dev, NULL);
}

/*
 * The interrupt line is masked once for as long as a core sleeps, whatever
 * happens in between.  Otherwise a good resume leaves it masked, and every job
 * from then on ends by its deadline.
 */
static void rk_rga_resume_failed_then_good_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_sleeper(test);
	struct rk_rga_job *parked = rk_rga_kunit_bare_job(test);

	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_line_masked(hw));
	KUNIT_EXPECT_TRUE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_EQ(test, rk_rga_hw_resume(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));

	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
	rk_rga_kunit_resume_result = -EIO;
	rk_rga_kunit_park(hw, parked);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_resume(hw->dev), -EIO);
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_line_masked(hw));
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(hw));
	/* It could wait for the next resume without end. */
	KUNIT_EXPECT_TRUE(test, parked->done);
	KUNIT_EXPECT_EQ(test, parked->result, -EIO);

	/* The core is not dead: the next sleep can bring it back. */
	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(hw));
	rk_rga_kunit_resume_result = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_resume(hw->dev), 0);
	KUNIT_EXPECT_TRUE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));

	rk_rga_kunit_wake_up(hw);
}

/* A job that comes while a core sleeps, or only tries to, starts afterwards. */
static void rk_rga_sleep_keeps_jobs_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_sleeper(test);
	struct rk_rga_session *session;
	struct rk_rga_job *job;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	rk_rga_session_init(session, hw->rga);

	/* A job that parked during the attempt refuses it, and starts. */
	job = rk_rga_kunit_startable_job(test, session, 1, 0);
	rk_rga_kunit_park(hw, job);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), -EBUSY);
	KUNIT_ASSERT_PTR_EQ(test, hw->active, job);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), -EBUSY);
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));
	rk_rga_kunit_interrupt(test, hw);
	KUNIT_EXPECT_TRUE(test, job->done);

	/* The core stays awake if its power does not go. */
	rk_rga_kunit_suspend_result = -EIO;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), -EIO);
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));
	KUNIT_EXPECT_FALSE(test, hw->suspended);

	/* It takes a job while it sleeps, and starts it when it is awake. */
	rk_rga_kunit_suspend_result = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
	job = rk_rga_kunit_startable_job(test, session, 1, 0);
	refcount_inc(&hw->refs);
	KUNIT_EXPECT_EQ(test, rk_rga_sched_queue_on_hw(job, hw, true), 0);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_resume(hw->dev), 0);
	KUNIT_ASSERT_PTR_EQ(test, hw->active, job);
	rk_rga_kunit_interrupt(test, hw);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, 0);

	rk_rga_kunit_wake_up(hw);
}

/* What probe leaves behind, as far as remove looks at it. */
static struct platform_device *rk_rga_kunit_probed(struct kunit *test,
						   struct rk_rga_hw *hw)
{
	rk_rga_kunit_bind(test, hw);
	list_add_tail(&hw->node, &hw->rga->hw_list);
	hw->rga->hw_count++;

	return to_platform_device(hw->dev);
}

struct rk_rga_kunit_hw_user {
	struct delayed_work work;
	struct rk_rga_hw *hw;
	bool gone;
};

static void rk_rga_kunit_hw_user_work(struct work_struct *work)
{
	struct rk_rga_kunit_hw_user *user =
		container_of(to_delayed_work(work), struct rk_rga_kunit_hw_user,
			     work);

	WRITE_ONCE(user->gone, true);
	rk_rga_hw_put(user->hw);
}

/*
 * Remove and shutdown end all jobs of a core.  Remove also waits until nobody
 * uses the core any more.
 */
static void rk_rga_kunit_remove(struct kunit *test, bool shutdown)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct platform_device *pdev = rk_rga_kunit_probed(test, hw);
	struct rk_rga_job *running = rk_rga_kunit_bare_job(test);
	struct rk_rga_job *queued = rk_rga_kunit_bare_job(test);
	struct rk_rga_kunit_hw_user *user;
	int result = shutdown ? -ESHUTDOWN : -ENODEV;

	user = kunit_kzalloc(test, sizeof(*user), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, user);
	user->hw = hw;
	INIT_DELAYED_WORK(&user->work, rk_rga_kunit_hw_user_work);

	rk_rga_kunit_install(hw, running);
	rk_rga_kunit_park(hw, queued);
	if (shutdown)
		rk_rga_hw_shutdown(pdev);
	refcount_inc(&hw->refs);
	schedule_delayed_work(&user->work, msecs_to_jiffies(50));
	rk_rga_hw_remove(pdev);

	KUNIT_EXPECT_TRUE(test, READ_ONCE(user->gone));
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, hw->rga->hw_count, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->rga->hw_list));
	KUNIT_EXPECT_TRUE(test, running->done);
	KUNIT_EXPECT_EQ(test, running->result, result);
	KUNIT_EXPECT_TRUE(test, queued->done);
	KUNIT_EXPECT_EQ(test, queued->result, result);
	flush_delayed_work(&user->work);
}

static void rk_rga_remove_kunit(struct kunit *test)
{
	rk_rga_kunit_remove(test, false);
	rk_rga_kunit_remove(test, true);
}

/* What can have masked the line before a core is removed. */
#define RK_RGA_KUNIT_DEAD	BIT(0)
#define RK_RGA_KUNIT_ASLEEP	BIT(1)
#define RK_RGA_KUNIT_SHUT_DOWN	BIT(2)
#define RK_RGA_KUNIT_MASKS	BIT(3)

/* Whoever shares the line of a core has it back when the core is gone. */
static void rk_rga_remove_unmasks_line_kunit(struct kunit *test)
{
	for (u32 masks = 0; masks < RK_RGA_KUNIT_MASKS; masks++) {
		struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
		struct platform_device *pdev = rk_rga_kunit_probed(test, hw);

		hw->regs_live_count = 0;
		if (masks & RK_RGA_KUNIT_DEAD) {
			struct rk_rga_kunit_engine *engine =
				rk_rga_kunit_engine_of(hw);

			engine->reset_result = -ETIMEDOUT;
			rk_rga_kunit_install(hw, rk_rga_kunit_bare_job(test));
			KUNIT_EXPECT_NE(test, rk_rga_hw_abort_jobs(hw, -EIO), 0);
			engine->reset_result = 0;
			KUNIT_EXPECT_EQ(test, rk_rga_hw_abort_jobs(hw, -EIO), 0);
		}
		if (masks & RK_RGA_KUNIT_ASLEEP)
			KUNIT_EXPECT_EQ(test, rk_rga_hw_suspend(hw->dev), 0);
		if (masks & RK_RGA_KUNIT_SHUT_DOWN)
			rk_rga_hw_shutdown(pdev);
		KUNIT_EXPECT_EQ_MSG(test, rk_rga_kunit_line_masked(hw),
				    masks != 0, "masks %#x", masks);

		rk_rga_hw_remove(pdev);
		KUNIT_EXPECT_FALSE_MSG(test, rk_rga_kunit_line_masked(hw),
				       "masks %#x", masks);
	}
}

static struct kunit_case rk_rga_drv_test_cases[] = {
	KUNIT_CASE(rk_rga_hw_version_kunit),
	KUNIT_CASE(rk_rga_engine_init_kunit),
	KUNIT_CASE(rk_rga_resume_failed_then_good_kunit),
	KUNIT_CASE(rk_rga_sleep_keeps_jobs_kunit),
	KUNIT_CASE(rk_rga_remove_kunit),
	KUNIT_CASE(rk_rga_remove_unmasks_line_kunit),
	{ }
};

static struct kunit_suite rk_rga_drv_test_suite = {
	.name = "rk_rga_rewrite_drv",
	.test_cases = rk_rga_drv_test_cases,
};

kunit_test_suite(rk_rga_drv_test_suite);
