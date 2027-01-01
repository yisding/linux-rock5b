// SPDX-License-Identifier: GPL-2.0-only
/*
 * One task on one core, from start to end.
 *
 * hw->run_lock serializes the start, the end and everything a run has mapped.
 * hw->active is the slot: the job whose current task has the core.  To write it
 * takes hw->run_lock and hw->job_lock, to read it either.  hw->job_lock also
 * protects what the hard interrupt and the fault hook record in the run.
 *
 * hw->end_work, session close and unbind can all want to end the same run:
 * whoever takes its job out of the slot, by rk_rga_run_claim(), does, by
 * rk_rga_run_end().  Everybody else sees a run only through the slot and under
 * hw->job_lock, so it is never counted.
 *
 * hw->end_work watches the slot: it is armed when a run has started, sent off at
 * once by its interrupt or an IOMMU fault, and disarmed by the claim.  It is a
 * worker and no interrupt thread, because the end of a run unmaps its buffers and
 * starts the next one.  That takes milliseconds, which at the real-time priority
 * of an interrupt thread would keep everything else off the CPU.
 *
 * Registers are behind hw->engine; no register name appears here.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

#define RK_RGA_JOB_TIMEOUT_MS		1000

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
	 * RGA3 keeps running after an error, so a DONE can follow before the run
	 * is ended.  It must not turn the failed task into a good one or skip
	 * its recovery reset.
	 */
	if (!run->irq.error) {
		run->irq = irq;
		if (irq.error)
			atomic_inc(&hw->rga->stats.irq_error_count);
	}

	return IRQ_HANDLED;
}

/*
 * Is it time to end @run?  At its deadline, look at the engine as the interrupt
 * would: the task can be done, and only its interrupt has not got through.
 */
static bool rk_rga_run_is_due(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	lockdep_assert_held(&hw->job_lock);

	if (run->irq_seen || run->fault_seen)
		return true;
	if (time_before(jiffies, run->deadline))
		return false;

	atomic_inc(&hw->rga->stats.timeout_count);
	rk_rga_hw_irq(hw, run);

	return true;
}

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

	lockdep_assert_held(&hw->run_lock);
	guard(spinlock_irqsave)(&hw->job_lock);

	job = hw->active;
	if (!job)
		return NULL;
	switch (why) {
	case RK_RGA_CLAIM_DUE:
		if (!rk_rga_run_is_due(hw, &job->run))
			return NULL;
		break;
	case RK_RGA_CLAIM_ABORT:
		if (session && job->session != session)
			return NULL;
		break;
	}
	hw->active = NULL;
	cancel_delayed_work(&hw->end_work);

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
 * claim tries again.  An error says that the output of a run which went well did
 * not reach its buffer.
 */
