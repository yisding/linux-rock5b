// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_rkvdec2_hard_ccu.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_iommu.h"
#include "mpp_irq.h"
#include "mpp_job.h"
#include "mpp_reset.h"
#include "mpp_rkvdec2.h"
#include "mpp_rkvdec2_hard_ccu.h"
#include "mpp_rkvdec2_link.h"
#include "mpp_rkvdec2_regs.h"
#include "mpp_run.h"
#include "mpp_session.h"
#include "mpp_slot.h"
#include "mpp_topology.h"

static void rk_mpp_kunit_pm_runtime_disable(void *data)
{
	pm_runtime_disable(data);
}

/* A core or a coordinator with an empty chain and no descriptors. */
static struct rk_mpp_hw *
rk_mpp_kunit_alloc_hard_hw(struct kunit *test, bool coordinator)
{
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hw(test, coordinator);

	hw->hard = kunit_kzalloc(test, sizeof(*hw->hard), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw->hard);
	rk_mpp_hard_ccu_hw_init(hw->hard);

	return hw;
}

static void rk_mpp_kunit_set_hard_ccu(struct rk_mpp_hw *hw)
{
	hw->ops = &rk_mpp_rkvdec2_hard_ccu_ops;
	hw->group_ops = &rk_mpp_rkvdec2_hard_ccu_group_ops;
}

static void rk_mpp_rkvdec2_hard_ccu_dma_domain_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct device_node *ccu_node;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct iommu_domain *domain0;
	struct iommu_domain *domain1;

	srv = rk_mpp_kunit_alloc_service(test);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);
	domain0 = kunit_kzalloc(test, sizeof(*domain0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain0);
	domain1 = kunit_kzalloc(test, sizeof(*domain1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain1);

	core0->srv = srv;
	core0->ccu_node = ccu_node;
	rk_mpp_kunit_set_hard_ccu(core0);
	core0->iommu.domain = domain0;
	core0->admit.online = true;
	core1->ccu_node = ccu_node;
	rk_mpp_kunit_set_hard_ccu(core1);
	core1->iommu.domain = domain0;
	core1->admit.online = true;
	list_add_tail(&core0->admit.link, &srv->hw_list);
	list_add_tail(&core1->admit.link, &srv->hw_list);

	mutex_lock(&srv->hw_lock);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_group_ready_locked(core0));
	core1->iommu.domain = domain1;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_group_ready_locked(core0));
	core1->admit.online = false;
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_group_ready_locked(core0));
	core1->admit.online = true;
	/* A core on its own does not ask. */
	core0->group_ops = NULL;
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_group_ready_locked(core0));
	mutex_unlock(&srv->hw_lock);
}

static void rk_mpp_rkvdec2_link_table_ownership_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	unsigned long used[BITS_TO_LONGS(3)] = {};
	struct rk_mpp_reg_image *image;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *regs;
	u32 *table0;
	u32 *table1;
	u32 *table2;
	void *tables;
	u32 i;

	hw = rk_mpp_kunit_alloc_hard_hw(test, false);
	job0 = rk_mpp_kunit_alloc_job(test, NULL, hw);
	job1 = rk_mpp_kunit_alloc_job(test, NULL, hw);
	job2 = rk_mpp_kunit_alloc_job(test, NULL, hw);
	image = kunit_kzalloc(test, sizeof(*image), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, image);
	image->reg_words = 360;

	hw->hard->nodes_iova = 0x12345000;
	hw->hard->node_count = 3;
	hw->hard->nodes_used = used;
	hw->hard->node_size = rk_mpp_rkvdec2_link_node_size(info);
	tables = kunit_kzalloc(test, 3 * hw->hard->node_size, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, tables);
	regs = kunit_kcalloc(test, image->reg_words, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	hw->hard->nodes = tables;
	table0 = tables;
	table1 = (void *)((u8 *)tables + hw->hard->node_size);
	table2 = (void *)((u8 *)tables + 2 * hw->hard->node_size);
	image->regs = regs;
	job0->reg_image = *image;
	job1->reg_image = *image;
	job2->reg_image = *image;

	for (i = 0; i < image->reg_words; i++)
		regs[i] = 0xa5000000 | i;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job0), 0);
	KUNIT_EXPECT_TRUE(test, job0->rkvdec2.hard.has_desc);
	KUNIT_EXPECT_EQ(test, job0->rkvdec2.hard.desc_index, 0U);
	KUNIT_EXPECT_TRUE(test, test_bit(0, used));
	KUNIT_EXPECT_EQ(test, table0[4], regs[8]);
	KUNIT_EXPECT_EQ(test, table0[info->next_word],
			(u32)(hw->hard->nodes_iova + hw->hard->node_size));

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job1), 0);
	KUNIT_EXPECT_TRUE(test, job1->rkvdec2.hard.has_desc);
	KUNIT_EXPECT_EQ(test, job1->rkvdec2.hard.desc_index, 1U);
	KUNIT_EXPECT_TRUE(test, test_bit(1, used));
	KUNIT_EXPECT_FALSE(test, test_bit(2, used));
	KUNIT_EXPECT_EQ(test, table0[info->next_word],
			(u32)job1->rkvdec2.hard.desc_iova);
	KUNIT_EXPECT_EQ(test, table1[info->next_word],
			(u32)(hw->hard->nodes_iova +
			      2 * hw->hard->node_size));

	rk_mpp_rkvdec2_hard_ccu_release(job0);
	KUNIT_EXPECT_FALSE(test, job0->rkvdec2.hard.has_desc);
	KUNIT_EXPECT_FALSE(test, test_bit(0, used));
	KUNIT_EXPECT_TRUE(test, test_bit(1, used));
	/*
	 * Release only returns the node.  The coordinator running list owns
	 * every chain rewrite, so a sibling table's next pointer must not
	 * change when another job's node is released or staged.
	 */
	KUNIT_EXPECT_EQ(test, table1[info->next_word],
			(u32)(hw->hard->nodes_iova +
			      2 * hw->hard->node_size));

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job2), 0);
	KUNIT_EXPECT_TRUE(test, job2->rkvdec2.hard.has_desc);
	KUNIT_EXPECT_EQ(test, job2->rkvdec2.hard.desc_index, 0U);
	KUNIT_EXPECT_TRUE(test, test_bit(0, used));
	KUNIT_EXPECT_EQ(test, table1[info->next_word],
			(u32)(hw->hard->nodes_iova +
			      2 * hw->hard->node_size));
	/*
	 * The third job reuses node 0.  Node 2 is the spare that reservation
	 * always keeps: every staged table prelinks to it and none owns it.
	 */
	KUNIT_EXPECT_EQ(test, table0[info->next_word],
			(u32)(hw->hard->nodes_iova +
			      2 * hw->hard->node_size));
	KUNIT_EXPECT_FALSE(test, test_bit(2, used));
	KUNIT_EXPECT_EQ(test, table2[info->next_word], 0U);

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stage_link_table(job0), -ENOSPC);
	KUNIT_EXPECT_FALSE(test, job0->rkvdec2.hard.has_desc);

	rk_mpp_rkvdec2_hard_ccu_release(job1);
	rk_mpp_rkvdec2_hard_ccu_release(job2);
	KUNIT_EXPECT_FALSE(test, test_bit(0, used));
	KUNIT_EXPECT_FALSE(test, test_bit(1, used));
	KUNIT_EXPECT_FALSE(test, test_bit(2, used));
}

static void rk_mpp_rkvdec2_ccu_running_list_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *done;
	u32 *table0;
	u32 *table1;

	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	core = rk_mpp_kunit_alloc_hard_hw(test, false);
	job0 = rk_mpp_kunit_alloc_job(test, NULL, core);
	job1 = rk_mpp_kunit_alloc_job(test, NULL, core);
	table0 = kunit_kcalloc(test, info->table_words, sizeof(*table0),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table0);
	table1 = kunit_kcalloc(test, info->table_words, sizeof(*table1),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table1);

	job0->rkvdec2.ccu = ccu;
	job0->rkvdec2.hard.desc = table0;
	job0->rkvdec2.hard.desc_iova = 0x1000;
	job1->rkvdec2.ccu = ccu;
	job1->rkvdec2.hard.desc = table1;
	job1->rkvdec2.hard.desc_iova = 0x2000;

	rk_mpp_hard_ccu_add_job(job0);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0U);
	rk_mpp_hard_ccu_add_job(job1);
	KUNIT_EXPECT_TRUE(test, job0->rkvdec2.hard.listed);
	KUNIT_EXPECT_TRUE(test, job1->rkvdec2.hard.listed);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0x2000U);
	KUNIT_EXPECT_EQ(test, table1[info->next_word], 0U);
	KUNIT_EXPECT_NULL(test, rk_mpp_hard_ccu_first_done(ccu));

	table1[info->irq_status_word] = 0x1234;
	done = rk_mpp_hard_ccu_first_done(ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 2);
	refcount_dec(&job1->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);

	table0[info->irq_status_word] = 0x5678;
	done = rk_mpp_hard_ccu_first_done(ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job0);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 2);
	refcount_dec(&job0->refs);

	KUNIT_EXPECT_FALSE(test, rk_mpp_hard_ccu_remove_job(job1));
	KUNIT_EXPECT_FALSE(test, job1->rkvdec2.hard.listed);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0U);
	done = rk_mpp_hard_ccu_first_done(ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job0);
	refcount_dec(&job0->refs);

	KUNIT_EXPECT_TRUE(test, rk_mpp_hard_ccu_remove_job(job0));
	KUNIT_EXPECT_FALSE(test, job0->rkvdec2.hard.listed);
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->hard->jobs));
}

