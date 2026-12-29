// SPDX-License-Identifier: GPL-2.0-only
/*
 * The job a core is running: installing it, the watchdog, and every way it can end.
 *
 * Locking: run_lock serialises start and end; slot->lock covers what interrupts read.
 * Whoever claims a job also takes its interrupt status, so io.lock comes first.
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
 * slot->active and slot->timeout name one attempt each, and each holds its own
 * reference on that attempt and on the job.  A resend makes a new attempt and
 * keeps the old ones until the job is freed, so a watchdog that fires late never
 * sees an attempt whose memory is used again.  Whoever ends a job moves the
 * reference out of slot->active into a claim token, which has to be put back or
 * completed.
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
	activation->job = job;
	activation->selected_hw = NULL;
	activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	activation->transition_reason = RK_MPP_END_NONE;
	activation->outcome_reason = RK_MPP_END_NONE;
	activation->outcome_result = 0;
	activation->outcome_finalized = false;
	activation->generation = 0;
	activation->watchdog_deadline = 0;
	activation->watchdog_deadline_valid = false;
}

void rk_mpp_activation_init(struct rk_mpp_job *job)
{
	struct rk_mpp_activation *activation = &job->first_activation;

	INIT_LIST_HEAD(&job->activations);
	rk_mpp_activation_storage_init(activation, job);
	list_add_tail(&activation->job_link, &job->activations);
	WRITE_ONCE(job->activation, activation);
}

/* It never got to a core, or it has left it. */
static bool
rk_mpp_activation_off_core(const struct rk_mpp_activation *activation)
{
	return activation->slot_state == RK_MPP_ACTIVATION_UNINSTALLED ||
	       activation->slot_state == RK_MPP_ACTIVATION_SUPERSEDED ||
	       activation->slot_state == RK_MPP_ACTIVATION_RETIRED;
}

VISIBLE_IF_KUNIT bool
rk_mpp_activation_storage_released(const struct rk_mpp_activation *activation)
{
	return rk_mpp_activation_refs_released(activation) &&
	       !activation->selected_hw &&
	       rk_mpp_activation_off_core(activation);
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
	    activation->slot_state != RK_MPP_ACTIVATION_UNINSTALLED)
		return 0;

	generation = rk_mpp_hw_advance_active_generation_locked(hw);
	activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	activation->generation = generation;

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
		activation->generation = 0;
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

/* Is the job that was installed with this number still on the core? */
bool rk_mpp_hw_runs_generation(struct rk_mpp_hw *hw, u64 generation)
{
	guard(spinlock_irqsave)(&hw->slot->lock);

	return rk_mpp_hw_active_job_locked(hw) &&
	       rk_mpp_hw_active_generation_locked(hw) == generation;
}

/* Hard interrupt handlers record events with this, and they hold io.lock. */
void rk_mpp_hw_get_activity(struct rk_mpp_hw *hw,
			    struct rk_mpp_hw_activity *activity)
{
	struct rk_mpp_job *job;

	*activity = (struct rk_mpp_hw_activity) {
		.client_type = RK_MPP_DEVICE_BUTT,
	};

	guard(spinlock_irqsave)(&hw->slot->lock);
	job = rk_mpp_hw_active_job_locked(hw);
	if (!job)
		return;
	activity->session_id = job->session->id;
	activity->job_id = job->id;
	activity->client_type = job->client_type;
	activity->start_ns = job->hw_start_ns;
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

bool
rk_mpp_activation_take_selected_hw_locked(struct rk_mpp_activation *activation,
					  struct rk_mpp_hw *expected_hw,
					  struct rk_mpp_hw **selected_hw)
{
	if (!selected_hw)
		return false;
	*selected_hw = NULL;
	lockdep_assert_held(&activation->job->session->lock);
	if (!rk_mpp_activation_off_core(activation) ||
	    (expected_hw && activation->selected_hw != expected_hw))
		return false;
	if (!activation->selected_hw)
		return !expected_hw;
	*selected_hw = xchg(&activation->selected_hw, NULL);

	return true;
}

VISIBLE_IF_KUNIT bool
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
rk_mpp_hw_stop_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	lockdep_assert_held(&hw->run_lock);
	if (hw->ops->stop)
		return hw->ops->stop(hw, job);

