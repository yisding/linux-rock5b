// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_debug.c and mpp_debugfs.c. */

#include "mpp.h"
#include "mpp_av1.h"
#include "mpp_debug.h"
#include "mpp_debugfs.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_dchs.h"
#include "mpp_rkvenc2_regs.h"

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

/* Scripts read this file, so its lines are not only for people. */
static void rk_mpp_debug_state_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct mutex *locks[] = {
		&srv->hw_lock, &srv->sched_lock, &srv->rkvenc_dchs_lock,
	};
	struct seq_file s = { .private = srv, .size = SZ_8K };
	struct rk_mpp_job *running;
	struct rk_mpp_job *queued;
	struct device_node node;
	char *expected;
	u32 i;

	s.buf = kunit_kzalloc(test, s.size, GFP_KERNEL);
	expected = kunit_kzalloc(test, SZ_1K, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s.buf);
	KUNIT_ASSERT_NOT_NULL(test, expected);
	session->id = 11;
	hw->srv = srv;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvenc2_core);
	rk_mpp_kunit_add_power(test, hw, "mpp-state");
	hw->ccu_node = &node;
	hw->core_id = 1;
	hw->admit.online = true;
	hw->io.irq_status = 0x40;
	list_add_tail(&hw->admit.link, &srv->hw_list);

	running = rk_mpp_kunit_alloc_job(test, session, hw);
	running->id = 100;
	running->client_type = RK_MPP_DEVICE_RKVENC;
	running->reg_image.reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	running->reg_image.regs = kunit_kcalloc(test, running->reg_image.reg_words,
						sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, running->reg_image.regs);
	rk_mpp_kunit_run_job(test, hw, running);
	scoped_guard(mutex, &srv->rkvenc_dchs_lock)
		KUNIT_ASSERT_EQ(test, rk_mpp_rkvenc2_dchs_patch(running), 0);
	queued = rk_mpp_kunit_queue_job(test, session, hw);
	queued->id = 101;
	queued->client_type = RK_MPP_DEVICE_RKVENC;
	queued->req_cnt = 3;
	queued->reg_image.reg_words = 7;
	queued->flags = 0x20;

	KUNIT_ASSERT_EQ(test, rk_mpp_debug_state_show(&s, NULL), 0);
	KUNIT_ASSERT_LT(test, s.count, s.size);
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, "\nrecent_events=0 next_event_seq=0\n"
						  "\n# counters\nioctl_count=0\n"));
	KUNIT_EXPECT_NOT_NULL(test, strstr(s.buf, "\nqueued_job_count=1\n"));
	scnprintf(expected, SZ_1K,
		  "av1_vcd_to_afbc_observed_max_ns=0\n"
		  "\n# hardware: device hw core online recovery_failed pm_active refs queued irq active_session active_job active_client active_ms ccu_mode\n"
		  "%s rkvenc2 1 1 0 0 2 1 0x40 11 100 16 0 none\n"
		  "\n# queue: device core session job client requests registers flags canceled queued_ms\n"
		  "%s 1 11 101 16 3 7 0x20 0 0\n"
		  "\n# dchs: core active session job value\n"
		  "0 0 0 0 0x0\n1 1 11 100 0xb00000010\n2 0 0 0 0x0\n3 0 0 0 0x0\n",
		  dev_name(hw->dev), dev_name(hw->dev));
	KUNIT_EXPECT_STREQ(test, strstr(s.buf, "av1_vcd_to_afbc_observed_max_ns="),
			   expected);

	/* It does not wait for a driver that is stuck. */
	for (i = 0; i < ARRAY_SIZE(locks); i++) {
		guard(mutex)(locks[i]);
		KUNIT_EXPECT_EQ(test, rk_mpp_debug_state_show(&s, NULL), -EBUSY);
	}
}

static struct kunit_case rk_mpp_debug_test_cases[] = {
	KUNIT_CASE(rk_mpp_core_counter_kunit),
	KUNIT_CASE(rk_mpp_debug_event_ring_kunit),
	KUNIT_CASE(rk_mpp_debug_state_kunit),
	{}
};

static struct kunit_suite rk_mpp_debug_test_suite = {
	.name = "rk_mpp_rewrite_debug",
	.test_cases = rk_mpp_debug_test_cases,
};

kunit_test_suite(rk_mpp_debug_test_suite);
