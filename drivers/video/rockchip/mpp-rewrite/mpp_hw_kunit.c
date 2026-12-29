// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_hw.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_av1_regs.h"
#include "mpp_hw.h"
#include "mpp_power.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_run.h"
#include "mpp_slot.h"

static void rk_mpp_clock_count_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_clock_count(true, -EPROBE_DEFER),
			-EPROBE_DEFER);
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_clock_count(true, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_clock_count(true, 3), 3);
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_clock_count(false, 0), 0);
}

static void rk_mpp_mmio_size_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_validate_mmio_size(0, 0, 0), 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVENC2_MIN_REG_SIZE,
						  0, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVENC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVENC2_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVENC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVENC2_MIN_REG_SIZE),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVDEC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVDEC2_MIN_REG_SIZE - 1),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_mmio_size(RK_MPP_RKVDEC2_MIN_REG_SIZE,
						  1,
						  RK_MPP_RKVDEC2_MIN_REG_SIZE),
			0);
}

static void rk_mpp_hw_id_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(0,
					      RK_MPP_RKVENC2_HW_ID),
			-ENODEV);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(RK_MPP_RKVENC2_HW_ID,
					      RK_MPP_RKVDEC2_HW_ID),
			-ENODEV);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(RK_MPP_RKVENC2_HW_ID,
					      RK_MPP_RKVENC2_HW_ID),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(RK_MPP_RKVDEC2_HW_ID,
					      RK_MPP_RKVDEC2_HW_ID),
			0);
	KUNIT_EXPECT_EQ(test, (u32)RK_MPP_AV1_HW_ID, 0x80019000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(RK_MPP_AV1_HW_ID,
					      RK_MPP_AV1_HW_ID),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_hw_id(RK_MPP_AV1_HW_ID,
					      RK_MPP_RKVDEC2_HW_ID),
			-ENODEV);
}

static void rk_mpp_core_topology_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(false, false, false, 0),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, false, false, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, false, 0),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00000001),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00010000),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00030003),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00040004),
			-EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00010001),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_topology(true, true, true, 0x00020002),
			0);
}

static u32 rk_mpp_kunit_stops;

static int rk_mpp_kunit_stop_every_other_time(struct rk_mpp_hw *hw,
					      struct rk_mpp_job *job)
{
	return ++rk_mpp_kunit_stops % 2 ? -EIO : 0;
}

static u32 rk_mpp_kunit_leaves;

/* Fail before the first stop, that is, once for each time a core goes away. */
static int rk_mpp_kunit_leave(struct rk_mpp_hw *hw, const struct rk_mpp_end *end)
{
	return rk_mpp_kunit_leaves++ % 3 ? 0 : -EIO;
}

static struct rk_mpp_hw *rk_mpp_kunit_no_group(struct rk_mpp_hw *hw)
{
	return NULL;
}

/* Neither unbind nor shutdown goes on while the core may still use memory. */
static void rk_mpp_hw_going_away_kunit(struct kunit *test)
{
	static const struct rk_mpp_backend_ops ops = {
		.stop = rk_mpp_kunit_stop_every_other_time,
	};
	static const struct rk_mpp_group_ops group_ops = {
		.lock = rk_mpp_kunit_no_group,
		.leave = rk_mpp_kunit_leave,
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct platform_device *pdev;
	struct rk_mpp_job *job;
	u32 i;

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	platform_set_drvdata(pdev, hw);
	hw->srv = srv;
	hw->match = &rk_mpp_rkvdec2_core;
	hw->ops = &ops;
	hw->group_ops = &group_ops;
	rk_mpp_kunit_add_power(test, hw, "mpp-going-away");
	list_add_tail(&hw->admit.link, &srv->hw_list);

	rk_mpp_kunit_stops = 0;
	rk_mpp_kunit_leaves = 0;
	for (i = 0; i < 2; i++) {
		hw->admit.online = true;
		hw->admit.failed = false;
		job = rk_mpp_kunit_alloc_job(test, session, hw);
		rk_mpp_hw_get(hw);
		scoped_guard(mutex, &hw->run_lock) {
			KUNIT_ASSERT_EQ(test,
					rk_mpp_hw_install_job(hw, job), 0);
			KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hw), 0);
			rk_mpp_hw_arm_watchdog(hw);
		}

		if (i)
			rk_mpp_hw_driver.remove(pdev);
		else
			rk_mpp_hw_driver.shutdown(pdev);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_leaves, 3 * (i + 1));
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_stops, 2 * (i + 1));
		KUNIT_EXPECT_EQ(test, job->state,
				(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
		KUNIT_EXPECT_EQ(test, job->result, i ? -ENODEV : -ESHUTDOWN);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(hw->admit.online));
		KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
		KUNIT_EXPECT_FALSE(test,
				   delayed_work_pending(&hw->slot->timeout_work));
	}
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->hw_list));
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 0);
}

