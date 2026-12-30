// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_raster_stride_backend_mask_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGB_888,
					  RK_RGA_FORMAT_RGB_888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);
	u32 engines = 0;

	task.yuv2rgb_mode = 0;
	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_888,
				    4, 4);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_888,
				    4, 4);
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);

	task.src = rk_rga_kunit_img(0x10000000, RK_RGA_FORMAT_RGB_888,
				    80, 4);
	task.dst = rk_rga_kunit_img(0x20000000, RK_RGA_FORMAT_RGB_888,
				    80, 4);
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_MASK);

	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 18, 4);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_YCBCR_420_SP, 18, 4);
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	/* Both backends accept the inclusive 32 KiB byte-stride boundary. */
	task.src = rk_rga_kunit_img(0x10000000,
				    RK_RGA_FORMAT_RGBA_8888, 80, 16);
	task.dst = rk_rga_kunit_img(0x20000000,
				    RK_RGA_FORMAT_RGBA_8888, 80, 16);
	task.src.vir_w = 8192;
	task.dst.vir_w = 8192;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_MASK);

	/* 8208 RGBA pixels are 32,832 bytes and must reach neither backend. */
	task.src.vir_w = 8208;
	task.dst.vir_w = 8208;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	/*
	 * The compact-10 ABI carries vir_w as the byte stride itself, and
	 * both backends now honor it — the inclusive boundary reaches all.
	 */
	task = rk_rga_ffmpeg_bitblt_task(
		RK_RGA_FORMAT_YCBCR_420_SP_10B, RK_RGA_FORMAT_RGBA_8888);
	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_MASK);

	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE + 4;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, engines, 0U);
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
	u32 engines = 0;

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
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_MASK);

	/* ... a wider one is RGA3-only instead of being load-balanced. */
	task.src.act_w = 4112;
	task.dst.act_w = 4112;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA3_MASK);

	task.core = BIT(2);
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);
	task.core = 0;

	/* 2x2 is below RGA3's 68x2 floor and exactly on RGA2E's. */
	task.src.act_w = 2;
	task.src.act_h = 2;
	task.dst.act_w = 2;
	task.dst.act_h = 2;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);

	task.dst.act_h = 1;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	task.dst.act_h = 2;
	task.src.act_w = 1;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	/* Horizontal: exactly 16x down and up stay on RGA2E, more does not. */
	task.src.act_w = 1280;
	task.src.act_h = 16;
	task.dst.act_w = 80;
	task.dst.act_h = 16;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);

	task.dst.act_w = 79;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	task.src.act_w = 80;
	task.dst.act_w = 1280;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);

	task.dst.act_w = 1281;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	/* Vertical: 32 -> 2 is 16x, 48 -> 2 is not. */
	task.dst.act_w = 80;
	task.src.vir_h = 48;
	task.src.act_h = 32;
	task.dst.act_h = 2;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);

	task.src.act_h = 48;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);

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
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);

	task.dst.act_w = 79;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	/*
	 * Color fill has no RGA3 fallback.  Only the active window is capped:
	 * a 4096-wide fill may still end at the 8192 canvas edge.
	 */
	task = rk_rga_fill_task(0);
	task.dst.vir_w = 8192;
	task.dst.x_offset = 4096;
	task.dst.act_w = 4096;
	engines = 0;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);

	task.dst.x_offset = 0;
	task.dst.act_w = 4100;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	task.dst.act_w = 64;
	task.dst.act_h = 1;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);
}

static void rk_rga_rga3_misaligned_userptr_prefers_rga2_kunit(
	struct kunit *test)
{
	struct rga_req req = {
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
	struct rk_rga_job *job = rk_rga_kunit_job(test, &req, 1, 2);
	struct rk_rga_import **src_planes =
		job->tasks[0].planes[RK_RGA_IMAGE_SRC];
	struct rk_rga_import **dst_planes =
		job->tasks[0].planes[RK_RGA_IMAGE_DST];
	u32 engines;

	src_planes[0] = &src;
	src_planes[1] = &src;
	dst_planes[0] = &dst;
	dst_planes[1] = &dst;
	rk_rga_task_use_import_identities(&req, &job->tasks[0]);

	/* A 16-byte aligned USERPTR source may run on either engine. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_TRUE(test, engines & RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_TRUE(test, engines & RK_RGA_CORE_RGA2_MASK);

	/* videotestsrc's 8-byte aligned NV12 frame goes to RGA2 only. */
	src.page_offset = 0x4c8;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, (u32)RK_RGA_CORE_RGA2_MASK);

