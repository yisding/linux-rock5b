// SPDX-License-Identifier: GPL-2.0-only
/*
 * Which cores can run a task, which one gets it, and the queue of each core.
 *
 * hw->job_lock protects a queue.  Only rk_rga_sched_dispatch() moves a job from
 * the queue into the core's slot, and it starts it before it drops hw->run_lock.
 * It runs whenever that could have become possible: after queueing, after a run
 * or its abort, after resume.
 *
 * Whoever queues a job gives its reference away.  It goes along with the job and
 * comes back out of the slot with rk_rga_run_claim().
 *
 * It does not touch registers; that is behind rga_run.c.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

static u32 rk_rga_core_distance(const struct rk_rga_hw *hw, u32 start)
{
	return (hw->index + RK_RGA_CORE_COUNT - (start % RK_RGA_CORE_COUNT)) %
	       RK_RGA_CORE_COUNT;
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
					      struct rk_rga_hw *hw);

static u32 rk_rga_hw_load(struct rk_rga_hw *hw)
{
	guard(spinlock_irqsave)(&hw->job_lock);

	return hw->queued_jobs + !!hw->active;
}

/*
 * Break a tie on load.  RGA3 wins over RGA2 whatever order the cores probed
 * in: it sits behind an IOMMU, while RGA2 bounces every page above 4 GiB.
 * Cores of one type take turns.
 */
