// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <linux/sched/signal.h>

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

	ret = rk_rga_kunit_ioctl(session, RGA_BLIT_ASYNC, task_user);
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

	job->run.hw = hw;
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
	KUNIT_EXPECT_TRUE(test, list_empty(&job->session_node));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EFAULT);

	list_del_init(&hw->node);
	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
}

static int rk_rga_kunit_try_create(struct rk_rga_session *session,
				   const struct rga_user_request *user,
				   const struct rga_req *task)
{
	struct rk_rga_job *job;

	job = rk_rga_job_create(session, user,
				kmemdup(task, sizeof(*task), GFP_KERNEL), false);
	if (IS_ERR(job))
		return PTR_ERR(job);
	rk_rga_job_put(job);

	return 0;
}

static void rk_rga_request_gauss_kunit(struct kunit *test)
{
	struct rga_req task =
		rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					  RK_RGA_FORMAT_RGBA_8888);
	u32 coeffs[3] = { 1, 2, 3 };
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
	KUNIT_EXPECT_MEMEQ(test, job->tasks[0].gauss, coeffs, sizeof(coeffs));
	rk_rga_job_put(job);

	/* Three weights and where they are, or no blur. */
	user.id = 0;
	task.gauss_config.size = 5;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_try_create(&session, &user, &task),
			-EINVAL);
	task.gauss_config.size = 3;
	task.gauss_config.coe_ptr = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_try_create(&session, &user, &task),
			-EINVAL);

	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);
	rk_rga_kunit_drop_imports(test, &session, 41, src_import,
				  42, dst_import);
}

static int rk_rga_kunit_lowest_free_fd(void)
{
	int fd = get_unused_fd_flags(O_CLOEXEC);

	put_unused_fd(fd);

	return fd;
}

struct rk_rga_kunit_submit {
	bool async;
	bool bad_task, no_core, no_fd, bad_user;
	bool waits;		/* for a fence that signals later */
	int fence;		/* the error of one that has signalled */
	int start;		/* what starting the engine returns */
	int ret, result;	/* of the call and of the job */
};

static void rk_rga_kunit_try_submit(struct kunit *test,
				    const struct rk_rga_kunit_submit *c)
{
	struct rga_req tasks[2] = {
		[0 ... 1] = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
						      RK_RGA_FORMAT_RGBA_8888),
	};
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
	struct dma_fence *acquire = rk_rga_kunit_alloc_fence(test);
	__s32 __user *user = rk_rga_kunit_user_buffer(test, sizeof(*user));
	unsigned long *fds = &current->signal->rlim[RLIMIT_NOFILE].rlim_cur;
	unsigned long max_fds = *fds;
	int free_fd = rk_rga_kunit_lowest_free_fd();
	int fd;

	KUNIT_ASSERT_NOT_NULL(test, acquire);
	KUNIT_ASSERT_NOT_NULL(test, user);
	rk_rga_kunit_add_device(test, hw);
	hw->core_mask = BIT(0);
	hw->removing = c->no_core;
	list_add_tail(&hw->node, &hw->rga->hw_list);
	rk_rga_kunit_engine_of(hw)->start_result = c->start;

	tasks[1].uvhds_mode = c->bad_task;
	rk_rga_kunit_set_tasks(test, job, tasks, ARRAY_SIZE(tasks));
	job->sync_mode = c->async ? RGA_BLIT_ASYNC : RGA_BLIT_SYNC;
	job->acquire.fences = &acquire;
	job->acquire.count = c->waits || c->fence;
	if (c->fence)
		rk_rga_fence_signal(acquire, c->fence);

	if (c->no_fd)
		*fds = 0;
	KUNIT_EXPECT_EQ(test,
			rk_rga_job_submit(rk_rga_kunit_session(hw), job,
					  c->bad_user ?
					  (void __user *)TASK_SIZE : user),
			c->ret);
	*fds = max_fds;
	if (c->waits)
		rk_rga_fence_signal(acquire, 0);
	flush_work(&job->acquire.work);
	while (hw->active)
		rk_rga_kunit_interrupt(test, hw);

	rk_rga_kunit_expect_ended(test, job, c->result);
	/* All tasks run or none, even if its fence comes at a bad moment. */
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine_of(hw)->starts,
			c->result ? 0U : job->task_count);
	if (c->bad_task)
		KUNIT_EXPECT_EQ(test, job->tasks[0].core_mask, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.completed_job_count),
			1);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.unsupported_count),
			c->bad_task);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);

	if (c->async && !c->ret) {
		KUNIT_EXPECT_EQ(test, get_user(fd, user), 0);
		KUNIT_EXPECT_PTR_EQ(test, rk_rga_kunit_get_fence(test, fd),
				    job->release_fence);
		close_fd(fd);
	}
	/* A submit that failed keeps neither a number nor a file. */
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_lowest_free_fd(), free_fd);
	if (c->async)
		KUNIT_EXPECT_TRUE(test,
				  rk_rga_kunit_wait_refs(&job->release_fence->refcount.refcount,
							 c->ret ? 1 : 2));
	dma_fence_put(job->release_fence);
}

/* However far a submit gets, its job ends once, and only success is a fence. */
static void rk_rga_submit_results_kunit(struct kunit *test)
{
	static const struct rk_rga_kunit_submit cases[] = {
		{ .start = -ETIMEDOUT, .ret = -ETIMEDOUT, .result = -ETIMEDOUT },
		{ .fence = -EIO, .ret = -EIO, .result = -EIO },
		{ .bad_task = true, .ret = -EOPNOTSUPP, .result = -EOPNOTSUPP },
		{ .no_core = true, .ret = -ENODEV, .result = -ENODEV },
		{ .async = true },
		{ .async = true, .waits = true },
		{ .async = true, .start = -ETIMEDOUT, .result = -ETIMEDOUT },
		{ .async = true, .fence = -EIO, .ret = -EIO, .result = -EIO },
		{ .async = true, .bad_task = true,
		  .ret = -EOPNOTSUPP, .result = -EOPNOTSUPP },
		/* The caller hears of it from the release fence. */
		{ .async = true, .bad_task = true, .waits = true,
		  .result = -ENODEV },
		{ .async = true, .no_core = true,
		  .ret = -ENODEV, .result = -ENODEV },
		{ .async = true, .no_fd = true,
		  .ret = -EMFILE, .result = -EMFILE },
		/* It is too late to take the job back. */
		{ .async = true, .bad_user = true, .ret = -EFAULT },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		rk_rga_kunit_try_submit(test, &cases[i]);
		if (test->status == KUNIT_FAILURE)
			KUNIT_FAIL_AND_ABORT(test, "in case %u", i);
	}
}

static struct kunit_case rk_rga_job_test_cases[] = {
	KUNIT_CASE(rk_rga_release_pending_acquire_job_kunit),
	KUNIT_CASE(rk_rga_release_queued_job_kunit),
	KUNIT_CASE(rk_rga_request_gauss_kunit),
	KUNIT_CASE(rk_rga_submit_results_kunit),
	{ }
};

static struct kunit_suite rk_rga_job_test_suite = {
	.name = "rk_rga_rewrite_job",
	.test_cases = rk_rga_job_test_cases,
};

kunit_test_suite(rk_rga_job_test_suite);
