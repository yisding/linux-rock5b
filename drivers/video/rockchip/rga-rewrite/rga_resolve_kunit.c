// SPDX-License-Identifier: GPL-2.0-only
#include "rga_kunit.h"

static void rk_rga_direct_img_mem_type_kunit(struct kunit *test)
{
	struct rga_req task = {};

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_RGBA_8888);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src.yrgb_addr = (u64)INT_MAX + 1;
	task.dst.yrgb_addr = (u64)INT_MAX + PAGE_SIZE + 1;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
	task.src.vir_w = U16_MAX;
	task.src.vir_h = U16_MAX;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);

	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_RGBA_8888,
					 RK_RGA_FORMAT_RGBA_8888);

	/* Each image needs its own MMU flag, or its address is physical. */
	task.mmu_info.mmu_flag = RK_RGA_MMU_DST;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EOPNOTSUPP);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EOPNOTSUPP);
	task.mmu_info.mmu_flag |= RK_RGA_MMU_DST;
	task.pat = task.src;
	task.bsfilter_flag = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EOPNOTSUPP);
	task.mmu_info.mmu_flag |= RK_RGA_MMU_SRC1;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
	task.mmu_info.mmu_flag ^= RK_RGA_MMU_SRC1 | RK_RGA_MMU_ELSE;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);

	/* A missing image is invalid; one named by its chroma address is not. */
	task.src.yrgb_addr = 0;
	task.src.uv_addr = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	task.src.uv_addr = 0x1000;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);

	/* 8K P010: vir_w is a 15360-byte stride, not a pixel count. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP_10B,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src = rk_rga_kunit_img(5, RK_RGA_FORMAT_YCBCR_420_SP_10B,
				    7680, 4320);
	task.src.compact_mode = RK_RGA_10BIT_INCOMPACT;
	rk_rga_kunit_img_10b_stride(&task.src);
	task.dst = rk_rga_kunit_img(6, RK_RGA_FORMAT_YCBCR_420_SP, 3840, 2160);
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE + 16;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	/* The active window is still bounded by the 8192-pixel canvas. */
	task.src.vir_w = RK_RGA_MAX_BYTE_STRIDE;
	task.src.act_w = 8194;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
}

