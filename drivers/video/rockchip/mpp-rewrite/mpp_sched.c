// SPDX-License-Identifier: GPL-2.0-only
/*
 * The queue: admission, order, and handing the next job to an idle core.
 *
 * Locking: sched_lock protects the queue.
 * Does not: know which registers start a core.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_session.h"
#include "mpp_topology.h"

int rk_mpp_job_select_hw(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_service *srv = session->srv;
	struct rk_mpp_hw *selected = NULL;
	struct device *map_dev = NULL;
	int ret = 0;

	scoped_guard(mutex, &session->lock) {
		if (job->state != RK_MPP_JOB_STAGED)
			return -EINVAL;
		if (rk_mpp_job_hw(job))
			return 0;
	}

	if (job->flags & MPP_FLAGS_REG_FD_NO_TRANS) {
		mutex_lock(&session->explicit_map_lock);
		map_dev = rk_mpp_session_get_explicit_map_dev(session);
		if (map_dev)
			selected = rk_mpp_hw_get_first(srv, session->client_type,
						       map_dev);
		put_device(map_dev);
		mutex_unlock(&session->explicit_map_lock);
	} else {
		selected = rk_mpp_hw_get_idlest(srv, session->client_type);
	}
	if (!selected)
		return -ENODEV;

	scoped_guard(mutex, &session->lock) {
		if (job->state != RK_MPP_JOB_STAGED)
			ret = -ECANCELED;
		else if (!rk_mpp_job_hw(job))
			WRITE_ONCE(job->hw, no_free_ptr(selected));
	}
	rk_mpp_hw_put(selected);

	return ret;
}

/* Caller serializes hardware availability with srv->hw_lock. */
VISIBLE_IF_KUNIT int rk_mpp_job_queue_current_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	struct rk_mpp_session *session = job->session;
	int ret = 0;

	mutex_lock(&session->lock);
	if (!job->session_initialized) {
		ret = -EINVAL;
		goto unlock_session;
	}
	if (job->session_seq != session->state_seq) {
		ret = -ECANCELED;
		goto unlock_session;
	}

	job->id = ++session->next_job_id;
	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	rk_mpp_job_get(job);
	list_add_tail(&job->session_link, &session->active_jobs);
	session->active_job_count++;

	rk_mpp_job_get(job);
	job->queued_ns = ktime_get_mono_fast_ns();
	mutex_lock(&srv->sched_lock);
	list_add_tail(&job->sched_link, &srv->queued_jobs);
	atomic_inc(&rk_mpp_job_hw(job)->admit.queued);
	atomic_inc(&srv->counters.queued_job_count);
	rk_mpp_count_scheduled_core(job);
	mutex_unlock(&srv->sched_lock);

unlock_session:
	mutex_unlock(&session->lock);

	if (!ret)
		atomic_inc(&srv->counters.submitted_job_count);
	return ret;
}

int rk_mpp_job_submit(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	const struct rk_mpp_backend_ops *ops;
	int ret = 0;

	if (!rk_mpp_job_hw(job))
		return -ENODEV;

	ops = rk_mpp_job_hw(job)->ops;
	if (!ops->start)
		return -EOPNOTSUPP;
	if (ops->prepare)
		ops->prepare(job);
	ret = rk_mpp_job_alloc_result(job);
	if (ret)
		return ret;
	if (ops->validate) {
		ret = ops->validate(job);
		if (ret)
			return ret;
	}

	/*
	 * Serialize admission with core/CCU removal.  Once this check passes,
	 * removal cannot mark either endpoint offline until the queued job is
	 * visible to its abort sweep.
	 */
	mutex_lock(&srv->hw_lock);
	if (!rk_mpp_job_hw_available_locked(srv, job)) {
		ret = -ENODEV;
		goto unlock_hw;
	}

	ret = rk_mpp_job_queue_current_locked(job);
	mutex_unlock(&srv->hw_lock);
	if (ret)
		return ret;
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_QUEUED, 0, 0,
				atomic_read(&srv->counters.queued_job_count));

	schedule_work(&srv->sched_work);

	return 0;
unlock_hw:
	mutex_unlock(&srv->hw_lock);
	return ret;
}

static void rk_mpp_job_unqueue_locked(struct rk_mpp_job *job)
{
	list_del_init(&job->sched_link);
	atomic_dec(&rk_mpp_job_hw(job)->admit.queued);
	atomic_dec(&job->session->srv->counters.queued_job_count);
}

bool rk_mpp_job_dequeue(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	bool removed = false;

	mutex_lock(&srv->sched_lock);
	if (!list_empty(&job->sched_link)) {
		rk_mpp_job_unqueue_locked(job);
		removed = true;
	}
	mutex_unlock(&srv->sched_lock);

	if (removed)
		rk_mpp_job_put(job);

	return removed;
}