static bool rk_rga_hw_tie_better(const struct rk_rga_hw *best,
				 const struct rk_rga_hw *hw, u32 rr_start)
{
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
	u32 best_load = 0;

	list_for_each_entry(hw, hw_list, node) {
		u32 load;

		if (!(core_mask & hw->core_mask) ||
		    !rk_rga_hw_accepting_jobs(hw))
			continue;

		load = rk_rga_hw_load(hw);
		if (!best || load < best_load ||
		    (load == best_load &&
		     rk_rga_hw_tie_better(best, hw, rr_start))) {
			best = hw;
			best_load = load;
		}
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

/*
 * Where in a page an import begins for either engine, and so what is known of
 * its device address before a core is chosen.
 */
static u32 rk_rga_import_base_offset(const struct rk_rga_import *import)
{
	return import->type == RK_RGA_IMPORT_USERPTR ? import->page_offset : 0;
}

/*
 * Predict rk_rga2_check_img_base_align() before a core is chosen.  Through
 * RGA2's MMU an import starts at a page plus its offset in that page.
 */
static bool rk_rga2_img_base_aligned(const struct rga_img_info_t *img,
				     struct rk_rga_import *const planes[RK_RGA_PLANES],
				     bool write)
{
	struct rga_img_info_t placed = *img;
	struct rk_rga_img_layout layout;
	u64 base[RK_RGA_PLANES] = {};

	if (!planes[0])
		return true;
	for (u32 p = 0; p < RK_RGA_PLANES; p++)
		if (planes[p])
			base[p] = rk_rga_import_base_offset(planes[p]);

	return !rk_rga_img_layout(img, &layout) &&
	       !rk_rga_img_place(&placed, &layout, planes, base) &&
	       !rk_rga2_check_img_base_align(&placed, write);
}

/*
 * A task RGA3 cannot fetch moves to RGA2 only if RGA2 will accept every one
 * of its plane bases; otherwise both engines refuse it and RGA3 keeps it.
 */
static bool rk_rga2_task_bases_aligned(const struct rk_rga_task *task)
{
	const struct rga_req *req = task->req;

	return rk_rga2_img_base_aligned(&req->src,
					task->planes[RK_RGA_IMAGE_SRC], false) &&
	       rk_rga2_img_base_aligned(&req->dst,
					task->planes[RK_RGA_IMAGE_DST], true) &&
	       rk_rga2_img_base_aligned(&req->pat,
					task->planes[RK_RGA_IMAGE_PAT], false);
}

/* RGA3 cannot start a plane there.  RGA2's MMU maps to the byte. */
static bool rk_rga_task_rga3_misaligned(const struct rk_rga_task *task)
{
	for (u32 i = 0; i < RK_RGA_IMAGES; i++) {
		for (u32 p = 0; p < RK_RGA_PLANES; p++) {
			const struct rk_rga_import *import = task->planes[i][p];

			if (import &&
			    !IS_ALIGNED(rk_rga_import_base_offset(import),
					RK_RGA3_BASE_ALIGN))
				return true;
		}
	}

	return false;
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

/* Set the core mask of every task, or say why one of them has no core. */
int rk_rga_job_find_cores(struct rk_rga_job *job)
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

	if (rk_rga_hw_gate_locked(hw) || hw->active ||
	    list_empty(&hw->job_queue))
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
	struct rk_rga_hw *other = rk_rga_hw_get_for_job(job);

	if (!other)
		return false;

	rk_rga_debug_record(hw->rga, RK_RGA_DEBUG_JOB_REROUTE, job,
			    job->current_task, -EIO, 0, -EIO);
	atomic_inc(&hw->rga->stats.dmabuf_rga2_reroute_count);
	rk_rga_sched_queue_on_hw(job, other);

	return true;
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
	rk_rga_job_complete(job, error);
}

/* Fail what waits for @hw: what @session has there, or all of it if NULL. */
static void rk_rga_sched_fail_queue(struct rk_rga_hw *hw,
				    const struct rk_rga_session *session,
				    int result)
{
	struct rk_rga_job *job, *tmp;
	LIST_HEAD(failed);

	scoped_guard(spinlock_irqsave, &hw->job_lock) {
		list_for_each_entry_safe(job, tmp, &hw->job_queue, node) {
			if (session && job->session != session)
				continue;
			list_move_tail(&job->node, &failed);
			hw->queued_jobs--;
		}
	}

	list_for_each_entry_safe(job, tmp, &failed, node) {
		list_del_init(&job->node);
		rk_rga_job_complete(job, result);
	}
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
	bool dead;
	int gate;

	spin_lock_irqsave(&hw->job_lock, flags);
	gate = rk_rga_hw_gate_locked(hw);
	dead = hw->recovery_failed;
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (gate != -EIO)
		return;
	rk_rga_sched_fail_queue(hw, NULL, -EIO);
	if (dead)
		rk_rga_jobs_abort_stranded(hw->rga, -EIO);
}

/* Start what can start.  Call it without locks: it may complete jobs. */
void rk_rga_sched_dispatch(struct rk_rga_hw *hw)
{
	struct rk_rga_job *job;
	int ret;

	/*
	 * A loop, because userspace chooses the length of the queue.  It nests
	 * once at most: a job that RGA2 cannot map is queued on an RGA3, which
	 * does not pass it on.
	 */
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

/*
 * What follows every run: the job goes on to its next task or is complete, and
 * the core to its next job.  @job is what came out of the slot, or NULL if its
 * engine could not be stopped.
 */
void rk_rga_sched_run_done(struct rk_rga_hw *hw, struct rk_rga_job *job,
			   int result)
{
	if (job && !result && job->current_task + 1 < job->task_count) {
		job->current_task++;
		rk_rga_sched_queue(job);
	} else if (job) {
		rk_rga_job_complete(job, result);
	}

	rk_rga_sched_dispatch(hw);
}

VISIBLE_IF_KUNIT void rk_rga_sched_enqueue_locked(struct rk_rga_hw *hw,
						  struct rk_rga_job *job)
{
	struct list_head *before = &hw->job_queue;
	struct rk_rga_job *pos;

	lockdep_assert_held(&hw->job_lock);

	list_for_each_entry(pos, &hw->job_queue, node) {
		if (job->priority > pos->priority) {
			before = &pos->node;
			break;
		}
	}
	list_add_tail(&job->node, before);
	hw->queued_jobs++;
	atomic_inc(&hw->rga->stats.scheduled_job_count);
	atomic_inc(&hw->rga->stats.scheduled_core_count[hw->index]);

	/* Those it overtakes move up, so that none of them waits for ever. */
	pos = job;
	list_for_each_entry_continue(pos, &hw->job_queue, node)
		pos->priority = min(pos->priority + 1, RK_RGA_SCHED_PRIORITY_MAX);
}

/*
 * Queue @job on the best core for its current task.  A failure completes it, and
 * so may another context as soon as it is queued.
 */
int rk_rga_sched_queue(struct rk_rga_job *job)
{
	struct rk_rga_hw *hw = rk_rga_hw_get_for_job(job);

	if (!hw) {
		rk_rga_job_complete(job, -ENODEV);
		return -ENODEV;
	}

	return rk_rga_sched_queue_on_hw(job, hw);
}

/*
 * The job also takes the caller's reference on @hw, and lets go of the core of
 * its last task.
 */
VISIBLE_IF_KUNIT int rk_rga_sched_queue_on_hw(struct rk_rga_job *job,
					      struct rk_rga_hw *hw)
{
	int ret;

	/* Every task has a run of its own. */
	rk_rga_hw_put(job->run.hw);
	memset(&job->run, 0, sizeof(job->run));
	job->run.hw = hw;

	scoped_guard(spinlock_irqsave, &hw->job_lock) {
		ret = rk_rga_hw_gate_locked(hw);
		/*
		 * Userspace is frozen while a core sleeps, so this job was
		 * admitted before: it is at its next task, or its fence has
		 * just signalled.  It waits for resume.
		 */
		if (ret == -EAGAIN)
			ret = 0;
		/*
		 * Close sets the flag before it takes this lock to look into
		 * the queue: either it finds the job there, or we see the flag.
		 */
		if (READ_ONCE(job->session->closing))
			ret = -EFAULT;
		if (!ret) {
			/* Ours, for the dispatch: @job may be gone by then. */
			refcount_inc(&hw->refs);
			rk_rga_sched_enqueue_locked(hw, job);
		}
	}
	if (ret) {
		rk_rga_job_complete(job, ret);
		return ret;
	}

	rk_rga_sched_dispatch(hw);
	rk_rga_hw_put(hw);

	return 0;
}

/*
 * End what @session has on @hw, or everything if it is NULL.  The session closes
 * or the gate is shut, so nothing new comes: what left the queue before it was
 * emptied is in the slot.  A nonzero return means that the engine could not be
 * stopped and still has its job.
 */
VISIBLE_IF_KUNIT int rk_rga_sched_abort(struct rk_rga_hw *hw,
					const struct rk_rga_session *session,
					int result)
{
	struct rk_rga_job *active;
	int ret = 0;

	rk_rga_sched_fail_queue(hw, session, result);

	disable_irq(hw->irq);
	mutex_lock(&hw->run_lock);
	active = rk_rga_run_claim(hw, RK_RGA_CLAIM_ABORT, session);
	if (active) {
		ret = rk_rga_hw_reset_for_recovery(hw);
		rk_rga_run_end(hw, active, !ret);
	}
	enable_irq(hw->irq);
	mutex_unlock(&hw->run_lock);

	rk_rga_sched_run_done(hw, ret ? NULL : active, result);

	return ret;
}

/*
 * The same, but there is no way out except success: an engine that does not stop
 * may still write to memory that the caller is about to free.
 */
void rk_rga_sched_stop(struct rk_rga_hw *hw,
		       const struct rk_rga_session *session, int result,
		       const char *who)
{
	unsigned int attempt = 0;
	int ret;

	while ((ret = rk_rga_sched_abort(hw, session, result))) {
		if (!(attempt++ % 10))
			dev_crit(hw->dev,
				 "%s retrying: active DMA is not yet stopped or isolated: %d\n",
				 who, ret);
		msleep(1000);
	}
}

/* A core whose bit is not yet in @seen, with a reference, or NULL. */
static struct rk_rga_hw *rk_rga_hw_get_next(struct rk_rga_service *rga,
					    u32 *seen)
{
	struct rk_rga_hw *hw;

	guard(mutex)(&rga->hw_lock);
	list_for_each_entry(hw, &rga->hw_list, node) {
		if (!(*seen & BIT(hw->index))) {
			*seen |= BIT(hw->index);
			refcount_inc(&hw->refs);
			return hw;
		}
	}

	return NULL;
}

/*
 * Stop what @session, which closes, has on any core.  A core that does not stop
 * can keep us here for ever.  Hold only that one: the others may be unbound
 * meanwhile, and that waits for our reference.
 */
void rk_rga_sched_stop_session(const struct rk_rga_session *session, int result)
{
	struct rk_rga_hw *hw;
	u32 seen = 0;

	while ((hw = rk_rga_hw_get_next(session->rga, &seen))) {
		rk_rga_sched_stop(hw, session, result, "close");
		rk_rga_hw_put(hw);
	}
}
