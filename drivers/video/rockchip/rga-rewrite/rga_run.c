// SPDX-License-Identifier: GPL-2.0-only
/*
 * One task on one core, from start to end.
 *
 * hw->run_lock serializes the start, the end and everything a run has mapped.
 * hw->job_lock protects the slot (active_ref) and what the hard interrupt
 * records.  Interrupt thread, deadline, IOMMU fault, session close and unbind
 * can all want to end the same run: whoever takes it out of the slot under
 * job_lock does, by rk_rga_run_end().  A reference names a run and its
 * generation, so one that comes late cannot mistake the next run for its own.
 *
 * Registers are behind hw->engine; no register name appears here.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

#define RK_RGA_JOB_TIMEOUT_MS		1000

struct rk_rga_fault_event {
	struct list_head node;
	struct rk_rga_run_ref ref;
};

static void rk_rga_run_init(struct rk_rga_run *run, struct rk_rga_job *job)
{
	INIT_LIST_HEAD(&run->job_link);
	refcount_set(&run->refs, 1);
	run->job = job;
	run->hw = NULL;
	run->generation = 0;
	run->state = RK_RGA_RUN_UNINSTALLED;
}

void rk_rga_job_init_first_run(struct rk_rga_job *job)
{
	INIT_LIST_HEAD(&job->runs);
	rk_rga_run_init(&job->first_run, job);
	list_add_tail(&job->first_run.job_link, &job->runs);
	WRITE_ONCE(job->run, &job->first_run);
}

struct rk_rga_run *rk_rga_run_alloc(struct rk_rga_job *job)
{
	struct rk_rga_run *run;

	run = kzalloc(sizeof(*run), GFP_KERNEL);
	if (!run)
		return NULL;
	rk_rga_run_init(run, job);
	list_add_tail(&run->job_link, &job->runs);

	return run;
}

VISIBLE_IF_KUNIT bool rk_rga_run_ref_empty(const struct rk_rga_run_ref *ref)
{
	return ref && !ref->run && !ref->generation;
}

static bool rk_rga_run_ref_valid(const struct rk_rga_run_ref *ref)
{
	return ref && ref->run && ref->generation && ref->run->job;
}

VISIBLE_IF_KUNIT bool rk_rga_run_ref_get(struct rk_rga_run_ref *ref,
					 struct rk_rga_run *run)
{
	struct rk_rga_job *job;

	if (!rk_rga_run_ref_empty(ref) || !run || !run->generation)
		return false;
	job = run->job;
	if (!job || !refcount_inc_not_zero(&run->refs))
		return false;
	rk_rga_job_get(job);
	ref->run = run;
	ref->generation = run->generation;

	return true;
}

VISIBLE_IF_KUNIT bool rk_rga_run_ref_clone(struct rk_rga_run_ref *dst,
					   const struct rk_rga_run_ref *src)
{
	if (!rk_rga_run_ref_empty(dst) || !rk_rga_run_ref_valid(src) ||
	    src->generation != src->run->generation ||
	    !refcount_inc_not_zero(&src->run->refs))
		return false;
	rk_rga_job_get(src->run->job);
	*dst = *src;

	return true;
}

static bool rk_rga_run_ref_move(struct rk_rga_run_ref *dst,
				struct rk_rga_run_ref *src)
{
	if (!rk_rga_run_ref_empty(dst) || !rk_rga_run_ref_valid(src))
		return false;
	*dst = *src;
	memset(src, 0, sizeof(*src));

	return true;
}

VISIBLE_IF_KUNIT bool rk_rga_run_ref_put(struct rk_rga_run_ref *ref)
{
	struct rk_rga_run *run;
	struct rk_rga_job *job;

	if (!rk_rga_run_ref_valid(ref))
		return false;
	run = ref->run;
	job = run->job;
	WARN_ON_ONCE(ref->generation != run->generation);
	if (WARN_ON_ONCE(!refcount_dec_not_one(&run->refs)))
		return false;
	memset(ref, 0, sizeof(*ref));
	rk_rga_job_put(job);

	return true;
}

VISIBLE_IF_KUNIT bool rk_rga_run_retire(struct rk_rga_run *run)
{
	if (!run || run->state != RK_RGA_RUN_CLAIMED)
		return false;
	run->state = RK_RGA_RUN_RETIRED;

	return true;
}

const struct rga_req *
rk_rga_job_validation_task(const struct rk_rga_job *job, u32 task_index,
			   struct rga_req *validation_task)
{
	if (!job->task_imports)
		return &job->tasks[task_index];

	*validation_task = job->tasks[task_index];
	rk_rga_task_use_import_identities(validation_task,
					  &job->task_imports[task_index]);

	return validation_task;
}

static struct rk_rga_run *
rk_rga_hw_active_run_locked(const struct rk_rga_hw *hw)
{
	lockdep_assert_held(&hw->job_lock);

	return hw->active_ref.run;
}

struct rk_rga_job *
rk_rga_hw_active_job_locked(const struct rk_rga_hw *hw)
{
	struct rk_rga_run *run = rk_rga_hw_active_run_locked(hw);

	return run ? run->job : NULL;
}

static u64 rk_rga_hw_active_generation_locked(const struct rk_rga_hw *hw)
{
	lockdep_assert_held(&hw->job_lock);

	return hw->active_ref.generation;
}

bool rk_rga_hw_install_active_locked(struct rk_rga_hw *hw,
				     struct rk_rga_run *run)
{
	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->job_lock);

	if (WARN_ON_ONCE(!rk_rga_run_ref_empty(&hw->active_ref)) ||
	    WARN_ON_ONCE(!run || run->state != RK_RGA_RUN_UNINSTALLED ||
			 run != READ_ONCE(run->job->run)))
		return false;
	hw->activation_generation_seq++;
	if (!hw->activation_generation_seq)
		hw->activation_generation_seq++;
	run->generation = hw->activation_generation_seq;
	run->state = RK_RGA_RUN_SLOTTED;
	if (WARN_ON_ONCE(!rk_rga_run_ref_get(&hw->active_ref, run))) {
		run->generation = 0;
		run->state = RK_RGA_RUN_UNINSTALLED;
		return false;
	}

	return true;
}

struct rk_rga_run *rk_rga_hw_take_active_locked(struct rk_rga_hw *hw,
						struct rk_rga_run_ref *claim)
{
	struct rk_rga_run *run;

	lockdep_assert_held(&hw->job_lock);

	if (!claim || !rk_rga_run_ref_empty(claim) ||
	    !rk_rga_run_ref_valid(&hw->active_ref))
		return NULL;
	run = hw->active_ref.run;
	if (WARN_ON_ONCE(run->state != RK_RGA_RUN_SLOTTED &&
			 run->state != RK_RGA_RUN_QUARANTINED) ||
	    WARN_ON_ONCE(!rk_rga_run_ref_move(claim, &hw->active_ref)))
		return NULL;
	run->state = RK_RGA_RUN_CLAIMED;

	return run;
}

struct rk_rga_run *rk_rga_hw_take_active_if_locked(struct rk_rga_hw *hw,
						   struct rk_rga_run *match,
						   struct rk_rga_run_ref *claim)
{
	lockdep_assert_held(&hw->job_lock);

	if (hw->active_ref.run != match)
		return NULL;

	return rk_rga_hw_take_active_locked(hw, claim);
}

static bool rk_rga_hw_take_irq_ref(struct rk_rga_hw *hw,
				   struct rk_rga_run_ref *ref)
{
	unsigned long flags;
	bool taken;

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_run_ref_valid(&hw->irq_ref) &&
		rk_rga_run_ref_move(ref, &hw->irq_ref);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return taken;
}

static void rk_rga_hw_drop_matching_irq_ref(struct rk_rga_hw *hw,
					    const struct rk_rga_run *run)
{
	struct rk_rga_run_ref ref = {};
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->irq_ref.run == run && hw->irq_ref.generation == run->generation)
		WARN_ON_ONCE(!rk_rga_run_ref_move(&ref, &hw->irq_ref));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (rk_rga_run_ref_valid(&ref))
		WARN_ON_ONCE(!rk_rga_run_ref_put(&ref));
}

static void rk_rga_run_note_hw_done(struct rk_rga_run *run)
{
	struct rk_rga_job *job = run->job;
	struct rk_rga_service *rga = job->rga;
	u64 elapsed;
	u64 start = run->start_ns;

	if (!start)
		return;

	elapsed = ktime_get_ns() - start;
	run->start_ns = 0;
	job->total_hw_elapsed_ns += elapsed;
	if (!rga)
		return;
	atomic64_add(elapsed, &rga->stats.hw_total_core_ns[run->hw->index]);
	rk_rga_atomic64_max(&rga->stats.hw_max_core_ns[run->hw->index],
			    elapsed);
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

static void rk_rga_run_free_cmd(struct rk_rga_run *run)
{
	if (!run->cmd_vaddr)
		return;

	dma_free_coherent(run->cmd_dev, run->cmd_size, run->cmd_vaddr,
			  run->cmd_dma);
	put_device(run->cmd_dev);
	rk_rga_hw_put(run->cmd_hw);
	run->cmd_hw = NULL;
	run->cmd_dev = NULL;
	run->cmd_vaddr = NULL;
	run->cmd_dma = 0;
	run->cmd_size = 0;
}

/*
 * Every started run ends here, whoever took it out of the slot.  If the engine
 * is known to have stopped, copy back, give up everything the run holds, power
 * included, and drop @claim.  If it is not, nothing the engine could still
 * reach may go: the run returns to the slot and stays there, quarantined.
 */
