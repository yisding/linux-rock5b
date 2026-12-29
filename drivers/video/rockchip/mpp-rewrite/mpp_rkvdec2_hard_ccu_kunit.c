// SPDX-License-Identifier: GPL-2.0-only
/* KUnit tests for mpp_rkvdec2_hard_ccu.c. */

#include "mpp.h"
#include "mpp_fixtures_kunit.h"
#include "mpp_iommu.h"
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

static void rk_mpp_rkvdec2_link_table_ccu_ref_kunit(struct kunit *test)
{
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;

	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);

	job->rkvdec2.ccu = ccu;

	rk_mpp_rkvdec2_hard_ccu_release(job);

	KUNIT_EXPECT_PTR_EQ(test, job->rkvdec2.ccu, NULL);
	KUNIT_EXPECT_TRUE(test, completion_done(&ccu->admit.released));
}

static void rk_mpp_rkvdec2_ccu_running_list_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *done;
	u32 *table0;
	u32 *table1;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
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

	cluster->coordinator = ccu;
	ccu->admit.cluster = cluster;
	core->admit.cluster = cluster;
	job0->rkvdec2.ccu = ccu;
	job0->rkvdec2.hard.desc = table0;
	job0->rkvdec2.hard.desc_iova = 0x1000;
	job1->rkvdec2.ccu = ccu;
	job1->rkvdec2.hard.desc = table1;
	job1->rkvdec2.hard.desc_iova = 0x2000;

	core->admit.cluster = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_add_ccu_job(cluster, job0),
			-EXDEV);
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->hard->jobs));
	core->admit.cluster = cluster;
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_add_ccu_job(cluster, job0), 0);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0U);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_add_ccu_job(cluster, job1), 0);
	KUNIT_EXPECT_TRUE(test, job0->rkvdec2.hard.listed);
	KUNIT_EXPECT_TRUE(test, job1->rkvdec2.hard.listed);
	scoped_guard(mutex, &ccu->ccu_recovery_lock)
		KUNIT_EXPECT_TRUE(test, rk_mpp_hw_has_ccu_chain(ccu));
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0x2000U);
	KUNIT_EXPECT_EQ(test, table1[info->next_word], 0U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_first_done_job(cluster, ccu),
			    NULL);

	table1[info->irq_status_word] = 0x1234;
	done = rk_mpp_cluster_first_done_job(cluster, ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 2);
	refcount_dec(&job1->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);

	table0[info->irq_status_word] = 0x5678;
	done = rk_mpp_cluster_first_done_job(cluster, ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job0);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 2);
	refcount_dec(&job0->refs);

	KUNIT_EXPECT_FALSE(test,
			   rk_mpp_cluster_remove_ccu_job(cluster, job1, ccu));
	KUNIT_EXPECT_FALSE(test, job1->rkvdec2.hard.listed);
	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0U);
	done = rk_mpp_cluster_first_done_job(cluster, ccu);
	KUNIT_EXPECT_PTR_EQ(test, done, job0);
	refcount_dec(&job0->refs);

	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_cluster_remove_ccu_job(cluster, job0, ccu));
	KUNIT_EXPECT_FALSE(test, job0->rkvdec2.hard.listed);
	KUNIT_EXPECT_TRUE(test, list_empty(&ccu->hard->jobs));

	guard(mutex)(&ccu->ccu_recovery_lock);
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_has_ccu_chain(ccu));
	/* An encoder's coordinator is in a cluster too, but cannot chain. */
	ccu->hard = NULL;
	KUNIT_EXPECT_FALSE(test, rk_mpp_hw_has_ccu_chain(ccu));
}

static void rk_mpp_rkvdec2_ccu_job_done_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_job *job;
	u32 *table;

	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	table = kunit_kcalloc(test, info->table_words, sizeof(*table),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, table);

	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_ccu_job_done(NULL, info));
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_ccu_job_done(job, info));

	job->rkvdec2.hard.desc = table;
	KUNIT_EXPECT_FALSE(test, rk_mpp_rkvdec2_ccu_job_done(job, info));
	table[info->irq_status_word] = 0x40;
	KUNIT_EXPECT_TRUE(test, rk_mpp_rkvdec2_ccu_job_done(job, info));
}

static struct rk_mpp_cluster_power_lease *
rk_mpp_cluster_power_lease_kunit(struct kunit *test,
				 struct rk_mpp_cluster *cluster,
				 struct rk_mpp_hw **cores, u32 count)
{
	struct rk_mpp_cluster_power_lease *lease;
	u32 i;

	lease = kunit_kzalloc(test, struct_size(lease, cores, count),
			      GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, lease);
	refcount_set(&lease->refs, 1);
	lease->cluster = cluster;
	lease->core_count = count;
	for (i = 0; i < count; i++)
		lease->cores[i] = cores[i];

	return lease;
}

static void rk_mpp_rkvdec2_ccu_power_transfer_kunit(struct kunit *test)
{
	struct rk_mpp_cluster_power_lease *lease0;
	struct rk_mpp_cluster_power_lease *lease1;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *core2;
	struct rk_mpp_hw *cores[2];
	struct rk_mpp_job *from;
	struct rk_mpp_job *to;
	bool acquired_now = true;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core2 = rk_mpp_kunit_alloc_hard_hw(test, false);
	from = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	to = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	refcount_set(&core0->admit.refs, 2);
	refcount_set(&core1->admit.refs, 3);
	refcount_set(&core2->admit.refs, 4);
	atomic_set(&core0->power.count, 1);
	atomic_set(&core1->power.count, 2);
	atomic_set(&core2->power.count, 3);

	from->rkvdec2.ccu_powered = true;
	KUNIT_EXPECT_EQ(test,
			rk_mpp_rkvdec2_acquire_ccu_power(from, NULL,
							 &acquired_now),
			0);
	KUNIT_EXPECT_FALSE(test, acquired_now);
	KUNIT_EXPECT_TRUE(test, from->rkvdec2.ccu_powered);
	rk_mpp_rkvdec2_release_ccu_power(from, NULL);
	KUNIT_EXPECT_FALSE(test, from->rkvdec2.ccu_powered);
	rk_mpp_rkvdec2_release_ccu_power(from, NULL);
	KUNIT_EXPECT_FALSE(test, from->rkvdec2.ccu_powered);

	cluster->coordinator = ccu;
	ccu->admit.cluster = cluster;
	list_add_tail(&to->rkvdec2.hard.node, &ccu->hard->jobs);
	cores[0] = core0;
	cores[1] = core1;
	lease0 = rk_mpp_cluster_power_lease_kunit(test, cluster, cores,
						  ARRAY_SIZE(cores));
	from->rkvdec2.power_lease = lease0;

	rk_mpp_cluster_transfer_power_lease(cluster, from, ccu);

	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(from), 0U);
	KUNIT_EXPECT_PTR_EQ(test, from->rkvdec2.power_lease, NULL);
	KUNIT_EXPECT_PTR_EQ(test, to->rkvdec2.power_lease, lease0);
	KUNIT_EXPECT_PTR_EQ(test, lease0->cluster, cluster);
	KUNIT_EXPECT_EQ(test, refcount_read(&lease0->refs), 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(to), 2U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 0), core0);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 1), core1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core0->admit.refs), 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&core1->admit.refs), 3U);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->power.count), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&core1->power.count), 2);

	cores[0] = core2;
	lease1 = rk_mpp_cluster_power_lease_kunit(test, cluster, cores, 1);
	from->rkvdec2.power_lease = lease1;
	rk_mpp_cluster_transfer_power_lease(cluster, from, ccu);

	KUNIT_EXPECT_PTR_EQ(test, from->rkvdec2.power_lease, lease1);
	KUNIT_EXPECT_PTR_EQ(test, to->rkvdec2.power_lease, lease0);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(from), 1U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(from, 0), core2);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(to), 2U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 0), core0);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 1), core1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core2->admit.refs), 4U);
	KUNIT_EXPECT_EQ(test, atomic_read(&core2->power.count), 3);
}

