// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_iova_import_identity_kunit(struct kunit *test)
{
	u8 core_a_token;
	u8 core_b_token;
	struct device *core_a_dev = (struct device *)&core_a_token;
	struct device *core_b_dev = (struct device *)&core_b_token;
	struct rk_rga_hw *core_a;
	struct rk_rga_hw *core_b;
	struct rk_rga_import import_a = { };
	struct rk_rga_import import_b = { };
	struct rk_rga_mapping mappings[] = {
		{
			.import = &import_a,
			.dev = core_a_dev,
			.iova = 0x50000000,
		},
		{
			.import = &import_b,
			.dev = core_a_dev,
			.iova = 0x60000000,
		},
		{
			.import = &import_b,
			.dev = core_b_dev,
			.iova = 0x70000000,
		},
	};
	struct rga_req req = {};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &req, 1, 0);
	struct rk_rga_import *planes[RK_RGA_PLANES] = { &import_b };
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x50000000, RK_RGA_FORMAT_RGBA_8888,
				  16, 16);

	core_a = rk_rga_kunit_alloc_hw(test);
	core_b = rk_rga_kunit_alloc_hw(test);
	job->first_run.mem.maps = mappings;
	job->first_run.mem.count = ARRAY_SIZE(mappings);
	core_a->dev = core_a_dev;
	core_b->dev = core_b_dev;
	mappings[0].hw = core_a;
	mappings[1].hw = core_a;
	mappings[2].hw = core_b;

	refcount_set(&import_a.refs, 1);
	refcount_set(&import_b.refs, 1);

	/*
	 * The image address deliberately equals A's core-A IOVA. Rebase
	 * must select B's core-A mapping by import identity, not short-circuit
	 * on the colliding numeric address.
	 */
	KUNIT_ASSERT_EQ(test,
			rk_rga_job_rebase_img_to_hw(job, &img, planes,
						    core_a,
						    RK_RGA2_MMU_SRC0),
			0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)0x60000000);

	/* A later core handoff remains tied to B despite the mutated address. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_job_rebase_img_to_hw(job, &img, planes,
						    core_b,
						    RK_RGA2_MMU_SRC0),
			0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)0x70000000);
	KUNIT_EXPECT_EQ(test, job->first_run.mem.count, ARRAY_SIZE(mappings));
	KUNIT_EXPECT_EQ(test, refcount_read(&import_a.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&import_b.refs), 1);
}

/* Only the running task's destination is mapped for writing. */
static void rk_rga_task_dma_dir_kunit(struct kunit *test)
{
	struct rk_rga_import y = {};
	struct rk_rga_import uv = {};
	struct rk_rga_import dst = {};
	struct rk_rga_task task = {
		.planes = {
			[RK_RGA_IMAGE_SRC] = { &y, &uv },
			[RK_RGA_IMAGE_DST] = { &dst },
		},
	};

	KUNIT_EXPECT_EQ(test, rk_rga_task_dma_dir(&task, &uv), DMA_TO_DEVICE);
	KUNIT_EXPECT_EQ(test, rk_rga_task_dma_dir(&task, &dst),
			DMA_BIDIRECTIONAL);
	task.planes[RK_RGA_IMAGE_DST][1] = &uv;
	KUNIT_EXPECT_EQ(test, rk_rga_task_dma_dir(&task, &uv),
			DMA_BIDIRECTIONAL);
}

static void rk_rga_dma_mapping_hw_lifetime_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_run *run = rk_rga_kunit_run(test, NULL);

	hw->regs_live_count = 1;
	run->mem.maps = kcalloc(1, sizeof(*run->mem.maps), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, run->mem.maps);
	run->mem.count = 1;
	run->mem.maps[0].hw = hw;
	run->mem.on_device = true;
	refcount_inc(&hw->refs);
	run->hw = hw;
	mutex_lock(&hw->run_lock);
	rk_rga_run_unmap(hw, run);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, run->mem.maps, NULL);
	KUNIT_EXPECT_EQ(test, run->mem.count, 0U);
	KUNIT_EXPECT_FALSE(test, run->mem.on_device);
}

static struct kunit_case rk_rga_map_test_cases[] = {
	KUNIT_CASE(rk_rga_iova_import_identity_kunit),
	KUNIT_CASE(rk_rga_task_dma_dir_kunit),
	KUNIT_CASE(rk_rga_dma_mapping_hw_lifetime_kunit),
	{ }
};

static struct kunit_suite rk_rga_map_test_suite = {
	.name = "rk_rga_rewrite_map",
	.test_cases = rk_rga_map_test_cases,
};

kunit_test_suite(rk_rga_map_test_suite);
