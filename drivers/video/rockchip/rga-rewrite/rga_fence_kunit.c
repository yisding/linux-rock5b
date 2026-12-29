// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_kunit_cancel_work(void *data)
{
	cancel_work_sync(data);
}

struct rk_rga_kunit_reserved_fd {
	struct sync_file *sync_file;
	int fd;
	bool installed;
};

static void rk_rga_kunit_cleanup_reserved_fd(void *data)
{
	struct rk_rga_kunit_reserved_fd *reserved = data;

	if (reserved->installed)
		close_fd(reserved->fd);
	else
		rk_rga_fence_abort_fd(reserved->fd, reserved->sync_file);
}

static struct rk_rga_kunit_reserved_fd *
rk_rga_kunit_track_reserved_fd(struct kunit *test, int fd,
				struct sync_file *sync_file)
{
	struct rk_rga_kunit_reserved_fd *reserved;
	int ret;

	if (fd < 0)
		return NULL;
	reserved = kunit_kzalloc(test, sizeof(*reserved), GFP_KERNEL);
	if (!reserved) {
		rk_rga_fence_abort_fd(fd, sync_file);
		return NULL;
	}
	reserved->fd = fd;
	reserved->sync_file = sync_file;
	ret = kunit_add_action_or_reset(test,
					rk_rga_kunit_cleanup_reserved_fd,
					reserved);
	if (ret)
		return NULL;

	return reserved;
}

static void rk_rga_last_hw_remove_pending_acquire_kunit(struct kunit *test)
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
	rk_rga_kunit_bind(test, hw);

	rk_rga_kunit_add_imports(test, session, 81, &src_import,
				 82, &dst_import);
	refcount_inc(&src_import->refs);
	refcount_inc(&dst_import->refs);

	hw->rga = session->rga;
	hw->engine = &rk_rga3_engine;
	hw->core_mask = BIT(0);
	list_add_tail(&hw->node, &session->rga->hw_list);
	session->rga->hw_count = 1;
	rk_rga_session_link(session);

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

	rk_rga_hw_remove(to_platform_device(hw->dev));
	KUNIT_EXPECT_GT(test,
			dma_fence_wait_timeout(release_fence, false,
					       msecs_to_jiffies(1000)),
			0L);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);
	/* The acquire worker drops the job, and its imports, after completion. */
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&src_import->refs, 2));
	KUNIT_EXPECT_TRUE(test, rk_rga_kunit_wait_refs(&dst_import->refs, 2));
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 2);

	KUNIT_EXPECT_EQ(test, rk_rga_release(NULL, &file), 0);
	kunit_remove_action(test, rk_rga_kunit_release_file, &file);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&src_import->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&dst_import->refs), 1);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -ENODEV);

	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	rk_rga_kunit_release_fd(test, release_fd);
	rk_rga_kunit_release_fd(test, acquire_fd);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	rk_rga_import_put(src_import);
	rk_rga_import_put(dst_import);
}

static void
rk_rga_incompatible_hw_pending_acquire_kunit(struct kunit *test)
{
	struct rk_rga_hw *rga3 = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_hw *rga2 = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_session *session;
	struct rk_rga_import *import;
	struct dma_fence *acquire_fence;
	struct dma_fence *release_fence;
	struct rk_rga_job *job;

	session = kzalloc_obj(*session, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	rga3->rga = session->rga;
	rga3->core_mask = BIT(0);
	list_add_tail(&rga3->node, &session->rga->hw_list);
	rga2->rga = session->rga;
	rga2->core_mask = BIT(2);
	list_add_tail(&rga2->node, &session->rga->hw_list);
	rk_rga_session_link(session);

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);
	job->reqs = kcalloc(1, sizeof(*job->reqs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reqs);
	job->reqs[0] = rk_rga_fill_task(BIT(2));
	job->tasks = kcalloc(1, sizeof(*job->tasks), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->tasks);
	job->tasks[0].req = job->reqs;
	job->task_count = 1;
	KUNIT_ASSERT_EQ(test, rk_rga_job_validate_tasks(job), 0);
	KUNIT_EXPECT_EQ(test, job->tasks[0].core_mask, BIT(2));
	job->sync_mode = RGA_BLIT_ASYNC;

	import = rk_rga_kunit_import(test);
	KUNIT_ASSERT_NOT_NULL(test, import);
	job->imports = kcalloc(1, sizeof(*job->imports), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->imports);
	job->imports[0] = import;
	job->import_count = 1;

	acquire_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, acquire_fence);
	dma_fence_get(acquire_fence);
	job->acquires.fences = kcalloc(1, sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.fences);
	job->acquires.fences[0] = acquire_fence;
	job->acquires.count = 1;

	release_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, release_fence);
	dma_fence_get(release_fence);
	job->release_fence = release_fence;

	KUNIT_ASSERT_EQ(test, rk_rga_session_track_job(session, job), 0);
	rk_rga_job_get(job);
	KUNIT_ASSERT_EQ(test, rk_rga_job_arm_acquire_callbacks(job), 0);
	KUNIT_ASSERT_TRUE(test, job->acquires.waiting);
	KUNIT_ASSERT_EQ(test, dma_fence_get_status(release_fence), 0);

	/* An RGA3 remains, but the RGA2/core2-only job cannot use it. */
	rga2->recovery_failed = true;
	rk_rga_sched_dispatch(rga2);
	flush_work(&job->acquires.work);

	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EIO);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_fence_signal(acquire_fence, 0);
	KUNIT_EXPECT_EQ(test, dma_fence_get_status(release_fence), -EIO);

	list_del_init(&rga3->node);
	list_del_init(&rga2->node);
	rk_rga_session_unlink(session);
	rk_rga_job_put(job);
	kunit_release_action(test, rk_rga_kunit_fence_put, acquire_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, release_fence);
	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
	kfree(session);
}