	/* The same holds for a misaligned USERPTR destination. */
	src.page_offset = 0;
	dst.type = RK_RGA_IMPORT_USERPTR;
	dst.page_offset = 0x8;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, (u32)RK_RGA_CORE_RGA2_MASK);

	/* A DMA-BUF's page_offset is not an IOVA offset and is ignored. */
	dst.type = RK_RGA_IMPORT_DMABUF;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_TRUE(test, engines & RK_RGA_CORE_RGA3_MASK);

	/*
	 * RGA2 needs NV12 chroma on an even address, so an odd base is
	 * refused by both engines and stays with RGA3.
	 */
	src.page_offset = 0x4c9;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_TRUE(test, engines & RK_RGA_CORE_RGA3_MASK);

	/* RGBA on RGA2 needs a 4-byte aligned base. */
	req.src.format = RK_RGA_FORMAT_RGBA_8888;
	req.dst.format = RK_RGA_FORMAT_RGBA_8888;
	src_planes[1] = NULL;
	dst_planes[1] = NULL;
	rk_rga_task_use_import_identities(&req, &job->tasks[0]);
	src.page_offset = 0x4c4;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, (u32)RK_RGA_CORE_RGA2_MASK);
	src.page_offset = 0x4c2;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_TRUE(test, engines & RK_RGA_CORE_RGA3_MASK);

	/* A task pinned to RGA3 keeps it and is refused at map time. */
	req.src.format = RK_RGA_FORMAT_YCBCR_420_SP;
	req.dst.format = RK_RGA_FORMAT_YCBCR_420_SP;
	src_planes[1] = &src;
	dst_planes[1] = &dst;
	rk_rga_task_use_import_identities(&req, &job->tasks[0]);
	src.page_offset = 0x4c8;
	req.core = RK_RGA_CORE_RGA3_MASK;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_engines(job, 0, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, (u32)RK_RGA_CORE_RGA3_MASK);
}

static void rk_rga_hw_abort_queued_jobs_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_job *jobs[2];

	hw->removing = true;
	for (u32 i = 0; i < ARRAY_SIZE(jobs); i++) {
		jobs[i] = rk_rga_kunit_fenced_job(test);
		rk_rga_kunit_park(hw, jobs[i]);
	}

	KUNIT_EXPECT_EQ(test, rk_rga_sched_abort(hw, NULL, -ENODEV), 0);

	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	for (u32 i = 0; i < ARRAY_SIZE(jobs); i++)
		rk_rga_kunit_expect_ended(test, jobs[i], -ENODEV);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
}

/*
 * A core that is shut and will not open again for the job, or a session that
 * closes, ends it at once.
 */
static void rk_rga_queue_refused_kunit(struct kunit *test)
{
	static const struct {
		bool removing, recovery_failed, resume_failed, suspended, closing;
		int result;
	} cases[] = {
		{ .removing = true, .result = -ENODEV },
		{ .recovery_failed = true, .result = -EIO },
		{ .resume_failed = true, .result = -EIO },
		{ .resume_failed = true, .suspended = true, .result = -EIO },
		{ .closing = true, .result = -EFAULT },
		{ .closing = true, .suspended = true, .result = -EFAULT },
		{ .closing = true, .removing = true, .result = -EFAULT },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
		struct rk_rga_job *job = rk_rga_kunit_fenced_job(test);

		hw->removing = cases[i].removing;
		hw->recovery_failed = cases[i].recovery_failed;
		hw->resume_failed = cases[i].resume_failed;
		hw->suspended = cases[i].suspended;

		rk_rga_kunit_track(hw, job);
		if (cases[i].closing)
			job->session->closing = true;
		KUNIT_EXPECT_EQ_MSG(test, rk_rga_kunit_queue_on(hw, job),
				    cases[i].result, "case %u", i);
		KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
		KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
		rk_rga_kunit_expect_ended(test, job, cases[i].result);
		KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	}
}

static void rk_rga_queue_on_suspended_hw_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_job *job = rk_rga_kunit_fenced_job(test);

	/* System sleep pauses the core: runnable work parks until resume. */
	hw->suspended = true;
	KUNIT_EXPECT_TRUE(test, rk_rga_hw_accepting_jobs(hw));
	/* What another core has seen of the job does not come along. */
	job->run.fault_seen = true;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_queue_on(hw, job), 0);
	KUNIT_EXPECT_FALSE(test, job->run.fault_seen);
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 1U);
	KUNIT_EXPECT_FALSE(test, list_empty(&job->node));
	KUNIT_EXPECT_FALSE(test, job->done);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(job->release_fence), 0);

	/* A core that does not come back fails what it parked. */
	hw->resume_failed = true;
	rk_rga_sched_dispatch(hw);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	rk_rga_kunit_expect_ended(test, job, -EIO);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
}

