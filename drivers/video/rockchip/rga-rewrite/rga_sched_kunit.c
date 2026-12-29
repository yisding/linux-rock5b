// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_raster_stride_backend_mask_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGB_888,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 type_mask = 0;

	task.yuv2rgb_mode = 0;
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_888,
				    4, 4);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_888,
				    4, 4);
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_888,
				    80, 4);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_888,
				    80, 4);
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 18, 4);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 18, 4);
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/* Both backends accept the inclusive 32 KiB byte-stride boundary. */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_RGBA_8888, 80, 16);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 80, 16);
	task.src.vir_w = 8192;
	task.dst.vir_w = 8192;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	/* 8208 RGBA pixels are 32,832 bytes and must reach neither backend. */
	task.src.vir_w = 8208;
	task.dst.vir_w = 8208;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/*
	 * The compact-10 ABI carries vir_w as the byte stride itself, and
	 * both backends now honor it — the inclusive boundary reaches all.
	 */
	task = rk_rga_ffmpeg_bitblt_task(
		RK_RGA_FORMAT_YCBCR_420_SP_10B, RK_RGA_FORMAT_RGBA_8888);
	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE + 4;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
}

/*
 * RGA2E is the fallback for everything RGA3 refuses, and its emitters program
 * whatever geometry validation lets through.  Pin the BSP rga2e_data envelope
 * (2x2 floor, 4096x4096 written window, 1/16x..16x per axis) as a type-mask
 * verdict, so an out-of-range request never selects an RGA2 core.
 */
static void rk_rga2_envelope_backend_mask_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 type_mask = 0;

	task.yuv2rgb_mode = 0;
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGBA_8888,
				    80, 16);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
				    80, 16);
	task.src.vir_w = 8192;
	task.dst.vir_w = 8192;

	/* A 4096-wide written window reaches both backends ... */
	task.src.act_w = 4096;
	task.dst.act_w = 4096;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);

	/* ... a wider one is RGA3-only instead of being load-balanced. */
	task.src.act_w = 4112;
	task.dst.act_w = 4112;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA3);

	task.core = BIT(2);
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
	task.core = 0;

	/* 2x2 is below RGA3's 68x2 floor and exactly on RGA2E's. */
	task.src.act_w = 2;
	task.src.act_h = 2;
	task.dst.act_w = 2;
	task.dst.act_h = 2;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_h = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task.dst.act_h = 2;
	task.src.act_w = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/* Horizontal: exactly 16x down and up stay on RGA2E, more does not. */
	task.src.act_w = 1280;
	task.src.act_h = 16;
	task.dst.act_w = 80;
	task.dst.act_h = 16;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_w = 79;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task.src.act_w = 80;
	task.dst.act_w = 1280;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_w = 1281;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/* Vertical: 32 -> 2 is 16x, 48 -> 2 is not. */
	task.dst.act_w = 80;
	task.src.vir_h = 48;
	task.src.act_h = 32;
	task.dst.act_h = 2;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.src.act_h = 48;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/*
	 * librga submits a 90-degree destination window pre-swapped, and the
	 * scaler pairs the source with that wire form: 1280 -> 80 is 16x here
	 * even though the canvas-oriented destination is 16 pixels wide.
	 */
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	task.src.act_w = 1280;
	task.src.act_h = 16;
	task.dst.vir_h = 80;
	task.dst.act_w = 80;
	task.dst.act_h = 16;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.act_w = 79;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	/*
	 * Color fill has no RGA3 fallback.  Only the active window is capped:
	 * a 4096-wide fill may still end at the 8192 canvas edge.
	 */
	task = rk_rga_fill_task(0);
	task.dst.vir_w = 8192;
	task.dst.x_offset = 4096;
	task.dst.act_w = 4096;
	type_mask = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);

	task.dst.x_offset = 0;
	task.dst.act_w = 4100;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task.dst.act_w = 64;
	task.dst.act_h = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
}

