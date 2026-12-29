// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_rkvenc2_dchs.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_power.h"
#include "mpp_rkvenc2.h"
#include "mpp_rkvenc2_dchs.h"
#include "mpp_rkvenc2_regs.h"
#include "mpp_run.h"

static int rk_mpp_rkvenc2_dchs_patch_kunit_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;
	int ret;

	mutex_lock(&srv->rkvenc_dchs_lifecycle_lock);
	ret = rk_mpp_rkvenc2_dchs_patch(job);
	mutex_unlock(&srv->rkvenc_dchs_lifecycle_lock);

	return ret;
}

static void
rk_mpp_rkvenc2_dchs_release_kunit_locked(struct rk_mpp_job *job)
{
	struct rk_mpp_service *srv = job->session->srv;

	mutex_lock(&srv->rkvenc_dchs_lifecycle_lock);
	rk_mpp_rkvenc2_dchs_release(job);
	mutex_unlock(&srv->rkvenc_dchs_lifecycle_lock);
}

static void rk_mpp_rkvenc2_dchs_remap_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session0;
	struct rk_mpp_session *session1;
	struct device_node *ccu_node;
	struct rk_mpp_hw *hw0;
	struct rk_mpp_hw *hw1;
	struct rk_mpp_hw *hw2;
	struct rk_mpp_job *producer;
	struct rk_mpp_job *consumer;
	struct rk_mpp_job *unrelated;
	u32 reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	u32 producer_low;
	u32 consumer_low;
	u32 unrelated_low;
	u32 producer_patched;
	u32 consumer_patched;
	u32 unrelated_patched;

	srv = rk_mpp_kunit_alloc_service(test);
	session0 = rk_mpp_kunit_alloc_session(test, srv);
	session1 = rk_mpp_kunit_alloc_session(test, srv);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	hw0 = rk_mpp_kunit_alloc_hw(test, false);
	hw1 = rk_mpp_kunit_alloc_hw(test, false);
	hw2 = rk_mpp_kunit_alloc_hw(test, false);
	producer = rk_mpp_kunit_alloc_job(test, session0, hw0);
	consumer = rk_mpp_kunit_alloc_job(test, session0, hw1);
	unrelated = rk_mpp_kunit_alloc_job(test, session1, hw2);

	session0->client_type = RK_MPP_DEVICE_RKVENC;
	session0->id = 11;
	session1->client_type = RK_MPP_DEVICE_RKVENC;
	session1->id = 12;

	hw0->ccu_node = ccu_node;
	hw0->core_id = 0;
	hw1->ccu_node = ccu_node;
	hw1->core_id = 1;
	hw2->ccu_node = ccu_node;
	hw2->core_id = 2;

	producer->client_type = RK_MPP_DEVICE_RKVENC;
	producer->id = 100;
	producer->reg_image.reg_words = reg_words;
	producer->reg_image.regs =
		kunit_kcalloc(test, reg_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, producer->reg_image.regs);

	consumer->client_type = RK_MPP_DEVICE_RKVENC;
	consumer->id = 101;
	consumer->reg_image.reg_words = reg_words;
	consumer->reg_image.regs =
		kunit_kcalloc(test, reg_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, consumer->reg_image.regs);

	unrelated->client_type = RK_MPP_DEVICE_RKVENC;
	unrelated->id = 102;
	unrelated->reg_image.reg_words = reg_words;
	unrelated->reg_image.regs =
		kunit_kcalloc(test, reg_words, sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, unrelated->reg_image.regs);

	producer_low = 2 << RK_MPP_RKVENC_DCHS_TXID_SHIFT;
	producer->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD] = producer_low;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(producer), 0);
	producer_patched =
		producer->rkvenc2.dchs_value;
	KUNIT_EXPECT_EQ(test,
			producer->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD],
			producer_low);
	KUNIT_EXPECT_TRUE(test, producer->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, producer);
	KUNIT_EXPECT_EQ(test, srv->rkvenc_dchs[0].txid_orig, 2U);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_TXE,
			(u32)RK_MPP_RKVENC_DCHS_TXE);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_RXE, 0U);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
			0U);
	KUNIT_EXPECT_EQ(test, producer_patched & RK_MPP_RKVENC_DCHS_RXID_MASK,
			0U);

	unrelated_low = (2 << RK_MPP_RKVENC_DCHS_RXID_SHIFT) |
			RK_MPP_RKVENC_DCHS_RXE;
	unrelated->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD] = unrelated_low;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(unrelated), 0);
	unrelated_patched =
		unrelated->rkvenc2.dchs_value;
	KUNIT_EXPECT_EQ(test,
			unrelated->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD],
			unrelated_low);
	KUNIT_EXPECT_TRUE(test, unrelated->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[2].job, unrelated);
	KUNIT_EXPECT_EQ(test, unrelated_patched & RK_MPP_RKVENC_DCHS_RXE,
			0U);
	KUNIT_EXPECT_EQ(test, unrelated_patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
			1U << RK_MPP_RKVENC_DCHS_TXID_SHIFT);
	KUNIT_EXPECT_EQ(test, unrelated_patched & RK_MPP_RKVENC_DCHS_RXID_MASK,
			0U);
	rk_mpp_rkvenc2_dchs_release_kunit_locked(unrelated);
	KUNIT_EXPECT_FALSE(test, unrelated->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[2].job, NULL);

	consumer_low = (3 << RK_MPP_RKVENC_DCHS_TXID_SHIFT) |
		       (2 << RK_MPP_RKVENC_DCHS_RXID_SHIFT) |
		       RK_MPP_RKVENC_DCHS_RXE;
	consumer->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD] = consumer_low;
	KUNIT_ASSERT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(consumer), 0);
	consumer_patched =
		consumer->rkvenc2.dchs_value;
	KUNIT_EXPECT_EQ(test,
			consumer->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD],
			consumer_low);
	KUNIT_EXPECT_TRUE(test, consumer->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[1].job, consumer);
	KUNIT_EXPECT_EQ(test, consumer_patched & RK_MPP_RKVENC_DCHS_RXE,
			(u32)RK_MPP_RKVENC_DCHS_RXE);
	KUNIT_EXPECT_EQ(test, consumer_patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
			1U << RK_MPP_RKVENC_DCHS_TXID_SHIFT);
	KUNIT_EXPECT_EQ(test, consumer_patched & RK_MPP_RKVENC_DCHS_RXID_MASK,
			0U << RK_MPP_RKVENC_DCHS_RXID_SHIFT);

	rk_mpp_rkvenc2_dchs_release_kunit_locked(consumer);
	KUNIT_EXPECT_FALSE(test, consumer->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[1].job, NULL);

	rk_mpp_rkvenc2_dchs_release_kunit_locked(producer);
	KUNIT_EXPECT_FALSE(test, producer->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, NULL);
}

