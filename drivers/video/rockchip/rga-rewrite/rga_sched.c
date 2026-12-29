// SPDX-License-Identifier: GPL-2.0-only
/*
 * Which cores can run a task, which one gets it, and the queue of each core.
 *
 * hw->job_lock protects a queue, which holds a reference on each of its jobs.
 * Only rk_rga_sched_dispatch() moves a job, with that reference, from the queue
 * into the core's slot, and it starts it before it drops hw->run_lock.  It runs
 * whenever that could have become possible: after queueing, after a run or its
 * abort, after resume.
 *
 * It does not touch registers; that is behind rga_run.c.
 */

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

VISIBLE_IF_KUNIT int rk_rga_sched_queue_on_hw(struct rk_rga_job *job,
					      struct rk_rga_hw *hw,
					      bool take_ref);

static u32 rk_rga_hw_load(struct rk_rga_hw *hw)
{
	unsigned long flags;
	u32 load;

	spin_lock_irqsave(&hw->job_lock, flags);
	load = hw->queued_jobs;
	if (hw->active && load < U32_MAX)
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
	if (hw->engine != best->engine)
		return best->engine->scattered;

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

/* The lowest public core bit of this kind that no listed core has, or 0. */
u32 rk_rga_find_free_core_mask(struct list_head *hw_list,
			       const struct rk_rga_engine *engine)
{
	u32 free_mask = engine->core_slots;
	struct rk_rga_hw *hw;

	list_for_each_entry(hw, hw_list, node)
		free_mask &= ~hw->core_mask;

	return free_mask & -free_mask;
}

VISIBLE_IF_KUNIT int rk_rga_task_find_cores(struct rk_rga_job *job, u32 task_index,
					    u32 *core_mask)
{
	const struct rk_rga_task *task = &job->tasks[task_index];
	const struct rga_req *req = task->req;
	union rk_rga_profile profile;
	int rga3_ret = -EOPNOTSUPP;
	int rga2_ret = -EOPNOTSUPP;
	u32 allowed;
	int ret;

	ret = rk_rga_task_validate_ignored_semantics(req);
	if (ret)
		return ret;
	if (req->core & ~RK_RGA_CORE_MASK)
		return -EINVAL;

	allowed = req->core ?: RK_RGA_CORE_MASK;
	if (allowed & RK_RGA_CORE_RGA3_MASK)
		rga3_ret = rk_rga3_engine.validate(req, &profile);
	if (allowed & RK_RGA_CORE_RGA2_MASK)
		rga2_ret = rk_rga2_engine.validate(req, &profile);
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
	    rk_rga_task_rga3_misaligned(task) &&
	    rk_rga2_task_bases_aligned(task))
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
		ret = rk_rga_task_find_cores(job, i, &job->tasks[i].core_mask);
		if (ret) {
			/* With no core for its first task, the job never starts. */
			job->tasks[0].core_mask = 0;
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
				 job->tasks[job->current_task].core_mask,
				 rga->core_select_seq);
	if (hw) {
		refcount_inc(&hw->refs);
		rga->core_select_seq = hw->index + 1;
	}
	mutex_unlock(&rga->hw_lock);

	return hw;
}

/*
 * Move the next job from the queue into the slot.  NULL if there is none, or if
 * none may start now.
 */
static struct rk_rga_job *rk_rga_sched_take_next(struct rk_rga_hw *hw)
{
	struct rk_rga_job *job;

	lockdep_assert_held(&hw->run_lock);
	guard(spinlock_irqsave)(&hw->job_lock);

	if (hw->removing || hw->suspended || hw->recovery_failed ||
	    hw->active || list_empty(&hw->job_queue))
		return NULL;

	job = list_first_entry(&hw->job_queue, struct rk_rga_job, node);
	list_del_init(&job->node);
	hw->queued_jobs--;
	hw->active = job;
	atomic_inc(&hw->rga->stats.dispatched_job_count);
	atomic_inc(&hw->rga->stats.dispatched_core_count[hw->index]);

	return job;
}

