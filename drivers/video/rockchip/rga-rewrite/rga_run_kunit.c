// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"
#include <kunit/test-bug.h>

static int rk_rga_kunit_pre_start_fails(struct rk_rga_hw *hw)
{
	return -ETIMEDOUT;
}

/* A reset that leaves an interrupt behind, already recorded for the run. */
static int rk_rga_kunit_pre_start_latches(struct rk_rga_hw *hw)
{
	hw->active->run.irq_seen = true;

	return 0;
}

static void rk_rga_kunit_start_has_time(struct rk_rga_hw *hw,
					const struct rk_rga_run *run)
{
	struct kunit *test = kunit_get_current_test();

	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->end_work));
	KUNIT_EXPECT_FALSE(test, run->irq_seen);
}

/*
 * The time of a run begins when its doorbell has rung, or an engine pays for a CPU
 * that was busy with something else.  A start whose reset fails must not reach the
 * doorbell at all, and is not watched.  An interrupt that was latched before the
 * doorbell must not end the run.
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
		struct rk_rga_run *run = rk_rga_kunit_run(test, hw);

		KUNIT_ASSERT_NOT_NULL(test, regs);
		hw->engine = engines[i].engine;
		hw->index = i + 1;
		hw->regs = (void __iomem *)regs;

		mutex_lock(&hw->run_lock);
		broken.pre_start = rk_rga_kunit_pre_start_fails;
		hw->engine = &broken;
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, run), -ETIMEDOUT);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4], 0U);
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->end_work));
		KUNIT_EXPECT_EQ(test, run->start_ns, 0ULL);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.started_job_count),
				0);
		KUNIT_EXPECT_FALSE(test, hw->recovery_failed);

		watched.pre_start = rk_rga_kunit_pre_start_latches;
		watched.start = rk_rga_kunit_start_has_time;
		hw->engine = &watched;
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, run), 0);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->end_work));
		KUNIT_EXPECT_TRUE(test, time_before(jiffies, run->deadline));

		hw->engine = engines[i].engine;
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, run), 0);
		KUNIT_EXPECT_EQ(test, regs[engines[i].doorbell / 4],
				engines[i].ring);
		KUNIT_EXPECT_EQ(test, regs[RK_RGA2_SYS_CTRL / 4],
				engines[i].sys_ctrl);
		KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->end_work));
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
	struct rk_rga_run *run = rk_rga_kunit_run(test, NULL);
	struct rk_rga_service *rga = hw->rga;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs = (void __iomem *)regs;

	/* A DONE that follows an error does not undo it. */
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, run), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, run->irq.error, -EFAULT);
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_FRM_DONE;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, run), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, run->irq.error, -EFAULT);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.irq_error_count), 1);

	/* Nor does it hide an error that follows it. */
	memset(run, 0, sizeof(*run));
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, run), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, run->irq.error, 0);
	regs[RK_RGA3_INT_RAW / 4] = RK_RGA3_INT_RGA_MI_RD_BUS_ERR;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, run), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, run->irq.error, -EFAULT);
	KUNIT_EXPECT_EQ(test, atomic_read(&rga->stats.irq_error_count), 2);

	/* The peer on the shared line. */
	regs[RK_RGA3_INT_RAW / 4] = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, run), IRQ_NONE);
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
	memset(run, 0, sizeof(*run));
	hw->engine = &rk_rga2_engine;
	regs[RK_RGA2_INT / 4] = RK_RGA2_INT_WRITE_CNT_FLAG;
	KUNIT_EXPECT_EQ(test, rk_rga_hw_irq(hw, run), IRQ_HANDLED);
	KUNIT_EXPECT_FALSE(test, run->irq_seen);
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
	struct rk_rga_service *rga = hw->rga;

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
	RK_RGA_KUNIT_END_IRQ_AFTER_FAULT,
	RK_RGA_KUNIT_END_DEADLINE,
	RK_RGA_KUNIT_END_HANG,
	RK_RGA_KUNIT_END_FAULT,
	RK_RGA_KUNIT_END_COUNT,
};

/*
 * Latch @intr in an engine that has a run, unless that hangs, and let @end be how
 * the driver notices.
 */
