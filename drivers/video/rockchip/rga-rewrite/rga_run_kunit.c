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

/* A reset that leaves an interrupt behind, already recorded for the run. */
static int rk_rga_kunit_pre_start_latches(struct rk_rga_hw *hw)
{
	hw->active_ref.run->irq_seen = true;

	return 0;
}

static void rk_rga_kunit_start_is_watched(struct rk_rga_hw *hw,
					  const struct rk_rga_run *run)
{
	struct kunit *test = kunit_get_current_test();

	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));
	KUNIT_EXPECT_FALSE(test, run->irq_seen);
}

/*
 * The doorbell may ring only once the deadline is armed, or an engine that
 * hangs at once would never be recovered.  A start that cannot arm it, or
 * whose reset fails, must not reach the doorbell at all.  An interrupt that was
 * latched before the doorbell must not end the run.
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
		struct rk_rga_run *run = rk_rga_kunit_run(test, NULL);
		int ret;

		KUNIT_ASSERT_NOT_NULL(test, regs);
		hw->rga = rk_rga_kunit_alloc_service(test);
		KUNIT_ASSERT_NOT_NULL(test, hw->rga);
		ret = kunit_add_action_or_reset(test,
						rk_rga_kunit_cancel_delayed_work,
						&hw->timeout_work);
		KUNIT_ASSERT_EQ(test, ret, 0);
		hw->engine = engines[i].engine;
		hw->index = i + 1;
		hw->regs = (void __iomem *)regs;
		run->hw = hw;
		run->plan = kunit_kzalloc(test, sizeof(*run->plan), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, run->plan);

		/* The deadline watches the slot, which is still empty. */
		mutex_lock(&hw->run_lock);
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, run), -ESTALE);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4], 0U);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->timeout_work));
		KUNIT_EXPECT_EQ(test, run->start_ns, 0ULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.started_job_count),
				0);
		mutex_unlock(&hw->run_lock);

		rk_rga_kunit_install(test, hw, run);
		mutex_lock(&hw->run_lock);
		broken.pre_start = rk_rga_kunit_pre_start_fails;
		hw->engine = &broken;
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, run), -ETIMEDOUT);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4], 0U);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->timeout_work));
		KUNIT_EXPECT_EQ(test, run->start_ns, 0ULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.started_job_count),
				0);
		KUNIT_EXPECT_FALSE(test, hw->recovery_failed);

		watched.pre_start = rk_rga_kunit_pre_start_latches;
		watched.start = rk_rga_kunit_start_is_watched;
		hw->engine = &watched;
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, run), 0);

		hw->engine = engines[i].engine;
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, run), 0);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4],
				engines[i].ring);
		KUNIT_EXPECT_EQ(test, regs[RK_RGA2_SYS_CTRL / 4],
				engines[i].sys_ctrl);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));
		KUNIT_EXPECT_NE(test, run->start_ns, 0ULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.started_job_count),
				2);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&hw->rga->stats.started_core_count[hw->index]),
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
	struct rk_rga_run run = {};
	struct rk_rga_service *rga;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw->rga = rga;
	hw->regs = (void __iomem *)regs;

	/* A DONE that follows an error does not undo it. */
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &run), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, run.irq.error, -EFAULT);
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_FRM_DONE;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &run), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, run.irq.error, -EFAULT);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.irq_error_count), 1);
	run.iommu_fault_seen = true;
	KUNIT_EXPECT_EQ(test, rk_rga_run_result(&run, 0), -EIO);

	/* Nor does it hide an error that follows it. */
	memset(&run, 0, sizeof(run));
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &run), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, run.irq.error, 0);
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &run), IRQ_WAKE_THREAD);
	KUNIT_EXPECT_EQ(test, run.irq.error, -EFAULT);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.irq_error_count), 2);

	/* The peer on the shared line. */
	regs[RK_RGA3_INT_RAW / 4] = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &run), IRQ_NONE);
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
	memset(&run, 0, sizeof(run));
	hw->engine = &rk_rga2_engine;
	regs[RK_RGA2_INT / 4] = RK_RGA2_INT_WRITE_CNT_FLAG;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, &run), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, run.irq_seen);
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

enum rk_rga_kunit_end {
	RK_RGA_KUNIT_END_IRQ,
	RK_RGA_KUNIT_END_DEADLINE,
	RK_RGA_KUNIT_END_FAULT,
	RK_RGA_KUNIT_END_COUNT,
};