static void rk_rga_rga3_misaligned_userptr_prefers_rga2_kunit(
	struct kunit *test)
{
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP, 320, 240),
		.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_YCBCR_420_SP, 320, 240),
	};
	struct rk_rga_import src = {
		.type = RK_RGA_IMPORT_USERPTR,
		.page_offset = 0x4c0,
	};
	struct rk_rga_import dst = {
		.type = RK_RGA_IMPORT_DMABUF,
	};
	struct rk_rga_task_imports task_imports = {
		.src = { .yrgb = &src, .uv = &src },
		.dst = { .yrgb = &dst, .uv = &dst },
	};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_imports = &task_imports,
		.task_count = 1,
		.import_count = 2,
	};
	u32 type_mask;

	/* A 16-byte aligned USERPTR source may run on either engine. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA2);

	/* videotestsrc's 8-byte aligned NV12 frame goes to RGA2 only. */
	src.page_offset = 0x4c8;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA2);

	/* The same holds for a misaligned USERPTR destination. */
	src.page_offset = 0;
	dst.type = RK_RGA_IMPORT_USERPTR;
	dst.page_offset = 0x8;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA2);

	/* A DMA-BUF's page_offset is not an IOVA offset and is ignored. */
	dst.type = RK_RGA_IMPORT_DMABUF;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);

	/*
	 * RGA2 needs NV12 chroma on an even address, so an odd base is
	 * refused by both engines and stays with RGA3.
	 */
	src.page_offset = 0x4c9;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);

	/* RGBA on RGA2 needs a 4-byte aligned base. */
	task.src.format = RK_RGA_FORMAT_RGBA_8888;
	task.dst.format = RK_RGA_FORMAT_RGBA_8888;
	task_imports.src.uv = NULL;
	task_imports.dst.uv = NULL;
	src.page_offset = 0x4c4;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA2);
	src.page_offset = 0x4c2;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);

	/* A task pinned to RGA3 keeps it and is refused at map time. */
	task.src.format = RK_RGA_FORMAT_YCBCR_420_SP;
	task.dst.format = RK_RGA_FORMAT_YCBCR_420_SP;
	task_imports.src.uv = &src;
	task_imports.dst.uv = &dst;
	src.page_offset = 0x4c8;
	task.core = RK_RGA_CORE_RGA3_MASK;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, (u32)RK_RGA_HW_TYPE_MASK_RGA3);
}

static void rk_rga_hw_abort_queued_jobs_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw;
	struct rk_rga_job *job0;
	struct rk_rga_job *job1;
	struct dma_fence *fence0;
	struct dma_fence *fence1;

	/* timeout_work uses INIT_DELAYED_WORK(), so keep its owner off-stack. */
	hw = rk_rga_kunit_alloc_hw(test);
	refcount_set(&hw->refs, 3);

	job0 = kzalloc_obj(*job0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kzalloc_obj(*job1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	rk_rga_job_init(job0);
	rk_rga_job_init(job1);
	rk_rga_job_get(job0);
	rk_rga_job_get(job1);
	job0->current_exec->hw = hw;
	job1->current_exec->hw = hw;
	job0->queued = true;
	job1->queued = true;

	fence0 = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence0);
	fence1 = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence1);
	dma_fence_get(fence0);
	dma_fence_get(fence1);
	job0->release_fence = fence0;
	job1->release_fence = fence1;

	list_add_tail(&job0->node, &hw->job_queue);
	list_add_tail(&job1->node, &hw->job_queue);
	hw->queued_jobs = 2;

	rk_rga_hw_abort_jobs(hw, -ENODEV);

	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job0->queued);
	KUNIT_EXPECT_FALSE(test, job1->queued);
	KUNIT_EXPECT_TRUE(test, job0->done);
	KUNIT_EXPECT_TRUE(test, job1->done);
	KUNIT_EXPECT_EQ(test, job0->result, -ENODEV);
	KUNIT_EXPECT_EQ(test, job1->result, -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job0), NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job1), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence0), -ENODEV);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence1), -ENODEV);

	rk_rga_job_put(job0);
	rk_rga_job_put(job1);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence0);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence1);
}