static void rk_rga_userptr_backing_identity_kunit(struct kunit *test)
{
	const phys_addr_t base = SZ_1M;
	struct page *backing = alloc_pages(GFP_KERNEL, 2);
	struct page *first_pages[] = { &backing[0], &backing[1] };
	struct page *same_pages[] = { &backing[0], &backing[1] };
	struct page *different_pages[] = { &backing[2], &backing[3] };
	struct page *partial_pages[] = { &backing[1], &backing[2] };
	struct page *reordered_pages[] = { &backing[1], &backing[0] };
	struct page *built_pages[] = { &backing[1], &backing[0] };
	struct page *duplicate_pages[] = { &backing[0], &backing[0] };
	struct page *head_pages[] = { &backing[3] };
	struct page *tail_pages[] = { &backing[3] };
	struct rk_rga_extent first_extents[] = {
		{ base, PAGE_SIZE },
		{ base + PAGE_SIZE, PAGE_SIZE },
	};
	struct rk_rga_extent same_extents[] = {
		{ base, PAGE_SIZE },
		{ base + PAGE_SIZE, PAGE_SIZE },
	};
	struct rk_rga_extent different_extents[] = {
		{ base + 2 * PAGE_SIZE, PAGE_SIZE },
		{ base + 3 * PAGE_SIZE, PAGE_SIZE },
	};
	struct rk_rga_extent partial_extents[] = {
		{ base + PAGE_SIZE, PAGE_SIZE },
		{ base + 2 * PAGE_SIZE, PAGE_SIZE },
	};
	struct rk_rga_extent reordered_extents[] = {
		{ base, PAGE_SIZE },
		{ base + PAGE_SIZE, PAGE_SIZE },
	};
	struct rk_rga_extent head_extent = { base + 3 * PAGE_SIZE, 512 };
	struct rk_rga_extent tail_extent = {
		base + 3 * PAGE_SIZE + 512, 512
	};
	struct rk_rga_import *fixture;
	struct rk_rga_import *first;
	struct rk_rga_import *candidate;
	struct rk_rga_import *head;
	struct rk_rga_import *tail;
	struct rk_rga_import *built;
	struct rk_rga_import *duplicate;
	struct rk_rga_task_imports planes = {};
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
	};

	KUNIT_ASSERT_NOT_NULL(test, backing);
	fixture = kunit_kcalloc(test, 6, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	first = &fixture[0];
	candidate = &fixture[1];
	head = &fixture[2];
	tail = &fixture[3];
	built = &fixture[4];
	duplicate = &fixture[5];

	first->type = RK_RGA_IMPORT_USERPTR;
	first->pages = first_pages;
	first->userptr_extents = first_extents;
	first->size = 2 * PAGE_SIZE;
	first->page_count = ARRAY_SIZE(first_pages);
	first->userptr_extent_count = ARRAY_SIZE(first_extents);
	candidate->type = RK_RGA_IMPORT_USERPTR;
	candidate->pages = same_pages;
	candidate->userptr_extents = same_extents;
	candidate->size = 2 * PAGE_SIZE;
	candidate->page_count = ARRAY_SIZE(same_pages);
	candidate->userptr_extent_count = ARRAY_SIZE(same_extents);
	head->type = RK_RGA_IMPORT_USERPTR;
	head->pages = head_pages;
	head->userptr_extents = &head_extent;
	head->size = 512;
	head->page_count = ARRAY_SIZE(head_pages);
	head->userptr_extent_count = 1;
	tail->type = RK_RGA_IMPORT_USERPTR;
	tail->pages = tail_pages;
	tail->userptr_extents = &tail_extent;
	tail->size = 512;
	tail->page_count = ARRAY_SIZE(tail_pages);
	tail->userptr_extent_count = 1;
	tail->page_offset = 512;
	built->type = RK_RGA_IMPORT_USERPTR;
	built->pages = built_pages;
	built->size = PAGE_SIZE;
	built->page_count = ARRAY_SIZE(built_pages);
	built->page_offset = 100;
	duplicate->type = RK_RGA_IMPORT_USERPTR;
	duplicate->pages = duplicate_pages;
	duplicate->size = 2 * PAGE_SIZE;
	duplicate->page_count = ARRAY_SIZE(duplicate_pages);

	/* Different VAs with identical pinned backing canonicalize. */
	KUNIT_EXPECT_TRUE(test, rk_rga_import_same_memory(first, candidate));

	/* Reusing a VA for different pages must not reuse the old import. */
	candidate->pages = different_pages;
	candidate->userptr_extents = different_extents;
	KUNIT_EXPECT_FALSE(test, rk_rga_import_same_memory(first, candidate));

	/*
	 * A partial overlap is a separate import.  Tasks take turns, so one
	 * task may write what another reads, and readers may share; only a task
	 * that writes bytes it also maps through another import is refused.
	 */
	candidate->pages = partial_pages;
	candidate->userptr_extents = partial_extents;
	KUNIT_EXPECT_FALSE(test, rk_rga_import_same_memory(first, candidate));
	planes.src.yrgb = first;
	planes.dst.yrgb = candidate;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes),
			-EOPNOTSUPP);
	planes.dst.yrgb = tail;
	planes.pat.yrgb = candidate;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes), 0);
	planes.pat.yrgb = NULL;
	planes.dst.yrgb = first;
	planes.dst.uv = candidate;
	planes.src.yrgb = tail;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes),
			-EOPNOTSUPP);
	planes.dst.uv = NULL;

	/* Equal coverage in a different logical page order is still unsafe. */
	candidate->pages = reordered_pages;
	candidate->userptr_extents = reordered_extents;
	KUNIT_EXPECT_FALSE(test, rk_rga_import_same_memory(first, candidate));
	planes.src.yrgb = candidate;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes),
			-EOPNOTSUPP);

	/* Sharing a page is safe when the covered byte intervals are disjoint. */
	planes.src.yrgb = head;
	planes.dst.yrgb = tail;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &planes), 0);

	/* Extent construction preserves per-page byte coverage while sorting. */
	KUNIT_ASSERT_EQ(test, rk_rga_userptr_build_extents(built), 0);
	KUNIT_ASSERT_EQ(test, built->userptr_extent_count, 2U);
	KUNIT_EXPECT_EQ(test, built->userptr_extents[0].start,
			page_to_phys(&backing[0]));
	KUNIT_EXPECT_EQ(test, built->userptr_extents[0].length, (size_t)100);
	KUNIT_EXPECT_EQ(test, built->userptr_extents[1].start,
			page_to_phys(&backing[1]) + 100);
	KUNIT_EXPECT_EQ(test, built->userptr_extents[1].length,
			PAGE_SIZE - 100);
	kvfree(built->userptr_extents);

	/* One logical buffer may not map two ranges onto the same physical bytes. */
	KUNIT_EXPECT_EQ(test, rk_rga_userptr_build_extents(duplicate),
			-EOPNOTSUPP);
	kvfree(duplicate->userptr_extents);
	__free_pages(backing, 2);
}

