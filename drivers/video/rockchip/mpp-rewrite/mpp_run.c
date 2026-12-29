// SPDX-License-Identifier: GPL-2.0-only
/*
 * The job a core is running: its start, the watchdog, and every way it can end.
 *
 * Locking: run_lock serialises start and end; slot->lock covers what interrupts read.
 * Whoever claims a job also takes its interrupt status, so io.lock comes first.
 * Does not: know what the registers of a codec mean.
 */

#include <kunit/visibility.h>

#include "mpp.h"
#include "mpp_debug.h"
#include "mpp_irq.h"
#include "mpp_job.h"
#include "mpp_power.h"
#include "mpp_reset.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_slot.h"
#include "mpp_topology.h"

#define RK_MPP_WORK_TIMEOUT_MS		500

/*
 * Bound on how long a session close or reset lets an in-flight frame finish
 * before it resets the core.  It exceeds the watchdog window, so a wedged
 * frame is recovered and accounted by the watchdog, not by this wait.
 */
#define RK_MPP_ABORT_FRAME_WAIT_MS	(2 * RK_MPP_WORK_TIMEOUT_MS)

/*
 * The job that an event may act on.  There is none while the core is idle, and
 * none while somebody is ending the job: what comes late must miss it.
 */
static struct rk_mpp_job *
rk_mpp_slot_running_locked(const struct rk_mpp_slot *slot)
{
	lockdep_assert_held(&slot->lock);

	return slot->ending ? NULL : slot->job;
}

/* Every run gets a number of its own, but never 0, which stands for no run. */
static void rk_mpp_slot_new_run_locked(struct rk_mpp_slot *slot)
{
	lockdep_assert_held(&slot->lock);
	if (!++slot->generation)
		slot->generation++;
}

VISIBLE_IF_KUNIT u64 rk_mpp_slot_install_locked(struct rk_mpp_slot *slot,
						struct rk_mpp_job *job)
{
	lockdep_assert_held(&slot->lock);
	rk_mpp_job_get(job);
	slot->job = job;
	rk_mpp_slot_new_run_locked(slot);

	return slot->generation;
}

/*
 * @hw is done with its job.  Return: the job, with the reference that the slot
 * had, or NULL
 */
VISIBLE_IF_KUNIT struct rk_mpp_job *rk_mpp_slot_clear(struct rk_mpp_hw *hw)
{
	struct rk_mpp_slot *slot = hw->slot;
	struct rk_mpp_job *job;

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&slot->lock);
	job = slot->job;
	slot->job = NULL;
	slot->ending = false;
	hw->io.irq_status = 0;

	return job;
}

/* Does @hw have nothing to do?  A job that is being ended still counts. */
bool rk_mpp_hw_is_idle(struct rk_mpp_hw *hw)
{
	guard(spinlock_irqsave)(&hw->slot->lock);

	return !hw->slot->job && !hw->slot->fault_pending;
}

/* Is the job that was installed with this number still running? */
bool rk_mpp_hw_runs_generation(struct rk_mpp_hw *hw, u64 generation)
{
	guard(spinlock_irqsave)(&hw->slot->lock);

	return rk_mpp_slot_running_locked(hw->slot) &&
	       hw->slot->generation == generation;
}

bool rk_mpp_hw_runs_job(struct rk_mpp_hw *hw, const struct rk_mpp_job *job)
{
	guard(spinlock_irqsave)(&hw->slot->lock);

	return rk_mpp_slot_running_locked(hw->slot) == job;
}

/* Hard interrupt handlers use this, and they hold io.lock. */
void rk_mpp_hw_get_activity(struct rk_mpp_hw *hw,
			    struct rk_mpp_hw_activity *activity)
{
	struct rk_mpp_job *job;

	*activity = (struct rk_mpp_hw_activity) {
		.client_type = RK_MPP_DEVICE_BUTT,
	};

