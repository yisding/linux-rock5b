// SPDX-License-Identifier: GPL-2.0-only
#include "rga_drv.h"
#include <kunit/visibility.h>
#include "rga2_regs.h"
#include "rga3_regs.h"

#define RK_RGA_JOB_TIMEOUT_MS		1000

struct rk_rga_fault_event {
	struct list_head node;
	struct rk_rga_task_exec_ref ref;
};

static void rk_rga_task_exec_storage_init(struct rk_rga_task_exec *exec,
					  struct rk_rga_job *job,
					  u32 task_index)
{
	INIT_LIST_HEAD(&exec->job_link);
	refcount_set(&exec->refs, 1);
	exec->job = job;
	exec->hw = NULL;
	exec->generation = 0;
	exec->task_index = task_index;
	exec->state = RK_RGA_TASK_EXEC_UNINSTALLED;
}

void rk_rga_job_init_first_exec(struct rk_rga_job *job)
{
	INIT_LIST_HEAD(&job->executions);
	rk_rga_task_exec_storage_init(&job->exec_storage, job, 0);
	list_add_tail(&job->exec_storage.job_link, &job->executions);
	WRITE_ONCE(job->current_exec, &job->exec_storage);
}

struct rk_rga_task_exec *
rk_rga_task_exec_alloc_successor(struct rk_rga_job *job, u32 task_index)
{
	struct rk_rga_task_exec *exec;

	exec = kzalloc(sizeof(*exec), GFP_KERNEL);
	if (!exec)
		return NULL;
	rk_rga_task_exec_storage_init(exec, job, task_index);
	list_add_tail(&exec->job_link, &job->executions);

	return exec;
}

VISIBLE_IF_KUNIT bool
rk_rga_task_exec_ref_empty(const struct rk_rga_task_exec_ref *ref)
{
	return ref && !ref->exec && !ref->generation;
}

static bool
rk_rga_task_exec_ref_valid(const struct rk_rga_task_exec_ref *ref)
{
	return ref && ref->exec && ref->generation && ref->exec->job;
}

VISIBLE_IF_KUNIT bool rk_rga_task_exec_ref_get(struct rk_rga_task_exec_ref *ref,
					       struct rk_rga_task_exec *exec)
{
	struct rk_rga_job *job;

	if (!rk_rga_task_exec_ref_empty(ref) || !exec || !exec->generation)
		return false;
	job = exec->job;
	if (!job || !refcount_inc_not_zero(&exec->refs))
		return false;
	rk_rga_job_get(job);
	ref->exec = exec;
	ref->generation = exec->generation;

	return true;
}

VISIBLE_IF_KUNIT bool
rk_rga_task_exec_ref_clone(struct rk_rga_task_exec_ref *dst,
			   const struct rk_rga_task_exec_ref *src)
{
	if (!rk_rga_task_exec_ref_empty(dst) ||
	    !rk_rga_task_exec_ref_valid(src) ||
	    src->generation != src->exec->generation ||
	    !refcount_inc_not_zero(&src->exec->refs))
		return false;
	rk_rga_job_get(src->exec->job);
	*dst = *src;

	return true;
}

static bool rk_rga_task_exec_ref_move(struct rk_rga_task_exec_ref *dst,
				      struct rk_rga_task_exec_ref *src)
{
	if (!rk_rga_task_exec_ref_empty(dst) ||
	    !rk_rga_task_exec_ref_valid(src))
		return false;
	*dst = *src;
	memset(src, 0, sizeof(*src));

	return true;
}

VISIBLE_IF_KUNIT bool rk_rga_task_exec_ref_put(struct rk_rga_task_exec_ref *ref)
{
	struct rk_rga_task_exec *exec;
	struct rk_rga_job *job;

	if (!rk_rga_task_exec_ref_valid(ref))
		return false;
	exec = ref->exec;
	job = exec->job;
	WARN_ON_ONCE(ref->generation != exec->generation);
	if (WARN_ON_ONCE(!refcount_dec_not_one(&exec->refs)))
		return false;
	memset(ref, 0, sizeof(*ref));
	rk_rga_job_put(job);

	return true;
}

