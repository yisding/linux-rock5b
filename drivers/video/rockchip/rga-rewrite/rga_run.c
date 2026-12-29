// SPDX-License-Identifier: GPL-2.0-only
/*
 * One task on one core, from start to end.
 *
 * hw->run_lock serializes the start, the end and everything a run has mapped.
 * hw->active is the slot: the job whose current task has the core.  To write it
 * takes hw->run_lock and hw->job_lock, to read it either.  hw->job_lock also
 * protects what the hard interrupt and the fault hook record in the run.
 *
 * Interrupt thread, deadline, IOMMU fault, session close and unbind can all
 * want to end the same run: whoever takes its job out of the slot, by
 * rk_rga_run_claim(), does, by rk_rga_run_end().  Everybody else sees a run
 * only through the slot and under hw->job_lock, so it is never counted.
 *
 * Registers are behind hw->engine; no register name appears here.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

#define RK_RGA_JOB_TIMEOUT_MS		1000

/*
 * Take the active job off @hw if the event really concerns it.  An event that
 * comes late finds the next job: no interrupt recorded, no fault, a deadline
 * ahead.
 */
struct rk_rga_job *rk_rga_run_claim(struct rk_rga_hw *hw,
				    enum rk_rga_claim why,
				    const struct rk_rga_session *session)
{
	struct rk_rga_job *job;
	struct rk_rga_run *run;

	lockdep_assert_held(&hw->run_lock);
	guard(spinlock_irqsave)(&hw->job_lock);

	job = hw->active;
	if (!job)
		return NULL;
	run = &job->run;
	switch (why) {
	case RK_RGA_CLAIM_IRQ:
		if (!run->irq_seen)
			return NULL;
		break;
	case RK_RGA_CLAIM_RECOVER:
		if (!run->fault_seen &&
		    (run->irq_seen || time_before(jiffies, run->deadline)))
			return NULL;
		break;
	case RK_RGA_CLAIM_ABORT:
		if (session && job->session != session)
			return NULL;
		break;
	}
	hw->active = NULL;

	return job;
}

static void rk_rga_run_note_hw_time(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	struct rk_rga_run *run = &job->run;
	struct rk_rga_stats *stats = &hw->rga->stats;
	u64 elapsed;

	if (!run->start_ns)
		return;

	elapsed = ktime_get_ns() - run->start_ns;
	run->start_ns = 0;
	job->total_hw_elapsed_ns += elapsed;
	atomic64_add(elapsed, &stats->hw_total_core_ns[hw->index]);
	rk_rga_atomic64_max(&stats->hw_max_core_ns[hw->index], elapsed);
}

void rk_rga_job_record_hw_stats(struct rk_rga_job *job)
{
	struct rk_rga_service *rga = job->rga;
	u64 elapsed = job->total_hw_elapsed_ns;

	if (!elapsed)
		return;

	if (rga) {
		atomic64_add(elapsed, &rga->stats.hw_total_ns);
		rk_rga_atomic64_max(&rga->stats.hw_max_ns, elapsed);
	}
	job->total_hw_elapsed_ns = 0;
}

static void rk_rga_run_free_cmd(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	if (!run->cmd)
		return;

	dma_free_coherent(hw->dev, hw->engine->cmd_size, run->cmd,
			  run->cmd_dma);
	run->cmd = NULL;
	run->cmd_dma = 0;
}

/*
 * Every run ends here, after its @job was claimed.  @stopped: the engine can no
 * longer write to memory.  If it is not, nothing that the engine could still
 * reach may go: the job returns to the slot with all that it has, and a later
 * claim tries again.
 */
void rk_rga_run_end(struct rk_rga_hw *hw, struct rk_rga_job *job, bool stopped)
{
	struct rk_rga_run *run = &job->run;

	lockdep_assert_held(&hw->run_lock);
	if (!stopped) {
		guard(spinlock_irqsave)(&hw->job_lock);
		/* What was seen has been dealt with, as far as it could be. */
		run->irq_seen = false;
		hw->active = job;
		return;
	}

	rk_rga_run_note_hw_time(hw, job);
	if (!run->powered)
		return;
	rk_rga_run_unmap(hw, run);
	rk_rga_run_free_cmd(hw, run);
	rk_rga_hw_power_off(hw);
	run->powered = false;
}