/* A dead core fails its queue, although it still has the job that killed it. */
static void rk_rga_recovery_failed_dispatch_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *active = rk_rga_kunit_bare_job(test);
	struct rk_rga_job *jobs[2];

	hw->recovery_failed = true;
	rk_rga_kunit_install(hw, active);
	for (u32 i = 0; i < ARRAY_SIZE(jobs); i++) {
		jobs[i] = rk_rga_kunit_bare_job(test);
		rk_rga_kunit_park(hw, jobs[i]);
	}

	rk_rga_sched_dispatch(hw);

	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	for (u32 i = 0; i < ARRAY_SIZE(jobs); i++) {
		KUNIT_EXPECT_TRUE(test, jobs[i]->done);
		KUNIT_EXPECT_EQ(test, jobs[i]->result, -EIO);
		KUNIT_EXPECT_EQ(test, refcount_read(&jobs[i]->refs), 1);
	}
	KUNIT_EXPECT_PTR_EQ(test, hw->active, active);
	KUNIT_EXPECT_FALSE(test, active->done);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	rk_rga_kunit_uninstall(hw);
}

/*
 * A job holds one reference on its core, from queueing until its task is over.
 * Each task takes its own.
 */
static void rk_rga_job_holds_core_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(hw);
	struct rk_rga_session *session = rk_rga_kunit_session(hw);
	struct rk_rga_job *job;

	rk_rga_kunit_add_device(test, hw);
	hw->core_mask = BIT(0);
	list_add_tail(&hw->node, &hw->rga->hw_list);

	job = rk_rga_kunit_startable_job(test, session, 2, BIT(0));
	KUNIT_ASSERT_EQ(test, rk_rga_sched_queue(job), 0);
	for (u32 i = 0; i < 2; i++) {
		KUNIT_EXPECT_PTR_EQ(test, hw->active, job);
		KUNIT_EXPECT_EQ(test, job->current_task, i);
		KUNIT_EXPECT_EQ(test, engine->starts, i + 1);
		/* Who queues it has one, too: the job can be over by then. */
		KUNIT_EXPECT_EQ(test, engine->start_refs, 3U);
		KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
		/* The case's, and the one that its completion takes. */
		KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
		KUNIT_EXPECT_FALSE(test, job->done);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->recover_work));

		rk_rga_kunit_interrupt(test, hw);
	}
	KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->recover_work));
	KUNIT_EXPECT_EQ(test, hw->regs_live_count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.completed_job_count),
			1);

	/* A session that closes gets no further task, and no good result. */
	job = rk_rga_kunit_startable_job(test, session, 2, BIT(0));
	KUNIT_ASSERT_EQ(test, rk_rga_sched_queue(job), 0);
	session->closing = true;
	rk_rga_kunit_interrupt(test, hw);
	KUNIT_EXPECT_EQ(test, engine->starts, 3U);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EFAULT);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, rk_rga_session_track_job(session, job),
			-ESHUTDOWN);
}

#define RK_RGA_KUNIT_TASKS	4
#define RK_RGA_KUNIT_CLOSES	3000

struct rk_rga_kunit_busy_cores {
	struct rk_rga_hw *hw[2];
	struct rk_rga_job *job;
};

/* The engines are done with every task as soon as it has started. */
static void rk_rga_kunit_run_tasks(void *data)
{
	struct rk_rga_kunit_busy_cores *cores = data;
	struct rk_rga_hw *hw;

	for (u32 i = 0; !READ_ONCE(cores->job->done); i++) {
		hw = cores->hw[i % ARRAY_SIZE(cores->hw)];
		if (rk_rga_irq_handler(0, hw) == IRQ_WAKE_THREAD)
			rk_rga_irq_thread(0, hw);
		cond_resched();
	}
}

/*
 * A session closes while its job goes from task to task.  In between, the job is
 * in no slot and no queue, and close must not miss it: when it returns, the job
 * is over and the session is freed.
 */