	guard(spinlock_irqsave)(&hw->slot->lock);
	job = rk_mpp_slot_running_locked(hw->slot);
	if (!job)
		return;
	activity->session_id = job->session->id;
	activity->job_id = job->id;
	activity->client_type = job->client_type;
	activity->start_ns = job->hw_start_ns;
	if (READ_ONCE(job->rkvdec2.hard.started))
		activity->descriptor =
			lower_32_bits(job->rkvdec2.hard.desc_iova);
}

/*
 * The coordinator that the job on @hw belongs to, or NULL.  The job keeps it
 * alive, also when it is offline already.  The caller puts it.
 */
struct rk_mpp_hw *rk_mpp_hw_get_active_ccu(struct rk_mpp_hw *hw)
{
	struct rk_mpp_hw *ccu;

	guard(spinlock_irqsave)(&hw->slot->lock);
	ccu = hw->slot->job ? hw->slot->job->rkvdec2.ccu : NULL;
	rk_mpp_hw_get(ccu);

	return ccu;
}

/**
 * rk_mpp_job_may_start - has nothing come up that forbids to start a job?
 * @hw: its core
 * @job: the job
 *
 * Nobody waits for the answer: what cancels a job or takes a core away goes on to
 * end the job that runs.  Asking again after every long wait only saves work.
 *
 * Return: 0, or why the job must not start
 */
int rk_mpp_job_may_start(const struct rk_mpp_hw *hw, const struct rk_mpp_job *job)
{
	if (READ_ONCE(job->canceled))
		return -ECANCELED;

	return rk_mpp_hw_usable(hw) ? 0 : -ENODEV;
}

/**
 * rk_mpp_hw_install_job - put a job into the slot of its core
 * @hw: the core; its run_lock is held
 * @job: the job
 *
 * Do this before the hardware can work on the job: from here on, every way for
 * a job to end finds it.
 *
 * Return: 0, or a negative error if the job must not start
 */
int rk_mpp_hw_install_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	struct rk_mpp_slot *slot = hw->slot;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (!rk_mpp_hw_ccu_online(job->session->srv, hw))
		return -ENODEV;

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&slot->lock);
	ret = rk_mpp_job_may_start(hw, job);
	if (ret)
		return ret;
	/*
	 * A provider fault worker owns the idle-looking slot until it has reset
	 * the engine and refreshed the IOMMU.  Admitting a replacement here could
	 * refresh translations under live DMA.
	 */
	if (slot->job || slot->fault_pending)
		return -EBUSY;

	rk_mpp_slot_install_locked(slot, job);
	slot->fault_generation = 0;
	hw->io.irq_status = 0;

	return 0;
}

/**
 * rk_mpp_job_power_on - power a core for the job that is about to start on it
 * @hw: the core; its run_lock is held
 * @job: the job
 *
 * Return: 0, or a negative error if the job must not start
 */
int rk_mpp_job_power_on(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	int ret;

	ret = rk_mpp_hw_power_on(hw);
	if (ret)
		return ret;
	job->powered = true;

	return rk_mpp_job_may_start(hw, job);
}

/**
 * rk_mpp_hw_renew_job - let the job on a core start once more
 * @hw: the core.  Its run_lock is held, it runs a job, and it has stopped.
 *
 * The job stays where it is and gets a new generation, so nothing that was meant
 * for the last run can hit the next one, and the next start gets a full
 * watchdog window.
 */
void rk_mpp_hw_renew_job(struct rk_mpp_hw *hw)
{
	struct rk_mpp_slot *slot = hw->slot;

	lockdep_assert_held(&hw->run_lock);
	rk_mpp_hw_disarm_watchdog(hw);

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&slot->lock);
	rk_mpp_slot_new_run_locked(slot);
	slot->fault_pending = false;
	slot->fault_generation = 0;
	hw->io.irq_status = 0;
}

