// SPDX-License-Identifier: GPL-2.0-only
#include "rga_drv.h"
#include <kunit/visibility.h>

static u32 rk_rga_core_distance(const struct rk_rga_hw *hw, u32 start)
{
	return (hw->index + RK_RGA_CORE_COUNTER_COUNT -
		(start % RK_RGA_CORE_COUNTER_COUNT)) %
	       RK_RGA_CORE_COUNTER_COUNT;
}

u32 rk_rga_available_core_mask(struct rk_rga_service *rga)
{
	struct rk_rga_hw *hw;
	u32 core_mask = 0;

	mutex_lock(&rga->hw_lock);
	list_for_each_entry(hw, &rga->hw_list, node) {
		if (rk_rga_hw_accepting_jobs(hw))
			core_mask |= hw->core_mask;
	}
	mutex_unlock(&rga->hw_lock);

	return core_mask;
}

VISIBLE_IF_KUNIT int rk_rga_job_queue_on_hw(struct rk_rga_job *job, struct rk_rga_hw *hw,
				  bool take_ref);

static u32 rk_rga_hw_load(struct rk_rga_hw *hw)
{
	unsigned long flags;
	u32 load;

	spin_lock_irqsave(&hw->job_lock, flags);
	load = hw->queued_jobs;
	if (rk_rga_hw_active_job_locked(hw) && load < U32_MAX)
		load++;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return load;
}

/*
 * Break a tie on load.  RGA3 wins over RGA2 whatever order the cores probed
 * in: it sits behind an IOMMU, while RGA2 bounces every page above 4 GiB.
 * Cores of one type take turns.
 */
static bool rk_rga_hw_tie_better(const struct rk_rga_hw *best,
				 const struct rk_rga_hw *hw, u32 rr_start)
{
	if (!best)
		return true;
	if (hw->type != best->type)
		return hw->type == RK_RGA_HW_RGA3;

	return rk_rga_core_distance(hw, rr_start) <
	       rk_rga_core_distance(best, rr_start);
}

VISIBLE_IF_KUNIT struct rk_rga_hw *
rk_rga_find_best_hw(struct list_head *hw_list, u32 core_mask, u32 rr_start)
{
	struct rk_rga_hw *best = NULL;
	struct rk_rga_hw *hw;
	u32 best_load = U32_MAX;

	list_for_each_entry(hw, hw_list, node) {
		u32 load;

		if (!rk_rga_hw_accepting_jobs(hw) ||
		    !(core_mask & hw->core_mask))
			continue;

		load = rk_rga_hw_load(hw);
		if (best) {
			if (load > best_load)
				continue;
			if (load == best_load &&
			    !rk_rga_hw_tie_better(best, hw, rr_start))
				continue;
		}

		best = hw;
		best_load = load;
	}

	return best;
}

u32 rk_rga_find_free_core_mask(struct list_head *hw_list,
			       enum rk_rga_hw_type type)
{
	struct rk_rga_hw *hw;
	u32 free_mask;

	if (type == RK_RGA_HW_RGA3)
		free_mask = RK_RGA_CORE_RGA3_MASK;
	else if (type == RK_RGA_HW_RGA2)
		free_mask = RK_RGA_CORE_RGA2_MASK;
	else
		return 0;

	list_for_each_entry(hw, hw_list, node) {
		if (hw->type == type)
			free_mask &= ~hw->core_mask;
	}
	if (!free_mask)
		return 0;

	return BIT(__ffs(free_mask));
}