/* Latch @intr in an engine that has a run, and let @end be who notices. */
static void rk_rga_kunit_end_run(struct kunit *test,
				 const struct rk_rga_engine *engine, u32 offset,
				 u32 intr, enum rk_rga_kunit_end end, int result)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	struct rk_rga_stats *stats;
	struct rk_rga_run *run;
	struct rk_rga_job *job;
	bool config_error;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, hw->rga);
	stats = &hw->rga->stats;
	hw->engine = engine;
	hw->index = 1;
	hw->regs = (void __iomem *)regs;
	hw->regs_live_count = 1;
	/* Without this RGA3's reset would time out. */
	regs[RK_RGA3_RO_SRST / 4] = RK_RGA3_RO_SRST_RST_DONE;

	run = rk_rga_kunit_run(test, hw);
	job = run->job;
	job->rga = hw->rga;
	refcount_inc(&hw->refs);
	run->hw = hw;
	run->start_ns = 1;
	/* The end drops the reference that queueing took.  Outlive it. */
	rk_rga_job_get(job);

	regs[offset / 4] = intr;
	switch (end) {
	case RK_RGA_KUNIT_END_IRQ:
		KUNIT_EXPECT_EQ(test, rk_rga_irq_handler(0, hw), IRQ_WAKE_THREAD);
		KUNIT_EXPECT_EQ(test, rk_rga_irq_thread(0, hw), IRQ_HANDLED);
		break;
	case RK_RGA_KUNIT_END_DEADLINE:
		KUNIT_ASSERT_EQ(test, rk_rga_hw_schedule_timeout(hw, run), 0);
		cancel_delayed_work_sync(&hw->timeout_work);
		rk_rga_hw_timeout_work(&hw->timeout_work.work);
		break;
	default:
		KUNIT_EXPECT_TRUE(test, rk_rga_hw_mark_iommu_fault(hw));
		rk_rga_hw_iommu_fault_work(&hw->iommu_fault_work);
	}

	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ_MSG(test, job->result, result, "%s intr %#x end %d",
			    engine->name, intr, end);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);

	KUNIT_EXPECT_NE(test, atomic64_read(&stats->hw_total_ns), 0LL);
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->hw_total_core_ns[1]),
			atomic64_read(&stats->hw_total_ns));
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->hw_max_core_ns[1]),
			atomic64_read(&stats->hw_max_ns));
	/* Only the interrupt thread asks the parser what it did not like. */
	config_error = engine == &rk_rga2_engine && end == RK_RGA_KUNIT_END_IRQ &&
		       (intr & RK_RGA2_INT_CONFIG_ERR);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->rga2_config_error_count),
			(int)config_error);

	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_runs(job));
}

/*
 * The result of a job depends on who ends its run.  An interrupt reports what
 * the engine said.  The deadline does so only if the engine is done, else the
 * engine hangs.  After an IOMMU fault nothing the engine says counts.
 */
static void rk_rga_run_result_kunit(struct kunit *test)
{
	static const struct {
		const struct rk_rga_engine *engine;
		u32 offset;
		u32 intr;
		int irq;
		int deadline;
	} cases[] = {
		{ &rk_rga3_engine, RK_RGA3_INT_RAW, RK_RGA3_INT_FRM_DONE, 0, 0 },
		{ &rk_rga3_engine, RK_RGA3_INT_RAW,
		  RK_RGA3_INT_RGA_MI_RD_BUS_ERR, -EFAULT, -EBUSY },
		{ &rk_rga3_engine, RK_RGA3_INT_RAW,
		  RK_RGA3_INT_FRM_DONE | RK_RGA3_INT_RGA_MMU_INTR,
		  -EACCES, -EACCES },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG, 0, 0 },
		{ &rk_rga2_engine, RK_RGA2_INT, RK_RGA2_INT_CONFIG_ERR,
		  -EACCES, -EBUSY },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG | RK_RGA2_INT_CONFIG_ERR,
		  -EACCES, -EACCES },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		const int results[RK_RGA_KUNIT_END_COUNT] = {
			[RK_RGA_KUNIT_END_IRQ] = cases[i].irq,
			[RK_RGA_KUNIT_END_DEADLINE] = cases[i].deadline,
			[RK_RGA_KUNIT_END_FAULT] = -EIO,
		};

		for (u32 end = 0; end < RK_RGA_KUNIT_END_COUNT; end++)
			rk_rga_kunit_end_run(test, cases[i].engine,
					     cases[i].offset, cases[i].intr,
					     end, results[end]);
	}
}