static void rk_mpp_hard_ccu_frame_status_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	u32 *table;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	table = kunit_kcalloc(test, info->table_words, sizeof(*table),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);

	KUNIT_EXPECT_EQ(test, rk_mpp_hard_ccu_frame_status(job), 0U);

	job->rkvdec2.hard.desc = table;
	KUNIT_EXPECT_EQ(test, rk_mpp_hard_ccu_frame_status(job), 0U);
	table[info->irq_status_word] = 0x40;
	KUNIT_EXPECT_EQ(test, rk_mpp_hard_ccu_frame_status(job), 0x40U);
}

static void rk_mpp_core_hold_kunit(struct kunit *test)
{
	static const char * const names[] = {
		"mpp-hold-ccu", "mpp-hold-core0", "mpp-hold-core1",
	};
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, srv);
	struct rk_mpp_hw *hws[ARRAY_SIZE(names)];
	struct rk_mpp_hw **cores = &hws[1];
	struct device_node *ccu_node;
	struct rk_mpp_job *jobs[2];
	struct rk_mpp_hw *ccu;
	int ret;
	u32 i;

	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	/* Unregistering the device prints its node, so make it a complete one. */
	of_node_init(ccu_node);
	ccu_node->full_name = "ccu";

	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hard_hw(test, !i);
		hws[i]->dev = rk_mpp_kunit_device(test, names[i]);
		hws[i]->srv = srv;
		hws[i]->admit.online = true;
		pm_runtime_set_active(hws[i]->dev);
		pm_runtime_enable(hws[i]->dev);
		pm_runtime_get_noresume(hws[i]->dev);
		ret = kunit_add_action_or_reset(test,
						rk_mpp_kunit_pm_runtime_disable,
						hws[i]->dev);
		KUNIT_ASSERT_EQ(test, ret, 0);
		list_add_tail(&hws[i]->admit.link, &srv->hw_list);
	}
	ccu = hws[0];
	ccu->dev->of_node = ccu_node;
	for (i = 0; i < 2; i++) {
		cores[i]->ccu_node = ccu_node;
		cores[i]->core_mask = 0x00010001 << i;
		jobs[i] = rk_mpp_kunit_alloc_job(test, session, cores[i]);
		rk_mpp_hw_get(ccu);
		jobs[i]->rkvdec2.ccu = ccu;
	}

	/* A job holds the coordinator once, however often it asks. */
	for (i = 0; i < 2; i++) {
		KUNIT_ASSERT_EQ(test, rk_mpp_rkvdec2_acquire_ccu_power(jobs[0]), 0);
		KUNIT_EXPECT_EQ(test, ccu->io.count, 1U);
	}

	/* The second core does not turn on, so the first one is let go. */
	cores[1]->power.terminally_stopped = true;
	KUNIT_EXPECT_EQ(test, rk_mpp_core_hold_acquire(jobs[0], 0x00030003),
			-EIO);
	KUNIT_EXPECT_EQ(test, jobs[0]->rkvdec2.hold.count, 0U);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_EQ(test, cores[i]->io.count, 0U);
		KUNIT_EXPECT_EQ(test, refcount_read(&cores[i]->admit.refs), 1U);
	}
	cores[1]->power.terminally_stopped = false;

	KUNIT_ASSERT_EQ(test, rk_mpp_core_hold_acquire(jobs[0], 0x00030003), 0);
	KUNIT_ASSERT_EQ(test, jobs[0]->rkvdec2.hold.count, 2U);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_PTR_EQ(test, jobs[0]->rkvdec2.hold.cores[i],
				    cores[i]);
		KUNIT_EXPECT_EQ(test, cores[i]->io.count, 1U);
		KUNIT_EXPECT_EQ(test, refcount_read(&cores[i]->admit.refs), 2U);
		KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(cores[i], 0), 0);
		cores[i]->io.irq_status = 0x1;
	}

	/* The job that stays in the chain takes over the very same references. */
	for (i = 0; i < 2; i++) {
		rk_mpp_hard_ccu_add_job(jobs[i]);
		jobs[i]->rkvdec2.hard.started = true;
	}
	rk_mpp_rkvdec2_hard_ccu_release(jobs[0]);
	KUNIT_EXPECT_PTR_EQ(test, jobs[0]->rkvdec2.ccu, NULL);
	KUNIT_EXPECT_FALSE(test, jobs[0]->rkvdec2.ccu_powered);
	KUNIT_EXPECT_FALSE(test, jobs[0]->rkvdec2.hard.started);
	KUNIT_EXPECT_FALSE(test, jobs[0]->rkvdec2.hard.listed);
	KUNIT_EXPECT_EQ(test, jobs[0]->rkvdec2.hold.count, 0U);
	KUNIT_EXPECT_EQ(test, ccu->io.count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 2U);
	KUNIT_ASSERT_EQ(test, jobs[1]->rkvdec2.hold.count, 2U);
	for (i = 0; i < 2; i++) {
		KUNIT_EXPECT_PTR_EQ(test, jobs[1]->rkvdec2.hold.cores[i],
				    cores[i]);
		KUNIT_EXPECT_EQ(test, cores[i]->io.count, 1U);
		KUNIT_EXPECT_EQ(test, refcount_read(&cores[i]->admit.refs), 2U);
	}

	/* One that has a hold needs no second one. */
	rk_mpp_hw_get(ccu);
	jobs[0]->rkvdec2.ccu = ccu;
	KUNIT_ASSERT_EQ(test, rk_mpp_core_hold_acquire(jobs[0], 0x00010001), 0);
	KUNIT_EXPECT_EQ(test, jobs[0]->rkvdec2.hold.count, 1U);
	KUNIT_EXPECT_EQ(test, cores[0]->io.count, 2U);
	rk_mpp_hard_ccu_add_job(jobs[0]);
	jobs[0]->rkvdec2.hard.started = true;
	rk_mpp_rkvdec2_hard_ccu_release(jobs[0]);
	KUNIT_EXPECT_EQ(test, jobs[0]->rkvdec2.hold.count, 0U);
	KUNIT_EXPECT_EQ(test, jobs[1]->rkvdec2.hold.count, 2U);
	KUNIT_EXPECT_EQ(test, cores[0]->io.count, 1U);
	KUNIT_EXPECT_TRUE(test, cores[0]->io.window_open);
	KUNIT_EXPECT_EQ(test, cores[0]->io.irq_status, 1U);

	/*
	 * The last one lets everything go, and only once.  No interrupt handler
	 * may touch a register when the clocks are off.
	 */
	for (i = 0; i < 2; i++)
		rk_mpp_rkvdec2_hard_ccu_release(jobs[1]);
	KUNIT_EXPECT_PTR_EQ(test, jobs[1]->rkvdec2.ccu, NULL);
	KUNIT_EXPECT_EQ(test, jobs[1]->rkvdec2.hold.count, 0U);
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->hard->jobs));
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		KUNIT_EXPECT_EQ(test, hws[i]->io.count, 0U);
		KUNIT_EXPECT_FALSE(test, hws[i]->io.window_open);
		KUNIT_EXPECT_EQ(test, hws[i]->io.irq_status, 0U);
		KUNIT_EXPECT_EQ(test, refcount_read(&hws[i]->admit.refs), 1U);
		list_del_init(&hws[i]->admit.link);
	}
}

static void rk_mpp_rkvdec2_ccu_relink_unfinished_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *table0;
	u32 *table1;
	u32 *table2;

	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	job0 = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	job1 = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	job2 = rk_mpp_kunit_alloc_job(test, NULL,
				      rk_mpp_kunit_alloc_hard_hw(test, false));
	table0 = kunit_kcalloc(test, info->table_words, sizeof(*table0),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table0);
	table1 = kunit_kcalloc(test, info->table_words, sizeof(*table1),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table1);
	table2 = kunit_kcalloc(test, info->table_words, sizeof(*table2),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table2);

	job0->rkvdec2.hard.desc = table0;
	job0->rkvdec2.hard.desc_iova = 0x1000;
	job1->rkvdec2.hard.desc = table1;
	job1->rkvdec2.hard.desc_iova = 0x2000;
	job2->rkvdec2.hard.desc = table2;
	job2->rkvdec2.hard.desc_iova = 0x3000;

	list_add_tail(&job0->rkvdec2.hard.node, &ccu->hard->jobs);
	list_add_tail(&job1->rkvdec2.hard.node, &ccu->hard->jobs);
	list_add_tail(&job2->rkvdec2.hard.node, &ccu->hard->jobs);
	job0->rkvdec2.hard.listed = true;
	job1->rkvdec2.hard.listed = true;
	job2->rkvdec2.hard.listed = true;
	table0[info->next_word] = 0x2000;
	table1[info->next_word] = 0x3000;
	table2[info->next_word] = 0x4000;
	table1[info->irq_status_word] = 0x80;

	rk_mpp_hard_ccu_relink_unfinished(ccu);

	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0x3000U);
	KUNIT_EXPECT_EQ(test, table1[info->next_word], 0x3000U);
	KUNIT_EXPECT_EQ(test, table2[info->next_word], 0U);
}

