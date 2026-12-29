// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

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

#define RK_RGA_KUNIT_FENCES	3

/* A job of @session for the cores in @core_mask, with @count open fences. */
static struct rk_rga_job *
rk_rga_kunit_waiting_job(struct kunit *test, struct rk_rga_session *session,
			 u32 core_mask, u32 count)
{
	struct rk_rga_job *job = rk_rga_kunit_startable_job(test, session, 1,
							    core_mask);
	struct dma_fence **fences = kunit_kcalloc(test, count, sizeof(*fences),
						  GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, fences);
	for (u32 i = 0; i < count; i++) {
		fences[i] = rk_rga_kunit_alloc_fence(test);
		KUNIT_ASSERT_NOT_NULL(test, fences[i]);
	}
	job->acquire.fences = fences;
	job->acquire.count = count;
	job->release_fence = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, job->release_fence);

	return job;
}

/* Two cores of one service, for core masks BIT(0) and BIT(2). */
static void rk_rga_kunit_two_cores(struct kunit *test, struct rk_rga_hw **hw)
{
	for (u32 i = 0; i < 2; i++) {
		hw[i] = rk_rga_kunit_fake_hw(test);
		rk_rga_kunit_add_device(test, hw[i]);
		hw[i]->core_mask = BIT(2 * i);
		hw[i]->rga = hw[0]->rga;
		list_add_tail(&hw[i]->node, &hw[0]->rga->hw_list);
	}
}

/* A core dies: the jobs that need it do not wait any longer, others do. */
static void rk_rga_stranded_waits_kunit(struct kunit *test)
{
	struct rk_rga_job *stranded, *late, *other;
	struct rk_rga_session *session;
	struct rk_rga_hw *hw[2];

	rk_rga_kunit_two_cores(test, hw);
	session = rk_rga_kunit_session(hw[0]);
	rk_rga_session_link(session);

	stranded = rk_rga_kunit_waiting_job(test, session, BIT(2), 1);
	rk_rga_acquire_start(stranded);
	other = rk_rga_kunit_waiting_job(test, session, BIT(0), 1);
	rk_rga_acquire_start(other);
	flush_work(&stranded->acquire.work);
	KUNIT_EXPECT_FALSE(test, stranded->done);

	hw[1]->recovery_failed = true;
	rk_rga_sched_dispatch(hw[1]);
	flush_work(&stranded->acquire.work);
	rk_rga_kunit_expect_ended(test, stranded, -EIO);

	/* It is too late for a job that comes now, too. */
	late = rk_rga_kunit_waiting_job(test, session, BIT(2), 1);
	rk_rga_acquire_start(late);
	flush_work(&late->acquire.work);
	rk_rga_kunit_expect_ended(test, late, -ENODEV);

	/* Nobody listens to their fences any more. */
	rk_rga_fence_signal(stranded->acquire.fences[0], 0);
	rk_rga_fence_signal(late->acquire.fences[0], 0);
	KUNIT_EXPECT_FALSE(test, work_pending(&stranded->acquire.work));
	KUNIT_EXPECT_FALSE(test, work_pending(&late->acquire.work));

	KUNIT_EXPECT_FALSE(test, other->done);
	KUNIT_EXPECT_TRUE(test, other->acquire.waiting);
	rk_rga_fence_signal(other->acquire.fences[0], 0);
	flush_work(&other->acquire.work);
	KUNIT_EXPECT_PTR_EQ(test, hw[0]->active, other);
	rk_rga_kunit_interrupt(test, hw[0]);
	rk_rga_kunit_expect_ended(test, other, 0);

	rk_rga_session_unlink(session);
	list_del_init(&hw[1]->node);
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
	job->acquire.fences = fences;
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
	KUNIT_EXPECT_EQ(test, job->acquire.count, 1U);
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

static void rk_rga_acquire_status_kunit(struct kunit *test)
{
	struct dma_fence *fences[2];
	struct rk_rga_acquire aq = { .fences = fences };

	/* Nothing to wait for. */
	KUNIT_EXPECT_EQ(test, rk_rga_acquire_status(&aq), 1);

	aq.count = ARRAY_SIZE(fences);
	for (u32 i = 0; i < aq.count; i++) {
		fences[i] = rk_rga_kunit_alloc_fence(test);
		KUNIT_ASSERT_NOT_NULL(test, fences[i]);
	}
	KUNIT_EXPECT_EQ(test, rk_rga_acquire_status(&aq), 0);
	rk_rga_fence_signal(fences[0], 0);
	KUNIT_EXPECT_EQ(test, rk_rga_acquire_status(&aq), 0);
	rk_rga_fence_signal(fences[1], 0);
	KUNIT_EXPECT_EQ(test, rk_rga_acquire_status(&aq), 1);

	/* One failure is enough, whatever the others do. */
	fences[0] = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fences[0]);
	fences[1] = rk_rga_kunit_alloc_fence(test);
	KUNIT_ASSERT_NOT_NULL(test, fences[1]);
	rk_rga_fence_signal(fences[1], -EIO);
	KUNIT_EXPECT_EQ(test, rk_rga_acquire_status(&aq), -EIO);
}

