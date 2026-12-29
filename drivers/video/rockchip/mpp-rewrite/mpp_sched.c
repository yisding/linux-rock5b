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
#include "mpp_rkvdec2.h"
#include "mpp_rkvenc2.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_topology.h"

static bool
rk_mpp_activation_selectable_locked(struct rk_mpp_job *job,
				    struct rk_mpp_activation *activation)
{
	lockdep_assert_held(&job->session->lock);

	return job->state == RK_MPP_JOB_STAGED && activation &&
	       activation == READ_ONCE(job->current_activation) &&
	       activation->job == job && !list_empty(&activation->job_link) &&
	       activation->slot_state == RK_MPP_ACTIVATION_UNINSTALLED &&
	       activation->transition_reason == RK_MPP_TRANSITION_NONE &&
	       !activation->generation && !activation->watchdog_deadline &&
	       !activation->watchdog_deadline_valid &&
	       rk_mpp_activation_closure_pristine(activation);
}

int rk_mpp_job_select_hw(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_service *srv = session->srv;
	struct rk_mpp_activation *activation;
	struct rk_mpp_hw *selected = NULL;
	struct device *map_dev = NULL;
	bool already_selected = false;
	bool explicit_iova = job->flags & MPP_FLAGS_REG_FD_NO_TRANS;
	int ret = 0;

	mutex_lock(&session->lock);
	activation = READ_ONCE(job->current_activation);
	if (!rk_mpp_activation_selectable_locked(job, activation))
		ret = -EINVAL;
	else if (activation->selected_hw)
		already_selected = true;
	mutex_unlock(&session->lock);
	if (ret || already_selected)
		return ret;

	if (explicit_iova) {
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

	mutex_lock(&session->lock);
	if (!rk_mpp_activation_selectable_locked(job, activation)) {
		ret = -ECANCELED;
	} else if (activation->selected_hw) {
		ret = 0;
	} else {
		activation->selected_hw = selected;
		selected = NULL;
	}
	mutex_unlock(&session->lock);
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
	atomic_inc(&job->current_activation->selected_hw->queued_job_count);
	atomic_inc(&srv->queued_job_count);
	rk_mpp_count_scheduled_core(job);
	mutex_unlock(&srv->sched_lock);

unlock_session:
	mutex_unlock(&session->lock);

	if (!ret)
		atomic_inc(&srv->submitted_job_count);
	return ret;
}

int rk_mpp_job_submit(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	const struct rk_mpp_backend_ops *ops;
	const struct rk_mpp_reg_image *image = &job->reg_image;
	int ret = 0;

	if (!job->current_activation->selected_hw)
		return -ENODEV;

	ops = job->current_activation->selected_hw->match->ops;
	if (!ops || !ops->submit)
		return -EOPNOTSUPP;
	job->rkvenc_slice_mode = rk_mpp_job_rkvenc_slice_mode(job);
	if (job->rkvenc_slice_mode)
		rk_mpp_job_rkvenc_fixup_slice_flush(job);
	rk_mpp_rkvdec2_prepare_ccu_regs(job);
	ret = rk_mpp_job_alloc_result(job);
	if (ret)
		return ret;
	if (ops->validate) {
		ret = ops->validate(job, image);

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
				atomic_read(&srv->queued_job_count));

	schedule_work(&srv->sched_work);

	return 0;
unlock_hw:
	mutex_unlock(&srv->hw_lock);
	return ret;
}

static void rk_mpp_job_unqueue_locked(struct rk_mpp_job *job)
{
	list_del_init(&job->sched_link);
	atomic_dec(&job->current_activation->selected_hw->queued_job_count);
	atomic_dec(&job->session->srv->queued_job_count);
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
					    enum rk_mpp_activation_transition_reason reason)
{
	struct rk_mpp_service *srv = target->srv;
	struct rk_mpp_job *job, *tmp;
	LIST_HEAD(aborted);

	mutex_lock(&srv->sched_lock);
	list_for_each_entry_safe(job, tmp, &srv->queued_jobs, sched_link) {
		if (ccu_dependents ?
		    job->current_activation->selected_hw->ccu_node != target->dev->of_node :
		    job->current_activation->selected_hw != target)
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
		WARN_ON_ONCE(!rk_mpp_job_note_terminal_reason_locked(job, reason,
								     result));
		mutex_unlock(&job->session->lock);
		rk_mpp_job_complete(job, result);
		rk_mpp_job_put(job);
	}
}

void
rk_mpp_hw_abort_queued(struct rk_mpp_hw *hw, int result,
		       enum rk_mpp_activation_transition_reason reason)
{
	rk_mpp_hw_abort_queued_matching(hw, false, result, reason);
}

void
rk_mpp_hw_abort_ccu_queued(struct rk_mpp_hw *ccu, int result,
			   enum rk_mpp_activation_transition_reason reason)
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

		/*
		 * Never start a job while an earlier job of the same session
		 * is still queued.  Two decoder cores may run consecutive
		 * frames of one session at once, and the hardware holds the
		 * later frame back wherever it needs rows the earlier one has
		 * not produced.  It can only do so once the earlier frame has
		 * started.  The queue is FIFO per session, so passing over one
		 * job holds back every job behind it.
		 */
		if (session->sched_defer_stamp == scan_stamp)
			continue;

		if (!READ_ONCE(job->canceled) &&
		    rk_mpp_hw_usable(job->current_activation->selected_hw) &&
		    rk_mpp_hw_is_idle(job->current_activation->selected_hw)) {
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
		struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
		const struct rk_mpp_backend_ops *ops = hw ? hw->match->ops : NULL;
		const struct rk_mpp_reg_image *image = &job->reg_image;
		int ret;

		rk_mpp_count_dispatched_core(job);
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_DISPATCH, 0, 0, 0);
		if (READ_ONCE(job->canceled))
			ret = -ECANCELED;
		else if (!hw)
			ret = -ENODEV;
		else if (!ops || !ops->submit)
			ret = -EOPNOTSUPP;
		else {
			/*
			 * An IOMMU fault that arrived after the core's last job
			 * would refuse this one.  Let the worker clear it first.
			 */
			flush_work(&hw->iommu_fault_work);
			ret = ops->submit(job, image);
		}

		/*
		 * Having unqueued the job, this worker is its only completer
		 * until a submit succeeds and hands it to the active slot.  A
		 * racing session abort only marks the job canceled, which
		 * fails the submit, and leaves the completion to this call.
		 */
		if (ret) {
			if (ret == -EOPNOTSUPP)
				atomic_inc(&srv->unsupported_count);
			rk_mpp_debug_record_job(job, RK_MPP_DEBUG_SUBMIT_FAIL,
						ret, 0, 0);
			rk_mpp_job_complete(job, ret);
		}

		rk_mpp_hw_put(hw);
		rk_mpp_job_put(job);
	}
}
