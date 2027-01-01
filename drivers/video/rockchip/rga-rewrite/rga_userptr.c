// SPDX-License-Identifier: GPL-2.0-only
/*
 * Pinned user pages as one run sees them: a scatterlist of its own, with shadow
 * pages for the ends.
 *
 * A user buffer rarely begins or ends on a cache line.  Maintenance of a line
 * it shares with other data would lose what the CPU writes there meanwhile, so
 * the engine gets a copy of such a page, and only the buffer's own bytes
 * return.
 *
 * The CPU owns the pages from the end of rk_rga_userptr_map() until
 * rk_rga_userptr_to_device(), and again after rk_rga_userptr_to_cpu().  Every
 * other step finds them with the CPU, so unmapping never copies anything.
 *
 * "Route B": dma_map_sgtable() may map a scattered buffer in pieces, but RGA3
 * needs it in one.  When that happens we reserve one range of addresses, and
 * link the pages into it for as long as they are the engine's: linking and
 * unlinking also do the cache maintenance.  Such a mapping has map->iova_state
 * and no map->sgt; view->sgt still lists the pages, but its DMA fields are void.
 * debugfs route_b/ counts the mappings that needed a range, those that got one
 * ("ok"), and those whose pages are linked now.  force_remap there makes all user
 * memory take this way.
 *
 * A view belongs to one run; hw->run_lock is held for all of it.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

/* Find out in @layout which ends of a buffer share a cache line. */
VISIBLE_IF_KUNIT int
rk_rga_userptr_shadow_layout(unsigned int page_offset, size_t size,
			     unsigned int page_count, size_t cache_align,
			     size_t min_dma_align,
			     struct rk_rga_userptr_shadow_layout *layout)
{
	size_t capacity;
	size_t end;

	if (!size || !page_count || page_offset >= PAGE_SIZE ||
	    !is_power_of_2(cache_align))
		return -EINVAL;
	if (check_mul_overflow((size_t)page_count, (size_t)PAGE_SIZE,
			       &capacity) ||
	    check_add_overflow((size_t)page_offset, size, &end) ||
	    end > capacity)
		return -EOVERFLOW;

	layout->tail_page = (end - 1) >> PAGE_SHIFT;
	layout->tail_length = offset_in_page(end) ?: PAGE_SIZE;
	layout->head = !IS_ALIGNED(page_offset, cache_align);
	/* The DMA API may bounce a piece that short, and copy all of it back. */
	layout->tail = !IS_ALIGNED(end, cache_align) ||
		       layout->tail_length < 2 * min_dma_align;

	return 0;
}

static gfp_t rk_rga_userptr_shadow_gfp(struct device *dev)
{
	struct iommu_domain *domain = iommu_get_domain_for_dev(dev);
	gfp_t gfp = GFP_KERNEL;

	if (dma_get_mask(dev) <= DMA_BIT_MASK(32) &&
	    (!domain || !(domain->type & __IOMMU_DOMAIN_PAGING)))
		gfp |= GFP_DMA32;

	return gfp;
}

/* Let the view of @map show a new page in place of @page. */
VISIBLE_IF_KUNIT int rk_rga_userptr_add_shadow(struct rk_rga_mapping *map,
					       u32 page, size_t offset,
					       size_t length, gfp_t gfp)
{
	struct rk_rga_userptr_view *view = map->view;
	struct rk_rga_userptr_shadow_page *shadow;

	if (WARN_ON_ONCE(view->shadow_count == ARRAY_SIZE(view->shadows)))
		return -EINVAL;

	/* From here on the release of the view knows about it. */
	shadow = &view->shadows[view->shadow_count++];
	/*
	 * Only [offset, offset + length) is ever filled from the user page, but
	 * the mapping exposes the whole shadow page to the engine.  Zero it so
	 * the slack is never stale kernel memory, whatever init_on_alloc says.
	 */
	shadow->shadow = alloc_page(gfp | __GFP_ZERO);
	if (!shadow->shadow)
		return -ENOMEM;
	if (map->dir != DMA_TO_DEVICE) {
		shadow->before = alloc_page(GFP_KERNEL);
		if (!shadow->before)
			return -ENOMEM;
	}
	shadow->original = view->pages[page];
	shadow->offset = offset;
	shadow->length = length;
	view->pages[page] = shadow->shadow;

	return 0;
}

static int rk_rga_userptr_view_create(struct rk_rga_hw *hw,
				      struct rk_rga_mapping *map)
{
	const struct rk_rga_import *import = map->import;
	gfp_t gfp = rk_rga_userptr_shadow_gfp(hw->dev);
	struct rk_rga_userptr_shadow_layout layout;
	struct rk_rga_userptr_view *view;
	int ret;