VISIBLE_IF_KUNIT int rk_rga_task_find_cores(struct rk_rga_job *job, u32 task_index,
					    u32 *core_mask)
{
	union rk_rga_task_profile profile;
	struct rga_req validation_task;
	const struct rga_req *task;
	int rga3_ret = -EOPNOTSUPP;
	int rga2_ret = -EOPNOTSUPP;
	u32 allowed;
	int ret;

	task = rk_rga_job_validation_task(job, task_index, &validation_task);
	ret = rk_rga_task_validate_ignored_semantics(task);
	if (ret)
		return ret;
	if (task->core & ~RK_RGA_CORE_MASK)
		return -EINVAL;

	allowed = task->core ?: RK_RGA_CORE_MASK;
	if (allowed & RK_RGA_CORE_RGA3_MASK)
		rga3_ret = rk_rga_task_select_profile(task, RK_RGA_HW_RGA3,
						      &profile);
	if (allowed & RK_RGA_CORE_RGA2_MASK)
		rga2_ret = rk_rga_task_select_profile(task, RK_RGA_HW_RGA2,
						      &profile);
	if (rga3_ret && rga2_ret) {
		ret = rga3_ret != -EOPNOTSUPP ? rga3_ret : rga2_ret;
		/*
		 * Both backends refused, usually for two different reasons.
		 * The caller keeps one errno and the ioctl wrapper then
		 * flattens that to -EFAULT, so record both verdicts here while
		 * they still exist -- "no core matched" is the single most
		 * common thing an operator needs to explain and the hardest to
		 * distinguish from every other -EFAULT.
		 */
		rk_rga_debug_record(job->rga, RK_RGA_DEBUG_REJECT_VALIDATE,
				    job, task_index, ret, rga3_ret, rga2_ret);
		return ret;
	}
	/*
	 * RGA3 would refuse a USERPTR plane that is not 16-byte aligned when it
	 * maps it, so leave such a task to RGA2 when RGA2 can run it: its
	 * validator above accepted the task and its own per-format base
	 * alignment will hold. Otherwise RGA3 keeps the task and refuses it at
	 * map time.
	 */
	if (!rga3_ret && !rga2_ret &&
	    rk_rga_task_rga3_misaligned(job, task_index) &&
	    rk_rga2_task_bases_aligned(job, task, task_index))
		rga3_ret = -EOPNOTSUPP;

	if (rga3_ret)
		allowed &= ~RK_RGA_CORE_RGA3_MASK;
	if (rga2_ret)
		allowed &= ~RK_RGA_CORE_RGA2_MASK;
	*core_mask = allowed;

	return 0;
}

int rk_rga_job_validate_tasks(struct rk_rga_job *job)
{
	int ret;

	for (u32 i = 0; i < job->task_count; i++) {
		ret = rk_rga_task_find_cores(job, i,
					     &job->task_imports[i].core_mask);
		if (ret) {
			/* With no core for its first task, the job never starts. */
			job->task_imports[0].core_mask = 0;
			return ret;
		}
	}

	return 0;
}

static struct rk_rga_hw *rk_rga_hw_get_for_job(struct rk_rga_job *job)
{
	struct rk_rga_service *rga = job->rga;
	struct rk_rga_hw *hw;

	mutex_lock(&rga->hw_lock);
	hw = rk_rga_find_best_hw(&rga->hw_list,
				 job->task_imports[job->current_task].core_mask,
				 rga->core_select_seq);
	if (hw) {
		refcount_inc(&hw->refs);
		rga->core_select_seq = hw->index + 1;
	}
	mutex_unlock(&rga->hw_lock);

	return hw;
}