static int rk_mpp_kunit_stop_ret;

static int rk_mpp_kunit_stop(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	return rk_mpp_kunit_stop_ret;
}

/* Without its coordinator no core can work.  Other cores do not care. */
static void rk_mpp_hw_end_members_kunit(struct kunit *test)
{
	static const struct rk_mpp_backend_ops ops = {
		.stop = rk_mpp_kunit_stop,
	};
	static const char * const names[] = {
		"mpp-member-0", "mpp-member-1", "mpp-offline", "mpp-other",
	};
	const struct rk_mpp_end remove = {
		.reason = RK_MPP_END_REMOVE, .result = -ENODEV,
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *ccu = rk_mpp_kunit_alloc_hw(test, true);
	struct rk_mpp_hw *hws[ARRAY_SIZE(names)];
	struct rk_mpp_job *jobs[ARRAY_SIZE(names)];
	struct rk_mpp_job *queued;
	struct device_node *nodes;
	u32 i;

	nodes = kunit_kcalloc(test, 2, sizeof(*nodes), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nodes);
	/* Unregistering the device prints its node, so make it a complete one. */
	of_node_init(&nodes[0]);
	nodes[0].full_name = "ccu";
	ccu->srv = srv;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvenc2_ccu);
	ccu->dev = rk_mpp_kunit_device(test, "mpp-members-ccu");
	ccu->dev->of_node = &nodes[0];
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hw(test, false);
		hws[i]->srv = srv;
		hws[i]->match = &rk_mpp_rkvenc2_core;
		hws[i]->ops = &ops;
		hws[i]->ccu_node = &nodes[i == 3];
		hws[i]->admit.online = i != 2;
		rk_mpp_kunit_add_power(test, hws[i], names[i]);
		list_add_tail(&hws[i]->admit.link, &srv->hw_list);
		KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hws[i]), 0);
		rk_mpp_hw_get(hws[i]);
		jobs[i] = rk_mpp_kunit_alloc_job(test, session, hws[i]);
		rk_mpp_kunit_run_job(test, hws[i], jobs[i]);
	}
	queued = rk_mpp_kunit_alloc_job(test, session, hws[0]);
	rk_mpp_hw_get(hws[0]);
	rk_mpp_job_get(queued);
	scoped_guard(mutex, &srv->sched_lock) {
		list_add_tail(&queued->sched_link, &srv->queued_jobs);
		atomic_inc(&hws[0]->admit.queued);
		atomic_inc(&srv->counters.queued_job_count);
	}

	/* The jobs of cores that do not stop stay where they are. */
	rk_mpp_kunit_stop_ret = -EIO;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_members(ccu, &remove), -EIO);
	for (i = 0; i < ARRAY_SIZE(hws); i++)
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hws[i], jobs[i]));
	KUNIT_EXPECT_EQ(test, queued->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, queued->result, -ENODEV);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, atomic_read(&hws[0]->admit.queued), 0);

	rk_mpp_kunit_stop_ret = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_members(ccu, &remove), 0);
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_is_idle(hws[i]), i < 2);
		if (i < 2) {
			KUNIT_EXPECT_EQ(test, jobs[i]->result, -ENODEV);
			KUNIT_EXPECT_EQ(test, hws[i]->io.count, 0U);
			KUNIT_EXPECT_EQ(test, refcount_read(&hws[i]->admit.refs), 1);
			continue;
		}
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_abort_active(hws[i], -ENODEV,
							     RK_MPP_END_REMOVE), 0);
	}
}

static struct kunit_case rk_mpp_hw_test_cases[] = {
	KUNIT_CASE(rk_mpp_clock_count_kunit),
	KUNIT_CASE(rk_mpp_mmio_size_kunit),
	KUNIT_CASE(rk_mpp_hw_id_kunit),
	KUNIT_CASE(rk_mpp_core_topology_kunit),
	KUNIT_CASE_SLOW(rk_mpp_hw_going_away_kunit),
	KUNIT_CASE(rk_mpp_hw_end_members_kunit),
	{}
};

static struct kunit_suite rk_mpp_hw_test_suite = {
	.name = "rk_mpp_rewrite_hw",
	.test_cases = rk_mpp_hw_test_cases,
};

kunit_test_suite(rk_mpp_hw_test_suite);