	ret = rk_rga_userptr_shadow_layout(import->page_offset, import->size,
					   import->page_count,
					   dma_get_cache_alignment(),
					   ARCH_DMA_MINALIGN, &layout);
	if (ret)
		return ret;

	view = kzalloc_obj(*view, GFP_KERNEL);
	if (!view)
		return -ENOMEM;
	map->view = view;
	view->pages = kvmemdup(import->pages,
			       array_size(import->page_count,
					  sizeof(*view->pages)), GFP_KERNEL);
	if (!view->pages)
		return -ENOMEM;

	/* One shadow is enough for both ends in one page. */
	if (layout.head || (layout.tail && !layout.tail_page))
		ret = rk_rga_userptr_add_shadow(map, 0, import->page_offset,
						min(import->size,
						    PAGE_SIZE - import->page_offset),
						gfp);
	if (!ret && layout.tail && layout.tail_page)
		ret = rk_rga_userptr_add_shadow(map, layout.tail_page, 0,
						layout.tail_length, gfp);
	if (ret)
		return ret;

	view->shadow_head = layout.head;
	view->shadow_tail = layout.tail;
	if (view->shadow_head)
		atomic_inc(&hw->rga->stats.shadow_head_active_count);
	if (view->shadow_tail)
		atomic_inc(&hw->rga->stats.shadow_tail_active_count);

	return 0;
}

static void rk_rga_userptr_view_release(struct rk_rga_hw *hw,
					struct rk_rga_userptr_view *view)
{
	sg_free_table(&view->sgt);
	for (u32 i = 0; i < view->shadow_count; i++) {
		if (view->shadows[i].shadow)
			__free_page(view->shadows[i].shadow);
		if (view->shadows[i].before)
			__free_page(view->shadows[i].before);
	}
	if (view->shadow_head)
		atomic_dec(&hw->rga->stats.shadow_head_active_count);
	if (view->shadow_tail)
		atomic_dec(&hw->rga->stats.shadow_tail_active_count);
	kvfree(view->pages);
	kfree(view);
}

static void rk_rga_userptr_shadow_fill(struct rk_rga_mapping *map)
{
	struct rk_rga_userptr_view *view = map->view;

	for (u32 i = 0; i < view->shadow_count; i++) {
		struct rk_rga_userptr_shadow_page *shadow = &view->shadows[i];

		memcpy_page(shadow->shadow, shadow->offset, shadow->original,
			    shadow->offset, shadow->length);
		if (shadow->before)
			memcpy_page(shadow->before, shadow->offset,
				    shadow->shadow, shadow->offset,
				    shadow->length);
		atomic64_add(shadow->length,
			     &map->import->rga->stats.shadow_copy_to_bytes);
	}
}

/*
 * Give the user page only the bytes the engine changed.  A shadow covers all
 * of the buffer that falls in its page, while the task may own a few rows of
 * it: another job, or the CPU, can have written the rest since the shadow was
 * filled.  Bytes the engine rewrote with the value they had need no copy.
 */
static void rk_rga_userptr_shadow_drain(struct rk_rga_mapping *map)
{
	struct rk_rga_userptr_view *view = map->view;

	for (u32 i = 0; i < view->shadow_count; i++) {
		struct rk_rga_userptr_shadow_page *shadow = &view->shadows[i];
		u8 *original = kmap_local_page(shadow->original);
		u8 *copy = kmap_local_page(shadow->shadow);
		u8 *before = kmap_local_page(shadow->before);

		for (size_t b = shadow->offset;
		     b < shadow->offset + shadow->length; b++)
			if (copy[b] != before[b])
				WRITE_ONCE(original[b], copy[b]);
		kunmap_local(before);
		kunmap_local(copy);
		kunmap_local(original);
		atomic64_add(shadow->length,
			     &map->import->rga->stats.shadow_copy_from_bytes);
	}
}

/* Route B: find addresses for the pages of @map->import. */
static int rk_rga_userptr_reserve_iova(struct rk_rga_hw *hw,
				       struct rk_rga_mapping *map)
{
	const struct rk_rga_import *import = map->import;
	size_t size = (size_t)import->page_count << PAGE_SHIFT;

	atomic_inc(&hw->rga->stats.route_b_attempt_count);
	if (!device_iommu_mapped(hw->dev))
		return -EOPNOTSUPP;
	/* This minds dev->bus_dma_limit, which rk_rga3_init() has set. */
	if (!dma_iova_try_alloc(hw->dev, &map->iova_state, 0, size))
		return -ENOMEM;
	map->iova = map->iova_state.addr + import->page_offset;
	/* Not when the pages are linked: the job may yet be refused. */
	atomic_inc(&hw->rga->stats.route_b_ok_count);

	return 0;
}