static void
rk_rga_incompatible_pending_acquire_walk_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct rk_rga_job *compatible;
	struct rk_rga_job *incompatible;
	struct rk_rga_task compatible_task = { .core_mask = BIT(2) };
	struct rk_rga_task incompatible_task = { .core_mask = BIT(3) };
	int ret;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	compatible = kunit_kzalloc(test, sizeof(*compatible), GFP_KERNEL);
	incompatible = kunit_kzalloc(test, sizeof(*incompatible), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	KUNIT_ASSERT_NOT_NULL(test, compatible);
	KUNIT_ASSERT_NOT_NULL(test, incompatible);
	KUNIT_ASSERT_NOT_NULL(test,
			      rk_rga_kunit_session_init(test, session));
	rk_rga_job_init(compatible);
	rk_rga_job_init(incompatible);
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_cancel_work,
					&compatible->acquires.work);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = kunit_add_action_or_reset(test, rk_rga_kunit_cancel_work,
					&incompatible->acquires.work);
	KUNIT_ASSERT_EQ(test, ret, 0);

	compatible->tasks = &compatible_task;
	compatible->task_count = 1;
	compatible->acquires.waiting = true;
	compatible->session = session;
	compatible->rga = session->rga;

	incompatible->tasks = &incompatible_task;
	incompatible->task_count = 1;
	incompatible->acquires.waiting = true;
	incompatible->session = session;
	incompatible->rga = session->rga;

	list_add_tail(&compatible->session_node, &session->jobs);
	list_add_tail(&incompatible->session_node, &session->jobs);

	rk_rga_session_abort_pending_acquire_jobs(session, BIT(2), -ENODEV);
	KUNIT_EXPECT_FALSE(test, incompatible->acquires.waiting);
	KUNIT_EXPECT_EQ(test, incompatible->acquires.result, -ENODEV);
	KUNIT_EXPECT_TRUE(test, compatible->acquires.waiting);
	KUNIT_EXPECT_EQ(test, compatible->acquires.result, 0);

	list_del_init(&compatible->session_node);
	list_del_init(&incompatible->session_node);
	kunit_release_action(test, rk_rga_kunit_cancel_work,
			     &compatible->acquires.work);
	kunit_release_action(test, rk_rga_kunit_cancel_work,
			     &incompatible->acquires.work);
	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
}

