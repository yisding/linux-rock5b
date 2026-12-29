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

static struct kunit_case rk_rga_dma_test_cases[] = {
	KUNIT_CASE(rk_rga_iova_span_kunit),
	{ }
};

static struct kunit_suite rk_rga_dma_test_suite = {
	.name = "rk_rga_rewrite_dma",
	.test_cases = rk_rga_dma_test_cases,
};

kunit_test_suite(rk_rga_dma_test_suite);