/* Route B: put the pages there, clean for the engine. */
static int rk_rga_userptr_link(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	struct dma_iova_state *state = &map->iova_state;
	struct scatterlist *sg;
	size_t linked = 0;
	unsigned int i;
	int ret;

	/* Whole pages: a shorter piece could end up in a bounce buffer. */
	for_each_sgtable_sg(&map->view->sgt, sg, i) {
		size_t len = PAGE_ALIGN(sg->offset + sg->length);

		ret = dma_iova_link(hw->dev, state, page_to_phys(sg_page(sg)),
				    linked, len, map->dir, 0);
		if (ret)
			goto err_unlink;
		linked += len;
	}
	ret = dma_iova_sync(hw->dev, state, 0, linked);
	if (ret)
		goto err_unlink;

	atomic_inc(&hw->rga->stats.route_b_active_count);

	return 0;

err_unlink:
	/* The engine has not seen the pages: what the CPU has is right. */
	if (linked)
		dma_iova_unlink(hw->dev, state, 0, linked, map->dir,
				DMA_ATTR_SKIP_CPU_SYNC);
	return ret;
}

static void rk_rga_userptr_unlink(struct rk_rga_hw *hw,
				  struct rk_rga_mapping *map)
{
	struct dma_iova_state *state = &map->iova_state;

	dma_iova_unlink(hw->dev, state, 0, dma_iova_size(state), map->dir, 0);
	atomic_dec(&hw->rga->stats.route_b_active_count);
}

/* Undo rk_rga_userptr_map(), also one that failed half way. */
void rk_rga_userptr_unmap(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	if (dma_use_iova(&map->iova_state))
		dma_iova_free(hw->dev, &map->iova_state);
	else if (map->sgt)
		dma_unmap_sgtable(hw->dev, map->sgt, map->dir,
				  DMA_ATTR_SKIP_CPU_SYNC);
	rk_rga_userptr_view_release(hw, map->view);
}

/* Give the pages to the engine, with what the user has put into them. */
int rk_rga_userptr_to_device(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	int ret = 0;

	rk_rga_userptr_shadow_fill(map);
	if (dma_use_iova(&map->iova_state))
		ret = rk_rga_userptr_link(hw, map);
	else
		dma_sync_sgtable_for_device(hw->dev, map->sgt, map->dir);
	map->on_device = !ret;

	return ret;
}

/* Take the pages back, and give the user what the engine has put into them. */
void rk_rga_userptr_to_cpu(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	map->on_device = false;
	if (dma_use_iova(&map->iova_state))
		rk_rga_userptr_unlink(hw, map);
	else
		dma_sync_sgtable_for_cpu(hw->dev, map->sgt, map->dir);
	/* A source's shadows only hold what the CPU put there. */
	if (map->dir != DMA_TO_DEVICE)
		rk_rga_userptr_shadow_drain(map);
}

/*
 * Map the pages of @map->import, which are the CPU's afterwards.  After an
 * error, what has been done is for rk_rga_userptr_unmap() to undo.
 */
int rk_rga_userptr_map(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	const struct rk_rga_import *import = map->import;
	struct device *dev = hw->dev;
	struct sg_table *sgt;
	int ret;

	ret = rk_rga_userptr_view_create(hw, map);
	if (ret) {
		atomic_inc(&hw->rga->stats.shadow_setup_failure_count);
		return ret;
	}

	/*
	 * RGA2 is limited to 32-bit DMA on a system with memory above 4 GiB, so
	 * dma_map_sgtable() may bounce USERPTR pages through SWIOTLB.  SWIOTLB has
	 * a strict per-mapping limit even when its pool is otherwise empty.  Do
	 * not coalesce physically adjacent pages into an entry larger than the
	 * selected DMA backend can map; RGA2's internal MMU already consumes the
	 * resulting multi-entry view.
	 */
	sgt = &map->view->sgt;
	ret = sg_alloc_table_from_pages_segment(sgt, map->view->pages,
						import->page_count,
						import->page_offset,
						import->size,
						rk_rga_dma_max_segment_size(dev),
						GFP_KERNEL);
	if (ret)
		return ret;

	ret = dma_map_sgtable(dev, sgt, map->dir, 0);
	if (ret)
		return ret;

	ret = READ_ONCE(hw->rga->route_b_force_remap) ?
	      -EOPNOTSUPP : rk_rga_mapping_find_iova(hw, map, sgt);
	if (!ret) {
		map->sgt = sgt;
		dma_sync_sgtable_for_cpu(dev, sgt, map->dir);
		return 0;
	}

	/*
	 * Give up this mapping before we make another one: a bounce buffer that
	 * stays alive would be copied over the engine's output.  This is the
	 * one unmap that the pages come back with.
	 */
	dma_unmap_sgtable(dev, sgt, map->dir, 0);
	if (ret != -EOPNOTSUPP && ret != -EOVERFLOW)
		return ret;

	return rk_rga_userptr_reserve_iova(hw, map);
}