static void rk_mpp_rkvdec2_release_power_transfer_kunit(struct kunit *test)
{
	struct rk_mpp_cluster_power_lease *lease;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *cores[2];
	struct rk_mpp_job *from;
	struct rk_mpp_job *to;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);
	from = rk_mpp_kunit_alloc_job(test, NULL, core0);
	to = rk_mpp_kunit_alloc_job(test, NULL, core1);

	cluster->coordinator = ccu;
	ccu->admit.cluster = cluster;
	core0->admit.cluster = cluster;
	core1->admit.cluster = cluster;
	list_add_tail(&from->rkvdec2.hard.node, &ccu->hard->jobs);
	list_add_tail(&to->rkvdec2.hard.node, &ccu->hard->jobs);
	from->rkvdec2.ccu = ccu;
	from->rkvdec2.hard.started = true;
	from->rkvdec2.hard.listed = true;
	cores[0] = core0;
	cores[1] = core1;
	lease = rk_mpp_cluster_power_lease_kunit(test, cluster, cores,
						 ARRAY_SIZE(cores));
	from->rkvdec2.power_lease = lease;

	rk_mpp_rkvdec2_hard_ccu_release(from);

	KUNIT_EXPECT_PTR_EQ(test, from->rkvdec2.ccu, NULL);
	KUNIT_EXPECT_FALSE(test, from->rkvdec2.hard.started);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(from), 0U);
	KUNIT_EXPECT_PTR_EQ(test, from->rkvdec2.power_lease, NULL);
	KUNIT_EXPECT_FALSE(test, from->rkvdec2.hard.listed);
	KUNIT_EXPECT_PTR_EQ(test, to->rkvdec2.power_lease, lease);
	KUNIT_EXPECT_EQ(test, refcount_read(&lease->refs), 1U);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_power_lease_core_count(to), 2U);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 0),
			    rk_mpp_job_hw(from));
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_cluster_power_lease_core(to, 1), core1);
	KUNIT_EXPECT_TRUE(test, completion_done(&ccu->admit.released));
}

static void rk_mpp_rkvdec2_ccu_relink_unfinished_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *table0;
	u32 *table1;
	u32 *table2;
	unsigned long flags;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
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

	cluster->coordinator = ccu;
	ccu->admit.cluster = cluster;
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

	spin_lock_irqsave(&ccu->hard->lock, flags);
	KUNIT_EXPECT_EQ(test,
			rk_mpp_cluster_relink_unfinished_locked(cluster, ccu),
			2U);
	spin_unlock_irqrestore(&ccu->hard->lock, flags);

	KUNIT_EXPECT_EQ(test, table0[info->next_word], 0x3000U);
	KUNIT_EXPECT_EQ(test, table1[info->next_word], 0x3000U);
	KUNIT_EXPECT_EQ(test, table2[info->next_word], 0U);
}

static void rk_mpp_rkvdec2_ccu_collect_unfinished_kunit(struct kunit *test)
{
	const struct rk_mpp_rkvdec2_link_info *info =
		&rk_mpp_rkvdec2_vdpu381_link_info;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_job **jobs = NULL;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_job *job2;
	u32 *table0;
	u32 *table1;
	u32 *table2;
	u32 count = 0;

	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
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

	cluster->coordinator = ccu;
	ccu->admit.cluster = cluster;
	job0->rkvdec2.hard.desc = table0;
	job1->rkvdec2.hard.desc = table1;
	job2->rkvdec2.hard.desc = table2;
	table1[info->irq_status_word] = 0x40;

	list_add_tail(&job0->rkvdec2.hard.node, &ccu->hard->jobs);
	list_add_tail(&job1->rkvdec2.hard.node, &ccu->hard->jobs);
	list_add_tail(&job2->rkvdec2.hard.node, &ccu->hard->jobs);

	KUNIT_EXPECT_EQ(test,
			rk_mpp_cluster_collect_unfinished_jobs(cluster, ccu,
							       &jobs, &count),
			0);
	KUNIT_ASSERT_EQ(test, count, 2U);
	KUNIT_ASSERT_NOT_NULL(test, jobs);
	KUNIT_EXPECT_PTR_EQ(test, jobs[0], job0);
	KUNIT_EXPECT_PTR_EQ(test, jobs[1], job2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job1->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job2->refs), 2);

	rk_mpp_job_put(job0);
	rk_mpp_job_put(job2);
	kfree(jobs);
}

static void rk_mpp_rkvdec2_ccu_descriptor_kunit(struct kunit *test)
{
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;
	u32 *ccu_regs;

	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	job = rk_mpp_kunit_alloc_job(test, NULL, NULL);
	ccu_regs = kunit_kcalloc(test,
				 (RK_MPP_RKVDEC_CCU_CFG_DONE_BASE +
				  sizeof(*ccu_regs)) / sizeof(*ccu_regs),
				 sizeof(*ccu_regs), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_regs);

	job->rkvdec2.ccu = ccu;
	job->rkvdec2.hard.desc_iova = 0x12345000;
	job->rkvdec2.hard.has_desc = true;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_fill_ccu_descriptor(job,
								 0x30000), 0);
	KUNIT_EXPECT_TRUE(test, job->rkvdec2.hard.desc_valid);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.core_work, 0x30000U);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.cfg_addr, 0x12345000U);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.link_mode,
			(u32)RK_MPP_RKVDEC_LINK_ADD_CFG_NUM);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.ctrl,
			(u32)RK_MPP_RKVDEC_CCU_AUTOGATE);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.work,
			(u32)RK_MPP_RKVDEC_CCU_WORK_EN);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.cfg_done,
			(u32)RK_MPP_RKVDEC_CCU_CFG_DONE);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_link_mode(job, false),
			(u32)RK_MPP_RKVDEC_LINK_ADD_CFG_NUM);
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_ccu_link_mode(job, true),
			(u32)(RK_MPP_RKVDEC_CCU_ADD_MODE |
			      RK_MPP_RKVDEC_LINK_ADD_CFG_NUM));
	KUNIT_EXPECT_FALSE(test, READ_ONCE(job->rkvdec2.hard.started));
	rk_mpp_rkvdec2_write_ccu_doorbell(job, (void __iomem *)ccu_regs);
	KUNIT_EXPECT_TRUE(test, READ_ONCE(job->rkvdec2.hard.started));
	KUNIT_EXPECT_EQ(test,
			ccu_regs[RK_MPP_RKVDEC_CCU_CFG_DONE_BASE /
				 sizeof(*ccu_regs)],
			(u32)RK_MPP_RKVDEC_CCU_CFG_DONE);

	job->rkvdec2.hard.desc_valid = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_fill_ccu_descriptor(job, 0),
			-EINVAL);
	KUNIT_EXPECT_FALSE(test, job->rkvdec2.hard.desc_valid);
}