static void rk_mpp_hard_ccu_get_jobs_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *jobs[RK_MPP_RKVDEC_MAX_CCU_CORES];
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *table0;
	u32 *table1;
	u32 *table2;
	u32 i;

	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	job0 = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	job1 = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	job2 = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	table0 = kunit_kcalloc(test, info->table_words, sizeof(*table0),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table0);
	table1 = kunit_kcalloc(test, info->table_words, sizeof(*table1),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table1);
	table2 = kunit_kcalloc(test, info->table_words, sizeof(*table2),
			       GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table2);

	job0->rkvdec2.hard.desc = table0;
	job1->rkvdec2.hard.desc = table1;
	job2->rkvdec2.hard.desc = table2;
	table1[info->irq_status_word] = 0x40;

	list_add_tail(&job0->rkvdec2.hard.node, &ccu->hard->jobs);
	list_add_tail(&job1->rkvdec2.hard.node, &ccu->hard->jobs);
	list_add_tail(&job2->rkvdec2.hard.node, &ccu->hard->jobs);

	KUNIT_ASSERT_EQ(test, rk_mpp_hard_ccu_get_jobs(ccu, false, jobs), 3U);
	KUNIT_EXPECT_PTR_EQ(test, jobs[0], job0);
	KUNIT_EXPECT_PTR_EQ(test, jobs[1], job1);
	KUNIT_EXPECT_PTR_EQ(test, jobs[2], job2);
	for (i = 0; i < 3; i++)
		rk_mpp_job_put(jobs[i]);

	KUNIT_ASSERT_EQ(test, rk_mpp_hard_ccu_get_jobs(ccu, true, jobs), 2U);
	KUNIT_EXPECT_PTR_EQ(test, jobs[0], job0);
	KUNIT_EXPECT_PTR_EQ(test, jobs[1], job2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job2->refs), 2);

	rk_mpp_job_put(job0);
	rk_mpp_job_put(job2);
}

static void rk_mpp_rkvdec2_ccu_descriptor_kunit(struct kunit *test)
{
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *hw;
	struct rk_mpp_job *job;
	u32 *ccu_regs;

	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	hw = rk_mpp_kunit_alloc_hard_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, NULL, hw);
	ccu_regs = kunit_kcalloc(test,
				 (RK_MPP_RKVDEC_CCU_CFG_DONE_BASE +
				  sizeof(*ccu_regs)) / sizeof(*ccu_regs),
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);

	job->rkvdec2.ccu = ccu;
	job->rkvdec2.hard.desc_iova = 0x12345000;
	job->rkvdec2.hard.has_desc = true;

	KUNIT_EXPECT_FALSE(test, READ_ONCE(job->rkvdec2.hard.started));
	rk_mpp_rkvdec2_write_ccu_doorbell(job, (void __iomem *)ccu_regs);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(job->rkvdec2.hard.started));
	KUNIT_EXPECT_EQ(test, hw->hard->running_desc, 0x12345000U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CFG_DONE_BASE /
				 sizeof(*ccu_regs)],
			(u32)RK_MPP_RKVDEC_CCU_CFG_DONE);
}

static void rk_mpp_rkvdec2_ccu_descriptor_core_mask_kunit(struct kunit *test)
{
	struct device_node *ccu_node;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct device *ccu_dev;
	struct rk_mpp_hw *ccu;
	u32 mask;

	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	srv = rk_mpp_kunit_alloc_service(test);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);

	ccu_dev->of_node = ccu_node;
	ccu->dev = ccu_dev;
	ccu->regs[0] = (void __iomem *)0x1;
	ccu->reg_size[0] = RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE + sizeof(u32);
	core0->srv = srv;
	core0->ccu_node = ccu_node;
	core0->core_mask = 0x00010001;
	core0->admit.online = true;
	core1->ccu_node = ccu_node;
	core1->core_mask = 0x00020002;
	core1->admit.online = true;
	INIT_LIST_HEAD(&ccu->admit.link);
	list_add_tail(&core0->admit.link, &srv->hw_list);
	list_add_tail(&core1->admit.link, &srv->hw_list);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_ccu_core_mask(srv, ccu, core0, &mask), 0);
	KUNIT_EXPECT_EQ(test, mask, 0x00030003U);

	core1->admit.online = false;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_ccu_core_mask(srv, ccu, core0, &mask), 0);
	KUNIT_EXPECT_EQ(test, mask, 0x00010001U);

	core1->admit.online = true;
	rk_mpp_kunit_set_hard_ccu(core1);
	core1->iommu.domain = kunit_kzalloc(test, 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core1->iommu.domain);
	rk_mpp_kunit_set_hard_ccu(core0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_ccu_core_mask(srv, ccu, core0, &mask),
			-EXDEV);
}

static void rk_mpp_rkvdec2_ccu_stop_command_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00010001),
			0x00010001U);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00020002),
			0x00020002U);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00030003),
			0x00030003U);
	/* High write-enable bits alone must never request a vacuous stop. */
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_stop_command(0x00030000), 0U);
}

static void rk_mpp_rkvdec2_fixed_rcb_link_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_hw *hw;
	u32 *regs;
	u32 *link;

	hw = rk_mpp_kunit_alloc_hard_hw(test, false);
	hw->rcb.iova = 0x80000000;
	hw->rcb.size = 0x400;
	hw->rcb.count = 2;
	regs = kunit_kcalloc(test, 160, sizeof(*regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, regs);
	link = kunit_kcalloc(test, 0x60 / sizeof(*link), sizeof(*link),
			     GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);

	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = 160 * sizeof(*regs);
	hw->regs[RK_MPP_RKVDEC_LINK_REGION] = (void __iomem *)link;
	hw->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 0x60;
	hw->rcb.descs[0].index = 10;
	hw->rcb.descs[0].size = 0x100;
	hw->rcb.descs[1].index = 12;
	hw->rcb.descs[1].size = 0x80;

	rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
	KUNIT_EXPECT_EQ(test, regs[10], 0x80000000U);
	KUNIT_EXPECT_EQ(test, regs[12], 0x80000100U);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			RK_MPP_RKVDEC_LINK_FIX_RCB,
			(u32)RK_MPP_RKVDEC_LINK_FIX_RCB);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			RK_MPP_RKVDEC_LINK_CCU_WORK_MODE,
			(u32)RK_MPP_RKVDEC_LINK_CCU_WORK_MODE);

	regs[10] = 0;
	rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
	KUNIT_EXPECT_EQ(test, regs[10], 0U);

	link[info->irq_base / sizeof(*link)] = 0;
	hw->rcb.size = 0x100;
	rk_mpp_rkvdec2_prepare_core_for_ccu(hw);
	KUNIT_EXPECT_EQ(test,
			link[info->irq_base / sizeof(*link)] &
			RK_MPP_RKVDEC_LINK_FIX_RCB, 0U);
}

/* A job on @hw that hard CCU started with a descriptor at @desc_iova. */
static struct rk_mpp_job *
rk_mpp_kunit_run_chain_job(struct kunit *test, struct rk_mpp_hw *hw,
			   dma_addr_t desc_iova)
{
	struct rk_mpp_session *session = rk_mpp_kunit_alloc_session(test, NULL);
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, session, hw);

	hw->hard->running_desc = lower_32_bits(desc_iova);
	rk_mpp_kunit_run_job(test, hw, job);

	return job;
}

static void rk_mpp_iommu_hard_ccu_fault_target_kunit(struct kunit *test)
{
	struct iommu_domain *domains;
	struct device_node *ccu_nodes;
	struct rk_mpp_hw *hws[4];
	struct rk_mpp_hw *source;
	struct rk_mpp_hw *owner;
	struct rk_mpp_hw *peer;
	struct rk_mpp_hw *other;
	struct rk_mpp_hw *target;
	struct rk_mpp_job *source_job;
	struct rk_mpp_job *owner_job;
	struct rk_mpp_job *peer_job;
	struct rk_mpp_job *other_job;
	u32 descriptor;
	u32 *link;
	u32 i;
	LIST_HEAD(fault_hws);

	domains = kunit_kcalloc(test, 2, sizeof(*domains), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domains);
	ccu_nodes = kunit_kcalloc(test, 2, sizeof(*ccu_nodes), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_nodes);
	/* Three cores of one decoder, and one of another. */
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		hws[i] = rk_mpp_kunit_alloc_hard_hw(test, false);
		hws[i]->iommu.domain = &domains[i / 3];
		hws[i]->ccu_node = &ccu_nodes[i / 3];
		rk_mpp_kunit_set_hard_ccu(hws[i]);
		list_add_tail(&hws[i]->iommu.fault_link, &fault_hws);
	}
	source = hws[0];
	owner = hws[1];
	peer = hws[2];
	other = hws[3];

	link = kunit_kcalloc(test, 2, sizeof(*link), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, link);
	source->regs[RK_MPP_RKVDEC_LINK_REGION] = (void __iomem *)link;
	source->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 2 * sizeof(*link);
	link[RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE / sizeof(*link)] = 0x12345678;
	/* Nobody runs a chain.  Being powered is not enough: it may be in reset. */
	source->io.count = 1;
	descriptor = 0xa5a5a5a5;
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, source);
	KUNIT_EXPECT_EQ(test, descriptor, 0xa5a5a5a5U);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(source, 0), 0);
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, source);
	KUNIT_EXPECT_EQ(test, descriptor, 0x12345678U);

	owner_job = rk_mpp_kunit_run_chain_job(test, owner, 0x2000);
	peer_job = rk_mpp_kunit_run_chain_job(test, peer, 0x3000);
	other_job = rk_mpp_kunit_run_chain_job(test, other, 0x4000);

	link[RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE / sizeof(*link)] = 0x3000;
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, peer);
	link[RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE / sizeof(*link)] = 0xdead;
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, owner);
	rk_mpp_hw_close_window(source);
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, owner);
	/* The chain does not have a job that is only on its way into it. */
	owner->hard->running_desc = 0;
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, peer);
	owner->hard->running_desc = 0x2000;

	source_job = rk_mpp_kunit_run_chain_job(test, source, 0x1000);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_open_window(source, 0), 0);
	link[RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE / sizeof(*link)] = 0x1000;
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, source);

	/* A core of another engine is never the owner. */
	source->group_ops = NULL;
	link[RK_MPP_RKVDEC_LINK_CFG_ADDR_BASE / sizeof(*link)] = 0x1000;
	target = peer->group_ops->fault_owner(peer, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, owner);

	rk_mpp_kunit_drop_job(test, source, source_job);
	rk_mpp_kunit_drop_job(test, owner, owner_job);
	rk_mpp_kunit_drop_job(test, peer, peer_job);
	rk_mpp_kunit_drop_job(test, other, other_job);
}