/* Their results, in the order of the request. */
static const int rk_rga_kunit_fence_errors[RK_RGA_KUNIT_FENCES] = {
	-EIO, -ETIMEDOUT, -ENXIO,
};

/* All orders in which three fences, or fewer, can signal. */
static const u8 rk_rga_kunit_fence_orders[][RK_RGA_KUNIT_FENCES] = {
	{ 0, 1, 2 }, { 0, 2, 1 }, { 1, 0, 2 },
	{ 1, 2, 0 }, { 2, 0, 1 }, { 2, 1, 0 },
};

struct rk_rga_kunit_wait {
	u32 count;	/* fences */
	const u8 *order;
	u32 failing;	/* a bit per fence */
	u32 early;	/* so many signal before the wait */
	u32 cancel;	/* after so many it is cancelled, if that is < count */
};

/* What the job of @wait has to end with; 0 if it goes to a core. */
static int rk_rga_kunit_wait_result(const struct rk_rga_kunit_wait *wait)
{
	u32 signaled = 0;

	for (u32 i = 0; i < wait->count; i++)
		if (i < wait->cancel)
			signaled |= BIT(wait->order[i]);

	/* The first that failed counts, but we look at them one by one. */
	for (u32 i = 0; i < wait->count; i++) {
		if (!(signaled & BIT(i)))
			return -ECANCELED;
		if (wait->failing & BIT(i))
			return rk_rga_kunit_fence_errors[i];
	}

	return 0;
}

static void rk_rga_kunit_try_wait(struct kunit *test, struct rk_rga_hw *hw,
				  const struct rk_rga_kunit_wait *wait)
{
	struct rk_rga_session *session = rk_rga_kunit_session(hw);
	struct rk_rga_job *job = rk_rga_kunit_waiting_job(test, session, BIT(0),
							  wait->count);
	int result = rk_rga_kunit_wait_result(wait);

	for (u32 i = 0; i <= wait->count; i++) {
		if (i == wait->early)
			rk_rga_acquire_start(job);
		if (i >= wait->early) {
			flush_work(&job->acquire.work);
			KUNIT_EXPECT_EQ(test, job->acquire.waiting,
					i < wait->count);
		}
		if (i == wait->count)
			break;
		KUNIT_EXPECT_FALSE(test, job->done);
		if (i == wait->cancel) {
			rk_rga_session_cancel_waits(session, 0, -ECANCELED);
			flush_work(&job->acquire.work);
			break;
		}
		rk_rga_fence_signal(job->acquire.fences[wait->order[i]],
				    wait->failing & BIT(wait->order[i]) ?
				    rk_rga_kunit_fence_errors[wait->order[i]] :
				    0);
	}

	if (!result) {
		KUNIT_EXPECT_PTR_EQ(test, hw->active, job);
		rk_rga_kunit_interrupt(test, hw);
	}
	rk_rga_kunit_expect_ended(test, job, result);
	if (job->result != result)
		kunit_err(test, "fences %u, order %u %u %u, failing %#x, early %u, cancel %u",
			  wait->count, wait->order[0], wait->order[1],
			  wait->order[2], wait->failing, wait->early,
			  wait->cancel);
}

static void rk_rga_kunit_try_order(struct kunit *test, struct rk_rga_hw *hw,
				   u32 count, const u8 *order)
{
	struct rk_rga_kunit_wait wait = { .count = count, .order = order };

	/* This one is for more fences than we have. */
	for (u32 i = 0; i < count; i++)
		if (order[i] >= count)
			return;

	for (wait.failing = 0; wait.failing < BIT(count); wait.failing++)
		for (wait.early = 0; wait.early <= count; wait.early++)
			for (wait.cancel = wait.early; wait.cancel <= count;
			     wait.cancel++)
				rk_rga_kunit_try_wait(test, hw, &wait);
}

/*
 * A job goes on when its last fence has signalled, in whatever order they do,
 * and fails with the first in the request that failed.  It can be cancelled as
 * long as one is open.
 */
