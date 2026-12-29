// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_sched.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_rkvenc2.h"
#include "mpp_run.h"
#include "mpp_sched.h"
#include "mpp_slot.h"

static void rk_mpp_scheduler_skips_recovery_failed_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;

	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, session, hw);

	hw->admit.online = true;
	hw->admit.failed = true;
	list_add_tail(&job->sched_link, &srv->queued_jobs);
	atomic_set(&hw->admit.queued, 1);
	atomic_set(&srv->counters.queued_job_count, 1);

	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), NULL);
	KUNIT_EXPECT_FALSE(test, list_empty(&srv->queued_jobs));

	hw->admit.failed = false;
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), job);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->admit.queued), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.queued_job_count), 0);
}

static void rk_mpp_scheduler_session_start_order_kunit(struct kunit *test)
{
	struct rk_mpp_activation_claim_token active_claim = {};
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session_a;
	struct rk_mpp_session *session_b;
	struct rk_mpp_hw *busy_hw;
	struct rk_mpp_hw *idle_hw;
	struct rk_mpp_job *active;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	struct rk_mpp_job *other;
	struct rk_mpp_activation *claimed;
	unsigned long flags;
	bool finished;

	srv = rk_mpp_kunit_alloc_service(test);
	session_a = rk_mpp_kunit_alloc_session(test, srv);
	session_b = rk_mpp_kunit_alloc_session(test, srv);
	busy_hw = rk_mpp_kunit_alloc_hw(test, false);
	idle_hw = rk_mpp_kunit_alloc_hw(test, false);
	active = rk_mpp_kunit_alloc_job(test, NULL, busy_hw);
	job1 = rk_mpp_kunit_alloc_job(test, session_a, busy_hw);
	job2 = rk_mpp_kunit_alloc_job(test, session_a, idle_hw);
	other = rk_mpp_kunit_alloc_job(test, session_b, idle_hw);

	session_a->client_type = RK_MPP_DEVICE_RKVDEC;
	session_b->client_type = RK_MPP_DEVICE_RKVDEC;
	busy_hw->admit.online = true;
	active->current_activation->generation = 1;
	active->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&busy_hw->slot->active,
						    active->current_activation));
	idle_hw->admit.online = true;

	job1->client_type = RK_MPP_DEVICE_RKVDEC;
	job2->client_type = RK_MPP_DEVICE_RKVDEC;
	other->client_type = RK_MPP_DEVICE_RKVDEC;
	list_add_tail(&job1->sched_link, &srv->queued_jobs);
	list_add_tail(&job2->sched_link, &srv->queued_jobs);
	list_add_tail(&other->sched_link, &srv->queued_jobs);
	atomic_set(&busy_hw->admit.queued, 1);
	atomic_set(&idle_hw->admit.queued, 2);
	atomic_set(&srv->counters.queued_job_count, 3);

	/*
	 * job2's core is free, but job1 of the same session is still queued
	 * behind a busy core: job2 must not overtake it, while session_b's
	 * job on the free core may run.
	 */
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), other);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), NULL);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.queued_job_count), 2);

	/*
	 * Once job1 has started, job2 may join it on the other core: the
	 * hardware holds job2 back where it needs rows of job1.
	 */
	spin_lock_irqsave(&busy_hw->slot->lock, flags);
	claimed = rk_mpp_hw_claim_active_locked(busy_hw,
						active->current_activation, 0,
						RK_MPP_END_START_FAILURE,
						&active_claim);
	spin_unlock_irqrestore(&busy_hw->slot->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, active->current_activation);
	mutex_lock(&busy_hw->run_lock);
	finished =
		rk_mpp_kunit_finish_observed(busy_hw, NULL,
					     &active_claim,
			RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED, 0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&busy_hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&active_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), job1);
	job1->current_activation->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	job1->current_activation->generation = 2;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&busy_hw->slot->active,
						    job1->current_activation));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_scheduler_take_job(srv), job2);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.queued_job_count), 0);
}