void rk_rga_hw_dispatch(struct rk_rga_hw *hw)
{
	struct rk_rga_service *rga = hw->rga;

	for (;;) {
		struct rk_rga_retirement retirement = {};
		struct rk_rga_task_exec_ref claim = {};
		struct rk_rga_task_exec *exec;
		struct rk_rga_job *job;
		struct rk_rga_hw *fallback_hw;
		struct rk_rga_session *dispatch_session;
		unsigned long flags;
		bool recovery_failed;
		int ret;

		mutex_lock(&hw->run_lock);
		spin_lock_irqsave(&hw->job_lock, flags);
		if (hw->removing || hw->suspended ||
		    rk_rga_hw_active_job_locked(hw) ||
		    list_empty(&hw->job_queue)) {
			spin_unlock_irqrestore(&hw->job_lock, flags);
			mutex_unlock(&hw->run_lock);
			return;
		}

		job = list_first_entry(&hw->job_queue, struct rk_rga_job,
				       node);
		list_del_init(&job->node);
		job->queued = false;
		hw->queued_jobs--;
		recovery_failed = hw->recovery_failed;
		exec = READ_ONCE(job->current_exec);
		if (!recovery_failed &&
		    !rk_rga_hw_install_active_locked(hw, exec))
			recovery_failed = true;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		if (recovery_failed) {
			rk_rga_job_complete_queued(job, -EIO);
			mutex_unlock(&hw->run_lock);
			continue;
		}

		atomic_inc(&rga->dispatched_job_count);
		rk_rga_count_core(rga->dispatched_core_count, hw);
		ret = rk_rga_backend_start(hw, job);
		if (ret == RK_RGA_BACKEND_QUEUED) {
			mutex_unlock(&hw->run_lock);
			return;
		}

		spin_lock_irqsave(&hw->job_lock, flags);
		exec = rk_rga_hw_take_active_if_locked(hw, exec, &claim);
		spin_unlock_irqrestore(&hw->job_lock, flags);
		if (WARN_ON_ONCE(!exec)) {
			mutex_unlock(&hw->run_lock);
			return;
		}
		if (WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, ret, true, &retirement))) {
			mutex_unlock(&hw->run_lock);
			return;
		}
		job = retirement.job;
		ret = retirement.result;

		/* The failed mapping took RGA2 out of the task's core mask. */
		if (ret == -EIO &&
		    !(job->task_imports[job->current_task].core_mask &
		      hw->core_mask)) {
			dispatch_session = READ_ONCE(job->session);
			if (dispatch_session &&
			    rk_rga_session_begin_job_dispatch(dispatch_session)) {
				fallback_hw = rk_rga_hw_get_for_job(job);
				if (fallback_hw) {
					int replace_ret;

					rk_rga_debug_record(rga,
							    RK_RGA_DEBUG_JOB_REROUTE,
							    job, job->current_task,
							    ret, 0, ret);
					atomic_inc(&rga->dmabuf_rga2_reroute_count);
					rk_rga_job_release_hw(job);
					replace_ret = rk_rga_job_replace_exec(
						job, job->current_task);
					if (replace_ret) {
						rk_rga_hw_put(fallback_hw);
						rk_rga_session_end_job_dispatch(
							dispatch_session);
						rk_rga_job_complete_queued(
							job, replace_ret);
						mutex_unlock(&hw->run_lock);
						continue;
					}
					mutex_unlock(&hw->run_lock);
					rk_rga_job_queue_on_hw(job, fallback_hw, false);
					rk_rga_session_end_job_dispatch(dispatch_session);
					/*
					 * Loop, never recurse: every queued job
					 * can take this path, and the queue
					 * length is set by userspace.
					 */
					continue;
				}
				rk_rga_session_end_job_dispatch(dispatch_session);
			}
		}

		if (ret)
			rk_rga_debug_record(rga, RK_RGA_DEBUG_JOB_FAIL, job,
					    job->current_task, ret, 0, 0);

		rk_rga_job_complete_queued(job, ret);
		mutex_unlock(&hw->run_lock);
	}
}

static void rk_rga_hw_age_jobs_after(struct rk_rga_hw *hw,
				     struct rk_rga_job *job)
{
	struct list_head *entry;

	for (entry = job->node.next; entry != &hw->job_queue;
	     entry = entry->next) {
		struct rk_rga_job *pos =
			list_entry(entry, struct rk_rga_job, node);

		if (pos->priority < RK_RGA_SCHED_PRIORITY_MAX)
			pos->priority++;
	}
}

VISIBLE_IF_KUNIT void rk_rga_hw_enqueue_job_locked(struct rk_rga_hw *hw,
						   struct rk_rga_job *job)
{
	struct rk_rga_job *pos;