/*
 * The mapping of @job for @hw failed and has taken RGA2 out of the task's core
 * mask.  Another core may still be able to run it.
 */
static bool rk_rga_sched_reroute(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	struct rk_rga_session *session = job->session;
	struct rk_rga_hw *other;

	if (!session || !rk_rga_session_begin_job_dispatch(session))
		return false;

	other = rk_rga_hw_get_for_job(job);
	if (other) {
		rk_rga_debug_record(hw->rga, RK_RGA_DEBUG_JOB_REROUTE, job,
				    job->current_task, -EIO, 0, -EIO);
		atomic_inc(&hw->rga->stats.dmabuf_rga2_reroute_count);
		rk_rga_job_release_hw(job);
		rk_rga_sched_queue_on_hw(job, other, false);
	}
	rk_rga_session_end_job_dispatch(session);

	return other;
}

static void rk_rga_sched_start_failed(struct rk_rga_hw *hw,
				      struct rk_rga_job *job, int error)
{
	u32 core_mask = job->tasks[job->current_task].core_mask;

	if (error == -EIO && !(core_mask & hw->core_mask) &&
	    rk_rga_sched_reroute(hw, job))
		return;

	rk_rga_debug_record(hw->rga, RK_RGA_DEBUG_JOB_FAIL, job,
			    job->current_task, error, 0, 0);
	rk_rga_job_complete_queued(job, error);
}

/*
 * Nothing starts any more on a core that is dead or did not come back from
 * sleep, so nothing may wait for it.  A dead core also takes the jobs along
 * that still wait for a fence and that no other core could finish.  A core
 * that did not come back does not: the next resume can bring it back.
 */
static void rk_rga_sched_fail_queue_if_dead(struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool dead, failed;

	spin_lock_irqsave(&hw->job_lock, flags);
	dead = !hw->removing && hw->recovery_failed;
	failed = !hw->removing && hw->resume_failed;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (dead || failed)
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
	if (dead)
		rk_rga_jobs_abort_stranded(hw->rga, -EIO);
}

/* Start what can start.  Call it without locks: it may complete jobs. */
void rk_rga_sched_dispatch(struct rk_rga_hw *hw)
{
	struct rk_rga_job *job;
	int ret;

	/* A loop, never recursion: userspace chooses the length of the queue. */
	do {
		mutex_lock(&hw->run_lock);
		job = rk_rga_sched_take_next(hw);
		ret = job ? rk_rga_run_start(hw, job) : 0;
		mutex_unlock(&hw->run_lock);
		if (ret)
			rk_rga_sched_start_failed(hw, job, ret);
	} while (ret);

	rk_rga_sched_fail_queue_if_dead(hw);
}

/* Queue @job, whose task went well, for its next one. */
static bool rk_rga_sched_queue_next_task(struct rk_rga_job *job)
{
	struct rk_rga_session *session = job->session;

	rk_rga_job_release_hw(job);
	if (!session || !rk_rga_session_begin_job_dispatch(session))
		return false;

	job->current_task++;
	rk_rga_sched_queue_ref(job, false);
	rk_rga_session_end_job_dispatch(session);

	return true;
}

/*
 * What follows every run: the job goes on to its next task or is complete, and
 * the core to its next job.  @job is what ended, with the scheduler's reference,
 * or NULL if its engine could not be stopped.
 */