static void rk_rga_close_races_tasks_kunit(struct kunit *test)
{
	struct rk_rga_kunit_busy_cores *cores;
	struct rk_rga_kunit_racer *engines;
	u32 closed_in[RK_RGA_KUNIT_TASKS] = {};
	u32 finished = 0;

	cores = kunit_kzalloc(test, sizeof(*cores), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cores);
	for (u32 i = 0; i < ARRAY_SIZE(cores->hw); i++) {
		struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);

		rk_rga_kunit_add_device(test, hw);
		rk_rga_kunit_engine_of(hw)->irq.done = true;
		hw->index = i;
		hw->core_mask = BIT(i);
		hw->rga = i ? cores->hw[0]->rga : hw->rga;
		list_add_tail(&hw->node, &hw->rga->hw_list);
		cores->hw[i] = hw;
	}
	engines = rk_rga_kunit_racer(test, rk_rga_kunit_run_tasks, cores);

	for (u32 round = 0; round < RK_RGA_KUNIT_CLOSES; round++) {
		struct rk_rga_session *session = kzalloc_obj(*session, GFP_KERNEL);
		struct file file = { .private_data = session };
		struct rk_rga_job *job;

		KUNIT_ASSERT_NOT_NULL(test, session);
		rk_rga_session_init(session, cores->hw[0]->rga);
		rk_rga_session_link(session);
		job = rk_rga_kunit_owned_job(test, session, RK_RGA_KUNIT_TASKS);
		cores->job = job;
		rk_rga_kunit_go(engines);
		KUNIT_ASSERT_EQ(test, rk_rga_sched_queue(job), 0);

		ndelay(round % 256 * 250);
		rk_rga_release(NULL, &file);
		KUNIT_ASSERT_TRUE(test, job->done);
		rk_rga_kunit_join(engines);

		KUNIT_ASSERT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_ASSERT_TRUE(test, job->result == 0 ||
				  job->result == -EFAULT);
		if (job->result) {
			closed_in[job->current_task]++;
		} else {
			KUNIT_ASSERT_EQ(test, job->current_task,
					job->task_count - 1);
			finished++;
		}
		for (u32 i = 0; i < ARRAY_SIZE(cores->hw); i++) {
			struct rk_rga_hw *hw = cores->hw[i];

			KUNIT_ASSERT_PTR_EQ(test, hw->active, NULL);
			KUNIT_ASSERT_EQ(test, hw->queued_jobs, 0U);
			KUNIT_ASSERT_EQ(test, refcount_read(&hw->refs), 1);
		}
		rk_rga_job_put(job);
	}
	kunit_info(test, "closed in task 1: %u, 2: %u, 3: %u, 4: %u; too late: %u\n",
		   closed_in[0], closed_in[1], closed_in[2], closed_in[3],
		   finished);
}

/* Nothing is freed before the engine has stopped, however long that takes. */
static void rk_rga_stop_tries_again_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(hw);
	struct rk_rga_job *running = rk_rga_kunit_fenced_job(test);
	struct rk_rga_job *queued = rk_rga_kunit_fenced_job(test);

	rk_rga_kunit_install(hw, running);
	rk_rga_kunit_park(hw, queued);
	hw->removing = true;
	engine->reset_result = -ETIMEDOUT;
	engine->failures = 1;

	rk_rga_sched_stop(hw, NULL, -ENODEV, "unbind");
	KUNIT_EXPECT_EQ(test, engine->resets, 2U);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
	rk_rga_kunit_expect_ended(test, running, -ENODEV);
	rk_rga_kunit_expect_ended(test, queued, -ENODEV);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
}

/* A session that closes loses what it has on any core.  Nobody else does. */
static void rk_rga_stop_session_kunit(struct kunit *test)
{
	struct rk_rga_session *other;
	struct rk_rga_job *closed[2], *kept[2];
	struct rk_rga_hw *hw[2];

	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other);
	for (u32 i = 0; i < ARRAY_SIZE(hw); i++) {
		hw[i] = rk_rga_kunit_fake_hw(test);
		rk_rga_kunit_add_device(test, hw[i]);
		hw[i]->index = i;
		hw[i]->rga = hw[0]->rga;
		list_add_tail(&hw[i]->node, &hw[0]->rga->hw_list);
	}
	rk_rga_session_init(other, hw[0]->rga);
	for (u32 i = 0; i < ARRAY_SIZE(hw); i++) {
		closed[i] = rk_rga_kunit_startable_job(test,
						       rk_rga_kunit_session(hw[0]),
						       2, 0);
		kept[i] = rk_rga_kunit_startable_job(test, other, 1, 0);
	}
	rk_rga_kunit_install(hw[0], closed[0]);
	rk_rga_kunit_park(hw[0], kept[0]);
	rk_rga_kunit_install(hw[1], kept[1]);
	rk_rga_kunit_park(hw[1], closed[1]);

	rk_rga_sched_stop_session(rk_rga_kunit_session(hw[0]), -EFAULT);

	/* Close has one, too: the core can be unbound meanwhile. */
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine_of(hw[0])->start_refs, 3U);
	for (u32 i = 0; i < ARRAY_SIZE(hw); i++) {
		rk_rga_kunit_expect_ended(test, closed[i], -EFAULT);
		KUNIT_EXPECT_FALSE(test, kept[i]->done);
		KUNIT_EXPECT_PTR_EQ(test, hw[i]->active, kept[i]);
		KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine_of(hw[i])->resets,
				!i);
		rk_rga_kunit_interrupt(test, hw[i]);
		rk_rga_kunit_expect_ended(test, kept[i], 0);
		KUNIT_EXPECT_EQ(test, refcount_read(&hw[i]->refs), 1);
	}
}

