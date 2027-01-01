// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_run.c. */

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_av1_regs.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_irq.h"
#include "mpp_power.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_slot.h"

/* A core whose stop does what the case wants, and how often it was asked. */
static int rk_mpp_kunit_stop_ret;
static u32 rk_mpp_kunit_stops;
static u32 rk_mpp_kunit_releases;

static int rk_mpp_kunit_stop(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	rk_mpp_kunit_stops++;

	return rk_mpp_kunit_stop_ret;
}

static void rk_mpp_kunit_release(struct rk_mpp_job *job)
{
	rk_mpp_kunit_releases++;
}

static const struct rk_mpp_backend_ops rk_mpp_kunit_stop_ops = {
	.stop = rk_mpp_kunit_stop,
	.release = rk_mpp_kunit_release,
};

static struct rk_mpp_hw *
rk_mpp_kunit_alloc_core(struct kunit *test, struct rk_mpp_service *srv,
			const char *name)
{
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);

	rk_mpp_slot_init(hw, hw->slot);		/* with the driver's watchdog */
	hw->srv = srv;
	hw->match = &rk_mpp_rkvenc2_core;
	hw->ops = &rk_mpp_kunit_stop_ops;
	hw->admit.online = true;
	rk_mpp_kunit_add_power(test, hw, name);
	rk_mpp_kunit_stop_ret = 0;
	rk_mpp_kunit_releases = 0;

	return hw;
}

/* A new job that runs on @hw, with power.  The caller holds one reference. */
static struct rk_mpp_job *
rk_mpp_kunit_start_on(struct kunit *test, struct rk_mpp_hw *hw)
{
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, hw->srv);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);

	rk_mpp_hw_get(hw);
	guard(mutex)(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_install_job(hw, job), 0);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hw), 0);
	rk_mpp_hw_arm_watchdog(hw);

	return job;
}

struct rk_mpp_kunit_claim {
	enum rk_mpp_end_reason reason;
	bool fault_pending;
	bool other_job;
	bool overdue;
	int ret;
};

/* Who may end a job, and who comes too late. */
static const struct rk_mpp_kunit_claim rk_mpp_kunit_claims[] = {
	{ .reason = RK_MPP_END_IRQ },
	{ .reason = RK_MPP_END_IRQ, .other_job = true, .ret = -ENOENT },
	{ .reason = RK_MPP_END_IRQ, .fault_pending = true, .ret = -ENOENT },
	{ .reason = RK_MPP_END_TIMEOUT, .ret = -ENOENT },
	{ .reason = RK_MPP_END_TIMEOUT, .overdue = true },
	{ .reason = RK_MPP_END_TIMEOUT, .overdue = true, .fault_pending = true,
	  .ret = -ENOENT },
	{ .reason = RK_MPP_END_IOMMU_FAULT, .ret = -EALREADY },
	{ .reason = RK_MPP_END_IOMMU_FAULT, .fault_pending = true },
	{ .reason = RK_MPP_END_START_FAILURE, .fault_pending = true },
	{ .reason = RK_MPP_END_SESSION_RESET, .fault_pending = true },
	{ .reason = RK_MPP_END_SESSION_RESET, .other_job = true, .ret = -ENOENT },
	{ .reason = RK_MPP_END_SESSION_CLOSE, .fault_pending = true },
	{ .reason = RK_MPP_END_SESSION_CLOSE, .other_job = true, .ret = -ENOENT },
	{ .reason = RK_MPP_END_REMOVE, .fault_pending = true },
	{ .reason = RK_MPP_END_SHUTDOWN, .fault_pending = true },
	{ .reason = RK_MPP_END_CCU_DEPENDENT_ABORT, .fault_pending = true },
};

static void rk_mpp_slot_claim_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_hw *ccu = rk_mpp_kunit_alloc_hw(test, true);
	struct rk_mpp_job *other = rk_mpp_kunit_alloc_job(test, session, hw);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);
	struct rk_mpp_slot *slot = hw->slot;
	struct rk_mpp_hw_activity activity;
	struct rk_mpp_job *claimed;
	u64 generation;
	u32 i;

	hw->srv = srv;
	hw->admit.online = true;
	job->rkvdec2.ccu = ccu;
	/* Even here no run gets the number that stands for none. */
	slot->generation = U64_MAX;
	generation = rk_mpp_kunit_run_job(test, hw, job);
	KUNIT_EXPECT_EQ(test, generation, 1ULL);

	mutex_lock(&hw->run_lock);
	for (i = 0; i < ARRAY_SIZE(rk_mpp_kunit_claims); i++) {
		const struct rk_mpp_kunit_claim *claim = &rk_mpp_kunit_claims[i];
		struct rk_mpp_end end = {
			.reason = claim->reason,
			.job = claim->other_job ? other : NULL,
		};

		kunit_info(test, "claim %u for reason %d\n", i, claim->reason);
		slot->deadline = claim->overdue ? jiffies : jiffies + HZ;
		slot->fault_pending = claim->fault_pending;
		slot->fault_generation = claim->fault_pending ? generation : 0;
		hw->io.irq_status = 0x1234;
		claimed = rk_mpp_slot_claim(hw, &end);
		if (claim->ret) {
			KUNIT_EXPECT_EQ(test, PTR_ERR(claimed), claim->ret);
			KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
			KUNIT_EXPECT_EQ(test, slot->fault_pending,
					claim->fault_pending);
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
			continue;
		}
		KUNIT_ASSERT_PTR_EQ(test, claimed, job);
		KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0U);

		/* The job stays, but whatever comes now misses it. */
		KUNIT_EXPECT_PTR_EQ(test, slot->job, job);
		KUNIT_EXPECT_FALSE(test, rk_mpp_hw_runs_job(hw, job));
		KUNIT_EXPECT_FALSE(test, rk_mpp_hw_runs_generation(hw, generation));
		rk_mpp_hw_get_activity(hw, &activity);
		KUNIT_EXPECT_EQ(test, activity.client_type,
				(u32)RK_MPP_DEVICE_BUTT);
		end.reason = RK_MPP_END_REMOVE;
		KUNIT_EXPECT_EQ(test, PTR_ERR(rk_mpp_slot_claim(hw, &end)),
				-ENOENT);
		slot->fault_pending = false;
		KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
		/* Who locks its chain now has to wait for the outcome. */
		KUNIT_EXPECT_PTR_EQ(test, rk_mpp_hw_get_active_ccu(hw), ccu);
		rk_mpp_hw_put(ccu);
		/* Nor does the core look idle, or take another job. */
		KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_install_job(hw, other),
				-EBUSY);

		/* The core did not stop, so everything is as before. */
		end.reason = claim->reason;
		rk_mpp_slot_unclaim(hw, &end);
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_generation(hw, generation));
		KUNIT_EXPECT_EQ(test, slot->fault_pending,
				claim->reason == RK_MPP_END_IOMMU_FAULT);
	}
	slot->fault_pending = false;
	rk_mpp_kunit_drop_job_locked(hw);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&other->refs), 1);
}