static void rk_rga_acquire_fd_ownership_kunit(struct kunit *test)
{
	struct rk_rga_acquire_fd fds[2] = {};
	struct dma_fence *fences[2] = {};
	struct dma_fence *fence;
	struct rk_rga_job *job;
	u32 count = 0;
	int fd;

	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	job->acquires.fences = fences;
	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	fd = rk_rga_kunit_install_fence_fd(test, fence);
	KUNIT_ASSERT_GE(test, fd, 0);

	/* Zero and negative fds name no fence. */
	KUNIT_EXPECT_EQ(test, rk_rga_job_get_fence_fd(job, 0, true, fds,
						      &count), 0);
	KUNIT_EXPECT_EQ(test, rk_rga_job_get_fence_fd(job, -1, true, fds,
						      &count), 0);
	KUNIT_EXPECT_EQ(test, count, 0U);

	/* One fence per fd, which one user-owned mention keeps open. */
	KUNIT_EXPECT_EQ(test, rk_rga_job_get_fence_fd(job, fd, true, fds,
						      &count), 0);
	KUNIT_EXPECT_EQ(test, fds[0].fd, fd);
	KUNIT_EXPECT_TRUE(test, fds[0].kernel_close);
	KUNIT_EXPECT_EQ(test, rk_rga_job_get_fence_fd(job, fd, false, fds,
						      &count), 0);
	KUNIT_EXPECT_FALSE(test, fds[0].kernel_close);
	KUNIT_EXPECT_EQ(test, rk_rga_job_get_fence_fd(job, fd, true, fds,
						      &count), 0);
	KUNIT_EXPECT_FALSE(test, fds[0].kernel_close);
	KUNIT_EXPECT_EQ(test, count, 1U);
	KUNIT_EXPECT_EQ(test, job->acquires.count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, fences[0], fence);

	dma_fence_put(fences[0]);
	rk_rga_kunit_release_fd(test, fd);

	/* An fd that names no fence is not recorded, so it is not closed. */
	count = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_job_get_fence_fd(job, fd, true, fds,
						      &count), -EINVAL);
	KUNIT_EXPECT_EQ(test, count, 0U);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static void rk_rga_acquire_fence_status_kunit(struct kunit *test)
{
	struct dma_fence *fences[2];
	struct dma_fence *err_fence;
	struct rk_rga_job *job = rk_rga_kunit_job(test, NULL, 0, 0);
	bool pending = false;

	job->acquires.fences = fences;
	job->acquires.count = ARRAY_SIZE(fences);
	fences[0] = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fences[0]);
	fences[1] = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fences[1]);

	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(job, &pending), 0);
	KUNIT_EXPECT_TRUE(test, pending);

	rk_rga_fence_signal(fences[0], 0);
	pending = false;
	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(job, &pending), 0);
	KUNIT_EXPECT_TRUE(test, pending);

	rk_rga_fence_signal(fences[1], 0);
	pending = false;
	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(job, &pending), 0);
	KUNIT_EXPECT_FALSE(test, pending);

	kunit_release_action(test, rk_rga_kunit_fence_put, fences[0]);
	kunit_release_action(test, rk_rga_kunit_fence_put, fences[1]);

	err_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, err_fence);
	rk_rga_fence_signal(err_fence, -EIO);
	job->acquires.fences = &err_fence;
	job->acquires.count = 1;
	pending = false;

	KUNIT_EXPECT_EQ(test, rk_rga_job_acquire_status(job, &pending),
			-EIO);
	KUNIT_EXPECT_FALSE(test, pending);

	kunit_release_action(test, rk_rga_kunit_fence_put, err_fence);
}

static void rk_rga_acquire_callbacks_result_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	int ret;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	job->acquires.fences = kcalloc(2, sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	if (!job->acquires.fences) {
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate acquire fence array");
		return;
	}
	job->acquires.count = 2;

	job->acquires.fences[0] = rk_rga_kunit_alloc_fence(test);
	if (!job->acquires.fences[0]) {
		kfree(job->acquires.fences);
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate ready fence");
		return;
	}
	job->acquires.fences[1] = rk_rga_kunit_alloc_fence(test);
	if (!job->acquires.fences[1]) {
		kfree(job->acquires.fences);
		kfree(job);
		KUNIT_FAIL(test, "failed to allocate pending fence");
		return;
	}
	kunit_remove_action(test, rk_rga_kunit_fence_put,
			    job->acquires.fences[0]);
	kunit_remove_action(test, rk_rga_kunit_fence_put,
			    job->acquires.fences[1]);

	rk_rga_fence_signal(job->acquires.fences[0], 0);
	rk_rga_job_get(job);
	ret = rk_rga_job_arm_acquire_callbacks(job);
	KUNIT_EXPECT_EQ(test, ret, 0);
	if (ret) {
		rk_rga_job_put(job);
		rk_rga_job_put(job);
		return;
	}

	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 1);
	KUNIT_EXPECT_TRUE(test, job->acquires.waiting);
	KUNIT_EXPECT_FALSE(test, job->done);

	rk_rga_fence_signal(job->acquires.fences[1], -EIO);
	flush_work(&job->acquires.work);

	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_FALSE(test, job->acquires.waiting);
	KUNIT_EXPECT_TRUE(test, job->done);

	rk_rga_job_put(job);
}