static void rk_rga_iommu_fault_generation_kunit(struct kunit *test)
{
	struct rk_rga_run_ref claim = {};
	struct rk_rga_run_ref fault = {};
	struct rk_rga_run *replacement;
	struct rk_rga_run *target;
	struct rk_rga_run *taken;
	struct rk_rga_hw *hw;
	unsigned long flags;
	bool matches;

	hw = rk_rga_kunit_alloc_hw(test);
	hw->activation_generation_seq = U64_MAX;
	target = rk_rga_kunit_run(test, hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, target);
	KUNIT_EXPECT_EQ(test, hw->active_ref.generation, 1ULL);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_TRUE(test, target->iommu_fault_seen);
	KUNIT_EXPECT_TRUE(test, target->iommu_fault_work_pending);
	KUNIT_EXPECT_EQ(test, rk_rga_run_result(target, 0), -EIO);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_take_iommu_fault_ref(hw, &fault));
	KUNIT_EXPECT_FALSE(test, target->iommu_fault_work_pending);
	spin_lock_irqsave(&hw->job_lock, flags);
	matches = rk_rga_hw_iommu_fault_matches_locked(hw, &fault);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_EXPECT_TRUE(test, matches);
	KUNIT_EXPECT_PTR_EQ(test, taken, target);
	KUNIT_EXPECT_TRUE(test, rk_rga_run_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_put(&claim));

	replacement = rk_rga_kunit_run(test, hw);
	spin_lock_irqsave(&hw->job_lock, flags);
	matches = rk_rga_hw_iommu_fault_matches_locked(hw, &fault);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_EXPECT_FALSE(test, matches);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, replacement);
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_put(&fault));

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_ASSERT_NOT_NULL(test, taken);
	KUNIT_EXPECT_TRUE(test, rk_rga_run_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_put(&claim));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_runs(target->job));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_runs(replacement->job));
}

static void rk_rga_reset_failure_retains_active_kunit(struct kunit *test)
{
	struct rk_rga_run_ref claim = {};
	struct rk_rga_run_ref fault = {};
	struct rk_rga_retirement retirement = {};
	struct rk_rga_run *target;
	struct rk_rga_run *taken;
	struct rk_rga_hw *hw;
	unsigned long flags;
	bool quarantined = false;

	hw = rk_rga_kunit_alloc_hw(test);
	hw->activation_generation_seq = 6;
	target = rk_rga_kunit_run(test, hw);
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_mark_iommu_fault(hw));
	KUNIT_ASSERT_TRUE(test, rk_rga_hw_take_iommu_fault_ref(hw, &fault));
	KUNIT_EXPECT_FALSE(test, target->iommu_fault_work_pending);
	mutex_lock(&hw->run_lock);
	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	if (taken == target)
		quarantined = rk_rga_run_end(hw, &claim, -EIO, false,
					     &retirement);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_PTR_EQ(test, taken, target);
	KUNIT_ASSERT_TRUE(test, quarantined);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, target);
	KUNIT_EXPECT_EQ(test, hw->active_ref.generation, 7ULL);
	KUNIT_EXPECT_EQ(test, target->state, RK_RGA_RUN_QUARANTINED);
	KUNIT_EXPECT_PTR_EQ(test, retirement.job, target->job);
	KUNIT_EXPECT_EQ(test, retirement.result, -EIO);
	KUNIT_EXPECT_EQ(test, retirement.disposition,
			RK_RGA_RETIRE_QUARANTINED);
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_empty(&claim));
	KUNIT_EXPECT_FALSE(test, rk_rga_hw_take_iommu_fault_ref(hw, &claim));

	spin_lock_irqsave(&hw->job_lock, flags);
	taken = rk_rga_hw_take_active_locked(hw, &claim);
	spin_unlock_irqrestore(&hw->job_lock, flags);
	KUNIT_ASSERT_NOT_NULL(test, taken);
	KUNIT_EXPECT_TRUE(test, rk_rga_run_retire(taken));
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_put(&claim));
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_put(&fault));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_runs(target->job));
}