/* A core that says with one interrupt bit that the job is done. */
#define RK_MPP_KUNIT_IRQ_DONE	BIT(0)

static u32 rk_mpp_kunit_progresses;
static u32 rk_mpp_kunit_collected;

static bool rk_mpp_kunit_progress(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				  u32 *status)
{
	rk_mpp_kunit_progresses++;
	*status |= BIT(16);

	return *status & RK_MPP_KUNIT_IRQ_DONE;
}

static int rk_mpp_kunit_collect(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				u32 status, bool *stop)
{
	/* Nothing else can end the job now. */
	KUNIT_EXPECT_FALSE(kunit_get_current_test(), rk_mpp_hw_runs_job(hw, job));
	rk_mpp_kunit_collected = status;
	*stop = status & BIT(1);

	return *stop ? -EIO : 0;
}

/* What an interrupt does to the job, and what it leaves alone. */
static void rk_mpp_hw_handle_irq_kunit(struct kunit *test)
{
	static const struct {
		const char *name;
		u32 status;
		bool idle;
		bool fault;
		u32 progresses;
		u32 collected;
		u32 spurious;
	} irqs[] = {
		{ "nothing runs", .status = 0x1, .idle = true, .spurious = 1 },
		{ "no status", .spurious = 1 },
		{ "not done", .status = 0x4, .progresses = 1 },
		{ "a fault says more", .status = 0x1, .fault = true },
		{ "done", .status = 0x1, .progresses = 1, .collected = 0x10001 },
		{ "done, needs a reset", .status = 0x3, .progresses = 1,
		  .collected = 0x10003 },
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-irq");
	const struct rk_mpp_end remove = {
		.reason = RK_MPP_END_REMOVE, .result = -ENODEV,
	};
	struct delayed_work *timer = &hw->slot->timeout_work;
	struct rk_mpp_backend_ops ops = *hw->ops;
	struct rk_mpp_job *job = NULL;
	u32 i;

	ops.progress = rk_mpp_kunit_progress;
	ops.collect = rk_mpp_kunit_collect;
	hw->ops = &ops;
	for (i = 0; i < ARRAY_SIZE(irqs); i++) {
		kunit_info(test, "%s\n", irqs[i].name);
		atomic_set(&srv->counters.spurious_irq_count, 0);
		rk_mpp_kunit_progresses = 0;
		rk_mpp_kunit_collected = 0;
		rk_mpp_kunit_stops = 0;
		if (!irqs[i].idle)
			job = rk_mpp_kunit_start_on(test, hw);
		if (irqs[i].fault)
			KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
		hw->io.irq_status = irqs[i].status;

		rk_mpp_hw_handle_irq(hw);

		KUNIT_EXPECT_EQ(test, hw->io.irq_status,
				irqs[i].fault ? irqs[i].status : 0U);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_progresses, irqs[i].progresses);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_collected, irqs[i].collected);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&srv->counters.spurious_irq_count),
				(int)irqs[i].spurious);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_stops,
				irqs[i].collected & BIT(1) ? 1U : 0U);
		if (irqs[i].idle)
			continue;
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_runs_job(hw, job),
				!irqs[i].collected);
		KUNIT_EXPECT_EQ(test, delayed_work_pending(timer),
				!irqs[i].collected);
		if (!irqs[i].collected)
			KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &remove), 0);
		else
			KUNIT_EXPECT_EQ(test, job->result,
					irqs[i].collected & BIT(1) ? -EIO : 0);
		KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
		hw->slot->fault_pending = false;
	}

	/* A core that is out of use has nothing to say. */
	hw->admit.failed = true;
	hw->io.irq_status = 0x1;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq_thread(0, hw), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1U);
}

static void rk_mpp_iommu_fault_generation_kunit(struct kunit *test)
{
	const struct rk_mpp_end irq = { .reason = RK_MPP_END_IRQ };
	struct rk_mpp_end fault = {
		.reason = RK_MPP_END_IOMMU_FAULT,
		.result = -EIO,
	};
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *target = rk_mpp_kunit_alloc_job(test, NULL, hw);
	struct rk_mpp_job *next = rk_mpp_kunit_alloc_job(test, NULL, hw);
	struct rk_mpp_slot *slot = hw->slot;
	u64 generation;

	hw->srv = rk_mpp_kunit_alloc_service(test);

	/* Nothing was running, and this provider has nothing to repair then. */
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));

	/* A fault takes the job away from the interrupt that comes with it. */
	generation = rk_mpp_kunit_run_job(test, hw, target);
	hw->io.irq_status = 0x1234;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_EQ(test, slot->fault_generation, generation);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
	rk_mpp_hw_handle_irq(hw);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, target));
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_slot_claim(hw, &fault), target);
	KUNIT_EXPECT_FALSE(test, slot->fault_pending);

	/* As long as the core does not stop, there is still a fault to handle. */
	rk_mpp_slot_unclaim(hw, &fault);
	KUNIT_EXPECT_TRUE(test, slot->fault_pending);
	KUNIT_EXPECT_EQ(test, slot->fault_generation, generation);
	KUNIT_EXPECT_EQ(test, PTR_ERR(rk_mpp_slot_claim(hw, &irq)), -ENOENT);

	/* Somebody else ended the job.  The fault still keeps the core. */
	rk_mpp_kunit_drop_job_locked(hw);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_EQ(test, PTR_ERR(rk_mpp_slot_claim(hw, &fault)), -ENOENT);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_EQ(test, PTR_ERR(rk_mpp_slot_claim(hw, &fault)), -EALREADY);

	/* VSI masks the source of the fault, so an idle core needs care too. */
	hw->iommu.provider = RK_MPP_IOMMU_VSI;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_EQ(test, slot->fault_generation, 0ULL);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_EQ(test,
			atomic_read(&hw->srv->counters.iommu_idle_fault_count), 1);
	KUNIT_EXPECT_EQ(test, PTR_ERR(rk_mpp_slot_claim(hw, &fault)), -ENOENT);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));

	/* A worker that comes late does not harm the next job. */
	generation = rk_mpp_kunit_run_job(test, hw, next);
	rk_mpp_hw_arm_watchdog(hw);
	mutex_unlock(&hw->run_lock);
	slot->fault_work.func(&slot->fault_work);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_generation(hw, generation));
	KUNIT_EXPECT_FALSE(test, slot->fault_pending);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(&slot->timeout_work));
	rk_mpp_kunit_drop_job(test, hw, next);
	KUNIT_EXPECT_EQ(test, refcount_read(&target->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&next->refs), 1);
}

