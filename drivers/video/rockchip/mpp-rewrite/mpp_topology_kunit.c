// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_topology.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvenc2.h"
#include "mpp_topology.h"

static void rk_mpp_core_identity_kunit(struct kunit *test)
{
	static struct device_node ccu0;
	static struct device_node ccu1;
	struct rk_mpp_hw_match enc_match = {
		.type = RK_MPP_DEVICE_RKVENC,
	};
	struct rk_mpp_hw_match dec_match = {
		.type = RK_MPP_DEVICE_RKVDEC,
		.requires_core_mask = true,
	};
	struct rk_mpp_hw_match av1_match = {
		.type = RK_MPP_DEVICE_AV1DEC,
	};
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *enc0;
	struct rk_mpp_hw *enc2;
	struct rk_mpp_hw *dec0;
	struct rk_mpp_hw *av1;
	int id;
	int i;

	srv = rk_mpp_kunit_alloc_service(test);
	enc0 = rk_mpp_kunit_alloc_hw(test, false);
	enc2 = rk_mpp_kunit_alloc_hw(test, false);
	dec0 = rk_mpp_kunit_alloc_hw(test, false);

	rk_mpp_kunit_set_match(enc0, &enc_match);
	enc0->core_id = 0;
	rk_mpp_kunit_set_match(enc2, &enc_match);
	enc2->core_id = 2;
	rk_mpp_kunit_set_match(dec0, &dec_match);
	dec0->ccu_node = &ccu0;
	dec0->core_id = 0;
	dec0->core_mask = 0x00010001;
	list_add_tail(&enc0->admit.link, &srv->hw_list);
	list_add_tail(&enc2->admit.link, &srv->hw_list);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match, -ENODEV),
			1);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match, 2),
			-EEXIST);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match,
						    RK_MPP_CORE_COUNTER_COUNT),
			-ERANGE);

	list_add_tail(&dec0->admit.link, &srv->hw_list);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_alloc_core_id_locked(srv, &enc_match, 1), 1);
	/* Each kind has numbers of its own, and no more than there are. */
	for (i = 0; i <= RK_MPP_CORE_COUNTER_COUNT; i++) {
		av1 = rk_mpp_kunit_alloc_hw(test, false);
		rk_mpp_kunit_set_match(av1, &av1_match);
		id = rk_mpp_alloc_core_id_locked(srv, &av1_match, -ENODEV);
		KUNIT_EXPECT_EQ(test, id,
				i < RK_MPP_CORE_COUNTER_COUNT ? i : -ENOSPC);
		av1->core_id = i % RK_MPP_CORE_COUNTER_COUNT;
		list_add_tail(&av1->admit.link, &srv->hw_list);
	}
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_mask_locked(srv, &dec_match,
							 &ccu0, 0x00010001),
			-EEXIST);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_mask_locked(srv, &dec_match,
							 &ccu0, 0x00020002),
			0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_validate_core_mask_locked(srv, &dec_match,
							 &ccu1, 0x00010001),
			0);
}

static bool rk_mpp_kunit_cannot_serve(struct rk_mpp_hw *hw)
{
	return false;
}

static void rk_mpp_job_hw_available_kunit(struct kunit *test)
{
	static const struct rk_mpp_group_ops group_ops = {
		.can_serve = rk_mpp_kunit_cannot_serve,
	};
	struct rk_mpp_service *srv;
	struct device_node *ccu_node;
	struct device *ccu_dev;
	struct device *core_dev;
	struct rk_mpp_hw *core;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;

	srv = rk_mpp_kunit_alloc_service(test);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	core_dev = kunit_kzalloc(test, sizeof(*core_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core_dev);
	core = rk_mpp_kunit_alloc_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	job = rk_mpp_kunit_alloc_job(test, NULL, core);

	ccu_dev->of_node = ccu_node;
	core->dev = core_dev;
	core->admit.online = true;
	ccu->dev = ccu_dev;
	ccu->admit.online = true;
	list_add_tail(&core->admit.link, &srv->hw_list);

	guard(mutex)(&srv->hw_lock);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->admit.failed = true;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->admit.failed = false;
	core->admit.online = false;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->admit.online = true;
	core->ccu_node = ccu_node;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));

	list_add_tail(&ccu->admit.link, &srv->hw_list);
	KUNIT_EXPECT_TRUE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->group_ops = &group_ops;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
	core->group_ops = NULL;
	ccu->admit.failed = true;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
	ccu->admit.failed = false;
	ccu->admit.online = false;
	KUNIT_EXPECT_FALSE(test, rk_mpp_job_hw_available_locked(srv, job));
}