/*
 * The job on @hw is about to start.  First the deadline, then the timer: the
 * expiry for an earlier job can come late, and then has to find a job that is
 * not overdue.
 */
void rk_mpp_hw_arm_watchdog(struct rk_mpp_hw *hw)
{
	const unsigned long timeout = msecs_to_jiffies(RK_MPP_WORK_TIMEOUT_MS);

	lockdep_assert_held(&hw->run_lock);
	scoped_guard(spinlock_irqsave, &hw->slot->lock)
		hw->slot->deadline = jiffies + timeout;
	mod_delayed_work(system_percpu_wq, &hw->slot->timeout_work, timeout);
}

/* Does not wait: a watchdog that is running already finds no overdue job. */
void rk_mpp_hw_disarm_watchdog(struct rk_mpp_hw *hw)
{
	cancel_delayed_work(&hw->slot->timeout_work);
}

/* Nothing starts on @hw any more; the caller must not hold its run_lock. */
void rk_mpp_hw_disarm_watchdog_sync(struct rk_mpp_hw *hw)
{
	cancel_delayed_work_sync(&hw->slot->timeout_work);
}

/* The number of the run that is installed on @hw; run_lock held. */
u64 rk_mpp_hw_generation(struct rk_mpp_hw *hw)
{
	lockdep_assert_held(&hw->run_lock);

	return hw->slot->generation;
}

/**
 * rk_mpp_hw_start - start the job that is installed on a core
 * @hw: the core; its run_lock is held and its registers are written
 * @value: what to write
 * @reg: the START register, as an offset into the first register block
 *
 * From the moment START is written, an interrupt can arrive and the watchdog
 * must be running, so both come first.
 *
 * Return: 0, or a negative error; then nothing was written and nothing is armed.
 */
int rk_mpp_hw_start(struct rk_mpp_hw *hw, u32 value, u32 reg)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);
	rk_mpp_hw_arm_watchdog(hw);
	ret = rk_mpp_hw_open_window(hw, rk_mpp_hw_generation(hw));
	if (ret) {
		rk_mpp_hw_disarm_watchdog(hw);
		return ret;
	}
	/* Every register and the watchdog must be visible before START. */
	wmb();
	writel(value, hw->regs[0] + reg);

	return 0;
}

static struct rk_mpp_job *rk_mpp_slot_claim_locked(struct rk_mpp_hw *hw,
						   struct rk_mpp_end *end)
{
	struct rk_mpp_slot *slot = hw->slot;
	struct rk_mpp_job *job = rk_mpp_slot_running_locked(slot);
	bool applies = job && (!end->job || end->job == job);

	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->io.lock);
	switch (end->reason) {
	case RK_MPP_END_IOMMU_FAULT:
		if (!slot->fault_pending)
			return ERR_PTR(-EALREADY);
		/* It may have hit an idle core, or a run that is over. */
		applies &= slot->fault_generation == slot->generation;
		slot->fault_pending = false;
		slot->fault_generation = 0;
		break;
	case RK_MPP_END_TIMEOUT:
		/* The timer may have expired for an earlier job. */
		applies &= !time_before(jiffies, slot->deadline);
		fallthrough;
	case RK_MPP_END_IRQ:
		/* A fault says more about the job than these two. */
		applies &= !slot->fault_pending;
		break;
	default:
		break;
	}
	if (!applies)
		return ERR_PTR(-ENOENT);

	slot->ending = true;
	end->irq_status = hw->io.irq_status;
	hw->io.irq_status = 0;

	return job;
}

/**
 * rk_mpp_slot_claim - decide whether a reason to end a job applies
 * @hw: the core; its run_lock is held
 * @end: the reason, and which job it is about.  Gets the interrupt status.
 *
 * The job stays in the slot, but no other event can act on it any more.  Follow
 * up with rk_mpp_hw_retire() or rk_mpp_slot_unclaim() before run_lock is
 * released.
 *
 * Return: the job to end; -ENOENT if @end does not apply; -EALREADY for a fault
 * that has been dealt with
 */
