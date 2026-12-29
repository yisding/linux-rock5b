// SPDX-License-Identifier: GPL-2.0-only
/*
 * A job is one submitted request: its tasks, what they use, and its result.
 *
 * It has two references: one of who created it, and from tracking to completion
 * one of who has to complete it.  That one goes along from the wait for fences
 * to a queue, into the slot of a core and to the next task's queue.  The last
 * reference frees all that the job owns, sleeping.
 * session->job_lock protects what a closing session has to see: its list, its
 * closing flag, and which jobs still wait for a fence.
 *
 * How a task gets a core is in rga_sched.c, what happens there in rga_run.c.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga2_regs.h"

static void rk_rga_job_free(struct rk_rga_job *job)
{
	dma_fence_put(job->release_fence);
	kfree(job->tasks);
	rk_rga_put_import_array(job->imports, job->import_count);
	rk_rga_put_fence_array(job->acquire.fences, job->acquire.count);
	kfree(job->reqs);
	kfree(job);
}

void rk_rga_job_get(struct rk_rga_job *job)
{
	refcount_inc(&job->refs);
}

void rk_rga_job_put(struct rk_rga_job *job)
{
	if (!job)
		return;
	if (refcount_dec_and_test(&job->refs))
		rk_rga_job_free(job);
}

/*
 * Put @job on the list of its session.  From here on it has to be completed, and
 * its new reference is for that.
 */
VISIBLE_IF_KUNIT int rk_rga_session_track_job(struct rk_rga_session *session,
					      struct rk_rga_job *job)
{
	guard(spinlock_irqsave)(&session->job_lock);
	if (session->closing)
		return -ESHUTDOWN;

	job->session = session;
	job->rga = session->rga;
	list_add_tail(&job->session_node, &session->jobs);
	rk_rga_job_get(job);

	return 0;
}

VISIBLE_IF_KUNIT void rk_rga_job_init(struct rk_rga_job *job)
{
	INIT_LIST_HEAD(&job->node);
	INIT_LIST_HEAD(&job->session_node);
	INIT_WORK(&job->acquire.work, rk_rga_acquire_work);
	refcount_set(&job->refs, 1);
	init_waitqueue_head(&job->wait);
}

static u8 rk_rga_job_priority_from_reqs(const struct rga_req *reqs, u32 count)
{
	u8 priority = 0;

	for (u32 i = 0; i < count; i++)
		priority = max_t(u8, priority,
				 min_t(u8, reqs[i].priority,
				       RK_RGA_SCHED_PRIORITY_MAX));

	return priority;
}

/*
 * Take every fence and buffer the tasks name.  The job owns each one as soon
 * as it is taken, so a failure needs no unwinding here.  Acquire fds given to
 * the kernel are closed whether or not preparation succeeds.
 */
static int rk_rga_job_prepare_locked(struct rk_rga_session *session,
				     struct rk_rga_job *job,
				     int acquire_fence_fd)
{
	struct rga_req *reqs = job->reqs;
	struct rk_rga_acquire_fd *fds;
	u32 fd_count = 0;
	int ret = -ENOMEM;

	job->imports = kcalloc(job->task_count * RK_RGA_IMAGES * RK_RGA_PLANES,
			       sizeof(*job->imports), GFP_KERNEL);
	job->acquire.fences = kcalloc(job->task_count + 1,
				      sizeof(*job->acquire.fences), GFP_KERNEL);
	fds = kcalloc(job->task_count + 1, sizeof(*fds), GFP_KERNEL);
	if (!job->imports || !job->acquire.fences || !fds)
		goto out_close_fds;

	/*
	 * Take every acquire fd before anything can refuse the request: a
	 * kernel-owned fd is closed on preparation failure too, which needs
	 * it recorded first.
	 */
	ret = rk_rga_job_get_fence_fd(job, acquire_fence_fd,
				      !reqs[0].feature.user_close_fence,
				      fds, &fd_count);
	for (u32 i = 0; !ret && i < job->task_count; i++)
		ret = rk_rga_job_get_fence_fd(job, reqs[i].in_fence_fd,
					      !reqs[i].feature.user_close_fence,
					      fds, &fd_count);

	/* Check every direct image before importing any of them. */
	for (u32 i = 0; !ret && i < job->task_count; i++)
		if (!(reqs[i].handle_flag & 1))
			ret = rk_rga_preflight_direct_task(&reqs[i]);

	for (u32 i = 0; !ret && i < job->task_count; i++) {
		ret = rk_rga_resolve_task_locked(session, &job->tasks[i],
						 job->imports,
						 &job->import_count);
		if (!ret)
			ret = rk_rga_validate_task_import_aliases(&job->tasks[i]);
		/* Last: both read what userspace wrote. */
		if (!ret)
			rk_rga_task_use_import_identities(&reqs[i],
							  &job->tasks[i]);
	}

out_close_fds:
	rk_rga_close_kernel_acquire_fds(fds, fd_count);
	kfree(fds);

	return ret;
}