VISIBLE_IF_KUNIT bool rk_rga_task_exec_retire(struct rk_rga_task_exec *exec)
{
	if (!exec || exec->state != RK_RGA_TASK_EXEC_CLAIMED)
		return false;
	exec->state = RK_RGA_TASK_EXEC_RETIRED;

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

static struct rk_rga_task_exec *
rk_rga_hw_active_exec_locked(const struct rk_rga_hw *hw)
{
	lockdep_assert_held(&hw->job_lock);

	return hw->active_ref.exec;
}

struct rk_rga_job *
rk_rga_hw_active_job_locked(const struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec *exec = rk_rga_hw_active_exec_locked(hw);

	return exec ? exec->job : NULL;
}

static u64 rk_rga_hw_active_generation_locked(const struct rk_rga_hw *hw)
{
	lockdep_assert_held(&hw->job_lock);

	return hw->active_ref.generation;
}

bool rk_rga_hw_install_active_locked(struct rk_rga_hw *hw,
				     struct rk_rga_task_exec *exec)
{
	lockdep_assert_held(&hw->run_lock);
	lockdep_assert_held(&hw->job_lock);

	if (WARN_ON_ONCE(!rk_rga_task_exec_ref_empty(&hw->active_ref)) ||
	    WARN_ON_ONCE(!exec || exec->state != RK_RGA_TASK_EXEC_UNINSTALLED ||
			 exec != READ_ONCE(exec->job->current_exec)))
		return false;
	hw->activation_generation_seq++;
	if (!hw->activation_generation_seq)
		hw->activation_generation_seq++;
	exec->generation = hw->activation_generation_seq;
	exec->state = RK_RGA_TASK_EXEC_SLOTTED;
	if (WARN_ON_ONCE(!rk_rga_task_exec_ref_get(&hw->active_ref, exec))) {
		exec->generation = 0;
		exec->state = RK_RGA_TASK_EXEC_UNINSTALLED;
		return false;
	}

	return true;
}

struct rk_rga_task_exec *
rk_rga_hw_take_active_locked(struct rk_rga_hw *hw,
			     struct rk_rga_task_exec_ref *claim)
{
	struct rk_rga_task_exec *exec;

	lockdep_assert_held(&hw->job_lock);

	if (!claim || !rk_rga_task_exec_ref_empty(claim) ||
	    !rk_rga_task_exec_ref_valid(&hw->active_ref))
		return NULL;
	exec = hw->active_ref.exec;
	if (WARN_ON_ONCE(exec->state != RK_RGA_TASK_EXEC_SLOTTED &&
			 exec->state != RK_RGA_TASK_EXEC_QUARANTINED) ||
	    WARN_ON_ONCE(!rk_rga_task_exec_ref_move(claim, &hw->active_ref)))
		return NULL;
	exec->state = RK_RGA_TASK_EXEC_CLAIMED;

	return exec;
}

struct rk_rga_task_exec *
rk_rga_hw_take_active_if_locked(struct rk_rga_hw *hw,
				struct rk_rga_task_exec *match,
				struct rk_rga_task_exec_ref *claim)
{
	lockdep_assert_held(&hw->job_lock);

	if (hw->active_ref.exec != match)
		return NULL;

	return rk_rga_hw_take_active_locked(hw, claim);
}

static bool rk_rga_hw_take_irq_ref(struct rk_rga_hw *hw,
				   struct rk_rga_task_exec_ref *ref)
{
	unsigned long flags;
	bool taken;

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_task_exec_ref_valid(&hw->irq_ref) &&
		rk_rga_task_exec_ref_move(ref, &hw->irq_ref);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return taken;
}

static void rk_rga_hw_drop_matching_irq_ref(
	struct rk_rga_hw *hw, const struct rk_rga_task_exec *exec)
{
	struct rk_rga_task_exec_ref ref = {};
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->irq_ref.exec == exec &&
	    hw->irq_ref.generation == exec->generation)
		WARN_ON_ONCE(!rk_rga_task_exec_ref_move(&ref, &hw->irq_ref));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (rk_rga_task_exec_ref_valid(&ref))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&ref));
}

static void rk_rga_task_exec_note_hw_done(struct rk_rga_task_exec *exec)
{
	struct rk_rga_job *job = exec->job;
	struct rk_rga_service *rga = job->rga;
	u64 elapsed;
	u64 start = exec->hw_start_ns;

	if (!start)
		return;

	elapsed = ktime_get_ns() - start;
	exec->hw_start_ns = 0;
	job->total_hw_elapsed_ns += elapsed;
	if (!rga)
		return;
	rk_rga_count_core_ns(rga->hw_total_core_ns, exec->hw, elapsed,
			     false);
	rk_rga_count_core_ns(rga->hw_max_core_ns, exec->hw, elapsed,
			     true);
}