int rk_rga_run_end(struct rk_rga_hw *hw, struct rk_rga_job *job, bool stopped)
{
	struct rk_rga_run *run = &job->run;
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (!stopped) {
		guard(spinlock_irqsave)(&hw->job_lock);
		/* This interrupt has been answered: only a new one counts. */
		run->irq_seen = false;
		hw->active = job;
		return 0;
	}

	rk_rga_run_note_hw_time(hw, job);
	if (!run->powered)
		return 0;
	ret = rk_rga_run_unmap(hw, run);
	rk_rga_run_free_cmd(hw, run);
	rk_rga_hw_power_off(hw);
	run->powered = false;

	return ret;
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

/*
 * Watch @run, which has just been started.  Not before, because whoever starts it
 * can lose the CPU for a long time, and the engine must not pay for that.  Nothing
 * can end the run until the caller drops run_lock, so it does not run unwatched.
 */
static void rk_rga_run_arm_deadline(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	const unsigned long timeout = msecs_to_jiffies(RK_RGA_JOB_TIMEOUT_MS);

	guard(spinlock_irqsave)(&hw->job_lock);
	run->deadline = jiffies + timeout;
	/* An interrupt or a fault may have sent the work off already. */
	if (!run->irq_seen && !run->fault_seen)
		mod_delayed_work(rk_rga_wq, &hw->end_work, timeout);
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
	memcpy(plan->gauss, task->gauss, sizeof(plan->gauss));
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

	/* The engine fetches the command words as soon as start() rings. */
	dma_wmb();
	if (engine->pre_start) {
		int ret = engine->pre_start(hw);

		if (ret)
			return ret;
	}
	/* Last, so that only what this run raises can end it. */
	rk_rga_run_forget_irq(hw, run);
	run->start_ns = ktime_get_ns();
	engine->start(hw, run);
	rk_rga_run_arm_deadline(hw, run);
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
	atomic_inc(&hw->rga->stats.power_cycle_count);

	ret = rk_rga_run_map(hw, run);
	if (ret)
		return ret;
	ret = rk_rga_run_finish_plan(run, hw->engine);
	if (ret)
		return ret;

	ret = rk_rga_run_to_device(hw, run);
	if (ret)
		return ret;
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
	struct rk_rga_run *run;
	irqreturn_t ret;

	/* Remove unmasks the line of a dead core before it frees the interrupt. */
	if (unlikely(READ_ONCE(hw->recovery_failed)))
		return IRQ_HANDLED;

	guard(spinlock_irqsave)(&hw->job_lock);
	/*
	 * A peer on the shared level line (the RGA3 IOMMU) can refire after
	 * this core's clocks are gated, and probe registers the handler
	 * before the first power-on.  An unpowered core cannot own the
	 * interrupt, and reading its registers would stall the bus.
	 */
	if (!hw->regs_live_count)
		return IRQ_NONE;

	run = hw->active ? &hw->active->run : NULL;
	ret = rk_rga_hw_irq(hw, run);
	if (ret == IRQ_HANDLED && run && run->irq_seen) {
		atomic_inc(&hw->rga->stats.irq_count);
		mod_delayed_work(rk_rga_wq, &hw->end_work, 0);
	}

	return ret;
}

/* In the hard interrupt of the IOMMU.  Without a job there is nothing to end. */
void rk_rga_hw_note_fault(struct rk_rga_hw *hw)
{
	guard(spinlock_irqsave)(&hw->job_lock);
	if (!hw->active)
		return;
	hw->active->run.fault_seen = true;
	mod_delayed_work(rk_rga_wq, &hw->end_work, 0);
}

/* What the run that was claimed when it was due ends with. */
static int rk_rga_run_result(struct rk_rga_hw *hw, const struct rk_rga_run *run)
{
	if (run->fault_seen) {
		dev_err(hw->dev, "job failed on IOMMU fault\n");
		return -EIO;
	}
	if (!run->irq_seen)
		return -EBUSY;
	if (run->irq.error && hw->engine->report_error)
		hw->engine->report_error(hw, &run->irq);

	return run->irq.error;
}

/* End the run that is done, has hit an IOMMU fault or is overdue. */
void rk_rga_hw_end_work(struct work_struct *work)
{
	struct rk_rga_hw *hw = container_of(to_delayed_work(work),
					    struct rk_rga_hw, end_work);
	struct rk_rga_job *job;
	bool stopped;
	int result;
	int ret;

	mutex_lock(&hw->run_lock);
	job = rk_rga_run_claim(hw, RK_RGA_CLAIM_DUE, NULL);
	if (!job) {
		mutex_unlock(&hw->run_lock);
		return;
	}

	result = rk_rga_run_result(hw, &job->run);
	/* After a task that went well the engine is idle. */
	stopped = !result || !rk_rga_hw_reset_for_recovery(hw);
	ret = rk_rga_run_end(hw, job, stopped);
	mutex_unlock(&hw->run_lock);

	rk_rga_sched_run_done(hw, stopped ? job : NULL, result ?: ret);
}
