// SPDX-License-Identifier: GPL-2.0-only
/*
 * A job is one submitted request: its tasks, what they use, and its result.
 *
 * It is counted.  The session's list, the scheduler and every reference to one
 * of its runs hold it, and the last one frees all that it owns, sleeping.
 * session->job_lock protects what a closing session has to see: its list, its
 * closing flag, how many jobs are on their way to a core, and which jobs still
 * wait for a fence.
 *
 * How a task gets a core is in rga_sched.c, what happens there in rga_run.c.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga2_regs.h"

VISIBLE_IF_KUNIT bool rk_rga_job_release_runs(struct rk_rga_job *job)
{
	struct rk_rga_run *run, *tmp;

	list_for_each_entry(run, &job->runs, job_link) {
		if (WARN_ON_ONCE(refcount_read(&run->refs) != 1 || run->hw ||
				 run->mem.maps || run->mem.count ||
				 run->mem.rga2_mmu || run->cmd_vaddr ||
				 run->cmd_hw || run->cmd_dev ||
				 run->mem.on_device || run->power_owned ||
				 (run->state != RK_RGA_RUN_UNINSTALLED &&
				  run->state != RK_RGA_RUN_RETIRED)))
			return false;
	}
	WRITE_ONCE(job->run, NULL);
	list_for_each_entry_safe(run, tmp, &job->runs, job_link) {
		list_del_init(&run->job_link);
		if (WARN_ON_ONCE(!refcount_dec_and_test(&run->refs)))
			return false;
		kfree(run->plan);
		run->plan = NULL;
		if (run != &job->first_run)
			kfree(run);
	}

	return true;
}

VISIBLE_IF_KUNIT void rk_rga_job_free(struct rk_rga_job *job)
{
	if (!job)
		return;

	if (job->release_fence) {
		rk_rga_fence_signal(job->release_fence,
				    RK_RGA_RELEASE_FENCE_ABORT_ERR);
		dma_fence_put(job->release_fence);
	}
	rk_rga_job_cancel_acquire_callbacks(job);
	kfree(job->task_imports);
	rk_rga_put_import_array(job->imports, job->import_count);
	rk_rga_put_fence_array(job->acquires.fences, job->acquires.count);
	kfree(job->acquires.waiters);
	kfree(job->gauss_coeffs);
	kfree(job->tasks);
	if (WARN_ON_ONCE(!rk_rga_job_release_runs(job)))
		return;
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

VISIBLE_IF_KUNIT int rk_rga_session_track_job(struct rk_rga_session *session,
					      struct rk_rga_job *job)
{
	unsigned long flags;
	int ret = 0;

	rk_rga_job_get(job);
	spin_lock_irqsave(&session->job_lock, flags);
	if (session->closing) {
		ret = -ESHUTDOWN;
	} else {
		job->session = session;
		job->rga = session->rga;
		list_add_tail(&job->session_node, &session->jobs);
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	if (ret)
		rk_rga_job_put(job);

	return ret;
}

bool rk_rga_session_begin_job_dispatch(struct rk_rga_session *session)
{
	unsigned long flags;
	bool dispatch = false;

	spin_lock_irqsave(&session->job_lock, flags);
	if (!session->closing) {
		session->dispatching_jobs++;
		dispatch = true;
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	return dispatch;
}

void rk_rga_session_end_job_dispatch(struct rk_rga_session *session)
{
	unsigned long flags;

	spin_lock_irqsave(&session->job_lock, flags);
	WARN_ON_ONCE(!session->dispatching_jobs);
	if (session->dispatching_jobs)
		session->dispatching_jobs--;
	/*
	 * Wake under job_lock.  rk_rga_release() frees the session as soon as
	 * rk_rga_session_dispatches_idle() observes the drop, and wait_event()
	 * evaluates that predicate before it ever touches job_wait, so a wake
	 * issued after the unlock can land on freed memory.
	 */
	wake_up_all(&session->job_wait);
	spin_unlock_irqrestore(&session->job_lock, flags);
}

void rk_rga_session_mark_closing(struct rk_rga_session *session)
{
	unsigned long flags;

	spin_lock_irqsave(&session->job_lock, flags);
	session->closing = true;
	spin_unlock_irqrestore(&session->job_lock, flags);
}

bool rk_rga_session_dispatches_idle(struct rk_rga_session *session)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&session->job_lock, flags);
	idle = !session->dispatching_jobs;
	spin_unlock_irqrestore(&session->job_lock, flags);

	return idle;
}

static void rk_rga_job_unlink_session(struct rk_rga_job *job)
{
	struct rk_rga_session *session = job->session;
	unsigned long flags;
	bool linked = false;

	if (!session)
		return;

	spin_lock_irqsave(&session->job_lock, flags);
	if (job->session == session) {
		list_del_init(&job->session_node);
		job->session = NULL;
		linked = true;
		/*
		 * Wake under job_lock.  rk_rga_release() frees the session as
		 * soon as rk_rga_session_jobs_empty() observes the empty list,
		 * and wait_event() evaluates that predicate before it ever
		 * touches job_wait, so a wake issued after the unlock can land
		 * on freed memory.  rk_rga_job_put() must stay outside the
		 * lock because rk_rga_job_free() can sleep.
		 */
		wake_up_all(&session->job_wait);
	}
	spin_unlock_irqrestore(&session->job_lock, flags);

	if (linked)
		rk_rga_job_put(job);
}