static void rk_rga_cross_type_alias_kunit(struct kunit *test)
{
	struct rk_rga_import dmabuf = {
		.type = RK_RGA_IMPORT_DMABUF,
	};
	struct rk_rga_import userptr = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_import *pair[] = { &dmabuf, &userptr };

	refcount_set(&dmabuf.refs, 1);
	refcount_set(&userptr.refs, 1);

	/*
	 * A file-backed USERPTR may be a view of the DMA-BUF, and public APIs
	 * cannot prove otherwise, so the pair fails closed in both resolution
	 * orders.  Anonymous memory is never a DMA-BUF mapping, so the pair is
	 * admitted once the pin has proved the range anonymous: the ordinary
	 * "CPU-filled source into a DMA-BUF destination" legacy blit.
	 */
	for (u32 i = 0; i < 4; i++) {
		struct rk_rga_import *first = pair[i & 1];
		struct rk_rga_import *second = pair[!(i & 1)];
		struct rk_rga_import *imports[2] = { first };
		u32 import_count = 1;

		userptr.userptr_anon_backed = i & 2;
		refcount_inc(&second->refs);
		KUNIT_EXPECT_PTR_EQ(test,
				    rk_rga_add_import(imports, &import_count,
						      second),
				    i & 2 ? second : ERR_PTR(-EOPNOTSUPP));
		KUNIT_EXPECT_EQ(test, import_count, i & 2 ? 2U : 1U);
		KUNIT_EXPECT_EQ(test, refcount_read(&second->refs),
				i & 2 ? 2 : 1);
		if (i & 2)
			refcount_dec(&second->refs);
	}
}

static void rk_rga_distinct_dmabuf_provenance_kunit(struct kunit *test)
{
	struct dma_buf object_a = {};
	struct dma_buf object_b = {};
	struct rk_rga_extent first_extents[] = {
		{ 0x100000, PAGE_SIZE }, { 0x300000, PAGE_SIZE },
	};
	struct rk_rga_extent disjoint_extents[] = {
		{ 0x500000, PAGE_SIZE }, { 0x700000, PAGE_SIZE },
	};
	struct rk_rga_extent overlap_extents[] = {
		{ 0x100800, PAGE_SIZE },
	};
	struct rk_rga_extent equal_extents[] = {
		{ 0x100000, PAGE_SIZE }, { 0x300000, PAGE_SIZE },
	};
	struct rk_rga_extent self_alias_extents[] = {
		{ 0x900800, PAGE_SIZE }, { 0x900000, PAGE_SIZE },
	};
	struct rk_rga_import first = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &object_a,
		.size = 2 * PAGE_SIZE,
	};
	struct rk_rga_import candidate = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &object_b,
		.size = 2 * PAGE_SIZE,
	};
	struct rk_rga_import *imports[3] = { &first };
	u32 import_count = 1;

	refcount_set(&first.refs, 1);
	refcount_set(&candidate.refs, 2);

	/* Object-level validation never infers backing from an attachment. */
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_add_import(imports, &import_count,
					      &candidate),
			    &candidate);

	/* Exact per-job targets accept disjoint mappings and reject any alias. */
	KUNIT_EXPECT_FALSE(test,
			   rk_rga_extents_overlap(
				   first_extents, ARRAY_SIZE(first_extents),
				   disjoint_extents,
				   ARRAY_SIZE(disjoint_extents)));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_extents_overlap(
				  first_extents, ARRAY_SIZE(first_extents),
				  overlap_extents,
				  ARRAY_SIZE(overlap_extents)));
	KUNIT_EXPECT_TRUE(test,
			  rk_rga_extents_overlap(
				  first_extents, ARRAY_SIZE(first_extents),
				  equal_extents,
				  ARRAY_SIZE(equal_extents)));

	/* Only stable DMA-BUF object identity canonicalizes imports. */
	candidate.dmabuf = &object_a;
	import_count = 1;
	KUNIT_EXPECT_PTR_EQ(test,
			    rk_rga_add_import(imports, &import_count,
					      &candidate),
			    &first);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &first);
	KUNIT_EXPECT_EQ(test, refcount_read(&first.refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&candidate.refs), 1);

	/* A single exported object may not alias itself internally either. */
	KUNIT_EXPECT_EQ(test,
			rk_rga_extents_sort(self_alias_extents,
					    ARRAY_SIZE(self_alias_extents)),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test,
			rk_rga_extents_sort(disjoint_extents,
					    ARRAY_SIZE(disjoint_extents)), 0);
}

