// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <kunit/test-bug.h>

static void rk_rga_kunit_device_release(struct device *dev)
{
}

static void rk_rga_kunit_cancel_delayed_work(void *data)
{
	cancel_delayed_work_sync(data);
}

static int rk_rga_kunit_pre_start_fails(struct rk_rga_hw *hw)
{
	return -ETIMEDOUT;
}

static void rk_rga_kunit_start_is_watched(struct rk_rga_hw *hw,
					  const struct rk_rga_task_exec *exec)
{
	KUNIT_EXPECT_TRUE(kunit_get_current_test(),
			  delayed_work_pending(&hw->timeout_work));
}

/*
 * The doorbell may ring only once the deadline is armed, or an engine that
 * hangs at once would never be recovered.  A start that cannot arm it, or
 * whose reset fails, must not reach the doorbell at all.
 */
static void rk_rga_start_order_kunit(struct kunit *test)
{
	static const struct {
		const struct rk_rga_engine *engine;
		u32 sys_ctrl;
		u32 doorbell;
		u32 ring;
	} engines[] = {
		{
			.engine = &rk_rga2_engine,
			.sys_ctrl = RK_RGA2_SYS_CTRL_AUTO_CKG |
				    RK_RGA2_SYS_CTRL_CMD_MODE,
			.doorbell = RK_RGA2_CMD_CTRL,
			.ring = RK_RGA2_CMD_CTRL_CMD_LINE_ST,
		}, {
			.engine = &rk_rga3_engine,
			.sys_ctrl = RK_RGA3_SYS_CTRL_CMD_MODE |
				    RK_RGA3_SYS_CTRL_RGA_LGC_CLK_ON,
			.doorbell = RK_RGA3_CMD_CTRL,
			.ring = RK_RGA3_CMD_CTRL_LINE_START,
		},
	};

	for (u32 i = 0; i < ARRAY_SIZE(engines); i++) {
		struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
		struct rk_rga_engine broken = *engines[i].engine;
		struct rk_rga_engine watched = *engines[i].engine;
		u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
		struct rk_rga_task_exec *exec;
		struct rk_rga_job *job;
		bool installed;
		int ret;

		KUNIT_ASSERT_NOT_NULL(test, regs);
		job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, job);
		hw->rga = rk_rga_kunit_alloc_service(test);
		KUNIT_ASSERT_NOT_NULL(test, hw->rga);
		ret = kunit_add_action_or_reset(test,
						rk_rga_kunit_cancel_delayed_work,
						&hw->timeout_work);
		KUNIT_ASSERT_EQ(test, ret, 0);
		hw->engine = engines[i].engine;
		hw->regs = (void __iomem *)regs;
		rk_rga_job_init(job);
		exec = job->current_exec;
		exec->hw = hw;
		exec->plan = kunit_kzalloc(test, sizeof(*exec->plan),
					   GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, exec->plan);

		/* The deadline watches the slot, which is still empty. */
		mutex_lock(&hw->run_lock);
		KUNIT_EXPECT_EQ(test, rk_rga_task_exec_go(hw, exec), -ESTALE);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4], 0U);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->timeout_work));
		KUNIT_EXPECT_EQ(test, exec->hw_start_ns, 0ULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.started_job_count),
				0);

		spin_lock_irq(&hw->job_lock);
		installed = rk_rga_hw_install_active_locked(hw, exec);
		spin_unlock_irq(&hw->job_lock);
		KUNIT_EXPECT_TRUE(test, installed);

		broken.pre_start = rk_rga_kunit_pre_start_fails;
		hw->engine = &broken;
		KUNIT_EXPECT_EQ(test, rk_rga_task_exec_go(hw, exec), -ETIMEDOUT);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4], 0U);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->timeout_work));
		KUNIT_EXPECT_EQ(test, exec->hw_start_ns, 0ULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.started_job_count),
				0);
		KUNIT_EXPECT_FALSE(test, hw->recovery_failed);

		watched.start = rk_rga_kunit_start_is_watched;
		hw->engine = &watched;
		KUNIT_EXPECT_EQ(test, rk_rga_task_exec_go(hw, exec), 0);

		hw->engine = engines[i].engine;
		KUNIT_EXPECT_EQ(test, rk_rga_task_exec_go(hw, exec), 0);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4],
				engines[i].ring);
		KUNIT_EXPECT_EQ(test, regs[RK_RGA2_SYS_CTRL / 4],
				engines[i].sys_ctrl);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));
		KUNIT_EXPECT_NE(test, exec->hw_start_ns, 0ULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.started_job_count),
				2);
		mutex_unlock(&hw->run_lock);
	}
}

