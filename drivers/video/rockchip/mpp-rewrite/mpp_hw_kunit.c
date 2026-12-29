// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_hw.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_av1_regs.h"
#include "mpp_hw.h"
#include "mpp_irq.h"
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

static void rk_mpp_kunit_free_irq(void *data)
{
	irq_free_desc((unsigned long)data);
}

/* An interrupt line that nobody raises.  Get it before the device that uses it. */
static int rk_mpp_kunit_alloc_irq(struct kunit *test)
{
	int irq = irq_alloc_desc(NUMA_NO_NODE);

	KUNIT_ASSERT_GT(test, irq, 0);
	KUNIT_ASSERT_EQ(test,
			kunit_add_action_or_reset(test, rk_mpp_kunit_free_irq,
						  (void *)(unsigned long)irq), 0);
	irq_set_chip_and_handler(irq, &dummy_irq_chip, handle_simple_irq);

	return irq;
}

static void rk_mpp_kunit_request_irq(struct kunit *test, struct rk_mpp_hw *hw,
				     int irq)
{
	KUNIT_ASSERT_EQ(test,
			devm_request_threaded_irq(hw->dev, irq, rk_mpp_hw_irq,
						  rk_mpp_hw_irq_thread,
						  IRQF_ONESHOT, "mpp-kunit", hw), 0);
	hw->irq.line = irq;
	hw->irq.registered = true;
}

static bool rk_mpp_kunit_irq_masked(int irq)
{
	return irqd_irq_disabled(irq_get_irq_data(irq));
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
	int irq = rk_mpp_kunit_alloc_irq(test);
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
	rk_mpp_kunit_request_irq(test, hw, irq);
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
		KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_irq_masked(irq));
		KUNIT_EXPECT_EQ(test, irq_has_action(irq), !i);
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
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->irq.disable_depth), 0);
}

static int rk_mpp_kunit_stop_from_third_on(struct rk_mpp_hw *hw,
					   struct rk_mpp_job *job)
{
	return rk_mpp_kunit_stops++ < 2 ? -EIO : 0;
}

/* Without its coordinator no core can work.  Other cores do not care. */
static void rk_mpp_hw_coordinator_going_away_kunit(struct kunit *test)
{
	static const struct rk_mpp_backend_ops ops = {
		.stop = rk_mpp_kunit_stop_from_third_on,
	};
	static const char * const names[] = {
		"mpp-core-0", "mpp-core-1", "mpp-offline", "mpp-other",
	};
	const struct rk_mpp_end end = {
		.reason = RK_MPP_END_REMOVE, .result = -EIO,
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *ccu = rk_mpp_kunit_alloc_hw(test, true);
	struct rk_mpp_hw *hws[ARRAY_SIZE(names)];
	struct rk_mpp_job *jobs[ARRAY_SIZE(names)];
	struct platform_device *pdev;
	struct device_node *nodes;
	struct rk_mpp_job *queued;
	int result;
	u32 pass;
	u32 i;

	nodes = kunit_kcalloc(test, 2, sizeof(*nodes), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nodes);
	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	platform_set_drvdata(pdev, ccu);
	/* Unregistering the device prints its node, so make it a complete one. */
	of_node_init(&nodes[0]);
	nodes[0].full_name = "ccu";
	ccu->srv = srv;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvenc2_ccu);
	ccu->dev = rk_mpp_kunit_device(test, "mpp-coordinator");
	ccu->dev->of_node = &nodes[0];
	list_add_tail(&ccu->admit.link, &srv->hw_list);
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hw(test, false);
		hws[i]->srv = srv;
		hws[i]->match = &rk_mpp_rkvenc2_core;
		hws[i]->ops = &ops;
		hws[i]->ccu_node = &nodes[i == 3];
		hws[i]->admit.online = i != 2;
		rk_mpp_kunit_add_power(test, hws[i], names[i]);
		list_add_tail(&hws[i]->admit.link, &srv->hw_list);
	}

	for (pass = 0; pass < 2; pass++) {
		ccu->admit.online = true;
		rk_mpp_kunit_stops = 0;
		for (i = 0; i < ARRAY_SIZE(hws); i++) {
			hws[i]->admit.failed = false;
			if (!rk_mpp_hw_is_idle(hws[i]))
				continue;
			KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hws[i]), 0);
			rk_mpp_hw_get(hws[i]);
			jobs[i] = rk_mpp_kunit_alloc_job(test, session, hws[i]);
			rk_mpp_kunit_run_job(test, hws[i], jobs[i]);
		}
		queued = rk_mpp_kunit_queue_job(test, session, hws[0]);

		if (pass)
			rk_mpp_hw_driver.remove(pdev);
		else
			rk_mpp_hw_driver.shutdown(pdev);
		/* One core that does not stop is no reason to spare the other. */
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_stops, 4U);
		result = pass ? -ENODEV : -ESHUTDOWN;
		KUNIT_EXPECT_EQ(test, queued->state,
				(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
		KUNIT_EXPECT_EQ(test, queued->result, result);
		KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
		KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
		KUNIT_EXPECT_EQ(test, atomic_read(&hws[0]->admit.queued), 0);
		for (i = 0; i < 2; i++) {
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hws[i]));
			KUNIT_EXPECT_EQ(test, jobs[i]->result, result);
			KUNIT_EXPECT_EQ(test, hws[i]->io.count, 0U);
			KUNIT_EXPECT_EQ(test, refcount_read(&hws[i]->admit.refs), 1);
		}
		for (; i < ARRAY_SIZE(hws); i++)
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hws[i], jobs[i]));
	}
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 0);
	for (i = 2; i < ARRAY_SIZE(hws); i++)
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hws[i], &end), 0);
}

