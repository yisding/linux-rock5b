// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_release_pending_acquire_job_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	struct rk_rga_session *session;
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct dma_fence *acquire_fence;
	struct dma_fence *release_fence;
	struct file file = {};
	struct rk_rga_hw *hw;
	void __user *task_user;
	unsigned long uncopied;
	int acquire_fd;
	int release_fd;
	long ret;

	task_user = rk_rga_kunit_user_buffer(test, sizeof(task));
	KUNIT_ASSERT_NOT_NULL(test, task_user);

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	acquire_fd = rk_rga_kunit_install_fence_fd(test, acquire_fence);
	KUNIT_ASSERT_GE(test, acquire_fd, 0);

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	file.private_data = session;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_release_file,
					&file);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	hw = rk_rga_kunit_alloc_hw(test);

	rk_rga_kunit_add_imports(test, session, 81, &src_import,
				 82, &dst_import);
	refcount_inc(&src_import->refs);
	refcount_inc(&dst_import->refs);

	hw->rga = session->rga;
	hw->engine = &rk_rga3_engine;
	hw->core_mask = BIT(0);
	list_add_tail(&hw->node, &session->rga->hw_list);

	rk_rga_kunit_use_handles(&task, 81, 82);
	task.feature.user_close_fence = 1;
	task.in_fence_fd = acquire_fd;
	task.out_fence_fd = -1;

	uncopied = copy_to_user(task_user, &task, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	ret = rk_rga_ioctl_blit((unsigned long)task_user, session,
				RGA_BLIT_ASYNC);
	KUNIT_ASSERT_EQ(test, ret, 0L);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 3);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 3);

	uncopied = copy_from_user(&task, task_user, sizeof(task));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);
	release_fd = task.out_fence_fd;
	KUNIT_ASSERT_EQ(test, rk_rga_kunit_track_fd(test, release_fd), 0);

	release_fence = rk_rga_kunit_get_fence(test, release_fd);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), 0);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EFAULT);
	/* The acquire worker drops the job, and its imports, after completion. */
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&src_import->refs, 1));
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&dst_import->refs, 1));
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	list_del_init(&hw->node);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EFAULT);

	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	rk_rga_kunit_release_fd(test, release_fd);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
}

static void rk_rga_release_queued_job_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct rk_rga_job *job;
	struct dma_fence *release_fence;
	struct file file = {};
	struct rk_rga_hw *hw;
	int ret;

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	file.private_data = session;
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_release_file,
					&file);
	KUNIT_ASSERT_EQ(test, ret, 0);
	hw = rk_rga_kunit_alloc_hw(test);

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	KUNIT_ASSERT_EQ(test, rk_rga_session_track_job(session, job), 0);

	release_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	dma_fence_get(release_fence);
	job->release_fence = release_fence;

	refcount_set(&hw->refs, 2);

	job->current_exec->hw = hw;
	rk_rga_job_get(job);
	list_add_tail(&job->node, &hw->job_queue);
	hw->queued_jobs = 1;

	hw->rga = session->rga;
	list_add_tail(&hw->node, &session->rga->hw_list);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&hw->job_queue));
	KUNIT_EXPECT_EQ(test, hw->queued_jobs, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&job->node));
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EFAULT);
	KUNIT_EXPECT_PTR_EQ(test, job->session, NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&job->session_node));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EFAULT);

	list_del_init(&hw->node);
	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
}