static void rk_rga_acquire_abort_during_arming_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	struct dma_fence *fences[2];
	int ret;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	job->acquires.fences = kcalloc(2, sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.fences);
	job->acquires.waiters = kcalloc(2, sizeof(*job->acquires.waiters),
				       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.waiters);
	job->acquires.count = 2;
	for (u32 i = 0; i < ARRAY_SIZE(fences); i++) {
		fences[i] = rk_rga_kunit_alloc_fence(test);
		KUNIT_ASSERT_NOT_NULL(test, fences[i]);
		job->acquires.fences[i] = fences[i];
		kunit_remove_action(test, rk_rga_kunit_fence_put, fences[i]);
	}

	atomic_set(&job->acquires.pending_count, 1);
	atomic_set(&job->acquires.work_queued, 0);
	WRITE_ONCE(job->acquires.result, 0);
	rk_rga_job_get(job);

	/*
	 * An early callback can retire while the next waiter is still uninitialized,
	 * but the sentinel prevents work from being queued and waiting_acquire is
	 * not visible to abort paths yet.
	 */
	atomic_inc(&job->acquires.pending_count);
	job->acquires.waiters[0].set = &job->acquires;
	ret = dma_fence_add_callback(fences[0],
				     &job->acquires.waiters[0].cb,
				     rk_rga_job_acquire_cb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rk_rga_fence_signal(fences[0], 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 1);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[0].set, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 0);
	KUNIT_EXPECT_FALSE(test, job->acquires.waiting);
	KUNIT_EXPECT_FALSE(test, job->done);

	atomic_inc(&job->acquires.pending_count);
	job->acquires.waiters[1].set = &job->acquires;
	ret = dma_fence_add_callback(fences[1],
				     &job->acquires.waiters[1].cb,
				     rk_rga_job_acquire_cb);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rk_rga_job_publish_armed_acquire_callbacks(job);
	KUNIT_EXPECT_TRUE(test, job->acquires.waiting);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 0);

	/* Once published, every visible waiter has a valid registered callback. */
	rk_rga_job_abort_pending_acquire(job, -ECANCELED);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[1].set, NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.pending_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 1);
	flush_work(&job->acquires.work);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_fence_signal(fences[1], 0);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	rk_rga_job_put(job);
}

/*
 * When a cancel decrements the last pending acquire callback, that cancel owns
 * the zero-crossing and must be the party that queues the acquire work.
 */
static void rk_rga_acquire_abort_queues_last_kunit(struct kunit *test)
{
	struct rk_rga_job *job;
	struct dma_fence *fences[2];
	struct rk_rga_kunit_race_thread signal_thread;
	struct rk_rga_kunit_race_thread abort_thread;
	struct task_struct *signal_task;
	struct task_struct *abort_task;
	struct completion start;
	int ret;

	job = kzalloc_obj(*job, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	rk_rga_job_init(job);

	job->acquires.fences = kcalloc(ARRAY_SIZE(fences),
				      sizeof(*job->acquires.fences),
				      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.fences);
	job->acquires.waiters = kcalloc(ARRAY_SIZE(fences),
				       sizeof(*job->acquires.waiters),
				       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->acquires.waiters);
	job->acquires.count = ARRAY_SIZE(fences);
	for (u32 i = 0; i < ARRAY_SIZE(fences); i++) {
		fences[i] = rk_rga_kunit_alloc_fence(test);
		KUNIT_ASSERT_NOT_NULL(test, fences[i]);
		job->acquires.fences[i] = fences[i];
		kunit_remove_action(test, rk_rga_kunit_fence_put, fences[i]);
	}

	/* Two callbacks race, with the arming bias already dropped. */
	atomic_set(&job->acquires.pending_count, ARRAY_SIZE(fences));
	atomic_set(&job->acquires.work_queued, 0);
	WRITE_ONCE(job->acquires.result, 0);
	WRITE_ONCE(job->acquires.waiting, true);
	rk_rga_job_get(job);
	for (u32 i = 0; i < ARRAY_SIZE(fences); i++) {
		job->acquires.waiters[i].set = &job->acquires;
		ret = dma_fence_add_callback(fences[i],
					     &job->acquires.waiters[i].cb,
					     rk_rga_job_acquire_cb);
		KUNIT_ASSERT_EQ(test, ret, 0);
	}

	init_completion(&start);
	signal_thread = (struct rk_rga_kunit_race_thread) {
		.start = &start,
		.job = job,
		.fence = fences[0],
		.op = RK_RGA_KUNIT_RACE_SIGNAL,
	};
	abort_thread = (struct rk_rga_kunit_race_thread) {
		.start = &start,
		.job = job,
		.op = RK_RGA_KUNIT_RACE_ABORT,
	};
	init_completion(&signal_thread.done);
	init_completion(&abort_thread.done);
	signal_task = kthread_run(rk_rga_kunit_race_thread, &signal_thread,
				  "rga-kunit-signal");
	if (IS_ERR(signal_task)) {
		rk_rga_job_abort_pending_acquire(job, -ECANCELED);
		flush_work(&job->acquires.work);
		rk_rga_job_put(job);
		KUNIT_FAIL_AND_ABORT(test, "failed to start signal thread");
	}
	abort_task = kthread_run(rk_rga_kunit_race_thread, &abort_thread,
				 "rga-kunit-abort");
	if (IS_ERR(abort_task)) {
		complete_all(&start);
		kthread_stop(signal_task);
		rk_rga_job_abort_pending_acquire(job, -ECANCELED);
		flush_work(&job->acquires.work);
		rk_rga_job_put(job);
		KUNIT_FAIL_AND_ABORT(test, "failed to start abort thread");
	}
	complete_all(&start);
	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&signal_thread.done,
						    msecs_to_jiffies(1000)),
			0UL);
	KUNIT_EXPECT_GT(test,
			wait_for_completion_timeout(&abort_thread.done,
						    msecs_to_jiffies(1000)),
			0UL);
	kthread_stop(signal_task);
	kthread_stop(abort_task);

	KUNIT_EXPECT_EQ(test, atomic_read(&job->acquires.work_queued), 1);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[0].set, NULL);
	KUNIT_EXPECT_PTR_EQ(test, job->acquires.waiters[1].set, NULL);

	flush_work(&job->acquires.work);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	rk_rga_fence_signal(fences[1], 0);
	rk_rga_job_put(job);
}