static void rk_rga_handle_dmabuf_alias_kunit(struct kunit *test)
{
	struct rk_rga_session session = {};
	struct dma_buf dmabuf = {};
	struct rk_rga_import first = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.size = 4096,
	};
	struct rk_rga_import duplicate = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.size = 4096,
	};
	struct rk_rga_import *imports[2] = { &first };
	u32 import_count = 1;
	struct rk_rga_import *found = NULL;
	int handle;

	idr_init(&session.imports);
	refcount_set(&first.refs, 1);
	refcount_set(&duplicate.refs, 1);
	handle = idr_alloc(&session.imports, &duplicate, 1, 2, GFP_KERNEL);
	KUNIT_ASSERT_EQ(test, handle, 1);

	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_handle_locked(&session, handle, 64,
						     imports, &import_count,
						     &found),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &first);
	KUNIT_EXPECT_PTR_EQ(test, found, &first);
	KUNIT_EXPECT_EQ(test, refcount_read(&first.refs), 2);
	KUNIT_EXPECT_EQ(test, refcount_read(&duplicate.refs), 1);

	refcount_dec(&first.refs);
	idr_destroy(&session.imports);
}

static void rk_rga_explicit_plane_dmabuf_alias_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct dma_buf dmabuf = {};
	struct rk_rga_import y = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.size = 2 * PAGE_SIZE,
	};
	struct rk_rga_import uv = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &dmabuf,
		.size = PAGE_SIZE,
	};
	struct rk_rga_import *imports[2] = {};
	struct rk_rga_img_imports img_imports = {};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.act_w = 32,
		.act_h = 32,
		.vir_w = 32,
		.vir_h = 32,
	};
	u32 import_count = 0;
	int y_handle;
	int uv_handle;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	rk_rga_session_init(session, NULL);
	refcount_set(&y.refs, 1);
	refcount_set(&uv.refs, 1);
	y_handle = idr_alloc(&session->imports, &y, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, y_handle, 0);
	uv_handle = idr_alloc(&session->imports, &uv, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, uv_handle, 0);

	/*
	 * One handle with implicit contiguous planes remains supported.  The
	 * nonzero v_addr is librga's legacy base + pixel-count placeholder, not
	 * a third handle, because uv_addr is zero.
	 */
	img.yrgb_addr = y_handle;
	img.v_addr = 32 * 32;
	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_locked(session, &img,
							  imports,
							  &import_count,
							  &img_imports),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.yrgb, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.v, NULL);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);

	/* The same placeholder is valid for a single-handle FBC image. */
	memset(imports, 0, sizeof(imports));
	memset(&img_imports, 0, sizeof(img_imports));
	import_count = 0;
	img.yrgb_addr = y_handle;
	img.uv_addr = 0;
	img.v_addr = 32 * 32;
	img.format = RK_RGA_FORMAT_RGBA_8888;
	img.rd_mode = RK_RGA_FBC_MODE;
	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_locked(session, &img,
							  imports,
							  &import_count,
							  &img_imports),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 1U);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.yrgb, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.v, NULL);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);

	/* Explicit planes cannot both start at offset zero in one object. */
	memset(imports, 0, sizeof(imports));
	memset(&img_imports, 0, sizeof(img_imports));
	import_count = 0;
	img.yrgb_addr = y_handle;
	img.uv_addr = uv_handle;
	img.v_addr = 0;
	img.format = RK_RGA_FORMAT_YCBCR_420_SP;
	img.rd_mode = RK_RGA_RASTER_MODE;
	KUNIT_EXPECT_EQ(test,
			rk_rga_resolve_img_handles_locked(session, &img,
							  imports,
							  &import_count,
							  &img_imports),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[0], &y);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &y);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&y.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&uv.refs), 1);

	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
}