/* Memory for the command words, zeroed.  The end of the run frees it. */
static int rk_rga_run_alloc_cmd(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	size_t size = hw->engine->cmd_size;

	run->cmd = dma_alloc_coherent(hw->dev, size, &run->cmd_dma, GFP_KERNEL);
	if (!run->cmd)
		return -ENOMEM;
	if (rk_rga_check_iova_span(run->cmd_dma, size, "command buffer", true))
		return -EOVERFLOW;

	atomic_inc(&hw->rga->stats.cmd_alloc_count);

	return 0;
}

/*
 * The slot is filled well before the task starts, so an interrupt the core had
 * latched earlier can already be recorded against it.  Drop that record with
 * the latch: only an interrupt the task itself raises may end it.
 */
VISIBLE_IF_KUNIT void rk_rga_run_forget_irq(struct rk_rga_hw *hw,
					    struct rk_rga_run *run)
{
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->engine->clear_irq(hw);
	memset(&run->irq, 0, sizeof(run->irq));
	run->irq_seen = false;
	spin_unlock_irqrestore(&hw->job_lock, flags);
}

/* Watch @run, which is in the slot. */
static void rk_rga_run_arm_deadline(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	unsigned long timeout = msecs_to_jiffies(RK_RGA_JOB_TIMEOUT_MS);

	guard(spinlock_irqsave)(&hw->job_lock);
	/* First, so that the work never runs ahead of it. */
	run->deadline = jiffies + timeout;
	mod_delayed_work(system_wq, &hw->timeout_work, timeout);
}

/* An interrupt while @run was in the core's slot; NULL if it was empty. */
VISIBLE_IF_KUNIT irqreturn_t rk_rga_hw_irq(struct rk_rga_hw *hw,
					   struct rk_rga_run *run)
{
	const struct rk_rga_engine *engine = hw->engine;
	struct rk_rga_irq irq = {};

	engine->read_irq(hw, &irq);
	if (run)
		engine->read_status(hw, &irq);
	if (!irq.done && !irq.error && !irq.progress)
		return IRQ_NONE;

	if (!run) {
		/* It belongs to nothing that still runs. */
		engine->clear_irq(hw);
		atomic_inc(&hw->rga->stats.irq_spurious_count);
		return IRQ_HANDLED;
	}
	if (!irq.done && !irq.error) {
		engine->ack_progress(hw);
		return IRQ_HANDLED;
	}

	run->irq_seen = true;
	engine->clear_irq(hw);
	/*
	 * RGA3 keeps running after an error, and its shared line stays enabled
	 * until the thread runs, so a DONE can follow.  It must not turn the
	 * failed task into a good one or skip its recovery reset.
	 */
	if (!run->irq.error) {
		run->irq = irq;
		if (irq.error)
			atomic_inc(&hw->rga->stats.irq_error_count);
	}

	return IRQ_WAKE_THREAD;
}

/* Start the plan with the task.  Mapping replaces the addresses in it. */
VISIBLE_IF_KUNIT void rk_rga_run_init_plan(struct rk_rga_run *run)
{
	const struct rk_rga_task *task = rk_rga_run_task(run);
	struct rk_rga_plan *plan = &run->plan;

	memset(plan, 0, sizeof(*plan));
	plan->req = *task->req;
	/* Emitters see the destination as it lies in memory. */
	plan->req.dst = rk_rga_canvas_dst(task->req);
	plan->gauss = task->gauss;
}

/* Add what @engine makes of the task to the plan, which has its addresses. */
VISIBLE_IF_KUNIT int rk_rga_run_finish_plan(struct rk_rga_run *run,
					    const struct rk_rga_engine *engine)
{
	int ret = engine->validate(rk_rga_run_task(run)->req,
				   &run->plan.profile);

	if (!ret && engine->finish_plan)
		engine->finish_plan(&run->plan);

	return ret;
}

