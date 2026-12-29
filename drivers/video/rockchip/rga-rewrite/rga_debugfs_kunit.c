// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_debug_event_ring_kunit(struct kunit *test)
{
	struct rk_rga_service *rga;
	u32 i;

	rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, rga);
	rga->debug_events = kunit_kcalloc(test, RK_RGA_DEBUG_EVENT_COUNT,
					  sizeof(*rga->debug_events),
					  GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, rga->debug_events);

	/* The default mask records rejections and terminal/rerouted jobs. */
	rk_rga_debug_record(rga, RK_RGA_DEBUG_REJECT_VALIDATE, NULL, 3,
			    -EOPNOTSUPP, -EINVAL, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count, 1U);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].result, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].rga3_result, -EINVAL);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].rga2_result, -EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].task_index, 3U);
	KUNIT_EXPECT_EQ(test, rga->debug_events[0].seq, 1ULL);

	rk_rga_debug_record(rga, RK_RGA_DEBUG_JOB_FAIL, NULL, 0, -EIO, 0, 0);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count, 2U);

	rga->debug_trace_mask |= RK_RGA_DEBUG_TRACE_JOB;
	rk_rga_debug_record(rga, RK_RGA_DEBUG_JOB_FAIL, NULL, 0, -EIO, 0, 0);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count, 3U);

	/* A full ring wraps and keeps the newest entries. */
	for (i = 0; i < RK_RGA_DEBUG_EVENT_COUNT; i++)
		rk_rga_debug_record(rga, RK_RGA_DEBUG_REJECT_CONFIG, NULL, i,
				    -EINVAL, 0, 0);
	KUNIT_EXPECT_EQ(test, rga->debug_event_count,
			(u32)RK_RGA_DEBUG_EVENT_COUNT);
	KUNIT_EXPECT_EQ(test, rga->debug_event_next_seq,
			(u64)RK_RGA_DEBUG_EVENT_COUNT + 3);

	/* A NULL ring is tolerated rather than dereferenced. */
	rga->debug_events = NULL;
	rk_rga_debug_record(rga, RK_RGA_DEBUG_REJECT_CONFIG, NULL, 0, -EINVAL,
			    0, 0);
}

static void rk_rga_atomic64_max_kunit(struct kunit *test)
{
	atomic64_t max = ATOMIC64_INIT(0);

	rk_rga_atomic64_max(&max, 7);
	rk_rga_atomic64_max(&max, 3);
	KUNIT_EXPECT_EQ(test, atomic64_read(&max), 7LL);
	rk_rga_atomic64_max(&max, 9);
	KUNIT_EXPECT_EQ(test, atomic64_read(&max), 9LL);
}

static struct kunit_case rk_rga_debugfs_test_cases[] = {
	KUNIT_CASE(rk_rga_debug_event_ring_kunit),
	KUNIT_CASE(rk_rga_atomic64_max_kunit),
	{ }
};

static struct kunit_suite rk_rga_debugfs_test_suite = {
	.name = "rk_rga_rewrite_debugfs",
	.test_cases = rk_rga_debugfs_test_cases,
};

kunit_test_suite(rk_rga_debugfs_test_suite);