static void rk_rga_kunit_end_run(struct kunit *test,
				 const struct rk_rga_engine *engine, u32 offset,
				 u32 intr, enum rk_rga_kunit_end end, int result)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
	struct rk_rga_stats *stats;
	bool config_error;

	KUNIT_ASSERT_NOT_NULL(test, regs);
	stats = &hw->rga->stats;
	hw->engine = engine;
	hw->index = 1;
	hw->regs = (void __iomem *)regs;
	hw->regs_live_count = 1;
	/* Without this RGA3's reset would time out. */
	regs[RK_RGA3_RO_SRST / 4] = RK_RGA3_RO_SRST_RST_DONE;

	rk_rga_kunit_install(hw, job);
	job->run.start_ns = 1;
	job->run.deadline = jiffies;

	regs[offset / 4] = end == RK_RGA_KUNIT_END_HANG ? 0 : intr;
	switch (end) {
	case RK_RGA_KUNIT_END_IRQ_AFTER_FAULT:
		job->run.fault_seen = true;
		fallthrough;
	case RK_RGA_KUNIT_END_IRQ:
		KUNIT_EXPECT_EQ(test, rk_rga_irq_handler(0, hw), IRQ_HANDLED);
		flush_work(&hw->end_work.work);
		break;
	case RK_RGA_KUNIT_END_DEADLINE:
	case RK_RGA_KUNIT_END_HANG:
		rk_rga_hw_end_work(&hw->end_work.work);
		KUNIT_EXPECT_EQ(test, atomic_read(&stats->timeout_count), 1);
		break;
	default:
		rk_rga_hw_note_fault(hw);
		flush_work(&hw->end_work.work);
	}

	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ_MSG(test, job->result, result, "%s intr %#x end %d",
			    engine->name, intr, end);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);

	KUNIT_EXPECT_NE(test, atomic64_read(&stats->hw_total_ns), 0LL);
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->hw_total_core_ns[1]),
			atomic64_read(&stats->hw_total_ns));
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->hw_max_core_ns[1]),
			atomic64_read(&stats->hw_max_ns));
	/* Nobody asks the parser unless the engine is the one that complains. */
	config_error = engine == &rk_rga2_engine && result == -EACCES &&
		       (intr & RK_RGA2_INT_CONFIG_ERR);
	KUNIT_EXPECT_EQ(test, atomic_read(&stats->rga2_config_error_count),
			(int)config_error);
}

/*
 * A job ends with what the engine says, whether its interrupt got through or the
 * deadline made the driver look.  An engine that says nothing by then hangs.  After
 * an IOMMU fault nothing the engine says counts.
 */
static void rk_rga_run_result_kunit(struct kunit *test)
{
	static const struct {
		const struct rk_rga_engine *engine;
		u32 offset;
		u32 intr;
		int result;
	} cases[] = {
		{ &rk_rga3_engine, RK_RGA3_INT_RAW, RK_RGA3_INT_FRM_DONE, 0 },
		{ &rk_rga3_engine, RK_RGA3_INT_RAW,
		  RK_RGA3_INT_RGA_MI_RD_BUS_ERR, -EFAULT },
		{ &rk_rga3_engine, RK_RGA3_INT_RAW,
		  RK_RGA3_INT_FRM_DONE | RK_RGA3_INT_RGA_MMU_INTR, -EACCES },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG, 0 },
		{ &rk_rga2_engine, RK_RGA2_INT, RK_RGA2_INT_CONFIG_ERR, -EACCES },
		{ &rk_rga2_engine, RK_RGA2_INT,
		  RK_RGA2_INT_ALL_CMD_DONE_INT_FLAG | RK_RGA2_INT_CONFIG_ERR,
		  -EACCES },
	};

	for (u32 i = 0; i < ARRAY_SIZE(cases); i++) {
		const int results[RK_RGA_KUNIT_END_COUNT] = {
			[RK_RGA_KUNIT_END_IRQ] = cases[i].result,
			[RK_RGA_KUNIT_END_IRQ_AFTER_FAULT] = -EIO,
			[RK_RGA_KUNIT_END_DEADLINE] = cases[i].result,
			[RK_RGA_KUNIT_END_HANG] = -EBUSY,
			[RK_RGA_KUNIT_END_FAULT] = -EIO,
		};

		for (u32 end = 0; end < RK_RGA_KUNIT_END_COUNT; end++)
			rk_rga_kunit_end_run(test, cases[i].engine,
					     cases[i].offset, cases[i].intr,
					     end, results[end]);
	}
}