VISIBLE_IF_KUNIT void rk_rga_job_init(struct rk_rga_job *job)
{
	INIT_LIST_HEAD(&job->node);
	INIT_LIST_HEAD(&job->session_node);
	rk_rga_job_init_first_run(job);
	INIT_WORK(&job->acquires.work, rk_rga_job_acquire_work);
	job->acquires.job = job;
	refcount_set(&job->refs, 1);
	init_waitqueue_head(&job->wait);
	atomic_set(&job->acquires.pending_count, 0);
	atomic_set(&job->acquires.work_queued, 0);
}

static u8 rk_rga_job_priority_from_tasks(const struct rga_req *tasks,
					 u32 task_count)
{
	u8 priority = 0;

	for (u32 i = 0; i < task_count; i++)
		priority = max_t(u8, priority,
				 min_t(u8, tasks[i].priority,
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
	struct rga_req *tasks = job->tasks;
	struct rk_rga_acquire_fd *fds;
	u32 fd_count = 0;
	int ret = -ENOMEM;

	job->imports = kcalloc(job->task_count, 9 * sizeof(*job->imports),
			       GFP_KERNEL);
	job->task_imports = kcalloc(job->task_count,
				    sizeof(*job->task_imports), GFP_KERNEL);
	job->acquires.fences = kcalloc(job->task_count + 1,
				       sizeof(*job->acquires.fences),
				       GFP_KERNEL);
	fds = kcalloc(job->task_count + 1, sizeof(*fds), GFP_KERNEL);
	if (!job->imports || !job->task_imports || !job->acquires.fences || !fds)
		goto out_close_fds;

	/*
	 * Take every acquire fd before anything can refuse the request: a
	 * kernel-owned fd is closed on preparation failure too, which needs
	 * it recorded first.
	 */
	ret = rk_rga_job_get_fence_fd(job, acquire_fence_fd,
				      !tasks[0].feature.user_close_fence,
				      fds, &fd_count);
	for (u32 i = 0; !ret && i < job->task_count; i++)
		ret = rk_rga_job_get_fence_fd(job, tasks[i].in_fence_fd,
					      !tasks[i].feature.user_close_fence,
					      fds, &fd_count);

	/* Check every direct image before importing any of them. */
	for (u32 i = 0; !ret && i < job->task_count; i++)
		if (!(tasks[i].handle_flag & 1))
			ret = rk_rga_preflight_direct_task(&tasks[i]);

	for (u32 i = 0; !ret && i < job->task_count; i++) {
		ret = rk_rga_resolve_task_locked(session, &tasks[i],
						 job->imports,
						 &job->import_count,
						 &job->task_imports[i]);
		if (!ret)
			ret = rk_rga_validate_task_import_aliases(
				&tasks[i], &job->task_imports[i]);
	}

out_close_fds:
	rk_rga_close_kernel_acquire_fds(fds, fd_count);
	kfree(fds);

	return ret;
}

static int rk_rga_copy_gauss_coeffs(struct rga_req *tasks, u32 task_count,
				    u32 **coeffs_out)
{
	u32 *coeffs = NULL;
	int ret = 0;

	for (u32 i = 0; i < task_count; i++) {
		struct rga_req *task = &tasks[i];
		u32 user_coeffs[3];

		if (!task->gauss_config.size)
			continue;

		if (task->gauss_config.size != 3 || !task->gauss_config.coe_ptr) {
			ret = -EINVAL;
			goto err_free;
		}

		if (!coeffs) {
			coeffs = kcalloc(task_count, sizeof(*coeffs), GFP_KERNEL);
			if (!coeffs) {
				ret = -ENOMEM;
				goto err_free;
			}
		}

		if (copy_from_user(user_coeffs,
				   u64_to_user_ptr(task->gauss_config.coe_ptr),
				   sizeof(user_coeffs))) {
			ret = -EFAULT;
			goto err_free;
		}

		coeffs[i] = FIELD_PREP(RK_RGA2_GAUSS_COE0, user_coeffs[0]) |
			    FIELD_PREP(RK_RGA2_GAUSS_COE1, user_coeffs[1]) |
			    FIELD_PREP(RK_RGA2_GAUSS_COE2, user_coeffs[2]);
	}

	*coeffs_out = coeffs;

	return 0;

err_free:
	kfree(coeffs);

	return ret;
}

/*
 * Build a job from @tasks, which it takes over on every path.  @request names
 * the id the tasks came with, or 0 for a legacy blit, which has none.
 *
 * A request is only an id: every submit brings its own tasks.  @consume frees
 * the id under the same hold of session->lock that found it.  Freed later, by
 * number, it could already belong to a request another thread just created.
 */
struct rk_rga_job *
rk_rga_job_create(struct rk_rga_session *session,
		  const struct rga_user_request *request, struct rga_req *tasks,
		  bool consume)
{
	struct rk_rga_job *job;
	int ret;

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		kfree(tasks);
		return ERR_PTR(-ENOMEM);
	}
	rk_rga_job_init(job);
	job->rga = session->rga;
	job->tasks = tasks;
	job->task_count = request->task_num;
	job->sync_mode = request->sync_mode;
	job->priority = rk_rga_job_priority_from_tasks(tasks, job->task_count);

	ret = rk_rga_copy_gauss_coeffs(tasks, job->task_count,
				       &job->gauss_coeffs);
	if (ret)
		goto err_free_job;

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
	struct rk_rga_service *rga = job->rga;
	struct rk_rga_run *run = rk_rga_job_run(job);
	struct rk_rga_hw *hw = rk_rga_job_hw(job);

	rk_rga_job_record_hw_stats(job);
	WRITE_ONCE(job->result, result);
	/* Publish the result before waking synchronous waiters. */
	smp_store_release(&job->done, true);
	if (run)
		run->hw = NULL;
	rk_rga_fence_signal(job->release_fence, result);
	wake_up_all(&job->wait);
	if (rga)
		atomic_inc(&rga->stats.completed_job_count);
	if (hw)
		rk_rga_hw_put(hw);
	rk_rga_job_unlink_session(job);
}

void rk_rga_job_complete_queued(struct rk_rga_job *job, int result)
{
	rk_rga_job_complete(job, result);
	rk_rga_job_put(job);
}

int rk_rga_job_replace_run(struct rk_rga_job *job)
{
	struct rk_rga_run *old = READ_ONCE(job->run);
	struct rk_rga_run *successor;

	if (!old || old->state != RK_RGA_RUN_RETIRED)
		return -EUCLEAN;
	successor = rk_rga_run_alloc(job);
	if (!successor)
		return -ENOMEM;
	/*
	 * A timeout, fault event or threaded IRQ can still hold the retired
	 * run, so it stays on the job's list until the job is released.
	 */
	WRITE_ONCE(job->run, successor);

	return 0;
}

int rk_rga_job_advance_task(struct rk_rga_job *job, int result)
{
	int ret;

	if (result)
		return 0;
	if (job->current_task + 1 >= job->task_count)
		return 0;

	ret = rk_rga_job_replace_run(job);
	if (ret)
		return ret;
	job->current_task++;

	return 1;
}

void rk_rga_job_release_hw(struct rk_rga_job *job)
{
	struct rk_rga_run *run = READ_ONCE(job->run);
	struct rk_rga_hw *hw = rk_rga_job_hw(job);

	if (!hw)
		return;

	run->hw = NULL;
	rk_rga_hw_put(hw);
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

/* An async job's fence fd goes to @release_fd, a field of the caller's request. */
int rk_rga_job_submit(struct rk_rga_session *session,
		      struct rk_rga_job *job, __s32 __user *release_fd)
{
	struct sync_file *sync_file = NULL;
	bool acquire_pending = false;
	int fd = -1;
	int ret;

	atomic_inc(&job->rga->stats.prepared_job_count);
	ret = rk_rga_job_prepare_release_fence(job);
	if (ret)
		return ret;

	ret = rk_rga_session_track_job(session, job);
	if (ret)
		return ret;

	ret = rk_rga_job_acquire_status(job, &acquire_pending);
	if (!ret) {
		ret = rk_rga_job_validate_tasks(job);
		if (ret == -EOPNOTSUPP)
			atomic_inc(&job->rga->stats.unsupported_count);
		/* A blocked job is refused below, by way of its fence. */
		if (acquire_pending)
			ret = 0;
	}
	if (ret) {
		rk_rga_job_complete(job, ret);
		return ret;
	}

	if (job->release_fence) {
		fd = rk_rga_fence_create_fd(job->release_fence, &sync_file);
		if (fd < 0) {
			rk_rga_job_complete(job, fd);
			return fd;
		}
	}

	if (acquire_pending)
		ret = rk_rga_job_queue_after_acquires(job);
	else
		ret = rk_rga_sched_queue(job);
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
}

bool rk_rga_session_jobs_empty(struct rk_rga_session *session)
{
	unsigned long flags;
	bool empty;

	spin_lock_irqsave(&session->job_lock, flags);
	empty = list_empty(&session->jobs);
	spin_unlock_irqrestore(&session->job_lock, flags);

	return empty;
}

/*
 * A core is gone.  Fail the jobs that wait for a fence and that the cores
 * which are left could not finish; the caller deals with what was queued.
 */
void rk_rga_jobs_abort_stranded(struct rk_rga_service *rga, int result)
{
	struct rk_rga_session *session;
	u32 available_core_mask = rk_rga_available_core_mask(rga);

	mutex_lock(&rga->session_lock);
	list_for_each_entry(session, &rga->sessions, service_node)
		rk_rga_session_abort_pending_acquire_jobs(session,
							  available_core_mask,
							  result);
	mutex_unlock(&rga->session_lock);
}