void rk_rga_job_record_hw_stats(struct rk_rga_job *job)
{
	struct rk_rga_service *rga = job->rga;
	u64 elapsed = job->total_hw_elapsed_ns;

	if (!elapsed)
		return;

	if (rga) {
		atomic64_add(elapsed, &rga->hw_total_ns);
		rk_rga_atomic64_max(&rga->hw_max_ns, elapsed);
	}
	job->total_hw_elapsed_ns = 0;
}

static size_t rk_rga_cmd_size(struct rk_rga_hw *hw)
{
	if (hw->type == RK_RGA_HW_RGA3)
		return RK_RGA3_CMD_REG_COUNT * sizeof(u32);

	return RK_RGA2_CMD_REG_COUNT * sizeof(u32);
}

static void rk_rga_task_exec_free_cmd(struct rk_rga_task_exec *exec)
{
	if (!exec->cmd_vaddr)
		return;

	dma_free_coherent(exec->cmd_dev, exec->cmd_size, exec->cmd_vaddr,
			  exec->cmd_dma);
	put_device(exec->cmd_dev);
	rk_rga_hw_put(exec->cmd_hw);
	exec->cmd_hw = NULL;
	exec->cmd_dev = NULL;
	exec->cmd_vaddr = NULL;
	exec->cmd_dma = 0;
	exec->cmd_size = 0;
}

/*
 * The sole execution-resource retirement engine.  A caller arrives with the
 * exact slot claim and an isolation verdict.  Once DMA is known stopped this
 * function performs copyback, destroys every execution allocation, releases
 * power, crosses RETIRED, and drops the claim.  Without that proof it moves
 * the same typed reference back to the hardware slot as an accounted
 * quarantine tombstone; no DMA-visible resource is released.
 */
bool rk_rga_task_exec_retire_engine(
	struct rk_rga_hw *hw, struct rk_rga_task_exec_ref *claim, int result,
	bool dma_stopped, struct rk_rga_retirement *retirement)
{
	struct rk_rga_task_exec *exec;
	unsigned long flags;

	lockdep_assert_held(&hw->run_lock);
	if (WARN_ON_ONCE(!rk_rga_task_exec_ref_valid(claim) ||
			 claim->generation != claim->exec->generation ||
			 claim->exec->state != RK_RGA_TASK_EXEC_CLAIMED))
		return false;
	exec = claim->exec;
	retirement->job = exec->job;
	retirement->result = result;
	rk_rga_hw_drop_matching_irq_ref(hw, exec);

	if (!dma_stopped) {
		spin_lock_irqsave(&hw->job_lock, flags);
		if (WARN_ON_ONCE(!rk_rga_task_exec_ref_empty(&hw->active_ref) ||
				 !rk_rga_task_exec_ref_move(&hw->active_ref,
							claim))) {
			spin_unlock_irqrestore(&hw->job_lock, flags);
			return false;
		}
		exec->state = RK_RGA_TASK_EXEC_QUARANTINED;
		spin_unlock_irqrestore(&hw->job_lock, flags);
		retirement->disposition = RK_RGA_RETIRE_QUARANTINED;
		return true;
	}

	rk_rga_task_exec_note_hw_done(exec);
	if (exec->power_owned) {
		rk_rga_task_exec_release_mappings_powered(exec, hw);
		rk_rga_task_exec_free_cmd(exec);
		rk_rga_hw_power_off(hw);
		exec->power_owned = false;
	} else {
		WARN_ON_ONCE(exec->mappings || exec->mapping_count ||
			     exec->rga2_mmu || exec->userptr_device_owned);
		rk_rga_task_exec_free_cmd(exec);
	}
	if (WARN_ON_ONCE(!rk_rga_task_exec_retire(exec)) ||
	    WARN_ON_ONCE(!rk_rga_task_exec_ref_put(claim)))
		return false;
	retirement->disposition = RK_RGA_RETIRE_DESTROYED;

	return true;
}

static int rk_rga_task_exec_alloc_cmd(struct rk_rga_task_exec *exec,
				      struct rk_rga_hw *hw)
{
	struct rk_rga_job *job = exec->job;
	size_t size = rk_rga_cmd_size(hw);

	if (exec->cmd_vaddr && exec->cmd_hw == hw &&
	    exec->cmd_size >= size)
		return 0;

	rk_rga_task_exec_free_cmd(exec);