bool rk_rga_run_end(struct rk_rga_hw *hw, struct rk_rga_run_ref *claim,
		    int result, bool dma_stopped,
		    struct rk_rga_retirement *retirement)
{
	struct rk_rga_run *run;
	unsigned long flags;

	lockdep_assert_held(&hw->run_lock);
	if (WARN_ON_ONCE(!rk_rga_run_ref_valid(claim) ||
			 claim->generation != claim->run->generation ||
			 claim->run->state != RK_RGA_RUN_CLAIMED))
		return false;
	run = claim->run;
	retirement->job = run->job;
	retirement->result = result;
	rk_rga_hw_drop_matching_irq_ref(hw, run);

	if (!dma_stopped) {
		spin_lock_irqsave(&hw->job_lock, flags);
		if (WARN_ON_ONCE(!rk_rga_run_ref_empty(&hw->active_ref) ||
				 !rk_rga_run_ref_move(&hw->active_ref,
							claim))) {
			spin_unlock_irqrestore(&hw->job_lock, flags);
			return false;
		}
		run->state = RK_RGA_RUN_QUARANTINED;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		retirement->disposition = RK_RGA_RETIRE_QUARANTINED;
		return true;
	}

	rk_rga_run_note_hw_done(run);
	if (run->power_owned) {
		rk_rga_run_unmap(hw, run);
		rk_rga_run_free_cmd(run);
		rk_rga_hw_power_off(hw);
		run->power_owned = false;
	} else {
		WARN_ON_ONCE(run->mem.maps || run->mem.count ||
			     run->mem.rga2_mmu || run->mem.on_device);
		rk_rga_run_free_cmd(run);
	}
	if (WARN_ON_ONCE(!rk_rga_run_retire(run)) ||
	    WARN_ON_ONCE(!rk_rga_run_ref_put(claim)))
		return false;
	retirement->disposition = RK_RGA_RETIRE_DESTROYED;