static void rk_rga_queue_on_removing_hw_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_job *job;
	struct dma_fence *fence;

	refcount_set(&hw->refs, 2);
	hw->removing = true;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_get(fence);
	job->release_fence = fence;

	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, hw, true),
			-ENODEV);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job->queued);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -ENODEV);

	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_queue_on_suspended_hw_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	struct rk_rga_hw *hw;
	struct rk_rga_job *job;
	struct dma_fence *fence;

	rga = kunit_kzalloc(test, sizeof(*rga), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw = rk_rga_kunit_alloc_hw(test);
	hw->rga = rga;
	refcount_set(&hw->refs, 2);
	hw->suspended = true;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_get(fence);
	job->release_fence = fence;

	/* System sleep pauses the core: runnable work parks until resume. */
	KUNIT_EXPECT_TRUE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, hw, true), 0);
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 1U);
	KUNIT_EXPECT_TRUE(test, job->queued);
	KUNIT_EXPECT_FALSE(test, job->done);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), 0);

	/* A core that does not come back fails what it parked. */
	rk_rga_hw_fail_resume(hw);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job->queued);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -EIO);

	dma_fence_put(job->release_fence);
	job->release_fence = NULL;
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
	job->done = false;
	job->result = 0;

	/* It parks nothing more until a later resume succeeds. */
	refcount_set(&hw->refs, 2);
	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_EXPECT_NOT_NULL(test, fence);
	if (!fence) {
		rk_rga_job_put(job);
		return;
	}
	dma_fence_get(fence);
	job->release_fence = fence;
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_accepting_jobs(hw));
	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, hw, true), -EIO);
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_queue_on_recovery_failed_hw_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_job *job;
	struct dma_fence *fence;

	refcount_set(&hw->refs, 2);
	hw->recovery_failed = true;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	dma_fence_get(fence);
	job->release_fence = fence;

	KUNIT_EXPECT_EQ(test, rk_rga_job_queue_on_hw(job, hw, true), -EIO);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_FALSE(test, job->queued);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), -EIO);

	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_recovery_failed_dispatch_kunit(struct kunit *test)
{
	struct rk_rga_hw hw = { .recovery_failed = true };
	struct rk_rga_job *job0;
	struct rk_rga_job *job1;

	mutex_init(&hw.run_lock);
	spin_lock_init(&hw.job_lock);
	init_waitqueue_head(&hw.idle);
	INIT_LIST_HEAD(&hw.job_queue);
	refcount_set(&hw.refs, 3);

	job0 = kzalloc_obj(*job0, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job0);
	job1 = kzalloc_obj(*job1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job1);
	rk_rga_job_init(job0);
	rk_rga_job_init(job1);
	rk_rga_job_get(job0);
	rk_rga_job_get(job1);
	job0->current_exec->hw = &hw;
	job1->current_exec->hw = &hw;
	job0->queued = true;
	job1->queued = true;
	list_add_tail(&job0->node, &hw.job_queue);
	list_add_tail(&job1->node, &hw.job_queue);
	hw.queued_jobs = 2;

	rk_rga_hw_dispatch(&hw);

	KUNIT_EXPECT_TRUE(test, list_empty(&hw.job_queue));
	KUNIT_EXPECT_EQ(test, hw.queued_jobs, 0U);
	KUNIT_EXPECT_PTR_EQ(test, hw.active_ref.exec, NULL);
	KUNIT_EXPECT_TRUE(test, job0->done);
	KUNIT_EXPECT_TRUE(test, job1->done);
	KUNIT_EXPECT_EQ(test, job0->result, -EIO);
	KUNIT_EXPECT_EQ(test, job1->result, -EIO);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw.refs), 1);

	rk_rga_job_put(job0);
	rk_rga_job_put(job1);
}