	exec->cmd_size = size;
	exec->cmd_dev = get_device(hw->dev);
	exec->cmd_vaddr = dma_alloc_coherent(hw->dev, exec->cmd_size,
					     &exec->cmd_dma, GFP_KERNEL);
	if (!exec->cmd_vaddr) {
		put_device(exec->cmd_dev);
		exec->cmd_dev = NULL;
		exec->cmd_size = 0;
		return -ENOMEM;
	}
	refcount_inc(&hw->refs);
	exec->cmd_hw = hw;
	if (rk_rga_check_iova_span(exec->cmd_dma, exec->cmd_size,
				   "command buffer", true)) {
		rk_rga_task_exec_free_cmd(exec);
		return -EOVERFLOW;
	}

	if (job->rga)
		atomic_inc(&job->rga->cmd_alloc_count);

	return 0;
}

/*
 * The slot is filled well before the task starts, so an interrupt the core had
 * latched earlier can already be recorded against it.  Drop that record with
 * the latch: only an interrupt the task itself raises may retire it.  The IRQ
 * thread checks irq_seen for the same reason.
 */
void rk_rga_task_exec_forget_irq(struct rk_rga_hw *hw,
				 struct rk_rga_task_exec *exec)
{
	unsigned long flags;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->type == RK_RGA_HW_RGA3)
		rk_rga3_clear_irq(hw);
	else
		rk_rga2_clear_irq(hw);
	exec->irq_result = 0;
	exec->irq_seen = false;
	spin_unlock_irqrestore(&hw->job_lock, flags);
}

static bool
rk_rga_hw_take_timeout_ref(struct rk_rga_hw *hw,
			   struct rk_rga_task_exec_ref *ref)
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
		rk_rga_task_exec_ref_valid(&hw->timeout_ref) &&
		rk_rga_task_exec_ref_move(ref, &hw->timeout_ref);
	spin_unlock_irqrestore(&hw->job_lock, flags);

	return taken;
}

void rk_rga_hw_cancel_timeout(struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec_ref ref = {};

	cancel_delayed_work(&hw->timeout_work);
	if (rk_rga_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&ref));
}

void rk_rga_hw_cancel_timeout_sync(struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec_ref ref = {};

	cancel_delayed_work_sync(&hw->timeout_work);
	if (rk_rga_hw_take_timeout_ref(hw, &ref))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&ref));
}

int rk_rga_hw_schedule_timeout(struct rk_rga_hw *hw,
			       struct rk_rga_task_exec *exec)
{
	struct rk_rga_task_exec_ref old = {};
	struct rk_rga_task_exec_ref next = {};
	unsigned long flags;
	int ret = 0;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->active_ref.exec != exec ||
	    hw->active_ref.generation != exec->generation) {
		ret = -ESTALE;
	} else if (hw->timeout_ref.exec != exec ||
		   hw->timeout_ref.generation != exec->generation) {
		if (!rk_rga_task_exec_ref_clone(&next, &hw->active_ref)) {
			ret = -EUCLEAN;
		} else {
			if (rk_rga_task_exec_ref_valid(&hw->timeout_ref))
				WARN_ON_ONCE(!rk_rga_task_exec_ref_move(
						     &old, &hw->timeout_ref));
			WARN_ON_ONCE(!rk_rga_task_exec_ref_move(
					     &hw->timeout_ref, &next));
		}
	}
	if (!ret)
		mod_delayed_work(system_wq, &hw->timeout_work,
				 msecs_to_jiffies(RK_RGA_JOB_TIMEOUT_MS));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (rk_rga_task_exec_ref_valid(&old))
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&old));

	return ret;
}

VISIBLE_IF_KUNIT int rk_rga_irq_completion_result(enum rk_rga_hw_type type,
						  const struct rk_rga_task_exec *exec)
{
	if (type == RK_RGA_HW_RGA3)
		return exec->intr_status & RK_RGA3_INT_ERROR_MASK ?
		       rk_rga3_irq_result(exec) : 0;
	if (type == RK_RGA_HW_RGA2)
		return exec->intr_status & RK_RGA2_INT_ERROR_MASK ?
		       rk_rga2_irq_result(exec) : 0;

	return -EINVAL;
}

VISIBLE_IF_KUNIT int
rk_rga_task_exec_terminal_result(const struct rk_rga_task_exec *exec,
				 int result)
{
	return exec->iommu_fault_seen ? -EIO : result;
}

VISIBLE_IF_KUNIT irqreturn_t rk_rga_hw_irq_status(struct rk_rga_hw *hw,
						  struct rk_rga_task_exec *exec)
{
	bool done;
	bool error;

