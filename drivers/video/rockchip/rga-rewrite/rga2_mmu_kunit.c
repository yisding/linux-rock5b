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
	struct rk_rga_import y_import = { .size = 3 * PAGE_SIZE };
	struct rk_rga_import uv_import = { .size = PAGE_SIZE / 2 };
	const struct rk_rga_mapping y = { .import = &y_import, .sgt = &y_sgt };
	const struct rk_rga_mapping uv = {
		.import = &uv_import,
		.sgt = &uv_sgt,
	};
	const struct rk_rga_mapping *planes[RK_RGA_PLANES] = { &y, &uv };
	struct rk_rga_img_layout layout = {
		.yrgb_size = PAGE_SIZE,
		.uv_size = PAGE_SIZE / 2,
		.total_size = PAGE_SIZE + PAGE_SIZE / 2,
	};
	u64 base[RK_RGA_PLANES] = {};
	u32 page_table[3] = {};
	u32 page_count = 0;

	sg_init_table(&y_sg, 1);
	sg_dma_address(&y_sg) = 0x1003;
	sg_dma_len(&y_sg) = 3 * PAGE_SIZE;
	sg_init_table(&uv_sg, 1);
	sg_dma_address(&uv_sg) = 0x8005;
	sg_dma_len(&uv_sg) = PAGE_SIZE / 2;

	KUNIT_ASSERT_EQ(test,
			rk_rga2_mmu_fill_img(&layout, planes, page_table,
					     ARRAY_SIZE(page_table),
					     &page_count, base),
			0);
	KUNIT_EXPECT_EQ(test, page_count, 3U);
	KUNIT_EXPECT_EQ(test, page_table[0], 0x1000U);
	KUNIT_EXPECT_EQ(test, page_table[1], 0x2000U);
	KUNIT_EXPECT_EQ(test, page_table[2], 0x8000U);
	KUNIT_EXPECT_EQ(test, base[0], 3ULL);
	KUNIT_EXPECT_EQ(test, base[1], 2ULL * PAGE_SIZE + 5);

	/*
	 * Two planes in one import share the page where they meet.  Together
	 * they need one page more than the first alone.
	 */
	planes[1] = &y;
	layout.uv_size = PAGE_SIZE;
	layout.total_size = 2 * PAGE_SIZE;
	memset(page_table, 0, sizeof(page_table));
	page_count = 0;
	KUNIT_ASSERT_EQ(test,
			rk_rga2_mmu_fill_img(&layout, planes, page_table,
					     ARRAY_SIZE(page_table),
					     &page_count, base),
			0);
	KUNIT_EXPECT_EQ(test, page_count, 3U);
	KUNIT_EXPECT_EQ(test, page_table[0], 0x1000U);
	KUNIT_EXPECT_EQ(test, page_table[1], 0x2000U);
	KUNIT_EXPECT_EQ(test, page_table[2], 0x3000U);
	KUNIT_EXPECT_EQ(test, base[0], 3ULL);

	/* An import that is too short for its plane is refused. */
	planes[1] = &uv;
	page_count = 0;
	KUNIT_EXPECT_EQ(test,
			rk_rga2_mmu_fill_img(&layout, planes, page_table,
					     ARRAY_SIZE(page_table),
					     &page_count, base),
			-EINVAL);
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