static void rk_mpp_rkvdec2_ccu_descriptor_core_mask_kunit(struct kunit *test)
{
	struct rk_mpp_session *session;
	struct device_node *ccu_node;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct device *ccu_dev;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job;

	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);
	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);
	job = rk_mpp_kunit_alloc_job(test, session, core0);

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

	job->rkvdec2.ccu = ccu;
	job->rkvdec2.hard.desc_iova = 0x12345000;
	job->rkvdec2.hard.has_desc = true;

	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_prepare_ccu_descriptor(job), 0);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.core_work, 0x00030003U);

	core1->admit.online = false;
	job->rkvdec2.hard.desc_valid = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_prepare_ccu_descriptor(job), 0);
	KUNIT_EXPECT_EQ(test, job->rkvdec2.hard.core_work, 0x00010001U);

	core1->admit.online = true;
	rk_mpp_kunit_set_hard_ccu(core1);
	core1->iommu.domain = kunit_kzalloc(test, 1, GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core1->iommu.domain);
	rk_mpp_kunit_set_hard_ccu(core0);
	job->rkvdec2.hard.desc_valid = false;
	KUNIT_EXPECT_EQ(test, rk_mpp_rkvdec2_prepare_ccu_descriptor(job),
			-EXDEV);
	KUNIT_EXPECT_FALSE(test, job->rkvdec2.hard.desc_valid);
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

static noinline_for_stack void
rk_mpp_activation_retry_quarantine_subtest(struct kunit *test)
{
	struct rk_mpp_activation_ref quarantine_ref = {};
	struct rk_mpp_activation_retry_token token = {};
	struct rk_mpp_activation_claim_token cleanup_claim = {};
	struct rk_mpp_cluster_recovery_result group = {
		.reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST,
		.quiesced = true,
		.reusable = true,
	};
	struct rk_mpp_service *srv;
	struct rk_mpp_session *session;
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct device *hw_dev;
	struct device *ccu_dev;
	struct rk_mpp_job *job;
	struct rk_mpp_activation *initial;
	struct rk_mpp_activation *successor;
	struct rk_mpp_activation *claimed;
	unsigned long flags;
	u64 generation;
	bool cleanup_ready = false;
	bool committed;
	bool finished;

	srv = rk_mpp_kunit_alloc_service(test);
	session = rk_mpp_kunit_alloc_session(test, srv);
	hw = rk_mpp_kunit_alloc_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	hw_dev = rk_mpp_kunit_device(test, "kunit-phase3j-core");
	ccu_dev = rk_mpp_kunit_device(test, "kunit-phase3j-ccu");
	job = rk_mpp_kunit_alloc_job(test, session, NULL);
	successor = kunit_kzalloc(test, sizeof(*successor), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, successor);

	hw->srv = srv;
	rk_mpp_kunit_set_match(hw, &rk_mpp_rkvdec2_core);
	hw->dev = hw_dev;
	hw->admit.online = true;
	ccu->srv = srv;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvdec2_ccu);
	ccu->dev = ccu_dev;
	ccu->admit.online = true;

	rk_mpp_hw_get(ccu);
	job->rkvdec2.ccu = ccu;
	initial = job->activation;
	initial->selected_hw = hw;
	rk_mpp_hw_get(hw);
	rk_mpp_activation_storage_init(successor, job);
	spin_lock_irqsave(&hw->slot->lock, flags);
	generation = rk_mpp_hw_install_active_locked(hw, job);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_NE(test, generation, 0ULL);

	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&hw->run_lock);
	committed = rk_mpp_hw_commit_active_retry(hw, job, initial,
						  successor, &group, &token);
	KUNIT_EXPECT_TRUE(test, committed);
	if (!committed)
		goto out_unlock;
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, hw);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, successor);

	finished = rk_mpp_activation_finish_retry(hw, &token, -EIO, NULL);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_ref_empty(&token.ref));
	KUNIT_EXPECT_EQ(test, initial->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_QUARANTINED);
	KUNIT_EXPECT_FALSE(test, list_empty(&initial->quarantine_link));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.quarantine_count), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 3);
	KUNIT_EXPECT_TRUE(test, hw->admit.failed);
	KUNIT_EXPECT_TRUE(test, ccu->admit.failed);

	spin_lock_irqsave(&hw->slot->lock, flags);
	claimed =
		rk_mpp_hw_claim_active_locked(hw, successor,
					      successor->generation,
					      RK_MPP_END_START_FAILURE,
					      &cleanup_claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_PTR_EQ(test, claimed, successor);
	if (claimed != successor)
		goto out_unlock;
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &cleanup_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_EXPECT_TRUE(test, finished);
	if (!finished)
		goto out_unlock;
	cleanup_ready = true;
out_unlock:
	mutex_unlock(&hw->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	if (!cleanup_ready)
		return;
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&cleanup_claim));
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 2);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_release_selected_hw(successor));
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, NULL);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);

	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 2);
	job->rkvdec2.ccu = NULL;
	rk_mpp_hw_put(ccu);
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 1);

	mutex_lock(&srv->quarantine_lock);
	quarantine_ref.activation = initial;
	quarantine_ref.generation = initial->generation;
	list_del_init(&initial->quarantine_link);
	atomic_dec(&srv->counters.quarantine_count);
	mutex_unlock(&srv->quarantine_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_ref_put(&quarantine_ref));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.quarantine_count), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job->refs), 1);
}