	if (hw->type == RK_RGA_HW_RGA3) {
		rk_rga3_read_irq_status(hw, exec);
		done = exec->intr_status & RK_RGA3_INT_DONE_MASK;
		error = exec->intr_status & RK_RGA3_INT_ERROR_MASK;
		if (!done && !error)
			return IRQ_NONE;
		exec->irq_seen = true;
		rk_rga3_clear_irq(hw);
	} else {
		rk_rga2_read_irq_status(hw, exec);
		done = exec->intr_status & RK_RGA2_INT_DONE_MASK;
		error = exec->intr_status & RK_RGA2_INT_ERROR_MASK;
		if (!done && !error) {
			if (exec->intr_status & RK_RGA2_INT_LINE_MASK) {
				rk_rga2_clear_line_irq(hw);
				return IRQ_HANDLED;
			}
			return IRQ_NONE;
		}
		exec->irq_seen = true;
		if (exec->intr_status & RK_RGA2_INT_CONFIG_ERR) {
			atomic_inc(&hw->rga->rga2_config_error_count);
			atomic_set(&hw->rga->rga2_last_config_intr,
				   exec->intr_status);
			atomic_set(&hw->rga->rga2_last_parse_status,
				   exec->parse_status);
		}
		rk_rga2_clear_irq(hw);
	}
	/*
	 * RGA3 keeps running after an error, and its shared line stays enabled
	 * until the thread runs, so a DONE can follow.  It must not turn the
	 * failed task into a good one or skip its recovery reset.
	 */
	if (!exec->irq_result) {
		exec->irq_result = rk_rga_irq_completion_result(hw->type, exec);
		if (exec->irq_result)
			atomic_inc(&hw->rga->irq_error_count);
	}

	return IRQ_WAKE_THREAD;
}

static irqreturn_t rk_rga_hw_clear_spurious_irq(struct rk_rga_hw *hw)
{
	u32 intr;

	if (hw->type == RK_RGA_HW_RGA3) {
		intr = rk_rga_read(hw, RK_RGA3_INT_RAW);
		if (!(intr & (RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK)))
			return IRQ_NONE;
		rk_rga3_clear_irq(hw);
	} else {
		intr = rk_rga_read(hw, RK_RGA2_INT);
		if (!(intr & (RK_RGA2_INT_DONE_MASK | RK_RGA2_INT_ERROR_MASK |
			      RK_RGA2_INT_LINE_MASK)))
			return IRQ_NONE;
		rk_rga2_clear_irq(hw);
	}

	atomic_inc(&hw->rga->irq_spurious_count);

	return IRQ_HANDLED;
}

/* Can @type run @task, and with which profile? */
int rk_rga_task_select_profile(const struct rga_req *task,
			       enum rk_rga_hw_type type,
			       union rk_rga_task_profile *profile)
{
	if (type == RK_RGA_HW_RGA3)
		return task->render_mode == RK_RGA_RENDER_BITBLT ?
		       rk_rga3_validate_bitblt(task, &profile->rga3_bitblt) :
		       -EOPNOTSUPP;

	switch (task->render_mode) {
	case RK_RGA_RENDER_BITBLT:
		return rk_rga2_validate_bitblt(task, &profile->rga2_bitblt);
	case RK_RGA_RENDER_COLOR_FILL:
		return rk_rga2_validate_color_fill(task, &profile->rga2_fill);
	case RK_RGA_RENDER_COLOR_PALETTE:
		return rk_rga2_validate_color_palette(task,
						      &profile->rga2_palette);
	case RK_RGA_RENDER_UPDATE_PALETTE:
		return rk_rga2_validate_update_palette(task);
	default:
		return -EOPNOTSUPP;
	}
}

VISIBLE_IF_KUNIT int rk_rga_task_plan_build(struct rk_rga_job *job,
					    enum rk_rga_hw_type hw_type)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	struct rga_req validation_task;
	const struct rga_req *validate_task;
	const struct rga_req *task;
	struct rk_rga_task_plan *plan;
	int ret;

	if (!exec || !job->tasks || job->current_task >= job->task_count)
		return -EINVAL;
	if (exec->plan)
		return exec->plan->hw_type == hw_type ? 0 : -EXDEV;

	task = &job->tasks[job->current_task];
	validate_task = rk_rga_job_validation_task(job, job->current_task,
						   &validation_task);
	plan = kzalloc(sizeof(*plan), GFP_KERNEL);
	if (!plan)
		return -ENOMEM;
	plan->hw_type = hw_type;
	plan->req = *task;
	/* Emitters see the destination as it lies in memory. */
	plan->req.dst = rk_rga_canvas_dst(task);

	ret = rk_rga_task_select_profile(validate_task, hw_type, &plan->profile);
	if (!ret && task->gauss_config.size && !job->gauss_coeffs)
		ret = -EINVAL;
	if (ret)
		goto err_free;

	if (hw_type == RK_RGA_HW_RGA3 && plan->profile.rga3_bitblt.swap_layers)
		rk_rga3_swap_blend_layers(plan);

	/* A fully validated immutable plan becomes visible as one publication. */
	smp_store_release(&exec->plan, plan);
	return 0;