/* The weights of a blur are not in the request; it points to them. */
static int rk_rga_task_copy_gauss(struct rk_rga_task *task)
{
	const struct rga_req *req = task->req;
	u32 weights[3];

	if (!req->gauss_config.size)
		return 0;
	if (req->gauss_config.size != ARRAY_SIZE(weights) ||
	    !req->gauss_config.coe_ptr)
		return -EINVAL;
	if (copy_from_user(weights, u64_to_user_ptr(req->gauss_config.coe_ptr),
			   sizeof(weights)))
		return -EFAULT;

	task->gauss = FIELD_PREP(RK_RGA2_GAUSS_COE0, weights[0]) |
		      FIELD_PREP(RK_RGA2_GAUSS_COE1, weights[1]) |
		      FIELD_PREP(RK_RGA2_GAUSS_COE2, weights[2]);

	return 0;
}

/*
 * Build a job from @reqs, which it takes over on every path.  @request names
 * the id the tasks came with, or 0 for a legacy blit, which has none.
 *
 * A request is only an id: every submit brings its own tasks.  @consume frees
 * the id under the same hold of session->lock that found it.  Freed later, by
 * number, it could already belong to a request another thread just created.
 */
struct rk_rga_job *
rk_rga_job_create(struct rk_rga_session *session,
		  const struct rga_user_request *request, struct rga_req *reqs,
		  bool consume)
{
	struct rk_rga_job *job;
	int ret = -ENOMEM;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		kfree(reqs);
		return ERR_PTR(-ENOMEM);
	}
	rk_rga_job_init(job);
	job->reqs = reqs;
	job->task_count = request->task_num;
	job->sync_mode = request->sync_mode;
	job->priority = rk_rga_job_priority_from_reqs(reqs, job->task_count);

	job->tasks = kcalloc(job->task_count, sizeof(*job->tasks), GFP_KERNEL);
	if (!job->tasks)
		goto err_free_job;
	for (u32 i = 0; i < job->task_count; i++) {
		job->tasks[i].req = &reqs[i];
		ret = rk_rga_task_copy_gauss(&job->tasks[i]);
		if (ret)
			goto err_free_job;
	}

	mutex_lock(&session->lock);
	if (request->id && !idr_find(&session->requests, request->id))
		ret = -EINVAL;
	else
		ret = rk_rga_job_prepare_locked(session, job,
						(__s32)request->acquire_fence_fd);
	if (!ret && consume)
		idr_remove(&session->requests, request->id);
	mutex_unlock(&session->lock);
	if (ret)
		goto err_free_job;

	return job;

err_free_job:
	rk_rga_job_free(job);
	return ERR_PTR(ret);
}

void rk_rga_job_complete(struct rk_rga_job *job, int result)
{
	struct rk_rga_session *session = job->session;
	struct rk_rga_stats *stats = &job->rga->stats;

	atomic64_add(job->total_hw_elapsed_ns, &stats->hw_total_ns);
	rk_rga_atomic64_max(&stats->hw_max_ns, job->total_hw_elapsed_ns);
	atomic_inc(&stats->completed_job_count);

	WRITE_ONCE(job->result, result);
	/* Publish the result before waking synchronous waiters. */
	smp_store_release(&job->done, true);
	rk_rga_fence_signal(job->release_fence, result);
	wake_up_all(&job->wait);

	rk_rga_hw_put(job->run.hw);
	job->run.hw = NULL;

	scoped_guard(spinlock_irqsave, &session->job_lock) {
		list_del_init(&job->session_node);
		/*
		 * Wake under job_lock.  Close frees the session as soon as it
		 * finds the list empty, which it can without having slept, so
		 * a wake after the unlock could land on freed memory.
		 */
		wake_up_all(&session->job_wait);
	}
	rk_rga_job_put(job);
}