void rk_rga_sched_run_done(struct rk_rga_hw *hw, struct rk_rga_job *job,
			   int result)
{
	bool more = job && !result && job->current_task + 1 < job->task_count;

	if (more && !rk_rga_sched_queue_next_task(job)) {
		result = -EFAULT;
		more = false;
	}
	if (job && !more)
		rk_rga_job_complete_queued(job, result);

	rk_rga_sched_dispatch(hw);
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

int rk_rga_sched_queue_ref(struct rk_rga_job *job, bool take_ref)
{
	struct rk_rga_hw *hw = rk_rga_hw_get_for_job(job);

	if (!hw) {
		rk_rga_job_complete(job, -ENODEV);
		if (!take_ref)
			rk_rga_job_put(job);
		return -ENODEV;
	}

	return rk_rga_sched_queue_on_hw(job, hw, take_ref);
}

VISIBLE_IF_KUNIT int rk_rga_sched_queue_on_hw(struct rk_rga_job *job,
					      struct rk_rga_hw *hw,
					      bool take_ref)
{
	unsigned long flags;
	int ret;

	/* Every task has a run of its own. */
	memset(&job->run, 0, sizeof(job->run));
	job->run.hw = hw;
	if (!job->rga)
		job->rga = hw->rga;
	if (take_ref)
		rk_rga_job_get(job);

	/*
	 * A suspended core is not refused here.  Userspace is frozen while it
	 * sleeps, so this is already admitted work (the next task of a request,
	 * or a job whose acquire fence just signalled) that must wait for
	 * resume, not fail: rk_rga_sched_dispatch() leaves it queued.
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
	atomic_inc(&hw->rga->stats.scheduled_job_count);
	atomic_inc(&hw->rga->stats.scheduled_core_count[hw->index]);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	rk_rga_sched_dispatch(hw);
	rk_rga_hw_put(hw);

	return 0;
}

int rk_rga_sched_queue(struct rk_rga_job *job)
{
	return rk_rga_sched_queue_ref(job, true);
}

void rk_rga_hw_abort_queued_jobs(struct rk_rga_hw *hw, int result)
{
	struct rk_rga_job *job, *tmp;
	unsigned long flags;
	LIST_HEAD(aborted);

	spin_lock_irqsave(&hw->job_lock, flags);
	list_splice_init(&hw->job_queue, &aborted);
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

/*
 * End everything on a core that is going away, so nothing is queued or started
 * on it any more.  A nonzero return means that the engine could not be stopped
 * and still has its job.
 */
int rk_rga_hw_abort_jobs(struct rk_rga_hw *hw, int result)
{
	struct rk_rga_job *active;
	bool irq_disabled;
	int reset_ret = 0;

	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	active = rk_rga_run_claim(hw, RK_RGA_CLAIM_ABORT, NULL);
	if (active) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		rk_rga_run_end(hw, active, !reset_ret);
	}
	rk_rga_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);

	rk_rga_sched_run_done(hw, reset_ret ? NULL : active, result);
	rk_rga_hw_abort_queued_jobs(hw, result);

	return reset_ret;
}

/* The same for what one closing session has on a core. */
VISIBLE_IF_KUNIT int rk_rga_hw_abort_session_jobs(struct rk_rga_hw *hw,
						  struct rk_rga_session *session,
						  int result)
{
	struct rk_rga_job *job, *tmp;
	struct rk_rga_job *active;
	unsigned long flags;
	bool irq_disabled;
	int reset_ret = 0;
	LIST_HEAD(aborted);

	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	active = rk_rga_run_claim(hw, RK_RGA_CLAIM_ABORT, session);
	spin_lock_irqsave(&hw->job_lock, flags);
	list_for_each_entry_safe(job, tmp, &hw->job_queue, node) {
		if (job->session != session)
			continue;

		list_move_tail(&job->node, &aborted);
		hw->queued_jobs--;
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (active) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		rk_rga_run_end(hw, active, !reset_ret);
	}
	rk_rga_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);

	rk_rga_sched_run_done(hw, reset_ret ? NULL : active, result);
	list_for_each_entry_safe(job, tmp, &aborted, node) {
		list_del_init(&job->node);
		rk_rga_job_complete_queued(job, result);
	}

	return reset_ret;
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
		unsigned int attempt = 0;
		int ret;

		hw = hws[i];
		while ((ret = rk_rga_hw_abort_session_jobs(hw, session,
							   result))) {
			if (!(attempt++ % 10))
				dev_crit(hw->dev,
					 "close retrying: active DMA is not yet stopped or isolated: %d\n",
					 ret);
			msleep(1000);
		}
		rk_rga_hw_put(hw);
	}
}
