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
#include "mpp_slot.h"

KUNIT_DEFINE_ACTION_WRAPPER(rk_mpp_kunit_kfree, kfree, const void *);

static void rk_mpp_session_abort_jobs_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.active_job_count = 2,
	};
	struct rk_mpp_debug_event *done = NULL;
	struct device *hw_dev;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;
	u32 i;
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	/* Every completion kicks the scheduler; it finds the queue empty. */
	INIT_WORK(&srv->sched_work, rk_mpp_scheduler_work);
	ret = kunit_add_action_or_reset(test,
					rk_mpp_kunit_cancel_service_work,
					srv);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rk_mpp_session_init(&session, srv);
	hw->srv = srv;
	/* One selected-core reference per job. */
	refcount_set(&hw->admit.refs, 2);

	queued = rk_mpp_kunit_alloc_job(test, &session, hw);
	active = rk_mpp_kunit_alloc_job(test, &session, hw);

	queued->state = RK_MPP_JOB_ACTIVE;
	queued->result = -EINPROGRESS;
	refcount_set(&queued->refs, 3);
	list_add_tail(&queued->session_link, &session.active_jobs);
	list_add_tail(&queued->sched_link, &srv->queued_jobs);
	atomic_set(&hw->admit.queued, 1);
	atomic_set(&srv->counters.queued_job_count, 1);

	/*
	 * The scheduler worker has unqueued this job but has not yet
	 * installed it on the core: it is neither queued nor active, and the
	 * worker's reference keeps it alive.
	 */
	active->client_type = RK_MPP_DEVICE_RKVDEC;
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 2);
	list_add_tail(&active->session_link, &session.active_jobs);

	rk_mpp_session_abort_jobs(&session, RK_MPP_END_SESSION_RESET);

	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -ECANCELED);
	KUNIT_EXPECT_EQ(test, queued->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, queued->current_activation->selected_hw,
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
	KUNIT_EXPECT_PTR_EQ(test, active->current_activation->selected_hw, hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
	KUNIT_EXPECT_FALSE(test, completion_done(&hw->admit.released));

	/*
	 * Give the core an identity and the service an event ring, so the
	 * completion below shows which core its DONE event names.
	 */
	hw_dev = rk_mpp_kunit_device(test, "kunit-done-core");
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	hw->dev = hw_dev;
	hw->core_id = 1;
	srv->debug_events = kunit_kcalloc(test, RK_MPP_DEBUG_EVENT_COUNT,
					  sizeof(*srv->debug_events),
					  GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv->debug_events);
	WRITE_ONCE(srv->debug_ready, true);

	/* The worker's submit fails on the canceled job; it completes it. */
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_complete(active, -ECANCELED));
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
	KUNIT_EXPECT_PTR_EQ(test, active->current_activation->selected_hw,
			    NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 0);
	KUNIT_EXPECT_TRUE(test, completion_done(&hw->admit.released));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_session_poll_job(&session,
						MPP_FLAGS_POLL_NON_BLOCK),
			-EIO);
}