static atomic_t rk_mpp_kunit_iotlb_flush_count;

static void rk_mpp_kunit_count_iotlb_flush(struct iommu_domain *domain)
{
	atomic_inc(&rk_mpp_kunit_iotlb_flush_count);
}

static void rk_mpp_cluster_dma_recovery_kunit(struct kunit *test)
{
	static const struct iommu_domain_ops iommu_ops = {
		.flush_iotlb_all = rk_mpp_kunit_count_iotlb_flush,
	};
	struct rk_mpp_hw *hws[4];
	struct rk_mpp_dma_group *group0;
	struct rk_mpp_dma_group *group1;
	struct rk_mpp_service *srv;
	struct iommu_domain *domain0;
	struct iommu_domain *domain1;
	struct rk_mpp_hw *failed = NULL;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *core2;
	struct rk_mpp_hw *ccu;
	atomic_t *refreshes;

	srv = rk_mpp_kunit_alloc_service(test);
	group0 = kunit_kzalloc(test, sizeof(*group0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group0);
	group1 = kunit_kzalloc(test, sizeof(*group1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group1);
	domain0 = kunit_kzalloc(test, sizeof(*domain0), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain0);
	domain1 = kunit_kzalloc(test, sizeof(*domain1), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain1);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core2 = rk_mpp_kunit_alloc_hard_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);

	/*
	 * The fixture cores have no struct device, so the real providers
	 * cannot serve them. Providerless cores take the generic flush, which
	 * the fixture ops count once per refreshed participant.
	 */
	atomic_set(&rk_mpp_kunit_iotlb_flush_count, 0);
	domain0->ops = &iommu_ops;
	domain1->ops = &iommu_ops;
	group0->dma_domain = domain0;
	group1->dma_domain = domain1;
	core0->srv = srv;
	core0->iommu.group = group0;
	core0->iommu.domain = domain0;
	core0->iommu.provider = RK_MPP_IOMMU_NONE;
	core1->srv = srv;
	core1->iommu.group = group0;
	core1->iommu.domain = domain0;
	core1->iommu.provider = RK_MPP_IOMMU_NONE;
	core2->srv = srv;
	core2->iommu.group = group1;
	core2->iommu.domain = domain1;
	core2->iommu.provider = RK_MPP_IOMMU_NONE;
	ccu->srv = srv;
	refreshes = &srv->counters.iommu_refresh_count;

	/* The coordinator has no IOMMU here. */
	hws[0] = ccu;
	hws[1] = core0;
	hws[2] = core1;
	hws[3] = core2;
	KUNIT_ASSERT_EQ(test, rk_mpp_iommu_refresh_group(hws, 4, &failed), 0);
	KUNIT_EXPECT_PTR_EQ(test, failed, NULL);
	/* core1 shares group0 with core0 but owns a separately reset MMU. */
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 3);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 2);

	WRITE_ONCE(group1->isolated, true);
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh_group(hws, 4, &failed), -EIO);
	KUNIT_EXPECT_PTR_EQ(test, failed, core2);
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 5);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 3);
	WRITE_ONCE(group1->isolated, false);

	/* A domain that is not the one of the group fails before any refresh. */
	core0->iommu.domain = domain1;
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh_group(hws, 4, &failed),
			-EXDEV);
	KUNIT_EXPECT_PTR_EQ(test, failed, core0);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 3);
	core0->iommu.domain = domain0;

	/*
	 * A Rockchip restore can fail where the flush it replaced could not,
	 * and a sibling's failure must fail the group its owner already
	 * refreshed. The provider rejects the device-less core with -ENODEV.
	 */
	core1->iommu.provider = RK_MPP_IOMMU_ROCKCHIP;
	KUNIT_EXPECT_EQ(test, rk_mpp_iommu_refresh_group(hws, 4, &failed),
			-ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, failed, core1);
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 6);
	KUNIT_EXPECT_EQ(test, atomic_read(refreshes), 4);
}

/* A device that force_stop can stop: idle bus, reset line, power. */
static struct rk_mpp_hw *
rk_mpp_kunit_alloc_stoppable_hw(struct kunit *test, struct rk_mpp_service *srv,
				struct rk_mpp_kunit_reset_trace *trace,
				const char *name, bool coordinator)
{
	struct rk_mpp_hw *hw = rk_mpp_kunit_alloc_hard_hw(test, coordinator);
	size_t size = RK_MPP_RKVDEC_CACHE2_SIZE_BASE + sizeof(u32);
	u32 *regs = kunit_kzalloc(test, size, GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);
	regs[RK_MPP_RKVDEC_DEBUG_INT_BASE / sizeof(*regs)] =
		RK_MPP_RKVDEC_DEBUG_BUS_IDLE;
	hw->regs[0] = (void __iomem *)regs;
	hw->reg_size[0] = size;
	rk_mpp_kunit_set_match(hw, coordinator ? &rk_mpp_rkvdec2_ccu :
				   &rk_mpp_rkvdec2_core);
	hw->srv = srv;
	hw->admit.online = true;
	rk_mpp_kunit_add_power(test, hw, name);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_power_on(hw), 0);
	rk_mpp_kunit_add_reset(trace, hw);
	rk_mpp_kunit_restart_trace(trace, U32_MAX);

	return hw;
}

static int rk_mpp_kunit_force_stop(struct rk_mpp_hw *ccu)
{
	guard(mutex)(&ccu->hard->chain_lock);

	return rk_mpp_rkvdec2_force_stop_ccu(ccu);
}

static void rk_mpp_cluster_reset_group_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_hw *cores[2];
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	u32 *ccu_regs;
	u32 i;

	cores[0] = rk_mpp_kunit_alloc_stoppable_hw(test, srv, trace,
						   "mpp-stop-core0", false);
	cores[1] = rk_mpp_kunit_alloc_stoppable_hw(test, srv, trace,
						   "mpp-stop-core1", false);
	ccu = rk_mpp_kunit_alloc_stoppable_hw(test, srv, trace,
					      "mpp-stop-ccu", true);
	ccu_regs = (u32 *)ccu->regs[0];
	cores[0]->core_mask = 0x00010001;
	cores[1]->core_mask = 0x00020002;

	/* The job runs on one core and only keeps the other one powered. */
	job = rk_mpp_kunit_alloc_job(test, NULL, cores[0]);
	job->rkvdec2.ccu = ccu;
	ccu->hard->core_work = cores[0]->core_mask;
	memcpy(job->rkvdec2.hold.cores, cores, sizeof(cores));
	job->rkvdec2.hold.count = ARRAY_SIZE(cores);
	list_add_tail(&job->rkvdec2.hard.node, &ccu->hard->jobs);

	/* Both are stopped and reset, and the coordinator after them. */
	ccu_regs[RK_MPP_RKVDEC_CCU_WORK_BASE / sizeof(u32)] =
		RK_MPP_RKVDEC_CCU_WORK_EN;
	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_force_stop(ccu), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hard_ccu_usable(ccu));
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE / sizeof(u32)],
			rk_mpp_rkvdec2_stop_command(0x3));
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_WORK_BASE / sizeof(u32)], 0U);
	KUNIT_ASSERT_EQ(test, trace->count, 6U);
	for (i = 0; i < trace->count; i++) {
		KUNIT_EXPECT_PTR_EQ(test, trace->targets[i],
				    i % 3 < 2 ? cores[i % 3] : ccu);
		KUNIT_EXPECT_EQ(test, trace->deassert[i], i >= 3);
	}

	/* A core that was cut off for good stays out, and out of use. */
	rk_mpp_kunit_restart_trace(trace, U32_MAX);
	cores[1]->power.terminally_stopped = true;
	cores[1]->admit.failed = true;
	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_force_stop(ccu), 0);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hard_ccu_usable(ccu));
	KUNIT_ASSERT_EQ(test, trace->count, 4U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[0], cores[0]);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[1], ccu);
	cores[1]->power.terminally_stopped = false;
	cores[1]->admit.failed = false;

	/*
	 * An idle bus does not replace the reset.  Nothing here can cut the core
	 * off from memory either, so the job must not be given back.
	 */
	rk_mpp_kunit_restart_trace(trace, 1);
	for (i = 0; i < ARRAY_SIZE(cores); i++)
		cores[i]->io.count = 0;
	ccu->io.count = 0;
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_force_stop(ccu), -EIO);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hard_ccu_usable(ccu));
	KUNIT_EXPECT_EQ(test, trace->count, 5U);
	KUNIT_EXPECT_FALSE(test, cores[0]->admit.failed);
	KUNIT_EXPECT_TRUE(test, cores[1]->admit.failed);
	KUNIT_EXPECT_TRUE(test, ccu->admit.failed);
}

/**
 * struct rk_mpp_kunit_stop_case - what can go wrong when a chain is stopped
 * @name: the case
 * @fail_reset: which move of a reset line fails, counted from 1
 * @cut_off: who is isolated from memory already; bit 2 is the coordinator
 * @not_held: nobody holds the second core, but the coordinator may use it
 * @running: which cores do not stop when the coordinator tells them to
 * @usable: the chain can go on; if not, the whole decoder is out of use
 * @ret: 0 if the jobs can be ended
 * @again: what the next stop returns
 */