/* What a run has seen, and whose it is. */
#define RK_RGA_KUNIT_ACTIVE		BIT(0)
#define RK_RGA_KUNIT_IRQ_SEEN		BIT(1)
#define RK_RGA_KUNIT_FAULT_SEEN		BIT(2)
#define RK_RGA_KUNIT_DEADLINE_PASSED	BIT(3)
#define RK_RGA_KUNIT_OWN_SESSION	BIT(4)
#define RK_RGA_KUNIT_STATES		BIT(5)

/* Every reason to end a run, against everything the slot can look like. */
static void rk_rga_claim_kunit(struct kunit *test)
{
	/* The first row for the reason that has all of its bits set decides. */
	static const struct {
		enum rk_rga_claim why;
		u32 state;
		bool claims;
	} rows[] = {
		{ RK_RGA_CLAIM_DUE,
		  RK_RGA_KUNIT_ACTIVE | RK_RGA_KUNIT_IRQ_SEEN, true },
		{ RK_RGA_CLAIM_DUE,
		  RK_RGA_KUNIT_ACTIVE | RK_RGA_KUNIT_FAULT_SEEN, true },
		{ RK_RGA_CLAIM_DUE,
		  RK_RGA_KUNIT_ACTIVE | RK_RGA_KUNIT_DEADLINE_PASSED, true },
		{ RK_RGA_CLAIM_DUE, 0, false },
		{ RK_RGA_CLAIM_ABORT,
		  RK_RGA_KUNIT_ACTIVE | RK_RGA_KUNIT_OWN_SESSION, true },
		{ RK_RGA_CLAIM_ABORT, 0, false },
	};
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
	struct rk_rga_session *own, *other;

	own = kunit_kzalloc(test, sizeof(*own), GFP_KERNEL);
	other = kunit_kzalloc(test, sizeof(*other), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, own);
	KUNIT_ASSERT_NOT_NULL(test, other);

	for (enum rk_rga_claim why = 0; why <= RK_RGA_CLAIM_ABORT; why++) {
		for (u32 state = 0; state < RK_RGA_KUNIT_STATES; state++) {
			struct rk_rga_job *claimed;
			u32 i = 0;

			while (rows[i].why != why ||
			       (state & rows[i].state) != rows[i].state)
				i++;

			job->session = state & RK_RGA_KUNIT_OWN_SESSION ?
				       own : other;
			job->run.irq_seen = state & RK_RGA_KUNIT_IRQ_SEEN;
			job->run.fault_seen = state & RK_RGA_KUNIT_FAULT_SEEN;
			job->run.deadline =
				state & RK_RGA_KUNIT_DEADLINE_PASSED ?
				jiffies : jiffies + HZ * 60;
			hw->active = state & RK_RGA_KUNIT_ACTIVE ? job : NULL;

			mutex_lock(&hw->run_lock);
			claimed = rk_rga_run_claim(hw, why, own);
			mutex_unlock(&hw->run_lock);
			KUNIT_EXPECT_PTR_EQ_MSG(test, claimed,
						rows[i].claims ? job : NULL,
						"reason %d state %#x", why,
						state);
			/* It is out of the slot, or still there. */
			KUNIT_EXPECT_PTR_EQ_MSG(test, hw->active,
						!rows[i].claims &&
						(state & RK_RGA_KUNIT_ACTIVE) ?
						job : NULL,
						"reason %d state %#x", why,
						state);
		}
	}

	/* An unbind ends whatever runs. */
	hw->active = job;
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_run_claim(hw, RK_RGA_CLAIM_ABORT, NULL), job);
	mutex_unlock(&hw->run_lock);
	job->session = NULL;
}

#define RK_RGA_KUNIT_RACE_ROUNDS	10000

static void rk_rga_kunit_deadline_passes(void *data)
{
	struct rk_rga_hw *hw = data;

	mod_delayed_work(rk_rga_wq, &hw->end_work, 0);
}

/*
 * The deadline passes while the interrupt arrives.  The run ends once, and well,
 * because the engine is done.
 */