static int rk_mpp_kunit_runtime_suspend_ret;

static int rk_mpp_kunit_runtime_suspend(struct device *dev)
{
	return rk_mpp_kunit_runtime_suspend_ret;
}

/* Suspend only takes a core that has nothing to do, and gives it back. */
static void rk_mpp_hw_sleep_kunit(struct kunit *test)
{
	struct dev_pm_domain domain = {
		.ops = { .runtime_suspend = rk_mpp_kunit_runtime_suspend },
	};
	const struct dev_pm_ops *pm = rk_mpp_hw_driver.driver.pm;
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	int irq = rk_mpp_kunit_alloc_irq(test);
	struct rk_mpp_job *job;
	int ret;

	if (!pm)
		kunit_skip(test, "no system sleep in this kernel");
	hw->srv = srv;
	hw->admit.online = true;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvenc2_core);
	rk_mpp_kunit_add_power(test, hw, "mpp-sleep");
	rk_mpp_kunit_request_irq(test, hw, irq);
	dev_set_drvdata(hw->dev, hw);
	list_add_tail(&hw->admit.link, &srv->hw_list);

	job = rk_mpp_kunit_alloc_job(test, rk_mpp_kunit_alloc_session(test, srv),
				     hw);
	rk_mpp_kunit_run_job(test, hw, job);
	KUNIT_EXPECT_EQ(test, pm->suspend(hw->dev), -EBUSY);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, srv->bound_hw_count, 1U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_irq_masked(irq));
	rk_mpp_kunit_drop_job(test, hw, job);

	KUNIT_EXPECT_EQ(test, pm->suspend(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, srv->bound_hw_count, 0U);
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_irq_masked(irq));
	KUNIT_EXPECT_EQ(test, pm->resume(hw->dev), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, srv->bound_hw_count, 1U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_irq_masked(irq));

	/* The power domain does not want to. */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(hw->dev), 0);
	hw->dev->pm_domain = &domain;
	rk_mpp_kunit_runtime_suspend_ret = -EAGAIN;
	ret = pm->suspend(hw->dev);
	hw->dev->pm_domain = NULL;
	pm_runtime_put_noidle(hw->dev);
	KUNIT_EXPECT_EQ(test, ret, -EAGAIN);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_irq_masked(irq));

	/* A core that could not be used before cannot be used after it. */
	hw->admit.online = false;
	KUNIT_EXPECT_EQ(test, pm->suspend(hw->dev), 0);
	KUNIT_EXPECT_EQ(test, pm->resume(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, READ_ONCE(hw->admit.online));
	hw->admit.online = true;
	rk_mpp_hw_fail(hw, -EIO);
	KUNIT_EXPECT_EQ(test, pm->suspend(hw->dev), 0);
	KUNIT_EXPECT_EQ(test, pm->resume(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_irq_masked(irq));
}

static struct kunit_case rk_mpp_hw_test_cases[] = {
	KUNIT_CASE(rk_mpp_clock_count_kunit),
	KUNIT_CASE(rk_mpp_mmio_size_kunit),
	KUNIT_CASE(rk_mpp_hw_id_kunit),
	KUNIT_CASE(rk_mpp_core_topology_kunit),
	KUNIT_CASE_SLOW(rk_mpp_hw_going_away_kunit),
	KUNIT_CASE_SLOW(rk_mpp_hw_coordinator_going_away_kunit),
	KUNIT_CASE(rk_mpp_hw_sleep_kunit),
	{}
};

static struct kunit_suite rk_mpp_hw_test_suite = {
	.name = "rk_mpp_rewrite_hw",
	.test_cases = rk_mpp_hw_test_cases,
};

kunit_test_suite(rk_mpp_hw_test_suite);
