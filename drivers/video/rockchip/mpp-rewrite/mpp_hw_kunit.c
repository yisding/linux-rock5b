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
#include "mpp_sched.h"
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

static void rk_mpp_kunit_quiesce_aux_irq(struct rk_mpp_hw *hw)
{
}

/* How often the hooks below ran since a core began to go away. */
static u32 rk_mpp_kunit_stops;
static u32 rk_mpp_kunit_leaves;
static u32 rk_mpp_kunit_failing_stops;
static u32 rk_mpp_kunit_failing_leaves;

static int rk_mpp_kunit_stop(struct rk_mpp_hw *hw, struct rk_mpp_job *job)
{
	/* The watchdog expires too late to end this job. */
	mod_delayed_work(system_percpu_wq, &hw->slot->timeout_work, 0);

	return rk_mpp_kunit_stops++ < rk_mpp_kunit_failing_stops ? -EIO : 0;
}

static int rk_mpp_kunit_leave(struct rk_mpp_hw *hw, const struct rk_mpp_end *end)
{
	return rk_mpp_kunit_leaves++ < rk_mpp_kunit_failing_leaves ? -EIO : 0;
}

static void rk_mpp_kunit_slow_timeout(struct work_struct *work)
{
	msleep(50);
}

static struct rk_mpp_hw *rk_mpp_kunit_no_group(struct rk_mpp_hw *hw)
{
	return NULL;
}

/* Neither unbind nor shutdown goes on while the core may still use memory. */
static void rk_mpp_hw_going_away_kunit(struct kunit *test)
{
	static const struct {
		bool unbind;
		u32 failing_leaves;
		u32 failing_stops;
	} ways[] = { { false, 0, 0 }, { false, 1, 1 }, { true, 0, 0 } };
	static const struct rk_mpp_backend_ops ops = {
		.stop = rk_mpp_kunit_stop,
		.quiesce_aux_irq = rk_mpp_kunit_quiesce_aux_irq,
	};
	static const struct rk_mpp_group_ops group_ops = {
		.lock = rk_mpp_kunit_no_group,
		.leave = rk_mpp_kunit_leave,
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	int aux_irq = rk_mpp_kunit_alloc_irq(test);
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
	hw->slot->timeout_work.work.func = rk_mpp_kunit_slow_timeout;
	rk_mpp_kunit_add_power(test, hw, "mpp-going-away");
	rk_mpp_kunit_request_irq(test, hw, irq);
	KUNIT_ASSERT_EQ(test,
			devm_request_irq(hw->dev, aux_irq, rk_mpp_hw_aux_irq, 0,
					 "mpp-kunit-aux", hw), 0);
	hw->irq.aux_line = aux_irq;
	hw->irq.aux_registered = true;
	list_add_tail(&hw->admit.link, &srv->hw_list);

	for (i = 0; i < ARRAY_SIZE(ways); i++) {
		bool unbind = ways[i].unbind;

		rk_mpp_kunit_stops = 0;
		rk_mpp_kunit_leaves = 0;
		rk_mpp_kunit_failing_stops = ways[i].failing_stops;
		rk_mpp_kunit_failing_leaves = ways[i].failing_leaves;
		srv->bound_hw_count = 1;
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

		if (unbind)
			rk_mpp_hw_driver.remove(pdev);
		else
			rk_mpp_hw_driver.shutdown(pdev);
		KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_irq_masked(irq));
		KUNIT_EXPECT_EQ(test, irq_has_action(irq), !unbind);
		KUNIT_EXPECT_EQ(test, irq_has_action(aux_irq), !unbind);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_stops,
				ways[i].failing_stops + 1);
		KUNIT_EXPECT_EQ(test, rk_mpp_kunit_leaves,
				ways[i].failing_leaves + rk_mpp_kunit_stops);
		KUNIT_EXPECT_EQ(test, job->state,
				(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
		KUNIT_EXPECT_EQ(test, job->result, unbind ? -ENODEV : -ESHUTDOWN);
		KUNIT_EXPECT_FALSE(test, READ_ONCE(hw->admit.online));
		KUNIT_EXPECT_EQ(test, srv->bound_hw_count, 0U);
		KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
		KUNIT_EXPECT_EQ(test, work_busy(&hw->slot->timeout_work.work), 0U);
	}
	KUNIT_EXPECT_TRUE(test, list_empty(&srv->hw_list));
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 0);
	/* The last reference completed it, and unbind waited for that. */
	KUNIT_EXPECT_FALSE(test, completion_done(&hw->admit.released));
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->irq.disable_depth), 0);
}