	return true;
}

static int rk_rga_run_alloc_cmd(struct rk_rga_run *run, struct rk_rga_hw *hw)
{
	struct rk_rga_job *job = run->job;
	size_t size = hw->engine->cmd_size;

	if (run->cmd_vaddr && run->cmd_hw == hw && run->cmd_size >= size)
		return 0;

	rk_rga_run_free_cmd(run);

	run->cmd_size = size;
	run->cmd_dev = get_device(hw->dev);
	run->cmd_vaddr = dma_alloc_coherent(hw->dev, run->cmd_size,
					    &run->cmd_dma, GFP_KERNEL);
	if (!run->cmd_vaddr) {
		put_device(run->cmd_dev);
		run->cmd_dev = NULL;
		run->cmd_size = 0;
		return -ENOMEM;
	}
	refcount_inc(&hw->refs);
	run->cmd_hw = hw;
	if (rk_rga_check_iova_span(run->cmd_dma, run->cmd_size,
				   "command buffer", true)) {
		rk_rga_run_free_cmd(run);
		return -EOVERFLOW;
	}

	if (job->rga)
		atomic_inc(&job->rga->stats.cmd_alloc_count);

	return 0;
}

/*
 * The slot is filled well before the task starts, so an interrupt the core had
 * latched earlier can already be recorded against it.  Drop that record with
 * the latch: only an interrupt the task itself raises may retire it.  The IRQ
 * thread checks irq_seen for the same reason.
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

static bool
rk_rga_hw_take_timeout_ref(struct rk_rga_hw *hw, struct rk_rga_run_ref *ref)
{
	unsigned long flags;
	bool taken;

	/*
	 * Cancelling does not wait for a worker that is already running, so an
	 * expiry meant for the last task can get here after the next one armed
	 * the timer.  The timer is armed under job_lock with its reference:
	 * while it is pending, the reference belongs to that later expiry.
	 */
	spin_lock_irqsave(&hw->job_lock, flags);
	taken = !delayed_work_pending(&hw->timeout_work) &&
		rk_rga_run_ref_valid(&hw->timeout_ref) &&
		rk_rga_run_ref_move(ref, &hw->timeout_ref);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return taken;
}