static void rk_rga_pending_multitask_core_mask_kunit(struct kunit *test)
{
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888),
		rk_rga_fill_task(BIT(2)),
	};
	struct rk_rga_task_imports *task_imports;
	struct rk_rga_job *job;

	job = rk_rga_kunit_job(test, tasks, ARRAY_SIZE(tasks), 0);
	task_imports = kunit_kcalloc(test, ARRAY_SIZE(tasks),
				     sizeof(*task_imports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, task_imports);

	/* The first task can use RGA3/core0; the later fill still needs RGA2. */
	tasks[0].core = BIT(0);
	for (u32 i = 0; i < ARRAY_SIZE(tasks); i++)
		KUNIT_ASSERT_EQ(test,
				rk_rga_task_find_cores(job, i,
						       &task_imports[i].core_mask),
				0);
	job->task_imports = task_imports;
	KUNIT_EXPECT_FALSE(test, rk_rga_job_can_finish_on(job, BIT(0)));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_can_finish_on(job, BIT(0) | BIT(2)));

	/* Available hardware of the right type must also match explicit cores. */
	KUNIT_EXPECT_FALSE(test, rk_rga_job_can_finish_on(job, BIT(1) | BIT(2)));

	/* RGA2 could not map the fill, which RGA3 cannot run either. */
	job->current_task = 1;
	rk_rga_job_exclude_rga2(job);
	KUNIT_EXPECT_EQ(test, task_imports[0].core_mask, BIT(0));
	KUNIT_EXPECT_EQ(test, task_imports[1].core_mask, 0U);

	/* A bad later task keeps the first one from running, too. */
	tasks[1].core = BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga_job_validate_tasks(job), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, task_imports[0].core_mask, 0U);
}

static void rk_rga_mixed_task_hw_type_kunit(struct kunit *test)
{
	u32 type_mask = 0;
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888),
		rk_rga_fill_task(0),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, tasks, ARRAY_SIZE(tasks), 2);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), RK_RGA_HW_RGA3);

	job->current_task = 1;
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), RK_RGA_HW_RGA2);

	tasks[0].core = BIT(1);
	tasks[1].core = BIT(3);
	job->current_task = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), RK_RGA_HW_RGA3);

	job->current_task = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), RK_RGA_HW_RGA2);

	tasks[1].core = BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), -EOPNOTSUPP);
}

static void rk_rga_mixed_task_core_handoff_kunit(struct kunit *test)
{
	u32 type_mask = 0;
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888),
		rk_rga_fill_task(0),
	};
	struct rk_rga_job job = {
		.tasks = tasks,
		.task_count = ARRAY_SIZE(tasks),
		.import_count = 2,
	};
	struct rk_rga_hw *rga3;
	struct rk_rga_hw *rga2;
	struct rk_rga_hw *selected;
	struct rk_rga_task_exec *old_exec;
	LIST_HEAD(hw_list);

	rga3 = rk_rga_kunit_alloc_hw(test);
	rga2 = rk_rga_kunit_alloc_hw(test);
	rga3->type = RK_RGA_HW_RGA3;
	rga3->core_mask = BIT(0);
	rga2->type = RK_RGA_HW_RGA2;
	rga2->core_mask = BIT(2);
	refcount_set(&rga3->refs, 2);
	list_add_tail(&rga3->node, &hw_list);
	list_add_tail(&rga2->node, &hw_list);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);
	selected = rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_MASK, 0);
	KUNIT_ASSERT_PTR_EQ(test, selected, rga3);

	rk_rga_job_init_first_exec(&job);
	old_exec = job.current_exec;
	job.current_exec->hw = selected;
	job.current_exec->state = RK_RGA_TASK_EXEC_RETIRED;
	rk_rga_job_release_hw(&job);
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_advance_task(&job, 0));
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(&job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga3->refs), 1);
	KUNIT_EXPECT_EQ(test, job.current_task, 1U);
	KUNIT_EXPECT_PTR_NE(test, job.current_exec, old_exec);
	KUNIT_EXPECT_EQ(test, old_exec->state,
			RK_RGA_TASK_EXEC_RETIRED);
	KUNIT_EXPECT_EQ(test, refcount_read(&old_exec->refs), 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&old_exec->job_link));

	tasks[1].core = BIT(2);
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(&job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);
	selected = rk_rga_find_best_hw(&hw_list, BIT(2), 0);
	KUNIT_EXPECT_PTR_EQ(test, selected, rga2);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga2->refs), 1);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(&job));
}