static void rk_mpp_hw_select_rotation_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {
		.client_type = RK_MPP_DEVICE_RKVENC,
	};
	struct rk_mpp_hw *hw0;
	struct rk_mpp_hw *hw1;
	struct rk_mpp_hw *hw2;
	struct rk_mpp_hw *selected;

	srv = rk_mpp_kunit_alloc_service(test);
	session.srv = srv;
	hw0 = rk_mpp_kunit_alloc_hw(test, false);
	hw1 = rk_mpp_kunit_alloc_hw(test, false);
	hw2 = rk_mpp_kunit_alloc_hw(test, false);

	rk_mpp_kunit_set_match(hw0, &rk_mpp_rkvenc2_core);
	hw0->core_id = 0;
	hw0->admit.online = true;
	rk_mpp_kunit_set_match(hw1, &rk_mpp_rkvenc2_core);
	hw1->core_id = 1;
	hw1->admit.online = true;
	rk_mpp_kunit_set_match(hw2, &rk_mpp_rkvenc2_core);
	hw2->core_id = 2;
	hw2->admit.online = true;
	list_add_tail(&hw0->admit.link, &srv->hw_list);
	list_add_tail(&hw1->admit.link, &srv->hw_list);
	list_add_tail(&hw2->admit.link, &srv->hw_list);

	selected = rk_mpp_hw_get_idlest(srv, session.client_type);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw0);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 1U);
	rk_mpp_hw_put(selected);

	selected = rk_mpp_hw_get_idlest(srv, session.client_type);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw1);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 2U);
	rk_mpp_hw_put(selected);

	selected = rk_mpp_hw_get_idlest(srv, session.client_type);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw2);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 3U);
	rk_mpp_hw_put(selected);

	srv->core_select_seq = 2;
	atomic_set(&hw2->admit.queued, 1);
	selected = rk_mpp_hw_get_idlest(srv, session.client_type);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw0);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 1U);
	rk_mpp_hw_put(selected);
	atomic_set(&hw2->admit.queued, 0);

	srv->core_select_seq = 2;
	selected = rk_mpp_hw_get_first(srv, session.client_type, NULL);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw0);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 2U);
	rk_mpp_hw_put(selected);

	srv->core_select_seq = 0;
	hw0->admit.failed = true;
	selected = rk_mpp_hw_get_idlest(srv, session.client_type);
	KUNIT_EXPECT_PTR_EQ(test, selected, hw1);
	KUNIT_EXPECT_EQ(test, srv->core_select_seq, 2U);
	rk_mpp_hw_put(selected);
}

static void rk_mpp_hw_depends_on_kunit(struct kunit *test)
{
	static struct device_node nodes[2];
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *other;
	struct rk_mpp_hw *ccu;
	struct device *ccu_dev;

	core0 = rk_mpp_kunit_alloc_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	other = rk_mpp_kunit_alloc_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	ccu_dev->of_node = &nodes[0];
	ccu->dev = ccu_dev;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvenc2_ccu);
	rk_mpp_kunit_set_match(core0, &rk_mpp_rkvenc2_core);
	rk_mpp_kunit_set_match(core1, &rk_mpp_rkvenc2_core);

	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_depends_on(core0, core0));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_depends_on(ccu, ccu));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_depends_on(core0, core1));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_depends_on(core0, ccu));

	core0->ccu_node = &nodes[0];
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_depends_on(core0, ccu));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_depends_on(core1, ccu));

	/* Neither on a sibling, nor the coordinator on one of its cores. */
	core1->ccu_node = &nodes[0];
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_depends_on(core1, ccu));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_depends_on(core0, core1));
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_depends_on(ccu, core0));

	other->ccu_node = &nodes[1];
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_depends_on(other, ccu));
}

static struct kunit_case rk_mpp_topology_test_cases[] = {
	KUNIT_CASE(rk_mpp_core_identity_kunit),
	KUNIT_CASE(rk_mpp_job_hw_available_kunit),
	KUNIT_CASE(rk_mpp_hw_select_rotation_kunit),
	KUNIT_CASE(rk_mpp_hw_depends_on_kunit),
	{}
};

static struct kunit_suite rk_mpp_topology_test_suite = {
	.name = "rk_mpp_rewrite_topology",
	.test_cases = rk_mpp_topology_test_cases,
};

kunit_test_suite(rk_mpp_topology_test_suite);
