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

static void rk_rga_userptr_shadow_copy_kunit(struct kunit *test)
{
	struct rk_rga_userptr_view view = { .shadow_count = 1 };
	struct rk_rga_userptr_shadow_page *shadow = &view.shadows[0];
	struct sg_table sgt = {};
	struct device *dev;
	u8 *original;
	u8 *copy;

	dev = kunit_kzalloc(test, sizeof(*dev), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, dev);
	view.rga = rk_rga_kunit_alloc_service(test);
	KUNIT_ASSERT_NOT_NULL(test, view.rga);
	KUNIT_EXPECT_FALSE(test, rk_rga_userptr_sync_needed(&view, true));
	KUNIT_EXPECT_TRUE(test, rk_rga_userptr_sync_needed(&view, false));
	KUNIT_EXPECT_EQ(test, rk_rga_userptr_unmap_attrs(&view), 0UL);
	view.cpu_owned = true;
	KUNIT_EXPECT_TRUE(test, rk_rga_userptr_sync_needed(&view, true));
	KUNIT_EXPECT_FALSE(test, rk_rga_userptr_sync_needed(&view, false));
	KUNIT_EXPECT_EQ(test, rk_rga_userptr_unmap_attrs(&view),
			(unsigned long)DMA_ATTR_SKIP_CPU_SYNC);
	shadow->original = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow->original);
	shadow->shadow = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow->shadow);
	shadow->before = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, shadow->before);
	shadow->offset = 17;
	shadow->length = 31;

	original = kmap_local_page(shadow->original);
	memset(original, 0xa5, PAGE_SIZE);
	kunmap_local(original);
	copy = kmap_local_page(shadow->shadow);
	memset(copy, 0x5a, PAGE_SIZE);
	kunmap_local(copy);

	rk_rga_userptr_shadow_fill(&view);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&view.rga->stats.shadow_copy_to_bytes), 31LL);
	copy = kmap_local_page(shadow->shadow);
	KUNIT_EXPECT_EQ(test, copy[16], (u8)0x5a);
	KUNIT_EXPECT_EQ(test, copy[17], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, copy[47], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, copy[48], (u8)0x5a);
	memset(copy + shadow->offset, 0xc3, shadow->length - 1);
	kunmap_local(copy);
	/* Another job finishes a row this one was not asked to write. */
	original = kmap_local_page(shadow->original);
	original[47] = 0x99;
	kunmap_local(original);

	rk_rga_userptr_shadow_drain(&view);
	KUNIT_EXPECT_EQ(test,
			atomic64_read(&view.rga->stats.shadow_copy_from_bytes),
			31LL);
	original = kmap_local_page(shadow->original);
	KUNIT_EXPECT_EQ(test, original[16], (u8)0xa5);
	KUNIT_EXPECT_EQ(test, original[17], (u8)0xc3);
	KUNIT_EXPECT_EQ(test, original[46], (u8)0xc3);
	KUNIT_EXPECT_EQ(test, original[47], (u8)0x99);
	KUNIT_EXPECT_EQ(test, original[48], (u8)0xa5);
	/* The CPU may have moved on by the time a source is handed back. */
	memset(original + shadow->offset, 0x77, shadow->length);
	kunmap_local(original);

	view.dma_dir = DMA_TO_DEVICE;
	view.cpu_owned = false;
	rk_rga_sync_userptr_sgt(dev, &sgt, &view, true, false);
	KUNIT_EXPECT_TRUE(test, view.cpu_owned);
	original = kmap_local_page(shadow->original);
	KUNIT_EXPECT_EQ(test, original[17], (u8)0x77);
	KUNIT_EXPECT_EQ(test, original[47], (u8)0x77);
	kunmap_local(original);

	__free_page(shadow->before);
	__free_page(shadow->shadow);
	__free_page(shadow->original);
}

static void rk_rga_userptr_shadow_zeroed_kunit(struct kunit *test)
{
	struct rk_rga_userptr_view view = { .page_count = 1 };
	struct page *pages[1];
	struct page *original;
	struct page *stale;
	u8 *addr;

	original = alloc_page(GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, original);
	pages[0] = original;
	view.pages = pages;

	/*
	 * Best effort: leave a recognisable pattern in the page the allocator
	 * is most likely to hand out next, so a missing clear is visible even
	 * without init_on_alloc.
	 */
	stale = alloc_page(GFP_KERNEL);
	if (stale) {
		addr = kmap_local_page(stale);
		memset(addr, 0x5a, PAGE_SIZE);
		kunmap_local(addr);
		__free_page(stale);
	}

	KUNIT_EXPECT_EQ(test,
			rk_rga_add_userptr_shadow(&view, 0, 17, 31, GFP_KERNEL),
			0);
	KUNIT_EXPECT_EQ(test, view.shadow_count, (u8)1);
	if (view.shadow_count == 1) {
		KUNIT_EXPECT_PTR_EQ(test, view.shadows[0].original, original);
		KUNIT_EXPECT_PTR_EQ(test, pages[0], view.shadows[0].shadow);
		addr = kmap_local_page(view.shadows[0].shadow);
		KUNIT_EXPECT_NULL(test, memchr_inv(addr, 0, PAGE_SIZE));
		kunmap_local(addr);
		__free_page(view.shadows[0].shadow);
		KUNIT_ASSERT_NOT_NULL(test, view.shadows[0].before);
		__free_page(view.shadows[0].before);
	}
	__free_page(original);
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