static void rk_rga_bitblt_hw_type_mask_kunit(struct kunit *test)
{
	u32 type_mask = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_ALL);
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task), 0);
	task.alpha_global_value = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	task.alpha_global_value = 0;
	task.uvhds_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	task.uvhds_mode = 0;
	task.uvvds_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	task.uvvds_mode = 0;
	task.line_draw_info.flag = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	memset(&task.line_draw_info, 0, sizeof(task.line_draw_info));
	task.clip.xmax = task.dst.x_offset + task.dst.act_w - 1;
	task.clip.ymax = task.dst.y_offset + task.dst.act_h - 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task), 0);
	task.clip.xmin = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_task_validate_ignored_semantics(&task),
			-EOPNOTSUPP);
	memset(&task.clip, 0, sizeof(task.clip));
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), RK_RGA_HW_RGA3);

	task.core = BIT(2);
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA2);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), RK_RGA_HW_RGA2);

	task.core = BIT(1);
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA3);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_hw_type(job), RK_RGA_HW_RGA3);

	task.core = 0;
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask), 0);
	KUNIT_EXPECT_EQ(test, type_mask, RK_RGA_HW_TYPE_MASK_RGA3);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_RGBA_8888);
	task.src.rd_mode = RK_RGA_RKFBC_MODE;
	type_mask = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
}

static void rk_rga_task_core_invalid_mask_kunit(struct kunit *test)
{
	const u32 invalid_core = RK_RGA_CORE_MASK | BIT(4);
	u32 type_mask;
	struct rga_req task;
	struct rk_rga_job *job;

	job = rk_rga_kunit_job(test, &task, 1, 0);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_BGRA_8888);
	task.core = invalid_core;
	job->import_count = 2;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task = rk_rga_fill_task(invalid_core);
	job->import_count = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task = (struct rga_req) {
		.render_mode = RK_RGA_RENDER_COLOR_PALETTE,
		.core = invalid_core,
		.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_YCBCR_400,
					1280, 720),
		.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGBA_8888,
					1280, 720),
		.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					16, 16),
		.palette_mode = 3,
	};
	job->import_count = 3;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);

	task = (struct rga_req) {
		.render_mode = RK_RGA_RENDER_UPDATE_PALETTE,
		.core = invalid_core,
		.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					16, 16),
		.palette_mode = 3,
	};
	job->import_count = 1;
	type_mask = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_type_mask(job, &type_mask),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, type_mask, 0U);
}

