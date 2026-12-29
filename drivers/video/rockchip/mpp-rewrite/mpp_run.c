// SPDX-License-Identifier: GPL-2.0-only
/*
 * The job a core is running: installing it, the watchdog, and every way it can end.
 *
 * Locking: run_lock serialises start and end; hw->lock covers what interrupts read.
 * Does not: contain anything specific to one codec.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_irq.h"
#include "mpp_job.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvenc2_dchs.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_slot.h"
#include "mpp_topology.h"

#define RK_MPP_WORK_TIMEOUT_MS		500

/*
 * Bound on how long a session close or reset lets an in-flight frame retire
 * before it resets the core.  It exceeds the watchdog window, so a wedged
 * frame is recovered and accounted by the watchdog, not by this wait.
 */
#define RK_MPP_ABORT_FRAME_WAIT_MS	(2 * RK_MPP_WORK_TIMEOUT_MS)

static struct rk_mpp_job *
rk_mpp_activation_job(const struct rk_mpp_activation *activation)
{
	return activation ? activation->job : NULL;
}

/*
 * Phase-3 activation slot owner. Callers retain the existing hw->lock,
 * run_lock, job-reference, timeout, IRQ-status, and fault-state ordering.
 * The active and timeout slots name exact activation records while each
 * existing reference continues to pin the containing job; when both slots
 * name the same record, they own two independent job references. Hard-CCU
 * retry publishes a fresh record and retains every predecessor until final
 * job release, so a detached timeout never observes reused storage. A claim
 * token owns the active slot's transferred job reference until exact restore,
 * proof-backed retirement, or fail-closed quarantine. The common completion
 * tail drains activation resources and closes reason arbitration before
 * publishing the logical job result.
 */
struct rk_mpp_activation *
rk_mpp_hw_active_activation_locked(const struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->slot->lock);

	return hw->slot->active.activation;
}

struct rk_mpp_job *
rk_mpp_hw_active_job_locked(const struct rk_mpp_hw *hw)
{
	return rk_mpp_activation_job(rk_mpp_hw_active_activation_locked(hw));
}

u64 rk_mpp_hw_active_generation_locked(const struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation *activation;

	lockdep_assert_held(&hw->slot->lock);
	activation = rk_mpp_hw_active_activation_locked(hw);

	if (!activation)
		return 0;
	if (WARN_ON_ONCE(hw->slot->active.generation != activation->generation))
		return 0;

	return hw->slot->active.generation;
}

static u64 rk_mpp_hw_advance_active_generation_locked(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->slot->lock);

	hw->slot->last_generation++;
	if (!hw->slot->last_generation)
		hw->slot->last_generation++;

	return hw->slot->last_generation;
}

void
rk_mpp_activation_storage_init(struct rk_mpp_activation *activation,
			       struct rk_mpp_job *job)
{
	refcount_set(&activation->refs, 1);
	INIT_LIST_HEAD(&activation->job_link);
	INIT_LIST_HEAD(&activation->quarantine_link);
	activation->job = job;
	activation->selected_hw = NULL;
	activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_PRISTINE;
	activation->transition_reason = RK_MPP_END_NONE;
	activation->outcome_reason = RK_MPP_END_NONE;
	activation->outcome_result = 0;
	activation->outcome_finalized = false;
	activation->generation = 0;
	activation->watchdog_deadline = 0;
	activation->watchdog_deadline_valid = false;
	memset(&activation->closure, 0, sizeof(activation->closure));
	memset(&activation->resources, 0, sizeof(activation->resources));
}

bool
rk_mpp_activation_closure_pristine(const struct rk_mpp_activation *activation)
{
	return activation &&
	       !memchr_inv(&activation->closure, 0,
			    sizeof(activation->closure));
}

static bool
rk_mpp_activation_observation_pristine(const struct rk_mpp_activation *activation)
{
	return activation->closure.observation.kind ==
		       RK_MPP_ACTIVATION_OBSERVATION_NONE &&
	       !activation->closure.observation.hw_status &&
	       !activation->closure.observation.bus_idle_status &&
	       !activation->closure.observation.bus_idle_checked &&
	       !activation->closure.observation.valid;
}

static bool
rk_mpp_activation_observation_matches(const struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job = activation->job;

	if (!activation->closure.observation.valid)
		return false;

	switch (activation->closure.observation.kind) {
	case RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED:
		return activation->transition_reason ==
			       RK_MPP_END_START_FAILURE &&
		       !activation->closure.observation.hw_status &&
		       !activation->closure.observation.bus_idle_status &&
		       !activation->closure.observation.bus_idle_checked;
	case RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED:
		if (activation->transition_reason != RK_MPP_END_IRQ ||
		    !activation->closure.observation.hw_status || !job)
			return false;
		if (job->client_type == RK_MPP_DEVICE_RKVDEC)
			return activation->closure.observation.bus_idle_checked ||
			       activation->closure.observation.bus_idle_status ==
				       -EOPNOTSUPP;
		return !activation->closure.observation.bus_idle_checked &&
		       !activation->closure.observation.bus_idle_status;
	case RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED:
		return activation->transition_reason ==
			       RK_MPP_END_CCU_DONE &&
		       activation->closure.observation.hw_status && job &&
		       job->client_type == RK_MPP_DEVICE_RKVDEC &&
		       (activation->closure.observation.bus_idle_checked ||
			activation->closure.observation.bus_idle_status ==
				-EOPNOTSUPP);
	default:
		return false;
	}
}

void rk_mpp_activation_init(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation = &job->first_activation;

	INIT_LIST_HEAD(&job->activations);
	rk_mpp_activation_storage_init(activation, job);
	list_add_tail(&activation->job_link, &job->activations);
	WRITE_ONCE(job->activation, activation);
}

static bool
rk_mpp_activation_retirement_released(const struct rk_mpp_activation *activation)
{
	if (activation->slot_state == RK_MPP_ACTIVATION_UNINSTALLED)
		return activation->transition_reason == RK_MPP_END_NONE &&
		       rk_mpp_activation_closure_pristine(activation);
	if (activation->slot_state == RK_MPP_ACTIVATION_SUPERSEDED)
		return activation->transition_reason ==
			       RK_MPP_END_RETRY_REPLACED &&
		       activation->closure.state ==
			       RK_MPP_ACTIVATION_CLOSURE_RETIRED &&
		       rk_mpp_activation_observation_pristine(activation) &&
		       activation->closure.group.valid &&
		       !activation->closure.group.status &&
		       activation->closure.group.result.quiesced &&
		       activation->closure.core.valid;
	if (activation->slot_state != RK_MPP_ACTIVATION_RETIRED ||
	    activation->transition_reason <= RK_MPP_END_NONE ||
	    activation->transition_reason >= RK_MPP_END_RETRY_REPLACED ||
	    activation->closure.state != RK_MPP_ACTIVATION_CLOSURE_RETIRED)
		return false;
	if (activation->closure.observation.valid)
		return activation->closure.terminal_scope ==
			       RK_MPP_ACTIVATION_RETIREMENT_NONE &&
		       !activation->closure.group.valid &&
		       !activation->closure.core.valid &&
		       !activation->closure.terminal.valid &&
		       rk_mpp_activation_observation_matches(activation);

	return rk_mpp_activation_observation_pristine(activation) &&
	       ((activation->closure.terminal_scope ==
		 RK_MPP_ACTIVATION_RETIREMENT_CORE &&
		 activation->closure.terminal.valid &&
		 !activation->closure.terminal.status &&
		 activation->closure.terminal.result.quiesced) ||
		(activation->closure.terminal_scope ==
		 RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP &&
		 activation->closure.group.valid &&
		 !activation->closure.group.status &&
		 activation->closure.group.result.quiesced &&
		 activation->closure.core.valid));
}