static void rk_mpp_hw_prepare_active_retry_kunit(struct kunit *test)
{
	static const struct iommu_domain_ops iommu_ops;
	struct rk_mpp_service *srv;
	struct rk_mpp_session session = {};
	struct iommu_domain domain = {
		.ops = &iommu_ops,
	};
	struct rk_mpp_hw *hw;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_job *job0;
	struct rk_mpp_job *job1;
	struct rk_mpp_activation *initial;
	struct rk_mpp_activation *successor;
	struct rk_mpp_activation *successor2;
	struct rk_mpp_activation_retry_token token = {};
	struct rk_mpp_activation_retry_token token2 = {};
	struct rk_mpp_activation_ref initial_inspection = {};
	struct rk_mpp_activation_ref successor_inspection = {};
	struct rk_mpp_activation_claim_token fault_claim = {};
	struct rk_mpp_activation_claim_token cleanup_claim = {};
	struct rk_mpp_activation_claim_token timeout_claim = {};
	struct rk_mpp_cluster_recovery_result *group;
	struct rk_mpp_cluster_recovery_result *bad_group;
	struct rk_mpp_cluster_recovery_result *core;
	struct rk_mpp_cluster_recovery_result *core2;
	struct rk_mpp_job *fault_job;
	bool committed;
	bool consumed;
	bool finished;
	bool marked;
	bool ready;
	bool released;
	bool restored;
	bool taken;
	struct rk_mpp_activation *claimed;
	unsigned long flags;
	u64 installed;

	srv = rk_mpp_kunit_alloc_service(test);
	hw = rk_mpp_kunit_alloc_hard_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	job0 = rk_mpp_kunit_alloc_job(test, &session, NULL);
	job1 = rk_mpp_kunit_alloc_job(test, &session, hw);
	group = kunit_kzalloc(test, sizeof(*group), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, group);
	bad_group = kunit_kzalloc(test, sizeof(*bad_group), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, bad_group);
	core = kunit_kzalloc(test, sizeof(*core), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core);
	core2 = kunit_kzalloc(test, sizeof(*core2), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, core2);
	group->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
	group->reset_epoch = 41;
	group->dma_group_count = 2;
	group->dma_group_refresh_count = 2;
	group->quiesced = true;
	group->reusable = true;
	*bad_group = *group;
	bad_group->quiesced = false;
	core->reset_effect = RK_MPP_RESET_TRANSLATIONS_LOST;
	core->reset_epoch = 42;
	core->quiesced = true;
	core->reusable = true;
	core2->reset_effect = RK_MPP_RESET_TERMINALLY_ISOLATED;
	core2->reset_epoch = 43;
	core2->quiesced = true;

	/*
	 * Give both objects the back-pointers and locks probe would, so a
	 * path that starts using one fails an expectation instead of
	 * dereferencing a zeroed fixture.
	 */
	hw->srv = srv;
	ccu->srv = srv;
	rk_mpp_session_init(&session, srv);
	hw->iommu.domain = &domain;
	hw->slot->last_generation = 7;
	initial = job0->activation;
	successor = rk_mpp_activation_alloc_successor(job0);
	KUNIT_ASSERT_NOT_NULL(test, successor);
	successor2 = rk_mpp_activation_alloc_successor(job0);
	if (!successor2) {
		rk_mpp_activation_free_unpublished(successor);
		KUNIT_FAIL_AND_ABORT(test, "failed to allocate retry successor");
	}
	initial->slot_state = RK_MPP_ACTIVATION_SLOTTED;
	initial->resource_state = RK_MPP_ACTIVATION_RESOURCES_OWNED;
	initial->selected_hw = hw;
	job0->rkvdec2.ccu = ccu;
	job0->rkvdec2.stream_addr = 0x12345678;
	rk_mpp_hw_get(hw);
	initial->generation = 7;
	initial->watchdog_deadline = 123;
	initial->watchdog_deadline_valid = true;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_get(&hw->slot->active, initial));
	hw->io.irq_status = 0x1234;
	hw->slot->fault_pending = true;
	hw->slot->fault_generation = 7;
	job1->activation->closure.state =
		RK_MPP_ACTIVATION_CLOSURE_PENDING;
	released = rk_mpp_activation_storage_released(job1->activation);
	KUNIT_EXPECT_FALSE(test, released);
	spin_lock_irqsave(&hw->slot->lock, flags);
	installed = rk_mpp_activation_install_locked(hw, job1->activation);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_EQ(test, installed, 0ULL);
	KUNIT_EXPECT_EQ(test, hw->slot->last_generation, 7ULL);
	job1->activation->slot_state = RK_MPP_ACTIVATION_CLAIMED;
	job1->activation->transition_reason = RK_MPP_END_IRQ;
	released = rk_mpp_activation_storage_released(job1->activation);
	KUNIT_EXPECT_FALSE(test, released);
	job1->activation->slot_state = RK_MPP_ACTIVATION_UNINSTALLED;
	job1->activation->transition_reason = RK_MPP_END_NONE;
	memset(&job1->activation->closure, 0,
	       sizeof(job1->activation->closure));

	mutex_lock(&hw->run_lock);
	ready = rk_mpp_hw_active_retry_ready(hw, job1, job1->activation);
	KUNIT_EXPECT_FALSE(test, ready);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_hw_active_retry_ready(hw, job0, initial));
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, initial);
	KUNIT_EXPECT_EQ(test, initial->generation, 7ULL);
	KUNIT_EXPECT_EQ(test, initial->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, initial->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, hw);
	KUNIT_EXPECT_TRUE(test, initial->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0x1234U);
	KUNIT_EXPECT_TRUE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 7ULL);
	KUNIT_EXPECT_PTR_EQ(test, job0->activation, initial);

	committed = rk_mpp_hw_commit_active_retry(hw, job0, initial,
						  successor, bad_group,
						  &token);
	KUNIT_EXPECT_FALSE(test, committed);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, job0->activation, initial);
	KUNIT_EXPECT_EQ(test, hw->slot->last_generation, 7ULL);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 0ULL);
	bad_group->quiesced = true;
	bad_group->reusable = false;
	committed = rk_mpp_hw_commit_active_retry(hw, job0, initial,
						  successor, bad_group,
						  &token);
	KUNIT_EXPECT_FALSE(test, committed);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, initial);
	KUNIT_EXPECT_PTR_EQ(test, job0->activation, initial);
	KUNIT_EXPECT_EQ(test, hw->slot->last_generation, 7ULL);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 0ULL);

	committed = rk_mpp_hw_commit_active_retry(hw, job0, initial,
						  successor, group, &token);
	KUNIT_EXPECT_TRUE(test, committed);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, successor);
	KUNIT_EXPECT_PTR_EQ(test, job0->activation, successor);
	KUNIT_EXPECT_EQ(test, initial->generation, 7ULL);
	KUNIT_EXPECT_EQ(test, initial->watchdog_deadline, 123UL);
	KUNIT_EXPECT_TRUE(test, initial->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, initial->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SUPERSEDED);
	KUNIT_EXPECT_EQ(test, initial->resource_state,
			(enum rk_mpp_activation_resource_state)
			RK_MPP_ACTIVATION_RESOURCES_HANDED_OFF);
	KUNIT_EXPECT_EQ(test, successor->resource_state,
			(enum rk_mpp_activation_resource_state)
			RK_MPP_ACTIVATION_RESOURCES_OWNED);
	KUNIT_EXPECT_PTR_EQ(test, job0->rkvdec2.ccu, ccu);
	KUNIT_EXPECT_EQ(test, job0->rkvdec2.stream_addr, 0x12345678U);
	KUNIT_EXPECT_EQ(test, initial->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_RETRY_REPLACED);
	KUNIT_EXPECT_EQ(test, initial->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_PENDING);
	KUNIT_EXPECT_TRUE(test, initial->closure.group.valid);
	KUNIT_EXPECT_EQ(test, initial->closure.group.result.reset_epoch, 41ULL);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, initial);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 7ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	released = rk_mpp_activation_storage_released(initial);
	KUNIT_EXPECT_FALSE(test, released);
	KUNIT_EXPECT_EQ(test, successor->generation, 8ULL);
	KUNIT_EXPECT_EQ(test, successor->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SLOTTED);
	KUNIT_EXPECT_EQ(test, successor->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_NONE);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, hw);
	KUNIT_EXPECT_EQ(test, hw->slot->last_generation, 8ULL);
	KUNIT_EXPECT_EQ(test, successor->watchdog_deadline, 0UL);
	KUNIT_EXPECT_FALSE(test, successor->watchdog_deadline_valid);
	KUNIT_EXPECT_EQ(test, hw->io.irq_status, 0U);
	KUNIT_EXPECT_FALSE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 0ULL);
	taken = rk_mpp_hw_take_active_if_generation(hw, &token.ref, &timeout_claim);
	KUNIT_EXPECT_FALSE(test, taken);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, successor);
	marked = rk_mpp_hw_mark_iommu_fault(hw);
	KUNIT_EXPECT_TRUE(test, marked);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 8ULL);
	fault_job = rk_mpp_hw_take_iommu_fault_job(hw, &consumed,
						   &fault_claim);
	KUNIT_EXPECT_TRUE(test, consumed);
	KUNIT_EXPECT_PTR_EQ(test, fault_job, job0);
	spin_lock_irqsave(&hw->slot->lock, flags);
	restored = rk_mpp_hw_restore_active_locked(hw, &fault_claim);
	if (restored) {
		hw->slot->fault_pending = true;
		hw->slot->fault_generation =
			rk_mpp_hw_active_generation_locked(hw);
	}
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_TRUE(test, restored);
	token.ref.generation = 6;
	spin_lock_irqsave(&hw->slot->lock, flags);
	finished = rk_mpp_activation_finish_retry_locked(hw, &token, 0, core);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, initial);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 6ULL);
	KUNIT_EXPECT_EQ(test, initial->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_PENDING);
	KUNIT_EXPECT_FALSE(test, initial->closure.core.valid);
	token.ref.generation = 7;
	released = rk_mpp_activation_ref_get(&initial_inspection, initial);
	KUNIT_ASSERT_TRUE(test, released);
	finished = rk_mpp_activation_finish_retry(hw, &token, 0, core);
	KUNIT_EXPECT_TRUE(test, finished);
	KUNIT_EXPECT_PTR_EQ(test, token.ref.activation, NULL);
	KUNIT_EXPECT_EQ(test, token.ref.generation, 0ULL);
	KUNIT_EXPECT_EQ(test, initial->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_RETIRED);
	KUNIT_EXPECT_TRUE(test, initial->closure.core.valid);
	KUNIT_EXPECT_EQ(test, initial->closure.core.result.reset_epoch, 42ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, initial->selected_hw, NULL);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, hw);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 2);
	released = rk_mpp_activation_storage_released(initial);
	KUNIT_EXPECT_FALSE(test, released);
	finished = rk_mpp_activation_finish_retry(hw, &token, -EIO, core2);
	KUNIT_EXPECT_FALSE(test, finished);
	KUNIT_EXPECT_EQ(test, initial->closure.core.status, 0);
	KUNIT_EXPECT_EQ(test, initial->closure.core.result.reset_epoch, 42ULL);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_put(&initial_inspection));
	/* The last external put leaves the job's own reference in place. */
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&initial->job_link));
	KUNIT_EXPECT_TRUE(test, rk_mpp_activation_storage_released(initial));

	committed = rk_mpp_hw_commit_active_retry(hw, job0, successor,
						  successor2, group, &token2);
	KUNIT_EXPECT_TRUE(test, committed);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor2->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	released = rk_mpp_activation_ref_get(&successor_inspection, successor);
	KUNIT_ASSERT_TRUE(test, released);
	finished = rk_mpp_activation_finish_retry(hw, &token2, -EIO, core2);
	KUNIT_EXPECT_TRUE(test, finished);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor2->refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, successor->selected_hw, NULL);
	KUNIT_EXPECT_PTR_EQ(test, successor2->selected_hw, hw);
	spin_lock_irqsave(&hw->slot->lock, flags);
	claimed =
		rk_mpp_hw_claim_active_locked(hw, successor2,
					      successor2->generation,
					      RK_MPP_END_START_FAILURE,
					      &cleanup_claim);
	spin_unlock_irqrestore(&hw->slot->lock, flags);
	KUNIT_ASSERT_PTR_EQ(test, claimed, successor2);
	finished =
		rk_mpp_kunit_finish_observed(hw, NULL, &cleanup_claim,
					     RK_MPP_ACTIVATION_OBSERVATION_NOT_PUBLISHED,
					     0, false, 0);
	KUNIT_ASSERT_TRUE(test, finished);
	mutex_unlock(&hw->run_lock);
	KUNIT_ASSERT_TRUE(test, rk_mpp_activation_claim_put(&cleanup_claim));
	KUNIT_EXPECT_PTR_NE(test, successor2, initial);
	KUNIT_EXPECT_PTR_NE(test, successor2, successor);
	KUNIT_EXPECT_PTR_EQ(test, hw->slot->active.activation, NULL);
	KUNIT_EXPECT_PTR_EQ(test, job0->activation, successor2);
	KUNIT_EXPECT_EQ(test, successor->slot_state,
			(enum rk_mpp_activation_slot_state)
			RK_MPP_ACTIVATION_SUPERSEDED);
	KUNIT_EXPECT_EQ(test, successor->transition_reason,
			(enum rk_mpp_end_reason)RK_MPP_END_RETRY_REPLACED);
	KUNIT_EXPECT_EQ(test, successor->closure.state,
			(enum rk_mpp_activation_closure_state)
			RK_MPP_ACTIVATION_CLOSURE_RETIRED);
	KUNIT_EXPECT_EQ(test, successor->closure.group.result.reset_epoch,
			41ULL);
	KUNIT_EXPECT_TRUE(test, successor->closure.core.valid);
	KUNIT_EXPECT_EQ(test, successor->closure.core.status, -EIO);
	KUNIT_EXPECT_EQ(test, successor->closure.core.result.reset_epoch, 43ULL);
	KUNIT_EXPECT_FALSE(test, successor->closure.core.result.reusable);
	released = rk_mpp_activation_storage_released(successor);
	KUNIT_EXPECT_FALSE(test, released);
	KUNIT_EXPECT_EQ(test, successor2->generation, 9ULL);
	KUNIT_EXPECT_FALSE(test, hw->slot->fault_pending);
	KUNIT_EXPECT_EQ(test, hw->slot->fault_generation, 0ULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 2);
	KUNIT_EXPECT_PTR_NE(test, successor2, initial);
	KUNIT_EXPECT_PTR_NE(test, successor2, successor);
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_ref_put(&successor_inspection));

	mutex_lock(&hw->run_lock);
	rk_mpp_hw_refresh_iommu(hw, job0, true);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.iommu_refresh_count), 1);

	/*
	 * Only a reset of the core may replay the Rockchip enable sequence,
	 * which takes the MMU through paging off. The provider rejects the
	 * device-less core, so the restore shows as -ENODEV and its absence
	 * as the counted flush.
	 */
	hw->srv = srv;
	hw->iommu.provider = RK_MPP_IOMMU_ROCKCHIP;
	mutex_lock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_refresh_iommu(hw, job0, true), -ENODEV);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.iommu_refresh_count), 1);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_refresh_iommu(hw, job0, false), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.iommu_refresh_count), 2);
	mutex_unlock(&hw->run_lock);
	hw->iommu.provider = RK_MPP_IOMMU_NONE;
	hw->srv = NULL;

	hw->iommu.domain = NULL;
	mutex_lock(&hw->run_lock);
	rk_mpp_hw_refresh_iommu(hw, job0, true);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.iommu_refresh_count), 2);

	successor2->resource_state = RK_MPP_ACTIVATION_RESOURCES_DRAINED;
	KUNIT_ASSERT_TRUE(test,
			  rk_mpp_activation_release_selected_hw(successor2));
	released = rk_mpp_job_drop_hw(job1);
	KUNIT_ASSERT_TRUE(test, released);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->admit.refs), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&initial->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&successor2->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&job0->refs), 1);
	KUNIT_EXPECT_TRUE(test,
			  rk_mpp_job_activation_storage_released(job0));
	rk_mpp_job_release_activation_storage(job0);
	rk_mpp_activation_retry_quarantine_subtest(test);
}

