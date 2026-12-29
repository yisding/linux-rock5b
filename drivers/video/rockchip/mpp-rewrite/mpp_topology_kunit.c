// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_topology.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_reset.h"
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
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *enc0;
	struct rk_mpp_hw *enc2;
	struct rk_mpp_hw *dec0;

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

static void rk_mpp_job_hw_available_kunit(struct kunit *test)
{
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

static void rk_mpp_cluster_registry_kunit(struct kunit *test)
{
	struct rk_mpp_cluster *clusters[RK_MPP_MAX_CLUSTERS];
	struct device_node *identities[RK_MPP_MAX_CLUSTERS + 1];
	struct device_node *identity;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	bool added;
	u32 i;

	srv = rk_mpp_kunit_alloc_service(test);
	for (i = 0; i < ARRAY_SIZE(identities); i++) {
		identities[i] = kunit_kzalloc(test, 1, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, identities[i]);
	}

	for (i = 0; i < ARRAY_SIZE(clusters); i++) {
		mutex_lock(&srv->hw_lock);
		clusters[i] = rk_mpp_cluster_get_locked(srv, identities[i],
							&added);
		mutex_unlock(&srv->hw_lock);
		KUNIT_ASSERT_FALSE(test, IS_ERR(clusters[i]));
		KUNIT_EXPECT_TRUE(test, added);
	}
	KUNIT_EXPECT_EQ(test, srv->cluster_count,
			(u32)RK_MPP_MAX_CLUSTERS);

	mutex_lock(&srv->hw_lock);
	cluster = rk_mpp_cluster_get_locked(srv, identities[0], &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_PTR_EQ(test, cluster, clusters[0]);
	KUNIT_EXPECT_FALSE(test, added);

	mutex_lock(&srv->hw_lock);
	identity = identities[RK_MPP_MAX_CLUSTERS];
	cluster = rk_mpp_cluster_get_locked(srv, identity, &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_TRUE(test, IS_ERR(cluster));
	KUNIT_EXPECT_EQ(test, PTR_ERR(cluster), -ENOSPC);
	KUNIT_EXPECT_EQ(test, srv->cluster_count,
			(u32)RK_MPP_MAX_CLUSTERS);
}

static void rk_mpp_cluster_membership_kunit(struct kunit *test)
{
	struct rk_mpp_dma_group *dma0;
	struct rk_mpp_dma_group *dma1;
	struct rk_mpp_reset_domain *other_domain;
	struct rk_mpp_reset_domain *domain;
	struct device_node *identity;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *wrong_domain;
	struct rk_mpp_hw *wrong_type;
	struct rk_mpp_hw *duplicate;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *ccu;
	struct device *ccu_dev;
	struct device *duplicate_dev;
	u32 dma_group_count;
	int core0_ret;
	int core1_ret;
	int duplicate_ret;
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	identity = kunit_kzalloc(test, sizeof(*identity), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, identity);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	other_domain = kunit_kzalloc(test, sizeof(*other_domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, other_domain);
	dma0 = kunit_kzalloc(test, sizeof(*dma0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dma0);
	dma1 = kunit_kzalloc(test, sizeof(*dma1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dma1);
	core0 = rk_mpp_kunit_alloc_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	duplicate = rk_mpp_kunit_alloc_hw(test, false);
	wrong_type = rk_mpp_kunit_alloc_hw(test, false);
	wrong_domain = rk_mpp_kunit_alloc_hw(test, false);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	duplicate_dev = kunit_kzalloc(test, sizeof(*duplicate_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, duplicate_dev);

	rk_mpp_cluster_init(cluster, identity);
	rk_mpp_reset_domain_init(domain, identity);
	rk_mpp_reset_domain_init(other_domain, identity);
	ccu_dev->of_node = identity;
	duplicate_dev->of_node = identity;

	core0->srv = srv;
	rk_mpp_kunit_set_match(core0, &rk_mpp_rkvdec2_core);
	core0->ccu_node = identity;
	core0->power.reset_domain = domain;
	core0->iommu.group = dma0;
	core1->srv = srv;
	rk_mpp_kunit_set_match(core1, &rk_mpp_rkvdec2_core);
	core1->ccu_node = identity;
	core1->power.reset_domain = domain;
	core1->iommu.group = dma1;
	ccu->srv = srv;
	ccu->dev = ccu_dev;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvdec2_ccu);
	ccu->power.reset_domain = domain;
	ccu->admit.online = true;
	INIT_LIST_HEAD(&ccu->admit.link);
	duplicate->srv = srv;
	duplicate->dev = duplicate_dev;
	rk_mpp_kunit_set_match(duplicate, &rk_mpp_rkvdec2_ccu);
	duplicate->power.reset_domain = domain;
	wrong_type->srv = srv;
	rk_mpp_kunit_set_match(wrong_type, &rk_mpp_rkvenc2_core);
	wrong_type->ccu_node = identity;
	wrong_type->power.reset_domain = domain;
	wrong_domain->srv = srv;
	rk_mpp_kunit_set_match(wrong_domain, &rk_mpp_rkvdec2_core);
	wrong_domain->ccu_node = identity;
	wrong_domain->power.reset_domain = other_domain;

	/* Core-first and coordinator-first probe orders share the same view. */
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, core0);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 1U);
	KUNIT_EXPECT_EQ(test, cluster->core_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, cluster->reset_domain, domain);

	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, core1);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	mutex_lock(&srv->hw_lock);
	dma_group_count = rk_mpp_cluster_dma_group_count_locked(cluster);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, dma_group_count, 2U);

	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, ccu);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, ccu);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 3U);

	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, duplicate);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, ret, -EEXIST);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, wrong_type);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, ret, -EXDEV);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, wrong_domain);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, ret, -EXDEV);

	/* A draining, unpublished coordinator may overlap its replacement. */
	WRITE_ONCE(ccu->admit.online, false);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, duplicate);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, duplicate);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 4U);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_unregister_member_locked(ccu);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, duplicate);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 3U);

	mutex_lock(&srv->hw_lock);
	duplicate_ret = rk_mpp_cluster_unregister_member_locked(duplicate);
	core1_ret = rk_mpp_cluster_unregister_member_locked(core1);
	core0_ret = rk_mpp_cluster_unregister_member_locked(core0);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, duplicate_ret, 0);
	KUNIT_EXPECT_EQ(test, core1_ret, 0);
	KUNIT_EXPECT_EQ(test, core0_ret, 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&cluster->members));
	KUNIT_EXPECT_EQ(test, cluster->member_count, 0U);
	KUNIT_EXPECT_PTR_EQ(test, cluster->reset_domain, NULL);

	/* Rebuild the same stable slot in coordinator-first probe order. */
	mutex_lock(&srv->hw_lock);
	duplicate_ret =
		rk_mpp_cluster_register_member_locked(cluster, duplicate);
	core0_ret = rk_mpp_cluster_register_member_locked(cluster, core0);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, duplicate_ret, 0);
	KUNIT_ASSERT_EQ(test, core0_ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, cluster->coordinator, duplicate);
	KUNIT_EXPECT_EQ(test, cluster->member_count, 2U);

	mutex_lock(&srv->hw_lock);
	core0_ret = rk_mpp_cluster_unregister_member_locked(core0);
	duplicate_ret = rk_mpp_cluster_unregister_member_locked(duplicate);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, core0_ret, 0);
	KUNIT_EXPECT_EQ(test, duplicate_ret, 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&cluster->members));
}

static struct kunit_case rk_mpp_topology_test_cases[] = {
	KUNIT_CASE(rk_mpp_core_identity_kunit),
	KUNIT_CASE(rk_mpp_job_hw_available_kunit),
	KUNIT_CASE(rk_mpp_hw_select_rotation_kunit),
	KUNIT_CASE(rk_mpp_cluster_registry_kunit),
	KUNIT_CASE(rk_mpp_cluster_membership_kunit),
	{}
};

static struct kunit_suite rk_mpp_topology_test_suite = {
	.name = "rk_mpp_rewrite_topology",
	.test_cases = rk_mpp_topology_test_cases,
};

kunit_test_suite(rk_mpp_topology_test_suite);