/* A resend keeps the job where it is, but nothing from the last run may hit it. */
static void rk_mpp_hw_renew_job_kunit(struct kunit *test)
{
	struct rk_mpp_end timeout = { .reason = RK_MPP_END_TIMEOUT };
	struct rk_mpp_end fault = { .reason = RK_MPP_END_IOMMU_FAULT };
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, NULL);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);
	struct rk_mpp_slot *slot = hw->slot;
	int result = 0;
	u64 generation;

	generation = rk_mpp_kunit_run_job(test, hw, job);
	mutex_lock(&hw->run_lock);
	rk_mpp_hw_arm_watchdog(hw);
	slot->deadline = jiffies;
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	hw->io.irq_status = 0x1234;
	scoped_guard(mutex, &session->lock)
		KUNIT_ASSERT_TRUE(test,
				  rk_mpp_job_note_end_locked(job,
							     RK_MPP_END_SESSION_RESET,
							     -ECANCELED));

	rk_mpp_hw_renew_job(hw);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(job), hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_runs_generation(hw, generation));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_generation(hw, generation + 1));

	/* Its interrupt, its fault and its watchdog are too late now. */
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0U);
	KUNIT_EXPECT_EQ(test, PTR_ERR(rk_mpp_slot_claim(hw, &fault)), -EALREADY);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&slot->timeout_work));

	/* The next run has all of its time, and its own faults. */
	rk_mpp_hw_arm_watchdog(hw);
	KUNIT_EXPECT_TRUE(test, time_after(slot->deadline, jiffies));
	KUNIT_EXPECT_EQ(test, PTR_ERR(rk_mpp_slot_claim(hw, &timeout)), -ENOENT);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	KUNIT_EXPECT_EQ(test, slot->fault_generation, generation + 1);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_slot_claim(hw, &fault), job);
	rk_mpp_kunit_drop_job_locked(hw);
	mutex_unlock(&hw->run_lock);

	/* A cancellation from before the resend still counts. */
	KUNIT_ASSERT_TRUE(test, rk_mpp_job_fix_result(job, RK_MPP_END_IRQ,
						      &result));
	KUNIT_EXPECT_EQ(test, result, -ECANCELED);
}

/* The watchdog of a job that is gone leaves the next one alone. */
static void rk_mpp_old_timer_new_job_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-timer");
	struct delayed_work *timer = &hw->slot->timeout_work;
	struct rk_mpp_job *job;

	timer->work.func(&timer->work);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));

	job = rk_mpp_kunit_start_on(test, hw);
	timer->work.func(&timer->work);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(timer));

	/* Its own watchdog still works. */
	scoped_guard(raw_spinlock_irq, &hw->slot->lock)
		hw->slot->deadline = jiffies;
	mod_delayed_work(system_percpu_wq, timer, 0);
	flush_delayed_work(timer);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_EQ(test, job->result, -ETIMEDOUT);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.timeout_count), 1);
}

struct rk_mpp_kunit_stall {
	struct work_struct work;
	struct rk_mpp_hw *hw;
	unsigned long over;
	bool begun;
};

/* Keep whoever starts a job on @stall->hw from getting to START. */
static void rk_mpp_kunit_stall_start(struct work_struct *work)
{
	struct rk_mpp_kunit_stall *stall =
		container_of(work, struct rk_mpp_kunit_stall, work);

	guard(raw_spinlock_irqsave)(&stall->hw->io.lock);
	WRITE_ONCE(stall->begun, true);
	mdelay(30);
	stall->over = jiffies;
}

/* The time that a start takes is not taken from the job. */
static void rk_mpp_slow_start_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-slow");
	const struct rk_mpp_end remove = {
		.reason = RK_MPP_END_REMOVE, .result = -ENODEV,
	};
	struct delayed_work *timer = &hw->slot->timeout_work;
	struct rk_mpp_kunit_stall stall = { .hw = hw };
	u32 *regs = kunit_kzalloc(test, SZ_4K, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);
	if (num_online_cpus() < 2)
		kunit_skip(test, "needs two CPUs");
	hw->regs[0] = (void __iomem *)regs;
	rk_mpp_kunit_start_on(test, hw);
	rk_mpp_hw_disarm_watchdog(hw);

	/* On another CPU, and without sleeping here, to run right into it. */
	INIT_WORK_ONSTACK(&stall.work, rk_mpp_kunit_stall_start);
	migrate_disable();
	queue_work_on(cpumask_any_but(cpu_online_mask, smp_processor_id()),
		      system_highpri_wq, &stall.work);
	while (!READ_ONCE(stall.begun))
		cpu_relax();
	scoped_guard(mutex, &hw->run_lock)
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_start(hw, 1, 0), 0);
	migrate_enable();
	flush_work(&stall.work);
	destroy_work_on_stack(&stall.work);

	KUNIT_EXPECT_EQ(test, regs[0], 1U);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(timer));
	KUNIT_EXPECT_TRUE(test, time_after_eq(hw->slot->deadline, stall.over +
					      msecs_to_jiffies(RK_MPP_WORK_TIMEOUT_MS)));
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &remove), 0);
}

/* A core whose start fails, and how far it gets before that. */
struct rk_mpp_kunit_bad_start {
	const char *name;
	bool install;
	bool power;
	bool arm;
	bool maybe_started;
	bool cancel;
	int stop_ret;
};