struct rk_mpp_kunit_stop_case {
	const char *name;
	u32 fail_reset;
	u32 cut_off;
	bool not_held;
	u32 running;
	bool usable;
	int ret;
	int again;
};

static const struct rk_mpp_kunit_stop_case rk_mpp_kunit_stop_cases[] = {
	{ .name = "all stop", .usable = true },
	{ .name = "a core runs until it is reset", .running = 0x2,
	  .usable = true },
	{ .name = "a core stays in reset", .fail_reset = 5,
	  .ret = -EIO, .again = -EIO },
	{ .name = "a core stays in reset, only the coordinator is cut off",
	  .fail_reset = 5, .cut_off = 0x4, .ret = -EIO, .again = -EIO },
	{ .name = "a core stays in reset, all are cut off", .fail_reset = 5,
	  .cut_off = 0x7 },
	{ .name = "an IOMMU is not refreshed", .cut_off = 0x1, .again = -EIO },
	{ .name = "a core that nobody holds", .not_held = true, .cut_off = 0x5,
	  .again = -ENODEV },
	{ .name = "a core that nobody holds runs on", .not_held = true,
	  .cut_off = 0x5, .running = 0x2, .ret = -ENODEV, .again = -ENODEV },
};

KUNIT_ARRAY_PARAM_DESC(rk_mpp_kunit_stop, rk_mpp_kunit_stop_cases, name);

struct rk_mpp_kunit_lock_holder {
	struct work_struct work;
	struct completion held;
	struct mutex *lock;
};

static void rk_mpp_kunit_hold_lock(struct work_struct *work)
{
	struct rk_mpp_kunit_lock_holder *holder =
		container_of(work, struct rk_mpp_kunit_lock_holder, work);

	guard(mutex)(holder->lock);
	complete(&holder->held);
	msleep(20);
}

/* One frame of a chain was killed.  The other one is sent again. */
static void rk_mpp_hard_ccu_resend_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_reset_trace *trace = rk_mpp_kunit_trace_resets(test);
	struct rk_mpp_service *srv = rk_mpp_kunit_alloc_service(test);
	struct rk_mpp_end end = { .reason = RK_MPP_END_TIMEOUT };
	struct rk_mpp_kunit_lock_holder holder;
	struct rk_mpp_hw *cores[2];
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	u32 *ccu_regs;
	u64 generation;
	u32 i;

	cores[0] = rk_mpp_kunit_alloc_stoppable_hw(test, srv, trace,
						   "mpp-resend-core0", false);
	cores[1] = rk_mpp_kunit_alloc_stoppable_hw(test, srv, trace,
						   "mpp-resend-core1", false);
	ccu = rk_mpp_kunit_alloc_stoppable_hw(test, srv, trace,
					      "mpp-resend-ccu", true);
	ccu_regs = (u32 *)ccu->regs[0];
	for (i = 0; i < ARRAY_SIZE(cores); i++) {
		cores[i]->regs[RK_MPP_RKVDEC_LINK_REGION] =
			(void __iomem *)kunit_kzalloc(test, 0x60, GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test,
				      (void __force *)cores[i]->regs[RK_MPP_RKVDEC_LINK_REGION]);
		cores[i]->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 0x60;
		cores[i]->core_mask = 0x00010001 << i;
	}

	job = rk_mpp_kunit_alloc_job(test, rk_mpp_kunit_alloc_session(test, srv),
				     cores[1]);
	job->rkvdec2.ccu = ccu;
	job->rkvdec2.ccu_powered = true;
	job->rkvdec2.hold.count = ARRAY_SIZE(cores);
	memcpy(job->rkvdec2.hold.cores, cores, sizeof(cores));
	job->rkvdec2.hard.has_desc = true;
	job->rkvdec2.hard.desc =
		kunit_kcalloc(test, rk_mpp_rkvdec2_vdpu381_link_info.table_words,
			      sizeof(u32), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job->rkvdec2.hard.desc);
	job->rkvdec2.hard.desc_iova = 0x12345000;
	ccu->hard->core_work = 0x30003;
	job->rkvdec2.hard.started = true;
	rk_mpp_hard_ccu_add_job(job);
	generation = rk_mpp_kunit_run_job(test, cores[1], job);

	/* Suspend, say, looks at the core just then.  The frame must not pay. */
	INIT_WORK_ONSTACK(&holder.work, rk_mpp_kunit_hold_lock);
	init_completion(&holder.held);
	holder.lock = &cores[1]->run_lock;
	mutex_lock(&ccu->hard->chain_lock);
	KUNIT_ASSERT_EQ(test, rk_mpp_rkvdec2_force_stop_ccu(ccu), 0);
	schedule_work(&holder.work);
	wait_for_completion(&holder.held);
	ccu->hard->peer_result = -ETIMEDOUT;
	rk_mpp_rkvdec2_hard_ccu_group_ops.ended(ccu, cores[0], &end, 0);
	KUNIT_EXPECT_EQ(test, ccu->hard->peer_result, 0);
	mutex_unlock(&ccu->hard->chain_lock);
	flush_work(&holder.work);
	destroy_work_on_stack(&holder.work);

	/* The chain was stopped once, and then the core of the frame again. */
	KUNIT_EXPECT_EQ(test, trace->count, 8U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[6], cores[1]);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_runs_generation(cores[1], generation + 1));
	KUNIT_EXPECT_EQ(test, job->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_STAGED);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE / sizeof(u32)],
			0x12345000U);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_WORK_BASE / sizeof(u32)],
			(u32)RK_MPP_RKVDEC_CCU_WORK_EN);
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CFG_DONE_BASE / sizeof(u32)],
			(u32)RK_MPP_RKVDEC_CCU_CFG_DONE);
	KUNIT_EXPECT_TRUE(test,
			  delayed_work_pending(&cores[1]->slot->timeout_work));
	KUNIT_EXPECT_TRUE(test, cores[0]->io.window_open);
	KUNIT_EXPECT_TRUE(test, cores[1]->io.window_open);
}

/* What the status word of a descriptor can say. */
#define RK_MPP_KUNIT_FRAME_DONE		0x2
#define RK_MPP_KUNIT_FRAME_BAD		0x12

/**
 * struct rk_mpp_kunit_chain - a decoder with two cores under hard CCU
 * @trace: its resets
 * @srv: the service
 * @session: owner of both jobs
 * @node: device tree node of the coordinator
 * @ccu: the coordinator
 * @cores: the cores
 * @cut_off: an IOMMU group that is isolated already
 * @jobs: the job of each core; the first one also holds the power of both cores
 * @generations: the numbers of their runs
 */
struct rk_mpp_kunit_chain {
	struct rk_mpp_kunit_reset_trace *trace;
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct device_node node;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *cores[2];
	struct rk_mpp_dma_group cut_off;
	struct rk_mpp_job *jobs[2];
	u64 generations[2];
};

static u32 *rk_mpp_kunit_regs(struct kunit *test, u32 words)
{
	u32 *regs = kunit_kcalloc(test, words, sizeof(*regs), GFP_KERNEL);

	KUNIT_ASSERT_NOT_NULL(test, regs);

	return regs;
}

static void rk_mpp_kunit_start_chain_job(struct kunit *test,
					 struct rk_mpp_kunit_chain *chain, u32 i)
{
	struct rk_mpp_hw *hw = chain->cores[i];
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, chain->session, hw);

	chain->jobs[i] = job;
	job->result = -EINPROGRESS;
	rk_mpp_hw_get(hw);
	job->reg_image.reg_words = 360;
	job->reg_image.regs = rk_mpp_kunit_regs(test, 360);
	job->reg_result.regions[0].reg_words = 360;
	job->reg_result.regions[0].regs = rk_mpp_kunit_regs(test, 360);
	KUNIT_ASSERT_EQ(test, rk_mpp_hw_start_job(hw, job), 0);
	chain->generations[i] = hw->slot->generation;
}

static struct rk_mpp_kunit_chain *rk_mpp_kunit_alloc_chain(struct kunit *test)
{
	static const char * const names[] = { "mpp-chain-core0", "mpp-chain-core1" };
	struct rk_mpp_kunit_chain *chain;
	struct rk_mpp_hw *hw;
	u32 i;

	chain = kunit_kzalloc(test, sizeof(*chain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, chain);
	chain->trace = rk_mpp_kunit_trace_resets(test);
	chain->srv = rk_mpp_kunit_alloc_service(test);
	chain->session = rk_mpp_kunit_alloc_session(test, chain->srv);
	/* Unregistering the device prints its node, so make it a complete one. */
	of_node_init(&chain->node);
	chain->node.full_name = "ccu";

	chain->ccu = rk_mpp_kunit_alloc_stoppable_hw(test, chain->srv, chain->trace,
						     "mpp-chain-ccu", true);
	chain->ccu->dev->of_node = &chain->node;
	chain->ccu->group_ops = &rk_mpp_rkvdec2_hard_ccu_group_ops;
	list_add_tail(&chain->ccu->admit.link, &chain->srv->hw_list);
	for (i = 0; i < ARRAY_SIZE(chain->cores); i++) {
		hw = rk_mpp_kunit_alloc_stoppable_hw(test, chain->srv, chain->trace,
						     names[i], false);
		rk_mpp_kunit_set_hard_ccu(hw);
		hw->regs[RK_MPP_RKVDEC_LINK_REGION] =
			(void __iomem *)rk_mpp_kunit_regs(test, 0x60 / sizeof(u32));
		hw->reg_size[RK_MPP_RKVDEC_LINK_REGION] = 0x60;
		hw->core_mask = 0x00010001 << i;
		hw->ccu_node = &chain->node;
		hw->hard->node_count = 2;
		hw->hard->node_size =
			rk_mpp_rkvdec2_link_node_size(&rk_mpp_rkvdec2_vdpu381_link_info);
		hw->hard->nodes_iova = 0x12340000 + i * 0x1000;
		hw->hard->nodes = kunit_kcalloc(test, 2, hw->hard->node_size,
						GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hw->hard->nodes);
		hw->hard->nodes_used = kunit_kzalloc(test, sizeof(long), GFP_KERNEL);
		KUNIT_ASSERT_NOT_NULL(test, hw->hard->nodes_used);
		list_add_tail(&hw->admit.link, &chain->srv->hw_list);
		chain->cores[i] = hw;
	}

	return chain;
}

static struct rk_mpp_kunit_chain *rk_mpp_kunit_start_chain(struct kunit *test)
{
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_alloc_chain(test);
	u32 i;

