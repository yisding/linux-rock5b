// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

/* Which ends of a buffer get a shadow page, with cache lines of 64 bytes. */
static void rk_rga_userptr_shadow_layout_kunit(struct kunit *test)
{
	static const struct {
		u32 offset;
		size_t size;
		u32 page_count;
		struct rk_rga_userptr_shadow_layout want;
	} good[] = {
		{ 0, PAGE_SIZE, 1, { .tail_length = PAGE_SIZE } },
		{ 1, PAGE_SIZE - 1, 1,
		  { .head = true, .tail_length = PAGE_SIZE } },
		{ 0, 65, 1, { .tail = true, .tail_length = 65 } },
		{ 1, PAGE_SIZE, 2,
		  { .head = true, .tail = true, .tail_page = 1,
		    .tail_length = 1 } },
		/* The end is aligned, but the piece in its page is short. */
		{ 0, PAGE_SIZE + 64, 2,
		  { .tail = true, .tail_page = 1, .tail_length = 64 } },
		{ 0, PAGE_SIZE + 128, 2,
		  { .tail_page = 1, .tail_length = 128 } },
	};
	struct rk_rga_userptr_shadow_layout layout;

	for (u32 i = 0; i < ARRAY_SIZE(good); i++) {
		KUNIT_ASSERT_EQ(test,
				rk_rga_userptr_shadow_layout(good[i].offset,
							     good[i].size,
							     good[i].page_count,
							     64, 64, &layout),
				0);
		KUNIT_EXPECT_EQ_MSG(test, layout.head, good[i].want.head,
				    "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, layout.tail, good[i].want.tail,
				    "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, layout.tail_page,
				    good[i].want.tail_page, "case %u", i);
		KUNIT_EXPECT_EQ_MSG(test, layout.tail_length,
				    good[i].want.tail_length, "case %u", i);
	}

	KUNIT_EXPECT_EQ(test,
			rk_rga_userptr_shadow_layout(PAGE_SIZE - 1, SIZE_MAX,
						     1, 64, 64, &layout),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test,
			rk_rga_userptr_shadow_layout(1, PAGE_SIZE, 1, 64, 64,
						     &layout),
			-EOVERFLOW);
	KUNIT_EXPECT_EQ(test,
			rk_rga_userptr_shadow_layout(0, 1, 1, 48, 64,
						     &layout),
			-EINVAL);
}

/* A run whose only mapping is a page of user memory with a shadow. */
struct rk_rga_kunit_shadow {
	struct rk_rga_hw *hw;
	struct rk_rga_run *run;
	struct rk_rga_mapping *map;
	struct page *original;
	struct page *pages[1];
	struct rk_rga_import import;
	struct rk_rga_userptr_view view;
};

static struct rk_rga_kunit_shadow *
rk_rga_kunit_shadow(struct kunit *test, enum dma_data_direction dir)
{
	struct rk_rga_kunit_shadow *s = kunit_kzalloc(test, sizeof(*s),
						      GFP_KERNEL);
	struct page *stale;

	KUNIT_ASSERT_NOT_NULL(test, s);
	s->hw = rk_rga_kunit_alloc_hw(test);
	s->hw->dev = kunit_kzalloc(test, sizeof(*s->hw->dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->hw->dev);
	s->hw->rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, s->hw->rga);
	s->original = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, s->original);
	s->pages[0] = s->original;
	s->view.pages = s->pages;
	s->import.rga = s->hw->rga;

	s->run = rk_rga_kunit_run(test, NULL);
	s->run->mem.count = 1;
	s->map = &s->run->mem.maps[0];
	*s->map = (struct rk_rga_mapping) {
		.import = &s->import,
		.dir = dir,
		.view = &s->view,
		/* It is empty: only the shadow is of interest here. */
		.sgt = &s->view.sgt,
	};
	/*
	 * Best effort: leave a recognisable pattern in the page the allocator
	 * is most likely to hand out next, so a missing clear is visible even
	 * without init_on_alloc.
	 */
	stale = alloc_page(GFP_KERNEL);
	if (stale) {
		memset(page_address(stale), 0x5a, PAGE_SIZE);
		__free_page(stale);
	}
	KUNIT_EXPECT_EQ(test, rk_rga_userptr_add_shadow(s->map, 0, 17, 31,
							GFP_KERNEL), 0);
	KUNIT_EXPECT_EQ(test, s->view.shadow_count, 1U);

	return s;
}