static void rk_mpp_hw_abort_ccu_dependents_kunit(struct kunit *test)
{
	struct rk_mpp_service *srv;
	struct rk_mpp_cluster *cluster;
	struct device_node *ccu_node;
	struct rk_mpp_session *session;
	struct device *ccu_dev;
	struct device *core0_dev;
	struct device *core1_dev;
	struct rk_mpp_hw *ccu;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_job *queued;
	struct rk_mpp_job *active;
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	ccu_node = kunit_kzalloc(test, sizeof(*ccu_node), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_node);
	session = rk_mpp_kunit_alloc_session(test, srv);
	ccu_dev = rk_mpp_kunit_device(test, "kunit-rkvdec2-ccu");
	core0_dev = rk_mpp_kunit_device(test, "kunit-rkvdec2-core0");
	core1_dev = rk_mpp_kunit_device(test, "kunit-rkvdec2-core1");
	queued = rk_mpp_kunit_alloc_job(test, session, NULL);
	active = rk_mpp_kunit_alloc_job(test, session, NULL);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);

	/* Unregistering the device prints its node, so make it a complete one. */
	of_node_init(ccu_node);
	ccu_node->full_name = "ccu";
	ccu_dev->of_node = ccu_node;
	pm_runtime_set_active(core1_dev);
	pm_runtime_enable(core1_dev);
	pm_runtime_get_noresume(core1_dev);
	ret = kunit_add_action_or_reset(test, rk_mpp_kunit_pm_runtime_disable,
					core1_dev);
	KUNIT_ASSERT_EQ(test, ret, 0);
	atomic_set(&srv->counters.queued_job_count, 1);

	session->active_job_count = 2;

	ccu->dev = ccu_dev;
	ccu->srv = srv;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvdec2_ccu);

	core0->dev = core0_dev;
	core0->srv = srv;
	core0->ccu_node = ccu_node;
	rk_mpp_kunit_set_match(core0, &rk_mpp_rkvdec2_core);
	core0->admit.online = true;
	core0->power.terminally_stopped = true;
	refcount_set(&core0->admit.refs, 2);

	core1->dev = core1_dev;
	core1->srv = srv;
	core1->ccu_node = ccu_node;
	rk_mpp_kunit_set_match(core1, &rk_mpp_rkvdec2_core);
	core1->admit.online = true;
	core1->power.terminally_stopped = true;
	refcount_set(&core1->admit.refs, 2);

	list_add_tail(&core0->admit.link, &srv->hw_list);
	list_add_tail(&core1->admit.link, &srv->hw_list);

	queued->activation->selected_hw = core0;
	queued->state = RK_MPP_JOB_ACTIVE;
	queued->result = -EINPROGRESS;
	refcount_set(&queued->refs, 2);
	list_add_tail(&queued->session_link, &session->active_jobs);
	list_add_tail(&queued->sched_link, &srv->queued_jobs);
	atomic_set(&core0->admit.queued, 1);

	active->activation->selected_hw = core1;
	active->state = RK_MPP_JOB_ACTIVE;
	active->result = -EINPROGRESS;
	list_add_tail(&active->session_link, &session->active_jobs);
	rk_mpp_kunit_run_job(test, core1, active);

	core0->admit.failed = true;
	mutex_lock(&ccu->ccu_recovery_lock);
	rk_mpp_hw_abort_ccu_active_dependents(ccu, core0, -EIO, NULL);
	cancel_work_sync(&srv->sched_work);
	core0->admit.failed = false;

	KUNIT_EXPECT_FALSE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -EINPROGRESS);
	KUNIT_EXPECT_EQ(test, refcount_read(&core0->admit.refs), 2);
	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(core1));
	KUNIT_EXPECT_EQ(test, active->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(active), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core1->admit.refs), 1);
	mutex_unlock(&ccu->ccu_recovery_lock);

	/*
	 * Shutdown ends a HARD-CCU chain only while the coordinator lists a
	 * job.  An idle coordinator, like a SOFT or direct core, is left to the
	 * plain per-core abort and its peers keep their queued work.
	 */
	cluster->coordinator = ccu;
	cluster->member_type = RK_MPP_DEVICE_RKVDEC;
	WRITE_ONCE(ccu->admit.cluster, cluster);
	mutex_lock(&srv->hw_lock);
	ccu->admit.online = true;
	list_add_tail(&ccu->admit.link, &srv->hw_list);
	mutex_unlock(&srv->hw_lock);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_shutdown_hard_ccu(core1), 0);
	rk_mpp_kunit_set_hard_ccu(core1);
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_shutdown_hard_ccu(core1), 0);
	core1->group_ops = NULL;
	KUNIT_EXPECT_EQ(test, rk_mpp_hw_shutdown_hard_ccu(ccu), 0);
	mutex_lock(&srv->hw_lock);
	list_del_init(&ccu->admit.link);
	ccu->admit.online = false;
	mutex_unlock(&srv->hw_lock);
	WRITE_ONCE(ccu->admit.cluster, NULL);
	KUNIT_EXPECT_FALSE(test, mutex_is_locked(&ccu->ccu_recovery_lock));
	KUNIT_EXPECT_EQ(test, refcount_read(&ccu->admit.refs), 1);
	KUNIT_EXPECT_FALSE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_EQ(test, queued->result, -EINPROGRESS);

	mutex_lock(&ccu->ccu_recovery_lock);
	ret = rk_mpp_hw_abort_ccu_dependents(ccu, NULL, -ENODEV,
					     RK_MPP_END_REMOVE);
	KUNIT_EXPECT_EQ(test, ret, 0);
	mutex_unlock(&ccu->ccu_recovery_lock);
	flush_work(&srv->sched_work);

	KUNIT_EXPECT_TRUE(test, list_empty(&srv->queued_jobs));
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.queued_job_count), 0);
	KUNIT_EXPECT_TRUE(test, list_empty(&queued->sched_link));
	KUNIT_EXPECT_FALSE(test, list_empty(&queued->session_link));
	KUNIT_EXPECT_EQ(test, queued->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, queued->result, -ENODEV);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(queued), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&queued->refs), 1);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->admit.queued), 0);
	KUNIT_EXPECT_EQ(test, refcount_read(&core0->admit.refs), 1);

	KUNIT_EXPECT_TRUE(test, rk_mpp_hw_is_idle(core1));
	KUNIT_EXPECT_TRUE(test, list_empty(&active->sched_link));
	KUNIT_EXPECT_FALSE(test, list_empty(&active->session_link));
	KUNIT_EXPECT_EQ(test, active->state,
			(enum rk_mpp_job_state)RK_MPP_JOB_DONE);
	KUNIT_EXPECT_EQ(test, active->result, -EIO);
	KUNIT_EXPECT_PTR_EQ(test, rk_mpp_job_hw(active), NULL);
	KUNIT_EXPECT_EQ(test, refcount_read(&active->refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&core1->admit.refs), 1);
	KUNIT_EXPECT_EQ(test, session->active_job_count, 2U);

	list_del_init(&queued->session_link);
	list_del_init(&active->session_link);
	list_del_init(&core0->admit.link);
	list_del_init(&core1->admit.link);
	kunit_release_action(test, rk_mpp_kunit_pm_runtime_disable,
			     core1_dev);
}

