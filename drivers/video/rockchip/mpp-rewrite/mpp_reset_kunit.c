// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_reset.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_regs.h"

static void rk_mpp_cluster_recovery_result_kunit(struct kunit *test)
{
	struct rk_mpp_cluster_recovery_result result;
	struct rk_mpp_kunit_reset_trace *trace;
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *ccu_regs;
	int ret;

	trace = kunit_kzalloc(test, sizeof(*trace), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trace);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	srv = rk_mpp_kunit_alloc_service(test);
	hw = rk_mpp_kunit_alloc_hw(test, false);

	rk_mpp_reset_domain_init(domain, NULL);
	domain->backend_ops = &rk_mpp_kunit_reset_ops;
	domain->backend_data = trace;
	hw->srv = srv;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	hw->power.resets = (struct reset_control *)&hw->power.reset_pulse_active;
	hw->admit.online = true;
	/* The recovery pulse revokes the register lease under io.lock. */
	trace->fail_at = U32_MAX;
	ret = rk_mpp_reset_domain_register_member(domain, hw);
	KUNIT_ASSERT_EQ(test, ret, 0);

	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_stop_and_recover(hw, NULL, &result);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.reset_effect,
			(enum rk_mpp_reset_effect)
			RK_MPP_RESET_TRANSLATIONS_LOST);
	KUNIT_EXPECT_EQ(test, result.reset_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, result.reset_error, 0);
	KUNIT_EXPECT_EQ(test, result.refresh_error, 0);
	KUNIT_EXPECT_EQ(test, result.isolation_error, 0);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 0U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 0U);
	KUNIT_EXPECT_EQ(test, result.dma_group_isolation_count, 0U);
	KUNIT_EXPECT_TRUE(test, result.quiesced);
	KUNIT_EXPECT_TRUE(test, result.reusable);
	KUNIT_EXPECT_EQ(test, trace->count, 2U);
	KUNIT_EXPECT_EQ(test, hw->io.reset_epoch, 1ULL);

	/* An unbind resets the core offline; the coordinator still gets it back. */
	ccu = rk_mpp_kunit_alloc_hw(test, true);
	ccu_regs = kunit_kzalloc(test, RK_MPP_RKVDEC_CCU_CORE_ERR_BASE +
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);
	ccu->regs[0] = (void __iomem *)ccu_regs;
	ccu->reg_size[0] = RK_MPP_RKVDEC_CCU_CORE_ERR_BASE + sizeof(*ccu_regs);
	atomic_set(&ccu->power.count, 1);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	rk_mpp_job_resources(job)->rkvdec_ccu = ccu;
	hw->core_mask = 0x00030000;
	hw->admit.online = false;
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_rkvdec2_stop(hw, job, &result);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_FALSE(test, result.reusable);
	KUNIT_EXPECT_EQ(test, trace->count, 4U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_ERR_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(*ccu_regs)],
			hw->core_mask & RK_MPP_RKVDEC_CCU_CORE_RW_MASK);
	hw->admit.online = true;

	WRITE_ONCE(hw->power.terminally_stopped, true);
	mutex_lock(&hw->run_lock);
	ret = rk_mpp_hw_stop_and_recover(hw, NULL, &result);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.reset_effect,
			(enum rk_mpp_reset_effect)
			RK_MPP_RESET_TERMINALLY_ISOLATED);
	KUNIT_EXPECT_EQ(test, result.reset_epoch, 0ULL);
	KUNIT_EXPECT_TRUE(test, result.quiesced);
	KUNIT_EXPECT_FALSE(test, result.reusable);
	KUNIT_EXPECT_EQ(test, trace->count, 4U);

	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(hw), 0);
}