/* What each interrupt register value means for the job. */
static void rk_rga_read_irq_kunit(struct kunit *test)
{
	static const struct {
		const struct rk_rga_engine *engine;
		u32 offset;
		u32 intr;
		bool done;
		bool progress;
		int error;
	} cases[] = {
		{ &rk_rga3_engine, RK_RGA3_INT_RAW, 0 },
		{ &rk_rga3_engine, RK_RGA3_INT_RAW, RK_RGA3_INT_FRM_DONE,
		  .done = true },
		{ &rk_rga3_engine, RK_RGA3_INT_RAW,
		  RK_RGA3_INT_FRM_DONE | RK_RGA3_INT_RGA_MMU_INTR,
		  .done = true, .error = -EACCES },
		{ &rk_rga3_engine, RK_RGA3_INT_RAW,
		  RK_RGA3_INT_FRM_DONE | RK_RGA3_INT_RGA_MI_RD_BUS_ERR,
		  .done = true, .error = -EFAULT },
		{ &rk_rga2_engine, RK_RGA2_INT, 0 },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG, .done = true },
		{ &rk_rga2_engine, RK_RGA2_INT, RK_RGA2_INT_READ_CNT_FLAG,
		  .progress = true },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG | RK_RGA2_INT_MMU_INT_FLAG,
		  .done = true, .error = -EACCES },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG | RK_RGA2_INT_CONFIG_ERR,
		  .done = true, .error = -EACCES },
		{ &rk_rga2_engine, RK_RGA2_INT, RK_RGA2_INT_ERROR_INT_FLAG,
		  .error = -EFAULT },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ERROR_INT_FLAG | RK_RGA2_INT_CONFIG_ERR,
		  .error = -EACCES },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ERROR_INT_FLAG | RK_RGA2_INT_MMU_INT_FLAG,
		  .error = -EFAULT },
	};
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs = (void __iomem *)regs;
	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		struct rk_rga_irq irq = {};

		regs[cases[i].offset / 4] = cases[i].intr;
		cases[i].engine->read_irq(hw, &irq);
		KUNIT_EXPECT_EQ_MSG(test, irq.done, cases[i].done, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, irq.progress, cases[i].progress,
				    "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, irq.error, cases[i].error,
				    "case %u", i);
	}

	KUNIT_EXPECT_TRUE(test, RK_RGA2_INT_CLEAR_MASK &
			  RK_RGA2_INT_CONFIG_ERR_CLEAR);
	KUNIT_EXPECT_TRUE(test, RK_RGA2_INT_ENABLE_MASK &
			  RK_RGA2_INT_CONFIG_ERR_EN);
	KUNIT_EXPECT_EQ(test, RK_RGA2_PARSE_KNOWN_MASK, GENMASK(3, 0));
}