void rk_rga_hw_cancel_timeout(struct rk_rga_hw *hw)
{
	struct rk_rga_run_ref ref = {};

	cancel_delayed_work(&hw->timeout_work);
	if (rk_rga_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_rga_run_ref_put(&ref));
}

void rk_rga_hw_cancel_timeout_sync(struct rk_rga_hw *hw)
{
	struct rk_rga_run_ref ref = {};

	cancel_delayed_work_sync(&hw->timeout_work);
	if (rk_rga_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_rga_run_ref_put(&ref));
}

VISIBLE_IF_KUNIT int rk_rga_hw_schedule_timeout(struct rk_rga_hw *hw,
						struct rk_rga_run *run)
{
	struct rk_rga_run_ref old = {};
	struct rk_rga_run_ref next = {};
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->active_ref.run != run ||
	    hw->active_ref.generation != run->generation) {
		ret = -ESTALE;
	} else if (hw->timeout_ref.run != run ||
		   hw->timeout_ref.generation != run->generation) {
		if (!rk_rga_run_ref_clone(&next, &hw->active_ref)) {
			ret = -EUCLEAN;
		} else {
			if (rk_rga_run_ref_valid(&hw->timeout_ref))
				WARN_ON_ONCE(!rk_rga_run_ref_move(&old,
								  &hw->timeout_ref));
			WARN_ON_ONCE(!rk_rga_run_ref_move(&hw->timeout_ref,
							  &next));
		}
	}
	if (!ret)
		mod_delayed_work(system_wq, &hw->timeout_work,
				 msecs_to_jiffies(RK_RGA_JOB_TIMEOUT_MS));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (rk_rga_run_ref_valid(&old))
		WARN_ON_ONCE(!rk_rga_run_ref_put(&old));

	return ret;
}