static void rk_rga_explicit_plane_userptr_alias_kunit(struct kunit *test)
{
	struct rk_rga_session session = {};
	struct page backing = {};
	struct page *y_pages[] = { &backing };
	struct page *uv_pages[] = { &backing };
	struct rk_rga_extent y_extent = { SZ_1M, PAGE_SIZE };
	struct rk_rga_extent uv_extent = { SZ_1M, PAGE_SIZE };
	struct rk_rga_import y = {
		.type = RK_RGA_IMPORT_USERPTR,
		.pages = y_pages,
		.userptr_extents = &y_extent,
		.size = PAGE_SIZE,
		.page_count = ARRAY_SIZE(y_pages),
		.userptr_extent_count = 1,
	};
	struct rk_rga_import uv = {
		.type = RK_RGA_IMPORT_USERPTR,
		.pages = uv_pages,
		.userptr_extents = &uv_extent,
		.size = PAGE_SIZE,
		.page_count = ARRAY_SIZE(uv_pages),
		.userptr_extent_count = 1,
	};
	struct rk_rga_import *imports[2] = {};
	struct rk_rga_img_imports img_imports = {};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.act_w = 32,
		.act_h = 32,
		.vir_w = 32,
		.vir_h = 32,
	};
	u32 import_count = 0;
	int y_handle;
	int uv_handle;

	idr_init(&session.imports);
	refcount_set(&y.refs, 1);
	refcount_set(&uv.refs, 1);
	y_handle = idr_alloc(&session.imports, &y, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, y_handle, 0);
	uv_handle = idr_alloc(&session.imports, &uv, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, uv_handle, 0);
	img.yrgb_addr = y_handle;
	img.uv_addr = uv_handle;

	KUNIT_EXPECT_EQ(test,
			rk_rga_resolve_img_handles_locked(&session, &img,
							  imports,
							  &import_count,
							  &img_imports),
			-EOPNOTSUPP);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[0], &y);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &y);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&y.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&uv.refs), 1);

	idr_destroy(&session.imports);
}

static void rk_rga_explicit_plane_distinct_kunit(struct kunit *test)
{
	struct rk_rga_session *session;
	struct dma_buf y_dmabuf = {};
	struct dma_buf uv_dmabuf = {};
	struct rk_rga_import y = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &y_dmabuf,
		.size = PAGE_SIZE,
	};
	struct rk_rga_import uv = {
		.type = RK_RGA_IMPORT_DMABUF,
		.dmabuf = &uv_dmabuf,
		.size = PAGE_SIZE,
	};
	struct rk_rga_import *imports[2] = {};
	struct rk_rga_img_imports img_imports = {};
	struct rga_img_info_t img = {
		.format = RK_RGA_FORMAT_YCBCR_420_SP,
		.act_w = 32,
		.act_h = 32,
		.vir_w = 32,
		.vir_h = 32,
	};
	u32 import_count = 0;
	int y_handle;
	int uv_handle;

	session = kunit_kzalloc(test, sizeof(*session), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, session);
	rk_rga_session_init(session, NULL);
	refcount_set(&y.refs, 1);
	refcount_set(&uv.refs, 1);
	y_handle = idr_alloc(&session->imports, &y, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, y_handle, 0);
	uv_handle = idr_alloc(&session->imports, &uv, 1, 0, GFP_KERNEL);
	KUNIT_ASSERT_GT(test, uv_handle, 0);
	img.yrgb_addr = y_handle;
	img.uv_addr = uv_handle;

	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_locked(session, &img,
							  imports,
							  &import_count,
							  &img_imports),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_PTR_EQ(test, imports[0], &y);
	KUNIT_EXPECT_PTR_EQ(test, imports[1], &uv);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.yrgb, &y);
	KUNIT_EXPECT_PTR_EQ(test, img_imports.uv, &uv);
	for (u32 i = 0; i < import_count; i++)
		refcount_dec(&imports[i]->refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&y.refs), 1);
	KUNIT_EXPECT_EQ(test, refcount_read(&uv.refs), 1);

	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
}

