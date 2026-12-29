// SPDX-License-Identifier: GPL-2.0-only
/*
 * The life of a job: allocation, references, which ending wins, completion.
 *
 * Locking: session->lock protects state and result.
 * Does not: touch the hardware.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_import.h"
#include "mpp_job.h"
#include "mpp_poll.h"
#include "mpp_run.h"
#include "mpp_session.h"

VISIBLE_IF_KUNIT void rk_mpp_reg_result_release(struct rk_mpp_reg_result *result)
{
	u32 i;

	for (i = 0; i < RK_MPP_MAX_REGIONS; i++) {
		kfree(result->regions[i].regs);
		memset(&result->regions[i], 0, sizeof(result->regions[i]));
	}
	memset(result->rkvdec_perf_sel, 0,
	       sizeof(result->rkvdec_perf_sel));
}

/*
 * Give the results their own copy of the register words: a retry programs the
 * core again from the submitted image, so readback must not overwrite it.
 */
int rk_mpp_job_alloc_result(struct rk_mpp_job *job)
{
	const struct rk_mpp_reg_image *image = &job->reg_image;
	u32 i;

	for (i = 0; i < RK_MPP_MAX_REGIONS; i++) {
		struct rk_mpp_reg_region *dst = &job->reg_result.regions[i];
		const struct rk_mpp_reg_region *src = &image->regions[i];

		if (!src->reg_bytes)
			continue;
		dst->regs = kmemdup(src->regs, src->reg_bytes, GFP_KERNEL);
		if (!dst->regs)
			return -ENOMEM;
		dst->reg_words = src->reg_words;
		dst->reg_bytes = src->reg_bytes;
	}

	return 0;
}

/*
 * When several things end a job, the one with the highest number wins, whatever
 * came first.  A proved fault or an expired watchdog outranks a cancellation.  So
 * does an error of the core, but not a clean completion.
 */