static void rk_rga_deadline_races_irq_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
	struct rk_rga_stats *stats = &hw->rga->stats;
	struct rk_rga_kunit_racer *deadline =
		rk_rga_kunit_racer(test, rk_rga_kunit_deadline_passes, hw);

	rk_rga_kunit_engine_of(hw)->irq.done = true;

	for (int round = 1; round <= RK_RGA_KUNIT_RACE_ROUNDS; round++) {
		job->done = false;
		rk_rga_kunit_install(hw, job);
		job->run.deadline = jiffies;
		rk_rga_kunit_go(deadline);

		/* Come at another moment each time, sometimes too late. */
		ndelay(round % 128 * 20);
		rk_rga_irq_handler(0, hw);
		rk_rga_kunit_join(deadline);
		flush_work(&hw->end_work.work);

		KUNIT_ASSERT_PTR_EQ(test, hw->active, NULL);
		KUNIT_ASSERT_TRUE(test, job->done);
		KUNIT_ASSERT_EQ(test, job->result, 0);
		KUNIT_ASSERT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_ASSERT_EQ(test, refcount_read(&hw->refs), 1);
		KUNIT_ASSERT_EQ(test, atomic_read(&stats->completed_job_count),
				round);
	}
	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine_of(hw)->resets, 0U);
	kunit_info(test, "the deadline was first %d times of %d\n",
		   atomic_read(&stats->timeout_count), RK_RGA_KUNIT_RACE_ROUNDS);
}

/* An engine that cannot be stopped keeps its job, and may be stopped later. */
static void rk_rga_reset_failure_retains_active_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
	struct rk_rga_job *queued = rk_rga_kunit_bare_job(test);
	struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(hw);

	engine->reset_result = -ETIMEDOUT;
	engine->irq.error = -EFAULT;
	rk_rga_kunit_install(hw, job);
	job->run.start_ns = 1;
	job->run.deadline = jiffies + HZ * 60;
	rk_rga_kunit_park(hw, queued);

	/* The work may be queued once more, but there is nothing new. */
	KUNIT_EXPECT_EQ(test, rk_rga_irq_handler(0, hw), IRQ_HANDLED);
	flush_work(&hw->end_work.work);
	rk_rga_hw_end_work(&hw->end_work.work);
	KUNIT_EXPECT_EQ(test, engine->resets, 1U);
	KUNIT_EXPECT_TRUE(test, hw->recovery_failed);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, job);
	KUNIT_EXPECT_PTR_EQ(test, rk_rga_job_hw(job), hw);
	KUNIT_EXPECT_FALSE(test, job->done);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	/* Its time is not over, but nothing else will start on this core. */
	KUNIT_EXPECT_EQ(test, job->run.start_ns, 1ULL);
	KUNIT_EXPECT_TRUE(test, queued->done);
	KUNIT_EXPECT_EQ(test, queued->result, -EIO);

	/* A fault tries again. */
	engine->reset_result = 0;
	rk_rga_hw_note_fault(hw);
	flush_work(&hw->end_work.work);
	KUNIT_EXPECT_EQ(test, engine->resets, 2U);
	KUNIT_EXPECT_TRUE(test, hw->recovery_failed);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
	KUNIT_EXPECT_TRUE(test, job->done);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
}

static void rk_rga_abort_reset_failure_retains_dma_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
	struct rk_rga_job *queued = rk_rga_kunit_bare_job(test);
	struct rk_rga_run *run = &job->run;

	rk_rga_kunit_engine_of(hw)->reset_result = -ETIMEDOUT;
	rk_rga_kunit_install(hw, job);
	run->powered = true;
	run->mem.count = 1;
	run->mem.maps[0].on_device = true;

	KUNIT_EXPECT_EQ(test, rk_rga_sched_abort(hw, job->session, -ECANCELED),
			-ETIMEDOUT);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, job);

	/* A queued job touches no engine, so it does not have to wait. */
	hw->removing = true;
	rk_rga_kunit_park(hw, queued);
	KUNIT_EXPECT_EQ(test, rk_rga_sched_abort(hw, NULL, -ENODEV), -ETIMEDOUT);
	KUNIT_EXPECT_TRUE(test, queued->done);
	KUNIT_EXPECT_EQ(test, queued->result, -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, job);
	KUNIT_EXPECT_EQ(test, run->mem.count, 1U);
	KUNIT_EXPECT_TRUE(test, run->mem.maps[0].on_device);
	KUNIT_EXPECT_TRUE(test, run->powered);
	KUNIT_EXPECT_EQ(test, hw->regs_live_count, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_FALSE(test, job->done);

	/* The mapping was never made, so it only has to be forgotten. */
	run->mem.count = 0;
	run->mem.maps[0].on_device = false;
	run->powered = false;
	rk_rga_kunit_uninstall(hw);
}