struct rk_mpp_job *rk_mpp_slot_claim(struct rk_mpp_hw *hw,
				     struct rk_mpp_end *end)
{
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);

	return rk_mpp_slot_claim_locked(hw, end);
}

/*
 * The hardware could not be stopped.  The job keeps its slot, its buffers and
 * its power, because the hardware may still use them.
 */
void rk_mpp_slot_unclaim(struct rk_mpp_hw *hw, const struct rk_mpp_end *end)
{
	struct rk_mpp_slot *slot = hw->slot;

	lockdep_assert_held(&hw->run_lock);
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&slot->lock);
	slot->ending = false;
	hw->io.irq_status = 0;
	/* The claim took the fault, and nobody has dealt with it. */
	if (end->reason == RK_MPP_END_IOMMU_FAULT)
		slot->fault_pending = true;
	if (slot->fault_pending)
		slot->fault_generation = slot->generation;
}

/**
 * rk_mpp_hw_peek_irq_job - look at the job that an interrupt is about
 * @hw: the core; its run_lock is held
 * @irq_status: gets what the interrupt handler recorded
 * @generation: gets the number of the run; may be NULL
 * @fault_pending: gets whether a fault is about to end the job instead
 *
 * Return: the job, or NULL if there is nothing to do
 */
struct rk_mpp_job *
rk_mpp_hw_peek_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       u64 *generation, bool *fault_pending)
{
	lockdep_assert_held(&hw->run_lock);
	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	*irq_status = hw->io.irq_status;
	if (generation)
		*generation = hw->slot->generation;
	*fault_pending = hw->slot->fault_pending;
	if (!*irq_status || *fault_pending)
		return NULL;

	return rk_mpp_slot_running_locked(hw->slot);
}

/**
 * rk_mpp_hw_take_irq_job - claim the job that an interrupt has finished
 * @hw: the core; its run_lock is held
 * @irq_status: gets what the interrupt handler recorded; may be NULL
 * @fault_pending: gets whether a fault is about to end the job instead
 *
 * Return: the job, or NULL if there is nothing to do
 */
struct rk_mpp_job *
rk_mpp_hw_take_irq_job(struct rk_mpp_hw *hw, u32 *irq_status,
		       bool *fault_pending)
{
	struct rk_mpp_end end = { .reason = RK_MPP_END_IRQ };
	struct rk_mpp_job *job;
	u32 status;

	guard(raw_spinlock_irqsave)(&hw->io.lock);
	guard(spinlock)(&hw->slot->lock);
	*fault_pending = hw->slot->fault_pending;
	if (*fault_pending)
		return NULL;

	status = hw->io.irq_status;
	if (irq_status)
		*irq_status = status;
	if (!status)
		return NULL;
	job = rk_mpp_slot_claim_locked(hw, &end);
	/* Without a job, the interrupt was spurious. */
	hw->io.irq_status = 0;

	return IS_ERR(job) ? NULL : job;
}

/* Stop the core running @job, the way this kind of core needs it. */
static int rk_mpp_hw_stop_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	if (hw->ops->stop)
		return hw->ops->stop(hw, job);

	return rk_mpp_hw_stop_and_recover(hw);
}

/*
 * @job did not start.  Take back what its core has done for it; what else it got
 * goes when the scheduler completes it.  If somebody else's job is in the slot,
 * that one is left alone.
 *
 * Return: @err.  Or 0, if the core may be at work and cannot be stopped: it then
 * keeps the job, as if that had started.  Remove and shutdown try again.
 */
