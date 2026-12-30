// SPDX-License-Identifier: GPL-2.0-only
/*
 * Fences: the one a job signals when it is done, and those it waits for.
 *
 * A job waits for one acquire fence at a time, with one callback that moves along
 * the list.  A fence can signal in any context, so the callback only schedules a
 * work item.  That goes on to the next fence, or hands the job back.
 *
 * session->job_lock is held around the callback being added and removed, and so
 * around the lock of a fence.  The callback runs under that lock and takes none.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

/* Our own, because unloading the module has to wait for what is on it. */
static struct workqueue_struct *rk_rga_acquire_wq;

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

struct dma_fence *rk_rga_fence_create(struct rk_rga_service *rga)
{
	struct dma_fence *fence;

	fence = kzalloc(sizeof(*fence), GFP_KERNEL);
	if (!fence)
		return NULL;

	/*
	 * Jobs can complete on any core in any order, so a shared timeline
	 * would signal out of order and let a sync_file merge collapse
	 * distinct jobs into the highest seqno.  Give every fence its own
	 * context so no cross-job ordering is ever claimed.
	 */
	__module_get(THIS_MODULE);
	dma_fence_init(fence, &rk_rga_fence_ops, &rga->fence_lock,
		       dma_fence_context_alloc(1), 1);
	atomic_inc(&rga->stats.release_fence_count);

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

	job->acquire.fences[job->acquire.count++] = fence;
	fds[(*fd_count)++] = (struct rk_rga_acquire_fd) { fd, kernel_close };

	return 0;
}

/* As dma_fence_get_status(), of them all: 0 as long as one can still fail. */
int rk_rga_acquire_status(const struct rk_rga_acquire *aq)
{
	int all = 1;

	for (u32 i = 0; i < aq->count; i++) {
		int status = dma_fence_get_status(aq->fences[i]);

		if (status < 0)
			return status;
		if (!status)
			all = 0;
	}

	return all;
}

static void rk_rga_acquire_cb(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	struct rk_rga_acquire *aq = container_of(cb, struct rk_rga_acquire, cb);

	queue_work(rk_rga_acquire_wq, &aq->work);
}

/* Go on to the next fence that has not signalled.  False: there is none. */
static bool rk_rga_acquire_arm_locked(struct rk_rga_acquire *aq)
{
	for (; aq->next < aq->count; aq->next++) {
		struct dma_fence *fence = aq->fences[aq->next];
		int status;

		if (!dma_fence_add_callback(fence, &aq->cb, rk_rga_acquire_cb))
			return true;

		/* Even a job that will fail waits for the others, too. */
		status = dma_fence_get_status(fence);
		if (status < 0 && !aq->error)
			aq->error = status;
	}

	return false;
}

void rk_rga_acquire_work(struct work_struct *work)
{
	struct rk_rga_job *job =
		container_of(work, struct rk_rga_job, acquire.work);
	struct rk_rga_acquire *aq = &job->acquire;

	scoped_guard(spinlock_irqsave, &job->session->job_lock) {
		if (aq->waiting)
			aq->waiting = rk_rga_acquire_arm_locked(aq);
		/* The next work can end @job as soon as we drop the lock. */
		if (aq->waiting)
			return;
	}

	rk_rga_job_acquired(job, aq->error);
}

/* Every remaining task needs a core once its predecessor is done. */
VISIBLE_IF_KUNIT bool rk_rga_job_can_finish_on(const struct rk_rga_job *job,
					       u32 available_core_mask)
{
	for (u32 i = 0; i < job->task_count; i++) {
		if (!(job->tasks[i].core_mask & available_core_mask))
			return false;
	}

	return true;
}

/* @job shall not wait any longer if the cores in @core_mask cannot finish it. */
static void rk_rga_job_cancel_wait_locked(struct rk_rga_job *job, u32 core_mask,
					  int result)
{
	struct rk_rga_acquire *aq = &job->acquire;

	lockdep_assert_held(&job->session->job_lock);

	if (!aq->waiting || rk_rga_job_can_finish_on(job, core_mask))
		return;

	aq->waiting = false;
	if (!aq->error)
		aq->error = result;
	/* If the callback is not there any more, it has scheduled the work. */
	if (dma_fence_remove_callback(aq->fences[aq->next], &aq->cb))
		queue_work(rk_rga_acquire_wq, &aq->work);
}

void rk_rga_session_cancel_waits(struct rk_rga_session *session, u32 core_mask,
				 int result)
{
	struct rk_rga_job *job;

	guard(spinlock_irqsave)(&session->job_lock);
	list_for_each_entry(job, &session->jobs, session_node)
		rk_rga_job_cancel_wait_locked(job, core_mask, result);
}

/*
 * Wait for the fences of @job, and pass it on to rk_rga_job_acquired().  This
 * takes one of the caller's references.  The other one keeps @job alive here: it
 * can be complete before this returns.
 */
void rk_rga_acquire_start(struct rk_rga_job *job)
{
	spinlock_t *job_lock = &job->session->job_lock;
	struct rk_rga_acquire *aq = &job->acquire;
	u32 core_mask;

	scoped_guard(spinlock_irqsave, job_lock) {
		aq->waiting = rk_rga_acquire_arm_locked(aq);
		if (!aq->waiting)
			queue_work(rk_rga_acquire_wq, &aq->work);
	}

	/*
	 * A core that goes away cancels the waits that it finds.  This one may
	 * have come too late for that, so see which cores are left.
	 */
	core_mask = rk_rga_available_core_mask(job->rga);
	scoped_guard(spinlock_irqsave, job_lock)
		rk_rga_job_cancel_wait_locked(job, core_mask, -ENODEV);
}

int rk_rga_fence_init(void)
{
	rk_rga_acquire_wq = alloc_workqueue("rk_rga_acquire",
					    WQ_HIGHPRI | WQ_PERCPU, 0);

	return rk_rga_acquire_wq ? 0 : -ENOMEM;
}

void rk_rga_fence_exit(void)
{
	destroy_workqueue(rk_rga_acquire_wq);
}