/* What was meant for the last task must not end the next one. */
static void rk_rga_late_events_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
	struct rk_rga_job *job = rk_rga_kunit_bare_job(test);

	rk_rga_kunit_add_line(test, hw);

	/* A fault without a job is nobody's. */
	rk_rga_hw_note_fault(hw);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->end_work));

	rk_rga_kunit_install(hw, job);
	job->run.deadline = jiffies + HZ * 60;
	schedule_delayed_work(&hw->end_work, HZ * 60);
	rk_rga_hw_end_work(&hw->end_work.work);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, job);
	KUNIT_EXPECT_FALSE(test, rk_rga_kunit_line_masked(hw));
	/* It must not take the deadline from the next one either. */
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&hw->end_work));

	/* Nor may an interrupt that was latched before the task was started. */
	job->run.irq_seen = true;
	job->run.irq.error = -EFAULT;
	rk_rga_run_forget_irq(hw, &job->run);
	KUNIT_EXPECT_EQ(test, job->run.irq.error, 0);
	rk_rga_hw_end_work(&hw->end_work.work);
	KUNIT_EXPECT_PTR_EQ(test, hw->active, job);

	KUNIT_EXPECT_EQ(test, rk_rga_kunit_engine_of(hw)->resets, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.timeout_count), 0);
	rk_rga_kunit_uninstall(hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

static void rk_rga_kunit_start_and_finish(struct rk_rga_hw *hw,
					  const struct rk_rga_run *run)
{
	rk_rga_kunit_engine_of(hw)->starts++;
	rk_rga_irq_handler(0, hw);
}

/*
 * The IOMMU can complain before a job has been started, and a short task can be
 * done before its deadline is armed.  Either has sent the work off already, and
 * arming the deadline must not put that off by a second.
 */
static void rk_rga_over_before_deadline_kunit(struct kunit *test)
{
	for (u32 fault = 0; fault < 2; fault++) {
		struct rk_rga_hw *hw = rk_rga_kunit_fake_hw(test);
		struct rk_rga_job *job = rk_rga_kunit_bare_job(test);
		struct rk_rga_kunit_engine *engine = rk_rga_kunit_engine_of(hw);

		rk_rga_kunit_install(hw, job);
		mutex_lock(&hw->run_lock);
		if (fault) {
			rk_rga_hw_note_fault(hw);
		} else {
			engine->irq.done = true;
			engine->ops.start = rk_rga_kunit_start_and_finish;
		}
		KUNIT_EXPECT_EQ(test, rk_rga_run_go(hw, &job->run), 0);
		KUNIT_EXPECT_EQ(test, engine->starts, 1U);
		/* Nobody ends a run while it is being started. */
		KUNIT_EXPECT_PTR_EQ(test, hw->active, job);
		mutex_unlock(&hw->run_lock);

		/* This does not wait for a timer that has yet to expire. */
		flush_work(&hw->end_work.work);
		KUNIT_EXPECT_PTR_EQ(test, hw->active, NULL);
		KUNIT_EXPECT_TRUE(test, job->done);
		KUNIT_EXPECT_EQ(test, job->result, fault ? -EIO : 0);
		KUNIT_EXPECT_EQ(test, engine->resets, fault);
		KUNIT_EXPECT_EQ(test, atomic_read(&hw->rga->stats.timeout_count),
				0);
		if (hw->active)
			rk_rga_kunit_uninstall(hw);
	}
}

static struct kunit_case rk_rga_run_test_cases[] = {
	KUNIT_CASE(rk_rga_start_order_kunit),
	KUNIT_CASE(rk_rga_read_irq_kunit),
	KUNIT_CASE(rk_rga_hw_irq_kunit),
	KUNIT_CASE(rk_rga_report_error_kunit),
	KUNIT_CASE(rk_rga_run_result_kunit),
	KUNIT_CASE(rk_rga_claim_kunit),
	KUNIT_CASE_SLOW(rk_rga_deadline_races_irq_kunit),
	KUNIT_CASE(rk_rga_reset_failure_retains_active_kunit),
	KUNIT_CASE(rk_rga_abort_reset_failure_retains_dma_kunit),
	KUNIT_CASE(rk_rga_late_events_kunit),
	KUNIT_CASE(rk_rga_over_before_deadline_kunit),
	{ }
};

static struct kunit_suite rk_rga_run_test_suite = {
	.name = "rk_rga_rewrite_run",
	.test_cases = rk_rga_run_test_cases,
};

kunit_test_suite(rk_rga_run_test_suite);