static int rk_mpp_hw_undo_start(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				int err)
{
	/* The interrupt thread takes run_lock, so this cannot wait for it. */
	bool paused = rk_mpp_hw_pause_irq_nosync(hw);
	int ret;

	if (job->maybe_started) {
		ret = rk_mpp_hw_stop_job(hw, job);
		if (ret) {
			rk_mpp_hw_fail(hw, ret);
			return 0;
		}
	}
	if (job->powered)
		rk_mpp_hw_power_off(hw);
	job->powered = false;
	if (rk_mpp_hw_runs_job(hw, job)) {
		rk_mpp_hw_disarm_watchdog(hw);
		rk_mpp_job_put(rk_mpp_slot_clear(hw));
	}
	rk_mpp_hw_resume_irq(hw, paused);

	return err;
}

static int rk_mpp_hw_start_job_locked(struct rk_mpp_hw *hw,
				      struct rk_mpp_hw *group,
				      struct rk_mpp_job *job)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);
	ret = rk_mpp_job_may_start(hw, job);
	if (ret)
		return ret;
	ret = hw->ops->start(hw, job, group);
	if (ret)
		return rk_mpp_hw_undo_start(hw, job, ret);
	rk_mpp_count_started_core(job);

	return 0;
}

/**
 * rk_mpp_hw_start_job - the one way for a job to get onto its core
 * @hw: the core it was given to
 * @job: a job that the scheduler took off the queue
 *
 * Return: 0 if the core has the job now, and whoever ends it there completes it;
 * otherwise a negative error, and the caller completes it
 */
int rk_mpp_hw_start_job(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	const struct rk_mpp_group_ops *group_ops = hw->group_ops;
	struct rk_mpp_hw *group = NULL;
	int ret;

	if (group_ops)
		group = group_ops->lock(hw);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_start_job_locked(hw, group, job);
	mutex_unlock(&hw->run_lock);
	if (group)
		group_ops->unlock(group);

	return ret;
}

/**
 * rk_mpp_hw_retire - the one way for a job to leave its core
 * @hw: the core; its run_lock is held
 * @job: its job, which the caller has claimed
 * @end: what the claim was for, and the result
 * @stop: the hardware may still work on @job; stop it first
 *
 * If the core cannot be stopped, nothing is released: the slot keeps the job, its
 * buffers and its power.  Remove and shutdown try again.
 *
 * Return: 0, or why the core did not stop
 */
int rk_mpp_hw_retire(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
		     const struct rk_mpp_end *end, bool stop)
{
	int ret = 0;

	lockdep_assert_held(&hw->run_lock);
	/* The sibling must not pair with @job in the middle of this. */
	if (hw->pair_lock)
		mutex_lock(hw->pair_lock);
	if (stop)
		ret = rk_mpp_hw_stop_job(hw, job);
	if (ret) {
		rk_mpp_slot_unclaim(hw, end);
		rk_mpp_hw_fail(hw, ret);
	} else {
		rk_mpp_hw_power_off(hw);
		rk_mpp_slot_clear(hw);
		rk_mpp_job_complete(job, end->reason, end->result);
		rk_mpp_job_put(job);
	}
	if (hw->pair_lock)
		mutex_unlock(hw->pair_lock);

	return ret;
}

/* Tell people about an ending that is not a normal one. */
static void rk_mpp_hw_report_end(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				 const struct rk_mpp_end *end)
{
	bool finished;

	switch (end->reason) {
	case RK_MPP_END_TIMEOUT:
		/* Stopping a chain can show that only the interrupt was missing. */
		finished = end->result != -ETIMEDOUT;
		rk_mpp_debug_record_job(job, RK_MPP_DEBUG_TIMEOUT, -ETIMEDOUT,
					0, finished);
		if (finished)
			break;
		atomic_inc(&hw->srv->counters.timeout_count);
		dev_err_ratelimited(hw->dev, "client %u job %u timed out\n",
				    job->client_type, job->id);
		break;
	case RK_MPP_END_IOMMU_FAULT:
		dev_err_ratelimited(hw->dev,
				    "client %u job %u failed on IOMMU fault\n",
				    job->client_type, job->id);
		break;
	default:
		break;
	}
}