err_free:
	kfree(plan);
	return ret;
}

const struct rk_rga_task_plan *
rk_rga_task_exec_plan(const struct rk_rga_task_exec *exec)
{
	/* Pair with task-plan release publication after validation completes. */
	return exec ? smp_load_acquire(&exec->plan) : NULL;
}

/* Write the commands of the planned task.  Planning is what can fail. */
VISIBLE_IF_KUNIT void rk_rga_job_emit_cmd(struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	const struct rk_rga_task_plan *plan = rk_rga_task_exec_plan(exec);

	memset(exec->cmd_vaddr, 0, exec->cmd_size);
	if (plan->hw_type == RK_RGA_HW_RGA3) {
		rk_rga3_emit_simple_bitblt(job, plan);
		return;
	}

	if (plan->req.render_mode == RK_RGA_RENDER_BITBLT)
		rk_rga2_emit_simple_bitblt(job, plan);
	else if (plan->req.render_mode == RK_RGA_RENDER_COLOR_FILL)
		rk_rga2_emit_color_fill(job, plan);
	else if (plan->req.render_mode == RK_RGA_RENDER_COLOR_PALETTE)
		rk_rga2_emit_color_palette(job, plan);
	else
		rk_rga2_emit_update_palette(job, plan);
	rk_rga2_emit_mmu(job);
}

int rk_rga_backend_start(struct rk_rga_hw *hw, struct rk_rga_job *job)
{
	struct rk_rga_task_exec *exec = READ_ONCE(job->current_exec);
	int ret;

	lockdep_assert_held(&hw->run_lock);
	if (WARN_ON_ONCE(!exec || exec->hw != hw))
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
	exec->power_owned = true;

	ret = rk_rga_job_prepare_hw_mappings(hw, job);
	if (ret)
		return ret;
	ret = rk_rga_task_plan_build(job, hw->type);
	if (ret)
		return ret;

	rk_rga_task_exec_sync_userptr_for_device(exec, hw->dev);
	exec->userptr_device_owned = true;

	ret = rk_rga_task_exec_alloc_cmd(exec, hw);
	if (ret)
		return ret;

	rk_rga_job_emit_cmd(job);
	if (hw->type == RK_RGA_HW_RGA3)
		ret = rk_rga3_execution_publish_and_start(hw, exec);
	else
		ret = rk_rga2_execution_publish_and_start(hw, exec);
	if (ret)
		return ret;

	return RK_RGA_BACKEND_QUEUED;
}

irqreturn_t rk_rga_irq_handler(int irq, void *data)
{
	struct rk_rga_hw *hw = data;
	struct rk_rga_task_exec *exec;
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
	exec = rk_rga_hw_active_exec_locked(hw);
	if (exec)
		ret = rk_rga_hw_irq_status(hw, exec);
	else
		ret = rk_rga_hw_clear_spurious_irq(hw);
	if (ret == IRQ_WAKE_THREAD) {
		if (rk_rga_task_exec_ref_empty(&hw->irq_ref)) {
			if (WARN_ON_ONCE(!rk_rga_task_exec_ref_clone(
						&hw->irq_ref, &hw->active_ref)))
				ret = IRQ_HANDLED;
		} else if (WARN_ON_ONCE(
			   hw->irq_ref.exec != hw->active_ref.exec ||
			   hw->irq_ref.generation !=
				hw->active_ref.generation)) {
			ret = IRQ_HANDLED;
		}
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);

	if (ret == IRQ_WAKE_THREAD)
		atomic_inc(&hw->rga->irq_count);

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
					struct rk_rga_job *job, int result,
					int reset_ret)
{
	struct rk_rga_session *dispatch_session = NULL;
	bool pending_tasks = job->current_task + 1 < job->task_count;
	bool requeued = false;
	int advance_ret;

	/*
	 * A failed recovery reset quarantines the core, so the remaining tasks
	 * cannot run on it and the request cannot be called successful. This
	 * is unreachable from the IRQ thread, which only resets when the task
	 * already failed, but the watchdog path resets on a salvaged
	 * completion too.
	 */
	if (reset_ret && pending_tasks && !result)
		result = -EIO;

	if (!reset_ret && !result && pending_tasks)
		rk_rga_job_release_hw(job);
	advance_ret = reset_ret ? 0 : rk_rga_job_advance_task(job, result);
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
		rk_rga_job_queue_ref(job, false);
		rk_rga_session_end_job_dispatch(dispatch_session);
	} else {
		rk_rga_job_complete_queued(job, result);
	}
	rk_rga_hw_dispatch(hw);
	/*
	 * A reset that stopped DMA can still have quarantined the core, when
	 * its MMU could not be put back into translation.  The dispatch above
	 * then failed the queue; work blocked in acquire needs the same.
	 */
	if (reset_ret || READ_ONCE(hw->recovery_failed))
		rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -EIO);
}