static bool
rk_mpp_activation_resources_released(const struct rk_mpp_activation *activation)
{
	if (!activation ||
	    memchr_inv(&activation->resources, 0,
		       sizeof(activation->resources)))
		return false;

	return activation->resource_state ==
			RK_MPP_ACTIVATION_RESOURCES_PRISTINE ||
	       activation->resource_state ==
			RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF ||
	       activation->resource_state ==
			RK_MPP_ACTIVATION_RESOURCES_DRAINED;
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_storage_released(const struct rk_mpp_activation *activation)
{
	return rk_mpp_activation_refs_released(activation) &&
	       !activation->selected_hw &&
	       rk_mpp_activation_retirement_released(activation) &&
	       rk_mpp_activation_resources_released(activation);
}

bool rk_mpp_job_activation_storage_released(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;

	list_for_each_entry(activation, &job->activations, job_link) {
		if (!rk_mpp_activation_storage_released(activation))
			return false;
	}

	return true;
}

bool rk_mpp_job_activation_hardware_released(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;

	list_for_each_entry(activation, &job->activations, job_link) {
		if (activation->selected_hw)
			return false;
	}

	return true;
}

u64
rk_mpp_activation_install_locked(struct rk_mpp_hw *hw,
				 struct rk_mpp_activation *activation)
{
	u64 generation;

	lockdep_assert_held(&hw->slot->lock);
	if (!activation || !activation->job || activation->selected_hw != hw ||
	    activation->slot_state != RK_MPP_ACTIVATION_UNINSTALLED ||
	    activation->resource_state !=
	    RK_MPP_ACTIVATION_RESOURCES_PRISTINE ||
	    activation->transition_reason != RK_MPP_END_NONE ||
	    activation->generation || activation->watchdog_deadline ||
	    activation->watchdog_deadline_valid ||
	    !rk_mpp_activation_closure_pristine(activation))
		return 0;

	generation = rk_mpp_hw_advance_active_generation_locked(hw);
	activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_OWNED;
	activation->transition_reason = RK_MPP_END_NONE;
	activation->generation = generation;
	activation->watchdog_deadline = 0;
	activation->watchdog_deadline_valid = false;

	return generation;
}

VISIBLE_IF_KUNIT u64 rk_mpp_hw_install_active_locked(struct rk_mpp_hw *hw,
						     struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation = job->activation;
	u64 generation;

	lockdep_assert_held(&hw->slot->lock);
	if (!rk_mpp_activation_ref_empty(&hw->slot->active))
		return 0;
	if (!activation || activation->job != job)
		return 0;

	generation = rk_mpp_activation_install_locked(hw, activation);
	if (!generation)
		return 0;
	if (!rk_mpp_activation_ref_get(&hw->slot->active, activation)) {
		activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
		activation->resource_state =
			RK_MPP_ACTIVATION_RESOURCES_PRISTINE;
		activation->transition_reason = RK_MPP_END_NONE;
		activation->generation = 0;
		activation->watchdog_deadline = 0;
		activation->watchdog_deadline_valid = false;
		return 0;
	}

	return generation;
}

VISIBLE_IF_KUNIT struct rk_mpp_activation *
rk_mpp_hw_claim_active_locked(struct rk_mpp_hw *hw,
			      struct rk_mpp_activation *match, u64 generation,
			      enum rk_mpp_end_reason reason,
			      struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;

	lockdep_assert_held(&hw->slot->lock);
	if (!token || !rk_mpp_activation_ref_empty(&token->ref) || token->reason)
		return NULL;
	if (reason <= RK_MPP_END_NONE || reason >= RK_MPP_END_COUNT ||
	    reason == RK_MPP_END_RETRY_REPLACED)
		return NULL;

	activation = hw->slot->active.activation;
	if (!activation || !activation->job ||
	    activation->job->activation != activation ||
	    hw->slot->active.generation != activation->generation ||
	    (match && activation != match) ||
	    (generation && hw->slot->active.generation != generation) ||
	    (hw->slot->fault_pending &&
	     rk_mpp_transition_yields_to_fault(reason)))
		return NULL;
	if (WARN_ON_ONCE(activation->slot_state != RK_MPP_ACTIVATION_SLOTTED ||
			 activation->outcome_finalized ||
			 activation->transition_reason != RK_MPP_END_NONE))
		return NULL;

	if (!rk_mpp_activation_ref_move(&token->ref, &hw->slot->active))
		return NULL;
	activation->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	activation->transition_reason = reason;
	token->reason = reason;

	return activation;
}

VISIBLE_IF_KUNIT bool rk_mpp_hw_restore_active_locked(struct rk_mpp_hw *hw,
						      struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;

	lockdep_assert_held(&hw->slot->lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	if (WARN_ON_ONCE(activation &&
			 (!activation->job ||
			  activation->job->activation != activation ||
			  list_empty(&activation->job_link))))
		return false;

	if (!rk_mpp_activation_ref_empty(&hw->slot->active))
		return false;
	if (WARN_ON_ONCE(!activation ||
			 activation->slot_state != RK_MPP_ACTIVATION_CLAIMED ||
			 activation->transition_reason != token->reason ||
			 activation->generation != token->ref.generation ||
			 token->reason == RK_MPP_END_NONE))
		return false;

	if (!rk_mpp_activation_ref_move(&hw->slot->active, &token->ref))
		return false;
	activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	activation->transition_reason = RK_MPP_END_NONE;
	token->reason = RK_MPP_END_NONE;

	return true;
}

/*
 * Session close and RESET_SESSION cancel a healthy frame for administrative
 * reasons.  Preempting it means pulsing the reset lines of an engine that is
 * still issuing bus transactions: this driver runs no engine-level stop in
 * front of the pulse (the vendor has one for RKVENC2 and RKVDEC2), and nothing
 * idles the core's bus port around it.  On
 * a core whose pulse cannot be proven to retire DMA the reset also ends in
 * terminal isolation, which costs every user that engine until reboot.  Such
 * an abort therefore lets the frame retire by itself first, on every core, so
 * that only a frame which is already overdue is ever reset.  A core that is
 * already offline or quarantined has nothing left to preserve.
 */
VISIBLE_IF_KUNIT bool
rk_mpp_hw_abort_defers_to_frame(const struct rk_mpp_hw *hw,
				enum rk_mpp_end_reason reason)
{
	if (reason != RK_MPP_END_SESSION_CLOSE &&
	    reason != RK_MPP_END_SESSION_RESET)
		return false;

	return rk_mpp_hw_usable(hw);
}

bool rk_mpp_hw_is_idle(struct rk_mpp_hw *hw)
{
	unsigned long flags;
	bool idle;

	spin_lock_irqsave(&hw->slot->lock, flags);
	idle = !rk_mpp_hw_active_job_locked(hw) &&
	       !hw->slot->fault_pending;
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return idle;
}

void rk_mpp_hw_get_activity(struct rk_mpp_hw *hw,
			    struct rk_mpp_hw_activity *activity)
{
	struct rk_mpp_job *job;

	*activity = (struct rk_mpp_hw_activity) {
		.client_type = RK_MPP_DEVICE_BUTT,
	};

	guard(spinlock_irqsave)(&hw->slot->lock);
	activity->irq_status = hw->io.irq_status;
	job = rk_mpp_hw_active_job_locked(hw);
	if (!job)
		return;
	activity->session_id = job->session->id;
	activity->job_id = job->id;
	activity->client_type = job->client_type;
	activity->start_ns = rk_mpp_job_resources(job)->hw_start_ns;
}

bool
rk_mpp_activation_ref_empty(const struct rk_mpp_activation_ref *ref)
{
	return ref && !ref->activation && !ref->generation;
}

bool
rk_mpp_activation_ref_valid(const struct rk_mpp_activation_ref *ref)
{
	return ref && ref->activation && ref->generation &&
	       ref->activation->job;
}

bool
rk_mpp_activation_ref_get(struct rk_mpp_activation_ref *ref,
			  struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job;

	if (!rk_mpp_activation_ref_empty(ref) || !activation ||
	    !activation->generation)
		return false;
	job = activation->job;
	if (!job || !refcount_inc_not_zero(&activation->refs))
		return false;
	rk_mpp_job_get(job);
	ref->activation = activation;
	ref->generation = activation->generation;

	return true;
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_ref_clone(struct rk_mpp_activation_ref *dst,
			    const struct rk_mpp_activation_ref *src)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	if (!rk_mpp_activation_ref_empty(dst) ||
	    !rk_mpp_activation_ref_valid(src))
		return false;
	activation = src->activation;
	job = activation->job;
	if (src->generation != activation->generation ||
	    !refcount_inc_not_zero(&activation->refs))
		return false;
	rk_mpp_job_get(job);
	*dst = *src;

	return true;
}

bool
rk_mpp_activation_ref_move(struct rk_mpp_activation_ref *dst,
			   struct rk_mpp_activation_ref *src)
{
	if (!rk_mpp_activation_ref_empty(dst) ||
	    !rk_mpp_activation_ref_valid(src))
		return false;
	*dst = *src;
	memset(src, 0, sizeof(*src));

	return true;
}

/*
 * Dropping a reference never frees the activation: every attempt stays on its
 * job's list until the job is released, so the paired job reference dropped
 * last here is what keeps it alive.
 */
bool rk_mpp_activation_ref_put(struct rk_mpp_activation_ref *ref)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	if (!rk_mpp_activation_ref_valid(ref))
		return false;
	activation = ref->activation;
	job = activation->job;
	WARN_ON_ONCE(ref->generation != activation->generation);
	if (refcount_read(&activation->refs) <= 1)
		return false;
	if (WARN_ON_ONCE(!refcount_dec_not_one(&activation->refs)))
		return false;
	memset(ref, 0, sizeof(*ref));
	rk_mpp_job_put(job);

	return true;
}

bool
rk_mpp_activation_refs_released(const struct rk_mpp_activation *activation)
{
	return activation && refcount_read(&activation->refs) == 1;
}

struct rk_mpp_hw *rk_mpp_job_get_hw(struct rk_mpp_job *job)
{
	struct rk_mpp_session *session = job->session;
	struct rk_mpp_hw *hw;

	mutex_lock(&session->lock);
	hw = rk_mpp_job_hw(job);
	rk_mpp_hw_get(hw);
	mutex_unlock(&session->lock);

	return hw;
}

static bool
rk_mpp_activation_selected_hw_releasable_locked(struct rk_mpp_activation *activation,
						struct rk_mpp_hw *expected_hw)
{
	struct rk_mpp_job *job = activation ? activation->job : NULL;
	struct rk_mpp_activation *selected_activation;
	struct rk_mpp_hw *selected;

	if (!job)
		return false;
	lockdep_assert_held(&job->session->lock);
	if (list_empty(&activation->job_link))
		return false;
	selected_activation = READ_ONCE(job->activation);
	selected = activation->selected_hw;
	if (expected_hw && selected != expected_hw)
		return false;

	if (activation == selected_activation) {
		if (activation->slot_state == RK_MPP_ACTIVATION_UNINSTALLED)
			return activation->transition_reason ==
				       RK_MPP_END_NONE &&
			       !activation->generation &&
			       !activation->watchdog_deadline &&
			       !activation->watchdog_deadline_valid &&
			       rk_mpp_activation_closure_pristine(activation);
		return activation->slot_state == RK_MPP_ACTIVATION_RETIRED &&
		       rk_mpp_activation_retirement_released(activation);
	}

	if (activation->slot_state != RK_MPP_ACTIVATION_SUPERSEDED ||
	    !rk_mpp_activation_retirement_released(activation) ||
	    !selected_activation || selected_activation->job != job ||
	    list_empty(&selected_activation->job_link) ||
	    selected_activation->slot_state != RK_MPP_ACTIVATION_SLOTTED ||
	    selected_activation->transition_reason != RK_MPP_END_NONE ||
	    selected_activation->generation <= activation->generation ||
	    !selected_activation->selected_hw)
		return false;
	if (selected && selected_activation->selected_hw != selected)
		return false;

	return true;
}

bool
rk_mpp_activation_take_selected_hw_locked(struct rk_mpp_activation *activation,
					  struct rk_mpp_hw *expected_hw,
					  struct rk_mpp_hw **selected_hw)
{
	if (!selected_hw)
		return false;
	*selected_hw = NULL;
	if (!rk_mpp_activation_selected_hw_releasable_locked(activation,
							     expected_hw))
		return false;
	if (!activation->selected_hw)
		return !expected_hw;
	*selected_hw = xchg(&activation->selected_hw, NULL);

	return true;
}

bool
rk_mpp_activation_release_selected_hw(struct rk_mpp_activation *activation)
{
	struct rk_mpp_job *job = activation ? activation->job : NULL;
	struct rk_mpp_hw *hw;
	bool released;

	if (!job)
		return false;
	mutex_lock(&job->session->lock);
	released = rk_mpp_activation_take_selected_hw_locked(activation, NULL,
							     &hw);
	mutex_unlock(&job->session->lock);
	if (released && hw)
		rk_mpp_hw_put(hw);

	return released;
}

/*
 * Give back the core that @job was given to.  Return: false, and nothing
 * happens, while the core may still be working on the job.
 */
bool rk_mpp_job_drop_hw(struct rk_mpp_job *job)
{
	return rk_mpp_activation_release_selected_hw(READ_ONCE(job->activation));
}

/* Stop the core running @job, the way this kind of core needs it. */
static int
rk_mpp_hw_stop_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		   struct rk_mpp_cluster_recovery_result *result)
{
	lockdep_assert_held(&hw->run_lock);
	if (hw->ops->stop)
		return hw->ops->stop(hw, job, result);

	return rk_mpp_hw_stop_and_recover(hw, job, result);
}