static void rk_mpp_reset_session_public_cleanup_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.initialized = true,
		.active_job_count = 2,
	};
	struct rk_mpp_batch_state batch = {};
	struct rk_mpp_request req = {
		.cmd = MPP_CMD_RESET_SESSION,
	};
	struct rk_mpp_import *import;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	/* Every completion kicks the scheduler; it finds the queue empty. */
	INIT_WORK(&srv->sched_work, rk_mpp_scheduler_work);
	ret = kunit_add_action_or_reset(test,
					rk_mpp_kunit_cancel_service_work,
					srv);
	KUNIT_ASSERT_EQ(test, ret, 0);
	rk_mpp_session_init(&session, srv);
	INIT_LIST_HEAD(&batch.jobs);
	hw->srv = srv;

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	import->fd = 7;
	refcount_set(&import->refs, 2);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session.imports);

	queued = kunit_kzalloc(test, sizeof(*queued), GFP_KERNEL);
	active = kunit_kzalloc(test, sizeof(*active), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, queued);
	KUNIT_ASSERT_NOT_NULL(test, active);
	rk_mpp_activation_init(queued);
	rk_mpp_activation_init(active);

	queued->session = &session;
	queued->current_activation->selected_hw = hw;
	queued->state = RK_MPP_JOB_ACTIVE;
	queued->result = -EINPROGRESS;
	refcount_set(&queued->refs, 3);
	INIT_LIST_HEAD(&queued->link);
	INIT_LIST_HEAD(&queued->session_link);
	INIT_LIST_HEAD(&queued->sched_link);
	INIT_LIST_HEAD(&queued->rkvdec_ccu_node);
	list_add_tail(&queued->session_link, &session.active_jobs);
	list_add_tail(&queued->sched_link, &srv->queued_jobs);
	atomic_set(&hw->admit.queued, 1);
	atomic_set(&srv->counters.queued_job_count, 1);

	/*
	 * Unqueued by the scheduler worker and not yet on hardware: the
	 * worker holds the second reference and owns the completion.
	 */
	active->session = &session;
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 2);
	INIT_LIST_HEAD(&active->link);
	INIT_LIST_HEAD(&active->session_link);
	INIT_LIST_HEAD(&active->sched_link);
	INIT_LIST_HEAD(&active->rkvdec_ccu_node);
	list_add_tail(&active->session_link, &session.active_jobs);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_process_request(&session, &req, &batch),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.imports));
	KUNIT_EXPECT_EQ(test, refcount_read(&import->refs), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&session.active_jobs));
	KUNIT_EXPECT_EQ(test, session.active_job_count, 0U);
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
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_complete(active, -ECANCELED));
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
	int ret;

	/* Aborting the active job completes it and kicks the scheduler. */
	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	dev = rk_mpp_kunit_device(test, "kunit-dev");
	hw = rk_mpp_kunit_alloc_hw(test, false);
	import = kzalloc(sizeof(*import), GFP_KERNEL);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_kfree, import);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, import);
	active = kzalloc(sizeof(*active), GFP_KERNEL);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_kfree, active);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_ASSERT_NOT_NULL(test, active);

	pm_runtime_set_active(dev);
	pm_runtime_enable(dev);
	pm_runtime_get_noresume(dev);

	session->initialized = true;
	session->active_job_count = 1;
	refcount_set(&session->refs, 2);
	INIT_LIST_HEAD(&batch.jobs);

	hw->dev = dev;
	hw->srv = srv;
	hw->power.terminally_stopped = true;

	import->fd = 9;
	refcount_set(&import->refs, 3);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session->imports);

	active->session = session;
	rk_mpp_activation_init(active);
	active->current_activation->selected_hw = hw;
	/* Freed with the job by the production release path. */
	KUNIT_ASSERT_EQ(test, rk_mpp_job_bind_reg(active, 0, import, 0, 0), 0);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_kfree,
					active->reg_image.bindings);
	KUNIT_ASSERT_EQ(test, ret, 0);
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 1);
	INIT_LIST_HEAD(&active->link);
	INIT_LIST_HEAD(&active->session_link);
	INIT_LIST_HEAD(&active->sched_link);
	INIT_LIST_HEAD(&active->rkvdec_ccu_node);
	list_add_tail(&active->session_link, &session->active_jobs);
	active->current_activation->generation = 1;
	active->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active,
						    active->current_activation));

	kunit_remove_action(test, rk_mpp_kunit_kfree,
			    active->reg_image.bindings);
	kunit_remove_action(test, rk_mpp_kunit_kfree, active);
	kunit_remove_action(test, rk_mpp_kunit_kfree, import);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_process_request(session, &req, &batch),
			0);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->imports));
	KUNIT_EXPECT_TRUE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_EQ(test, session->active_job_count, 0U);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, NULL);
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
	int final_result = -EINPROGRESS;

	srv = rk_mpp_kunit_alloc_service(test);

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	session->srv = srv;
	session->active_job_count = 1;
	mutex_init(&session->lock);
	mutex_init(&session->explicit_map_lock);
	INIT_LIST_HEAD(&session->imports);
	INIT_LIST_HEAD(&session->active_jobs);
	init_waitqueue_head(&session->wait);
	/* One reference for the open file and one for the job below. */
	refcount_set(&session->refs, 2);
	file.private_data = session;

	import = kzalloc(sizeof(*import), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, import);
	import->fd = 8;
	refcount_set(&import->refs, 2);
	INIT_LIST_HEAD(&import->link);
	list_add_tail(&import->link, &session->imports);

	active = rk_mpp_kunit_alloc_job(test, session, NULL);
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	refcount_set(&active->refs, 2);
	list_add_tail(&active->session_link, &session->active_jobs);

	/*
	 * A completer has fixed this job's result and released its core, but
	 * has not published DONE yet.  It holds the second job reference.
	 */
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_finalize_result(active, 0,
							    &final_result));
	KUNIT_EXPECT_EQ(test, final_result, 0);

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
	KUNIT_EXPECT_NE(test, active->current_activation->outcome_reason,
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
