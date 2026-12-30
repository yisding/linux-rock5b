// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_session.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_image.h"
#include "mpp_import.h"
#include "mpp_ioctl.h"
#include "mpp_job.h"
#include "mpp_poll.h"
#include "mpp_rkvdec2.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_session.h"

/* From here on the session of @job knows it, as after a submit. */
static void rk_mpp_kunit_submit(struct rk_mpp_job *job)
{
	rk_mpp_job_get(job);
	list_add_tail(&job->session_link, &job->session->active_jobs);
}

/*
 * The scheduler has taken this job off the queue and not yet put it on @hw.  The
 * caller has the reference that the scheduler would have.
 */
static struct rk_mpp_job *
rk_mpp_kunit_taken_job(struct kunit *test, struct rk_mpp_session *session,
		       struct rk_mpp_hw *hw)
{
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);

	job->state = RK_MPP_JOB_ACTIVE;
	job->result = -EINPROGRESS;
	rk_mpp_hw_get(hw);
	rk_mpp_kunit_submit(job);

	return job;
}

/* A buffer that @session has mapped.  The caller has a reference as well. */
static struct rk_mpp_import *
rk_mpp_kunit_add_import(struct kunit *test, struct rk_mpp_session *session)
{
	struct rk_mpp_import *import = kzalloc(sizeof(*import), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, import);
	refcount_set(&import->refs, 2);
	list_add_tail(&import->link, &session->imports);

	return import;
}

static void rk_mpp_session_abort_jobs_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_debug_event *done = NULL;
	struct device *hw_dev;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;
	u32 i;

	/* Every completion kicks the scheduler; it finds the queue empty. */
	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->srv = srv;
	queued = rk_mpp_kunit_queue_job(test, session, hw);
	rk_mpp_kunit_submit(queued);
	active = rk_mpp_kunit_taken_job(test, session, hw);
	active->client_type = RK_MPP_DEVICE_RKVDEC;
	/* The driver is unbound: only the jobs still hold the core. */
	rk_mpp_hw_put(hw);

	rk_mpp_session_abort_jobs(session, RK_MPP_END_SESSION_RESET);

	KUNIT_EXPECT_TRUE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, queued->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(queued),
			    NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->admit.queued), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.aborted_job_count), 2);

	/*
	 * The abort unqueued only the first job, so it completed only that
	 * one.  The job the scheduler worker took is canceled and left
	 * intact for the worker, which still owns its completion.
	 */
	KUNIT_EXPECT_TRUE(test, active->canceled);
	KUNIT_EXPECT_EQ(test, active->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(active), hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
	KUNIT_EXPECT_FALSE(test, completion_done(&hw->admit.released));

	/*
	 * Give the core an identity, so the completion below shows which core
	 * its DONE event names.
	 */
	hw_dev = rk_mpp_kunit_device(test, "kunit-done-core");
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	hw->dev = hw_dev;
	hw->core_id = 1;

	/* The worker's submit fails on the canceled job; it completes it. */
	rk_mpp_job_complete(active, RK_MPP_END_START_FAILURE, -ECANCELED);
	for (i = 0; i < srv->debug_event_count; i++)
		if (srv->debug_events[i].type == RK_MPP_DEBUG_DONE)
			done = &srv->debug_events[i];
	KUNIT_ASSERT_NOT_NULL(test, done);
	KUNIT_EXPECT_EQ(test, done->core_id, 1);
	/* The event keeps as much of the name as fits. */
	KUNIT_EXPECT_EQ(test, strncmp(done->dev_name, dev_name(hw_dev),
				      sizeof(done->dev_name) - 1), 0);
	KUNIT_EXPECT_EQ(test, done->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, active->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(active),
			    NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->admit.released));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_job(session,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EIO);
}