int rk_mpp_hw_begin_active_job(struct rk_mpp_hw *hw,
			       struct rk_mpp_job *job,
			       u64 *generation)
{
	unsigned long flags;
	u64 installed_generation = 0;
	int ret = 0;

	lockdep_assert_held(&hw->run_lock);

	if (!rk_mpp_hw_ccu_online(job->session->srv, hw))
		return -ENODEV;

	spin_lock_irqsave(&hw->slot->lock, flags);
	if (!rk_mpp_hw_usable(hw)) {
		ret = -ENODEV;
	} else if (READ_ONCE(job->canceled)) {
		ret = -ECANCELED;
	} else if (rk_mpp_hw_active_job_locked(hw)) {
		ret = -EBUSY;
	} else if (hw->slot->fault_pending) {
		/*
		 * A provider fault worker owns the idle-looking slot until it
		 * has reset the engine and refreshed the IOMMU.  Admitting a
		 * replacement here could refresh translations under live DMA.
		 */
		ret = -EBUSY;
	} else {
		installed_generation =
			rk_mpp_hw_install_active_locked(hw, job);
		if (!installed_generation) {
			ret = -EINVAL;
		} else {
			hw->slot->fault_pending = false;
			hw->slot->fault_generation = 0;
			rk_mpp_hw_clear_irq_record_locked(hw);
		}
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	if (generation)
		*generation = installed_generation;

	return ret;
}

static struct rk_mpp_job *
rk_mpp_activation_claim_job(const struct rk_mpp_activation_claim_token *token)
{
	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return NULL;

	return token->ref.activation->job;
}

bool
rk_mpp_activation_claim_put(struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	if (!token || !rk_mpp_activation_ref_valid(&token->ref))
		return false;
	activation = token->ref.activation;
	job = rk_mpp_activation_claim_job(token);
	if (!job || activation->generation != token->ref.generation ||
	    activation->transition_reason != token->reason ||
	    !rk_mpp_activation_retirement_released(activation))
		return false;

	if (!rk_mpp_activation_ref_put(&token->ref))
		return false;
	token->reason = RK_MPP_END_NONE;

	return true;
}

bool
rk_mpp_activation_complete_claim(struct rk_mpp_job *job,
				 struct rk_mpp_activation_claim_token *token,
				 int result)
{
	if (!job || job != rk_mpp_activation_claim_job(token) ||
	    !rk_mpp_activation_retirement_released(token->ref.activation))
		return false;
	if (!rk_mpp_job_complete(job, result))
		return false;

	return rk_mpp_activation_claim_put(token);
}

static bool
rk_mpp_activation_finish_terminal_locked(struct rk_mpp_hw *hw,
					 struct rk_mpp_hw *ccu,
	struct rk_mpp_activation_claim_token *token, int core_status,
	const struct rk_mpp_cluster_recovery_result *core, int group_status,
	const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	bool group_scope = !!group;

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->slot->lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref) || !core)
		return false;
	activation = token->ref.activation;
	job = activation->job;
	if (!job || activation != READ_ONCE(job->activation) ||
	    activation->selected_hw != hw || list_empty(&activation->job_link) ||
	    activation->generation != token->ref.generation ||
	    activation->transition_reason != token->reason ||
	    activation->slot_state != RK_MPP_ACTIVATION_CLAIMED ||
	    !rk_mpp_activation_closure_pristine(activation) ||
	    !rk_mpp_activation_ref_empty(&hw->slot->active))
		return false;
	if (group_scope) {
		if (!ccu || group_status || !group->quiesced ||
		    rk_mpp_job_resources(job)->rkvdec_ccu != ccu ||
		    READ_ONCE(hw->admit.cluster) !=
		    READ_ONCE(ccu->admit.cluster))
			return false;
		lockdep_assert_held(&ccu->ccu_recovery_lock);
		activation->closure.group.result = *group;
		activation->closure.group.status = group_status;
		activation->closure.group.valid = true;
		activation->closure.core.result = *core;
		activation->closure.core.status = core_status;
		activation->closure.core.valid = true;
		activation->closure.terminal_scope =
			RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP;
	} else {
		if (core_status || !core->quiesced)
			return false;
		activation->closure.terminal.result = *core;
		activation->closure.terminal.status = core_status;
		activation->closure.terminal.valid = true;
		activation->closure.terminal_scope =
			RK_MPP_ACTIVATION_RETIREMENT_CORE;
	}
	activation->closure.state = RK_MPP_ACTIVATION_CLOSURE_RETIRED;
	activation->slot_state = RK_MPP_ACTIVATION_RETIRED;

	return true;
}