static void rk_rga_kunit_close_session(void *session)
{
	rk_rga_sched_stop_session(session, -EFAULT);
}

/* A core that does not stop keeps the close waiting, but no other core. */
static void rk_rga_stop_session_retry_kunit(struct kunit *test)
{
	struct rk_rga_hw *stuck = rk_rga_kunit_fake_hw(test);
	struct rk_rga_hw *healthy = rk_rga_kunit_fake_hw(test);
	struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(stuck);
	struct rk_rga_job *job = rk_rga_kunit_fenced_job(test);
	struct rk_rga_kunit_racer *closer;

	healthy->index = 1;
	healthy->rga = stuck->rga;
	list_add_tail(&stuck->node, &stuck->rga->hw_list);
	list_add_tail(&healthy->node, &stuck->rga->hw_list);
	rk_rga_kunit_install(stuck, job);
	engine->reset_result = -ETIMEDOUT;
	engine->failures = 1;

	closer = rk_rga_kunit_racer(test, rk_rga_kunit_close_session,
				    rk_rga_kunit_session(stuck));
	rk_rga_kunit_go(closer);
	while (!READ_ONCE(engine->resets))
		schedule();
	/* The next attempt comes in a second. */
	KUNIT_EXPECT_EQ(test, refcount_read(&healthy->refs), 1);
	rk_rga_kunit_join(closer);

	KUNIT_EXPECT_EQ(test, engine->resets, 2U);
	rk_rga_kunit_expect_ended(test, job, -EFAULT);
	KUNIT_EXPECT_EQ(test, refcount_read(&stuck->refs), 1);
}

/* Whatever ends a job, the next one in the queue gets the core. */
static void rk_rga_queue_goes_on_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(hw);
	struct rk_rga_session *sessions[2];
	struct rk_rga_job *jobs[4];

	rk_rga_kunit_add_device(test, hw);
	for (u32 i = 0; i < ARRAY_SIZE(sessions); i++) {
		sessions[i] = kunit_kzalloc(test, sizeof(*sessions[i]),
					    GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, sessions[i]);
		rk_rga_session_init(sessions[i], hw->rga);
	}

	/* None of them can be started. */
	for (u32 i = 0; i < ARRAY_SIZE(jobs); i++) {
		jobs[i] = rk_rga_kunit_startable_job(test, sessions[0], 1, 0);
		rk_rga_kunit_park(hw, jobs[i]);
	}
	engine->start_result = -ETIMEDOUT;
	rk_rga_sched_dispatch(hw);
	for (u32 i = 0; i < ARRAY_SIZE(jobs); i++) {
		KUNIT_EXPECT_TRUE(test, jobs[i]->done);
		KUNIT_EXPECT_EQ(test, jobs[i]->result, -ETIMEDOUT);
	}
	KUNIT_ASSERT_PTR_EQ(test, hw->active, NULL);

	/* Those that will fail have a second task, which must not run. */
	for (u32 i = 0; i < ARRAY_SIZE(jobs); i++) {
		jobs[i] = rk_rga_kunit_startable_job(test, sessions[i == 2],
						     i == 1 || i == 2 ? 2 : 1,
						     0);
		rk_rga_kunit_park(hw, jobs[i]);
	}
	engine->start_result = 0;
	rk_rga_sched_dispatch(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, jobs[0]);
	rk_rga_kunit_interrupt(test, hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, jobs[1]);
	rk_rga_hw_note_fault(hw);
	flush_delayed_work(&hw->recover_work);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, jobs[2]);
	KUNIT_EXPECT_EQ(test, rk_rga_sched_abort(hw, sessions[1], -ECANCELED),
			0);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, jobs[3]);
	rk_rga_kunit_interrupt(test, hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);

	KUNIT_EXPECT_EQ(test, jobs[0]->result, 0);
	KUNIT_EXPECT_EQ(test, jobs[1]->result, -EIO);
	KUNIT_EXPECT_EQ(test, jobs[2]->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, jobs[3]->result, 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
}

/*
 * A task that lost RGA2 while it was mapped goes to another core, and takes its
 * reference along.  Without another core, or after any other error, it fails.
 */