static const struct rk_mpp_kunit_bad_start rk_mpp_kunit_bad_starts[] = {
	{ .name = "at once" },
	{ .name = "installed", .install = true },
	{ .name = "powered", .power = true },
	{ .name = "installed and powered", .install = true, .power = true },
	{ .name = "canceled", .install = true, .power = true, .cancel = true },
	{ .name = "armed", .install = true, .power = true, .arm = true },
	{ .name = "maybe started", .install = true, .power = true, .arm = true,
	  .maybe_started = true },
	{ .name = "maybe started, does not stop", .install = true, .power = true,
	  .arm = true, .maybe_started = true, .stop_ret = -EIO },
};

static const struct rk_mpp_kunit_bad_start *rk_mpp_kunit_bad_start;

static int rk_mpp_kunit_start(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
			      struct rk_mpp_hw *group)
{
	const struct rk_mpp_kunit_bad_start *bad = rk_mpp_kunit_bad_start;
	int ret;

	ret = bad->install ? rk_mpp_hw_install_job(hw, job) : 0;
	job->canceled = bad->cancel;
	if (!ret && bad->power)
		ret = rk_mpp_job_power_on(hw, job);
	if (ret)
		return ret;
	if (bad->arm)
		rk_mpp_hw_arm_watchdog(hw);
	job->maybe_started = bad->maybe_started;

	return -EPROTO;
}

static const struct rk_mpp_backend_ops rk_mpp_kunit_start_ops = {
	.start = rk_mpp_kunit_start,
	.stop = rk_mpp_kunit_stop,
	.release = rk_mpp_kunit_release,
};

/* Wherever a start fails, everything is given back once, but nothing of others. */
static void rk_mpp_hw_start_undo_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-undo");
	const struct rk_mpp_end remove = {
		.reason = RK_MPP_END_REMOVE, .result = -ENODEV,
	};
	struct delayed_work *timer = &hw->slot->timeout_work;
	struct rk_mpp_job *running;
	struct rk_mpp_job *job;
	u32 i;

	hw->ops = &rk_mpp_kunit_start_ops;
	/* The hold of a job that runs on a sibling. */
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hw), 0);
	for (i = 0; i < ARRAY_SIZE(rk_mpp_kunit_bad_starts); i++) {
		rk_mpp_kunit_bad_start = &rk_mpp_kunit_bad_starts[i];
		kunit_info(test, "%s\n", rk_mpp_kunit_bad_start->name);
		rk_mpp_kunit_stop_ret = rk_mpp_kunit_bad_start->stop_ret;
		job = rk_mpp_kunit_queue_job(test, session, hw);
		schedule_work(&srv->sched_work);
		flush_work(&srv->sched_work);
		if (rk_mpp_kunit_stop_ret) {
			/* As if it had started, on a core that is out of use. */
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
			KUNIT_EXPECT_EQ(test, hw->io.count, 2U);
			KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
			KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, i);
			KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
			rk_mpp_kunit_stop_ret = 0;
			KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &remove), 0);
			KUNIT_EXPECT_EQ(test, job->result, -ENODEV);
			hw->admit.failed = false;
		} else {
			KUNIT_EXPECT_EQ(test, job->result,
					job->canceled ? -ECANCELED : -EPROTO);
		}
		KUNIT_EXPECT_EQ(test, job->state,
				(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
		KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, i + 1);
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
		KUNIT_EXPECT_FALSE(test, delayed_work_pending(timer));
		KUNIT_EXPECT_EQ(test, hw->io.count, 1U);
		KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
	}
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.started_job_count), 0);

	/* A job that is canceled does not get as far as the backend. */
	rk_mpp_kunit_bad_start = &rk_mpp_kunit_bad_starts[0];
	job = rk_mpp_kunit_alloc_job(test, job->session, hw);
	job->canceled = true;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, job), -ECANCELED);

	/* The slot belongs to somebody else. */
	rk_mpp_kunit_bad_start = &rk_mpp_kunit_bad_starts[5];
	job->canceled = false;
	running = rk_mpp_kunit_start_on(test, hw);
	hw->io.irq_status = 0x1234;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, job), -EBUSY);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, running));
	KUNIT_EXPECT_EQ(test, refcount_read(&running->refs), 2);
	KUNIT_EXPECT_TRUE(test, delayed_work_pending(timer));
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
	KUNIT_EXPECT_EQ(test, hw->io.count, 2U);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &remove), 0);
	rk_mpp_hw_power_off(hw);
	KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
}

static const struct rk_mpp_end rk_mpp_kunit_ends[] = {
	{ .reason = RK_MPP_END_TIMEOUT, .result = -ETIMEDOUT },
	{ .reason = RK_MPP_END_IOMMU_FAULT, .result = -EIO },
	{ .reason = RK_MPP_END_SESSION_RESET, .result = -ECANCELED },
	{ .reason = RK_MPP_END_SESSION_CLOSE, .result = -ECANCELED },
	{ .reason = RK_MPP_END_REMOVE, .result = -ENODEV },
	{ .reason = RK_MPP_END_SHUTDOWN, .result = -ESHUTDOWN },
	{ .reason = RK_MPP_END_CCU_DEPENDENT_ABORT, .result = -EIO },
};

/* A core that does not stop keeps its job, and may be asked again. */
static void rk_mpp_kunit_check_failed_stop(struct kunit *test,
					   struct rk_mpp_hw *hw,
					   struct rk_mpp_job *job,
					   const struct rk_mpp_end *end)
{
	u32 releases = rk_mpp_kunit_releases;

	rk_mpp_kunit_stop_ret = -EIO;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, end), -EIO);
	rk_mpp_kunit_stop_ret = 0;
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_EXPECT_NE(test, job->state, (enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, releases);
	KUNIT_EXPECT_EQ(test, hw->io.count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(job), hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 2);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
}

/* Every way to end a job from outside, on a core that stops and one that does not. */
static void rk_mpp_hw_end_job_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-end");
	atomic_t *completed = &srv->counters.completed_job_count;
	struct rk_mpp_job *job;
	u32 i;

	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &rk_mpp_kunit_ends[4]),
			-ENOENT);
	for (i = 0; i < 2 * ARRAY_SIZE(rk_mpp_kunit_ends); i++) {
		const struct rk_mpp_end *end = &rk_mpp_kunit_ends[i / 2];

		kunit_info(test, "reason %d, stop %s first\n", end->reason,
			   i % 2 ? "fails" : "works");
		job = rk_mpp_kunit_start_on(test, hw);
		scoped_guard(raw_spinlock_irq, &hw->slot->lock)
			hw->slot->deadline = jiffies;
		if (end->reason == RK_MPP_END_IOMMU_FAULT)
			KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
		if (i % 2)
			rk_mpp_kunit_check_failed_stop(test, hw, job, end);

		KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, end), 0);
		KUNIT_EXPECT_EQ(test, job->state,
				(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
		KUNIT_EXPECT_EQ(test, job->result, end->result);
		KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_EXPECT_EQ(test, atomic_read(completed), i + 1);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, i + 1);
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
		KUNIT_EXPECT_FALSE(test,
				   delayed_work_pending(&hw->slot->timeout_work));
		KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
		KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
		hw->admit.failed = false;
	}
}