VISIBLE_IF_KUNIT int rk_rga_run_result(const struct rk_rga_run *run, int result)
{
	return run->iommu_fault_seen ? -EIO : result;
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

VISIBLE_IF_KUNIT int rk_rga_run_build_plan(struct rk_rga_run *run,
					   const struct rk_rga_engine *engine)
{
	struct rk_rga_job *job = run->job;
	struct rga_req validation_task;
	const struct rga_req *validate_task;
	const struct rga_req *task;
	struct rk_rga_plan *plan;
	int ret;

	if (!job->tasks || job->current_task >= job->task_count)
		return -EINVAL;

	task = &job->tasks[job->current_task];
	validate_task = rk_rga_job_validation_task(job, job->current_task,
						   &validation_task);
	plan = kzalloc(sizeof(*plan), GFP_KERNEL);
	if (!plan)
		return -ENOMEM;
	plan->req = *task;
	/* Emitters see the destination as it lies in memory. */
	plan->req.dst = rk_rga_canvas_dst(task);

	ret = engine->validate(validate_task, &plan->profile);
	if (!ret && task->gauss_config.size && !job->gauss_coeffs)
		ret = -EINVAL;
	if (ret)
		goto err_free;

	if (engine->finish_plan)
		engine->finish_plan(plan);

	run->plan = plan;
	return 0;

err_free:
	kfree(plan);
	return ret;
}

/* Write the commands of the planned task.  Planning is what can fail. */
VISIBLE_IF_KUNIT void rk_rga_run_emit(struct rk_rga_run *run,
				      const struct rk_rga_engine *engine)
{
	memset(run->cmd_vaddr, 0, run->cmd_size);
	engine->emit(run->job, run->plan);
}

/* Start the engine on a run whose command words are written. */
VISIBLE_IF_KUNIT int rk_rga_run_go(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	const struct rk_rga_engine *engine = hw->engine;
	int ret;

	lockdep_assert_held(&hw->run_lock);

	run->start_ns = ktime_get_ns();
	/* The deadline runs before the engine does: no start is unwatched. */
	ret = rk_rga_hw_schedule_timeout(hw, run);
	if (ret)
		goto err;
	/* The engine fetches the command words as soon as start() rings. */
	dma_wmb();
	if (engine->pre_start) {
		ret = engine->pre_start(hw);
		if (ret)
			goto err_cancel;
	}
	/* Last, so that only what this run raises can end it. */
	rk_rga_run_forget_irq(hw, run);
	engine->start(hw, run);
	atomic_inc(&hw->rga->stats.started_job_count);
	atomic_inc(&hw->rga->stats.started_core_count[hw->index]);

	return 0;

err_cancel:
	rk_rga_hw_cancel_timeout(hw);
err:
	run->start_ns = 0;

	return ret;
}

int rk_rga_run_start(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	struct rk_rga_run *run = READ_ONCE(job->run);
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (WARN_ON_ONCE(!run || run->hw != hw))
		return -EUCLEAN;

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
	run->power_owned = true;

	ret = rk_rga_run_map(hw, run);
	if (ret)
		return ret;
	ret = rk_rga_run_build_plan(run, hw->engine);
	if (ret)
		return ret;

	rk_rga_run_to_device(hw, run);

	ret = rk_rga_run_alloc_cmd(run, hw);
	if (ret)
		return ret;

	rk_rga_run_emit(run, hw->engine);

	return rk_rga_run_go(hw, run);
}

irqreturn_t rk_rga_irq_handler(int irq, void *data)
{
	struct rk_rga_hw *hw = data;
	struct rk_rga_run *run;
	irqreturn_t ret = IRQ_NONE;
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
	run = rk_rga_hw_active_run_locked(hw);
	ret = rk_rga_hw_irq(hw, run);
	if (ret == IRQ_WAKE_THREAD) {
		if (rk_rga_run_ref_empty(&hw->irq_ref)) {
			if (WARN_ON_ONCE(!rk_rga_run_ref_clone(&hw->irq_ref,
							       &hw->active_ref)))
				ret = IRQ_HANDLED;
		} else if (WARN_ON_ONCE(hw->irq_ref.run != hw->active_ref.run ||
			   hw->irq_ref.generation !=
				hw->active_ref.generation)) {
			ret = IRQ_HANDLED;
		}
	}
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
	struct rk_rga_session *dispatch_session = NULL;
	bool requeued = false;
	int advance_ret;

	if (!result && job->current_task + 1 < job->task_count)
		rk_rga_job_release_hw(job);
	advance_ret = rk_rga_job_advance_task(job, result);
	if (advance_ret < 0)
		result = advance_ret;
	if (advance_ret > 0) {
		dispatch_session = READ_ONCE(job->session);
		if (dispatch_session &&
		    rk_rga_session_begin_job_dispatch(dispatch_session)) {
			requeued = true;
		} else {
			result = -EFAULT;
		}
	}

	mutex_unlock(&hw->run_lock);

	if (requeued) {
		rk_rga_sched_queue_ref(job, false);
		rk_rga_session_end_job_dispatch(dispatch_session);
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
	struct rk_rga_retirement retirement = {};
	struct rk_rga_run_ref claim = {};
	struct rk_rga_run_ref trigger = {};
	struct rk_rga_run *run;
	unsigned long flags;
	int reset_ret = 0;
	int result;

	atomic_inc(&hw->rga->stats.irq_thread_count);
	if (!rk_rga_hw_take_irq_ref(hw, &trigger))
		return IRQ_HANDLED;
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->active_ref.generation == trigger.generation &&
	    trigger.run->irq_seen)
		run = rk_rga_hw_take_active_if_locked(hw, trigger.run, &claim);
	else
		run = NULL;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (!run) {
		mutex_unlock(&hw->run_lock);
		WARN_ON_ONCE(!rk_rga_run_ref_put(&trigger));
		return IRQ_HANDLED;
	}
	WARN_ON_ONCE(!rk_rga_run_ref_put(&trigger));
	rk_rga_hw_cancel_timeout(hw);
	result = rk_rga_run_result(run, run->irq.error);
	if (run->irq.error && hw->engine->report_error)
		hw->engine->report_error(hw, &run->irq);
	if (result) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		/* Prevent a failed reset from retriggering on powered-off MMIO. */
		if (reset_ret)
			rk_rga_hw_quarantine_irq(hw);
	}
	if (reset_ret) {
		WARN_ON_ONCE(!rk_rga_run_end(hw, &claim, result, false,
					     &retirement));
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_jobs_abort_stranded(hw->rga, -EIO);
		return IRQ_HANDLED;
	}
	WARN_ON_ONCE(!rk_rga_run_end(hw, &claim, result, true, &retirement));
	rk_rga_hw_finish_job_locked(hw, retirement.job, retirement.result);

	return IRQ_HANDLED;
}

