// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_hw.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_av1_regs.h"
#include "mpp_hw.h"
#include "mpp_power.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_regs.h"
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

/* Neither unbind nor shutdown goes on while the core may still use memory. */
static void rk_mpp_hw_going_away_kunit(struct kunit *test)
{
	static const struct rk_mpp_backend_ops ops = {
		.stop = rk_mpp_kunit_stop_every_other_time,
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct platform_device *pdev;
	struct rk_mpp_job *job;
	u64 generation;
	u32 i;

	pdev = kunit_kzalloc(test, sizeof(*pdev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, pdev);
	platform_set_drvdata(pdev, hw);
	hw->srv = srv;
	hw->match = &rk_mpp_rkvdec2_core;
	hw->ops = &ops;
	rk_mpp_kunit_add_power(test, hw, "mpp-going-away");
	list_add_tail(&hw->admit.link, &srv->hw_list);

	rk_mpp_kunit_stops = 0;
	for (i = 0; i < 2; i++) {
		hw->admit.online = true;
		hw->admit.failed = false;
		job = rk_mpp_kunit_alloc_job(test, session, hw);
		rk_mpp_hw_get(hw);
		scoped_guard(mutex, &hw->run_lock) {
			KUNIT_ASSERT_EQ(test,
					rk_mpp_hw_install_job(hw, job, &generation), 0);
			KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hw), 0);
			rk_mpp_hw_arm_watchdog(hw);
		}

		if (i)
			rk_mpp_hw_driver.remove(pdev);
		else
			rk_mpp_hw_driver.shutdown(pdev);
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

static struct kunit_case rk_mpp_hw_test_cases[] = {
	KUNIT_CASE(rk_mpp_clock_count_kunit),
	KUNIT_CASE(rk_mpp_mmio_size_kunit),
	KUNIT_CASE(rk_mpp_hw_id_kunit),
	KUNIT_CASE(rk_mpp_core_topology_kunit),
	KUNIT_CASE_SLOW(rk_mpp_hw_going_away_kunit),
	{}
};

static struct kunit_suite rk_mpp_hw_test_suite = {
	.name = "rk_mpp_rewrite_hw",
	.test_cases = rk_mpp_hw_test_cases,
};

kunit_test_suite(rk_mpp_hw_test_suite);