/**
 * struct rk_mpp_kunit_kind - a kind of core, for the table of all endings
 * @name: for the log
 * @core: what it is
 * @ccu: its coordinator, if it has one.  Then there is a second core, too.
 * @status: offset of its interrupt status
 * @done: the status of a frame that is done
 * @error: the status of one that failed, after which the core needs a reset
 * @error_result: what the job gets for that
 *
 * The cores of a hard CCU have a table of their own.
 */
struct rk_mpp_kunit_kind {
	const char *name;
	const struct rk_mpp_hw_match *core;
	const struct rk_mpp_hw_match *ccu;
	u32 status;
	u32 done;
	u32 error;
	int error_result;
};

static const struct rk_mpp_kunit_kind rk_mpp_kunit_kinds[] = {
	{ .name = "decoder", .core = &rk_mpp_rkvdec2_core,
	  .status = RK_MPP_RKVDEC_INT_STA_BASE, .done = RK_MPP_RKVDEC_IRQ_RAW,
	  .error = RK_MPP_RKVDEC_IRQ_RAW | BIT(4) },
	{ .name = "decoder under a soft CCU", .core = &rk_mpp_rkvdec2_core,
	  .ccu = &rk_mpp_rkvdec2_ccu, .status = RK_MPP_RKVDEC_INT_STA_BASE,
	  .done = RK_MPP_RKVDEC_IRQ_RAW,
	  .error = RK_MPP_RKVDEC_IRQ_RAW | BIT(4) },
	{ .name = "encoder of a pair", .core = &rk_mpp_rkvenc2_core,
	  .ccu = &rk_mpp_rkvenc2_ccu, .status = RK_MPP_RKVENC_INT_STA_BASE,
	  .done = RK_MPP_RKVENC_INT_DONE, .error = RK_MPP_RKVENC_INT_WATCHDOG },
	{ .name = "AV1", .core = &rk_mpp_av1_core, .status = RK_MPP_AV1_IRQ_BASE,
	  .done = BIT(12), .error = BIT(13), .error_result = -EIO },
};

KUNIT_ARRAY_PARAM_DESC(rk_mpp_kunit_kind, rk_mpp_kunit_kinds, name);

KUNIT_DEFINE_ACTION_WRAPPER(rk_mpp_kunit_unregister_clk,
			    clk_unregister_fixed_rate, struct clk *);

/* The core clock that the encoder times its watchdog with. */
static void rk_mpp_kunit_add_clk(struct kunit *test, struct rk_mpp_hw *hw,
				 struct clk_bulk_data *clk)
{
	clk->id = "clk_core";
	clk->clk = clk_register_fixed_rate(NULL, dev_name(hw->dev), NULL, 0,
					   600000000);
	KUNIT_ASSERT_NOT_ERR_OR_NULL(test, clk->clk);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test,
						  rk_mpp_kunit_unregister_clk,
						  clk->clk), 0);
	hw->power.clks = clk;
	hw->power.num_clks = 1;
}

/* A device whose registers are memory, with the driver's own backend. */
static struct rk_mpp_hw *
rk_mpp_kunit_alloc_real(struct kunit *test, struct rk_mpp_service *srv,
			const struct rk_mpp_hw_match *match, const char *name)
{
	struct rk_mpp_hw *hw;
	void *regs;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, match->type == RK_MPP_DEVICE_BUTT);
	hw->srv = srv;
	hw->admit.online = true;
	rk_mpp_kunit_set_match(hw, match);
	rk_mpp_kunit_add_power(test, hw, name);
	for (i = 0; i < 3; i++) {
		regs = kunit_kzalloc(test, SZ_32K, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, regs);
		hw->regs[i] = (void __iomem *)regs;
		hw->reg_size[i] = SZ_32K;
	}
	rk_mpp_kunit_add_hw(srv, hw);

	return hw;
}

/* A job for @hw that sets no register, so there is nothing to refuse. */
static struct rk_mpp_job *
rk_mpp_kunit_real_job(struct kunit *test, struct rk_mpp_session *session,
		      struct rk_mpp_hw *hw, const struct rk_mpp_reg_region *region)
{
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);

	job->client_type = hw->match->type;
	job->reg_image.regions[0] = *region;
	job->reg_result.regions[0] = *region;
	rk_mpp_hw_get(hw);

	return job;
}

/* Let @end happen to the job on @hw.  Return: 0 if the job is gone */
static int rk_mpp_kunit_let_end(struct kunit *test, struct rk_mpp_hw *hw,
				const struct rk_mpp_kunit_kind *kind,
				const struct rk_mpp_end *end)
{
	if (end->reason != RK_MPP_END_IRQ) {
		scoped_guard(raw_spinlock_irq, &hw->slot->lock)
			hw->slot->deadline = jiffies;
		if (end->reason == RK_MPP_END_IOMMU_FAULT)
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));

		return rk_mpp_hw_end_job(hw, end);
	}

	writel(end->result ? kind->error : kind->done,
	       hw->regs[0] + kind->status);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq(0, hw), IRQ_WAKE_THREAD);
	writel(0, hw->regs[0] + kind->status);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq_thread(0, hw), IRQ_HANDLED);

	return rk_mpp_hw_is_idle(hw) ? 0 : -EIO;
}

/*
 * Every way for a job to end, on every kind of core, with a reset that works and
 * with one that does not.  What the other core does is not disturbed.
 */