static void rk_rga_hw_irq_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	struct rk_rga_task_exec exec = {};
	struct rk_rga_service *rga;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw->rga = rga;
	hw->regs = (void __iomem *)regs;

	/* A DONE that follows an error does not undo it. */
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &exec), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, exec.irq.error, -EFAULT);
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_FRM_DONE;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &exec), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, exec.irq.error, -EFAULT);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.irq_error_count), 1);
	exec.iommu_fault_seen = true;
	KUNIT_EXPECT_EQ(test, rk_rga_task_exec_terminal_result(&exec, 0), -EIO);

	/* The peer on the shared line. */
	regs[RK_RGA3_INT_RAW / 4] = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &exec), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, NULL), IRQ_NONE);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.irq_spurious_count), 0);

	/* An empty slot: every latch is cleared, an error alone included. */
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	regs[RK_RGA3_INT_CLR / 4] = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, NULL), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.irq_spurious_count), 1);
	KUNIT_EXPECT_EQ(test, regs[RK_RGA3_INT_CLR / 4],
			(u32)(RK_RGA3_INT_DONE_MASK | RK_RGA3_INT_ERROR_MASK));

	/* Progress ends nothing. */
	memset(&exec, 0, sizeof(exec));
	hw->engine = &rk_rga2_engine;
	regs[RK_RGA2_INT / 4] = RK_RGA2_INT_WRITE_CNT_FLAG;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &exec), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, exec.irq_seen);
	KUNIT_EXPECT_EQ(test, regs[RK_RGA2_INT / 4],
			(u32)(RK_RGA2_INT_LINE_RD_CLEAR |
			      RK_RGA2_INT_LINE_WR_CLEAR));
}

/* The parser's verdict is counted once per failed run. */
static void rk_rga_report_error_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_irq irq = {
		.intr = RK_RGA2_INT_MMU_INT_FLAG,
		.parse_status = RK_RGA2_PARSE_SRC1_ODD_VIOLATION,
		.error = -EACCES,
	};
	struct rk_rga_service *rga;

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw->rga = rga;

	rk_rga2_engine.report_error(hw, &irq);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.rga2_config_error_count),
			0);

	irq.intr = RK_RGA2_INT_CONFIG_ERR;
	rk_rga2_engine.report_error(hw, &irq);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.rga2_config_error_count),
			1);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.rga2_last_config_intr),
			(int)RK_RGA2_INT_CONFIG_ERR);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.rga2_last_parse_status),
			(int)RK_RGA2_PARSE_SRC1_ODD_VIOLATION);
}

static void rk_rga_iommu_fault_generation_kunit(struct kunit *test)
{
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec_ref fault = {};
	struct rk_rga_task_exec *taken;
	struct rk_rga_hw *hw;
	struct rk_rga_job *target;
	struct rk_rga_job *replacement;
	unsigned long flags;
	bool matches;

	hw = rk_rga_kunit_alloc_hw(test);
	/* A job embeds work items, so it cannot live on the stack. */
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	replacement = kunit_kzalloc(test, sizeof(*replacement), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, replacement);
	rk_rga_job_init(target);
	rk_rga_job_init(replacement);

	hw->activation_generation_seq = U64_MAX;
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, target->current_exec));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, target->current_exec);
	KUNIT_EXPECT_EQ(test, hw->active_ref.generation, 1ULL);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, target->current_exec->iommu_fault_seen);
	KUNIT_EXPECT_TRUE(test, target->current_exec->iommu_fault_work_pending);
	KUNIT_EXPECT_EQ(test,
			rk_rga_task_exec_terminal_result(target->current_exec, 0),
			-EIO);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_take_iommu_fault_ref(hw, &fault));
	KUNIT_EXPECT_FALSE(test, target->current_exec->iommu_fault_work_pending);
	spin_lock_irqsave(&hw->job_lock, flags);
	matches = rk_rga_hw_iommu_fault_matches_locked(hw, &fault);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_EXPECT_TRUE(test, matches);
	KUNIT_EXPECT_PTR_EQ(test, taken, target->current_exec);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&claim));

	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, replacement->current_exec));
	matches = rk_rga_hw_iommu_fault_matches_locked(hw, &fault);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_FALSE(test, matches);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&fault));

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_ASSERT_NOT_NULL(test, taken);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&claim));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(target));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(replacement));
}