static void rk_mpp_reset_session_public_cleanup_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_RESET_SESSION,
	};
	struct rk_mpp_import *import;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;

	/* Every completion kicks the scheduler; it finds the queue empty. */
	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	session->client_type = RK_MPP_DEVICE_RKVDEC;
	INIT_LIST_HEAD(&batch.jobs);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	hw->srv = srv;
	import = rk_mpp_kunit_add_import(test, session);
	queued = rk_mpp_kunit_queue_job(test, session, hw);
	rk_mpp_kunit_submit(queued);
	active = rk_mpp_kunit_taken_job(test, session, hw);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_process_request(session, &req, &batch),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->imports));
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_EQ(test, queued->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->admit.queued), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.queued_job_count), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.aborted_job_count), 2);

	/* The reset cancels the worker's job but leaves it to the worker. */
	KUNIT_EXPECT_TRUE(test, active->canceled);
	KUNIT_EXPECT_EQ(test, active->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	rk_mpp_job_complete(active, RK_MPP_END_START_FAILURE, -ECANCELED);
	KUNIT_EXPECT_EQ(test, active->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);

	rk_mpp_import_put(import);
}

static void rk_mpp_reset_session_hw_active_import_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct device *dev;
	struct rk_mpp_hw *hw;
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_RESET_SESSION,
	};
	struct rk_mpp_import *import;
	struct rk_mpp_job *active;

	/* Aborting the active job completes it and kicks the scheduler. */
	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	dev = rk_mpp_kunit_device(test, "kunit-dev");
	hw = rk_mpp_kunit_alloc_hw(test, false);

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_get_noresume(dev);

	session->client_type = RK_MPP_DEVICE_RKVDEC;
	refcount_set(&session->refs, 2);
	INIT_LIST_HEAD(&batch.jobs);

	hw->dev = dev;
	hw->srv = srv;
	hw->power.terminally_stopped = true;

	import = rk_mpp_kunit_add_import(test, session);

	/* Only the session has the job, so the reset frees it. */
	active = kzalloc(sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, active);
	rk_mpp_job_init(active, session);
	active->hw = hw;
	refcount_inc(&import->refs);
	KUNIT_ASSERT_EQ(test, rk_mpp_job_bind_reg(active, 0, import, 0, 0), 0);
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	list_add_tail(&active->session_link, &session->active_jobs);
	rk_mpp_kunit_run_job(test, hw, active);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_process_request(session, &req, &batch),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->imports));
	KUNIT_EXPECT_TRUE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->admit.released));
	KUNIT_EXPECT_EQ(test, refcount_read(&session->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);

	rk_mpp_import_put(import);
	pm_runtime_disable(dev);
}

static void rk_mpp_file_release_public_cleanup_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_import *import;
	struct rk_mpp_job *active;
	struct file file = {};
	int result = 0;

	srv = rk_mpp_kunit_alloc_service(test);

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	rk_mpp_session_init(session, srv);
	/* One reference for the open file and one for the job below. */
	refcount_set(&session->refs, 2);
	file.private_data = session;

	import = rk_mpp_kunit_add_import(test, session);

	active = rk_mpp_kunit_alloc_job(test, session, NULL);
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	rk_mpp_kunit_submit(active);

	/*
	 * A completer has fixed this job's result and released its core, but
	 * has not published DONE yet.  It holds the second job reference.
	 */
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_job_fix_result(active, RK_MPP_END_IRQ,
						&result));
	KUNIT_EXPECT_EQ(test, result, 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_release(NULL, &file), 0);
	KUNIT_EXPECT_PTR_EQ(test, file.private_data, NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&session->refs), 1);

	/*
	 * The close cancels the job but neither completes it a second time
	 * nor overrides the result its completer already fixed; publishing
	 * DONE stays with that completer.
	 */
	KUNIT_EXPECT_TRUE(test, active->canceled);
	KUNIT_EXPECT_EQ(test, active->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_ACTIVE);
	KUNIT_EXPECT_NE(test, active->outcome.reason,
			RK_MPP_END_SESSION_CLOSE);

	/* Drop the session reference the kunit-owned job stood in for. */
	rk_mpp_session_put(session);
	rk_mpp_import_put(import);
}

static struct kunit_case rk_mpp_session_test_cases[] = {
	KUNIT_CASE(rk_mpp_session_abort_jobs_kunit),
	KUNIT_CASE(rk_mpp_reset_session_public_cleanup_kunit),
	KUNIT_CASE(rk_mpp_reset_session_hw_active_import_kunit),
	KUNIT_CASE(rk_mpp_file_release_public_cleanup_kunit),
	{}
};

static struct kunit_suite rk_mpp_session_test_suite = {
	.name = "rk_mpp_rewrite_session",
	.test_cases = rk_mpp_session_test_cases,
};

kunit_test_suite(rk_mpp_session_test_suite);