static void rk_rga_release_fence_fd_state_kunit(struct kunit *test)
{
	struct sync_file *sync_file;
	struct dma_fence *fd_fence;
	struct dma_fence *fence;
	struct rk_rga_kunit_reserved_fd *reserved;
	int fd;

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	fd = rk_rga_fence_create_fd(fence, &sync_file);
	reserved = rk_rga_kunit_track_reserved_fd(test, fd, sync_file);
	KUNIT_ASSERT_NOT_NULL(test, reserved);
	KUNIT_ASSERT_GE(test, fd, 0);

	/* Reserved descriptors must stay invisible until user copy succeeds. */
	fd_fence = rk_rga_kunit_get_fence(test, fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence)
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);

	rk_rga_fence_install_fd(fd, sync_file);
	reserved->installed = true;
	fd_fence = rk_rga_kunit_get_fence(test, fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, fence);
	if (fd_fence)
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);
	kunit_release_action(test, rk_rga_kunit_cleanup_reserved_fd,
			     reserved);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);

	fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fence);
	fd = rk_rga_fence_create_fd(fence, &sync_file);
	reserved = rk_rga_kunit_track_reserved_fd(test, fd, sync_file);
	KUNIT_ASSERT_NOT_NULL(test, reserved);
	KUNIT_ASSERT_GE(test, fd, 0);
	kunit_remove_action(test, rk_rga_kunit_cleanup_reserved_fd, reserved);
	rk_rga_fence_abort_fd(fd, sync_file);
	fd_fence = rk_rga_kunit_get_fence(test, fd);
	KUNIT_EXPECT_PTR_EQ(test, fd_fence, NULL);
	if (fd_fence)
		kunit_release_action(test, rk_rga_kunit_fence_put, fd_fence);
	kunit_release_action(test, rk_rga_kunit_fence_put, fence);
}

static struct kunit_case rk_rga_fence_test_cases[] = {
	KUNIT_CASE(rk_rga_last_hw_remove_pending_acquire_kunit),
	KUNIT_CASE(rk_rga_incompatible_hw_pending_acquire_kunit),
	KUNIT_CASE(rk_rga_incompatible_pending_acquire_walk_kunit),
	KUNIT_CASE(rk_rga_acquire_fd_ownership_kunit),
	KUNIT_CASE(rk_rga_acquire_fence_status_kunit),
	KUNIT_CASE(rk_rga_acquire_callbacks_result_kunit),
	KUNIT_CASE(rk_rga_acquire_abort_during_arming_kunit),
	KUNIT_CASE(rk_rga_acquire_abort_queues_last_kunit),
	KUNIT_CASE(rk_rga_release_fence_fd_state_kunit),
	{ }
};

static struct kunit_suite rk_rga_fence_test_suite = {
	.name = "rk_rga_rewrite_fence",
	.test_cases = rk_rga_fence_test_cases,
};

kunit_test_suite(rk_rga_fence_test_suite);
