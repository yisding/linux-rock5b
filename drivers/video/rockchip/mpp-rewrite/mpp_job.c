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
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvenc2_dchs.h"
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

bool
rk_mpp_transition_yields_to_fault(enum rk_mpp_activation_transition_reason reason)
{
	return reason == RK_MPP_TRANSITION_IRQ ||
	       reason == RK_MPP_TRANSITION_CCU_DONE ||
	       reason == RK_MPP_TRANSITION_TIMEOUT;
}

static bool
rk_mpp_transition_reason_valid(enum rk_mpp_activation_transition_reason reason)
{
	return reason > RK_MPP_TRANSITION_NONE &&
	       reason < RK_MPP_TRANSITION_COUNT &&
	       reason != RK_MPP_TRANSITION_RETRY_REPLACED;
}

/*
 * Result arbitration is independent of arrival order.  A proved DMA fault or
 * watchdog expiry outranks administrative cancellation; an observed backend
 * error outranks cancellation too, while a clean IRQ/CCU completion does not.
 * Equal classes fall back to the stable reason number so A+B and B+A choose
 * exactly the same result.
 */
static unsigned int
rk_mpp_transition_priority(enum rk_mpp_activation_transition_reason reason,
			   int result)
{
	switch (reason) {
	case RK_MPP_TRANSITION_IOMMU_FAULT:
		return 900;
	case RK_MPP_TRANSITION_TIMEOUT:
		return 800;
	case RK_MPP_TRANSITION_IRQ:
	case RK_MPP_TRANSITION_CCU_DONE:
		return result ? 700 : 100;
	case RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT:
		return 650;
	case RK_MPP_TRANSITION_REMOVE:
		return 600;
	case RK_MPP_TRANSITION_SHUTDOWN:
		return 590;
	case RK_MPP_TRANSITION_SESSION_CLOSE:
		return 500;
	case RK_MPP_TRANSITION_SESSION_RESET:
		return 490;
	case RK_MPP_TRANSITION_START_FAILURE:
		return 400;
	default:
		return 0;
	}
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_note_reason(struct rk_mpp_activation *activation,
			      enum rk_mpp_activation_transition_reason reason,
			      int result)
{
	enum rk_mpp_activation_transition_reason winner =
		activation->outcome_reason;
	int previous = activation->outcome_result;
	unsigned int old_priority;
	unsigned int new_priority;

	if (activation->outcome_finalized ||
	    !rk_mpp_transition_reason_valid(reason))
		return false;

	/* The same reason again: an error replaces success or a lesser error. */
	if (reason == winner) {
		if (!previous || (result && result < previous))
			activation->outcome_result = result;
		return true;
	}

	old_priority = rk_mpp_transition_priority(winner, previous);
	new_priority = rk_mpp_transition_priority(reason, result);
	if (new_priority > old_priority ||
	    (new_priority == old_priority && reason > winner)) {
		activation->outcome_reason = reason;
		activation->outcome_result = result;
	}

	return true;
}

void rk_mpp_job_get(struct rk_mpp_job *job)
{
	refcount_inc(&job->refs);
}

VISIBLE_IF_KUNIT void rk_mpp_job_release_activation_storage(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation, *tmp;

	list_for_each_entry(activation, &job->activations, job_link) {
		if (WARN_ON_ONCE(!rk_mpp_activation_refs_released(activation)))
			return;
	}
	WRITE_ONCE(job->current_activation, NULL);
	list_for_each_entry_safe(activation, tmp, &job->activations,
				 job_link) {
		if (WARN_ON_ONCE(!refcount_dec_and_test(&activation->refs)))
			return;
		list_del_init(&activation->job_link);
		if (activation != &job->activation_storage)
			kfree(activation);
	}
}

static void rk_mpp_job_release(struct rk_mpp_job *job)
{
	u32 i;

	if (WARN_ON_ONCE(!rk_mpp_job_activation_storage_released(job)))
		return;
	if (WARN_ON_ONCE(!rk_mpp_job_activation_hardware_released(job)))
		return;

	for (i = 0; i < job->req_cnt; i++)
		kfree(job->reqs[i].payload);
	for (i = 0; i < job->reg_image.binding_count; i++)
		rk_mpp_import_put(job->reg_image.bindings[i].import);
	WARN_ON_ONCE(rk_mpp_rkvdec2_job_has_live_leases(job));
	rk_mpp_rkvdec2_release_link_table(job);
	rk_mpp_job_release_activation_storage(job);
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
	spin_lock_init(&job->rkvenc_slice_lock);
	INIT_KFIFO(job->rkvenc_slice_fifo);
	INIT_LIST_HEAD(&job->link);
	INIT_LIST_HEAD(&job->session_link);
	INIT_LIST_HEAD(&job->sched_link);
	INIT_LIST_HEAD(&job->abort_link);
	INIT_LIST_HEAD(&job->rkvdec_ccu_node);
}

static void rk_mpp_job_publish_outcome_locked(struct rk_mpp_job *job,
					      int result)
{
	lockdep_assert_held(&job->session->lock);

	job->result = result;
	job->state = RK_MPP_JOB_DONE;
}

static void rk_mpp_job_publish_outcome(struct rk_mpp_job *job, int result)
{
	struct rk_mpp_session *session = job->session;

	mutex_lock(&session->lock);
	rk_mpp_job_publish_outcome_locked(job, result);
	mutex_unlock(&session->lock);
}

bool
rk_mpp_job_note_terminal_reason_locked(struct rk_mpp_job *job,
				       enum rk_mpp_activation_transition_reason reason,
				       int result)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);

	lockdep_assert_held(&job->session->lock);
	if (!activation || activation->job != job)
		return false;

	return rk_mpp_activation_note_reason(activation, reason, result);
}