	return rk_mpp_hw_stop_and_recover(hw);
}

int rk_mpp_hw_begin_active_job(struct rk_mpp_hw *hw,
			       struct rk_mpp_job *job,
			       u64 *generation)
{
	lockdep_assert_held(&hw->run_lock);

	if (!rk_mpp_hw_ccu_online(job->session->srv, hw))
		return -ENODEV;

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	if (!rk_mpp_hw_usable(hw))
		return -ENODEV;
	if (READ_ONCE(job->canceled))
		return -ECANCELED;
	/*
	 * A provider fault worker owns the idle-looking slot until it has reset
	 * the engine and refreshed the IOMMU.  Admitting a replacement here could
	 * refresh translations under live DMA.
	 */
	if (rk_mpp_hw_active_job_locked(hw) || hw->slot->fault_pending)
		return -EBUSY;

	*generation = rk_mpp_hw_install_active_locked(hw, job);
	if (!*generation)
		return -EINVAL;
	hw->slot->fault_generation = 0;
	hw->io.irq_status = 0;

	return 0;
}

/* The claimed job is off its core.  Drop the reference that the slot held. */
void rk_mpp_activation_claim_put(struct rk_mpp_activation_claim_token *token)
{
	token->ref.activation->slot_state = RK_MPP_ACTIVATION_RETIRED;
	rk_mpp_activation_ref_put(&token->ref);
	token->reason = RK_MPP_END_NONE;
}

/* The same for a job that ran.  Its core has stopped, or it has finished. */
void
rk_mpp_activation_complete_claim(struct rk_mpp_activation_claim_token *token,
				 int result)
{
	struct rk_mpp_activation *activation = token->ref.activation;

	activation->slot_state = RK_MPP_ACTIVATION_RETIRED;
	rk_mpp_job_complete(activation->job, result);
	rk_mpp_activation_claim_put(token);
}

/*
 * The core of the claimed job could not be stopped.  Put the job back, with its
 * buffers and its power: the hardware may still use them.  @iommu_fault: the
 * claim consumed a fault, which has not been dealt with either.
 */
void rk_mpp_hw_restore_job(struct rk_mpp_hw *hw,
			   struct rk_mpp_activation_claim_token *token,
			   bool iommu_fault)
{
	lockdep_assert_held(&hw->run_lock);
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	if (WARN_ON_ONCE(!rk_mpp_hw_restore_active_locked(hw, token)))
		return;

	hw->io.irq_status = 0;
	if (iommu_fault)
		hw->slot->fault_pending = true;
	if (hw->slot->fault_pending)
		hw->slot->fault_generation =
			rk_mpp_hw_active_generation_locked(hw);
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
	raw_spin_lock_irqsave(&hw->io.lock, flags);
	spin_lock(&hw->slot->lock);
	activation = rk_mpp_hw_claim_active_locked(hw, job->activation, 0,
						   reason, token);
	if (activation) {
		hw->io.irq_status = 0;
		cleared = true;
	}
	spin_unlock(&hw->slot->lock);
	raw_spin_unlock_irqrestore(&hw->io.lock, flags);

	if (cleared)
		rk_mpp_hw_disarm_watchdog(hw);

	return cleared;
}

VISIBLE_IF_KUNIT struct rk_mpp_job *
rk_mpp_hw_take_active_job(struct rk_mpp_hw *hw, enum rk_mpp_end_reason reason,
			  struct rk_mpp_activation_claim_token *token)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	hw->io.irq_status = 0;

	return rk_mpp_activation_job(rk_mpp_hw_claim_active_locked(hw, NULL, 0,
								   reason, token));
}

struct rk_mpp_job *
rk_mpp_hw_take_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       bool *fault_pending,
		       struct rk_mpp_activation_claim_token *token)
{
	struct rk_mpp_activation *activation = NULL;
	u32 status;

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	if (fault_pending)
		*fault_pending = hw->slot->fault_pending;
	if (hw->slot->fault_pending)
		return NULL;

	status = hw->io.irq_status;
	hw->io.irq_status = 0;
	if (irq_status)
		*irq_status = status;
	if (status)
		activation = rk_mpp_hw_claim_active_locked(hw, NULL, 0,
							   RK_MPP_END_IRQ, token);

	return rk_mpp_activation_job(activation);
}