static void rk_rga_kunit_shadow_free(struct rk_rga_kunit_shadow *s)
{
	__free_page(s->view.shadows[0].shadow);
	if (s->view.shadows[0].before)
		__free_page(s->view.shadows[0].before);
	__free_page(s->original);
}

static void rk_rga_userptr_shadow_copy_kunit(struct kunit *test)
{
	struct rk_rga_kunit_shadow *s =
		rk_rga_kunit_shadow(test, DMA_BIDIRECTIONAL);
	struct rk_rga_stats *stats = &s->hw->rga->stats;
	struct rk_rga_run *run = s->run;
	u8 *original = page_address(s->original);
	u8 *copy = page_address(s->view.shadows[0].shadow);

	memset(original, 0xa5, PAGE_SIZE);
	memset(copy, 0x5a, PAGE_SIZE);

	KUNIT_EXPECT_EQ(test, rk_rga_run_to_device(s->hw, run), 0);
	KUNIT_EXPECT_TRUE(test, s->map->on_device);
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->shadow_copy_to_bytes), 31LL);
	KUNIT_EXPECT_EQ(test, copy[16], (u8)0x5a);
	KUNIT_EXPECT_EQ(test, copy[17], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, copy[47], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, copy[48], (u8)0x5a);
	memset(copy + 17, 0xc3, 30);
	/* Another job finishes a row this one was not asked to write. */
	original[47] = 0x99;

	rk_rga_userptr_to_cpu(s->hw, s->map);
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->shadow_copy_from_bytes),
			31LL);
	KUNIT_EXPECT_EQ(test, original[16], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, original[17], (u8)0xc3);
	KUNIT_EXPECT_EQ(test, original[46], (u8)0xc3);
	KUNIT_EXPECT_EQ(test, original[47], (u8)0x99);
	KUNIT_EXPECT_EQ(test, original[48], (u8)0xa5);

	/* The CPU may have moved on by the time a source is handed back. */
	memset(original + 17, 0x77, 31);
	s->map->dir = DMA_TO_DEVICE;
	rk_rga_userptr_to_cpu(s->hw, s->map);
	KUNIT_EXPECT_EQ(test, original[17], (u8)0x77);
	KUNIT_EXPECT_EQ(test, original[47], (u8)0x77);
	KUNIT_EXPECT_EQ(test, atomic64_read(&stats->shadow_copy_from_bytes),
			31LL);

	rk_rga_kunit_shadow_free(s);
}

/* The engine can read all of a shadow page, not only what is copied into it. */
static void rk_rga_userptr_shadow_zeroed_kunit(struct kunit *test)
{
	struct rk_rga_kunit_shadow *s;

	s = rk_rga_kunit_shadow(test, DMA_BIDIRECTIONAL);
	KUNIT_EXPECT_PTR_EQ(test, s->view.shadows[0].original, s->original);
	KUNIT_EXPECT_PTR_EQ(test, s->pages[0], s->view.shadows[0].shadow);
	KUNIT_EXPECT_NOT_NULL(test, s->view.shadows[0].before);
	KUNIT_EXPECT_NULL(test,
			  memchr_inv(page_address(s->view.shadows[0].shadow),
				     0, PAGE_SIZE));
	rk_rga_kunit_shadow_free(s);

	/* What is only read is never compared. */
	s = rk_rga_kunit_shadow(test, DMA_TO_DEVICE);
	KUNIT_EXPECT_NULL(test, s->view.shadows[0].before);
	rk_rga_kunit_shadow_free(s);
}

static struct kunit_case rk_rga_userptr_test_cases[] = {
	KUNIT_CASE(rk_rga_userptr_shadow_layout_kunit),
	KUNIT_CASE(rk_rga_userptr_shadow_copy_kunit),
	KUNIT_CASE(rk_rga_userptr_shadow_zeroed_kunit),
	{ }
};

static struct kunit_suite rk_rga_userptr_test_suite = {
	.name = "rk_rga_rewrite_userptr",
	.test_cases = rk_rga_userptr_test_cases,
};

kunit_test_suite(rk_rga_userptr_test_suite);