static void rk_rga_request_gauss_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	u32 coeffs[3] = { 1, 2, 3 };
	u32 expected =
		FIELD_PREP(RK_RGA2_GAUSS_COE0, 1) |
		FIELD_PREP(RK_RGA2_GAUSS_COE1, 2) |
		FIELD_PREP(RK_RGA2_GAUSS_COE2, 3);
	struct rga_user_request user = {
		.task_num = 1,
		.id = 11,
		.acquire_fence_fd = -1,
	};
	struct rk_rga_session session = {};
	struct rk_rga_import *src_import;
	struct rk_rga_import *dst_import;
	struct rk_rga_job *job;
	void __user *coeff_user;
	unsigned long uncopied;

	coeff_user = rk_rga_kunit_user_buffer(test, sizeof(coeffs));
	KUNIT_ASSERT_NOT_NULL(test, coeff_user);

	rk_rga_kunit_use_handles(&task, 41, 42);
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xfe;
	task.gauss_config.size = 3;
	task.gauss_config.coe_ptr = (uintptr_t)coeff_user;

	uncopied = copy_to_user(coeff_user, coeffs, sizeof(coeffs));
	KUNIT_ASSERT_EQ(test, uncopied, 0UL);

	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, &session));

	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.requests, &session, 11, 12,
				  GFP_KERNEL),
			11);
	rk_rga_kunit_add_imports(test, &session, 41, &src_import,
				 42, &dst_import);

	job = rk_rga_job_create(&session, &user,
				kmemdup(&task, sizeof(task), GFP_KERNEL),
				true);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, job);
	KUNIT_ASSERT_NOT_NULL(test, job->gauss_coeffs);
	KUNIT_EXPECT_EQ(test, job->gauss_coeffs[0], expected);
	rk_rga_job_put(job);

	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	rk_rga_kunit_drop_imports(test, &session, 41, src_import,
				  42, dst_import);
}

static void rk_rga_session_dispatch_close_handoff_kunit(struct kunit *test)
{
	struct rk_rga_session dispatch_session = { };
	struct rk_rga_session worker_session = { };
	struct rk_rga_job *job;

	KUNIT_ASSERT_NOT_NULL(
		test, rk_rga_kunit_session_init(test, &dispatch_session));
	/* Acquire workers and multi-task IRQ handoffs use this same claim. */
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_session_begin_job_dispatch(&dispatch_session));
	KUNIT_EXPECT_EQ(test, dispatch_session.dispatching_jobs, 1U);

	rk_rga_session_mark_closing(&dispatch_session);
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_session_dispatches_idle(&dispatch_session));
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_session_begin_job_dispatch(&dispatch_session));
	rk_rga_session_end_job_dispatch(&dispatch_session);
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_session_dispatches_idle(&dispatch_session));
	idr_destroy(&dispatch_session.imports);
	idr_destroy(&dispatch_session.requests);

	KUNIT_ASSERT_NOT_NULL(
		test, rk_rga_kunit_session_init(test, &worker_session));
	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	KUNIT_ASSERT_EQ(test,
			rk_rga_session_track_job(&worker_session, job), 0);

	/* Model the shared reference owned by queued acquire work. */
	rk_rga_job_get(job);
	rk_rga_session_mark_closing(&worker_session);
	rk_rga_job_acquire_work(&job->acquires.work);

	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EFAULT);
	KUNIT_EXPECT_PTR_EQ(test, job->session, NULL);
	KUNIT_EXPECT_TRUE(test, list_empty(&worker_session.jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_job_put(job);
	idr_destroy(&worker_session.imports);
	idr_destroy(&worker_session.requests);
}

static void rk_rga_job_free_release_fence_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	struct dma_fence *fence;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	if (!fence) {
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate dma fence");
		return;
	}

	dma_fence_get(fence);
	job->release_fence = fence;

	rk_rga_job_free(job);

	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence),
			RK_RGA_RELEASE_FENCE_ABORT_ERR);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	fence = rk_rga_kunit_alloc_fence(test);
	if (!fence) {
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate dma fence");
		return;
	}

	rk_rga_fence_signal(fence, 0);
	dma_fence_get(fence);
	job->release_fence = fence;

	rk_rga_job_free(job);

	KUNIT_EXPECT_EQ(test, dma_fence_get_status(fence), 1);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static struct kunit_case rk_rga_job_test_cases[] = {
	KUNIT_CASE(rk_rga_release_pending_acquire_job_kunit),
	KUNIT_CASE(rk_rga_release_queued_job_kunit),
	KUNIT_CASE(rk_rga_request_gauss_kunit),
	KUNIT_CASE(rk_rga_session_dispatch_close_handoff_kunit),
	KUNIT_CASE(rk_rga_job_free_release_fence_kunit),
	{ }
};

static struct kunit_suite rk_rga_job_test_suite = {
	.name = "rk_rga_rewrite_job",
	.test_cases = rk_rga_job_test_cases,
};

kunit_test_suite(rk_rga_job_test_suite);