static void rk_mpp_rkvenc2_dchs_independent_cores_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct device_node *ccu_node;
	struct rk_mpp_hw *hws[RK_MPP_RKVENC_MAX_DCHS_CORES];
	struct rk_mpp_job *jobs[RK_MPP_RKVENC_MAX_DCHS_CORES];
	u32 reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	u32 i;

	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);

	session->client_type = RK_MPP_DEVICE_RKVENC;
	session->id = 20;

	for (i = 0; i < ARRAY_SIZE(jobs); i++) {
		u32 patched;

		hws[i] = kunit_kzalloc(test, sizeof(*hws[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hws[i]);
		jobs[i] = kunit_kzalloc(test, sizeof(*jobs[i]), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, jobs[i]);

		hws[i]->ccu_node = ccu_node;
		hws[i]->core_id = i;
		jobs[i]->session = session;
		jobs[i]->client_type = RK_MPP_DEVICE_RKVENC;
		jobs[i]->hw = hws[i];
		jobs[i]->id = 200 + i;
		jobs[i]->reg_image.reg_words = reg_words;
		jobs[i]->reg_image.regs =
			kunit_kcalloc(test, reg_words, sizeof(u32),
				      GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, jobs[i]->reg_image.regs);

		jobs[i]->reg_image.regs[RK_MPP_RKVENC_DCHS_WORD] =
			i << RK_MPP_RKVENC_DCHS_TXID_SHIFT;
		KUNIT_ASSERT_EQ(test,
				rk_mpp_rkvenc2_dchs_patch_kunit_locked(jobs[i]),
				0);
		patched = jobs[i]->rkvenc2.dchs_value;
		KUNIT_EXPECT_EQ(test,
			jobs[i]->reg_image.regs[
				RK_MPP_RKVENC_DCHS_WORD],
			i << RK_MPP_RKVENC_DCHS_TXID_SHIFT);

		KUNIT_EXPECT_TRUE(test, jobs[i]->rkvenc2.dchs_active);
		KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[i].job, jobs[i]);
		KUNIT_EXPECT_EQ(test,
				patched & RK_MPP_RKVENC_DCHS_TXID_MASK,
				i << RK_MPP_RKVENC_DCHS_TXID_SHIFT);
		KUNIT_EXPECT_EQ(test,
				patched & RK_MPP_RKVENC_DCHS_RXE, 0U);
	}

	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(jobs[0]),
			-EBUSY);

	rk_mpp_rkvenc2_dchs_release_kunit_locked(jobs[0]);
	KUNIT_EXPECT_FALSE(test,
			   jobs[0]->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, NULL);
	srv->rkvenc_dchs[1].val |= RK_MPP_RKVENC_DCHS_RXE;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvenc2_dchs_patch_kunit_locked(jobs[0]),
			-ENOSPC);
	KUNIT_EXPECT_FALSE(test,
			   jobs[0]->rkvenc2.dchs_active);
	KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, NULL);

	for (i = 1; i < ARRAY_SIZE(jobs); i++) {
		rk_mpp_rkvenc2_dchs_release_kunit_locked(jobs[i]);
		KUNIT_EXPECT_FALSE(test, jobs[i]->rkvenc2.dchs_active);
		KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[i].job, NULL);
	}
}