/* Without its coordinator no core can work.  Other cores do not care. */
static void rk_mpp_hw_coordinator_going_away_kunit(struct kunit *test)
{
	static const struct rk_mpp_backend_ops ops = { .stop = rk_mpp_kunit_stop };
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
	struct device_node other_node = {};
	struct platform_device *pdev;
	struct device_node *node;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *other;
	int result;
	u32 pass;
	u32 i;

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	platform_set_drvdata(pdev, ccu);
	ccu->srv = srv;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvenc2_ccu);
	ccu->dev = rk_mpp_kunit_device(test, "mpp-coordinator");
	node = rk_mpp_kunit_add_ccu_node(test, ccu);
	list_add_tail(&ccu->admit.link, &srv->hw_list);
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hw(test, false);
		hws[i]->srv = srv;
		hws[i]->match = &rk_mpp_rkvenc2_core;
		hws[i]->ops = &ops;
		hws[i]->ccu_node = i == 3 ? &other_node : node;
		hws[i]->admit.online = i != 2;
		rk_mpp_kunit_add_power(test, hws[i], names[i]);
		list_add_tail(&hws[i]->admit.link, &srv->hw_list);
	}

	other = rk_mpp_kunit_queue_job(test, session, hws[3]);
	rk_mpp_kunit_failing_stops = 2;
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
		KUNIT_EXPECT_TRUE(test, list_is_singular(&srv->queued_jobs));
		KUNIT_EXPECT_EQ(test, other->result, -EINPROGRESS);
		KUNIT_EXPECT_EQ(test, atomic_read(&hws[0]->admit.queued), 0);
		for (i = 0; i < 2; i++) {
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hws[i]));
			KUNIT_EXPECT_EQ(test, jobs[i]->result, result);
			KUNIT_EXPECT_EQ(test, hws[i]->io.count, 0U);
			KUNIT_EXPECT_EQ(test, refcount_read(&hws[i]->admit.refs), 1);
			/* A start that comes this late must not get through. */
			scoped_guard(mutex, &hws[i]->run_lock)
				KUNIT_EXPECT_EQ(test,
						rk_mpp_hw_install_job(hws[i], queued),
						-ENODEV);
		}
		for (; i < ARRAY_SIZE(hws); i++)
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hws[i], jobs[i]));
	}
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_dequeue(other));
	for (i = 2; i < ARRAY_SIZE(hws); i++)
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(hws[i], &end), 0);
}

static int rk_mpp_kunit_runtime_suspend(struct device *dev)
{
	return -EAGAIN;
}

/* Suspend must refuse with @error, and the core goes on as before. */
static void rk_mpp_kunit_expect_awake(struct kunit *test, struct rk_mpp_hw *hw,
				      int error)
{
	const struct dev_pm_ops *pm = rk_mpp_hw_driver.driver.pm;
	struct rk_mpp_service *srv = hw->srv;
	u64 stamp = srv->sched_scan_stamp;

	KUNIT_EXPECT_EQ(test, pm->suspend(hw->dev), error);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, srv->bound_hw_count, 1U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_irq_masked(hw->irq.line));
	/* Meanwhile, no job could start. */
	flush_work(&srv->sched_work);
	KUNIT_EXPECT_NE(test, srv->sched_scan_stamp, stamp);
}

