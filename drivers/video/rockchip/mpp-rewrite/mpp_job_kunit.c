// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_job.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_job.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_topology.h"

static int
rk_mpp_kunit_outcome(struct kunit *test,
		     enum rk_mpp_activation_transition_reason a, int result_a,
		     enum rk_mpp_activation_transition_reason b, int result_b)
{
	struct rk_mpp_activation activation;

	rk_mpp_activation_storage_init(&activation, NULL);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_activation_note_reason(&activation, a, result_a));
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_activation_note_reason(&activation, b, result_b));

	return activation.outcome_result;
}

static void rk_mpp_activation_reason_arbitration_kunit(struct kunit *test)
{
	static const enum rk_mpp_activation_transition_reason reasons[] = {
		RK_MPP_TRANSITION_START_FAILURE,
		RK_MPP_TRANSITION_IRQ,
		RK_MPP_TRANSITION_CCU_DONE,
		RK_MPP_TRANSITION_TIMEOUT,
		RK_MPP_TRANSITION_IOMMU_FAULT,
		RK_MPP_TRANSITION_SESSION_RESET,
		RK_MPP_TRANSITION_SESSION_CLOSE,
		RK_MPP_TRANSITION_REMOVE,
		RK_MPP_TRANSITION_SHUTDOWN,
		RK_MPP_TRANSITION_CCU_DEPENDENT_ABORT,
	};
	static const int results[] = {
		-ENODEV, -EIO, -EIO, -ETIMEDOUT, -EIO,
		-ECANCELED, -ECANCELED, -ENODEV, -ESHUTDOWN, -EIO,
	};
	u32 i;
	u32 j;

	BUILD_BUG_ON(ARRAY_SIZE(reasons) != ARRAY_SIZE(results));
	for (i = 0; i < ARRAY_SIZE(reasons); i++) {
		for (j = 0; j < ARRAY_SIZE(reasons); j++)
			KUNIT_EXPECT_EQ(test,
					rk_mpp_kunit_outcome(test, reasons[i],
							     results[i],
							     reasons[j],
							     results[j]),
					rk_mpp_kunit_outcome(test, reasons[j],
							     results[j],
							     reasons[i],
							     results[i]));
	}

	/* A clean completion loses to cancellation, a failed one does not. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, RK_MPP_TRANSITION_IRQ, 0,
					     RK_MPP_TRANSITION_SESSION_CLOSE,
					     -ECANCELED), -ECANCELED);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, RK_MPP_TRANSITION_IRQ, -EIO,
					     RK_MPP_TRANSITION_SESSION_CLOSE,
					     -ECANCELED), -EIO);
	/* One reason reported twice keeps its error. */
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, RK_MPP_TRANSITION_IRQ, 0,
					     RK_MPP_TRANSITION_IRQ, -EIO), -EIO);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_outcome(test, RK_MPP_TRANSITION_IRQ, -EIO,
					     RK_MPP_TRANSITION_IRQ, 0), -EIO);
}

static void
rk_mpp_activation_selected_hw_release_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *uninstalled_hw;
	struct rk_mpp_hw *terminal_hw;
	struct rk_mpp_job *uninstalled_job;
	struct rk_mpp_job *terminal_job;
	struct rk_mpp_activation *uninstalled;
	struct rk_mpp_activation *terminal;
	bool released;

	rk_mpp_session_init(&session, NULL);
	uninstalled_hw = kunit_kzalloc(test, sizeof(*uninstalled_hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, uninstalled_hw);
	terminal_hw = kunit_kzalloc(test, sizeof(*terminal_hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, terminal_hw);
	refcount_set(&uninstalled_hw->refs, 1);
	refcount_set(&terminal_hw->refs, 1);
	init_completion(&uninstalled_hw->released);
	init_completion(&terminal_hw->released);

	uninstalled_job = rk_mpp_kunit_alloc_job(test, &session, NULL);
	uninstalled = uninstalled_job->current_activation;
	uninstalled->selected_hw = uninstalled_hw;
	released = rk_mpp_activation_release_selected_hw(uninstalled);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test,
			    uninstalled->selected_hw,
			    NULL);
	KUNIT_EXPECT_TRUE(test, completion_done(&uninstalled_hw->released));
	/* A second exact cleanup is a count-neutral completion/abort race. */
	released = rk_mpp_activation_release_selected_hw(uninstalled);
	KUNIT_EXPECT_TRUE(test, released);

	terminal_job = rk_mpp_kunit_alloc_job(test, &session, NULL);
	terminal = terminal_job->current_activation;
	terminal->selected_hw = terminal_hw;
	terminal->generation = 3;
	terminal->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_EXPECT_FALSE(test, released);
	terminal->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	terminal->transition_reason = RK_MPP_TRANSITION_IRQ;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_EXPECT_FALSE(test, released);
	terminal->slot_state = RK_MPP_ACTIVATION_QUARANTINED;
	terminal->closure.state =
		RK_MPP_ACTIVATION_CLOSURE_QUARANTINED;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_EXPECT_FALSE(test, released);
	memset(&terminal->closure, 0, sizeof(terminal->closure));
	terminal->slot_state = RK_MPP_ACTIVATION_RETIRED;
	terminal->transition_reason =
		RK_MPP_TRANSITION_START_FAILURE;
	terminal->closure.observation.kind =
		RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED;
	terminal->closure.observation.valid = true;
	terminal->closure.state =
		RK_MPP_ACTIVATION_CLOSURE_RETIRED;
	released = rk_mpp_activation_release_selected_hw(terminal);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_TRUE(test, completion_done(&terminal_hw->released));
}

static void rk_mpp_job_hw_pin_kunit(struct kunit *test)
{
	struct rk_mpp_session session = {};
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *pinned;
	bool released;

	rk_mpp_session_init(&session, NULL);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, &session, hw);

	pinned = rk_mpp_job_get_hw(job);
	KUNIT_ASSERT_PTR_EQ(test, pinned, hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 2);

	released = rk_mpp_activation_release_selected_hw(job->current_activation);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_FALSE(test, completion_done(&hw->released));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_get_hw(job), NULL);

	rk_mpp_hw_put(pinned);
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->released));
}

static struct kunit_case rk_mpp_job_test_cases[] = {
	KUNIT_CASE(rk_mpp_activation_reason_arbitration_kunit),
	KUNIT_CASE(rk_mpp_activation_selected_hw_release_kunit),
	KUNIT_CASE(rk_mpp_job_hw_pin_kunit),
	{}
};

static struct kunit_suite rk_mpp_job_test_suite = {
	.name = "rk_mpp_rewrite_job",
	.test_cases = rk_mpp_job_test_cases,
};

kunit_test_suite(rk_mpp_job_test_suite);