/* A job that got a channel and then fails to start gives everything back. */
static void rk_mpp_rkvenc2_start_failure_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *ccu = rk_mpp_kunit_alloc_hw(test, true);
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, false);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);
	struct device_node *node;
	void *regs;
	u32 i;

	node = kunit_kzalloc(test, sizeof(*node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, node);
	/* Unregistering the device prints its node, so make it a complete one. */
	of_node_init(node);
	node->full_name = "ccu";
	ccu->dev = rk_mpp_kunit_device(test, "mpp-enc-ccu");
	ccu->dev->of_node = node;
	ccu->admit.online = true;
	list_add_tail(&ccu->admit.link, &srv->hw_list);

	hw->srv = srv;
	hw->ccu_node = node;
	hw->admit.online = true;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvenc2_core);
	rk_mpp_kunit_add_power(test, hw, "mpp-enc-core");
	KUNIT_ASSERT_EQ(test, hw->ops->init(hw), 0);
	regs = kunit_kzalloc(test, hw->match->min_reg_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = hw->match->min_reg_size;

	job->client_type = RK_MPP_DEVICE_RKVENC;
	job->reg_image.reg_words = RK_MPP_RKVENC_DCHS_WORD + 1;
	job->reg_image.regs = kunit_kcalloc(test, job->reg_image.reg_words,
					    sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->reg_image.regs);

	/*
	 * The core has no clock that could time its watchdog.  A channel that
	 * stays taken would turn the second error into -EBUSY.
	 */
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, job), -ENODEV);
		KUNIT_EXPECT_FALSE(test, job->rkvenc2.dchs_active);
		KUNIT_EXPECT_PTR_EQ(test, srv->rkvenc_dchs[0].job, NULL);
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
		KUNIT_EXPECT_EQ(test, hw->io.count, 0U);
		KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
		KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 1);
	}
}

static struct kunit_case rk_mpp_rkvenc2_dchs_test_cases[] = {
	KUNIT_CASE(rk_mpp_rkvenc2_dchs_remap_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_dchs_independent_cores_kunit),
	KUNIT_CASE(rk_mpp_rkvenc2_start_failure_kunit),
	{}
};

static struct kunit_suite rk_mpp_rkvenc2_dchs_test_suite = {
	.name = "rk_mpp_rewrite_rkvenc2_dchs",
	.test_cases = rk_mpp_rkvenc2_dchs_test_cases,
};

kunit_test_suite(rk_mpp_rkvenc2_dchs_test_suite);