static void rk_mpp_kunit_late_fault(struct work_struct *work)
{
	struct rk_mpp_slot *slot = container_of(work, struct rk_mpp_slot, fault_work);

	msleep(20);
	guard(raw_spinlock_irq)(&slot->lock);
	slot->fault_pending = true;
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

	if (!pm)
		kunit_skip(test, "no system sleep in this kernel");
	hw->srv = srv;
	hw->admit.online = true;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvenc2_core);
	rk_mpp_kunit_add_power(test, hw, "mpp-sleep");
	rk_mpp_kunit_request_irq(test, hw, irq);
	dev_set_drvdata(hw->dev, hw);
	list_add_tail(&hw->admit.link, &srv->hw_list);
	scoped_guard(mutex, &srv->hw_lock)
		rk_mpp_refresh_hw_support_locked(srv);

	job = rk_mpp_kunit_alloc_job(test, rk_mpp_kunit_alloc_session(test, srv),
				     hw);
	rk_mpp_kunit_run_job(test, hw, job);
	rk_mpp_kunit_expect_awake(test, hw, -EBUSY);
	rk_mpp_kunit_drop_job(test, hw, job);
	atomic_inc(&hw->admit.queued);
	rk_mpp_kunit_expect_awake(test, hw, -EBUSY);
	atomic_dec(&hw->admit.queued);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hw), 0);
	rk_mpp_kunit_expect_awake(test, hw, -EBUSY);
	rk_mpp_hw_power_off(hw);

	/* A fault that is reported when the core has been found idle already. */
	INIT_WORK(&hw->slot->fault_work, rk_mpp_kunit_late_fault);
	schedule_work(&hw->slot->fault_work);
	rk_mpp_kunit_expect_awake(test, hw, -EBUSY);
	hw->slot->fault_pending = false;

	/* The IOMMU driver does not know this device. */
	hw->iommu.provider = RK_MPP_IOMMU_ROCKCHIP;
	rk_mpp_kunit_expect_awake(test, hw, -ENODEV);
	hw->iommu.provider = RK_MPP_IOMMU_NONE;

	/* The power domain does not want to. */
	KUNIT_ASSERT_EQ(test, pm_runtime_resume_and_get(hw->dev), 0);
	hw->dev->pm_domain = &domain;
	rk_mpp_kunit_expect_awake(test, hw, -EAGAIN);
	hw->dev->pm_domain = NULL;
	pm_runtime_put_noidle(hw->dev);

	KUNIT_EXPECT_EQ(test, pm->suspend(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, schedule_work(&srv->sched_work));
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_irq_masked(irq));
	KUNIT_EXPECT_EQ(test, pm->resume(hw->dev), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_EQ(test, srv->bound_hw_count, 1U);
	KUNIT_EXPECT_FALSE(test, rk_mpp_kunit_irq_masked(irq));

	/* A core that could not be used before cannot be used after it. */
	rk_mpp_hw_fail(hw, -EIO);
	KUNIT_EXPECT_EQ(test, srv->bound_hw_count, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->irq.disable_depth), 1);
	KUNIT_EXPECT_EQ(test, pm->suspend(hw->dev), 0);
	KUNIT_EXPECT_EQ(test, pm->resume(hw->dev), 0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_usable(hw));
	KUNIT_EXPECT_TRUE(test, rk_mpp_kunit_irq_masked(irq));
	KUNIT_EXPECT_EQ(test, atomic_read(&hw->irq.disable_depth), 1);
}

struct rk_mpp_kunit_nap {
	struct dev_pm_domain domain;
	struct work_struct work;
	struct device *dev;
	bool requested;
	int ret;
};

static void rk_mpp_kunit_nap_work(struct work_struct *work)
{
	struct rk_mpp_kunit_nap *nap = container_of(work, struct rk_mpp_kunit_nap,
						    work);

	nap->ret = rk_mpp_hw_driver.driver.pm->suspend(nap->dev);
}

/* The system goes to sleep while the core wakes up for its first job. */
static int rk_mpp_kunit_nap_resume(struct device *dev)
{
	struct rk_mpp_kunit_nap *nap = container_of(dev->pm_domain,
						    struct rk_mpp_kunit_nap,
						    domain);

	if (!nap->requested) {
		nap->requested = true;
		schedule_work(&nap->work);
		msleep(30);
	}

	return 0;
}

static int rk_mpp_kunit_nap_suspend(struct device *dev)
{
	return 0;
}