static void rk_rga_reset_failure_retains_active_kunit(struct kunit *test)
{
	struct rk_rga_task_exec_ref claim = {};
	struct rk_rga_task_exec_ref fault = {};
	struct rk_rga_retirement retirement = {};
	struct rk_rga_task_exec *taken;
	struct rk_rga_hw *hw;
	struct rk_rga_job *target;
	unsigned long flags;
	bool quarantined = false;

	hw = rk_rga_kunit_alloc_hw(test);
	/* A job embeds work items, so it cannot live on the stack. */
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	rk_rga_job_init(target);
	hw->activation_generation_seq = 6;
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, target->current_exec));
	spin_unlock_irqrestore(&hw->job_lock, flags);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_mark_iommu_fault(hw));
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_take_iommu_fault_ref(hw, &fault));
	KUNIT_EXPECT_FALSE(test, target->current_exec->iommu_fault_work_pending);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (taken == target->current_exec)
		quarantined = rk_rga_task_exec_retire_engine(
			hw, &claim, -EIO, false, &retirement);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_PTR_EQ(test, taken, target->current_exec);
	KUNIT_ASSERT_TRUE(test, quarantined);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, target->current_exec);
	KUNIT_EXPECT_EQ(test, hw->active_ref.generation, 7ULL);
	KUNIT_EXPECT_EQ(test, target->current_exec->state,
			RK_RGA_TASK_EXEC_QUARANTINED);
	KUNIT_EXPECT_PTR_EQ(test, retirement.job, target);
	KUNIT_EXPECT_EQ(test, retirement.result, -EIO);
	KUNIT_EXPECT_EQ(test, retirement.disposition,
			RK_RGA_RETIRE_QUARANTINED);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_empty(&claim));
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_take_iommu_fault_ref(hw, &claim));

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_ASSERT_NOT_NULL(test, taken);
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&claim));
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_ref_put(&fault));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(target));
}

static void rk_rga_abort_reset_failure_retains_dma_kunit(struct kunit *test)
{
	struct rk_rga_job_mapping mapping = {};
	struct rk_rga_service *rga;
	struct rk_rga_hw *hw;
	struct rk_rga_job *job;
	struct device *dev;
	int ret;

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw = rk_rga_kunit_alloc_hw(test);
	job = kunit_kzalloc(test, sizeof(*job), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job);
	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);

	device_initialize(dev);
	dev->release = rk_rga_kunit_device_release;
	KUNIT_ASSERT_EQ(test, dev_set_name(dev, "rga-rewrite-kunit"), 0);
	hw->dev = dev;
	hw->rga = rga;
	hw->regs_live_count = 1;
	/* These registers never report a finished reset. */
	hw->engine = &rk_rga3_engine;
	hw->regs = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)hw->regs);
	refcount_set(&hw->refs, 3);

	rk_rga_job_init(job);
	job->current_exec->hw = hw;
	job->rga = rga;
	job->exec_storage.mappings = &mapping;
	job->exec_storage.mapping_count = 1;
	job->exec_storage.userptr_device_owned = true;
	mutex_lock(&hw->run_lock);
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, job->current_exec));
	spin_unlock_irq(&hw->job_lock);
	mutex_unlock(&hw->run_lock);

	ret = rk_rga_hw_abort_jobs(hw, -ENODEV);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec, job->current_exec);
	KUNIT_EXPECT_EQ(test, job->current_exec->state,
			RK_RGA_TASK_EXEC_QUARANTINED);
	KUNIT_EXPECT_PTR_EQ(test, job->exec_storage.mappings, &mapping);
	KUNIT_EXPECT_EQ(test, job->exec_storage.mapping_count, 1U);
	KUNIT_EXPECT_TRUE(test, job->exec_storage.userptr_device_owned);
	KUNIT_EXPECT_EQ(test, hw->regs_live_count, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 3);
	KUNIT_EXPECT_FALSE(test, job->done);

	/* Stack-backed mapping is intentionally retained only for this check. */
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_PTR_EQ(test,
			    rk_rga_hw_take_active_locked(hw, &hw->timeout_ref),
			    job->current_exec);
	spin_unlock_irq(&hw->job_lock);
	job->exec_storage.mappings = NULL;
	job->exec_storage.mapping_count = 0;
	job->exec_storage.userptr_device_owned = false;
	job->current_exec->hw = NULL;
	KUNIT_EXPECT_TRUE(test, rk_rga_task_exec_retire(job->current_exec));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_task_exec_ref_put(&hw->timeout_ref));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(job));
	put_device(dev);
}