/* A job on @hw that hard CCU started with a descriptor at @desc_iova. */
static struct rk_mpp_job *
rk_mpp_kunit_run_chain_job(struct kunit *test, struct rk_mpp_hw *hw,
			   dma_addr_t desc_iova)
{
	struct rk_mpp_job *job = rk_mpp_kunit_alloc_job(test, NULL, hw);

	job->rkvdec2.hard.started = true;
	job->rkvdec2.hard.desc_iova = desc_iova;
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
		hws[i] = rk_mpp_kunit_alloc_hw(test, false);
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
	/* Nobody runs a chain, and the registers of @source must not be read. */
	descriptor = 0xa5a5a5a5;
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, source);
	KUNIT_EXPECT_EQ(test, descriptor, 0xa5a5a5a5U);
	source->io.count = 1;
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
	source->io.count = 0;
	target = source->group_ops->fault_owner(source, &fault_hws, &descriptor);
	KUNIT_EXPECT_PTR_EQ(test, target, owner);

	source_job = rk_mpp_kunit_run_chain_job(test, source, 0x1000);
	source->io.count = 1;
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
	struct rk_mpp_rkvdec2_stop_core cores[3] = {};
	struct rk_mpp_cluster_recovery_result result;
	struct rk_mpp_cluster_reset_request request;
	struct rk_mpp_cluster_dma_set set;
	struct rk_mpp_dma_group *group0;
	struct rk_mpp_dma_group *group1;
	struct rk_mpp_service *srv;
	struct iommu_domain *domain0;
	struct iommu_domain *domain1;
	struct rk_mpp_hw *failed_hw;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *core2;
	struct rk_mpp_hw *ccu;
	int ret;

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
	cores[0].hw = core0;
	cores[1].hw = core1;
	cores[2].hw = core2;
	request.ccu = ccu;
	request.cores = cores;
	request.count = ARRAY_SIZE(cores);

	rk_mpp_recovery_result_init(&result);
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_collect_dma(&request, &set);
	result.dma_group_count = set.count;
	if (!ret)
		ret = rk_mpp_cluster_refresh_dma(&request, &set, &result,
						 &failed_hw);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, set.count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 2U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.iommu_refresh_count), 2);
	/* core1 shares group0 with core0 but owns a separately reset MMU. */
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 3);
	KUNIT_EXPECT_PTR_EQ(test, failed_hw, NULL);

	WRITE_ONCE(group1->isolated, true);
	rk_mpp_recovery_result_init(&result);
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_collect_dma(&request, &set);
	result.dma_group_count = set.count;
	if (!ret)
		ret = rk_mpp_cluster_refresh_dma(&request, &set, &result,
						 &failed_hw);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_EXPECT_EQ(test, ret, -EIO);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 1U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.iommu_refresh_count), 3);
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 5);
	KUNIT_EXPECT_PTR_EQ(test, failed_hw, core2);
	KUNIT_EXPECT_EQ(test, rk_mpp_cluster_isolated_dma_count(&set), 1U);

	/*
	 * A Rockchip restore can fail where the flush it replaced could not,
	 * and a sibling's failure must fail the group its owner already
	 * refreshed. The provider rejects the device-less core with -ENODEV.
	 */
	WRITE_ONCE(group1->isolated, false);
	rk_mpp_recovery_result_init(&result);
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_collect_dma(&request, &set);
	result.dma_group_count = set.count;
	core1->iommu.provider = RK_MPP_IOMMU_ROCKCHIP;
	if (!ret)
		ret = rk_mpp_cluster_refresh_dma(&request, &set, &result,
						 &failed_hw);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_EXPECT_EQ(test, ret, -ENODEV);
	KUNIT_EXPECT_EQ(test, result.dma_group_count, 2U);
	KUNIT_EXPECT_EQ(test, result.dma_group_refresh_count, 0U);
	KUNIT_EXPECT_EQ(test, atomic_read(&srv->counters.iommu_refresh_count), 4);
	KUNIT_EXPECT_EQ(test, atomic_read(&rk_mpp_kunit_iotlb_flush_count), 6);
	KUNIT_EXPECT_PTR_EQ(test, failed_hw, core1);
}