static int rk_mpp_kunit_nap_start(struct rk_mpp_hw *hw, struct rk_mpp_job *job,
				  struct rk_mpp_hw *group)
{
	return rk_mpp_job_power_on(hw, job) ?: rk_mpp_hw_install_job(hw, job);
}

/* No job is lost when a core, or another one, goes to sleep. */
static void rk_mpp_hw_sleep_during_start_kunit(struct kunit *test)
{
	static const struct rk_mpp_backend_ops ops = {
		.start = rk_mpp_kunit_nap_start,
		.stop = rk_mpp_kunit_stop,
	};
	const struct rk_mpp_end end = { .reason = RK_MPP_END_REMOVE };
	const struct dev_pm_ops *pm = rk_mpp_hw_driver.driver.pm;
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hws[2];
	struct rk_mpp_kunit_nap *nap;
	struct rk_mpp_job *job;
	u32 i;

	if (!pm)
		kunit_skip(test, "no system sleep in this kernel");
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hw(test, false);
		hws[i]->srv = srv;
		hws[i]->core_id = i;
		hws[i]->admit.online = true;
		rk_mpp_kunit_set_match(hws[i], &rk_mpp_rkvenc2_core);
		hws[i]->ops = &ops;
		rk_mpp_kunit_add_power(test, hws[i], i ? "mpp-nap1" : "mpp-nap0");
		dev_set_drvdata(hws[i]->dev, hws[i]);
		list_add_tail(&hws[i]->admit.link, &srv->hw_list);
	}
	nap = kunit_kzalloc(test, sizeof(*nap), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, nap);
	nap->domain.ops.runtime_resume = rk_mpp_kunit_nap_resume;
	nap->domain.ops.runtime_suspend = rk_mpp_kunit_nap_suspend;
	INIT_WORK(&nap->work, rk_mpp_kunit_nap_work);
	nap->dev = hws[0]->dev;
	hws[0]->dev->pm_domain = &nap->domain;

	/* The job is not in the queue any more, and not on the core yet. */
	job = rk_mpp_kunit_queue_job(test, session, hws[0]);
	schedule_work(&srv->sched_work);
	flush_work(&srv->sched_work);
	flush_work(&nap->work);
	KUNIT_EXPECT_TRUE(test, nap->requested);
	KUNIT_EXPECT_EQ(test, nap->ret, -EBUSY);
	KUNIT_EXPECT_EQ(test, job->result, -EINPROGRESS);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hws[0], job));
	rk_mpp_hw_end_job(hws[0], &end);

	/* The other core sleeps already: a job has to wait for it. */
	KUNIT_EXPECT_EQ(test, pm->suspend(hws[1]->dev), 0);
	job = rk_mpp_kunit_queue_job(test, session, hws[0]);
	schedule_work(&srv->sched_work);
	flush_work(&srv->sched_work);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hws[0]));
	KUNIT_EXPECT_EQ(test, atomic_read(&hws[0]->admit.queued), 1);
	KUNIT_EXPECT_EQ(test, pm->resume(hws[1]->dev), 0);
	flush_work(&srv->sched_work);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hws[0], job));
	rk_mpp_hw_end_job(hws[0], &end);
	hws[0]->dev->pm_domain = NULL;
}

static struct kunit_case rk_mpp_hw_test_cases[] = {
	KUNIT_CASE(rk_mpp_clock_count_kunit),
	KUNIT_CASE(rk_mpp_mmio_size_kunit),
	KUNIT_CASE(rk_mpp_hw_id_kunit),
	KUNIT_CASE(rk_mpp_core_topology_kunit),
	KUNIT_CASE_SLOW(rk_mpp_hw_going_away_kunit),
	KUNIT_CASE_SLOW(rk_mpp_hw_coordinator_going_away_kunit),
	KUNIT_CASE(rk_mpp_hw_sleep_kunit),
	KUNIT_CASE(rk_mpp_hw_sleep_during_start_kunit),
	{}
};

static struct kunit_suite rk_mpp_hw_test_suite = {
	.name = "rk_mpp_rewrite_hw",
	.test_cases = rk_mpp_hw_test_cases,
};

kunit_test_suite(rk_mpp_hw_test_suite);