static void rk_rga_zero_iova_import_binding_kunit(struct kunit *test)
{
	struct rga_req task = {};
	struct rk_rga_import *fixture;
	struct rk_rga_import *y;
	struct rk_rga_import *uv;
	struct rk_rga_import *dst;
	struct rk_rga_import *pat;
	struct rk_rga_task_imports task_imports = {};
	struct rk_rga_job job = {
		.tasks = &task,
		.task_imports = &task_imports,
		.task_count = 1,
		.import_count = 2,
	};
	u32 type_mask;

	fixture = kunit_kcalloc(test, 4, sizeof(*fixture), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, fixture);
	y = &fixture[0];
	uv = &fixture[1];
	dst = &fixture[2];
	pat = &fixture[3];

	/* Only the running task's destination is mapped for writing. */
	task_imports.src.yrgb = y;
	task_imports.src.uv = uv;
	task_imports.dst.yrgb = dst;
	KUNIT_EXPECT_EQ(test, rk_rga_job_import_dma_dir(&job, uv),
			DMA_TO_DEVICE);
	KUNIT_EXPECT_EQ(test, rk_rga_job_import_dma_dir(&job, dst),
			DMA_BIDIRECTIONAL);
	task_imports.dst.uv = uv;
	KUNIT_EXPECT_EQ(test, rk_rga_job_import_dma_dir(&job, uv),
			DMA_BIDIRECTIONAL);
	memset(&task_imports, 0, sizeof(task_imports));

	task.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 64, 64);
	task.dst = task.src;
	task.src.act_w = 32;
	task.dst.act_w = 32;
	task.dst.x_offset = 32;
	task_imports.src.yrgb = y;
	task_imports.dst.yrgb = y;
	rk_rga_task_use_import_identities(&task, &task_imports);
	KUNIT_EXPECT_TRUE(test, rk_rga_in_place_bitblt_allowed(&task));

	/*
	 * Scheduling derives presence and aliasing from import identities:
	 * unused pattern geometry stays absent, while a pattern mapped at
	 * IOVA zero remains present.
	 */
	task.render_mode = RK_RGA_RENDER_BITBLT;
	/* 128 wide: at/above RGA3's declared 68-pixel minimum window. */
	task.src = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64);
	task.dst = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64);
	task.pat = rk_rga_kunit_img(0, RK_RGA_FORMAT_RGBA_8888, 128, 64);
	task_imports.src.yrgb = y;
	task_imports.dst.yrgb = dst;
	task_imports.pat.yrgb = NULL;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_NE(test, type_mask, 0U);

	task_imports.pat.yrgb = pat;
	task.bsfilter_flag = 1;
	task.alpha_rop_flag = BIT(0) | BIT(3) | BIT(4) | BIT(9);
	task.PD_mode = RK_RGA_ALPHA_BLEND_SRC_OVER;
	task.feature.global_alpha_en = true;
	task.fg_global_alpha = 0xff;
	task.bg_global_alpha = 0xff;
	job.import_count = 3;
	KUNIT_ASSERT_EQ(test,
			rk_rga_kunit_task_type_mask(&job, 0, &type_mask), 0);
	KUNIT_EXPECT_TRUE(test, type_mask & RK_RGA_HW_TYPE_MASK_RGA3);
}