	for (i = 0; i < ARRAY_SIZE(chain->jobs); i++)
		rk_mpp_kunit_start_chain_job(test, chain, i);

	return chain;
}

static u32 rk_mpp_kunit_ccu_reg(struct rk_mpp_kunit_chain *chain, u32 offset)
{
	return readl(chain->ccu->regs[0] + offset);
}

/* The first job sets the coordinator up, the next one joins it. */
static void rk_mpp_hard_ccu_start_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_alloc_chain(test);
	const struct rk_mpp_end end = {
		.reason = RK_MPP_END_SHUTDOWN, .result = -ESHUTDOWN,
	};
	struct rk_mpp_hw *ccu = chain->ccu;
	struct rk_mpp_job *job;
	u32 *table;
	u32 i;

	rk_mpp_kunit_start_chain_job(test, chain, 0);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_CORE_WORK_BASE),
			0x30003U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_CTRL_BASE),
			(u32)RK_MPP_RKVDEC_CCU_AUTOGATE);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE),
			0x12340000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_LINK_MODE_BASE),
			(u32)RK_MPP_RKVDEC_LINK_ADD_CFG_NUM);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_WORK_BASE),
			(u32)RK_MPP_RKVDEC_CCU_WORK_EN);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_CFG_DONE_BASE),
			(u32)RK_MPP_RKVDEC_CCU_CFG_DONE);

	rk_mpp_kunit_start_chain_job(test, chain, 1);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_CFG_ADDR_BASE),
			0x12340000U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_LINK_MODE_BASE),
			(u32)(RK_MPP_RKVDEC_CCU_ADD_MODE |
			      RK_MPP_RKVDEC_LINK_ADD_CFG_NUM));
	table = chain->jobs[0]->rkvdec2.hard.desc;
	KUNIT_EXPECT_EQ(test, table[rk_mpp_rkvdec2_vdpu381_link_info.next_word],
			0x12341000U);

	/* One job holds the power of all cores, and each has the coordinator's. */
	KUNIT_EXPECT_EQ(test, chain->jobs[0]->rkvdec2.hold.count, 2U);
	KUNIT_EXPECT_EQ(test, chain->jobs[1]->rkvdec2.hold.count, 0U);
	KUNIT_EXPECT_EQ(test, ccu->io.count, 1U + 2U);
	for (i = 0; i < ARRAY_SIZE(chain->cores); i++) {
		KUNIT_EXPECT_EQ(test, chain->cores[i]->io.count, 1U + 1U + 1U);
		KUNIT_EXPECT_EQ(test, chain->cores[i]->hard->running_desc,
				0x12340000U + i * 0x1000);
		KUNIT_EXPECT_TRUE(test,
				  delayed_work_pending(&chain->cores[i]->slot->timeout_work));
	}

	KUNIT_ASSERT_EQ(test, ccu->group_ops->leave(ccu, &end), 0);

	/* A coordinator that runs without a job is not one that can be used. */
	writel(RK_MPP_RKVDEC_CCU_WORK_EN,
	       ccu->regs[0] + RK_MPP_RKVDEC_CCU_WORK_BASE);
	job = rk_mpp_kunit_alloc_job(test, chain->session, chain->cores[0]);
	rk_mpp_hw_get(chain->cores[0]);
	job->reg_image = chain->jobs[0]->reg_image;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(chain->cores[0], job), -EBUSY);
	KUNIT_EXPECT_FALSE(test, job->rkvdec2.hard.started);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(chain->cores[0]));
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->hard->jobs));
	rk_mpp_job_complete(job, RK_MPP_END_START_FAILURE, -EBUSY);
	KUNIT_EXPECT_EQ(test, *chain->cores[0]->hard->nodes_used, 0UL);
	KUNIT_EXPECT_EQ(test, ccu->io.count, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 1);
	for (i = 0; i < ARRAY_SIZE(chain->cores); i++) {
		KUNIT_EXPECT_EQ(test, chain->cores[i]->io.count, 1U);
		KUNIT_EXPECT_EQ(test, refcount_read(&chain->cores[i]->admit.refs), 1);
	}
}

/* When may the jobs be ended, and which devices may work after that? */
static void rk_mpp_hard_ccu_stop_kunit(struct kunit *test)
{
	const struct rk_mpp_kunit_stop_case *param = test->param_value;
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_alloc_chain(test);
	struct rk_mpp_hw *hws[] = { chain->cores[0], chain->cores[1], chain->ccu };
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, chain->session, hws[0]);
	void __iomem *regs = chain->ccu->regs[0];
	u32 i;

	job->rkvdec2.ccu = chain->ccu;
	chain->ccu->hard->core_work = 0x30003;
	job->rkvdec2.hold.count = param->not_held ? 1 : 2;
	memcpy(job->rkvdec2.hold.cores, chain->cores, sizeof(chain->cores));
	rk_mpp_hard_ccu_add_job(job);
	writel(RK_MPP_RKVDEC_CCU_WORK_EN, regs + RK_MPP_RKVDEC_CCU_WORK_BASE);
	writel(param->running, regs + RK_MPP_RKVDEC_CCU_CORE_STA_BASE);
	chain->cut_off.isolated = true;
	for (i = 0; i < ARRAY_SIZE(hws); i++) {
		if (param->cut_off & BIT(i))
			hws[i]->iommu.group = &chain->cut_off;
	}
	if (param->not_held)
		rk_mpp_hw_close_window(hws[1]);
	rk_mpp_kunit_restart_trace(chain->trace, param->fail_reset - 1);

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_force_stop(chain->ccu), param->ret);
	KUNIT_EXPECT_EQ(test, rk_mpp_hard_ccu_usable(chain->ccu), param->usable);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_CORE_IDLE_BASE),
			rk_mpp_rkvdec2_stop_command(0x3));
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_WORK_BASE), 0U);
	for (i = 0; i < ARRAY_SIZE(hws); i++)
		KUNIT_EXPECT_EQ(test, hws[i]->admit.failed, !param->usable);

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_force_stop(chain->ccu), param->again);
	for (i = 0; i < ARRAY_SIZE(hws); i++)
		KUNIT_EXPECT_EQ(test, refcount_read(&hws[i]->admit.refs), 1);
}

/* A chain uses the cores that are held, not one that comes while it runs. */
static void rk_mpp_hard_ccu_late_core_kunit(struct kunit *test)
{
	const struct rk_mpp_end timeout = {
		.reason = RK_MPP_END_TIMEOUT, .result = -ETIMEDOUT,
	};
	const struct rk_mpp_end end = {
		.reason = RK_MPP_END_SHUTDOWN, .result = -ESHUTDOWN,
	};
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_alloc_chain(test);
	struct rk_mpp_hw **cores = chain->cores;
	u32 *table;

	cores[1]->admit.online = false;
	rk_mpp_kunit_start_chain_job(test, chain, 0);
	cores[1]->admit.online = true;
	rk_mpp_kunit_start_chain_job(test, chain, 1);

	/* The second job inherits what is held, and is sent again. */
	scoped_guard(spinlock_irq, &cores[0]->slot->lock)
		cores[0]->slot->deadline = jiffies;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_end_job(cores[0], &timeout), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(cores[1], chain->jobs[1]));
	KUNIT_EXPECT_EQ(test, chain->jobs[1]->rkvdec2.hold.count, 1U);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_kunit_ccu_reg(chain, RK_MPP_RKVDEC_CCU_CORE_WORK_BASE),
			0x10001U);

	/* But if it fails, its job cannot be sent again. */
	KUNIT_EXPECT_TRUE(test, rk_mpp_hard_ccu_usable(chain->ccu));
	cores[1]->admit.failed = true;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hard_ccu_usable(chain->ccu));
	cores[1]->admit.failed = false;

	/* When it has no job any more, stopping the chain does not take it. */
	rk_mpp_kunit_start_chain_job(test, chain, 0);
	table = chain->jobs[1]->rkvdec2.hard.desc;
	table[rk_mpp_rkvdec2_vdpu381_link_info.irq_status_word] =
		RK_MPP_KUNIT_FRAME_DONE;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq_thread(0, cores[1]), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, chain->jobs[1]->result, 0);
	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_force_stop(chain->ccu), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hard_ccu_usable(chain->ccu));

	KUNIT_EXPECT_EQ(test, chain->ccu->group_ops->leave(chain->ccu, &end), 0);
	KUNIT_EXPECT_EQ(test, chain->jobs[0]->result, -ESHUTDOWN);
}

/**
 * struct rk_mpp_kunit_chain_case - something ends the first job of a chain
 * @name: for the log
 * @reason: what; IRQ and SHUTDOWN come in through the hook that they really use
 * @result: what the job gets for this reason
 * @done: what the hardware wrote into the descriptors, 0 for a job in the works
 * @fail_reset: the reset line move that fails, counted from 1; 0 for none
 * @ccu_offline: the coordinator is being removed, or shut down
 * @both_canceled: the session cancels its other job as well
 * @ret: what the caller is told
 * @results: what the jobs get, -EINPROGRESS if they stay on their cores
 * @resent: the second job was started again
 * @resets: how many reset line moves there are
 * @timeouts: how many timeouts are counted
 */