bool
rk_mpp_activation_finish_terminal(struct rk_mpp_hw *hw,
				  struct rk_mpp_hw *ccu,
				  struct rk_mpp_activation_claim_token *token,
				  int core_status,
				  const struct rk_mpp_cluster_recovery_result *core,
				  int group_status,
				  const struct rk_mpp_cluster_recovery_result *group)
{
	unsigned long flags;
	bool finished;

	lockdep_assert_held(&hw->run_lock);
	spin_lock_irqsave(&hw->slot->lock, flags);
	finished = rk_mpp_activation_finish_terminal_locked(hw, ccu, token,
							    core_status, core,
							    group_status, group);
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return finished;
}

static bool
rk_mpp_activation_finish_observed_terminal_locked(struct rk_mpp_hw *hw,
						  struct rk_mpp_hw *ccu,
						  struct rk_mpp_activation_claim_token *token,
						  enum rk_mpp_activation_terminal_observation
						  observation,
						  u32 hw_status,
						  bool bus_idle_checked,
						  int bus_idle_status)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->slot->lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref) ||
	    observation <= RK_MPP_ACTIVATION_OBSERVATION_NONE ||
	    observation >= RK_MPP_ACTIVATION_OBSERVATION_COUNT)
		return false;
	activation = token->ref.activation;
	job = activation->job;
	if (!job || activation != READ_ONCE(job->activation) ||
	    activation->selected_hw != hw || list_empty(&activation->job_link) ||
	    activation->generation != token->ref.generation ||
	    activation->transition_reason != token->reason ||
	    activation->slot_state != RK_MPP_ACTIVATION_CLAIMED ||
	    !rk_mpp_activation_closure_pristine(activation) ||
	    !rk_mpp_activation_ref_empty(&hw->slot->active))
		return false;

	switch (observation) {
	case RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED:
		if (token->reason != RK_MPP_END_START_FAILURE || ccu ||
		    hw_status || bus_idle_checked || bus_idle_status)
			return false;
		break;
	case RK_MPP_ACTIVATION_OBSERVATION_IRQ_ACCEPTED:
		if (token->reason != RK_MPP_END_IRQ || ccu || !hw_status)
			return false;
		if (job->client_type == RK_MPP_DEVICE_RKVDEC) {
			if (!bus_idle_checked && bus_idle_status != -EOPNOTSUPP)
				return false;
		} else if (bus_idle_checked || bus_idle_status) {
			return false;
		}
		break;
	case RK_MPP_ACTIVATION_OBSERVATION_CCU_DONE_ACCEPTED:
		if (token->reason != RK_MPP_END_CCU_DONE || !hw_status ||
		    !ccu || rk_mpp_job_resources(job)->rkvdec_ccu != ccu ||
		    READ_ONCE(hw->admit.cluster) !=
		    READ_ONCE(ccu->admit.cluster) || (!bus_idle_checked &&
						      bus_idle_status !=
						      -EOPNOTSUPP))
			return false;
		lockdep_assert_held(&ccu->ccu_recovery_lock);
		break;
	default:
		return false;
	}

	activation->closure.observation.kind = observation;
	activation->closure.observation.hw_status = hw_status;
	activation->closure.observation.bus_idle_status = bus_idle_status;
	activation->closure.observation.bus_idle_checked = bus_idle_checked;
	activation->closure.observation.valid = true;
	activation->closure.state = RK_MPP_ACTIVATION_CLOSURE_RETIRED;
	activation->slot_state = RK_MPP_ACTIVATION_RETIRED;

	return true;
}

bool
rk_mpp_activation_finish_observed_terminal(struct rk_mpp_hw *hw,
					   struct rk_mpp_hw *ccu,
					   struct rk_mpp_activation_claim_token *token,
					   enum rk_mpp_activation_terminal_observation observation,
					   u32 hw_status,
					   bool bus_idle_checked,
					   int bus_idle_status)
{
	unsigned long flags;
	bool finished;

	lockdep_assert_held(&hw->run_lock);
	spin_lock_irqsave(&hw->slot->lock, flags);
	finished =
		rk_mpp_activation_finish_observed_terminal_locked(hw, ccu, token,
								  observation,
								  hw_status,
								  bus_idle_checked,
								  bus_idle_status);
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return finished;
}

/*
 * Park an activation whose DMA was never proved stopped.  The list takes over
 * the caller's reference and nothing drops it: the job, its imports and its
 * core stay retained until reboot.
 */
void rk_mpp_activation_quarantine_locked(struct rk_mpp_service *srv,
					 struct rk_mpp_activation_ref *ref,
					 enum rk_mpp_end_reason reason)
{
	struct rk_mpp_activation *activation = ref->activation;

	lockdep_assert_held(&srv->quarantine_lock);
	activation->closure.state = RK_MPP_ACTIVATION_CLOSURE_QUARANTINED;
	activation->slot_state = RK_MPP_ACTIVATION_QUARANTINED;
	activation->resource_state = RK_MPP_ACTIVATION_RESOURCES_QUARANTINED;
	activation->transition_reason = reason;
	if (list_empty(&activation->quarantine_link)) {
		list_add_tail(&activation->quarantine_link,
			      &srv->quarantined_activations);
		atomic_inc(&srv->counters.quarantine_count);
	}
	memset(ref, 0, sizeof(*ref));
}

bool
rk_mpp_activation_claim_quarantine(struct rk_mpp_hw *hw,
				   struct rk_mpp_hw *ccu,
				   struct rk_mpp_activation_claim_token *token,
				   int quarantine_error,
				   int core_status,
				   const struct rk_mpp_cluster_recovery_result *core,
				   int group_status,
				   const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *owned_ccu;
	struct rk_mpp_service *srv = hw->srv;
	unsigned long flags;
	bool group_scope;
	int error;

	lockdep_assert_held(&hw->run_lock);
	if (!token || !rk_mpp_activation_ref_valid(&token->ref) ||
	    token->reason <= RK_MPP_END_NONE ||
	    token->reason >= RK_MPP_END_RETRY_REPLACED)
		return false;
	activation = token->ref.activation;
	job = activation->job;
	if (!job || list_empty(&activation->job_link))
		return false;
	owned_ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
	group_scope = ccu && ccu == owned_ccu &&
		READ_ONCE(hw->admit.cluster) == READ_ONCE(ccu->admit.cluster);
	if (group_scope)
		lockdep_assert_held(&ccu->ccu_recovery_lock);
	error = quarantine_error ?: core_status ?: group_status ?: -EUCLEAN;

	mutex_lock(&srv->quarantine_lock);
	spin_lock_irqsave(&hw->slot->lock, flags);
	if (rk_mpp_activation_closure_pristine(activation)) {
		if (group_scope) {
			if (group) {
				activation->closure.group.result = *group;
				activation->closure.group.status = group_status;
				activation->closure.group.valid = true;
			}
			if (core) {
				activation->closure.core.result = *core;
				activation->closure.core.status = core_status;
				activation->closure.core.valid = true;
			}
			activation->closure.terminal_scope =
				RK_MPP_ACTIVATION_RETIREMENT_CCU_GROUP;
		} else if (core) {
			activation->closure.terminal.result = *core;
			activation->closure.terminal.status = core_status;
			activation->closure.terminal.valid = true;
			activation->closure.terminal_scope =
				RK_MPP_ACTIVATION_RETIREMENT_CORE;
		}
	}
	rk_mpp_activation_quarantine_locked(srv, &token->ref, token->reason);
	token->reason = RK_MPP_END_NONE;
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	mutex_unlock(&srv->quarantine_lock);

	rk_mpp_hw_fail(hw, error);
	if (owned_ccu && owned_ccu != hw)
		rk_mpp_hw_fail(owned_ccu, error);

	return true;
}