static void rk_rga_task_import_alias_kunit(struct kunit *test)
{
	struct dma_buf *object_a;
	struct dma_buf *object_b;
	struct rk_rga_import a = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_import b = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_import c = {
		.type = RK_RGA_IMPORT_USERPTR,
	};
	struct rk_rga_task_imports imports = {
		.src = {
			.yrgb = &a,
			.uv = &b,
		},
		.dst = {
			.yrgb = &c,
			.uv = &b,
		},
	};
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
	};

	object_a = kunit_kzalloc(test, sizeof(*object_a), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, object_a);
	object_b = kunit_kzalloc(test, sizeof(*object_b), GFP_KERNEL);
	KUNIT_ASSERT_NOT_NULL(test, object_b);

	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	imports.dst = imports.src;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports), 0);

	imports.src.yrgb = &c;
	imports.src.uv = NULL;
	imports.pat.yrgb = &a;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	imports.pat.yrgb = NULL;
	imports.dst.yrgb = &c;
	imports.dst.uv = &a;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	/* Disjoint device bounces cannot prove distinct outputs won't alias. */
	a.type = RK_RGA_IMPORT_DMABUF;
	b.type = RK_RGA_IMPORT_DMABUF;
	a.dmabuf = object_a;
	b.dmabuf = object_b;
	imports.src.yrgb = &c;
	imports.src.uv = NULL;
	imports.dst.yrgb = &a;
	imports.dst.uv = &b;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports),
			-EOPNOTSUPP);

	/* Duplicated handles canonicalize to one import/copyback identity. */
	imports.dst.uv = &a;
	KUNIT_EXPECT_EQ(test,
			rk_rga_validate_task_import_aliases(&task, &imports), 0);
}

static void rk_rga_direct_import_reuse_kunit(struct kunit *test)
{
	struct rk_rga_import import = {
		.type = RK_RGA_IMPORT_USERPTR,
		.size = 64 * 64 * 4,
	};
	struct rk_rga_import *imports[2] = {};
	struct rk_rga_task_imports planes = {};
	struct rk_rga_session session = {};
	struct rga_req task = {
		.render_mode = RK_RGA_RENDER_BITBLT,
		.src = {
			.yrgb_addr = 1,
			.format = RK_RGA_FORMAT_RGBA_8888,
			.act_w = 32,
			.act_h = 32,
			.vir_w = 64,
			.vir_h = 64,
		},
		.dst = {
			.yrgb_addr = 1,
			.format = RK_RGA_FORMAT_RGBA_8888,
			.act_w = 32,
			.act_h = 32,
			.x_offset = 16,
			.vir_w = 64,
			.vir_h = 64,
		},
	};
	u32 import_count = 0;

	refcount_set(&import.refs, 1);
	idr_init(&session.imports);
	KUNIT_ASSERT_EQ(test,
			idr_alloc(&session.imports, &import, 1, 2, GFP_KERNEL),
			1);
	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_locked(&session,
							  &task.src,
							  imports,
							  &import_count,
							  &planes.src),
			0);
	KUNIT_ASSERT_EQ(test,
			rk_rga_resolve_img_handles_locked(&session,
							  &task.dst,
							  imports,
							  &import_count,
							  &planes.dst),
			0);
	KUNIT_EXPECT_EQ(test, import_count, 2U);
	KUNIT_EXPECT_EQ(test, refcount_read(&import.refs), 3);
	KUNIT_EXPECT_PTR_EQ(test, planes.src.yrgb, &import);
	KUNIT_EXPECT_PTR_EQ(test, planes.dst.yrgb, &import);
	rk_rga_task_use_import_identities(&task, &planes);
	KUNIT_EXPECT_FALSE(test, rk_rga_in_place_bitblt_allowed(&task));

	task.dst.x_offset = 32;
	KUNIT_EXPECT_TRUE(test, rk_rga_in_place_bitblt_allowed(&task));

	/* Drop both uses without freeing stack data. */
	refcount_dec(&import.refs);
	refcount_dec(&import.refs);
	KUNIT_EXPECT_EQ(test, refcount_read(&import.refs), 1);

	import.size--;
	task.src.yrgb_addr = 1;
	task.src.uv_addr = 0;
	import_count = 0;
	memset(imports, 0, sizeof(imports));
	KUNIT_EXPECT_EQ(test,
			rk_rga_resolve_img_handles_locked(&session,
							  &task.src,
							  imports,
							  &import_count,
							  &planes.src),
			-EINVAL);
	KUNIT_EXPECT_EQ(test, import_count, 0U);
	KUNIT_EXPECT_EQ(test, refcount_read(&import.refs), 1);
	idr_destroy(&session.imports);
}

