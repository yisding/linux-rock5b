// SPDX-License-Identifier: GPL-2.0-only
#include "rga_drv.h"
#include <kunit/visibility.h>

static const char *rk_rga_fence_get_name(struct dma_fence *fence)
{
	return "rockchip-rga-rewrite";
}

static void rk_rga_fence_release(struct dma_fence *fence)
{
	dma_fence_free(fence);
	/*
	 * Exported sync_file fds pin only the built-in sync core, not this
	 * module, so each live fence holds a module reference to keep
	 * fence->ops and the shared fence lock resident until the last
	 * holder drops the fence.
	 */
	module_put(THIS_MODULE);
}

VISIBLE_IF_KUNIT const struct dma_fence_ops rk_rga_fence_ops = {
	.get_driver_name = rk_rga_fence_get_name,
	.get_timeline_name = rk_rga_fence_get_name,
	.release = rk_rga_fence_release,
};

static struct dma_fence *rk_rga_fence_alloc(struct rk_rga_service *rga)
{
	struct dma_fence *fence;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (!fence)
		return ERR_PTR(-ENOMEM);

	/*
	 * Jobs can complete on any core in any order, so a shared timeline
	 * would signal out of order and let a sync_file merge collapse
	 * distinct jobs into the highest seqno.  Give every fence its own
	 * context so no cross-job ordering is ever claimed.
	 */
	__module_get(THIS_MODULE);
	dma_fence_init(fence, &rk_rga_fence_ops, &rga->fence_lock,
		       dma_fence_context_alloc(1), 1);
	atomic_inc(&rga->release_fence_count);

	return fence;
}

void rk_rga_fence_signal(struct dma_fence *fence, int result)
{
	if (!fence || dma_fence_is_signaled(fence))
		return;

	if (result < 0)
		dma_fence_set_error(fence, result);
	dma_fence_signal(fence);
}

int rk_rga_fence_create_fd(struct dma_fence *fence,
			   struct sync_file **sync_file_out)
{
	struct sync_file *sync_file;
	int fd;

	fd = get_unused_fd_flags(O_CLOEXEC);
	if (fd < 0)
		return fd;

	sync_file = sync_file_create(fence);
	if (!sync_file) {
		put_unused_fd(fd);
		return -ENOMEM;
	}

	*sync_file_out = sync_file;

	return fd;
}

void rk_rga_fence_install_fd(int fd, struct sync_file *sync_file)
{
	fd_install(fd, sync_file->file);
}

void rk_rga_fence_abort_fd(int fd, struct sync_file *sync_file)
{
	fput(sync_file->file);
	put_unused_fd(fd);
}

void rk_rga_put_fence_array(struct dma_fence **fences, u32 fence_count)
{
	for (u32 i = 0; i < fence_count; i++)
		dma_fence_put(fences[i]);
	kfree(fences);
}

void rk_rga_close_kernel_acquire_fds(const struct rk_rga_acquire_fd *fds,
				     u32 fd_count)
{
	for (u32 i = 0; i < fd_count; i++) {
		if (fds[i].kernel_close)
			close_fd(fds[i].fd);
	}
}

int rk_rga_job_get_fence_fd(struct rk_rga_job *job, int fd,
			    bool kernel_close,
			    struct rk_rga_acquire_fd *fds, u32 *fd_count)
{
	struct dma_fence *fence;

	/*
	 * Requests are zero-initialized, and the vendor driver takes only a
	 * positive fd for a fence: zero is "none", never stdin.
	 */
	if (fd <= 0)
		return 0;

	for (u32 i = 0; i < *fd_count; i++) {
		if (fds[i].fd == fd) {
			fds[i].kernel_close &= kernel_close;
			return 0;
		}
	}

	fence = sync_file_get_fence(fd);
	if (!fence)
		return -EINVAL;

	job->acquires.fences[job->acquires.count++] = fence;
	fds[(*fd_count)++] = (struct rk_rga_acquire_fd) { fd, kernel_close };

	return 0;
}

/*
 * Cancel any still-pending acquire callbacks. Returns true when this cancel
 * drove pending_acquire_count to zero, i.e. it (not a racing callback) is the
 * party responsible for queuing the acquire work. Only the caller whose own
 * decrement crosses zero may queue, so the zero-crossing right is held by
 * exactly one of the callback path and the cancel path.
 */
bool rk_rga_job_cancel_acquire_callbacks(struct rk_rga_job *job)
{
	bool crossed = false;

	if (!job->acquires.waiters)
		return false;

	for (u32 i = 0; i < job->acquires.count; i++) {
		struct rk_rga_fence_waiter *waiter = &job->acquires.waiters[i];
		struct rk_rga_acquire_set *owner;

		if (!READ_ONCE(waiter->set))
			continue;

		dma_fence_remove_callback(job->acquires.fences[i],
					  &waiter->cb);
		/* Removal and callback claim the waiter exactly once. */
		owner = xchg(&waiter->set, NULL);
		if (owner &&
		    atomic_dec_and_test(&owner->pending_count))
			crossed = true;
	}

	return crossed;
}