bool
rk_mpp_hw_restore_or_quarantine(struct rk_mpp_hw *hw,
				struct rk_mpp_hw *ccu,
				struct rk_mpp_activation_claim_token *token,
				bool force_iommu_fault, int quarantine_error,
				int core_status,
				const struct rk_mpp_cluster_recovery_result *core,
				int group_status,
				const struct rk_mpp_cluster_recovery_result *group)
{
	unsigned long flags;
	bool restored;

	lockdep_assert_held(&hw->run_lock);
	spin_lock_irqsave(&hw->slot->lock, flags);
	restored = rk_mpp_hw_restore_active_locked(hw, token);
	if (restored) {
		rk_mpp_hw_clear_irq_record_locked(hw);
		if (force_iommu_fault)
			hw->slot->fault_pending = true;
		if (hw->slot->fault_pending)
			hw->slot->fault_generation =
				rk_mpp_hw_active_generation_locked(hw);
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	if (restored)
		return true;

	WARN_ON_ONCE(!rk_mpp_activation_claim_quarantine(hw, ccu, token,
							 quarantine_error,
							 core_status, core,
							 group_status, group));
	return false;
}

/*
 * A quarantined activation may still have live DMA on its core.  That DMA can
 * reach only what the core shares with its cluster and its IOMMU group, so
 * those devices must stay bound with it; every other one may go.
 */
static bool
rk_mpp_activation_involves_hw(const struct rk_mpp_activation *activation,
			      const struct rk_mpp_hw *hw)
{
	const struct rk_mpp_hw *owner = activation->selected_hw;

	if (activation->resources.rkvdec_ccu == hw || !owner || owner == hw)
		return true;

	return (hw->admit.cluster && READ_ONCE(owner->admit.cluster) == hw->admit.cluster) ||
	       (hw->iommu.group && READ_ONCE(owner->iommu.group) == hw->iommu.group);
}

bool rk_mpp_hw_has_quarantined_activation(struct rk_mpp_hw *hw)
{
	struct rk_mpp_service *srv = hw->srv;
	struct rk_mpp_activation *activation;
	bool found = false;

	mutex_lock(&srv->quarantine_lock);
	list_for_each_entry(activation, &srv->quarantined_activations,
			    quarantine_link) {
		if (rk_mpp_activation_involves_hw(activation, hw)) {
			found = true;
			break;
		}
	}
	mutex_unlock(&srv->quarantine_lock);

	return found;
}

bool rk_mpp_hw_clear_active_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				enum rk_mpp_end_reason reason,
				struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;
	bool cleared = false;

	if (!token)
		return false;
	spin_lock_irqsave(&hw->slot->lock, flags);
	activation = rk_mpp_hw_claim_active_locked(hw, job->activation, 0,
						   reason, token);
	if (activation) {
		rk_mpp_hw_clear_irq_record_locked(hw);
		cleared = true;
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	if (cleared)
		rk_mpp_hw_disarm_watchdog(hw);

	return cleared;
}

VISIBLE_IF_KUNIT struct rk_mpp_job *
rk_mpp_hw_take_active_job(struct rk_mpp_hw *hw, enum rk_mpp_end_reason reason,
			  struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;

	spin_lock_irqsave(&hw->slot->lock, flags);
	activation = rk_mpp_hw_claim_active_locked(hw, NULL, 0, reason, token);
	rk_mpp_hw_clear_irq_record_locked(hw);
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return rk_mpp_activation_job(activation);
}

struct rk_mpp_job *
rk_mpp_hw_take_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       bool *fault_pending,
		       struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation = NULL;
	unsigned long regs_flags;
	unsigned long flags;
	bool lease_current;
	bool pending;

	raw_spin_lock_irqsave(&hw->io.lock, regs_flags);
	spin_lock_irqsave(&hw->slot->lock, flags);
	pending = hw->slot->fault_pending;
	if (!pending) {
		lease_current = rk_mpp_hw_irq_record_current_locked(hw);
		if (irq_status)
			*irq_status = lease_current ? hw->io.irq_status : 0;
		if (lease_current)
			activation = rk_mpp_hw_claim_active_locked(hw, NULL, 0,
								   RK_MPP_END_IRQ,
								   token);
		rk_mpp_hw_clear_irq_record_locked(hw);
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	raw_spin_unlock_irqrestore(&hw->io.lock, regs_flags);

	if (fault_pending)
		*fault_pending = pending;

	return rk_mpp_activation_job(activation);
}

struct rk_mpp_job *
rk_mpp_hw_peek_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       u64 *generation, bool *fault_pending)
{
	struct rk_mpp_job *job = NULL;
	unsigned long regs_flags;
	unsigned long flags;
	bool lease_current;

	lockdep_assert_held(&hw->run_lock);
	raw_spin_lock_irqsave(&hw->io.lock, regs_flags);
	spin_lock_irqsave(&hw->slot->lock, flags);
	lease_current = rk_mpp_hw_irq_record_current_locked(hw);
	if (irq_status)
		*irq_status = lease_current ? hw->io.irq_status : 0;
	if (generation)
		*generation = rk_mpp_hw_active_generation_locked(hw);
	if (fault_pending)
		*fault_pending = hw->slot->fault_pending;
	if (lease_current && !hw->slot->fault_pending)
		job = rk_mpp_hw_active_job_locked(hw);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	raw_spin_unlock_irqrestore(&hw->io.lock, regs_flags);

	return job;
}

bool rk_mpp_hw_take_active_if(struct rk_mpp_hw *hw,
			      struct rk_mpp_job *match,
			      u32 *irq_status,
			      struct rk_mpp_activation_claim_token *token)
{
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&hw->slot->lock, flags);
	if (rk_mpp_hw_claim_active_locked(hw, match->activation, 0,
					  RK_MPP_END_CCU_DONE, token)) {
		if (irq_status)
			*irq_status = hw->io.irq_status;
		rk_mpp_hw_clear_irq_record_locked(hw);
		taken = true;
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return taken;
}

VISIBLE_IF_KUNIT bool
rk_mpp_hw_take_active_if_generation(struct rk_mpp_hw *hw,
				    const struct rk_mpp_activation_ref *match,
				    struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&hw->slot->lock, flags);
	activation = rk_mpp_activation_ref_valid(match) ?
		rk_mpp_hw_claim_active_locked(hw, match->activation,
					      match->generation,
					      RK_MPP_END_TIMEOUT, token) : NULL;
	if (activation) {
		rk_mpp_hw_clear_irq_record_locked(hw);
		taken = true;
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return taken;
}

static bool
rk_mpp_hw_take_timeout_ref(struct rk_mpp_hw *hw,
			   struct rk_mpp_activation_ref *ref)
{
	unsigned long flags;
	bool taken;

	if (!rk_mpp_activation_ref_empty(ref))
		return false;
	spin_lock_irqsave(&hw->slot->lock, flags);
	taken = rk_mpp_activation_ref_empty(&hw->slot->timeout) ? false :
		rk_mpp_activation_ref_move(ref, &hw->slot->timeout);
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return taken;
}

void rk_mpp_hw_disarm_watchdog(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_ref ref = {};

	cancel_delayed_work(&hw->slot->timeout_work);
	if (rk_mpp_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&ref));
}

void rk_mpp_hw_disarm_watchdog_sync(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_ref ref = {};

	cancel_delayed_work_sync(&hw->slot->timeout_work);
	if (rk_mpp_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&ref));
}