static void rk_mpp_explicit_iova_affinity_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_job *job;
	struct rk_mpp_hw *other;
	struct rk_mpp_hw *original;
	struct rk_mpp_hw *rebound;
	struct device *map_dev;
	struct device *other_dev;
	bool released;

	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	job = rk_mpp_kunit_alloc_job(test, session, NULL);
	map_dev = rk_mpp_kunit_device(test, "kunit-map-dev");
	other_dev = rk_mpp_kunit_device(test, "kunit-other-dev");
	other = rk_mpp_kunit_alloc_hw(test, false);
	original = rk_mpp_kunit_alloc_hw(test, false);
	rebound = rk_mpp_kunit_alloc_hw(test, false);

	session->client_type = RK_MPP_DEVICE_RKVENC;
	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->flags = MPP_FLAGS_REG_FD_NO_TRANS;

	other->dev = other_dev;
	rk_mpp_kunit_set_match(other, &rk_mpp_rkvenc2_core);
	other->core_id = 1;
	other->admit.online = true;
	list_add_tail(&other->admit.link, &srv->hw_list);

	original->dev = map_dev;
	rk_mpp_kunit_set_match(original, &rk_mpp_rkvenc2_core);
	original->core_id = 0;
	original->admit.online = true;
	list_add_tail(&original->admit.link, &srv->hw_list);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	session->explicit_map_dev = get_device(map_dev);
	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), 0);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, original);
	released = rk_mpp_activation_release_selected_hw(job->current_activation);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	original->admit.online = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	rebound->dev = map_dev;
	rk_mpp_kunit_set_match(rebound, &rk_mpp_rkvenc2_core);
	rebound->core_id = 2;
	rebound->admit.online = true;
	list_add_tail(&rebound->admit.link, &srv->hw_list);

	KUNIT_EXPECT_EQ(test, rk_mpp_job_select_hw(job), 0);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, rebound);
	released = rk_mpp_activation_release_selected_hw(job->current_activation);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_PTR_EQ(test, job->current_activation->selected_hw, NULL);

	put_device(session->explicit_map_dev);
}

static void rk_mpp_job_queue_current_kunit(struct kunit *test)
{
	struct rk_mpp_hw_match *match;
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;

	match = kunit_kzalloc(test, sizeof(*match), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, match);
	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, session, hw);

	match->type = RK_MPP_DEVICE_RKVDEC;
	session->state_seq = 7;
	rk_mpp_kunit_set_match(hw, match);
	hw->core_id = 0;
	job->session_seq = 6;
	job->client_type = RK_MPP_DEVICE_RKVDEC;
	job->session_initialized = true;

	KUNIT_EXPECT_EQ(test, rk_mpp_job_queue_current_locked(job),
			-ECANCELED);
	KUNIT_EXPECT_TRUE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);

	job->session_seq = session->state_seq;
	KUNIT_EXPECT_EQ(test, rk_mpp_job_queue_current_locked(job), 0);
	KUNIT_EXPECT_FALSE(test, list_empty(&session->active_jobs));
	KUNIT_EXPECT_FALSE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, session->active_job_count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.queued_job_count), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->admit.queued), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);

	list_del_init(&job->session_link);
	list_del_init(&job->sched_link);
}

static struct kunit_case rk_mpp_sched_test_cases[] = {
	KUNIT_CASE(rk_mpp_scheduler_skips_recovery_failed_kunit),
	KUNIT_CASE(rk_mpp_scheduler_session_start_order_kunit),
	KUNIT_CASE(rk_mpp_explicit_iova_affinity_kunit),
	KUNIT_CASE(rk_mpp_job_queue_current_kunit),
	{}
};

static struct kunit_suite rk_mpp_sched_test_suite = {
	.name = "rk_mpp_rewrite_sched",
	.test_cases = rk_mpp_sched_test_cases,
};

kunit_test_suite(rk_mpp_sched_test_suite);