struct rk_mpp_kunit_chain_case {
	const char *name;
	enum rk_mpp_end_reason reason;
	int result;
	u32 done[2];
	u32 fail_reset;
	bool ccu_offline;
	bool both_canceled;
	int ret;
	int results[2];
	bool resent;
	u32 resets;
	int timeouts;
};

/*
 * A stop of the chain moves six reset lines: two cores and the coordinator, there
 * and back.  Ending a job that did not finish, or sending one again, resets its
 * own core once more.
 */
static const struct rk_mpp_kunit_chain_case rk_mpp_kunit_chain_cases[] = {
	{ .name = "interrupt", .reason = RK_MPP_END_IRQ,
	  .done = { RK_MPP_KUNIT_FRAME_DONE },
	  .results = { 0, -EINPROGRESS } },
	{ .name = "interrupt for two", .reason = RK_MPP_END_IRQ,
	  .done = { RK_MPP_KUNIT_FRAME_DONE, RK_MPP_KUNIT_FRAME_DONE } },
	{ .name = "decode error", .reason = RK_MPP_END_IRQ,
	  .done = { RK_MPP_KUNIT_FRAME_BAD },
	  .results = { 0, -EIO }, .resets = 6 + 2 + 2 },
	{ .name = "decode error, chain does not stop", .reason = RK_MPP_END_IRQ,
	  .done = { RK_MPP_KUNIT_FRAME_BAD }, .fail_reset = 1,
	  .results = { -EINPROGRESS, -EINPROGRESS }, .resets = 5 },
	{ .name = "timeout", .reason = RK_MPP_END_TIMEOUT, .result = -ETIMEDOUT,
	  .results = { -ETIMEDOUT, -EINPROGRESS }, .resent = true,
	  .resets = 6 + 2 + 2, .timeouts = 1 },
	{ .name = "timeout, only the interrupt was missing",
	  .reason = RK_MPP_END_TIMEOUT, .result = -ETIMEDOUT,
	  .done = { RK_MPP_KUNIT_FRAME_DONE },
	  .results = { 0, -EINPROGRESS }, .resent = true, .resets = 6 + 2 + 2 },
	{ .name = "timeout, the other one is done", .reason = RK_MPP_END_TIMEOUT,
	  .result = -ETIMEDOUT, .done = { 0, RK_MPP_KUNIT_FRAME_DONE },
	  .results = { -ETIMEDOUT, 0 }, .resets = 6 + 2, .timeouts = 1 },
	{ .name = "timeout, coordinator goes", .reason = RK_MPP_END_TIMEOUT,
	  .result = -ETIMEDOUT, .ccu_offline = true,
	  .results = { -ETIMEDOUT, -ETIMEDOUT }, .resets = 6 + 2 + 6 + 2,
	  .timeouts = 1 },
	{ .name = "timeout after a decode error, coordinator goes",
	  .reason = RK_MPP_END_TIMEOUT, .result = -ETIMEDOUT,
	  .done = { RK_MPP_KUNIT_FRAME_BAD }, .ccu_offline = true,
	  .results = { 0, -EIO }, .resets = 6 + 2 + 6 + 2 },
	{ .name = "timeout, chain does not stop", .reason = RK_MPP_END_TIMEOUT,
	  .result = -ETIMEDOUT, .fail_reset = 1, .ret = -EIO,
	  .results = { -EINPROGRESS, -EINPROGRESS }, .resets = 5 },
	{ .name = "timeout, core does not stop", .reason = RK_MPP_END_TIMEOUT,
	  .result = -ETIMEDOUT, .fail_reset = 7, .ret = -EIO,
	  .results = { -EINPROGRESS, -ETIMEDOUT }, .resets = 6 + 1 + 6 + 2,
	  .timeouts = 1 },
	{ .name = "timeout, other core does not stop",
	  .reason = RK_MPP_END_TIMEOUT, .result = -ETIMEDOUT, .fail_reset = 9,
	  .results = { -ETIMEDOUT, -EINPROGRESS }, .resets = 6 + 2 + 1 + 6,
	  .timeouts = 1 },
	{ .name = "IOMMU fault", .reason = RK_MPP_END_IOMMU_FAULT, .result = -EIO,
	  .results = { -EIO, -EIO }, .resets = 6 + 2 + 6 + 2 },
	{ .name = "IOMMU fault of a frame that is done",
	  .reason = RK_MPP_END_IOMMU_FAULT, .result = -EIO,
	  .done = { RK_MPP_KUNIT_FRAME_DONE },
	  .results = { -EIO, -EIO }, .resets = 6 + 2 + 6 + 2 },
	{ .name = "session reset", .reason = RK_MPP_END_SESSION_RESET,
	  .result = -ECANCELED, .results = { -ECANCELED, -EINPROGRESS },
	  .resent = true, .resets = 6 + 2 + 2 },
	{ .name = "session reset for both", .reason = RK_MPP_END_SESSION_RESET,
	  .result = -ECANCELED, .both_canceled = true,
	  .results = { -ECANCELED, -ECANCELED }, .resets = 6 + 2 + 2 + 6 + 2 },
	{ .name = "shutdown", .reason = RK_MPP_END_SHUTDOWN, .result = -ESHUTDOWN,
	  .results = { -ESHUTDOWN, -ESHUTDOWN }, .resets = 6 + 2 + 2 },
	{ .name = "shutdown of the coordinator", .reason = RK_MPP_END_SHUTDOWN,
	  .result = -ESHUTDOWN, .ccu_offline = true,
	  .results = { -ESHUTDOWN, -ESHUTDOWN }, .resets = 6 + 2 + 2 },
	{ .name = "shutdown, chain does not stop", .reason = RK_MPP_END_SHUTDOWN,
	  .result = -ESHUTDOWN, .fail_reset = 1, .ret = -EIO,
	  .results = { -EINPROGRESS, -EINPROGRESS }, .resets = 5 },
	{ .name = "unbind, other core is not reset", .reason = RK_MPP_END_REMOVE,
	  .result = -ENODEV, .fail_reset = 2, .ret = -EIO,
	  .results = { -EINPROGRESS, -EINPROGRESS }, .resets = 5 },
	{ .name = "shutdown, core does not stop",
	  .reason = RK_MPP_END_SHUTDOWN, .result = -ESHUTDOWN, .fail_reset = 7,
	  .ret = -EIO, .results = { -EINPROGRESS, -ESHUTDOWN },
	  .resets = 6 + 1 + 2 },
	{ .name = "shutdown, other core does not stop",
	  .reason = RK_MPP_END_SHUTDOWN, .result = -ESHUTDOWN, .fail_reset = 9,
	  .ret = -EIO, .results = { -ESHUTDOWN, -EINPROGRESS },
	  .resets = 6 + 2 + 1 },
};

KUNIT_ARRAY_PARAM_DESC(rk_mpp_kunit_chain, rk_mpp_kunit_chain_cases, name);

static int rk_mpp_kunit_end_first(struct kunit *test,
				  struct rk_mpp_kunit_chain *chain,
				  const struct rk_mpp_kunit_chain_case *param)
{
	const struct rk_mpp_end end = {
		.reason = param->reason, .result = param->result,
	};
	struct rk_mpp_hw *hw = chain->cores[0];

	switch (param->reason) {
	case RK_MPP_END_IRQ:
		hw->io.irq_status = param->done[0];
		KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq_thread(0, hw), IRQ_HANDLED);
		return 0;
	case RK_MPP_END_REMOVE:
		list_del_init(&hw->admit.link);
		fallthrough;
	case RK_MPP_END_SHUTDOWN:
		if (param->ccu_offline)
			hw = chain->ccu;
		hw->admit.online = false;
		return hw->group_ops->leave(hw, &end);
	case RK_MPP_END_IOMMU_FAULT:
		KUNIT_ASSERT_TRUE(test, rk_mpp_hw_mark_iommu_fault(hw));
		break;
	default:
		scoped_guard(spinlock_irq, &hw->slot->lock)
			hw->slot->deadline = jiffies;
		break;
	}

	return rk_mpp_hw_end_job(hw, &end);
}