VISIBLE_IF_KUNIT bool rk_mpp_hw_mark_iommu_fault(struct rk_mpp_hw *hw)
{
	struct rk_mpp_job *active;
	unsigned long flags;
	u64 generation;
	bool marked = false;

	spin_lock_irqsave(&hw->slot->lock, flags);
	active = rk_mpp_hw_active_job_locked(hw);
	generation = rk_mpp_hw_active_generation_locked(hw);
	if (!hw->slot->fault_pending &&
	    (active || hw->iommu.provider == RK_MPP_IOMMU_VSI)) {
		hw->slot->fault_pending = true;
		hw->slot->fault_generation = active ? generation : 0;
		if (!active && hw->srv)
			atomic_inc(&hw->srv->counters.iommu_idle_fault_count);
		marked = true;
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return marked;
}

/* Stop @hw from starting jobs and let its worker repair it.  Any context. */
void rk_mpp_hw_report_iommu_fault(struct rk_mpp_hw *hw)
{
	if (rk_mpp_hw_mark_iommu_fault(hw))
		schedule_work(&hw->slot->fault_work);
}

/* Wait until a fault that was reported on @hw has been dealt with. */
void rk_mpp_hw_flush_iommu_fault(struct rk_mpp_hw *hw)
{
	flush_work(&hw->slot->fault_work);
}

VISIBLE_IF_KUNIT struct rk_mpp_job *
rk_mpp_hw_take_iommu_fault_job(struct rk_mpp_hw *hw, bool *consumed,
			       struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation = NULL;
	unsigned long flags;
	u64 generation;

	spin_lock_irqsave(&hw->slot->lock, flags);
	if (consumed)
		*consumed = hw->slot->fault_pending;
	generation = hw->slot->fault_generation;
	hw->slot->fault_pending = false;
	hw->slot->fault_generation = 0;
	if (generation)
		activation = rk_mpp_hw_claim_active_locked(hw, NULL, generation,
							   RK_MPP_END_IOMMU_FAULT,
							   token);
	if (activation)
		rk_mpp_hw_clear_irq_record_locked(hw);
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return rk_mpp_activation_job(activation);
}

bool
rk_mpp_hw_active_job_is(struct rk_mpp_hw *hw, const struct rk_mpp_job *match)
{
	unsigned long flags;
	bool active;

	spin_lock_irqsave(&hw->slot->lock, flags);
	active = rk_mpp_hw_active_activation_locked(hw) == match->activation;
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return active;
}

VISIBLE_IF_KUNIT bool
rk_mpp_hw_job_is_quarantined(struct rk_mpp_hw *hw,
			     const struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation;
	unsigned long flags;
	bool quarantined;

	spin_lock_irqsave(&hw->slot->lock, flags);
	activation = READ_ONCE(job->activation);
	quarantined = activation && activation->selected_hw == hw &&
		activation->slot_state == RK_MPP_ACTIVATION_QUARANTINED;
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return quarantined;
}

struct rk_mpp_hw *
rk_mpp_hw_get_active_ccu_if(struct rk_mpp_hw *hw,
			    const struct rk_mpp_activation *match,
			    u64 generation)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_job *job;
	unsigned long flags;

	spin_lock_irqsave(&hw->slot->lock, flags);
	activation = rk_mpp_hw_active_activation_locked(hw);
	job = rk_mpp_activation_job(activation);
	if (job && (!match || activation == match) &&
	    (!generation ||
	     rk_mpp_hw_active_generation_locked(hw) == generation) &&
	    rk_mpp_job_resources(job)->rkvdec_ccu) {
		ccu = rk_mpp_job_resources(job)->rkvdec_ccu;
		rk_mpp_hw_get(ccu);
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return ccu;
}

static struct rk_mpp_hw *
rk_mpp_hw_get_active_ccu_for_job(struct rk_mpp_hw *hw,
				 struct rk_mpp_job *match)
{
	struct rk_mpp_activation *activation;
	struct rk_mpp_hw *ccu = NULL;
	unsigned long flags;

	spin_lock_irqsave(&hw->slot->lock, flags);
	activation = rk_mpp_hw_active_activation_locked(hw);
	if (activation && activation->job == match && rk_mpp_job_resources(match)->rkvdec_ccu) {
		ccu = rk_mpp_job_resources(match)->rkvdec_ccu;
		rk_mpp_hw_get(ccu);
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);

	return ccu;
}

/*
 * Return true only when this dispatch can no longer start or own hardware.
 * The caller has set job->canceled, so a job that is not active once
 * run_lock is held can never be installed afterwards.
 *
 * Completion has exactly one owner.  A job leaves the scheduler queue once,
 * under sched_lock, and whoever unqueued it completes it if it never reaches
 * hardware: the scheduler worker after a failed submit, a queue sweep, or
 * this abort when @queue_owner reports that rk_mpp_job_dequeue() removed it.
 * A job that reached hardware is completed by the holder of its active-slot
 * claim.  A job this abort neither unqueued nor claimed is therefore left to
 * that other owner: completing it here too would finalize it twice and drain
 * an activation the owner is still using.
 */
bool rk_mpp_hw_abort_job(struct rk_mpp_job *job, enum rk_mpp_end_reason reason,
			 int result, bool queue_owner)
{
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	struct rk_mpp_cluster_recovery_result ccu_recovery = {
		.reusable = true,
	};
	struct rk_mpp_cluster_recovery_result recovery = {
		.reusable = true,
	};
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_hw *ccu;
	bool active_owned;
	struct mutex *dchs_lock = NULL;
	bool hard_ccu_abort = false;
	bool irq_disabled;
	bool dispatch_retired = false;
	int ccu_stop_ret = 0;
	int reset_ret = 0;

	/*
	 * Only a completer releases the selected core, so a job that was not
	 * unqueued here and has none is already in its owner's terminal tail.
	 */
	if (!hw)
		return queue_owner ? rk_mpp_job_complete(job, result) : true;

	/*
	 * A job this abort did not unqueue is with the scheduler worker or on
	 * hardware.  The caller has set job->canceled, so it cannot start
	 * anew, and its IRQ or watchdog completes it and wakes the session;
	 * arbitration still reports the cancellation over a clean completion.
	 * Wait here, before the drain below takes the watchdog and the IRQ
	 * away from the frame.  If the wait expires, the frame is overdue and
	 * the reset path below takes the core exactly as before.
	 */
	if (!queue_owner && rk_mpp_hw_abort_defers_to_frame(hw, reason))
		wait_event_timeout(job->session->wait,
				   READ_ONCE(job->state) == RK_MPP_JOB_DONE,
				   msecs_to_jiffies(RK_MPP_ABORT_FRAME_WAIT_MS));

	rk_mpp_hw_disarm_watchdog_sync(hw);
	irq_disabled = rk_mpp_hw_disable_irq(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	ccu = rk_mpp_hw_get_active_ccu_for_job(hw, job);
	if (ccu)
		mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	active_owned = rk_mpp_hw_active_job_is(hw, job);
	if (!active_owned) {
		if (rk_mpp_hw_job_is_quarantined(hw, job))
			goto out_unlock_core;
		dispatch_retired = true;
		/*
		 * The synchronous drain above had to run before run_lock (the
		 * timeout worker takes run_lock), so it cleared the watchdog
		 * slot for whatever job owns this core.  If that job is not
		 * ours -- an unrelated session's job queued to or running on
		 * the same core -- restore its watchdog before leaving, or its
		 * software timeout is silently gone for the rest of its life.
		 * This is a no-op when the core has no active job.
		 */
		rk_mpp_hw_arm_watchdog(hw);
	}
	hard_ccu_abort = active_owned && ccu && rk_mpp_job_resources(job)->rkvdec_ccu_started &&
			 rk_mpp_job_resources(job)->rkvdec_ccu == ccu;
	/*
	 * Keep the active reference, power pins, and descriptor association
	 * intact unless the shared coordinator has positively stopped DMA.
	 * A quarantined-but-live descriptor is safer than freeing memory that
	 * hardware may still fetch.
	 */
	if (hard_ccu_abort) {
		ccu_stop_ret =
			rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (ccu_stop_ret)
			goto out_unlock_core;
	}
	if (active_owned && rk_mpp_hw_clear_active_job(hw, job, reason, &claim)) {
		dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
		reset_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
		if (reset_ret) {
			rk_mpp_hw_restore_or_quarantine(hw,
							hard_ccu_abort ? ccu : NULL,
							&claim, false,
					reset_ret, reset_ret, &recovery,
					hard_ccu_abort ? ccu_stop_ret : 0,
					hard_ccu_abort ? &ccu_recovery : NULL);
			goto out_unlock_core;
		}
		if (hard_ccu_abort) {
			if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw,
									    ccu, &claim,
									 reset_ret,
									 &recovery,
									 ccu_stop_ret,
									 &ccu_recovery))) {
				rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim, false,
								-EUCLEAN, reset_ret,
								&recovery,
								ccu_stop_ret,
								&ccu_recovery);
				reset_ret = -EUCLEAN;
				goto out_unlock_core;
			}
		} else if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw,
								      NULL, &claim,
								      reset_ret,
								      &recovery, 0,
								      NULL))) {
			rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false,
							-EUCLEAN, reset_ret,
							&recovery, 0,
							NULL);
			reset_ret = -EUCLEAN;
			goto out_unlock_core;
		}
		dispatch_retired = true;
		rk_mpp_hw_power_off(hw);
		dispatch_retired =
			rk_mpp_activation_complete_claim(job, &claim, result);
		WARN_ON_ONCE(!dispatch_retired);
	}