static void rk_mpp_hw_end_matrix_kunit(struct kunit *test)
{
	static const struct rk_mpp_end irqs[] = {
		{ .reason = RK_MPP_END_IRQ },
		{ .reason = RK_MPP_END_IRQ, .result = -EIO },
	};
	const u32 num_ends = ARRAY_SIZE(irqs) + ARRAY_SIZE(rk_mpp_kunit_ends);
	const struct rk_mpp_end *remove = &rk_mpp_kunit_ends[4];
	const struct rk_mpp_kunit_kind *kind = test->param_value;
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	/* As if switching the group to its empty domain had just worked. */
	struct rk_mpp_dma_group cut_off = { .isolated = true };
	const u32 reg_bytes = kind->core->codec->layout.regions[0].size;
	struct rk_mpp_reg_region region = {
		.reg_words = reg_bytes / sizeof(u32),
		.reg_bytes = reg_bytes,
	};
	struct clk_bulk_data clks[2];
	struct rk_mpp_job *other = NULL;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hws[3];
	struct rk_mpp_hw *hw;
	u32 power[3];
	u32 refs[3];
	u32 count = 1;
	int result;
	u32 i, j;

	region.regs = kunit_kzalloc(test, region.reg_bytes, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, region.regs);
	hws[0] = rk_mpp_kunit_alloc_real(test, srv, kind->core, "mpp-end-core");
	if (kind->ccu) {
		hws[1] = rk_mpp_kunit_alloc_real(test, srv, kind->core,
						 "mpp-end-other");
		hws[2] = rk_mpp_kunit_alloc_real(test, srv, kind->ccu,
						 "mpp-end-ccu");
		hws[0]->ccu_node = rk_mpp_kunit_add_ccu_node(test, hws[2]);
		hws[1]->ccu_node = hws[0]->ccu_node;
		count = 3;
	}
	for (i = 0; i < min(count, 2U); i++) {
		hws[i]->core_id = i;
		hws[i]->core_mask = 0x00010001 << i;
		rk_mpp_kunit_add_clk(test, hws[i], &clks[i]);
		if (hws[i]->ops->init)
			KUNIT_ASSERT_EQ(test, hws[i]->ops->init(hws[i]), 0);
		/* The decoder waits for this after a frame that is done. */
		if (kind->core == &rk_mpp_rkvdec2_core)
			writel(RK_MPP_RKVDEC_DEBUG_BUS_IDLE,
			       hws[i]->regs[0] + RK_MPP_RKVDEC_DEBUG_INT_BASE);
	}
	hw = hws[0];
	rk_mpp_kunit_add_reset(trace, hw);
	if (kind->ccu) {
		other = rk_mpp_kunit_real_job(test, session, hws[1], &region);
		KUNIT_ASSERT_EQ(test, rk_mpp_hw_start_job(hws[1], other), 0);
	}
	for (j = 0; j < count; j++) {
		power[j] = hws[j]->io.count;
		refs[j] = refcount_read(&hws[j]->admit.refs);
	}

	for (i = 0; i < 2 * num_ends; i++) {
		const struct rk_mpp_end *end = i / 2 < ARRAY_SIZE(irqs) ?
			&irqs[i / 2] : &rk_mpp_kunit_ends[i / 2 - ARRAY_SIZE(irqs)];
		bool stop = end->reason != RK_MPP_END_IRQ || end->result;
		bool fail = i % 2;
		bool usable = !stop || !(fail ||
				kind->core->reset_requires_terminal_isolation);
		int ret;

		kunit_info(test, "reason %d, result %d, reset %s\n", end->reason,
			   end->result, fail ? "fails" : "works");
		job = rk_mpp_kunit_real_job(test, session, hw, &region);
		rk_mpp_kunit_restart_trace(trace, U32_MAX);
		KUNIT_ASSERT_EQ(test, rk_mpp_hw_start_job(hw, job), 0);
		KUNIT_ASSERT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
		hw->iommu.group = fail ? NULL : &cut_off;
		rk_mpp_kunit_restart_trace(trace, fail ? 0 : U32_MAX);
		ret = rk_mpp_kunit_let_end(test, hw, kind, end);
		KUNIT_EXPECT_EQ(test, !!trace->count, stop);
		result = end->reason == RK_MPP_END_IRQ && end->result ?
			 kind->error_result : end->result;
		KUNIT_EXPECT_EQ(test, ret, stop && fail ? -EIO : 0);
		if (ret) {
			/* It may still be at work, so the job stays with it. */
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
			KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
			KUNIT_EXPECT_EQ(test,
					atomic_read(&srv->counters.completed_job_count),
					i);
			hw->iommu.group = &cut_off;
			KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, remove), 0);
			result = remove->result;
			/* The fault is still there, for a worker to look at. */
			if (end->reason == RK_MPP_END_IOMMU_FAULT)
				KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, end),
						-ENOENT);
		}

		KUNIT_EXPECT_EQ(test, job->state,
				(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
		KUNIT_EXPECT_EQ(test, job->result, result);
		KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_EXPECT_EQ(test,
				atomic_read(&srv->counters.completed_job_count),
				i + 1);
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_usable(hw), usable);
		/* Cutting a core off drops its power for good, whoever holds it. */
		if (hw->power.terminally_drained)
			power[0] = 0;
		for (j = 0; j < count; j++) {
			KUNIT_EXPECT_EQ(test, hws[j]->io.count, power[j]);
			KUNIT_EXPECT_EQ(test, refcount_read(&hws[j]->admit.refs),
					refs[j]);
		}
		if (other)
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hws[1], other));
		if (!usable) {
			hw->admit.failed = false;
			hw->power.terminally_stopped = false;
			hw->power.terminally_drained = false;
		}
	}

	if (other) {
		rk_mpp_kunit_add_reset(trace, hws[1]);
		rk_mpp_kunit_restart_trace(trace, U32_MAX);
		rk_mpp_hw_close_window(hw);
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hws[1], remove), 0);
	}
	for (j = 0; j < count; j++) {
		KUNIT_EXPECT_EQ(test, hws[j]->io.count, 0U);
		KUNIT_EXPECT_EQ(test, refcount_read(&hws[j]->admit.refs), 1);
	}
	hw->iommu.group = NULL;
}

/* The core may work on the job until the pulse, so the job must still have it all. */
static void rk_mpp_kunit_at_the_pulse(struct kunit *test, struct rk_mpp_hw *hw)
{
	KUNIT_EXPECT_NOT_NULL(test, hw->slot->job);
	KUNIT_EXPECT_TRUE(test, hw->slot->ending);
	KUNIT_EXPECT_EQ(test, hw->io.count, 1U);
	KUNIT_EXPECT_FALSE(test, hw->io.window_open);
	KUNIT_EXPECT_TRUE(test, mutex_is_locked(&hw->run_lock));
	KUNIT_EXPECT_TRUE(test, mutex_is_locked(hw->pair_lock));
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, 0U);
}

