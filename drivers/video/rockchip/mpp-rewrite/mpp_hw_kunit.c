// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_hw.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_av1_regs.h"
#include "mpp_hw.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_rkvenc2_regs.h"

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

static struct kunit_case rk_mpp_hw_test_cases[] = {
	KUNIT_CASE(rk_mpp_clock_count_kunit),
	KUNIT_CASE(rk_mpp_mmio_size_kunit),
	KUNIT_CASE(rk_mpp_hw_id_kunit),
	KUNIT_CASE(rk_mpp_core_topology_kunit),
	{}
};

static struct kunit_suite rk_mpp_hw_test_suite = {
	.name = "rk_mpp_rewrite_hw",
	.test_cases = rk_mpp_hw_test_cases,
};

kunit_test_suite(rk_mpp_hw_test_suite);