static void rk_rga_start_failure_kunit(struct kunit *test)
{
	struct rk_rga_hw *rga2 = rk_rga_kunit_fake_hw(test);
	struct rk_rga_hw *rga3 = rk_rga_kunit_fake_hw(test);
	struct rk_rga_service *rga = rga2->rga;
	struct rk_rga_session *session = rk_rga_kunit_session(rga2);
	struct rk_rga_job *job;

	rk_rga_kunit_add_device(test, rga2);
	rk_rga_kunit_add_device(test, rga3);
	rga2->core_mask = BIT(2);
	rga3->core_mask = BIT(0);
	rga3->rga = rga;
	list_add_tail(&rga2->node, &rga->hw_list);
	list_add_tail(&rga3->node, &rga->hw_list);
	rk_rga_kunit_engine_of(rga2)->start_result = -EIO;

	job = rk_rga_kunit_startable_job(test, session, 1, BIT(0));
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_queue_on(rga2, job), 0);
	KUNIT_EXPECT_PTR_EQ(test, rga2->active, NULL);
	KUNIT_EXPECT_PTR_EQ(test, rga3->active, job);
	KUNIT_EXPECT_FALSE(test, job->done);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga2->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga3->refs), 2);
	KUNIT_EXPECT_EQ(test, rga2->regs_live_count, 1U);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&rga->stats.dmabuf_rga2_reroute_count), 1);
	KUNIT_EXPECT_EQ(test, rk_rga_sched_abort(rga3, session, -ECANCELED), 0);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);

	/* RGA2 is still in the mask: the error had another reason. */
	job = rk_rga_kunit_startable_job(test, session, 1, BIT(0) | BIT(2));
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_queue_on(rga2, job), 0);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);

	/* No other core is left. */
	list_del_init(&rga3->node);
	job = rk_rga_kunit_startable_job(test, session, 1, BIT(0));
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_queue_on(rga2, job), 0);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);

	KUNIT_EXPECT_EQ(test, refcount_read(&rga2->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga3->refs), 1);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&rga->stats.dmabuf_rga2_reroute_count), 1);
}

static void rk_rga_pending_multitask_core_mask_kunit(struct kunit *test)
{
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888),
		rk_rga_fill_task(BIT(2)),
	};
	struct rk_rga_job *job;

	job = rk_rga_kunit_job(test, tasks, ARRAY_SIZE(tasks), 0);

	/* The first task can use RGA3/core0; the later fill still needs RGA2. */
	tasks[0].core = BIT(0);
	KUNIT_ASSERT_EQ(test, rk_rga_job_validate_tasks(job), 0);
	KUNIT_EXPECT_FALSE(test, rk_rga_job_can_finish_on(job, BIT(0)));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_can_finish_on(job, BIT(0) | BIT(2)));

	/* Available hardware of the right type must also match explicit cores. */
	KUNIT_EXPECT_FALSE(test, rk_rga_job_can_finish_on(job, BIT(1) | BIT(2)));

	/* RGA2 could not map the fill, which RGA3 cannot run either. */
	job->current_task = 1;
	rk_rga_run_exclude_rga2(rk_rga_job_run(job));
	KUNIT_EXPECT_EQ(test, job->tasks[0].core_mask, BIT(0));
	KUNIT_EXPECT_EQ(test, job->tasks[1].core_mask, 0U);

	/* A bad later task keeps the first one from running, too. */
	tasks[1].core = BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga_job_validate_tasks(job), -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, job->tasks[0].core_mask, 0U);
}

static void rk_rga_mixed_task_engine_kunit(struct kunit *test)
{
	u32 engines = 0;
	struct rga_req tasks[2] = {
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					  RK_RGA_FORMAT_RGB_888),
		rk_rga_fill_task(0),
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, tasks, ARRAY_SIZE(tasks), 2);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_MASK);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	job->current_task = 1;
	engines = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA2_MASK);

	tasks[0].core = BIT(1);
	tasks[1].core = BIT(3);
	job->current_task = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	job->current_task = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA2_MASK);

	tasks[1].core = BIT(0);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), -EOPNOTSUPP);
}

/* A job lets go of one core when it goes on to the next. */
static void rk_rga_mixed_task_core_handoff_kunit(struct kunit *test)
{
	struct rk_rga_hw *rga3 = rk_rga_kunit_fake_hw(test);
	struct rk_rga_hw *rga2 = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *job;

	rk_rga_kunit_add_device(test, rga3);
	rk_rga_kunit_add_device(test, rga2);
	rga3->core_mask = BIT(0);
	rga2->core_mask = BIT(2);
	rga2->rga = rga3->rga;
	list_add_tail(&rga3->node, &rga3->rga->hw_list);
	list_add_tail(&rga2->node, &rga3->rga->hw_list);
	job = rk_rga_kunit_startable_job(test, rk_rga_kunit_session(rga3), 2,
					 BIT(0));
	job->tasks[1].core_mask = BIT(2);

	KUNIT_EXPECT_EQ(test, rk_rga_sched_queue(job), 0);
	KUNIT_EXPECT_PTR_EQ(test, rga3->active, job);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga3->refs), 2);

	rk_rga_kunit_interrupt(test, rga3);
	KUNIT_EXPECT_PTR_EQ(test, rga3->active, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga3->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, rga2->active, job);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), rga2);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga2->refs), 2);
	KUNIT_EXPECT_EQ(test, job->current_task, 1U);

	rk_rga_kunit_interrupt(test, rga2);
	rk_rga_kunit_expect_ended(test, job, 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&rga2->refs), 1);
}

