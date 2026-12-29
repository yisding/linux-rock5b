// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_iova_span_kunit(struct kunit *test)
{
	KUNIT_EXPECT_EQ(test, rk_rga_check_iova_span(0, 1, "test", false), 0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span(U32_MAX, 1, "test", false), 0);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span(0, 0, "test", false), -EINVAL);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span(U32_MAX, 2, "test", false),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test,
			rk_rga_check_iova_span((dma_addr_t)U32_MAX + 1, 1,
					       "test", false),
			-EOVERFLOW);
}

/* How an engine gets at two pages that are mapped like this, if it can. */
static void rk_rga_mapping_find_iova_kunit(struct kunit *test)
{
	static const struct {
		const char *name;
		struct {
			dma_addr_t start;
			unsigned int length;
		} piece[3];
		u32 count;
		int rga3;
		int rga2;
		bool scattered;		/* RGA2 needs a page table */
	} cases[] = {
		{ "one piece", { { 0x1000, 2 * PAGE_SIZE } }, 1 },
		{ "neighbours",
		  { { 0x1000, PAGE_SIZE }, { 0x1000 + PAGE_SIZE, PAGE_SIZE } },
		  2 },
		{ "gap", { { 0x1000, PAGE_SIZE }, { 0x90000, PAGE_SIZE } }, 2,
		  -EOPNOTSUPP, 0, true },
		{ "too short", { { 0x1000, PAGE_SIZE } }, 1, -EINVAL, -EINVAL },
		{ "too short, with a gap",
		  { { 0x1000, PAGE_SIZE }, { 0x90000, PAGE_SIZE - 1 } }, 2,
		  -EOPNOTSUPP, -EOPNOTSUPP },
		{ "empty piece", { { 0x1000, 0 }, { 0x1000, 2 * PAGE_SIZE } }, 2,
		  -EINVAL, -EINVAL },
		{ "empty piece after a gap",
		  { { 0x1000, PAGE_SIZE }, { 0x90000, PAGE_SIZE },
		    { 0xa0000, 0 } }, 3, -EOPNOTSUPP, -EOPNOTSUPP },
		{ "up to 4 GiB",
		  { { SZ_4G - 2 * PAGE_SIZE, 2 * PAGE_SIZE } }, 1 },
		{ "beyond 4 GiB", { { SZ_4G - PAGE_SIZE, 2 * PAGE_SIZE } }, 1,
		  -EOVERFLOW, 0, true },
	};
	const struct rk_rga_import import = { .size = 2 * PAGE_SIZE };

	for (u32 i = 0; i < 2 * ARRAY_SIZE(cases); i++) {
		const typeof(cases[0]) *c = &cases[i / 2];
		bool rga2 = i & 1;
		struct rk_rga_hw hw = {
			.engine = rga2 ? &rk_rga2_engine : &rk_rga3_engine,
		};
		struct rk_rga_mapping map = { .import = &import };
		struct scatterlist sgl[ARRAY_SIZE(c->piece)];
		struct sg_table sgt = {
			.sgl = sgl,
			.nents = c->count,
			.orig_nents = c->count,
		};
		int want = rga2 ? c->rga2 : c->rga3;

		sg_init_table(sgl, c->count);
		for (u32 p = 0; p < c->count; p++) {
			sg_dma_address(&sgl[p]) = c->piece[p].start;
			sg_dma_len(&sgl[p]) = c->piece[p].length;
		}
		KUNIT_EXPECT_EQ_MSG(test,
				    rk_rga_mapping_find_iova(&hw, &map, &sgt),
				    want, "%s, rga2 %d", c->name, rga2);
		KUNIT_EXPECT_EQ_MSG(test, map.scattered, rga2 && c->scattered,
				    "%s, rga2 %d", c->name, rga2);
		if (!want)
			KUNIT_EXPECT_EQ_MSG(test, map.iova,
					    map.scattered ? 0 : c->piece[0].start,
					    "%s, rga2 %d", c->name, rga2);
	}
}

static struct kunit_case rk_rga_dma_test_cases[] = {
	KUNIT_CASE(rk_rga_iova_span_kunit),
	KUNIT_CASE(rk_rga_mapping_find_iova_kunit),
	{ }
};

static struct kunit_suite rk_rga_dma_test_suite = {
	.name = "rk_rga_rewrite_dma",
	.test_cases = rk_rga_dma_test_cases,
};

kunit_test_suite(rk_rga_dma_test_suite);