	job->queued = true;
	if (job->priority) {
		list_for_each_entry(pos, &hw->job_queue, node) {
			if (job->priority > pos->priority) {
				list_add_tail(&job->node, &pos->node);
				rk_rga_hw_age_jobs_after(hw, job);
				goto queued;
			}
		}
	}

	list_add_tail(&job->node, &hw->job_queue);

queued:
	hw->queued_jobs++;
}

int rk_rga_job_queue_ref(struct rk_rga_job *job, bool take_ref)
{
	struct rk_rga_hw *hw = rk_rga_hw_get_for_job(job);

	if (!hw) {
		rk_rga_job_complete(job, -ENODEV);
		if (!take_ref)
			rk_rga_job_put(job);
		return -ENODEV;
	}

	return rk_rga_job_queue_on_hw(job, hw, take_ref);
}

VISIBLE_IF_KUNIT int rk_rga_job_queue_on_hw(struct rk_rga_job *job, struct rk_rga_hw *hw,
					    bool take_ref)
{
	struct rk_rga_task_exec *exec = READ_ONCE(job->current_exec);
	unsigned long flags;
	int ret;

	if (WARN_ON_ONCE(!exec)) {
		rk_rga_hw_put(hw);
		return -EINVAL;
	}
	exec->hw = hw;
	if (!job->rga)
		job->rga = hw->rga;
	if (take_ref)
		rk_rga_job_get(job);

	/*
	 * A suspended core is not refused here.  Userspace is frozen while it
	 * sleeps, so this is already admitted work (the next task of a request,
	 * or a job whose acquire fence just signalled) that must wait for
	 * resume, not fail: rk_rga_hw_dispatch() leaves it queued.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->removing || hw->resume_failed || hw->recovery_failed) {
		ret = hw->removing ? -ENODEV : -EIO;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_job_complete_queued(job, ret);
		return ret;
	}

	/*
	 * Once queued, the job owns the caller's hardware reference, and
	 * another context can finish it and let an unbind free @hw before the
	 * dispatch below touches it.  Hold a reference of our own across it.
	 */
	refcount_inc(&hw->refs);
	rk_rga_hw_enqueue_job_locked(hw, job);
	atomic_inc(&hw->rga->scheduled_job_count);
	rk_rga_count_core(hw->rga->scheduled_core_count, hw);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	rk_rga_hw_dispatch(hw);
	rk_rga_hw_put(hw);

	return 0;
}

int rk_rga_job_queue(struct rk_rga_job *job)
{
	return rk_rga_job_queue_ref(job, true);
}

void rk_rga_hw_abort_queued_jobs(struct rk_rga_hw *hw, int result)
{
	struct rk_rga_job *job, *tmp;
	unsigned long flags;
	LIST_HEAD(aborted);

	spin_lock_irqsave(&hw->job_lock, flags);
	list_splice_init(&hw->job_queue, &aborted);
	list_for_each_entry(job, &aborted, node)
		job->queued = false;
	hw->queued_jobs = 0;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	list_for_each_entry_safe(job, tmp, &aborted, node) {
		list_del_init(&job->node);
		rk_rga_job_complete_queued(job, result);
	}
}

/*
 * A core that did not come back from system sleep keeps its dispatch gate
 * closed until a later resume succeeds.  Work parked on it while it slept
 * would wait behind that gate forever, so stop parking and fail what is
 * queued.
 */
void rk_rga_hw_fail_resume(struct rk_rga_hw *hw)
{
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->resume_failed = true;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	rk_rga_hw_abort_queued_jobs(hw, -EIO);
}