/*
 * GStreamer, FFmpeg and librga's own smoke test pass raw dma-buf fds, so their
 * 90/270-degree rotates reach the direct-fd preflight with the destination
 * window pre-swapped against a canvas-oriented vir.
 */
static void rk_rga_direct_rotate_preswapped_dst_kunit(struct kunit *test)
{
	struct rga_req task;

	/* mppvideodec rotation=90: NV12 320x240 onto a 256x144 BGRx canvas. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_BGRX_8888);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src = rk_rga_kunit_img(5, RK_RGA_FORMAT_YCBCR_420_SP, 320, 240);
	task.dst = rk_rga_kunit_img(6, RK_RGA_FORMAT_BGRX_8888, 256, 144);
	swap(task.dst.act_w, task.dst.act_h);
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
	task.sina = -65536;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);

	/* The window bound still holds where nothing rotates by 90. */
	task.sina = 0;
	task.cosa = -65536;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	task.rotate_mode = 0;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	/* Per-image rotate modes are left to the validators to refuse. */
	task.rotate_mode = 1;
	task.sina = 65536;
	task.dst.rotate_mode = 1;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	task.dst.rotate_mode = 0;
	/* A swapped canvas that is too small is still refused. */
	task.dst.vir_h = 143;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);
	task.dst.vir_h = 144;
	/* Only the destination is un-swapped. */
	swap(task.src.act_w, task.src.act_h);
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), -EINVAL);

	/* vpp_rkrga crop+transpose: 960x540 at (160,90) onto 360x640/384. */
	task = rk_rga_ffmpeg_bitblt_task(RK_RGA_FORMAT_YCBCR_420_SP,
					 RK_RGA_FORMAT_YCBCR_420_SP);
	task.mmu_info.mmu_flag = RK_RGA_MMU_SRC0 | RK_RGA_MMU_DST;
	task.src = rk_rga_kunit_img(14, RK_RGA_FORMAT_YCBCR_420_SP, 1920, 1088);
	task.src.x_offset = 160;
	task.src.y_offset = 90;
	task.src.act_w = 960;
	task.src.act_h = 540;
	task.dst = rk_rga_kunit_img(33, RK_RGA_FORMAT_YCBCR_420_SP, 384, 640);
	task.dst.act_w = 640;
	task.dst.act_h = 360;
	task.rotate_mode = 1;
	task.sina = 65536;
	task.cosa = 0;
	KUNIT_EXPECT_EQ(test, rk_rga_preflight_direct_task(&task), 0);
}

static struct kunit_case rk_rga_resolve_test_cases[] = {
	KUNIT_CASE(rk_rga_direct_img_mem_type_kunit),
	KUNIT_CASE(rk_rga_userptr_backing_identity_kunit),
	KUNIT_CASE(rk_rga_cross_type_alias_kunit),
	KUNIT_CASE(rk_rga_distinct_dmabuf_provenance_kunit),
	KUNIT_CASE(rk_rga_handle_dmabuf_alias_kunit),
	KUNIT_CASE(rk_rga_explicit_plane_dmabuf_alias_kunit),
	KUNIT_CASE(rk_rga_explicit_plane_userptr_alias_kunit),
	KUNIT_CASE(rk_rga_explicit_plane_distinct_kunit),
	KUNIT_CASE(rk_rga_zero_iova_import_binding_kunit),
	KUNIT_CASE(rk_rga_task_import_alias_kunit),
	KUNIT_CASE(rk_rga_direct_import_reuse_kunit),
	KUNIT_CASE(rk_rga_direct_rotate_preswapped_dst_kunit),
	{ }
};

static struct kunit_suite rk_rga_resolve_test_suite = {
	.name = "rk_rga_rewrite_resolve",
	.test_cases = rk_rga_resolve_test_cases,
};

kunit_test_suite(rk_rga_resolve_test_suite);