/* Every way for one job of a chain to end, and what becomes of the other one. */
static void rk_mpp_hard_ccu_end_kunit(struct kunit *test)
{
	const struct rk_mpp_kunit_chain_case *param = test->param_value;
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_start_chain(test);
	void __iomem *work = chain->ccu->regs[0] + RK_MPP_RKVDEC_CCU_WORK_BASE;
	u32 left = 0;
	u32 i;

	for (i = 0; i < ARRAY_SIZE(chain->jobs); i++) {
		u32 *table = chain->jobs[i]->rkvdec2.hard.desc;

		table[rk_mpp_rkvdec2_vdpu381_link_info.irq_status_word] =
			param->done[i];
	}
	chain->ccu->admit.online = !param->ccu_offline;
	chain->jobs[1]->canceled = param->both_canceled;
	/*
	 * If the first core cannot be stopped, it may be working on either job.
	 * That the other one is cut off from memory does not help its job.
	 */
	chain->cut_off.isolated = true;
	if (param->fail_reset == 1)
		chain->cores[1]->iommu.group = &chain->cut_off;
	rk_mpp_kunit_restart_trace(chain->trace, param->fail_reset - 1);

	KUNIT_EXPECT_EQ(test, rk_mpp_kunit_end_first(test, chain, param),
			param->ret);
	KUNIT_EXPECT_EQ(test, chain->trace->count, param->resets);
	KUNIT_EXPECT_EQ(test, atomic_read(&chain->srv->counters.timeout_count),
			param->timeouts);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&chain->ccu->hard->chain_lock));
	/* It may still use the memory of its job. */
	if (param->ret && param->results[0] == -EINPROGRESS)
		KUNIT_EXPECT_TRUE(test, chain->cores[0]->admit.failed);

	for (i = 0; i < ARRAY_SIZE(chain->jobs); i++) {
		struct rk_mpp_hw *hw = chain->cores[i];
		struct rk_mpp_job *job = chain->jobs[i];
		struct delayed_work *timer = &hw->slot->timeout_work;

		KUNIT_EXPECT_EQ(test, job->result, param->results[i]);
		if (param->results[i] == -EINPROGRESS) {
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, job));
			KUNIT_EXPECT_TRUE(test, job->rkvdec2.hard.listed);
			KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
			left++;
		} else {
			KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
			KUNIT_EXPECT_FALSE(test, delayed_work_pending(timer));
			KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
			KUNIT_EXPECT_PTR_EQ(test, job->rkvdec2.ccu, NULL);
			KUNIT_EXPECT_EQ(test, hw->hard->running_desc, 0U);
		}
		if (i && param->resent) {
			KUNIT_EXPECT_TRUE(test, delayed_work_pending(timer));
			KUNIT_EXPECT_EQ(test, hw->slot->generation,
					chain->generations[i] + 1);
		}
	}

	/* Nobody waits for a chain that was stopped and not started again. */
	KUNIT_EXPECT_EQ(test, readl(work),
			left && (param->resent || !param->resets) ?
			(u32)RK_MPP_RKVDEC_CCU_WORK_EN : 0);
	if (left)
		return;
	/* All that the jobs held is free again. */
	KUNIT_EXPECT_EQ(test, chain->ccu->io.count, 1U);
	KUNIT_EXPECT_EQ(test, refcount_read(&chain->ccu->admit.refs), 1);
	for (i = 0; i < ARRAY_SIZE(chain->cores); i++) {
		KUNIT_EXPECT_EQ(test, chain->cores[i]->io.count, 1U);
		KUNIT_EXPECT_EQ(test, refcount_read(&chain->cores[i]->admit.refs), 1);
	}
}

/*
 * The first core interrupts for a frame that the second one holds, and a new job
 * is started on it before its interrupt thread runs.  That wipes the status, but
 * the descriptor still says that the frame is done.
 */
static void rk_mpp_hard_ccu_wiped_status_kunit(struct kunit *test)
{
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_alloc_chain(test);
	const struct rk_mpp_end end = {
		.reason = RK_MPP_END_SHUTDOWN, .result = -ESHUTDOWN,
	};
	struct rk_mpp_hw *hw = chain->cores[0];
	u32 *table;

	rk_mpp_kunit_start_chain_job(test, chain, 1);
	table = chain->jobs[1]->rkvdec2.hard.desc;
	table[rk_mpp_rkvdec2_vdpu381_link_info.irq_status_word] =
		RK_MPP_KUNIT_FRAME_DONE;
	hw->io.irq_status = RK_MPP_KUNIT_FRAME_DONE;
	rk_mpp_kunit_start_chain_job(test, chain, 0);
	KUNIT_ASSERT_EQ(test, hw->io.irq_status, 0U);

	KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq_thread(0, hw), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, chain->jobs[1]->result, 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(chain->cores[1]));
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, chain->jobs[0]));
	KUNIT_EXPECT_EQ(test, atomic_read(&chain->srv->counters.spurious_irq_count),
			0);

	/* Now it is spurious. */
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq_thread(0, hw), IRQ_HANDLED);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(hw, chain->jobs[0]));
	KUNIT_EXPECT_EQ(test, atomic_read(&chain->srv->counters.spurious_irq_count),
			1);

	KUNIT_EXPECT_EQ(test, hw->group_ops->leave(hw, &end), 0);
	KUNIT_EXPECT_EQ(test, chain->jobs[0]->result, -ESHUTDOWN);
}

/* Unbind and shutdown end what the chain works on, and nothing else. */
static void rk_mpp_hard_ccu_leave_kunit(struct kunit *test)
{
	const struct rk_mpp_end peer_failed = {
		.reason = RK_MPP_END_CCU_DEPENDENT_ABORT, .result = -EIO,
	};
	const struct rk_mpp_end remove = {
		.reason = RK_MPP_END_REMOVE, .result = -ENODEV,
	};
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_start_chain(test);
	struct rk_mpp_service *srv = chain->srv;
	struct rk_mpp_hw **cores = chain->cores;
	struct rk_mpp_hw *ccu = chain->ccu;
	struct rk_mpp_job *queued;
	u32 resets;

	queued = rk_mpp_kunit_alloc_job(test, chain->session, cores[1]);
	queued->result = -EINPROGRESS;
	scoped_guard(mutex, &srv->sched_lock) {
		list_add_tail(&queued->sched_link, &srv->queued_jobs);
		atomic_inc(&cores[1]->admit.queued);
	}

	/* Ending the peers of a job leaves that job on its core. */
	KUNIT_ASSERT_EQ(test, rk_mpp_kunit_force_stop(ccu), 0);
	scoped_guard(mutex, &ccu->hard->chain_lock)
		KUNIT_EXPECT_EQ(test, rk_mpp_hard_ccu_end_jobs(ccu, cores[0],
							       &peer_failed), 0);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_runs_job(cores[0], chain->jobs[0]));
	KUNIT_EXPECT_EQ(test, chain->jobs[1]->result, -EIO);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(cores[1]));

	/* The job is on the other core, but it may be this one that works on it. */
	scoped_guard(mutex, &srv->hw_lock)
		list_del_init(&cores[1]->admit.link);
	cores[1]->admit.online = false;
	KUNIT_EXPECT_EQ(test, cores[1]->group_ops->leave(cores[1], &remove), 0);
	KUNIT_EXPECT_EQ(test, chain->jobs[0]->result, -ENODEV);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(cores[0]));
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->hard->jobs));

	/* Without a chain nothing is touched, and the queue is not ours. */
	resets = chain->trace->count;
	KUNIT_EXPECT_EQ(test, cores[0]->group_ops->leave(cores[0], &remove), 0);
	KUNIT_EXPECT_EQ(test, ccu->group_ops->leave(ccu, &remove), 0);
	KUNIT_EXPECT_EQ(test, chain->trace->count, resets);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&ccu->hard->chain_lock));
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -EINPROGRESS);

	guard(mutex)(&srv->sched_lock);
	list_del_init(&queued->sched_link);
	atomic_dec(&cores[1]->admit.queued);
}

/* A coordinator that was probed for soft CCU has no chain that a core can use. */
static void rk_mpp_hard_ccu_soft_coordinator_kunit(struct kunit *test)
{
	const struct rk_mpp_end end = {
		.reason = RK_MPP_END_REMOVE, .result = -ENODEV,
	};
	struct rk_mpp_kunit_chain *chain = rk_mpp_kunit_alloc_chain(test);
	struct rk_mpp_hw *hw = chain->cores[0];
	struct rk_mpp_hw *ccu = chain->ccu;
	struct rk_mpp_job *job;

	ccu->hard = NULL;
	ccu->group_ops = NULL;
	job = rk_mpp_kunit_alloc_job(test, chain->session, hw);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_start_job(hw, job), -ENODEV);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(hw));
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_irq_thread(0, hw), IRQ_HANDLED);
	KUNIT_EXPECT_EQ(test, hw->group_ops->leave(hw, &end), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

static struct kunit_case rk_mpp_rkvdec2_hard_ccu_test_cases[] = {
	KUNIT_CASE(rk_mpp_rkvdec2_hard_ccu_dma_domain_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_table_ownership_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_running_list_kunit),
	KUNIT_CASE(rk_mpp_hard_ccu_frame_status_kunit),
	KUNIT_CASE(rk_mpp_core_hold_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_relink_unfinished_kunit),
	KUNIT_CASE(rk_mpp_hard_ccu_get_jobs_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_descriptor_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_descriptor_core_mask_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_stop_command_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_fixed_rcb_link_kunit),
	KUNIT_CASE(rk_mpp_iommu_hard_ccu_fault_target_kunit),
	KUNIT_CASE(rk_mpp_cluster_dma_recovery_kunit),
	KUNIT_CASE(rk_mpp_cluster_reset_group_kunit),
	KUNIT_CASE_PARAM(rk_mpp_hard_ccu_stop_kunit, rk_mpp_kunit_stop_gen_params),
	KUNIT_CASE(rk_mpp_hard_ccu_resend_kunit),
	KUNIT_CASE(rk_mpp_hard_ccu_start_kunit),
	KUNIT_CASE(rk_mpp_hard_ccu_late_core_kunit),
	KUNIT_CASE_PARAM(rk_mpp_hard_ccu_end_kunit, rk_mpp_kunit_chain_gen_params),
	KUNIT_CASE(rk_mpp_hard_ccu_wiped_status_kunit),
	KUNIT_CASE(rk_mpp_hard_ccu_leave_kunit),
	KUNIT_CASE(rk_mpp_hard_ccu_soft_coordinator_kunit),
	{}
};

static struct kunit_suite rk_mpp_rkvdec2_hard_ccu_test_suite = {
	.name = "rk_mpp_rewrite_rkvdec2_hard_ccu",
	.test_cases = rk_mpp_rkvdec2_hard_ccu_test_cases,
};

kunit_test_suite(rk_mpp_rkvdec2_hard_ccu_test_suite);