static void rk_rga_bitblt_engines_kunit(struct kunit *test)
{
	u32 engines = 0;
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_BGRA_8888);
	struct rk_rga_job *job = rk_rga_kunit_job(test, &task, 1, 2);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_MASK);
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
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task.core = BIT(2);
	engines = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA2_MASK);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA2_MASK);

	task.core = BIT(1);
	engines = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA3_MASK);
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine(job), RK_RGA_CORE_RGA3_MASK);

	task.core = 0;
	task.dst.rd_mode = RK_RGA_FBC_MODE;
	engines = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines), 0);
	KUNIT_EXPECT_EQ(test, engines, RK_RGA_CORE_RGA3_MASK);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_RGBA_8888);
	task.src.rd_mode = RK_RGA_RKFBC_MODE;
	engines = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, engines, 0U);
}

static void rk_rga_task_core_invalid_mask_kunit(struct kunit *test)
{
	const u32 invalid_core = RK_RGA_CORE_MASK | BIT(4);
	u32 engines;
	struct rga_req task;
	struct rk_rga_job *job;

	job = rk_rga_kunit_job(test, &task, 1, 0);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_BGRA_8888);
	task.core = invalid_core;
	job->import_count = 2;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	task = rk_rga_fill_task(invalid_core);
	job->import_count = 1;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, engines, 0U);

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
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, engines, 0U);

	task = (struct rga_req) {
		.render_mode = RK_RGA_RENDER_UPDATE_PALETTE,
		.core = invalid_core,
		.pat = rk_rga_kunit_img(0x30000000, RK_RGA_FORMAT_RGBA_8888,
					16, 16),
		.palette_mode = 3,
	};
	job->import_count = 1;
	engines = U32_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engines(job, &engines),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, engines, 0U);
}

/* Cores 0 and 1 are RGA3, 2 and 3 are RGA2. */
static void rk_rga_find_best_hw_kunit(struct kunit *test)
{
	static const struct {
		u32 core_mask;
		u32 start;
		u8 load[4];
		u32 best;
	} rows[] = {
		/* The core that has the least to do gets the task, */
		{ RK_RGA_CORE_RGA3_MASK, 0, { 2, 0, 0, 0 }, 1 },
		{ RK_RGA_CORE_RGA3_MASK, 0, { 1, 0, 0, 0 }, 1 },
		{ RK_RGA_CORE_MASK, 0, { 2, 4, 0, 1 }, 2 },
		/* if it is one of those that can run it, */
		{ RK_RGA_CORE_RGA3_MASK, 0, { 2, 4, 0, 0 }, 0 },
		{ BIT(0), 0, { 2, 0, 0, 0 }, 0 },
		{ BIT(1), 0, { 0, 4, 0, 0 }, 1 },
		/* RGA3 before RGA2, */
		{ RK_RGA_CORE_MASK, 2, { 0, 0, 0, 0 }, 0 },
		/* and among equals the next in turn. */
		{ RK_RGA_CORE_RGA3_MASK, 0, { 0, 0, 0, 0 }, 0 },
		{ RK_RGA_CORE_RGA3_MASK, 1, { 0, 0, 0, 0 }, 1 },
		{ RK_RGA_CORE_RGA3_MASK, 2, { 0, 0, 0, 0 }, 0 },
		{ RK_RGA_CORE_RGA2_MASK, 2, { 0, 0, 0, 0 }, 2 },
		{ RK_RGA_CORE_RGA2_MASK, 3, { 0, 0, 0, 0 }, 3 },
		{ RK_RGA_CORE_RGA2_MASK, 4, { 0, 0, 0, 0 }, 2 },
	};
	struct rk_rga_job *active = rk_rga_kunit_bare_job(test);
	struct rk_rga_hw *hws[4];
	LIST_HEAD(hw_list);

	for (u32 i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_rga_kunit_alloc_hw(test);
		hws[i]->engine = i < 2 ? &rk_rga3_engine : &rk_rga2_engine;
		hws[i]->core_mask = BIT(i);
		hws[i]->index = i;
	}

	/* The order in which they probed does not matter. */
	for (u32 last_first = 0; last_first < 2; last_first++) {
		INIT_LIST_HEAD(&hw_list);
		for (u32 i = 0; i < ARRAY_SIZE(hws); i++)
			list_add_tail(&hws[last_first ? 3 - i : i]->node,
				      &hw_list);
		for (u32 r = 0; r < ARRAY_SIZE(rows); r++) {
			for (u32 i = 0; i < ARRAY_SIZE(hws); i++) {
				u8 load = rows[r].load[i];

				hws[i]->active = load ? active : NULL;
				hws[i]->queued_jobs = load ? load - 1 : 0;
			}
			KUNIT_EXPECT_PTR_EQ_MSG(test,
						rk_rga_find_best_hw(&hw_list,
								    rows[r].core_mask,
								    rows[r].start),
						hws[rows[r].best],
						"row %u, order %u", r,
						last_first);
		}
	}

	list_del(&hws[3]->node);
	KUNIT_EXPECT_NULL(test, rk_rga_find_best_hw(&hw_list, BIT(3), 0));
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_find_best_hw(&hw_list, RK_RGA_CORE_RGA2_MASK,
						3), hws[2]);
}