int rk_rga_job_acquire_status(struct rk_rga_job *job, bool *pending)
{
	for (u32 i = 0; i < job->acquires.count; i++) {
		int status = dma_fence_get_status(job->acquires.fences[i]);

		if (status < 0)
			return status;
		if (!status)
			*pending = true;
	}

	return 0;
}

static void rk_rga_job_set_acquire_result(struct rk_rga_job *job, int result)
{
	if (result < 0 && !READ_ONCE(job->acquires.result))
		WRITE_ONCE(job->acquires.result, result);
}

static void rk_rga_job_set_waiting_acquire(struct rk_rga_job *job,
					   bool waiting)
{
	struct rk_rga_session *session = READ_ONCE(job->session);
	unsigned long flags;

	if (!session) {
		WRITE_ONCE(job->acquires.waiting, waiting);
		return;
	}

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session == session && job->session_linked)
		job->acquires.waiting = waiting;
	spin_unlock_irqrestore(&session->job_lock, flags);
}

static void rk_rga_job_abort_acquire_state(struct rk_rga_job *job,
					   int result)
{
	struct rk_rga_session *session = READ_ONCE(job->session);
	unsigned long flags;

	if (!session) {
		if (READ_ONCE(job->acquires.waiting)) {
			rk_rga_job_set_acquire_result(job, result);
			WRITE_ONCE(job->acquires.waiting, false);
		}
		return;
	}

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session == session && job->session_linked &&
	    job->acquires.waiting) {
		rk_rga_job_set_acquire_result(job, result);
		job->acquires.waiting = false;
	}
	spin_unlock_irqrestore(&session->job_lock, flags);
}

static bool
rk_rga_session_begin_acquire_dispatch(struct rk_rga_session *session,
				      struct rk_rga_job *job)
{
	unsigned long flags;
	bool dispatch = false;

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session == session && job->session_linked &&
	    job->acquires.waiting) {
		job->acquires.waiting = false;
		if (!session->closing) {
			session->dispatching_jobs++;
			dispatch = true;
		}
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	return dispatch;
}

static void rk_rga_job_queue_acquire_work(struct rk_rga_job *job)
{
	if (atomic_cmpxchg(&job->acquires.work_queued, 0, 1) == 0)
		queue_work(system_highpri_wq, &job->acquires.work);
}

static bool rk_rga_job_is_pending_acquire(struct rk_rga_job *job)
{
	return job->acquires.waiting;
}

VISIBLE_IF_KUNIT void rk_rga_job_abort_pending_acquire(struct rk_rga_job *job,
						       int result)
{
	rk_rga_job_abort_acquire_state(job, result);
	/*
	 * Queue only if this cancel is the decrement that reached zero. Reading
	 * the count instead would let a concurrent callback's decrement be
	 * observed here, so both parties would call into the job after the
	 * acquire work had already run and dropped the last reference.
	 */
	if (rk_rga_job_cancel_acquire_callbacks(job))
		rk_rga_job_queue_acquire_work(job);
}

/* Every remaining task needs a core once its predecessor is done. */
VISIBLE_IF_KUNIT bool rk_rga_job_can_finish_on(const struct rk_rga_job *job,
					       u32 available_core_mask)
{
	for (u32 i = 0; i < job->task_count; i++) {
		if (!(job->task_imports[i].core_mask & available_core_mask))
			return false;
	}

	return true;
}

/* Fail the acquire-blocked jobs that @available_core_mask cannot finish. */
void rk_rga_session_abort_pending_acquire_jobs(
	struct rk_rga_session *session, u32 available_core_mask, int result)
{
	for (;;) {
		struct rk_rga_job *job = NULL;
		struct rk_rga_job *pos;
		unsigned long flags;

		spin_lock_irqsave(&session->job_lock, flags);
		list_for_each_entry(pos, &session->jobs, session_node) {
			if (!rk_rga_job_is_pending_acquire(pos) ||
			    rk_rga_job_can_finish_on(pos, available_core_mask))
				continue;
			rk_rga_job_set_acquire_result(pos, result);
			pos->acquires.waiting = false;
			rk_rga_job_get(pos);
			job = pos;
			break;
		}
		spin_unlock_irqrestore(&session->job_lock, flags);

		if (!job)
			return;

		rk_rga_job_abort_pending_acquire(job, result);
		rk_rga_job_put(job);
	}
}

void
rk_rga_abort_incompatible_pending_acquire_jobs(struct rk_rga_service *rga,
						int result)
{
	struct rk_rga_session *session;
	u32 available_core_mask = rk_rga_available_core_mask(rga);

	mutex_lock(&rga->session_lock);
	list_for_each_entry(session, &rga->sessions, service_node)
		rk_rga_session_abort_pending_acquire_jobs(
			session, available_core_mask, result);
	mutex_unlock(&rga->session_lock);
}