static void rk_mpp_hw_abort_queued_matching(struct rk_mpp_hw *target,
					    bool ccu_dependents, int result,
					    enum rk_mpp_end_reason reason)
{
	struct rk_mpp_service *srv = target->srv;
	struct rk_mpp_job *job, *tmp;
	LIST_HEAD(aborted);

	mutex_lock(&srv->sched_lock);
	list_for_each_entry_safe(job, tmp, &srv->queued_jobs, sched_link) {
		if (ccu_dependents ?
		    rk_mpp_job_hw(job)->ccu_node != target->dev->of_node :
		    rk_mpp_job_hw(job) != target)
			continue;

		WRITE_ONCE(job->canceled, true);
		rk_mpp_job_unqueue_locked(job);
		list_add_tail(&job->abort_link, &aborted);
	}
	mutex_unlock(&srv->sched_lock);

	/*
	 * rk_mpp_job_unqueue_locked() left sched_link empty, so a racing
	 * rk_mpp_job_dequeue() correctly reports the job as no longer queued:
	 * it decrements no counter and drops no reference, leaving the queue
	 * reference owned by this sweep alone.
	 */
	list_for_each_entry_safe(job, tmp, &aborted, abort_link) {
		list_del_init(&job->abort_link);
		mutex_lock(&job->session->lock);
		WARN_ON_ONCE(!rk_mpp_job_note_end_locked(job, reason, result));
		mutex_unlock(&job->session->lock);
		rk_mpp_job_complete(job, reason, result);
		rk_mpp_job_put(job);
	}
}

void rk_mpp_hw_abort_queued(struct rk_mpp_hw *hw, int result,
			    enum rk_mpp_end_reason reason)
{
	rk_mpp_hw_abort_queued_matching(hw, false, result, reason);
}

void rk_mpp_hw_abort_ccu_queued(struct rk_mpp_hw *ccu, int result,
				enum rk_mpp_end_reason reason)
{
	rk_mpp_hw_abort_queued_matching(ccu, true, result, reason);
}

VISIBLE_IF_KUNIT struct rk_mpp_job *
rk_mpp_scheduler_take_job(struct rk_mpp_service *srv)
{
	struct rk_mpp_job *job;
	u64 scan_stamp;

	mutex_lock(&srv->sched_lock);
	scan_stamp = ++srv->sched_scan_stamp;
	list_for_each_entry(job, &srv->queued_jobs, sched_link) {
		struct rk_mpp_session *session = job->session;
		struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
		bool failed = READ_ONCE(hw->admit.failed);

		/*
		 * Never start a job while an earlier job of the same session
		 * is still queued.  Two decoder cores may run consecutive
		 * frames of one session at once, and the hardware holds the
		 * later frame back wherever it needs rows the earlier one has
		 * not produced.  It can only do so once the earlier frame has
		 * started.  The queue is FIFO per session, so passing over one
		 * job holds back every job behind it.
		 *
		 * On a core that has failed nothing starts.  Its jobs are handed
		 * out all the same, and at once, to be told so.
		 */
		if (!failed && session->sched_defer_stamp == scan_stamp)
			continue;

		if (!READ_ONCE(job->canceled) &&
		    (failed || (rk_mpp_hw_usable(hw) && rk_mpp_hw_is_idle(hw)))) {
			rk_mpp_job_unqueue_locked(job);
			mutex_unlock(&srv->sched_lock);
			return job;
		}

		session->sched_defer_stamp = scan_stamp;
	}
	mutex_unlock(&srv->sched_lock);

	return NULL;
}

void rk_mpp_scheduler_work(struct work_struct *work)
{
	struct rk_mpp_service *srv =
		container_of(work, struct rk_mpp_service, sched_work);
	struct rk_mpp_job *job;

	while ((job = rk_mpp_scheduler_take_job(srv))) {
		/* It may be over, and the core gone, as soon as it has started. */
		struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
		int ret;

		rk_mpp_count_dispatched_core(job);
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_DISPATCH, 0, 0, 0);
		/*
		 * An IOMMU fault that arrived after the core's last job would
		 * refuse this one.  Let the worker clear it first.
		 */
		rk_mpp_hw_flush_iommu_fault(hw);
		ret = rk_mpp_hw_start_job(hw, job);

		/*
		 * Having unqueued the job, this worker is its only completer
		 * until it has started.  A racing session abort only marks the
		 * job canceled, which fails the start, and leaves the completion
		 * to this call.
		 */
		if (ret) {
			if (ret == -EOPNOTSUPP)
				atomic_inc(&srv->counters.unsupported_count);
			rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SUBMIT_FAIL,
						ret, 0, 0);
			rk_mpp_job_complete(job, RK_MPP_END_START_FAILURE, ret);
		}

		rk_mpp_hw_put(hw);
		rk_mpp_job_put(job);
	}
}