static void rk_mpp_cluster_reset_group_kunit(struct kunit *test)
{
	struct rk_mpp_rkvdec2_stop_core cores[2] = {};
	struct rk_mpp_cluster_reset_request request;
	struct rk_mpp_cluster_reset_result result;
	struct rk_mpp_kunit_reset_trace *trace;
	struct rk_mpp_reset_domain *domain;
	struct rk_mpp_cluster *cluster;
	struct rk_mpp_service *srv;
	struct rk_mpp_hw *core0;
	struct rk_mpp_hw *core1;
	struct rk_mpp_hw *ccu;
	struct device_node *identity;
	struct device *ccu_dev;
	int ret;

	srv = rk_mpp_kunit_alloc_service(test);
	domain = kunit_kzalloc(test, sizeof(*domain), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, domain);
	cluster = kunit_kzalloc(test, sizeof(*cluster), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, cluster);
	trace = kunit_kzalloc(test, sizeof(*trace), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, trace);
	core0 = rk_mpp_kunit_alloc_hard_hw(test, false);
	core1 = rk_mpp_kunit_alloc_hard_hw(test, false);
	ccu = rk_mpp_kunit_alloc_hard_hw(test, true);
	identity = kunit_kzalloc(test, sizeof(*identity), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, identity);
	ccu_dev = kunit_kzalloc(test, sizeof(*ccu_dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, ccu_dev);

	rk_mpp_reset_domain_init(domain, identity);
	domain->backend_ops = &rk_mpp_kunit_reset_ops;
	domain->backend_data = trace;
	rk_mpp_cluster_init(cluster, identity);
	ccu_dev->of_node = identity;

	core0->srv = srv;
	rk_mpp_kunit_set_match(core0, &rk_mpp_rkvdec2_core);
	core0->ccu_node = identity;
	core0->power.resets = (struct reset_control *)&core0->power.reset_pulse_active;
	INIT_LIST_HEAD(&core0->admit.link);
	core1->srv = srv;
	rk_mpp_kunit_set_match(core1, &rk_mpp_rkvdec2_core);
	core1->ccu_node = identity;
	core1->power.resets = (struct reset_control *)&core1->power.reset_pulse_active;
	INIT_LIST_HEAD(&core1->admit.link);
	ccu->srv = srv;
	ccu->dev = ccu_dev;
	rk_mpp_kunit_set_match(ccu, &rk_mpp_rkvdec2_ccu);
	ccu->power.resets = (struct reset_control *)&ccu->power.reset_pulse_active;
	INIT_LIST_HEAD(&ccu->admit.link);
	/* The group reset revokes every member's lease under its io.lock. */

	KUNIT_ASSERT_EQ(test,
			rk_mpp_reset_domain_register_member(domain, core0), 0);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_reset_domain_register_member(domain, core1), 0);
	KUNIT_ASSERT_EQ(test,
			rk_mpp_reset_domain_register_member(domain, ccu), 0);
	mutex_lock(&srv->hw_lock);
	ret = rk_mpp_cluster_register_member_locked(cluster, core0);
	if (!ret)
		ret = rk_mpp_cluster_register_member_locked(cluster, core1);
	if (!ret)
		ret = rk_mpp_cluster_register_member_locked(cluster, ccu);
	mutex_unlock(&srv->hw_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);

	cores[0].hw = core0;
	cores[1].hw = core1;
	request.cluster = cluster;
	request.ccu = ccu;
	request.cores = cores;
	request.count = ARRAY_SIZE(cores);
	trace->fail_at = U32_MAX;
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_reset_group(&request, &result);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, trace->count, 6U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[0], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[1], core1);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[2], ccu);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[3], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[4], core1);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[5], ccu);
	KUNIT_EXPECT_FALSE(test, trace->deassert[0]);
	KUNIT_EXPECT_FALSE(test, trace->deassert[1]);
	KUNIT_EXPECT_FALSE(test, trace->deassert[2]);
	KUNIT_EXPECT_TRUE(test, trace->deassert[3]);
	KUNIT_EXPECT_TRUE(test, trace->deassert[4]);
	KUNIT_EXPECT_TRUE(test, trace->deassert[5]);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->power.reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&core1->power.reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ccu->power.reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, core0->io.reset_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, core1->io.reset_epoch, 1ULL);
	KUNIT_EXPECT_EQ(test, ccu->io.reset_epoch, 1ULL);

	memset(cores, 0, sizeof(cores));
	cores[0].hw = core0;
	cores[1].hw = core1;
	memset(trace, 0, sizeof(*trace));
	trace->fail_at = 1;
	trace->fail_error = -EIO;
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_reset_group(&request, &result);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_ASSERT_EQ(test, ret, 0);
	KUNIT_EXPECT_EQ(test, result.epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_state,
			(enum rk_mpp_reset_domain_state)
			RK_MPP_RESET_DOMAIN_FAILED);
	KUNIT_EXPECT_EQ(test, trace->count, 5U);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[0], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[1], core1);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[2], ccu);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[3], core0);
	KUNIT_EXPECT_PTR_EQ(test, trace->targets[4], ccu);
	KUNIT_EXPECT_EQ(test, atomic_read(&core0->power.reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&core1->power.reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, atomic_read(&ccu->power.reset_pulse_active), 0);
	KUNIT_EXPECT_EQ(test, core0->io.reset_epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, core1->io.reset_epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, ccu->io.reset_epoch, 2ULL);

	WRITE_ONCE(core1->admit.cluster, NULL);
	memset(trace, 0, sizeof(*trace));
	trace->fail_at = U32_MAX;
	mutex_lock(&ccu->ccu_recovery_lock);
	mutex_lock(&ccu->run_lock);
	ret = rk_mpp_cluster_reset_group(&request, &result);
	mutex_unlock(&ccu->run_lock);
	mutex_unlock(&ccu->ccu_recovery_lock);
	KUNIT_EXPECT_EQ(test, ret, -EXDEV);
	KUNIT_EXPECT_EQ(test, domain->reset_domain_epoch, 2ULL);
	KUNIT_EXPECT_EQ(test, trace->count, 0U);
	WRITE_ONCE(core1->admit.cluster, cluster);
}