/* Start the engine on a run whose command words are written. */
VISIBLE_IF_KUNIT int rk_rga_run_go(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	const struct rk_rga_engine *engine = hw->engine;

	lockdep_assert_held(&hw->run_lock);

	run->start_ns = ktime_get_ns();
	/* The deadline runs before the engine does: no start is unwatched. */
	rk_rga_run_arm_deadline(hw, run);
	/* The engine fetches the command words as soon as start() rings. */
	dma_wmb();
	if (engine->pre_start) {
		int ret = engine->pre_start(hw);

		if (ret) {
			cancel_delayed_work(&hw->timeout_work);
			run->start_ns = 0;
			return ret;
		}
	}
	/* Last, so that only what this run raises can end it. */
	rk_rga_run_forget_irq(hw, run);
	engine->start(hw, run);
	atomic_inc(&hw->rga->stats.started_job_count);
	atomic_inc(&hw->rga->stats.started_core_count[hw->index]);

	return 0;
}

/* Power, mappings and command words: all that a run needs to go. */
static int rk_rga_run_prepare(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	int ret;

	rk_rga_run_init_plan(run);

	/*
	 * Power the core before establishing its IOMMU mappings, and keep it
	 * powered until they are released again. The RGA IOMMU shares this
	 * core's power domain, and rk_iommu_zap_iova() skips the TLB shootdown
	 * entirely when pm_runtime_get_if_in_use() finds the IOMMU suspended.
	 * Mapping with the domain gated therefore installs page-table entries
	 * whose stale TLB lines are never invalidated. The vendor driver states
	 * the same rule: "Memory mapping needs to keep pd enabled."
	 */
	ret = rk_rga_hw_power_on(hw);
	if (ret)
		return ret;
	run->powered = true;

	ret = rk_rga_run_map(hw, run);
	if (ret)
		return ret;
	ret = rk_rga_run_finish_plan(run, hw->engine);
	if (ret)
		return ret;

	rk_rga_run_to_device(hw, run);

	ret = rk_rga_run_alloc_cmd(hw, run);
	if (ret)
		return ret;

	hw->engine->emit(&run->plan, run->cmd);

	return 0;
}

/*
 * Run @job, which dispatch has just put into the slot.  If that fails, the run
 * is over and the job is the caller's again.
 */
int rk_rga_run_start(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	int ret;

	lockdep_assert_held(&hw->run_lock);

	ret = rk_rga_run_prepare(hw, &job->run);
	if (!ret)
		ret = rk_rga_run_go(hw, &job->run);
	if (ret) {
		/* It is still there: to take it would have needed run_lock. */
		rk_rga_run_claim(hw, RK_RGA_CLAIM_ABORT, NULL);
		rk_rga_run_end(hw, job, true);
	}

	return ret;
}