static void rk_rga_find_best_hw_kunit(struct kunit *test)
{
	struct rk_rga_job *active;
	struct rk_rga_hw *busy;
	struct rk_rga_hw *idle;
	struct rk_rga_hw *rga2_idle;
	struct rk_rga_hw *rga2_other;
	struct rk_rga_hw *selected;
	u32 rr_start;
	LIST_HEAD(hw_list);

	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, active);
	busy = rk_rga_kunit_alloc_hw(test);
	idle = rk_rga_kunit_alloc_hw(test);
	rga2_idle = rk_rga_kunit_alloc_hw(test);
	rga2_other = rk_rga_kunit_alloc_hw(test);

	rk_rga_job_init(active);
	busy->type = RK_RGA_HW_RGA3;
	busy->core_mask = BIT(0);
	busy->queued_jobs = 2;
	idle->type = RK_RGA_HW_RGA3;
	idle->core_mask = BIT(1);
	idle->index = 1;
	rga2_idle->type = RK_RGA_HW_RGA2;
	rga2_idle->core_mask = BIT(2);
	rga2_idle->index = 2;
	rga2_other->type = RK_RGA_HW_RGA2;
	rga2_other->core_mask = BIT(3);
	rga2_other->index = 3;

	list_add_tail(&busy->node, &hw_list);
	list_add_tail(&idle->node, &hw_list);
	list_add_tail(&rga2_idle->node, &hw_list);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, 0),
			    idle);

	/* On equal load RGA3 wins, whichever type probed first. */
	list_move(&rga2_idle->node, &hw_list);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_MASK, 0),
			    idle);
	list_move_tail(&rga2_idle->node, &hw_list);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(0), 0),
			    busy);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(1), 0),
			    idle);

	active->current_exec->generation = 1;
	active->current_exec->state = RK_RGA_TASK_EXEC_SLOTTED;
	idle->active_ref.exec = active->current_exec;
	idle->active_ref.generation = 1;
	idle->queued_jobs = 3;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, 0),
			    busy);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_MASK, 0),
			    rga2_idle);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(3), 0),
			    NULL);

	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(2) | BIT(3), 0),
			    rga2_idle);

	busy->removing = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(0), 0),
			    NULL);
	busy->removing = false;
	busy->recovery_failed = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(0), 0),
			    NULL);
	/* A core paused for system sleep still takes work, to park it. */
	busy->recovery_failed = false;
	busy->suspended = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(0), 0),
			    busy);
	busy->resume_failed = true;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(0), 0),
			    NULL);
	busy->suspended = false;
	busy->resume_failed = false;

	busy->recovery_failed = false;
	memset(&idle->active_ref, 0, sizeof(idle->active_ref));
	idle->queued_jobs = 0;
	memset(&busy->active_ref, 0, sizeof(busy->active_ref));
	busy->queued_jobs = 0;
	busy->removing = false;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, 0),
			    busy);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, 1),
			    idle);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_MASK, 2),
			    busy);

	list_add_tail(&rga2_other->node, &hw_list);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(2) | BIT(3), 2),
			    rga2_idle);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, BIT(2) | BIT(3), 3),
			    rga2_other);

	rr_start = 0;
	selected = rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, busy);
	rr_start = selected->index + 1;
	selected = rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, idle);
	rr_start = selected->index + 1;
	selected = rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, busy);
	rr_start = selected->index + 1;
	selected = rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA3_MASK, rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, idle);

	rr_start = 2;
	selected = rk_rga_find_best_hw(&hw_list, BIT(2) | BIT(3), rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, rga2_idle);
	rr_start = selected->index + 1;
	selected = rk_rga_find_best_hw(&hw_list, BIT(2) | BIT(3), rr_start);
	KUNIT_ASSERT_PTR_EQ(test, selected, rga2_other);
	rr_start = selected->index + 1;
	selected = rk_rga_find_best_hw(&hw_list, BIT(2) | BIT(3), rr_start);
	KUNIT_EXPECT_PTR_EQ(test, selected, rga2_idle);
}

static void rk_rga_core_slot_reprobe_kunit(struct kunit *test)
{
	struct rk_rga_hw *fixture;
	struct rk_rga_hw *rga3_0;
	struct rk_rga_hw *rga3_1;
	struct rk_rga_hw *rga2_0;
	struct rk_rga_hw *rga2_1;
	LIST_HEAD(hw_list);

	fixture = kunit_kcalloc(test, 4, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	rga3_0 = &fixture[0];
	rga3_1 = &fixture[1];
	rga2_0 = &fixture[2];
	rga2_1 = &fixture[3];
	rga3_0->type = RK_RGA_HW_RGA3;
	rga3_0->core_mask = BIT(0);
	rga3_1->type = RK_RGA_HW_RGA3;
	rga3_1->core_mask = BIT(1);
	rga2_0->type = RK_RGA_HW_RGA2;
	rga2_0->core_mask = BIT(2);
	rga2_1->type = RK_RGA_HW_RGA2;
	rga2_1->core_mask = BIT(3);
	list_add_tail(&rga3_0->node, &hw_list);
	list_add_tail(&rga3_1->node, &hw_list);
	list_add_tail(&rga2_0->node, &hw_list);
	list_add_tail(&rga2_1->node, &hw_list);

	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA3), 0U);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA2), 0U);

	list_del_init(&rga3_0->node);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA3),
			BIT(0));
	list_del_init(&rga2_0->node);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   RK_RGA_HW_RGA2),
			BIT(2));
}

