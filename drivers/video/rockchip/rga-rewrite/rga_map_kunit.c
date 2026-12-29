// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_iova_import_identity_kunit(struct kunit *test)
{
	u8 core_a_token;
	u8 core_b_token;
	struct device *core_a_dev = (struct device *)&core_a_token;
	struct device *core_b_dev = (struct device *)&core_b_token;
	struct rk_rga_hw *core_a;
	struct rk_rga_hw *core_b;
	struct rk_rga_import import_a = { };
	struct rk_rga_import import_b = { };
	struct rk_rga_job_mapping mappings[] = {
		{
			.import = &import_a,
			.dev = core_a_dev,
			.iova = 0x50000000,
		},
		{
			.import = &import_b,
			.dev = core_a_dev,
			.iova = 0x60000000,
		},
		{
			.import = &import_b,
			.dev = core_b_dev,
			.iova = 0x70000000,
		},
	};
	struct rk_rga_job *job = rk_rga_kunit_job(test, NULL, 0, 0);
	struct rk_rga_img_imports img_imports = {
		.yrgb = &import_b,
	};
	struct rga_img_info_t img =
		rk_rga_kunit_img(0x50000000, RK_RGA_FORMAT_RGBA_8888,
				  16, 16);

	core_a = rk_rga_kunit_alloc_hw(test);
	core_b = rk_rga_kunit_alloc_hw(test);
	job->exec_storage.mappings = mappings;
	job->exec_storage.mapping_count = ARRAY_SIZE(mappings);
	core_a->dev = core_a_dev;
	core_b->dev = core_b_dev;
	mappings[0].hw = core_a;
	mappings[1].hw = core_a;
	mappings[2].hw = core_b;

	refcount_set(&import_a.refs, 1);
	refcount_set(&import_b.refs, 1);

	/*
	 * The image address deliberately equals A's core-A IOVA. Rebase
	 * must select B's core-A mapping by import identity, not short-circuit
	 * on the colliding numeric address.
	 */
	KUNIT_ASSERT_EQ(test,
			rk_rga_job_rebase_img_to_hw(job, &img, &img_imports,
						    core_a,
						    RK_RGA2_MMU_SRC0),
			0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)0x60000000);

	/* A later core handoff remains tied to B despite the mutated address. */
	KUNIT_ASSERT_EQ(test,
			rk_rga_job_rebase_img_to_hw(job, &img, &img_imports,
						    core_b,
						    RK_RGA2_MMU_SRC0),
			0);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)0x70000000);
	KUNIT_EXPECT_EQ(test, job->exec_storage.mapping_count, ARRAY_SIZE(mappings));
	KUNIT_EXPECT_EQ(test, refcount_read(&import_a.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&import_b.refs), 1);
}

static void rk_rga_dma_mapping_hw_lifetime_kunit(struct kunit *test)
{
	struct rk_rga_hw *hw = rk_rga_kunit_alloc_hw(test);
	struct rk_rga_job job = {};

	hw->regs_live_count = 1;
	rk_rga_job_init_first_exec(&job);

	job.exec_storage.mappings = kcalloc(1, sizeof(*job.exec_storage.mappings), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, job.exec_storage.mappings);
	job.exec_storage.mapping_count = 1;
	job.exec_storage.mappings[0].hw = hw;
	job.exec_storage.userptr_device_owned = true;
	refcount_inc(&hw->refs);
	job.current_exec->hw = hw;
	mutex_lock(&hw->run_lock);
	rk_rga_task_exec_release_mappings_powered(job.current_exec, hw);
	mutex_unlock(&hw->run_lock);
	KUNIT_EXPECT_EQ(test, refcount_read(&hw->refs), 1);
	KUNIT_EXPECT_PTR_EQ(test, job.exec_storage.mappings, NULL);
	KUNIT_EXPECT_EQ(test, job.exec_storage.mapping_count, 0U);
	KUNIT_EXPECT_FALSE(test, job.exec_storage.userptr_device_owned);
}

static struct kunit_case rk_rga_map_test_cases[] = {
	KUNIT_CASE(rk_rga_iova_import_identity_kunit),
	KUNIT_CASE(rk_rga_dma_mapping_hw_lifetime_kunit),
	{ }
};

static struct kunit_suite rk_rga_map_test_suite = {
	.name = "rk_rga_rewrite_map",
	.test_cases = rk_rga_map_test_cases,
};

kunit_test_suite(rk_rga_map_test_suite);