bool rk_rga_hw_mark_iommu_fault(struct rk_rga_hw *hw)
{
	struct rk_rga_fault_event *event;
	struct rk_rga_fault_event *pos;
	struct rk_rga_run *run;
	unsigned long flags;
	bool marked = false;

	event = kzalloc(sizeof(*event), GFP_ATOMIC);
	if (event)
		INIT_LIST_HEAD(&event->node);
	spin_lock_irqsave(&hw->job_lock, flags);
	if (rk_rga_run_ref_valid(&hw->active_ref)) {
		run = hw->active_ref.run;
		run->iommu_fault_seen = true;
		run->iommu_fault_work_pending = true;
		marked = true;
		if (!event)
			goto unlock;
		list_for_each_entry(pos, &hw->iommu_fault_events, node) {
			if (pos->ref.run == hw->active_ref.run &&
			    pos->ref.generation == hw->active_ref.generation) {
				goto unlock;
			}
		}
		if (rk_rga_run_ref_clone(&event->ref, &hw->active_ref)) {
			list_add_tail(&event->node, &hw->iommu_fault_events);
			event = NULL;
		}
	}
unlock:
	spin_unlock_irqrestore(&hw->job_lock, flags);
	kfree(event);

	return marked;
}

VISIBLE_IF_KUNIT bool
rk_rga_hw_iommu_fault_matches_locked(struct rk_rga_hw *hw,
				     const struct rk_rga_run_ref *fault)
{
	lockdep_assert_held(&hw->job_lock);

	return rk_rga_run_ref_valid(fault) &&
	       hw->active_ref.run == fault->run &&
	       hw->active_ref.generation == fault->generation;
}

VISIBLE_IF_KUNIT bool
rk_rga_hw_take_iommu_fault_ref(struct rk_rga_hw *hw,
			       struct rk_rga_run_ref *fault)
{
	struct rk_rga_fault_event *event = NULL;
	struct rk_rga_run *run;
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (!list_empty(&hw->iommu_fault_events)) {
		event = list_first_entry(&hw->iommu_fault_events,
					 struct rk_rga_fault_event, node);
		list_del_init(&event->node);
		taken = rk_rga_run_ref_move(fault, &event->ref);
		if (taken)
			fault->run->iommu_fault_work_pending = false;
	} else {
		/* The provider's atomic fault path may have failed allocation. */
		run = rk_rga_hw_active_run_locked(hw);
		if (run && run->iommu_fault_work_pending) {
			taken = rk_rga_run_ref_get(fault, run);
			if (taken)
				fault->run->iommu_fault_work_pending = false;
		}
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);
	kfree(event);