static void rk_rga_acquire_orders_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);

	rk_rga_kunit_add_device(test, hw);
	hw->core_mask = BIT(0);
	list_add_tail(&hw->node, &hw->rga->hw_list);

	for (u32 count = 1; count <= RK_RGA_KUNIT_FENCES; count++)
		for (u32 i = 0; i < ARRAY_SIZE(rk_rga_kunit_fence_orders); i++)
			rk_rga_kunit_try_order(test, hw, count,
					       rk_rga_kunit_fence_orders[i]);
}

#define RK_RGA_KUNIT_CANCELS	10000

static void rk_rga_kunit_signal_fences(void *data)
{
	struct dma_fence **fences = data;

	for (u32 i = 0; i < RK_RGA_KUNIT_FENCES; i++) {
		rk_rga_fence_signal(fences[i], 0);
		dma_fence_put(fences[i]);
		/* The job goes on to wait for the next one. */
		schedule();
	}
}

/*
 * The wait is cancelled while its fences signal.  Whoever is first decides what
 * becomes of the job, and it becomes that once.
 */
static void rk_rga_cancel_races_signal_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_session *session = rk_rga_kunit_session(hw);
	struct rk_rga_kunit_racer *signals;
	struct dma_fence **fences;
	u32 cancelled[RK_RGA_KUNIT_FENCES + 1] = {};

	rk_rga_kunit_add_device(test, hw);
	hw->core_mask = BIT(0);
	/* The jobs that get through stay in the queue. */
	hw->suspended = true;
	list_add_tail(&hw->node, &hw->rga->hw_list);
	fences = kunit_kcalloc(test, RK_RGA_KUNIT_FENCES, sizeof(*fences),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fences);
	signals = rk_rga_kunit_racer(test, rk_rga_kunit_signal_fences, fences);

	for (int round = 1; round <= RK_RGA_KUNIT_CANCELS; round++) {
		struct rk_rga_job *job = rk_rga_kunit_owned_job(test, session,
								1);
		struct rk_rga_acquire *aq = &job->acquire;

		aq->fences = kcalloc(RK_RGA_KUNIT_FENCES, sizeof(*aq->fences),
				     GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, aq->fences);
		for (; aq->count < RK_RGA_KUNIT_FENCES; aq->count++) {
			fences[aq->count] = rk_rga_fence_create(hw->rga);
			KUNIT_ASSERT_NOT_NULL(test, fences[aq->count]);
			aq->fences[aq->count] = dma_fence_get(fences[aq->count]);
		}

		rk_rga_kunit_go(signals);
		rk_rga_acquire_start(job);
		/* Come at another moment each time, sometimes too late. */
		ndelay(round % 256 * 70);
		rk_rga_session_cancel_waits(session, 0, -ECANCELED);
		rk_rga_kunit_join(signals);
		flush_work(&aq->work);

		KUNIT_ASSERT_FALSE(test, aq->waiting);
		cancelled[aq->next]++;
		if (aq->next < aq->count) {
			KUNIT_ASSERT_TRUE(test, job->done);
			KUNIT_ASSERT_EQ(test, job->result, -ECANCELED);
		} else {
			KUNIT_ASSERT_FALSE(test, job->done);
			KUNIT_ASSERT_EQ(test, hw->queued_jobs, 1U);
			rk_rga_sched_abort(hw, session, -EIO);
			KUNIT_ASSERT_EQ(test, job->result, -EIO);
		}
		KUNIT_ASSERT_EQ(test, hw->queued_jobs, 0U);
		KUNIT_ASSERT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_ASSERT_EQ(test,
				atomic_read(&hw->rga->stats.completed_job_count),
				round);
		rk_rga_job_put(job);
	}
	kunit_info(test, "cancelled at fence 1: %u, 2: %u, 3: %u; too late: %u\n",
		   cancelled[0], cancelled[1], cancelled[2], cancelled[3]);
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
	KUNIT_CASE(rk_rga_stranded_waits_kunit),
	KUNIT_CASE(rk_rga_acquire_fd_ownership_kunit),
	KUNIT_CASE(rk_rga_acquire_status_kunit),
	KUNIT_CASE(rk_rga_acquire_orders_kunit),
	KUNIT_CASE_SLOW(rk_rga_cancel_races_signal_kunit),
	KUNIT_CASE(rk_rga_release_fence_fd_state_kunit),
	{ }
};

static struct kunit_suite rk_rga_fence_test_suite = {
	.name = "rk_rga_rewrite_fence",
	.test_cases = rk_rga_fence_test_cases,
};

kunit_test_suite(rk_rga_fence_test_suite);