VISIBLE_IF_KUNIT void rk_rga_job_acquire_cb(struct dma_fence *fence,
					    struct dma_fence_cb *cb)
{
	struct rk_rga_fence_waiter *waiter =
		container_of(cb, struct rk_rga_fence_waiter, cb);
	struct rk_rga_acquire_set *set = xchg(&waiter->set, NULL);
	struct rk_rga_job *job;
	int status;

	if (!set)
		return;
	job = READ_ONCE(set->job);
	if (WARN_ON_ONCE(!job))
		return;

	status = dma_fence_get_status_locked(fence);
	if (status < 0)
		rk_rga_job_set_acquire_result(job, status);

	if (atomic_dec_and_test(&set->pending_count))
		rk_rga_job_queue_acquire_work(job);
}

VISIBLE_IF_KUNIT void
rk_rga_job_publish_armed_acquire_callbacks(struct rk_rga_job *job)
{
	/*
	 * The initial count is an arming sentinel: callbacks may run while later
	 * entries are initialized, but none can reach zero before every waiter is
	 * either registered or retired. Publish waiting_acquire only after that
	 * point, so abort paths never remove an uninitialized callback. Dropping
	 * the sentinel then gives exactly one callback, abort, or this path the
	 * zero-crossing right to queue acquire_work.
	 */
	rk_rga_job_set_waiting_acquire(job, true);
	if (atomic_dec_and_test(&job->acquires.pending_count))
		rk_rga_job_queue_acquire_work(job);
}

VISIBLE_IF_KUNIT int rk_rga_job_arm_acquire_callbacks(struct rk_rga_job *job)
{
	struct rk_rga_fence_waiter *waiters;
	int ret;

	waiters = kcalloc(job->acquires.count, sizeof(*waiters),
			 GFP_KERNEL);
	if (!waiters)
		return -ENOMEM;

	job->acquires.waiters = waiters;
	atomic_set(&job->acquires.pending_count, 1);
	atomic_set(&job->acquires.work_queued, 0);
	WRITE_ONCE(job->acquires.result, 0);

	for (u32 i = 0; i < job->acquires.count; i++) {
		struct dma_fence *fence = job->acquires.fences[i];
		int status;

		status = dma_fence_get_status(fence);
		if (status < 0) {
			rk_rga_job_set_acquire_result(job, status);
			continue;
		}
		if (status > 0)
			continue;

		atomic_inc(&job->acquires.pending_count);
		waiters[i].set = &job->acquires;
		ret = dma_fence_add_callback(fence, &waiters[i].cb,
					     rk_rga_job_acquire_cb);
		if (ret == -ENOENT) {
			WRITE_ONCE(waiters[i].set, NULL);
			status = dma_fence_get_status(fence);
			if (status < 0)
				rk_rga_job_set_acquire_result(job, status);
			if (atomic_dec_and_test(&job->acquires.pending_count))
				rk_rga_job_queue_acquire_work(job);
		} else if (ret) {
			WRITE_ONCE(waiters[i].set, NULL);
			rk_rga_job_set_acquire_result(job, ret);
			if (atomic_dec_and_test(&job->acquires.pending_count))
				rk_rga_job_queue_acquire_work(job);
		}
	}

	rk_rga_job_publish_armed_acquire_callbacks(job);

	return 0;
}

int rk_rga_job_prepare_release_fence(struct rk_rga_job *job)
{
	struct dma_fence *fence;

	if (job->sync_mode != RGA_BLIT_ASYNC)
		return 0;

	fence = rk_rga_fence_alloc(job->rga);
	if (IS_ERR(fence))
		return PTR_ERR(fence);

	job->release_fence = fence;

	return 0;
}

void rk_rga_job_acquire_work(struct work_struct *work)
{
	struct rk_rga_acquire_set *set =
		container_of(work, struct rk_rga_acquire_set, work);
	struct rk_rga_job *job = READ_ONCE(set->job);
	struct rk_rga_session *session = READ_ONCE(job->session);
	bool dispatching = false;
	int ret = READ_ONCE(set->result);

	if (!ret && session)
		dispatching =
			rk_rga_session_begin_acquire_dispatch(session, job);
	else
		rk_rga_job_set_waiting_acquire(job, false);
	if (!ret && !dispatching) {
		rk_rga_job_set_waiting_acquire(job, false);
		rk_rga_job_set_acquire_result(job, -EFAULT);
		ret = READ_ONCE(set->result);
	}

	if (ret)
		rk_rga_job_complete(job, ret);
	else
		rk_rga_job_queue(job);
	if (dispatching)
		rk_rga_session_end_job_dispatch(session);

	rk_rga_job_put(job);
}

/* Like rk_rga_job_queue(), a failure completes the job. */
int rk_rga_job_queue_after_acquires(struct rk_rga_job *job)
{
	int ret;

	rk_rga_job_get(job);
	ret = rk_rga_job_arm_acquire_callbacks(job);
	if (ret) {
		rk_rga_job_put(job);
		rk_rga_job_complete(job, ret);
		return ret;
	}
	if (!rk_rga_job_can_finish_on(job, rk_rga_available_core_mask(job->rga)))
		rk_rga_job_abort_pending_acquire(job, -ENODEV);

	return 0;
}