irqreturn_t rk_rga_irq_handler(int irq, void *data)
{
	struct rk_rga_hw *hw = data;
	irqreturn_t ret;
	unsigned long flags;

	/* Teardown may briefly balance a quarantined IRQ before freeing it. */
	if (unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;

	spin_lock_irqsave(&hw->job_lock, flags);
	/*
	 * A peer on the shared level line (the RGA3 IOMMU) can refire after
	 * this core's clocks are gated, and probe registers the handler
	 * before the first power-on.  An unpowered core cannot own the
	 * interrupt, and reading its registers would stall the bus.
	 */
	if (!hw->regs_live_count) {
		spin_unlock_irqrestore(&hw->job_lock, flags);
		return IRQ_NONE;
	}
	ret = rk_rga_hw_irq(hw, hw->active ? &hw->active->run : NULL);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (ret == IRQ_WAKE_THREAD)
		atomic_inc(&hw->rga->stats.irq_count);

	return ret;
}

/*
 * Retire a job whose current task has just ended, and drop hw->run_lock.
 *
 * A multi-task request whose task succeeded goes back on the queue for its
 * next task; anything else completes. Both the completion IRQ and the watchdog
 * recovery path end this way. The recovery path used to complete
 * unconditionally, so a salvaged completion reported a request whose remaining
 * tasks never ran as a success.
 */
static void rk_rga_hw_finish_job_locked(struct rk_rga_hw *hw,
					struct rk_rga_job *job, int result)
{
	struct rk_rga_session *session = job->session;
	bool requeued = false;

	if (!result && job->current_task + 1 < job->task_count) {
		rk_rga_job_release_hw(job);
		requeued = session && rk_rga_session_begin_job_dispatch(session);
		if (requeued)
			job->current_task++;
		else
			result = -EFAULT;
	}

	mutex_unlock(&hw->run_lock);

	if (requeued) {
		rk_rga_sched_queue_ref(job, false);
		rk_rga_session_end_job_dispatch(session);
	} else {
		rk_rga_job_complete_queued(job, result);
	}
	rk_rga_sched_dispatch(hw);
	/*
	 * A reset that stopped DMA can still have quarantined the core, when
	 * its MMU could not be put back into translation.  The dispatch above
	 * then failed the queue; work blocked in acquire needs the same.
	 */
	if (READ_ONCE(hw->recovery_failed))
		rk_rga_jobs_abort_stranded(hw->rga, -EIO);
}

irqreturn_t rk_rga_irq_thread(int irq, void *data)
{
	struct rk_rga_hw *hw = data;
	struct rk_rga_job *job;
	struct rk_rga_run *run;
	int reset_ret = 0;
	int result;

	atomic_inc(&hw->rga->stats.irq_thread_count);
	mutex_lock(&hw->run_lock);
	job = rk_rga_run_claim(hw, RK_RGA_CLAIM_IRQ, NULL);
	if (!job) {
		mutex_unlock(&hw->run_lock);
		return IRQ_HANDLED;
	}

	run = &job->run;
	cancel_delayed_work(&hw->timeout_work);
	result = run->fault_seen ? -EIO : run->irq.error;
	if (run->irq.error && hw->engine->report_error)
		hw->engine->report_error(hw, &run->irq);
	if (result) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		/* Prevent a failed reset from retriggering on powered-off MMIO. */
		if (reset_ret)
			rk_rga_hw_quarantine_irq(hw);
	}
	rk_rga_run_end(hw, job, !reset_ret);
	if (reset_ret) {
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_jobs_abort_stranded(hw->rga, -EIO);
		return IRQ_HANDLED;
	}
	rk_rga_hw_finish_job_locked(hw, job, result);

	return IRQ_HANDLED;
}

/* In the hard interrupt of the IOMMU.  Without a job there is nothing to end. */
bool rk_rga_hw_mark_iommu_fault(struct rk_rga_hw *hw)
{
	guard(spinlock_irqsave)(&hw->job_lock);
	if (!hw->active)
		return false;
	hw->active->run.fault_seen = true;

	return true;
}

/*
 * End the run whose deadline has passed or whose IOMMU has reported a fault.
 * Either way the engine is reset, because it may still be at work.
 */
static void rk_rga_hw_recover(struct rk_rga_hw *hw)
{
	struct rk_rga_irq irq = {};
	struct rk_rga_job *job;
	unsigned long flags;
	bool irq_disabled;
	int reset_ret;
	int result;

	/* This waits for the interrupt thread, which takes run_lock. */
	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	job = rk_rga_run_claim(hw, RK_RGA_CLAIM_RECOVER, NULL);
	if (!job) {
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return;
	}

	spin_lock_irqsave(&hw->job_lock, flags);
	hw->engine->read_irq(hw, &irq);
	hw->engine->read_status(hw, &irq);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (job->run.fault_seen) {
		cancel_delayed_work(&hw->timeout_work);
		result = -EIO;
		dev_err(hw->dev, "job failed on IOMMU fault\n");
	} else {
		atomic_inc(&hw->rga->stats.timeout_count);
		/*
		 * The task may have ended after all, with its interrupt held
		 * back by the masked line.  Then report what the engine says;
		 * the reset below clears the latch.
		 */
		result = irq.done ? irq.error : -EBUSY;
	}

	reset_ret = rk_rga_hw_reset_for_recovery(hw);
	rk_rga_run_end(hw, job, !reset_ret);
	rk_rga_hw_enable_irq(hw, irq_disabled);
	if (reset_ret) {
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_jobs_abort_stranded(hw->rga, -EIO);
		return;
	}
	rk_rga_hw_finish_job_locked(hw, job, result);
}

void rk_rga_hw_timeout_work(struct work_struct *work)
{
	rk_rga_hw_recover(container_of(to_delayed_work(work), struct rk_rga_hw,
				       timeout_work));
}

void rk_rga_hw_iommu_fault_work(struct work_struct *work)
{
	rk_rga_hw_recover(container_of(work, struct rk_rga_hw,
				       iommu_fault_work));
}
