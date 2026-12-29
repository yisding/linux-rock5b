// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_job.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_job.h"
#include "mpp_rkvdec2.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_topology.h"

/* Two things end @job, one after the other.  Return: what userspace gets */
static int
rk_mpp_kunit_outcome(struct kunit *test, struct rk_mpp_job *job,
		     enum rk_mpp_end_reason a, int result_a,
		     enum rk_mpp_end_reason b, int result_b)
{
	guard(mutex)(&job->session->lock);
	job->outcome = (struct rk_mpp_outcome) {};
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_note_end_locked(job, a, result_a));
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_note_end_locked(job, b, result_b));

	return job->outcome.result;
}

static void rk_mpp_job_outcome_kunit(struct kunit *test)
{
	static const enum rk_mpp_end_reason reasons[] = {
		RK_MPP_END_START_FAILURE,
		RK_MPP_END_IRQ,
		RK_MPP_END_TIMEOUT,
		RK_MPP_END_IOMMU_FAULT,
		RK_MPP_END_SESSION_RESET,
		RK_MPP_END_SESSION_CLOSE,
		RK_MPP_END_REMOVE,
		RK_MPP_END_SHUTDOWN,
		RK_MPP_END_CCU_DEPENDENT_ABORT,
	};
	static const int results[] = {
		-ENODEV, -EIO, -ETIMEDOUT, -EIO,
		-ECANCELED, -ECANCELED, -ENODEV, -ESHUTDOWN, -EIO,
	};
	struct rk_mpp_job *job =
		rk_mpp_kunit_alloc_job(test,
				       rk_mpp_kunit_alloc_session(test, NULL),
				       NULL);
	int result = 0;
	u32 i;
	u32 j;

	BUILD_BUG_ON(ARRAY_SIZE(reasons) != ARRAY_SIZE(results));
	for (i = 0; i < ARRAY_SIZE(reasons); i++) {
		for (j = 0; j < ARRAY_SIZE(reasons); j++)
			KUNIT_EXPECT_EQ(test,
					rk_mpp_kunit_outcome(test, job,
							     reasons[i],
							     results[i],
							     reasons[j],
							     results[j]),
					rk_mpp_kunit_outcome(test, job,
							     reasons[j],
							     results[j],
							     reasons[i],
							     results[i]));
	}

	/* A clean completion loses to cancellation, a failed one does not. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, job, RK_MPP_END_IRQ, 0,
					     RK_MPP_END_SESSION_CLOSE,
					     -ECANCELED), -ECANCELED);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, job, RK_MPP_END_IRQ, -EIO,
					     RK_MPP_END_SESSION_CLOSE,
					     -ECANCELED), -EIO);
	/* One reason reported twice keeps its error. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, job, RK_MPP_END_IRQ, 0,
					     RK_MPP_END_IRQ, -EIO), -EIO);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, job, RK_MPP_END_IRQ, -EIO,
					     RK_MPP_END_IRQ, 0), -EIO);

	/* Once the result is fixed, nothing else counts. */
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_fix_result(job, RK_MPP_END_IRQ,
						      &result));
	KUNIT_EXPECT_EQ(test, result, -EIO);
	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_job_fix_result(job, RK_MPP_END_IOMMU_FAULT,
						 &result));
}

struct rk_mpp_kunit_done_watch {
	struct rk_mpp_job *job;
	struct rk_mpp_hw *hw;
	unsigned int hw_refs;
	struct completion ready;
};

/* Note what a waiter finds at the moment it sees that the job is done. */
static int rk_mpp_kunit_watch_done(void *data)
{
	struct rk_mpp_kunit_done_watch *watch = data;

	complete(&watch->ready);
	while (READ_ONCE(watch->job->state) != RK_MPP_JOB_DONE &&
	       !kthread_should_stop())
		cond_resched();
	watch->hw_refs = refcount_read(&watch->hw->admit.refs);
	while (!kthread_should_stop())
		schedule_timeout_interruptible(1);

	return 0;
}

/* Whoever waits for the last job of a core may let the core go then. */
static void rk_mpp_job_release_before_done_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_kunit_done_watch watch = { .hw = hw };
	struct task_struct *task;
	int round;

	hw->srv = srv;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	for (round = 0; round < 32; round++) {
		watch.job = rk_mpp_kunit_alloc_job(test, session, hw);
		rk_mpp_hw_get(hw);
		init_completion(&watch.ready);
		task = kthread_run(rk_mpp_kunit_watch_done, &watch,
				   "mpp-done-watch");
		KUNIT_ASSERT_NOT_ERR_OR_NULL(test, task);
		wait_for_completion(&watch.ready);
		rk_mpp_job_complete(watch.job, RK_MPP_END_IRQ, 0);
		kthread_stop(task);
		KUNIT_EXPECT_EQ(test, watch.hw_refs, 1U);
		KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(watch.job), NULL);
		/* To drop the core once more is harmless. */
		rk_mpp_job_drop_hw(watch.job);
		KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
	}
}

static void rk_mpp_job_hw_pin_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *pinned;

	rk_mpp_session_init(&session, NULL);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, &session, hw);

	pinned = rk_mpp_job_get_hw(job);
	KUNIT_ASSERT_PTR_EQ(test, pinned, hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 2);

	rk_mpp_job_drop_hw(job);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(job), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
	KUNIT_EXPECT_FALSE(test, completion_done(&hw->admit.released));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_get_hw(job), NULL);

	rk_mpp_hw_put(pinned);
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->admit.released));
}

static struct kunit_case rk_mpp_job_test_cases[] = {
	KUNIT_CASE(rk_mpp_job_outcome_kunit),
	KUNIT_CASE(rk_mpp_job_release_before_done_kunit),
	KUNIT_CASE(rk_mpp_job_hw_pin_kunit),
	{}
};

static struct kunit_suite rk_mpp_job_test_suite = {
	.name = "rk_mpp_rewrite_job",
	.test_cases = rk_mpp_job_test_cases,
};

kunit_test_suite(rk_mpp_job_test_suite);