/* A core that takes no jobs is not found, one that sleeps is. */
static void rk_rga_find_accepting_hw_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	LIST_HEAD(hw_list);

	hw->core_mask = BIT(0);
	list_add_tail(&hw->node, &hw_list);

	hw->removing = true;
	KUNIT_EXPECT_NULL(test, rk_rga_find_best_hw(&hw_list, BIT(0), 0));
	hw->removing = false;
	hw->recovery_failed = true;
	KUNIT_EXPECT_NULL(test, rk_rga_find_best_hw(&hw_list, BIT(0), 0));
	hw->recovery_failed = false;
	hw->suspended = true;
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_find_best_hw(&hw_list, BIT(0), 0), hw);
	hw->resume_failed = true;
	KUNIT_EXPECT_NULL(test, rk_rga_find_best_hw(&hw_list, BIT(0), 0));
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
	rga3_0->engine = &rk_rga3_engine;
	rga3_0->core_mask = BIT(0);
	rga3_1->engine = &rk_rga3_engine;
	rga3_1->core_mask = BIT(1);
	rga2_0->engine = &rk_rga2_engine;
	rga2_0->core_mask = BIT(2);
	rga2_1->engine = &rk_rga2_engine;
	rga2_1->core_mask = BIT(3);
	list_add_tail(&rga3_0->node, &hw_list);
	list_add_tail(&rga3_1->node, &hw_list);
	list_add_tail(&rga2_0->node, &hw_list);
	list_add_tail(&rga2_1->node, &hw_list);

	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   &rk_rga3_engine), 0U);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   &rk_rga2_engine), 0U);

	list_del_init(&rga3_0->node);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   &rk_rga3_engine),
			BIT(0));
	list_del_init(&rga2_0->node);
	KUNIT_EXPECT_EQ(test,
			rk_rga_find_free_core_mask(&hw_list,
						   &rk_rga2_engine),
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

	spin_lock_irq(&hw->job_lock);
	rk_rga_sched_enqueue_locked(hw, low);
	rk_rga_sched_enqueue_locked(hw, default_prio);
	rk_rga_sched_enqueue_locked(hw, high);
	rk_rga_sched_enqueue_locked(hw, equal);
	spin_unlock_irq(&hw->job_lock);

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
	KUNIT_CASE(rk_rga_queue_refused_kunit),
	KUNIT_CASE(rk_rga_queue_on_suspended_hw_kunit),
	KUNIT_CASE(rk_rga_recovery_failed_dispatch_kunit),
	KUNIT_CASE(rk_rga_job_holds_core_kunit),
	KUNIT_CASE_SLOW(rk_rga_close_races_tasks_kunit),
	KUNIT_CASE_SLOW(rk_rga_stop_tries_again_kunit),
	KUNIT_CASE(rk_rga_stop_session_kunit),
	KUNIT_CASE(rk_rga_stop_session_retry_kunit),
	KUNIT_CASE(rk_rga_queue_goes_on_kunit),
	KUNIT_CASE(rk_rga_start_failure_kunit),
	KUNIT_CASE(rk_rga_pending_multitask_core_mask_kunit),
	KUNIT_CASE(rk_rga_mixed_task_engine_kunit),
	KUNIT_CASE(rk_rga_mixed_task_core_handoff_kunit),
	KUNIT_CASE(rk_rga_bitblt_engines_kunit),
	KUNIT_CASE(rk_rga_task_core_invalid_mask_kunit),
	KUNIT_CASE(rk_rga_find_best_hw_kunit),
	KUNIT_CASE(rk_rga_find_accepting_hw_kunit),
	KUNIT_CASE(rk_rga_core_slot_reprobe_kunit),
	KUNIT_CASE(rk_rga_priority_enqueue_kunit),
	{ }
};

static struct kunit_suite rk_rga_sched_test_suite = {
	.name = "rk_rga_rewrite_sched",
	.test_cases = rk_rga_sched_test_cases,
};

kunit_test_suite(rk_rga_sched_test_suite);