static unsigned int rk_mpp_end_priority(enum rk_mpp_end_reason reason,
					int result)
{
	switch (reason) {
	case RK_MPP_END_IOMMU_FAULT:
		return 900;
	case RK_MPP_END_TIMEOUT:
		return 800;
	case RK_MPP_END_IRQ:
		return result ? 700 : 100;
	case RK_MPP_END_CCU_DEPENDENT_ABORT:
		return 650;
	case RK_MPP_END_REMOVE:
		return 600;
	case RK_MPP_END_SHUTDOWN:
		return 590;
	case RK_MPP_END_SESSION_CLOSE:
		return 500;
	case RK_MPP_END_SESSION_RESET:
		return 490;
	case RK_MPP_END_START_FAILURE:
		return 400;
	default:
		return 0;
	}
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_note_reason(struct rk_mpp_activation *activation,
			      enum rk_mpp_end_reason reason, int result)
{
	int previous = activation->outcome_result;

	if (activation->outcome_finalized || reason <= RK_MPP_END_NONE ||
	    reason >= RK_MPP_END_COUNT)
		return false;

	/* The same reason again: an error replaces success or a lesser error. */
	if (reason == activation->outcome_reason) {
		if (!previous || (result && result < previous))
			activation->outcome_result = result;
		return true;
	}

	if (rk_mpp_end_priority(reason, result) >
	    rk_mpp_end_priority(activation->outcome_reason, previous)) {
		activation->outcome_reason = reason;
		activation->outcome_result = result;
	}

	return true;
}

void rk_mpp_activation_init(struct rk_mpp_job *job)
{
	job->activation = &job->first_activation;
}

void rk_mpp_job_get(struct rk_mpp_job *job)
{
	refcount_inc(&job->refs);
}

/* Does a chain, a descriptor pool or the channel table still point to @job? */
static bool rk_mpp_job_is_referenced(const struct rk_mpp_job *job)
{
	return job->rkvenc2.dchs_active ||
	       job->rkvdec2.ccu || job->rkvdec2.hold.count ||
	       job->rkvdec2.hard.listed || job->rkvdec2.hard.has_desc;
}

static void rk_mpp_job_release(struct rk_mpp_job *job)
{
	u32 i;

	if (WARN_ON_ONCE(rk_mpp_job_hw(job)))
		return;
	if (WARN_ON_ONCE(rk_mpp_job_is_referenced(job)))
		return;

	for (i = 0; i < job->req_cnt; i++)
		kfree(job->reqs[i].payload);
	for (i = 0; i < job->reg_image.binding_count; i++)
		rk_mpp_import_put(job->reg_image.bindings[i].import);
	for (i = 0; i < RK_MPP_MAX_REGIONS; i++)
		kfree(job->reg_image.regions[i].regs);
	rk_mpp_reg_result_release(&job->reg_result);
	kfree(job->reg_image.bindings);
	rk_mpp_session_put(job->session);
	kfree(job);
}

void rk_mpp_job_put(struct rk_mpp_job *job)
{
	if (job && refcount_dec_and_test(&job->refs))
		rk_mpp_job_release(job);
}

/* Everything about a new job that does not depend on the session's state. */
void rk_mpp_job_init(struct rk_mpp_job *job,
		     struct rk_mpp_session *session)
{
	job->session = session;
	rk_mpp_activation_init(job);
	job->state = RK_MPP_JOB_STAGED;
	/* Zero is a valid register index, so "none" cannot be the kzalloc value. */
	job->reg_image.fail_index = -1;
	refcount_set(&job->refs, 1);
	spin_lock_init(&job->rkvenc2.slice_lock);
	INIT_KFIFO(job->rkvenc2.slice_fifo);
	INIT_LIST_HEAD(&job->link);
	INIT_LIST_HEAD(&job->session_link);
	INIT_LIST_HEAD(&job->sched_link);
	INIT_LIST_HEAD(&job->abort_link);
	INIT_LIST_HEAD(&job->rkvdec2.hard.node);
}

/* The core that @job was given to, or NULL.  The caller puts it. */
struct rk_mpp_hw *rk_mpp_job_get_hw(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw;

	guard(mutex)(&job->session->lock);
	hw = rk_mpp_job_hw(job);
	rk_mpp_hw_get(hw);

	return hw;
}

/* Give back the core that @job was given to.  It does not work on the job. */
void rk_mpp_job_drop_hw(struct rk_mpp_job *job)
{
	struct rk_mpp_hw *hw;

	scoped_guard(mutex, &job->session->lock)
		hw = xchg(&job->activation->selected_hw, NULL);
	rk_mpp_hw_put(hw);
}

/* Note one more thing that ends @job.  Return: false if the result is fixed */
bool rk_mpp_job_note_end_locked(struct rk_mpp_job *job,
				enum rk_mpp_end_reason reason, int result)
{
	lockdep_assert_held(&job->session->lock);

	return rk_mpp_activation_note_reason(job->activation, reason, result);
}

/*
 * True once a completer has fixed this job's result.  DONE is published only
 * after that completer has given back what the job held, so a job can be
 * finalized and not yet DONE.  It then has nothing left to cancel and accepts no
 * further terminal reason.
 */
bool rk_mpp_job_result_fixed_locked(struct rk_mpp_job *job)
{
	lockdep_assert_held(&job->session->lock);

	return job->activation->outcome_finalized;
}

/* Choose between @result and what was noted before, for good. */
VISIBLE_IF_KUNIT bool rk_mpp_job_fix_result(struct rk_mpp_job *job,
					    enum rk_mpp_end_reason reason,
					    int *result)
{
	guard(mutex)(&job->session->lock);
	if (!rk_mpp_job_note_end_locked(job, reason, *result))
		return false;
	job->activation->outcome_finalized = true;
	*result = job->activation->outcome_result;

	return true;
}

/**
 * rk_mpp_job_complete - the one way for a job to be done
 * @job: a job that no core works on; the caller is the only one to complete it
 * @reason: what ended it
 * @result: what userspace gets, unless something worse has been noted
 *
 * Fix the result, give back what the backend holds for the job and the core, and
 * only then publish DONE.
 */
void rk_mpp_job_complete(struct rk_mpp_job *job, enum rk_mpp_end_reason reason,
			 int result)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);
	u64 hw_elapsed_ns;

	rk_mpp_job_note_hw_done(job);
	hw_elapsed_ns = job->hw_elapsed_ns;
	rk_mpp_job_record_hw_stats(job);
	if (WARN_ON_ONCE(!rk_mpp_job_fix_result(job, reason, &result)))
		return;
	if (hw && hw->ops->release)
		hw->ops->release(job);
	/*
	 * Record DONE while the job still has its core; without one, the event
	 * could not name it.
	 */
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_DONE, result, 0,
				hw_elapsed_ns);
	rk_mpp_job_drop_hw(job);
	scoped_guard(mutex, &session->lock) {
		job->result = result;
		job->state = RK_MPP_JOB_DONE;
	}
	atomic_inc(&session->srv->counters.completed_job_count);
	if (result)
		atomic_inc(&session->srv->counters.failed_job_count);
	rk_mpp_session_poll_notify(session);
	schedule_work(&session->srv->sched_work);
}