irqreturn_t rk_rga_irq_thread(int irq, void *data)
{
	struct rk_rga_hw *hw = data;
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec_ref trigger = {};
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	int reset_ret = 0;
	int result;

	atomic_inc(&hw->rga->irq_thread_count);
	if (!rk_rga_hw_take_irq_ref(hw, &trigger))
		return IRQ_HANDLED;
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	if (hw->active_ref.generation == trigger.generation &&
	    trigger.exec->irq_seen)
		exec = rk_rga_hw_take_active_if_locked(hw, trigger.exec,
						    &claim);
	else
		exec = NULL;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (!exec) {
		mutex_unlock(&hw->run_lock);
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&trigger));
		return IRQ_HANDLED;
	}
	WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&trigger));
	rk_rga_hw_cancel_timeout(hw);
	result = rk_rga_task_exec_terminal_result(exec, exec->irq_result);
	if (hw->type == RK_RGA_HW_RGA2 &&
	    (exec->intr_status & RK_RGA2_INT_CONFIG_ERR))
		rk_rga2_log_parse_error(hw, exec);
	if (result) {
		reset_ret = rk_rga_hw_reset_for_recovery(hw);
		/* Prevent a failed reset from retriggering on powered-off MMIO. */
		if (reset_ret)
			rk_rga_hw_quarantine_irq(hw);
	}
	if (reset_ret) {
		WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, false, &retirement));
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -EIO);
		return IRQ_HANDLED;
	}
	WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, true, &retirement));
	rk_rga_hw_finish_job_locked(hw, retirement.job, retirement.result,
				    reset_ret);

	return IRQ_HANDLED;
}