static void rk_rga_timeout_target_replacement_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw;
	struct rk_rga_job *target;
	struct rk_rga_job *replacement;
	int ret;

	/* timeout_work uses INIT_DELAYED_WORK(), so keep its owner off-stack. */
	hw = rk_rga_kunit_alloc_hw(test);
	hw->engine = &rk_rga3_engine;
	hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	hw->regs = (void __iomem *)kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, (void __force *)hw->regs);
	ret = kunit_add_action_or_reset(test,
					rk_rga_kunit_cancel_delayed_work,
					&hw->timeout_work);
	KUNIT_ASSERT_EQ(test, ret, 0);
	/* A job embeds work items, so it cannot live on the stack. */
	target = kunit_kzalloc(test, sizeof(*target), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, target);
	replacement = kunit_kzalloc(test, sizeof(*replacement), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, replacement);
	rk_rga_job_init(target);
	rk_rga_job_init(replacement);
	mutex_lock(&hw->run_lock);
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_install_active_locked(
					hw, replacement->current_exec));
	spin_unlock_irq(&hw->job_lock);
	mutex_unlock(&hw->run_lock);
	/*
	 * An old execution from another dispatch must not consume the current
	 * slot.  The typed reference keeps that stale identity alive long enough
	 * for the worker to reject it without dereferencing recycled storage.
	 */
	target->current_exec->generation = 1;
	KUNIT_ASSERT_TRUE(test, rk_rga_task_exec_ref_get(
					&hw->timeout_ref, target->current_exec));

	rk_rga_hw_timeout_work(&hw->timeout_work.work);

	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);
	/* Every typed execution reference pins its job: the slot holds one. */
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);

	KUNIT_ASSERT_EQ(test, rk_rga_hw_schedule_timeout(
					hw, replacement->current_exec), 0);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_EQ(test, hw->timeout_ref.generation,
			replacement->current_exec->generation);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/* An expiry left over from the last task leaves the armed one alone. */
	rk_rga_hw_timeout_work(&hw->timeout_work.work);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/* Nor does an interrupt latched before the task was started retire it. */
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_task_exec_ref_clone(&hw->irq_ref,
							   &hw->active_ref));
	spin_unlock_irq(&hw->job_lock);
	replacement->current_exec->irq_seen = true;
	replacement->current_exec->irq.error = -EFAULT;
	rk_rga_task_exec_forget_irq(hw, replacement->current_exec);
	KUNIT_EXPECT_EQ(test, replacement->current_exec->irq.error, 0);
	KUNIT_EXPECT_EQ(test, rk_rga_irq_thread(0, hw), IRQ_HANDLED);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.exec,
			    replacement->current_exec);
	KUNIT_EXPECT_PTR_EQ(test, hw->irq_ref.exec, NULL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	rk_rga_hw_cancel_timeout_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.exec, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 2);

	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_PTR_EQ(test,
			    rk_rga_hw_take_active_locked(hw, &hw->timeout_ref),
			    replacement->current_exec);
	spin_unlock_irq(&hw->job_lock);
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_task_exec_retire(replacement->current_exec));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_task_exec_ref_put(&hw->timeout_ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->refs), 1);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_exec_storage(target));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_job_release_exec_storage(replacement));
	kunit_release_action(test, rk_rga_kunit_cancel_delayed_work,
			     &hw->timeout_work);
}

static struct kunit_case rk_rga_run_test_cases[] = {
	KUNIT_CASE(rk_rga_start_order_kunit),
	KUNIT_CASE(rk_rga_read_irq_kunit),
	KUNIT_CASE(rk_rga_hw_irq_kunit),
	KUNIT_CASE(rk_rga_report_error_kunit),
	KUNIT_CASE(rk_rga_iommu_fault_generation_kunit),
	KUNIT_CASE(rk_rga_reset_failure_retains_active_kunit),
	KUNIT_CASE(rk_rga_abort_reset_failure_retains_dma_kunit),
	KUNIT_CASE(rk_rga_timeout_target_replacement_kunit),
	{ }
};

static struct kunit_suite rk_rga_run_test_suite = {
	.name = "rk_rga_rewrite_run",
	.test_cases = rk_rga_run_test_cases,
};

kunit_test_suite(rk_rga_run_test_suite);