	return taken;
}

static void
rk_rga_hw_recover_active(struct rk_rga_hw *hw, bool iommu_fault,
			 const struct rk_rga_run_ref *trigger)
{
	struct rk_rga_retirement retirement = {};
	struct rk_rga_run_ref claim = {};
	struct rk_rga_run *run;
	struct rk_rga_irq irq = {};
	unsigned long flags;
	bool irq_disabled;
	bool recover;
	int reset_ret;
	int result;

	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	run = rk_rga_hw_active_run_locked(hw);
	if (run && run->iommu_fault_seen)
		iommu_fault = true;
	if (iommu_fault)
		recover = rk_rga_hw_iommu_fault_matches_locked(hw, trigger);
	else
		/*
		 * A multi-task job is re-dispatched under the same pointer, so
		 * match the exact activation this watchdog was armed for.
		 * Without the generation test a worker that lost the race with
		 * the completion IRQ would reset the job's *next* task.
		 */
		recover = rk_rga_run_ref_valid(trigger) &&
			  run == trigger->run &&
			  rk_rga_hw_active_generation_locked(hw) ==
				trigger->generation &&
			  !run->irq_seen;
	if (!recover) {
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return;
	}

	hw->engine->read_irq(hw, &irq);
	hw->engine->read_status(hw, &irq);

	if (WARN_ON_ONCE(rk_rga_hw_take_active_locked(hw, &claim) != run)) {
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return;
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (iommu_fault)
		rk_rga_hw_cancel_timeout(hw);

	if (iommu_fault) {
		result = -EIO;
		dev_err(hw->dev, "job failed on IOMMU fault\n");
	} else {
		atomic_inc(&hw->rga->stats.timeout_count);
		/*
		 * If the blit finished while the watchdog held the IRQ line
		 * masked, the latched completion was never delivered.  Report
		 * what the hardware actually did; the recovery reset below
		 * still clears the latch.
		 */
		result = irq.done ? irq.error : -EBUSY;
	}

	reset_ret = rk_rga_hw_reset_for_recovery(hw);
	if (reset_ret) {
		WARN_ON_ONCE(!rk_rga_run_end(hw, &claim, result, false,
					     &retirement));
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_jobs_abort_stranded(hw->rga, -EIO);
		return;
	}
	WARN_ON_ONCE(!rk_rga_run_end(hw, &claim, result, true, &retirement));
	rk_rga_hw_enable_irq(hw, irq_disabled);
	/*
	 * Completion moves after the unlock, matching the IRQ thread. The
	 * shared tail has to advance a multi-task request rather than complete
	 * it, and it must do that before dropping run_lock so the requeued job
	 * cannot be dispatched underneath this function.
	 */
	rk_rga_hw_finish_job_locked(hw, retirement.job, retirement.result);
}

void rk_rga_hw_timeout_work(struct work_struct *work)
{
	struct delayed_work *delayed = to_delayed_work(work);
	struct rk_rga_hw *hw = container_of(delayed, struct rk_rga_hw,
					    timeout_work);
	struct rk_rga_run_ref timeout = {};

	if (!rk_rga_hw_take_timeout_ref(hw, &timeout))
		return;
	rk_rga_hw_recover_active(hw, false, &timeout);
	WARN_ON_ONCE(!rk_rga_run_ref_put(&timeout));
}

void rk_rga_hw_iommu_fault_work(struct work_struct *work)
{
	struct rk_rga_hw *hw =
		container_of(work, struct rk_rga_hw, iommu_fault_work);
	struct rk_rga_run_ref fault = {};

	while (rk_rga_hw_take_iommu_fault_ref(hw, &fault)) {
		rk_rga_hw_recover_active(hw, true, &fault);
		WARN_ON_ONCE(!rk_rga_run_ref_put(&fault));
	}
}