struct rk_mpp_job *
rk_mpp_hw_peek_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       u64 *generation, bool *fault_pending)
{
	lockdep_assert_held(&hw->run_lock);
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	*irq_status = hw->io.irq_status;
	if (generation)
		*generation = rk_mpp_hw_active_generation_locked(hw);
	*fault_pending = hw->slot->fault_pending;
	if (!*irq_status || *fault_pending)
		return NULL;

	return rk_mpp_hw_active_job_locked(hw);
}

bool rk_mpp_hw_take_active_if(struct rk_mpp_hw *hw,
			      struct rk_mpp_job *match,
			      u32 *irq_status,
			      struct rk_mpp_activation_claim_token *token)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	if (!rk_mpp_hw_claim_active_locked(hw, match->activation, 0,
					   RK_MPP_END_CCU_DONE, token))
		return false;
	*irq_status = hw->io.irq_status;
	hw->io.irq_status = 0;

	return true;
}

VISIBLE_IF_KUNIT bool
rk_mpp_hw_take_active_if_generation(struct rk_mpp_hw *hw,
				    const struct rk_mpp_activation_ref *match,
				    struct rk_mpp_activation_claim_token *token)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	if (!rk_mpp_activation_ref_valid(match) ||
	    !rk_mpp_hw_claim_active_locked(hw, match->activation,
					   match->generation,
					   RK_MPP_END_TIMEOUT, token))
		return false;
	hw->io.irq_status = 0;

	return true;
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
	u64 generation;

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	*consumed = hw->slot->fault_pending;
	generation = hw->slot->fault_generation;
	hw->slot->fault_pending = false;
	hw->slot->fault_generation = 0;
	if (generation)
		activation = rk_mpp_hw_claim_active_locked(hw, NULL, generation,
							   RK_MPP_END_IOMMU_FAULT,
							   token);
	if (activation)
		hw->io.irq_status = 0;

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
	    job->rkvdec2.ccu) {
		ccu = job->rkvdec2.ccu;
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
	if (activation && activation->job == match && match->rkvdec2.ccu) {
		ccu = match->rkvdec2.ccu;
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
	hard_ccu_abort = active_owned && ccu && job->rkvdec2.hard.started &&
			 job->rkvdec2.ccu == ccu;
	/*
	 * Keep the active reference, power pins, and descriptor association
	 * intact unless the shared coordinator has positively stopped DMA.
	 * A retained descriptor is safer than freeing memory that hardware may
	 * still fetch.
	 */
	if (hard_ccu_abort) {
		ccu_stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu);
		if (ccu_stop_ret)
			goto out_unlock_core;
	}
	if (active_owned && rk_mpp_hw_clear_active_job(hw, job, reason, &claim)) {
		dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
		reset_ret = rk_mpp_hw_stop_job(hw, job);
		if (reset_ret) {
			rk_mpp_hw_restore_job(hw, &claim, false);
		} else {
			rk_mpp_hw_power_off(hw);
			rk_mpp_activation_complete_claim(&claim, result);
			dispatch_retired = true;
		}
	}
out_unlock_core:
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	if (hard_ccu_abort && !ccu_stop_ret)
		rk_mpp_hard_ccu_finish_stop(ccu, hw, !reset_ret, -ECANCELED);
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
	bool irq_disabled;
	bool hard_ccu_recovery = false;
	struct mutex *dchs_lock = NULL;
	bool fault_consumed = true;
	bool ccu_done = false;
	bool ccu_error = false;
	bool kick = false;
	int ccu_stop_ret = 0;
	int recovery_result = 0;
	int reset_ret = 0;
	int result;

	/*
	 * Synchronize this core's threaded IRQ before taking ccu_recovery_lock:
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
		/*
		 * Completion or abort may have stopped the marked generation
		 * before this worker acquired run_lock.  VSI masks its fault
		 * source in the provider IRQ, so refresh even without a job
		 * before allowing another generation onto the core.  Nothing
		 * resets the core here, so the Rockchip provider only gets
		 * its IOTLB flushed: whoever retired the job has either reset
		 * the core and restored its MMU or never started it.
		 */
		if (iommu_fault && fault_consumed) {
			rk_mpp_hw_refresh_iommu(hw, false);
			kick = hw->iommu.domain && rk_mpp_hw_usable(hw);
		}
		goto out_unlock;
	}
	if (iommu_fault)
		rk_mpp_hw_disarm_watchdog(hw);
	dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	hard_ccu_recovery = ccu && job->rkvdec2.hard.started &&
			    job->rkvdec2.ccu == ccu;
	if (hard_ccu_recovery) {
		ccu_stop_ret = rk_mpp_rkvdec2_force_stop_ccu(ccu);
		if (ccu_stop_ret) {
			/*
			 * Preserve the active reference and all DMA-visible
			 * storage if neither register polling nor reset asserted
			 * that the shared engine is quiescent.
			 */
			rk_mpp_hw_restore_job(hw, &claim, iommu_fault);
			rk_mpp_hw_fail(ccu, ccu_stop_ret);
			goto out_unlock;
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

	reset_ret = rk_mpp_hw_stop_job(hw, job);
	if (reset_ret && !hard_ccu_recovery) {
		rk_mpp_hw_restore_job(hw, &claim, iommu_fault);
		rk_mpp_hw_fail(hw, reset_ret);
		goto out_unlock;
	}
	rk_mpp_hw_power_off(hw);
	rk_mpp_activation_complete_claim(&claim, result ?: reset_ret);
out_unlock:
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);
	if (hard_ccu_recovery && !ccu_stop_ret)
		rk_mpp_hard_ccu_finish_stop(ccu, hw, !iommu_fault && !reset_ret,
					    recovery_result);
	if (ccu)
		mutex_unlock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_put(ccu);
	if (kick)
		schedule_work(&hw->srv->sched_work);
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

/* End @job, which has been claimed.  Return: 0, or why its core did not stop. */
static int rk_mpp_hw_end_claimed_job(struct rk_mpp_hw *hw,
				     struct rk_mpp_job *job,
				     struct rk_mpp_activation_claim_token *claim,
				     int result)
{
	/*
	 * Reset, power-off and completion are exactly the three operations the
	 * DCHS lifecycle lock serializes against a consumer's patch-through-START
	 * window on the sibling core.
	 */
	struct mutex *dchs_lock = rk_mpp_rkvenc2_dchs_lifecycle_lock(job);
	int ret;

	ret = rk_mpp_hw_stop_job(hw, job);
	if (ret) {
		rk_mpp_hw_restore_job(hw, claim, false);
	} else {
		rk_mpp_hw_power_off(hw);
		rk_mpp_activation_complete_claim(claim, result);
	}
	rk_mpp_rkvenc2_dchs_lifecycle_unlock(dchs_lock);

	return ret;
}

int rk_mpp_hw_abort_active(struct rk_mpp_hw *hw, int result,
			   enum rk_mpp_end_reason reason)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	bool irq_disabled;
	int ret = 0;

	rk_mpp_hw_disarm_watchdog_sync(hw);
	irq_disabled = rk_mpp_hw_disable_irq(hw);
	rk_mpp_hw_synchronize_hardirq(hw);

	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_active_job(hw, reason, &claim);
	if (job)
		ret = rk_mpp_hw_end_claimed_job(hw, job, &claim, result);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);

	return ret;
}

/*
 * The same with the recovery lock of the coordinator held.  Timeout work and a
 * hard-CCU interrupt thread may be waiting for that lock, so neither is waited
 * for.  A late timeout finds the slot empty and drops its own reference.
 */
int
rk_mpp_hw_abort_active_recovery_locked(struct rk_mpp_hw *hw, int result,
				       enum rk_mpp_end_reason reason)
{
	struct rk_mpp_activation_claim_token claim = {};
	struct rk_mpp_job *job;
	bool irq_disabled;
	int ret = 0;

	rk_mpp_hw_disarm_watchdog(hw);
	irq_disabled = rk_mpp_hw_disable_irq_nosync(hw);
	rk_mpp_hw_synchronize_hardirq(hw);
	mutex_lock(&hw->run_lock);
	job = rk_mpp_hw_take_active_job(hw, reason, &claim);
	if (job)
		ret = rk_mpp_hw_end_claimed_job(hw, job, &claim, result);
	rk_mpp_hw_enable_irq(hw, irq_disabled);
	mutex_unlock(&hw->run_lock);

	return ret;
}