/* What a job holds is given back when its core is off, and before it is done. */
static void rk_mpp_kunit_release_after_stop(struct rk_mpp_job *job)
{
	struct kunit *test = kunit_get_current_test();
	struct rk_mpp_hw *hw = rk_mpp_job_hw(job);

	KUNIT_ASSERT_NOT_NULL(test, hw);
	KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->job, NULL);
	KUNIT_EXPECT_TRUE(test, mutex_is_locked(hw->pair_lock));
	KUNIT_EXPECT_NE(test, job->state, (enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	rk_mpp_kunit_releases++;
}

static void rk_mpp_hw_end_at_the_pulse_kunit(struct kunit *test)
{
	static const struct rk_mpp_backend_ops ops = {
		.release = rk_mpp_kunit_release_after_stop,
	};
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-pulse");
	struct rk_mpp_job *job;

	hw->ops = &ops;
	hw->pair_lock = &srv->rkvenc_dchs_lock;
	rk_mpp_kunit_add_reset(trace, hw);
	job = rk_mpp_kunit_start_on(test, hw);
	hw->io.window_open = true;
	rk_mpp_kunit_restart_trace(trace, U32_MAX);
	trace->at_pulse = rk_mpp_kunit_at_the_pulse;

	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &rk_mpp_kunit_ends[2]), 0);
	KUNIT_EXPECT_EQ(test, trace->count, 2U);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, 1U);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(hw->pair_lock));
}

/* A core that cannot be reset is cut off from memory, and is out of use then. */
static void rk_mpp_hw_failed_core_isolated_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-isolate");
	/* As if switching the group to its empty domain had just worked. */
	struct rk_mpp_dma_group group = { .isolated = true };
	struct rk_mpp_job *next;
	struct rk_mpp_job *job;

	hw->ops = &(const struct rk_mpp_backend_ops) {};
	hw->iommu.group = &group;
	rk_mpp_kunit_add_reset(trace, hw);
	job = rk_mpp_kunit_start_on(test, hw);
	rk_mpp_kunit_restart_trace(trace, 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &rk_mpp_kunit_ends[2]), 0);
	KUNIT_EXPECT_EQ(test, trace->count, 1U);
	KUNIT_EXPECT_EQ(test, job->result, -ECANCELED);
	KUNIT_EXPECT_TRUE(test, hw->power.terminally_stopped);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, hw->io.count, 0U);

	next = rk_mpp_kunit_alloc_job(test, job->session, hw);
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_install_job(hw, next), -EIO);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_power_on(hw), -EIO);
	mutex_unlock(&hw->run_lock);
	hw->iommu.group = NULL;
}

struct rk_mpp_kunit_late_frame {
	struct delayed_work work;
	struct rk_mpp_hw *hw;
};

static void rk_mpp_kunit_finish_frame(struct work_struct *work)
{
	struct rk_mpp_kunit_late_frame *late =
		container_of(to_delayed_work(work),
			     struct rk_mpp_kunit_late_frame, work);

	late->hw->io.irq_status = RK_MPP_KUNIT_IRQ_DONE;
	rk_mpp_hw_handle_irq(late->hw);
}

static int rk_mpp_kunit_collect_ok(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				   u32 status, bool *stop)
{
	return 0;
}

/* A frame that nobody wants any more is stopped only if it does not finish. */
static void rk_mpp_hw_abort_job_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-abort");
	struct rk_mpp_job *running = rk_mpp_kunit_start_on(test, hw);
	struct rk_mpp_kunit_late_frame late = { .hw = hw };
	struct rk_mpp_backend_ops ops = *hw->ops;
	struct rk_mpp_session *session;
	struct rk_mpp_job *starting;
	struct rk_mpp_job *queued;
	unsigned long start;
	u32 i;

	ops.collect = rk_mpp_kunit_collect_ok;
	hw->ops = &ops;
	rk_mpp_kunit_stops = 0;
	/* However slow this machine is, only the test ends the frame. */
	rk_mpp_hw_disarm_watchdog(hw);

	/* It never reached the core, so there is no frame to wait for. */
	session = rk_mpp_kunit_alloc_session(test, srv);
	queued = rk_mpp_kunit_queue_job(test, session, hw);
	rk_mpp_job_get(queued);
	list_add_tail(&queued->session_link, &session->active_jobs);
	start = jiffies;
	rk_mpp_session_abort_jobs(session, RK_MPP_END_SESSION_CLOSE);
	KUNIT_EXPECT_TRUE(test, time_before(jiffies, start + HZ / 2));
	KUNIT_EXPECT_EQ(test, queued->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, queued->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, 1U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, running));

	/* The core works, so its frame gets the time to finish. */
	INIT_DELAYED_WORK_ONSTACK(&late.work, rk_mpp_kunit_finish_frame);
	schedule_delayed_work(&late.work, msecs_to_jiffies(50));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_abort_job(running,
						    RK_MPP_END_SESSION_CLOSE));
	KUNIT_EXPECT_EQ(test, running->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_stops, 0U);
	flush_delayed_work(&late.work);
	destroy_delayed_work_on_stack(&late.work);

	/* There is nothing to lose on a core that has failed or is offline. */
	for (i = 0; i < 2; i++) {
		running = rk_mpp_kunit_start_on(test, hw);
		rk_mpp_hw_disarm_watchdog(hw);
		hw->admit.online = i;
		hw->admit.failed = i;
		start = jiffies;
		KUNIT_EXPECT_TRUE(test,
				  rk_mpp_hw_abort_job(running,
						      RK_MPP_END_SESSION_RESET));
		KUNIT_EXPECT_TRUE(test, time_before(jiffies, start + HZ / 2));
		KUNIT_EXPECT_EQ(test, running->result, -ECANCELED);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_stops, i + 1);
		hw->admit.online = true;
		hw->admit.failed = false;
	}

	/* The scheduler has this one, and completes it. */
	running = rk_mpp_kunit_start_on(test, hw);
	rk_mpp_hw_disarm_watchdog(hw);
	starting = rk_mpp_kunit_alloc_job(test, running->session, hw);
	rk_mpp_hw_get(hw);
	hw->admit.online = false;
	rk_mpp_kunit_releases = 0;
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_abort_job(starting,
						    RK_MPP_END_SESSION_CLOSE));
	KUNIT_EXPECT_NE(test, starting->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, running));
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_releases, 0U);

	rk_mpp_kunit_stop_ret = -EIO;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_abort_job(running,
						     RK_MPP_END_SESSION_CLOSE));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, running));
	rk_mpp_kunit_stop_ret = 0;
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_abort_job(running,
						    RK_MPP_END_SESSION_CLOSE));
	KUNIT_EXPECT_EQ(test, running->result, -ECANCELED);
}

