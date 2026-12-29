// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_debug.c. */

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_debug.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvenc2.h"

static void rk_mpp_core_counter_kunit(struct kunit *test)
{
	atomic_t counters[RK_MPP_DEBUG_CLIENT_COUNT]
			 [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t counters_ns[RK_MPP_DEBUG_CLIENT_COUNT]
			      [RK_MPP_CORE_COUNTER_COUNT];
	atomic64_t max_ns[RK_MPP_DEBUG_CLIENT_COUNT]
			 [RK_MPP_CORE_COUNTER_COUNT];
	struct rk_mpp_hw *hw;
	u32 client;
	u32 i;

	hw = rk_mpp_kunit_alloc_hw(test, false);
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvenc2_core);
	hw->core_id = 1;
	for (client = 0; client < RK_MPP_DEBUG_CLIENT_COUNT; client++) {
		for (i = 0; i < RK_MPP_CORE_COUNTER_COUNT; i++) {
			atomic_set(&counters[client][i], 0);
			atomic64_set(&counters_ns[client][i], 0);
			atomic64_set(&max_ns[client][i], 0);
		}
	}

	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), 1);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 100, false);
	rk_mpp_count_core_ns(max_ns, hw, 7, true);
	rk_mpp_count_core_ns(max_ns, hw, 3, true);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&counters[RK_MPP_DEBUG_CLIENT_RKVENC][1]),
			1);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&counters_ns
				      [RK_MPP_DEBUG_CLIENT_RKVENC][1]),
			100LL);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&max_ns[RK_MPP_DEBUG_CLIENT_RKVENC][1]),
			7LL);

	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	hw->core_id = 2;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), 2);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 50, false);
	rk_mpp_count_core_ns(max_ns, hw, 9, true);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&counters[RK_MPP_DEBUG_CLIENT_RKVDEC][2]),
			1);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&counters_ns
				      [RK_MPP_DEBUG_CLIENT_RKVDEC][2]),
			50LL);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&max_ns[RK_MPP_DEBUG_CLIENT_RKVDEC][2]),
			9LL);

	rk_mpp_kunit_set_match(hw, &rk_mpp_av1_core);
	hw->core_id = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), 0);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 25, false);
	KUNIT_EXPECT_EQ(test,
			atomic_read(&counters[RK_MPP_DEBUG_CLIENT_AV1][0]), 1);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&counters_ns
				      [RK_MPP_DEBUG_CLIENT_AV1][0]),
			25LL);

	hw->core_id = RK_MPP_CORE_COUNTER_COUNT;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), -EINVAL);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 1000, false);

	hw->core_id = -1;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), -EINVAL);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 1000, false);

	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvenc2_ccu);
	hw->core_id = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_counter_index(hw), -EINVAL);
	rk_mpp_count_core(counters, hw);
	rk_mpp_count_core_ns(counters_ns, hw, 1000, false);
}

static void rk_mpp_debug_event_ring_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_debug_event event = {
		.type = RK_MPP_DEBUG_QUEUED,
	};
	u32 i;

	srv = kunit_kzalloc(test, sizeof(*srv), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv);
	srv->debug_events = kunit_kcalloc(test, RK_MPP_DEBUG_EVENT_COUNT,
					  sizeof(*srv->debug_events), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, srv->debug_events);
	raw_spin_lock_init(&srv->debug_lock);
	for (i = 0; i < RK_MPP_DEBUG_EVENT_COUNT + 1; i++) {
		event.job_id = i + 1;
		rk_mpp_debug_ring_push(srv, &event);
	}

	KUNIT_EXPECT_EQ(test, srv->debug_event_count,
			(u32)RK_MPP_DEBUG_EVENT_COUNT);
	KUNIT_EXPECT_EQ(test, srv->debug_event_head, 1U);
	KUNIT_EXPECT_EQ(test, srv->debug_event_next_seq,
			(u64)RK_MPP_DEBUG_EVENT_COUNT + 1);
	KUNIT_EXPECT_EQ(test, srv->debug_events[0].job_id,
			(u32)RK_MPP_DEBUG_EVENT_COUNT + 1);
	KUNIT_EXPECT_EQ(test, srv->debug_events[1].job_id, 2U);
}

static struct kunit_case rk_mpp_debug_test_cases[] = {
	KUNIT_CASE(rk_mpp_core_counter_kunit),
	KUNIT_CASE(rk_mpp_debug_event_ring_kunit),
	{}
};

static struct kunit_suite rk_mpp_debug_test_suite = {
	.name = "rk_mpp_rewrite_debug",
	.test_cases = rk_mpp_debug_test_cases,
};

kunit_test_suite(rk_mpp_debug_test_suite);
