// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga2_mmu_sgt_kunit(struct kunit *test)
{
	struct scatterlist sgl[2];
	struct sg_table sgt = {
		.sgl = sgl,
		.nents = ARRAY_SIZE(sgl),
		.orig_nents = ARRAY_SIZE(sgl),
	};
	dma_addr_t iova;
	u32 page_table[3] = {};
	u32 page_count = 0;
	u32 head_offset = 0;

	KUNIT_EXPECT_EQ(test,
			rk_rga_hw_min_dma_align_mask(RK_RGA_HW_RGA2),
			(unsigned int)PAGE_SIZE - 1);
	KUNIT_EXPECT_EQ(test,
			rk_rga_hw_min_dma_align_mask(RK_RGA_HW_RGA3), 0U);

	sg_init_table(sgl, ARRAY_SIZE(sgl));
	sg_dma_address(&sgl[0]) = 0x1003;
	sg_dma_len(&sgl[0]) = PAGE_SIZE - 3;
	sg_dma_address(&sgl[1]) = 0x9000;
	sg_dma_len(&sgl[1]) = PAGE_SIZE;
	KUNIT_ASSERT_EQ(test,
			rk_rga2_mmu_append_sgt(&sgt, 0,
					       2 * PAGE_SIZE - 3,
					       page_table,
					       ARRAY_SIZE(page_table),
					       &page_count, &head_offset),
			0);
	KUNIT_EXPECT_EQ(test, head_offset, 3U);
	KUNIT_EXPECT_EQ(test, page_count, 2U);
	KUNIT_EXPECT_EQ(test, page_table[0], 0x1000U);
	KUNIT_EXPECT_EQ(test, page_table[1], 0x9000U);

	/* Multiple adjacent DMA entries remain one direct-address span. */
	sg_dma_address(&sgl[0]) = 0x1000;
	sg_dma_len(&sgl[0]) = PAGE_SIZE;
	sg_dma_address(&sgl[1]) = 0x2000;
	sg_dma_len(&sgl[1]) = PAGE_SIZE;
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_dma_sgt(&sgt, "test", 2 * PAGE_SIZE,
					     &iova, false),
			0);
	KUNIT_EXPECT_EQ(test, iova, (dma_addr_t)0x1000);

	/* A real gap is representable only at an RGA2 page boundary. */
	sg_dma_address(&sgl[0]) = 0x1003;
	sg_dma_len(&sgl[0]) = 100;
	sg_dma_address(&sgl[1]) = 0x2000;
	sg_dma_len(&sgl[1]) = 100;
	page_count = 0;
	KUNIT_EXPECT_EQ(test,
			rk_rga2_mmu_append_sgt(&sgt, 0, 200, page_table,
					       ARRAY_SIZE(page_table),
					       &page_count, &head_offset),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_dma_sgt(&sgt, "test", 200, &iova, false),
			-EOPNOTSUPP);

	sgt.nents = 1;
	sgt.orig_nents = 1;
	sg_init_table(sgl, 1);
	sg_dma_address(&sgl[0]) = (dma_addr_t)U32_MAX + 1;
	sg_dma_len(&sgl[0]) = PAGE_SIZE;
	page_count = 0;
	KUNIT_EXPECT_EQ(test,
			rk_rga2_mmu_append_sgt(&sgt, 0, PAGE_SIZE, page_table,
					       ARRAY_SIZE(page_table),
					       &page_count, &head_offset),
			-EOPNOTSUPP);
}

static void rk_rga2_mmu_plane_layout_kunit(struct kunit *test)
{
	struct scatterlist y_sg;
	struct scatterlist uv_sg;
	struct sg_table y_sgt = {
		.sgl = &y_sg,
		.nents = 1,
		.orig_nents = 1,
	};
	struct sg_table uv_sgt = {
		.sgl = &uv_sg,
		.nents = 1,
		.orig_nents = 1,
	};
	struct rk_rga_import y = { .size = PAGE_SIZE };
	struct rk_rga_import uv = { .size = PAGE_SIZE / 2 };
	struct rk_rga_hw *hw;
	struct rk_rga_job_mapping mappings[] = {
		{ .import = &y, .sgt = &y_sgt },
		{ .import = &uv, .sgt = &uv_sgt },
	};
	struct rk_rga_job *job;
	struct rk_rga_img_imports imports = {
		.yrgb = &y,
		.uv = &uv,
	};
	struct rk_rga_img_layout layout = {
		.yrgb_size = PAGE_SIZE,
		.uv_size = PAGE_SIZE / 2,
		.total_size = PAGE_SIZE + PAGE_SIZE / 2,
	};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.rd_mode = RK_RGA_RASTER_MODE,
	};
	u32 page_table[3] = {};
	u32 page_count = 0;

	hw = kunit_kzalloc(test, sizeof(*hw), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, hw);
	job = rk_rga_kunit_job(test, NULL, 0, 0);
	hw->type = RK_RGA_HW_RGA2;
	mappings[0].hw = hw;
	mappings[1].hw = hw;
	job->exec_storage.mappings = mappings;
	job->exec_storage.mapping_count = ARRAY_SIZE(mappings);

	sg_init_table(&y_sg, 1);
	sg_dma_address(&y_sg) = 0x1003;
	sg_dma_len(&y_sg) = PAGE_SIZE;
	sg_init_table(&uv_sg, 1);
	sg_dma_address(&uv_sg) = 0x8005;
	sg_dma_len(&uv_sg) = PAGE_SIZE / 2;

	KUNIT_ASSERT_EQ(test,
			rk_rga2_mmu_fill_img(job, &img, &imports, &layout,
					     hw, page_table,
					     ARRAY_SIZE(page_table),
					     &page_count),
			0);
	KUNIT_EXPECT_EQ(test, page_count, 3U);
	KUNIT_EXPECT_EQ(test, page_table[0], 0x1000U);
	KUNIT_EXPECT_EQ(test, page_table[1], 0x2000U);
	KUNIT_EXPECT_EQ(test, page_table[2], 0x8000U);
	KUNIT_EXPECT_EQ(test, img.yrgb_addr, (__u64)3);
	KUNIT_EXPECT_EQ(test, img.uv_addr, (__u64)(2 * PAGE_SIZE + 5));
	KUNIT_EXPECT_EQ(test, img.v_addr, (__u64)0);
}

static struct kunit_case rk_rga_rga2_mmu_test_cases[] = {
	KUNIT_CASE(rk_rga2_mmu_sgt_kunit),
	KUNIT_CASE(rk_rga2_mmu_plane_layout_kunit),
	{ }
};

static struct kunit_suite rk_rga_rga2_mmu_test_suite = {
	.name = "rk_rga_rewrite_rga2_mmu",
	.test_cases = rk_rga_rga2_mmu_test_cases,
};

kunit_test_suite(rk_rga_rga2_mmu_test_suite);