static void rk_rga_priority_enqueue_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_job *fixture;
	struct rk_rga_job *low;
	struct rk_rga_job *default_prio;
	struct rk_rga_job *high;
	struct rk_rga_job *equal;
	struct rk_rga_job *pos;

	fixture = kunit_kcalloc(test, 4, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	low = &fixture[0];
	default_prio = &fixture[1];
	high = &fixture[2];
	equal = &fixture[3];
	low->priority = 1;
	high->priority = 3;
	equal->priority = 2;
	INIT_LIST_HEAD(&low->node);
	INIT_LIST_HEAD(&default_prio->node);
	INIT_LIST_HEAD(&high->node);
	INIT_LIST_HEAD(&equal->node);

	rk_rga_hw_enqueue_job_locked(hw, low);
	rk_rga_hw_enqueue_job_locked(hw, default_prio);
	rk_rga_hw_enqueue_job_locked(hw, high);
	rk_rga_hw_enqueue_job_locked(hw, equal);

	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 4U);
	pos = list_first_entry(&hw->job_queue, struct rk_rga_job, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, high);
	pos = list_next_entry(pos, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, low);
	pos = list_next_entry(pos, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, equal);
	pos = list_next_entry(pos, node);
	KUNIT_EXPECT_PTR_EQ(test, pos, default_prio);

	KUNIT_EXPECT_EQ(test, low->priority, 2);
	KUNIT_EXPECT_EQ(test, default_prio->priority, 2);
	KUNIT_EXPECT_EQ(test, equal->priority, 2);
}

static struct kunit_case rk_rga_sched_test_cases[] = {
	KUNIT_CASE(rk_rga_raster_stride_backend_mask_kunit),
	KUNIT_CASE(rk_rga2_envelope_backend_mask_kunit),
	KUNIT_CASE(rk_rga_rga3_misaligned_userptr_prefers_rga2_kunit),
	KUNIT_CASE(rk_rga_hw_abort_queued_jobs_kunit),
	KUNIT_CASE(rk_rga_queue_on_removing_hw_kunit),
	KUNIT_CASE(rk_rga_queue_on_suspended_hw_kunit),
	KUNIT_CASE(rk_rga_queue_on_recovery_failed_hw_kunit),
	KUNIT_CASE(rk_rga_recovery_failed_dispatch_kunit),
	KUNIT_CASE(rk_rga_pending_multitask_core_mask_kunit),
	KUNIT_CASE(rk_rga_mixed_task_hw_type_kunit),
	KUNIT_CASE(rk_rga_mixed_task_core_handoff_kunit),
	KUNIT_CASE(rk_rga_bitblt_hw_type_mask_kunit),
	KUNIT_CASE(rk_rga_task_core_invalid_mask_kunit),
	KUNIT_CASE(rk_rga_find_best_hw_kunit),
	KUNIT_CASE(rk_rga_core_slot_reprobe_kunit),
	KUNIT_CASE(rk_rga_priority_enqueue_kunit),
	{ }
};

static struct kunit_suite rk_rga_sched_test_suite = {
	.name = "rk_rga_rewrite_sched",
	.test_cases = rk_rga_sched_test_cases,
};

kunit_test_suite(rk_rga_sched_test_suite);