out_unlock_core:
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	if (hard_ccu_abort && !ccu_stop_ret) {
		int restart_ret = -EIO;

		rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
		if (!ccu_stop_ret && !reset_ret && ccu_recovery.reusable &&
		    recovery.reusable) {
			rk_mpp_cluster_prepare_resend_chain(READ_ONCE(ccu->admit.cluster),
							    ccu);
			restart_ret =
				rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(ccu, &ccu_recovery);
		}
		if (restart_ret < 0) {
			ccu_stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
			if (!ccu_stop_ret)
				rk_mpp_hw_abort_ccu_active_dependents(
					ccu, hw, -ECANCELED, &ccu_recovery);
		}
	}
	if (ccu)
		mutex_unlock(&ccu->ccu_recovery_lock);
	if (dispatch_retired && !active_owned && queue_owner)
		dispatch_retired = rk_mpp_job_complete(job, result);
	if (!dispatch_retired && READ_ONCE(job->state) == RK_MPP_JOB_DONE)
		dispatch_retired = true;
	rk_mpp_hw_put(ccu);
	rk_mpp_hw_put(hw);

	return dispatch_retired;
}

void rk_mpp_hw_arm_watchdog(struct rk_mpp_hw *hw)
{
	struct rk_mpp_activation_ref replacement = {};
	struct rk_mpp_activation_ref old = {};
	struct rk_mpp_activation *activation;
	struct rk_mpp_job *job;
	unsigned long deadline;
	unsigned long flags;
	unsigned long now;

	spin_lock_irqsave(&hw->slot->lock, flags);
	activation = rk_mpp_hw_active_activation_locked(hw);
	job = rk_mpp_activation_job(activation);
	if (hw->slot->active.activation != hw->slot->timeout.activation ||
	    hw->slot->active.generation != hw->slot->timeout.generation) {
		if (!rk_mpp_activation_ref_empty(&hw->slot->active) &&
		    WARN_ON_ONCE(!rk_mpp_activation_ref_clone(&replacement,
							      &hw->slot->active)))
			goto snapshot_deadline;
		if (!rk_mpp_activation_ref_empty(&hw->slot->timeout) &&
		    WARN_ON_ONCE(!rk_mpp_activation_ref_move(&old,
							     &hw->slot->timeout)))
			goto snapshot_deadline;
		if (!rk_mpp_activation_ref_empty(&replacement) &&
		    WARN_ON_ONCE(!rk_mpp_activation_ref_move(&hw->slot->timeout,
							     &replacement)))
			goto snapshot_deadline;
	}
	/*
	 * Only a newly installed generation starts a new window.
	 * rk_mpp_hw_abort_job()
	 * must drain the watchdog before it can take run_lock, so it clears
	 * the slot for whatever job owns the core and restores it here -- and
	 * an unrelated session can drive that path as fast as it likes via
	 * RESET_SESSION or close(). Handing out a fresh full window each time
	 * let it postpone another session's watchdog indefinitely, which on a
	 * wedged core is the only recovery there is.
	 */
	if (activation && !activation->watchdog_deadline_valid) {
		activation->watchdog_deadline = jiffies +
			msecs_to_jiffies(RK_MPP_WORK_TIMEOUT_MS);
		activation->watchdog_deadline_valid = true;
	}
snapshot_deadline:
	deadline = activation ? activation->watchdog_deadline : 0;
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	if (!rk_mpp_activation_ref_empty(&replacement))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&replacement));
	if (!rk_mpp_activation_ref_empty(&old))
		WARN_ON_ONCE(!rk_mpp_activation_ref_put(&old));

	if (job) {
		/*
		 * time_after() is load-bearing, not defensive: deadline - now
		 * on an already-expired deadline underflows to a delay of
		 * roughly forever. Clamp it to the next tick instead.
		 */
		now = jiffies;
		mod_delayed_work(system_wq, &hw->slot->timeout_work,
				 time_after(deadline, now) ? deadline - now : 1);
	}
}

/**
 * rk_mpp_hw_start - start the job that is installed on a core
 * @hw: the core; its run_lock is held and its registers are written
 * @generation: the number the job got when it was installed
 * @value: what to write
 * @reg: the START register, as an offset into the first register block
 *
 * From the moment START is written, an interrupt can arrive and the watchdog
 * must be running, so both come first.
 *
 * Return: 0, or a negative error; then nothing was written and nothing is armed.
 */
int rk_mpp_hw_start(struct rk_mpp_hw *hw, u64 generation, u32 value, u32 reg)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);
	rk_mpp_hw_arm_watchdog(hw);
	ret = rk_mpp_hw_open_window(hw, generation);
	if (ret) {
		rk_mpp_hw_disarm_watchdog(hw);
		return ret;
	}
	/* Every register and the watchdog must be visible before START. */
	wmb();
	writel(value, hw->regs[0] + reg);

	return 0;
}

static void
rk_mpp_hw_recover_active(struct rk_mpp_hw *hw, bool iommu_fault,
			 const struct rk_mpp_activation_ref *timeout_ref)
{
	struct rk_mpp_job *timeout_job = timeout_ref ?
		rk_mpp_activation_job(timeout_ref->activation) : NULL;
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_hw *ccu = NULL;
	struct rk_mpp_cluster_recovery_result ccu_recovery = {
		.reusable = true,
	};
	struct rk_mpp_cluster_recovery_result recovery;
	struct rk_mpp_cluster_recovery_result idle_recovery;
	bool irq_disabled;
	bool hard_ccu_recovery;
	struct mutex *dchs_lock = NULL;
	bool fault_consumed = true;
	bool ccu_done = false;
	bool ccu_error = false;
	int ccu_stop_ret = 0;
	int recovery_result;
	int refresh_ret = 0;
	int reset_ret;
	int result;

	/*
	 * Synchronize this core's threaded IRQ before taking recovery_lock:
	 * a hard-CCU IRQ thread takes that lock before it drains the active
	 * activation.
	 */
	irq_disabled = rk_mpp_hw_disable_irq(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	ccu = rk_mpp_hw_get_active_ccu_if(hw,
					  iommu_fault ? NULL : timeout_ref->activation,
					  iommu_fault ? 0 : timeout_ref->generation);
	if (ccu)
		mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	if (iommu_fault)
		job = rk_mpp_hw_take_iommu_fault_job(hw, &fault_consumed,
						     &claim);
	else if (timeout_job &&
		 rk_mpp_hw_take_active_if_generation(hw, timeout_ref, &claim))
		job = timeout_job;
	else
		job = NULL;
	if (!job) {
		if (iommu_fault && !fault_consumed) {
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			if (ccu)
				mutex_unlock(&ccu->ccu_recovery_lock);
			rk_mpp_hw_put(ccu);
			return;
		}
		/*
		 * Completion or abort may have stopped the marked generation
		 * before this worker acquired run_lock.  VSI masks its fault
		 * source in the provider IRQ, so refresh even without a job
		 * before allowing another generation onto the core.  Nothing
		 * resets the core here, so the Rockchip provider only gets
		 * its IOTLB flushed: whoever retired the job has either reset
		 * the core and restored its MMU or never started it.
		 */
		if (iommu_fault) {
			refresh_ret =
				rk_mpp_hw_recover_iommu_fault(hw, &idle_recovery);
		}
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		if (ccu)
			mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		if (iommu_fault && hw->iommu.domain &&
		    !refresh_ret && idle_recovery.reusable)
			schedule_work(&hw->srv->sched_work);
		return;
	}
	if (iommu_fault)
		rk_mpp_hw_disarm_watchdog(hw);
	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	hard_ccu_recovery = ccu && rk_mpp_job_resources(job)->rkvdec_ccu_started &&
			    rk_mpp_job_resources(job)->rkvdec_ccu == ccu;
	if (hard_ccu_recovery) {
		ccu_stop_ret =
			rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
		if (ccu_stop_ret) {
			/*
			 * Preserve the active reference and all DMA-visible
			 * storage if neither register polling nor reset asserted
			 * that the shared engine is quiescent.
			 */
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim,
							iommu_fault, ccu_stop_ret,
							0, NULL,
							ccu_stop_ret,
							&ccu_recovery);
			rk_mpp_hw_fail(ccu, ccu_stop_ret);
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			mutex_unlock(&ccu->ccu_recovery_lock);
			rk_mpp_hw_put(ccu);
			return;
		}
		ccu_done =
			rk_mpp_rkvdec2_ccu_job_done(job,
						    &rk_mpp_rkvdec2_vdpu381_link_info);
		if (ccu_done) {
			result =
				rk_mpp_rkvdec2_read_ccu_link_table(job,
					&rk_mpp_rkvdec2_vdpu381_link_info, 0);
			ccu_error = !result &&
				rk_mpp_rkvdec2_ccu_job_error(job,
					&rk_mpp_rkvdec2_vdpu381_link_info);
		}
	}
	if (!iommu_fault)
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_TIMEOUT, -ETIMEDOUT,
					0, ccu_done);

	if (iommu_fault) {
		result = -EIO;
		recovery_result = result;
		dev_err_ratelimited(hw->dev,
				    "client %u job %u failed on IOMMU fault\n",
				    job->client_type, job->id);
	} else if (ccu_done) {
		recovery_result = ccu_error ? -EIO : -ETIMEDOUT;
		if (result)
			dev_err_ratelimited(hw->dev,
					    "client %u job %u hard-CCU readback failed: %d\n",
					    job->client_type, job->id, result);
	} else {
		result = -ETIMEDOUT;
		recovery_result = result;
		atomic_inc(&job->session->srv->counters.timeout_count);
		dev_err_ratelimited(hw->dev,
				    "client %u job %u timed out\n",
				    job->client_type, job->id);
	}

	reset_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
	if (reset_ret && !hard_ccu_recovery) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, iommu_fault,
						reset_ret, reset_ret, &recovery,
						0, NULL);
		rk_mpp_hw_fail(hw, reset_ret);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		if (ccu)
			mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		return;
	}
	if (!result)
		result = ccu_stop_ret ?: reset_ret;
	if (iommu_fault && recovery.refresh_error)
		dev_err_ratelimited(hw->dev,
				    "IOMMU refresh failed after fault: %d\n",
				    recovery.refresh_error);
	if (hard_ccu_recovery) {
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, ccu,
								    &claim,
								       reset_ret,
								       &recovery,
								       ccu_stop_ret,
								       &ccu_recovery))) {
			rk_mpp_hw_restore_or_quarantine(hw, ccu, &claim,
							iommu_fault, -EUCLEAN,
							reset_ret, &recovery,
							ccu_stop_ret,
							&ccu_recovery);
			rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
			rk_mpp_hw_enable_irq(hw, irq_disabled);
			mutex_unlock(&hw->run_lock);
			mutex_unlock(&ccu->ccu_recovery_lock);
			rk_mpp_hw_put(ccu);
			return;
		}
	} else if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL,
			   &claim, reset_ret, &recovery, 0, NULL))) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, iommu_fault,
						-EUCLEAN, reset_ret, &recovery,
						0, NULL);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		if (ccu)
			mutex_unlock(&ccu->ccu_recovery_lock);
		rk_mpp_hw_put(ccu);
		return;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, result));
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	if (hard_ccu_recovery) {
		int restart_ret = -EIO;

		rk_mpp_rkvdec2_drain_ccu_done_jobs(ccu);
		if (!iommu_fault && !ccu_stop_ret && !reset_ret &&
		    ccu_recovery.reusable && recovery.reusable) {
			rk_mpp_cluster_prepare_resend_chain(READ_ONCE(ccu->admit.cluster),
							    ccu);
			restart_ret =
				rk_mpp_rkvdec2_restart_ccu_unfinished_jobs(ccu, &ccu_recovery);
		}
		if (restart_ret < 0) {
			ccu_stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu, &ccu_recovery);
			if (!ccu_stop_ret)
				rk_mpp_hw_abort_ccu_active_dependents(
					ccu, hw, recovery_result, &ccu_recovery);
		}
	}
	if (ccu)
		mutex_unlock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_put(ccu);
}