static int rk_mpp_hw_end_job_locked(struct rk_mpp_hw *hw,
				    struct rk_mpp_hw *group,
				    const struct rk_mpp_end *end)
{
	struct rk_mpp_end own = *end;
	struct rk_mpp_job *job;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	job = rk_mpp_slot_claim(hw, &own);
	if (IS_ERR(job))
		return PTR_ERR(job);
	rk_mpp_hw_disarm_watchdog(hw);

	if (group) {
		ret = hw->group_ops->stop(group, job, &own);
		if (ret) {
			rk_mpp_slot_unclaim(hw, &own);
			rk_mpp_hw_fail(group, ret);
			return ret;
		}
	}
	rk_mpp_hw_report_end(hw, job, &own);

	return rk_mpp_hw_retire(hw, job, &own, true);
}

/*
 * A fault without a job.  VSI masks its fault source in the interrupt handler, so
 * the IOMMU needs a refresh before anything else may run.  Nothing resets the core
 * here, so a Rockchip IOMMU only gets its IOTLB flushed: whoever ended the job has
 * either reset the core and restored its MMU, or never started it.
 *
 * Return: the core can get jobs again
 */
static bool rk_mpp_hw_refresh_after_fault(struct rk_mpp_hw *hw)
{
	rk_mpp_hw_refresh_iommu(hw, false);

	return hw->iommu.domain && rk_mpp_hw_usable(hw);
}

/**
 * rk_mpp_hw_end_job - end what runs on a core, for any reason but an interrupt
 * @hw: the core
 * @end: the reason, the result, and which job is meant
 *
 * Return: 0 if the job is gone; -ENOENT if @end does not apply to what runs;
 * -EALREADY for a fault that has been dealt with; or why the core did not stop.
 * It then keeps the job.
 */
int rk_mpp_hw_end_job(struct rk_mpp_hw *hw, const struct rk_mpp_end *end)
{
	const struct rk_mpp_group_ops *group_ops = hw->group_ops;
	struct rk_mpp_hw *group = NULL;
	bool kick = false;
	bool paused;
	int ret;

	/* First: this waits for the interrupt thread, which takes the same locks. */
	paused = rk_mpp_hw_pause_irq(hw);
	if (group_ops)
		group = group_ops->lock(hw);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_end_job_locked(hw, group, end);
	if (ret == -ENOENT && end->reason == RK_MPP_END_IOMMU_FAULT)
		kick = rk_mpp_hw_refresh_after_fault(hw);
	rk_mpp_hw_resume_irq(hw, paused);
	mutex_unlock(&hw->run_lock);
	if (group) {
		group_ops->ended(group, hw, end, ret);
		group_ops->unlock(group);
	}
	if (kick)
		schedule_work(&hw->srv->sched_work);

	return ret;
}

/*
 * The same for a caller that has locked and stopped the group of @hw.  The
 * interrupt thread may be waiting for that lock, so this does not wait for it.
 */
int rk_mpp_hw_end_job_nosync(struct rk_mpp_hw *hw, const struct rk_mpp_end *end)
{
	bool paused = rk_mpp_hw_pause_irq_nosync(hw);
	int ret;

	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_end_job_locked(hw, NULL, end);
	rk_mpp_hw_resume_irq(hw, paused);
	mutex_unlock(&hw->run_lock);

	return ret;
}