bool rk_rga_hw_mark_iommu_fault(struct rk_rga_hw *hw)
{
	struct rk_rga_fault_event *event;
	struct rk_rga_fault_event *pos;
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	bool marked = false;

	event = kzalloc(sizeof(*event), GFP_ATOMIC);
	if (event)
		INIT_LIST_HEAD(&event->node);
	spin_lock_irqsave(&hw->job_lock, flags);
	if (rk_rga_task_exec_ref_valid(&hw->active_ref)) {
		exec = hw->active_ref.exec;
		exec->iommu_fault_seen = true;
		exec->iommu_fault_work_pending = true;
		marked = true;
		if (!event)
			goto unlock;
		list_for_each_entry(pos, &hw->iommu_fault_events, node) {
			if (pos->ref.exec == hw->active_ref.exec &&
			    pos->ref.generation == hw->active_ref.generation) {
				goto unlock;
			}
		}
		if (rk_rga_task_exec_ref_clone(&event->ref, &hw->active_ref)) {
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
rk_rga_hw_iommu_fault_matches_locked(
	struct rk_rga_hw *hw, const struct rk_rga_task_exec_ref *fault)
{
	lockdep_assert_held(&hw->job_lock);

	return rk_rga_task_exec_ref_valid(fault) &&
	       hw->active_ref.exec == fault->exec &&
	       hw->active_ref.generation == fault->generation;
}

VISIBLE_IF_KUNIT bool
rk_rga_hw_take_iommu_fault_ref(struct rk_rga_hw *hw,
			       struct rk_rga_task_exec_ref *fault)
{
	struct rk_rga_fault_event *event = NULL;
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	bool taken = false;

	spin_lock_irqsave(&hw->job_lock, flags);
	if (!list_empty(&hw->iommu_fault_events)) {
		event = list_first_entry(&hw->iommu_fault_events,
					 struct rk_rga_fault_event, node);
		list_del_init(&event->node);
		taken = rk_rga_task_exec_ref_move(fault, &event->ref);
		if (taken)
			fault->exec->iommu_fault_work_pending = false;
	} else {
		/* The provider's atomic fault path may have failed allocation. */
		exec = rk_rga_hw_active_exec_locked(hw);
		if (exec && exec->iommu_fault_work_pending) {
			taken = rk_rga_task_exec_ref_get(fault, exec);
			if (taken)
				fault->exec->iommu_fault_work_pending = false;
		}
	}
	spin_unlock_irqrestore(&hw->job_lock, flags);
	kfree(event);

	return taken;
}

static void
rk_rga_hw_recover_active(struct rk_rga_hw *hw, bool iommu_fault,
			 const struct rk_rga_task_exec_ref *trigger)
{
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec *exec;
	unsigned long flags;
	bool irq_disabled;
	bool recover;
	int reset_ret;
	int result;

	irq_disabled = rk_rga_hw_disable_irq(hw);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	exec = rk_rga_hw_active_exec_locked(hw);
	if (exec && exec->iommu_fault_seen)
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
		recover = rk_rga_task_exec_ref_valid(trigger) &&
			  exec == trigger->exec &&
			  rk_rga_hw_active_generation_locked(hw) ==
				trigger->generation &&
			  !exec->irq_seen;
	if (!recover) {
		spin_unlock_irqrestore(&hw->job_lock, flags);
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		return;
	}

	if (hw->type == RK_RGA_HW_RGA3)
		rk_rga3_read_irq_status(hw, exec);
	else
		rk_rga2_read_irq_status(hw, exec);

	if (WARN_ON_ONCE(rk_rga_hw_take_active_locked(hw, &claim) != exec)) {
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
		bool done = hw->type == RK_RGA_HW_RGA3 ?
			    !!(exec->intr_status & RK_RGA3_INT_DONE_MASK) :
			    !!(exec->intr_status & RK_RGA2_INT_DONE_MASK);

		atomic_inc(&hw->rga->timeout_count);
		if (done) {
			/*
			 * The blit finished while the watchdog held the IRQ
			 * line masked, so the latched completion was never
			 * delivered.  Report what the hardware actually did;
			 * the recovery reset below still clears the latch.
			 */
			result = rk_rga_irq_completion_result(hw->type, exec);
		} else {
			result = -EBUSY;
		}
	}

	reset_ret = rk_rga_hw_reset_for_recovery(hw);
	if (reset_ret) {
		WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, false, &retirement));
		rk_rga_hw_enable_irq(hw, irq_disabled);
		mutex_unlock(&hw->run_lock);
		rk_rga_hw_abort_queued_jobs(hw, -EIO);
		rk_rga_abort_incompatible_pending_acquire_jobs(hw->rga, -EIO);
		return;
	}
	WARN_ON_ONCE(!rk_rga_task_exec_retire_engine(
			      hw, &claim, result, true, &retirement));
	rk_rga_hw_enable_irq(hw, irq_disabled);
	/*
	 * Completion moves after the unlock, matching the IRQ thread. The
	 * shared tail has to advance a multi-task request rather than complete
	 * it, and it must do that before dropping run_lock so the requeued job
	 * cannot be dispatched underneath this function.
	 */
	rk_rga_hw_finish_job_locked(hw, retirement.job, retirement.result,
				    reset_ret);
}

void rk_rga_hw_timeout_work(struct work_struct *work)
{
	struct delayed_work *delayed = to_delayed_work(work);
	struct rk_rga_hw *hw = container_of(delayed, struct rk_rga_hw,
					    timeout_work);
	struct rk_rga_task_exec_ref timeout = {};

	if (!rk_rga_hw_take_timeout_ref(hw, &timeout))
		return;
	rk_rga_hw_recover_active(hw, false, &timeout);
	WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&timeout));
}

void rk_rga_hw_iommu_fault_work(struct work_struct *work)
{
	struct rk_rga_hw *hw =
		container_of(work, struct rk_rga_hw, iommu_fault_work);
	struct rk_rga_task_exec_ref fault = {};

	while (rk_rga_hw_take_iommu_fault_ref(hw, &fault)) {
		rk_rga_hw_recover_active(hw, true, &fault);
		WARN_ON_ONCE(!rk_rga_task_exec_ref_put(&fault));
	}
}