static void rk_mpp_hw_timeout_work(struct work_struct *work)
{
	struct rk_mpp_slot *slot = container_of(to_delayed_work(work),
						struct rk_mpp_slot,
						timeout_work);
	struct rk_mpp_hw *hw = slot->hw;
	struct rk_mpp_activation_ref ref = {};
	bool early;

	if (!rk_mpp_hw_take_timeout_ref(hw, &ref))
		return;
	/*
	 * The job this worker was queued for can finish, and the next one start,
	 * before the line above runs.  Give a watchdog that is not due back.
	 */
	early = ref.activation->watchdog_deadline_valid &&
		time_before(jiffies, ref.activation->watchdog_deadline);
	if (!early)
		rk_mpp_hw_recover_active(hw, false, &ref);
	WARN_ON_ONCE(!rk_mpp_activation_ref_put(&ref));
	if (early)
		rk_mpp_hw_arm_watchdog(hw);
}

static void rk_mpp_hw_iommu_fault_work(struct work_struct *work)
{
	struct rk_mpp_slot *slot =
		container_of(work, struct rk_mpp_slot, fault_work);

	rk_mpp_hw_recover_active(slot->hw, true, NULL);
}

VISIBLE_IF_KUNIT void rk_mpp_slot_init(struct rk_mpp_hw *hw,
				       struct rk_mpp_slot *slot)
{
	slot->hw = hw;
	spin_lock_init(&slot->lock);
	INIT_DELAYED_WORK(&slot->timeout_work, rk_mpp_hw_timeout_work);
	INIT_WORK(&slot->fault_work, rk_mpp_hw_iommu_fault_work);
	hw->slot = slot;
}

/* Give a core that is being probed its job slot.  Return: 0 or -ENOMEM. */
int rk_mpp_hw_alloc_slot(struct rk_mpp_hw *hw)
{
	struct rk_mpp_slot *slot;

	slot = devm_kzalloc(hw->dev, sizeof(*slot), GFP_KERNEL);
	if (!slot)
		return -ENOMEM;
	rk_mpp_slot_init(hw, slot);

	return 0;
}

int rk_mpp_hw_abort_active(struct rk_mpp_hw *hw, int result,
			   enum rk_mpp_end_reason reason)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	struct mutex *dchs_lock = NULL;
	bool irq_disabled;
	int stop_ret;

	rk_mpp_hw_disarm_watchdog_sync(hw);
	irq_disabled = rk_mpp_hw_disable_irq(hw);
	rk_mpp_hw_synchronize_hardirq(hw);

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_active_job(hw, reason, &claim);
	if (!job) {
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return 0;
	}

	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	stop_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
	if (stop_ret) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false, stop_ret,
						stop_ret, &recovery, 0, NULL);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return stop_ret;
	}
	if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw, NULL, &claim,
							    stop_ret, &recovery,
							      0, NULL))) {
		rk_mpp_hw_restore_or_quarantine(hw, NULL, &claim, false, -EUCLEAN,
						stop_ret, &recovery, 0, NULL);
		rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
		rk_mpp_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return -EUCLEAN;
	}
	rk_mpp_hw_power_off(hw);
	WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, result));
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	return 0;
}

/*
 * Abort an active HARD-CCU job while its coordinator's recovery lock is held.
 * Timeout work may already be blocked on that lock, so detach its target
 * without waiting synchronously; after recovery unlocks, the work rechecks an
 * empty active slot and drops its own reference.
 */
int
rk_mpp_hw_abort_active_recovery_locked(struct rk_mpp_hw *hw,
				       struct rk_mpp_hw *ccu,
				       int result,
				       enum rk_mpp_end_reason reason,
				       const struct rk_mpp_cluster_recovery_result *group)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	struct rk_mpp_cluster_recovery_result recovery;
	struct mutex *dchs_lock = NULL;
	bool irq_disabled;
	int stop_ret = 0;

	/*
	 * Callers hold the shared coordinator's recovery lock, but SOFT-CCU
	 * removal has no coordinator-level DMA stop proof. Each dependent must
	 * therefore stop or isolate independently before its job is released.
	 */
	rk_mpp_hw_disarm_watchdog(hw);
	/*
	 * The coordinator recovery lock is held. A synchronous disable could
	 * wait forever for a hard-CCU thread blocked on the same mutex.
	 */
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_active_job(hw, reason, &claim);
	if (job) {
		/*
		 * Reset, power-off and completion are exactly the three
		 * operations the DCHS lifecycle lock serializes against a
		 * consumer's patch-through-START window on the sibling core.
		 * Unbinding the coordinator runs this path for both cores.
		 */
		dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
		stop_ret = rk_mpp_hw_stop_job(hw, job, &recovery);
		if (stop_ret) {
			rk_mpp_hw_restore_or_quarantine(hw, group ? ccu : NULL,
							&claim, false, stop_ret,
							stop_ret, &recovery, 0,
							group);
			job = NULL;
			goto out_unlock;
		}
		if (WARN_ON_ONCE(!rk_mpp_activation_finish_terminal(hw,
								    group ? ccu : NULL,
							 &claim, stop_ret,
							 &recovery, 0, group))) {
			rk_mpp_hw_restore_or_quarantine(hw, group ? ccu : NULL,
							&claim, false, -EUCLEAN,
							stop_ret, &recovery, 0,
							group);
			job = NULL;
			stop_ret = -EUCLEAN;
			goto out_unlock;
		}
		rk_mpp_hw_power_off(hw);
		WARN_ON_ONCE(!rk_mpp_activation_complete_claim(job, &claim, result));
	}
out_unlock:
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	return stop_ret;
}