/* The acquire fences of @job are through.  Takes the reference of the wait. */
void rk_rga_job_acquired(struct rk_rga_job *job, int error)
{
	if (error)
		rk_rga_job_complete(job, error);
	else
		rk_rga_sched_queue(job);
}

static int rk_rga_job_wait(struct rk_rga_job *job)
{
	int ret;

	/*
	 * An acquire fence may never signal, and a core whose reset failed
	 * keeps its job, so this wait may never end: let a fatal signal break
	 * it.  The session still owns the job and retires it on close, exactly
	 * as it does an asynchronous one.  Any other signal has to wait: the
	 * request is consumed, so the call could not be restarted.  Stay
	 * freezable, or a fence that is late would keep the system from
	 * suspending.
	 *
	 * The acquire pairs with completion's release store before reading the
	 * result.
	 */
	ret = wait_event_state(job->wait, smp_load_acquire(&job->done),
			       (TASK_KILLABLE | TASK_FREEZABLE));
	if (ret)
		return ret;

	return READ_ONCE(job->result);
}

int rk_rga_job_submit(struct rk_rga_session *session,
		      struct rk_rga_job *job, __s32 __user *release_fd)
{
	struct sync_file *sync_file = NULL;
	int acquired;
	int fd = -1;
	int ret;

	ret = rk_rga_session_track_job(session, job);
	if (ret)
		return ret;
	atomic_inc(&job->rga->stats.prepared_job_count);

	if (job->sync_mode == RGA_BLIT_ASYNC) {
		job->release_fence = rk_rga_fence_create(job->rga);
		if (!job->release_fence) {
			ret = -ENOMEM;
			goto err_complete;
		}
	}

	acquired = rk_rga_acquire_status(&job->acquire);
	if (acquired < 0) {
		ret = acquired;
		goto err_complete;
	}
	ret = rk_rga_job_validate_tasks(job);
	if (ret == -EOPNOTSUPP)
		atomic_inc(&job->rga->stats.unsupported_count);
	/* A job that has to wait is refused below, by way of its fence. */
	if (ret && acquired)
		goto err_complete;

	if (job->release_fence) {
		fd = rk_rga_fence_create_fd(job->release_fence, &sync_file);
		if (fd < 0) {
			ret = fd;
			goto err_complete;
		}
	}

	ret = 0;
	if (acquired)
		ret = rk_rga_sched_queue(job);
	else
		rk_rga_acquire_start(job);
	if (!sync_file)
		return ret ?: rk_rga_job_wait(job);

	/* The job is already queued: a failed write only withholds its fence. */
	if (!ret && put_user(fd, release_fd))
		ret = -EFAULT;
	if (ret)
		rk_rga_fence_abort_fd(fd, sync_file);
	else
		rk_rga_fence_install_fd(fd, sync_file);

	return ret;

err_complete:
	rk_rga_job_complete(job, ret);

	return ret;
}

static bool rk_rga_session_jobs_empty(struct rk_rga_session *session)
{
	guard(spinlock_irqsave)(&session->job_lock);

	return list_empty(&session->jobs);
}

/*
 * @session goes away: let no more jobs in, and end those that are there.  The
 * flag comes first.  A job that is on its way to a core sees it when it gets
 * there, and that is what the last line waits for.
 */
void rk_rga_session_end_jobs(struct rk_rga_session *session)
{
	scoped_guard(spinlock_irqsave, &session->job_lock)
		WRITE_ONCE(session->closing, true);

	rk_rga_session_cancel_waits(session, 0, -EFAULT);
	rk_rga_sched_stop_session(session, -EFAULT);
	wait_event(session->job_wait, rk_rga_session_jobs_empty(session));
}

void rk_rga_jobs_abort_stranded(struct rk_rga_service *rga, int result)
{
	struct rk_rga_session *session;
	u32 core_mask = rk_rga_available_core_mask(rga);

	mutex_lock(&rga->session_lock);
	list_for_each_entry(session, &rga->sessions, service_node)
		rk_rga_session_cancel_waits(session, core_mask, result);
	mutex_unlock(&rga->session_lock);
}