/*
 * Session close and RESET_SESSION cancel a healthy frame for administrative
 * reasons.  Preempting it means pulsing the reset lines of an engine that is
 * still issuing bus transactions: this driver runs no engine-level stop in
 * front of the pulse (the vendor has one for RKVENC2 and RKVDEC2), and nothing
 * idles the core's bus port around it.  On a core whose pulse cannot be proven
 * to retire DMA the reset also ends in terminal isolation, which costs every
 * user that engine until reboot.  Such an abort therefore lets the frame retire
 * by itself first, on every core, so that only a frame which is already overdue
 * is ever reset.  A core that is already offline or quarantined has nothing left
 * to preserve.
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

/**
 * rk_mpp_hw_abort_job - make sure that a canceled job is over
 * @job: a job with job->canceled set, so it cannot start any more
 * @reason: why
 * @result: what userspace gets, unless something worse happened
 * @queue_owner: rk_mpp_job_dequeue() took the job off the queue for the caller
 *
 * Every job is completed by exactly one owner: by whoever took it off the queue
 * if it never reaches a core, else by whoever claims it there.  A job that is
 * neither ours nor on its core is with the scheduler, whose start fails.
 *
 * Return: false if its core did not stop; it then keeps the job
 */
bool rk_mpp_hw_abort_job(struct rk_mpp_job *job, enum rk_mpp_end_reason reason,
			 int result, bool queue_owner)
{
	const struct rk_mpp_end end = {
		.reason = reason, .result = result, .job = job,
	};
	struct rk_mpp_hw *hw = rk_mpp_job_get_hw(job);
	int ret = -ENOENT;

	if (hw) {
		/*
		 * Its interrupt or its watchdog ends the frame and wakes the
		 * session, and the cancellation still wins over a clean result.
		 * If the wait expires, the frame is overdue.
		 */
		if (!queue_owner && rk_mpp_hw_abort_defers_to_frame(hw, reason))
			wait_event_timeout(job->session->wait,
					   READ_ONCE(job->state) == RK_MPP_JOB_DONE,
					   msecs_to_jiffies(RK_MPP_ABORT_FRAME_WAIT_MS));
		ret = rk_mpp_hw_end_job(hw, &end);
		rk_mpp_hw_put(hw);
	}
	if (ret == -ENOENT && queue_owner)
		rk_mpp_job_complete(job, RK_MPP_END_START_FAILURE, result);

	return !ret || ret == -ENOENT;
}

/* End whatever runs on @hw.  Return: 0 if nothing does any more */
int rk_mpp_hw_abort_active(struct rk_mpp_hw *hw, int result,
			   enum rk_mpp_end_reason reason)
{
	const struct rk_mpp_end end = { .reason = reason, .result = result };
	int ret = rk_mpp_hw_end_job(hw, &end);

	return ret == -ENOENT ? 0 : ret;
}

VISIBLE_IF_KUNIT bool rk_mpp_hw_mark_iommu_fault(struct rk_mpp_hw *hw)
{
	struct rk_mpp_slot *slot = hw->slot;
	struct rk_mpp_job *job;

	guard(spinlock_irqsave)(&slot->lock);
	job = rk_mpp_slot_running_locked(slot);
	if (slot->fault_pending ||
	    (!job && hw->iommu.provider != RK_MPP_IOMMU_VSI))
		return false;

	slot->fault_pending = true;
	slot->fault_generation = job ? slot->generation : 0;
	if (!job && hw->srv)
		atomic_inc(&hw->srv->counters.iommu_idle_fault_count);

	return true;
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

static void rk_mpp_hw_iommu_fault_work(struct work_struct *work)
{
	struct rk_mpp_slot *slot =
		container_of(work, struct rk_mpp_slot, fault_work);

	rk_mpp_hw_end_job(slot->hw, &(struct rk_mpp_end) {
		.reason = RK_MPP_END_IOMMU_FAULT,
		.result = -EIO,
	});
}

static void rk_mpp_hw_timeout_work(struct work_struct *work)
{
	struct rk_mpp_slot *slot = container_of(to_delayed_work(work),
						struct rk_mpp_slot,
						timeout_work);

	rk_mpp_hw_end_job(slot->hw, &(struct rk_mpp_end) {
		.reason = RK_MPP_END_TIMEOUT,
		.result = -ETIMEDOUT,
	});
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