static struct kunit_case rk_mpp_rkvdec2_hard_ccu_test_cases[] = {
	KUNIT_CASE(rk_mpp_rkvdec2_hard_ccu_dma_domain_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_table_ownership_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_link_table_ccu_ref_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_running_list_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_job_done_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_power_transfer_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_release_power_transfer_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_relink_unfinished_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_collect_unfinished_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_descriptor_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_descriptor_core_mask_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_ccu_stop_command_kunit),
	KUNIT_CASE(rk_mpp_rkvdec2_fixed_rcb_link_kunit),
	KUNIT_CASE(rk_mpp_hw_prepare_active_retry_kunit),
	KUNIT_CASE(rk_mpp_hw_abort_ccu_dependents_kunit),
	KUNIT_CASE(rk_mpp_iommu_hard_ccu_fault_target_kunit),
	KUNIT_CASE(rk_mpp_cluster_dma_recovery_kunit),
	KUNIT_CASE(rk_mpp_cluster_reset_group_kunit),
	{}
};

static struct kunit_suite rk_mpp_rkvdec2_hard_ccu_test_suite = {
	.name = "rk_mpp_rewrite_rkvdec2_hard_ccu",
	.test_cases = rk_mpp_rkvdec2_hard_ccu_test_cases,
};

kunit_test_suite(rk_mpp_rkvdec2_hard_ccu_test_suite);