static atomic_t rk_mpp_kunit_kicks;

static void rk_mpp_kunit_count_kick(struct work_struct *work)
{
	atomic_inc(&rk_mpp_kunit_kicks);
}

/* The worker for a fault comes when the job is gone, or when it is too late. */
static void rk_mpp_hw_fault_without_job_kunit(struct kunit *test)
{
	const struct rk_mpp_end fault = {
		.reason = RK_MPP_END_IOMMU_FAULT,
		.result = -EIO,
	};
	const struct iommu_domain_ops domain_ops = {};
	struct iommu_domain domain = { .ops = &domain_ops };
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_core(test, srv, "mpp-fault");
	atomic_t *refreshes = &srv->counters.iommu_refresh_count;
	struct rk_mpp_job *job;

	atomic_set(&rk_mpp_kunit_kicks, 0);
	INIT_WORK(&srv->sched_work, rk_mpp_kunit_count_kick);
	/*
	 * After a reset, this provider programs the device, which fails for the
	 * one we have here.  Without a reset it must not do so.
	 */
	hw->iommu.provider = RK_MPP_IOMMU_ROCKCHIP;
	hw->iommu.domain = &domain;

	job = rk_mpp_kunit_start_on(test, hw);
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	mutex_lock(&hw->run_lock);
	rk_mpp_hw_power_off(hw);
	rk_mpp_kunit_drop_job_locked(hw);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->slot->timeout_work));
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_install_job(hw, job),
			-EBUSY);
	mutex_unlock(&hw->run_lock);

	/* The core was not reset.  It takes jobs again, and somebody says so. */
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &fault), -ENOENT);
	flush_work(&srv->sched_work);
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_kicks), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 1);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));

	/* Nobody refreshes the translations of a core that is at work. */
	job = rk_mpp_kunit_start_on(test, hw);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &fault), -EALREADY);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
	KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
	rk_mpp_kunit_stop_ret = -EIO;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &fault), -EIO);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 1);
	rk_mpp_kunit_stop_ret = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hw, &fault), 0);
	KUNIT_EXPECT_EQ(test, job->result, -EIO);
	hw->iommu.domain = NULL;
}

struct rk_mpp_kunit_start_watch {
	struct rk_mpp_hw *hw;
	u32 reg;
	bool open;
	struct completion ready;
};

/* Note what the hardware would find at the moment it sees START. */
static int rk_mpp_kunit_watch_start(void *data)
{
	struct rk_mpp_kunit_start_watch *watch = data;
	struct rk_mpp_hw *hw = watch->hw;

	complete(&watch->ready);
	while (!readl(hw->regs[0] + watch->reg) && !kthread_should_stop())
		cond_resched();
	watch->open = READ_ONCE(hw->io.window_open);
	while (!kthread_should_stop())
		schedule_timeout_interruptible(1);

	return 0;
}

static void rk_mpp_hw_start_order_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_start_watch watch = { .reg = 0x10 };
	struct task_struct *task;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;
	void __iomem *start;
	u32 *regs;
	int round;
	int ret;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	regs = kunit_kzalloc(test, 0x20, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs[0] = (void __iomem *)regs;
	start = hw->regs[0] + watch.reg;
	watch.hw = hw;
	rk_mpp_kunit_run_job(test, hw, job);

	/* The core has no power, so the window cannot open: nothing happens. */
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_start(hw, 1, watch.reg);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, readl(start), 0U);
	KUNIT_EXPECT_FALSE(test, delayed_work_pending(&hw->slot->timeout_work));

	hw->io.count = 1;
	for (round = 0; round < 32; round++) {
		init_completion(&watch.ready);
		task = kthread_run(rk_mpp_kunit_watch_start, &watch,
				   "mpp-start-watch");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
		wait_for_completion(&watch.ready);
		mutex_lock(&hw->run_lock);
		hw->slot->deadline = 0;
		ret = rk_mpp_hw_start(hw, 1, watch.reg);
		kthread_stop(task);
		KUNIT_EXPECT_EQ(test, ret, 0);
		KUNIT_EXPECT_TRUE(test, watch.open);

		/* If the machine stalls, the timer may be over: end nothing. */
		rk_mpp_hw_disarm_watchdog(hw);
		hw->slot->deadline = jiffies + 60 * HZ;
		mutex_unlock(&hw->run_lock);
		rk_mpp_hw_close_window(hw);
		writel(0, start);
	}
	rk_mpp_kunit_drop_job(test, hw, job);
}

static struct kunit_case rk_mpp_run_test_cases[] = {
	KUNIT_CASE(rk_mpp_slot_claim_kunit),
	KUNIT_CASE(rk_mpp_hw_handle_irq_kunit),
	KUNIT_CASE(rk_mpp_iommu_fault_generation_kunit),
	KUNIT_CASE(rk_mpp_hw_renew_job_kunit),
	KUNIT_CASE(rk_mpp_old_timer_new_job_kunit),
	KUNIT_CASE(rk_mpp_slow_start_kunit),
	KUNIT_CASE(rk_mpp_hw_start_undo_kunit),
	KUNIT_CASE(rk_mpp_hw_end_job_kunit),
	KUNIT_CASE_PARAM(rk_mpp_hw_end_matrix_kunit, rk_mpp_kunit_kind_gen_params),
	KUNIT_CASE(rk_mpp_hw_end_at_the_pulse_kunit),
	KUNIT_CASE(rk_mpp_hw_failed_core_isolated_kunit),
	KUNIT_CASE(rk_mpp_hw_abort_job_kunit),
	KUNIT_CASE(rk_mpp_hw_fault_without_job_kunit),
	KUNIT_CASE(rk_mpp_hw_start_order_kunit),
	{}
};

static struct kunit_suite rk_mpp_run_test_suite = {
	.name = "rk_mpp_rewrite_run",
	.test_cases = rk_mpp_run_test_cases,
};

kunit_test_suite(rk_mpp_run_test_suite);