static void rk_mpp_reset_domain_registry_kunit(struct kunit *test)
{
	struct rk_mpp_reset_domain *domains[RK_MPP_MAX_RESET_DOMAINS];
	struct device_node *identities[RK_MPP_MAX_RESET_DOMAINS + 1];
	struct device_node *identity;
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *hw;
	bool added;
	int ret;
	u32 i;

	srv = rk_mpp_kunit_alloc_service(test);
	hw = rk_mpp_kunit_alloc_hw(test, false);

	for (i = 0; i < ARRAY_SIZE(identities); i++) {
		identities[i] = kunit_kzalloc(test, 1, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, identities[i]);
	}

	for (i = 0; i < ARRAY_SIZE(domains); i++) {
		identity = identities[i];
		mutex_lock(&srv->hw_lock);
		domains[i] = rk_mpp_reset_domain_get_locked(srv, identity, &added);
		mutex_unlock(&srv->hw_lock);
		KUNIT_ASSERT_FALSE(test, IS_ERR(domains[i]));
		KUNIT_EXPECT_TRUE(test, added);
	}
	KUNIT_EXPECT_EQ(test, srv->reset_domain_count,
			(u32)RK_MPP_MAX_RESET_DOMAINS);

	mutex_lock(&srv->hw_lock);
	domain = rk_mpp_reset_domain_get_locked(srv, identities[0], &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_PTR_EQ(test, domain, domains[0]);
	KUNIT_EXPECT_FALSE(test, added);

	identity = identities[RK_MPP_MAX_RESET_DOMAINS];
	mutex_lock(&srv->hw_lock);
	domain = rk_mpp_reset_domain_get_locked(srv, identity, &added);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_TRUE(test, IS_ERR(domain));
	KUNIT_EXPECT_EQ(test, PTR_ERR(domain), -ENOSPC);
	KUNIT_EXPECT_EQ(test, srv->reset_domain_count,
			(u32)RK_MPP_MAX_RESET_DOMAINS);
	KUNIT_EXPECT_PTR_EQ(test, hw->power.reset_domain, NULL);

	ret = rk_mpp_reset_domain_register_member(domains[0], hw);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domains[0]->reset_domain_member_count, 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(hw), 0);
	ret = rk_mpp_reset_domain_register_member(domains[1], hw);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_PTR_EQ(test, hw->power.reset_domain, domains[1]);
	KUNIT_EXPECT_EQ(test, domains[0]->reset_domain_member_count, 0U);
	KUNIT_EXPECT_EQ(test, domains[1]->reset_domain_member_count, 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(hw), 0);
}

static void rk_mpp_reset_domain_state_kunit(struct kunit *test)
{
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_hw *owner;
	struct rk_mpp_hw *peer;
	u64 epoch;
	int ret;

	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	owner = rk_mpp_kunit_alloc_hw(test, false);
	peer = rk_mpp_kunit_alloc_hw(test, false);

	rk_mpp_reset_domain_init(domain, NULL);
	owner->core_id = 2;
	peer->core_id = 3;
	owner->admit.online = true;
	peer->admit.online = true;

	ret = rk_mpp_reset_domain_register_member(domain, owner);
	KUNIT_ASSERT_EQ(test, ret, 0);
	ret = rk_mpp_reset_domain_register_member(domain, peer);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_member_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, owner->power.reset_domain, domain);
	KUNIT_EXPECT_PTR_EQ(test, peer->power.reset_domain, domain);
	ret = rk_mpp_reset_domain_register_member(domain, owner);
	KUNIT_EXPECT_EQ(test, ret, -EEXIST);

	ret = rk_mpp_reset_domain_begin(owner,
					RK_MPP_RESET_DOMAIN_POWER_DEASSERT,
					NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_POWER_DEASSERT);
	KUNIT_EXPECT_PTR_EQ(test, domain->reset_domain_responsible, owner);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, 0ULL);
	rk_mpp_reset_domain_finish(owner, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_IDLE);

	ret = rk_mpp_reset_domain_begin(owner,
					RK_MPP_RESET_DOMAIN_RESETTING,
					NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	epoch = domain->reset_domain_epoch;
	KUNIT_EXPECT_EQ(test, epoch, 1ULL);
	rk_mpp_reset_domain_finish(owner, -EIO);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_FAILED);

	/* FAILED records the last outcome; it does not refuse a safe retry. */
	ret = rk_mpp_reset_domain_begin(peer,
					RK_MPP_RESET_DOMAIN_RESETTING,
					NULL);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, epoch + 1);
	KUNIT_EXPECT_PTR_EQ(test, domain->reset_domain_responsible, peer);
	rk_mpp_reset_domain_finish(peer, 0);

	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(peer), 0);
	KUNIT_EXPECT_PTR_EQ(test, peer->power.reset_domain, NULL);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_member_count, 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_reset_domain_unregister_member(owner), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&domain->members));
	KUNIT_EXPECT_EQ(test, domain->reset_domain_member_count, 0U);
}

static struct kunit_case rk_mpp_reset_test_cases[] = {
	KUNIT_CASE(rk_mpp_cluster_recovery_result_kunit),
	KUNIT_CASE(rk_mpp_reset_domain_registry_kunit),
	KUNIT_CASE(rk_mpp_reset_domain_state_kunit),
	{}
};

static struct kunit_suite rk_mpp_reset_test_suite = {
	.name = "rk_mpp_rewrite_reset",
	.test_cases = rk_mpp_reset_test_cases,
};

kunit_test_suite(rk_mpp_reset_test_suite);