/*
 * True once a completer has fixed this job's result.  DONE is published only
 * after that completer has drained the activation, so a job can be finalized
 * and not yet DONE.  It then has nothing left to cancel and accepts no
 * further terminal reason.
 */
bool rk_mpp_job_outcome_finalized_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);

	lockdep_assert_held(&job->session->lock);

	return activation && activation->job == job &&
	       activation->outcome_finalized;
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_finalize_result(struct rk_mpp_job *job, int result,
				  int *final_result)
{
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);
	struct rk_mpp_session *session = job->session;
	enum rk_mpp_activation_transition_reason reason;
	bool finalized = false;

	if (!activation || activation->job != job || !final_result)
		return false;
	mutex_lock(&session->lock);
	if (activation->outcome_finalized)
		goto unlock;
	reason = rk_mpp_transition_reason_valid(activation->transition_reason) ?
		 activation->transition_reason : RK_MPP_TRANSITION_START_FAILURE;
	if (!rk_mpp_job_note_terminal_reason_locked(job, reason, result))
		goto unlock;
	activation->outcome_finalized = true;
	*final_result = activation->outcome_result;
	finalized = true;
unlock:
	mutex_unlock(&session->lock);

	return finalized;
}

static bool
rk_mpp_activation_drain_resources(struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job = activation ? activation->job : NULL;

	if (!job || activation != READ_ONCE(job->current_activation))
		return false;
	if (activation->resource_state !=
			RK_MPP_ACTIVATION_RESOURCES_PRISTINE &&
	    activation->resource_state != RK_MPP_ACTIVATION_RESOURCES_OWNED)
		return false;

	rk_mpp_rkvenc2_dchs_release(job);
	rk_mpp_rkvdec2_release_link_table(job);
	if (WARN_ON_ONCE(rk_mpp_rkvdec2_job_has_live_leases(job)) ||
	    WARN_ON_ONCE(rk_mpp_job_resources(job)->rkvenc_dchs_active))
		return false;
	memset(&activation->resources, 0, sizeof(activation->resources));
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_DRAINED;

	return true;
}

/*
 * Sole successful terminal tail.  It fixes the result first, drains every
 * activation-owned backend lease, releases the exact selected-core and
 * dispatch identities, and only then publishes DONE.  Quarantine never calls
 * this function, so it cannot accidentally report a leak-free completion.
 */
bool rk_mpp_job_complete(struct rk_mpp_job *job, int result)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_activation *activation =
		READ_ONCE(job->current_activation);
	u64 hw_elapsed_ns;
	int final_result;

	rk_mpp_job_note_hw_done(job);
	hw_elapsed_ns = rk_mpp_job_resources(job)->hw_elapsed_ns;
	rk_mpp_job_record_hw_stats(job);
	if (WARN_ON_ONCE(!rk_mpp_activation_finalize_result(job, result,
							    &final_result)))
		return false;
	if (WARN_ON_ONCE(!rk_mpp_activation_drain_resources(activation)))
		return false;
	/*
	 * Record DONE while the activation still holds its core: releasing it
	 * clears selected_hw and drops the core reference, after which the
	 * event could name no core.
	 */
	rk_mpp_debug_record_job(job, RK_MPP_DEBUG_DONE, final_result, 0,
				hw_elapsed_ns);
	if (WARN_ON_ONCE(!rk_mpp_activation_release_selected_hw(activation)))
		return false;
	rk_mpp_job_publish_outcome(job, final_result);
	atomic_inc(&session->srv->completed_job_count);
	if (final_result)
		atomic_inc(&session->srv->failed_job_count);
	rk_mpp_session_poll_notify(session);
	schedule_work(&session->srv->sched_work);

	return true;
}