int rk_rga_hw_abort_jobs(struct rk_rga_hw *hw, int result)
{
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec *active_exec = NULL;
	struct rk_rga_job *job, *tmp;
	struct rk_rga_job *active = NULL;
	unsigned long flags;
	bool irq_disabled;
	int reset_ret = 0;
	LIST_HEAD(aborted);

	rk_rga_hw_cancel_timeout_sync(hw);
	irq_disabled = rk_rga_hw_disable_irq(hw);

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	active_exec = rk_rga_hw_take_active_locked(hw, &claim);
	if (active_exec)
		active = active_exec->job;
	list_for_each_entry_safe(job, tmp, &hw->job_queue, node) {
		list_del_init(&job->node);
		job->queued = false;
		list_add_tail(&job->node, &aborted);
	}
	hw->queued_jobs = 0;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (active) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		if (reset_ret) {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, false, &retirement));
		} else {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, true, &retirement));
		}
	}
	rk_rga_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	rk_rga_hw_cancel_timeout_sync(hw);

	if (active && !reset_ret)
		rk_rga_job_complete_queued(active, result);

	list_for_each_entry_safe(job, tmp, &aborted, node) {
		list_del_init(&job->node);
		rk_rga_job_complete_queued(job, result);
	}

	return reset_ret;
}

VISIBLE_IF_KUNIT bool rk_rga_hw_abort_session_jobs(struct rk_rga_hw *hw,
						   struct rk_rga_session *session,
						   int result, int *stop_ret)
{
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec *active_exec = NULL;
	struct rk_rga_job *job, *tmp;
	struct rk_rga_job *active = NULL;
	unsigned long flags;
	bool dispatch = false;
	bool irq_disabled;
	int reset_ret = 0;
	LIST_HEAD(aborted);

	if (stop_ret)
		*stop_ret = 0;

	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	active = rk_rga_hw_active_job_locked(hw);
	if (active && active->session == session) {
		active_exec = rk_rga_hw_take_active_locked(hw, &claim);
		active = active_exec ? active_exec->job : NULL;
	} else {
		active = NULL;
	}

	list_for_each_entry_safe(job, tmp, &hw->job_queue, node) {
		if (job->session != session)
			continue;

		list_del_init(&job->node);
		job->queued = false;
		hw->queued_jobs--;
		list_add_tail(&job->node, &aborted);
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (active) {
		rk_rga_hw_cancel_timeout(hw);
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		if (reset_ret) {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, false, &retirement));
		} else {
			WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
				      hw, &claim, result, true, &retirement));
		}
	}
	rk_rga_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);

	if (active && !reset_ret) {
		rk_rga_job_complete_queued(active, result);
		dispatch = true;
	}
	if (stop_ret)
		*stop_ret = reset_ret;

	list_for_each_entry_safe(job, tmp, &aborted, node) {
		list_del_init(&job->node);
		rk_rga_job_complete_queued(job, result);
		dispatch = true;
	}

	return dispatch;
}

void rk_rga_session_abort_hw_jobs(struct rk_rga_session *session,
				  int result)
{
	struct rk_rga_hw *hws[RK_RGA_CORE_COUNTER_COUNT];
	struct rk_rga_hw *hw;
	u32 count = 0;

	mutex_lock(&session->rga->hw_lock);
	list_for_each_entry(hw, &session->rga->hw_list, node) {
		if (count >= ARRAY_SIZE(hws))
			break;

		refcount_inc(&hw->refs);
		hws[count++] = hw;
	}
	mutex_unlock(&session->rga->hw_lock);

	for (u32 i = 0; i < count; i++) {
		unsigned int stop_attempt = 0;
		int stop_ret;

		hw = hws[i];
		do {
			if (rk_rga_hw_abort_session_jobs(hw, session, result,
						     &stop_ret))
				rk_rga_hw_dispatch(hw);
			if (stop_ret) {
				rk_rga_hw_abort_queued_jobs(hw, -EIO);
				rk_rga_abort_incompatible_pending_acquire_jobs(
					session->rga, -EIO);
				if (!(stop_attempt++ % 10))
					dev_crit(hw->dev,
						 "close retrying: active DMA is not yet stopped or isolated: %d\n",
						 stop_ret);
				msleep(1000);
			}
		} while (stop_ret);
		if (READ_ONCE(hw->recovery_failed))
			rk_rga_abort_incompatible_pending_acquire_jobs(
				session->rga, -EIO);
		rk_rga_hw_put(hw);
	}
}
