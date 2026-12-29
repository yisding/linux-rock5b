// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

/*
 * The import of a plane decides which mapping it gets, and the addresses in
 * the request reach neither the engine nor the next run.
 */
static void rk_rga_run_map_kunit(struct kunit *test)
{
	struct rga_req req = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP, 128, 64),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64),
		/* Filled in, but the task does not use it. */
		.pat = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, &req, 1, 2);
	struct rk_rga_task *task = &job->tasks[0];
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_run *run = rk_rga_job_run(job);
	const struct rga_req *planned = &run->plan.req;
	struct rk_rga_import *imports;
	atomic_t *misaligned;

	imports = kunit_kcalloc(test, 2, sizeof(*imports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, imports);
	hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	misaligned = &hw->rga->stats.misaligned_base_reject_count;
	task->planes[RK_RGA_IMAGE_SRC][0] = &imports[1];
	task->planes[RK_RGA_IMAGE_SRC][1] = &imports[1];
	task->planes[RK_RGA_IMAGE_DST][0] = &imports[0];
	rk_rga_task_use_import_identities(&req, task);
	run->mem.maps[0].import = &imports[0];
	run->mem.maps[0].iova = 0x50000000;
	run->mem.maps[1].import = &imports[1];
	run->mem.maps[1].iova = 0x60000000;
	run->mem.count = 2;

	mutex_lock(&hw->run_lock);
	rk_rga_run_init_plan(run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), 0);
	KUNIT_EXPECT_EQ(test, planned->src.yrgb_addr, 0x60000000ULL);
	KUNIT_EXPECT_EQ(test, planned->src.uv_addr, 0x60000000ULL + 128 * 64);
	KUNIT_EXPECT_EQ(test, planned->src.v_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, planned->dst.yrgb_addr, 0x50000000ULL);
	KUNIT_EXPECT_EQ(test, planned->dst.uv_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, planned->pat.yrgb_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, run->mem.count, 2U);
	KUNIT_EXPECT_EQ(test, req.src.yrgb_addr, (u64)(uintptr_t)&imports[1]);

	/* Zero is an address like any other. */
	run->mem.maps[0].iova = 0x70000000;
	run->mem.maps[1].iova = 0;
	rk_rga_run_init_plan(run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), 0);
	KUNIT_EXPECT_EQ(test, planned->src.yrgb_addr, 0ULL);
	KUNIT_EXPECT_EQ(test, planned->src.uv_addr, 128ULL * 64);
	KUNIT_EXPECT_EQ(test, planned->dst.yrgb_addr, 0x70000000ULL);

	/* RGA3 cannot start a plane between two of its bus words. */
	KUNIT_EXPECT_EQ(test, atomic_read(misaligned), 0);
	run->mem.maps[0].iova = 0x70000000 + RK_RGA3_BASE_ALIGN / 2;
	rk_rga_run_init_plan(run);
	KUNIT_EXPECT_EQ(test, rk_rga_run_map(hw, run), -EINVAL);
	KUNIT_EXPECT_EQ(test, atomic_read(misaligned), 1);
	KUNIT_EXPECT_EQ(test, planned->dst.yrgb_addr, 0ULL);
	mutex_unlock(&hw->run_lock);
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
	run->mem.count = 1;
	run->mem.maps[0].hw = hw;
	run->mem.on_device = true;
	refcount_inc(&hw->refs);
	run->hw = hw;
	mutex_lock(&hw->run_lock);
	rk_rga_run_unmap(hw, run);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, run->mem.count, 0U);
	KUNIT_EXPECT_FALSE(test, run->mem.on_device);
}

static struct kunit_case rk_rga_map_test_cases[] = {
	KUNIT_CASE(rk_rga_run_map_kunit),
	KUNIT_CASE(rk_rga_task_dma_dir_kunit),
	KUNIT_CASE(rk_rga_dma_mapping_hw_lifetime_kunit),
	{ }
};

static struct kunit_suite rk_rga_map_test_suite = {
	.name = "rk_rga_rewrite_map",
	.test_cases = rk_rga_map_test_cases,
};

kunit_test_suite(rk_rga_map_test_suite);