static void rk_rga_abort_reset_failure_retains_dma_kunit(struct kunit *test)
{
	struct rk_rga_mapping mapping = {};
	struct rk_rga_service *rga;
	struct rk_rga_run *run;
	struct rk_rga_hw *hw;
	struct device *dev;
	int ret;

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	hw = rk_rga_kunit_alloc_hw(test);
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

	run = rk_rga_kunit_run(test, hw);
	run->hw = hw;
	run->job->rga = rga;
	run->mem.maps = &mapping;
	run->mem.count = 1;
	run->mem.on_device = true;

	ret = rk_rga_hw_abort_jobs(hw, -ENODEV);
	KUNIT_EXPECT_EQ(test, ret, -ETIMEDOUT);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, run);
	KUNIT_EXPECT_EQ(test, run->state, RK_RGA_RUN_QUARANTINED);
	KUNIT_EXPECT_PTR_EQ(test, run->mem.maps, &mapping);
	KUNIT_EXPECT_EQ(test, run->mem.count, 1U);
	KUNIT_EXPECT_TRUE(test, run->mem.on_device);
	KUNIT_EXPECT_EQ(test, hw->regs_live_count, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 3);
	KUNIT_EXPECT_FALSE(test, run->job->done);

	/* Stack-backed mapping is intentionally retained only for this check. */
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_PTR_EQ(test,
			    rk_rga_hw_take_active_locked(hw, &hw->timeout_ref),
			    run);
	spin_unlock_irq(&hw->job_lock);
	run->mem.maps = NULL;
	run->mem.count = 0;
	run->mem.on_device = false;
	run->hw = NULL;
	KUNIT_EXPECT_TRUE(test, rk_rga_run_retire(run));
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_put(&hw->timeout_ref));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_runs(run->job));
	put_device(dev);
}

static void rk_rga_timeout_target_replacement_kunit(struct kunit *test)
{
	struct rk_rga_run *replacement;
	struct rk_rga_run *target;
	struct rk_rga_hw *hw;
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
	target = rk_rga_kunit_run(test, NULL);
	replacement = rk_rga_kunit_run(test, hw);
	/*
	 * An old run from another dispatch must not consume the current
	 * slot.  The typed reference keeps that stale identity alive long enough
	 * for the worker to reject it without dereferencing recycled storage.
	 */
	target->generation = 1;
	KUNIT_ASSERT_TRUE(test, rk_rga_run_ref_get(&hw->timeout_ref,
						   target));

	rk_rga_hw_timeout_work(&hw->timeout_work.work);

	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, replacement);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.run, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->job->refs), 1);
	/* Every reference to a run pins its job: the slot holds one. */
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->job->refs), 2);

	KUNIT_ASSERT_EQ(test, rk_rga_hw_schedule_timeout(hw, replacement), 0);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.run, replacement);
	KUNIT_EXPECT_EQ(test, hw->timeout_ref.generation,
			replacement->generation);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->job->refs), 3);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/* An expiry left over from the last task leaves the armed one alone. */
	rk_rga_hw_timeout_work(&hw->timeout_work.work);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, replacement);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.run, replacement);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	/* Nor does an interrupt latched before the task was started retire it. */
	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_TRUE(test, rk_rga_run_ref_clone(&hw->irq_ref,
						     &hw->active_ref));
	spin_unlock_irq(&hw->job_lock);
	replacement->irq_seen = true;
	replacement->irq.error = -EFAULT;
	rk_rga_run_forget_irq(hw, replacement);
	KUNIT_EXPECT_EQ(test, replacement->irq.error, 0);
	KUNIT_EXPECT_EQ(test, rk_rga_irq_thread(0, hw), IRQ_HANDLED);
	KUNIT_EXPECT_PTR_EQ(test, hw->active_ref.run, replacement);
	KUNIT_EXPECT_PTR_EQ(test, hw->irq_ref.run, NULL);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->timeout_work));

	rk_rga_hw_cancel_timeout_sync(hw);
	KUNIT_EXPECT_PTR_EQ(test, hw->timeout_ref.run, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->job->refs), 2);

	spin_lock_irq(&hw->job_lock);
	KUNIT_ASSERT_PTR_EQ(test,
			    rk_rga_hw_take_active_locked(hw, &hw->timeout_ref),
			    replacement);
	spin_unlock_irq(&hw->job_lock);
	KUNIT_EXPECT_TRUE(test, rk_rga_run_retire(replacement));
	KUNIT_EXPECT_TRUE(test, rk_rga_run_ref_put(&hw->timeout_ref));
	KUNIT_EXPECT_EQ(test, refcount_read(&replacement->job->refs), 1);
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_runs(target->job));
	KUNIT_EXPECT_TRUE(test, rk_rga_job_release_runs(replacement->job));
	kunit_release_action(test, rk_rga_kunit_cancel_delayed_work,
			     &hw->timeout_work);
}

static struct kunit_case rk_rga_run_test_cases[] = {
	KUNIT_CASE(rk_rga_start_order_kunit),
	KUNIT_CASE(rk_rga_read_irq_kunit),
	KUNIT_CASE(rk_rga_hw_irq_kunit),
	KUNIT_CASE(rk_rga_report_error_kunit),
	KUNIT_CASE(rk_rga_run_result_kunit),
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
