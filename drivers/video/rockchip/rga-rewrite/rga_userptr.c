// SPDX-License-Identifier: GPL-2.0-only
#include "rga_drv.h"
#include <kunit/visibility.h>

int
rk_rga_userptr_shadow_layout(unsigned int page_offset, size_t size,
			     unsigned int page_count, size_t cache_align,
			     size_t min_dma_align,
			     struct rk_rga_userptr_shadow_layout *layout)
{
	size_t active_end;
	size_t capacity;
	size_t short_tail_limit;
	size_t tail_length;
	u32 tail_index;

	memset(layout, 0, sizeof(*layout));
	if (!size || !page_count || page_offset >= PAGE_SIZE || !cache_align ||
	    !is_power_of_2(cache_align))
		return -EINVAL;
	if (check_mul_overflow((size_t)page_count, (size_t)PAGE_SIZE,
			       &capacity) ||
	    check_add_overflow((size_t)page_offset, size, &active_end) ||
	    active_end > capacity)
		return -EOVERFLOW;
	if (check_mul_overflow(min_dma_align, (size_t)2,
			       &short_tail_limit))
		return -EOVERFLOW;

	tail_index = (active_end - 1) >> PAGE_SHIFT;
	tail_length = offset_in_page(active_end);
	if (!tail_length)
		tail_length = PAGE_SIZE;

	layout->head = !IS_ALIGNED(page_offset, cache_align);
	layout->tail = !IS_ALIGNED(active_end, cache_align) ||
		       tail_length < short_tail_limit;
	layout->head_index = 0;
	layout->tail_index = tail_index;
	layout->head_offset = page_offset;
	layout->head_length = min_t(size_t, PAGE_SIZE - page_offset, size);
	layout->tail_offset = 0;
	layout->tail_length = tail_length;
	layout->collapsed = tail_index == 0 &&
			    (layout->head || layout->tail);
	if (layout->collapsed)
		layout->head_length = size;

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

VISIBLE_IF_KUNIT int rk_rga_add_userptr_shadow(struct rk_rga_userptr_view *view,
					       u32 page_index, size_t offset,
					       size_t length, gfp_t gfp)
{
	struct rk_rga_userptr_shadow_page *shadow;

	if (view->shadow_count >= ARRAY_SIZE(view->shadows) ||
	    page_index >= view->page_count || !length)
		return -EINVAL;

	shadow = &view->shadows[view->shadow_count];
	/*
	 * Only [offset, offset + length) is ever filled from the user page, but
	 * the mapping exposes the whole shadow page to the engine.  Zero it so
	 * the slack is never stale kernel memory, whatever init_on_alloc says.
	 */
	shadow->shadow = alloc_page(gfp | __GFP_ZERO);
	if (!shadow->shadow)
		return -ENOMEM;

	if (view->dma_dir != DMA_TO_DEVICE) {
		shadow->before = alloc_page(GFP_KERNEL);
		if (!shadow->before) {
			__free_page(shadow->shadow);
			return -ENOMEM;
		}
	}

	shadow->original = view->pages[page_index];
	shadow->page_index = page_index;
	shadow->offset = offset;
	shadow->length = length;
	view->pages[page_index] = shadow->shadow;
	view->shadow_count++;

	return 0;
}

static void rk_rga_userptr_view_release(struct rk_rga_userptr_view *view)
{
	if (!view)
		return;

	for (u32 i = 0; i < view->shadow_count; i++) {
		__free_page(view->shadows[i].shadow);
		if (view->shadows[i].before)
			__free_page(view->shadows[i].before);
	}
	if (view->shadow_head)
		atomic_dec(&view->rga->stats.shadow_head_active_count);
	if (view->shadow_tail)
		atomic_dec(&view->rga->stats.shadow_tail_active_count);
	kvfree(view->pages);
	kfree(view);
}

static int rk_rga_userptr_view_create(struct rk_rga_import *import,
				      struct device *dev,
				      enum dma_data_direction dma_dir,
				      struct rk_rga_userptr_view **view_out)
{
	struct rk_rga_userptr_shadow_layout layout;
	struct rk_rga_userptr_view *view;
	gfp_t gfp = rk_rga_userptr_shadow_gfp(dev);
	size_t pages_size;
	int ret;

	*view_out = NULL;
	ret = rk_rga_userptr_shadow_layout(import->page_offset, import->size,
					   import->page_count,
					   dma_get_cache_alignment(),
					   ARCH_DMA_MINALIGN, &layout);
	if (ret)
		goto err_count;

	view = kzalloc(sizeof(*view), GFP_KERNEL);
	if (!view) {
		ret = -ENOMEM;
		goto err_count;
	}
	view->rga = import->rga;
	view->dma_dir = dma_dir;
	view->page_count = import->page_count;
	pages_size = array_size(view->page_count, sizeof(*view->pages));
	if (pages_size == SIZE_MAX) {
		ret = -EOVERFLOW;
		goto err_release;
	}
	view->pages = kvmemdup(import->pages, pages_size, GFP_KERNEL);
	if (!view->pages) {
		ret = -ENOMEM;
		goto err_release;
	}

	if (layout.collapsed) {
		ret = rk_rga_add_userptr_shadow(view, layout.head_index,
						layout.head_offset,
						layout.head_length, gfp);
		if (ret)
			goto err_release;
	} else {
		if (layout.head) {
			ret = rk_rga_add_userptr_shadow(view,
							layout.head_index,
							layout.head_offset,
							layout.head_length, gfp);
			if (ret)
				goto err_release;
		}
		if (layout.tail) {
			ret = rk_rga_add_userptr_shadow(view,
							layout.tail_index,
							layout.tail_offset,
							layout.tail_length, gfp);
			if (ret)
				goto err_release;
		}
	}

	view->shadow_head = layout.head;
	view->shadow_tail = layout.tail;
	if (view->shadow_head)
		atomic_inc(&view->rga->stats.shadow_head_active_count);
	if (view->shadow_tail)
		atomic_inc(&view->rga->stats.shadow_tail_active_count);
	*view_out = view;

	return 0;

err_release:
	rk_rga_userptr_view_release(view);
err_count:
	atomic_inc(&import->rga->stats.shadow_setup_failure_count);
	return ret;
}

VISIBLE_IF_KUNIT void rk_rga_userptr_shadow_fill(struct rk_rga_userptr_view *view)
{
	for (u32 i = 0; i < view->shadow_count; i++) {
		struct rk_rga_userptr_shadow_page *shadow = &view->shadows[i];

		memcpy_page(shadow->shadow, shadow->offset, shadow->original,
			    shadow->offset, shadow->length);
		if (shadow->before)
			memcpy_page(shadow->before, shadow->offset,
				    shadow->shadow, shadow->offset,
				    shadow->length);
		atomic64_add(shadow->length,
			     &view->rga->stats.shadow_copy_to_bytes);
	}
}

/*
 * Give the user page only the bytes the engine changed.  A shadow covers all
 * of the buffer that falls in its page, while the task may own a few rows of
 * it: another job, or the CPU, can have written the rest since the shadow was
 * filled.  Bytes the engine rewrote with the value they had need no copy.
 */
VISIBLE_IF_KUNIT void rk_rga_userptr_shadow_drain(struct rk_rga_userptr_view *view)
{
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
			     &view->rga->stats.shadow_copy_from_bytes);
	}
}

VISIBLE_IF_KUNIT void
rk_rga_sync_userptr_sgt(struct device *dev, struct sg_table *sgt,
			struct rk_rga_userptr_view *view, bool iommu_mapped,
			bool for_device);

VISIBLE_IF_KUNIT unsigned long
rk_rga_userptr_unmap_attrs(const struct rk_rga_userptr_view *view)
{
	return view && view->cpu_owned ? DMA_ATTR_SKIP_CPU_SYNC : 0;
}

void rk_rga_unmap_userptr_sgt(struct rk_rga_service *rga,
			      struct device *dev, struct sg_table *sgt,
			      struct rk_rga_userptr_view *view,
			      struct iommu_domain *domain,
			      dma_addr_t iova, size_t iova_size,
			      unsigned int page_offset,
			      bool iommu_mapped)
{
	unsigned long attrs;

	if (!sgt)
		return;
	if (view && !view->cpu_owned)
		rk_rga_sync_userptr_sgt(dev, sgt, view, iommu_mapped, false);
	attrs = rk_rga_userptr_unmap_attrs(view);

	/*
	 * The two mappings are mutually exclusive: route B dropped the
	 * DMA-API mapping before programming its own IOVA, so unmapping it
	 * again here would be a second unmap of an already-released mapping.
	 */
	if (iommu_mapped)
		rk_rga_unmap_userptr_iommu(rga, domain, iova, iova_size,
					   page_offset);
	else
		dma_unmap_sgtable(dev, sgt,
				  view ? view->dma_dir : DMA_BIDIRECTIONAL,
				  attrs);

	sg_free_table(sgt);
	kfree(sgt);
	rk_rga_userptr_view_release(view);
}

static void
rk_rga_sync_raw_userptr_sgt(struct device *dev, struct sg_table *sgt,
			    enum dma_data_direction dma_dir, bool for_device)
{
	struct scatterlist *sg;
	unsigned int i;

	if (dev_is_dma_coherent(dev))
		return;

	/*
	 * Route B intentionally discarded the DMA-API mapping before installing
	 * a driver-owned IOVA.  Its SG DMA fields are therefore invalid and must
	 * not be passed back to dma_sync_sgtable_*().  Match the cache-maintenance
	 * half of iommu-dma directly over the physical pages instead.
	 */
	for_each_sg(sgt->sgl, sg, sgt->orig_nents, i) {
		if (for_device)
			arch_sync_dma_for_device(sg_phys(sg), sg->length,
						 dma_dir);
		else
			arch_sync_dma_for_cpu(sg_phys(sg), sg->length,
					      dma_dir);
	}
}

VISIBLE_IF_KUNIT bool
rk_rga_userptr_sync_needed(const struct rk_rga_userptr_view *view,
			   bool for_device)
{
	return view && view->cpu_owned == for_device;
}

VISIBLE_IF_KUNIT void
rk_rga_sync_userptr_sgt(struct device *dev, struct sg_table *sgt,
			struct rk_rga_userptr_view *view, bool iommu_mapped,
			bool for_device)
{
	if (!rk_rga_userptr_sync_needed(view, for_device))
		return;

	if (for_device) {
		rk_rga_userptr_shadow_fill(view);
		if (iommu_mapped)
			rk_rga_sync_raw_userptr_sgt(dev, sgt, view->dma_dir,
						    true);
		else
			dma_sync_sgtable_for_device(dev, sgt, view->dma_dir);
		view->cpu_owned = false;
	} else {
		if (iommu_mapped)
			rk_rga_sync_raw_userptr_sgt(dev, sgt, view->dma_dir,
						    false);
		else
			dma_sync_sgtable_for_cpu(dev, sgt, view->dma_dir);
		/* A source's shadows only hold what the CPU put there. */
		if (view->dma_dir != DMA_TO_DEVICE)
			rk_rga_userptr_shadow_drain(view);
		view->cpu_owned = true;
	}
}

void
rk_rga_task_exec_sync_userptr_for_device(struct rk_rga_task_exec *exec,
					 struct device *dev)
{
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->userptr && mapping->dev == dev && mapping->sgt)
			rk_rga_sync_userptr_sgt(dev, mapping->sgt,
						mapping->userptr_view,
						mapping->iommu_mapped, true);
	}
}

void rk_rga_task_exec_sync_userptr_for_cpu(
	struct rk_rga_task_exec *exec, struct device *dev)
{
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->userptr && mapping->dev == dev && mapping->sgt)
			rk_rga_sync_userptr_sgt(mapping->dev, mapping->sgt,
						mapping->userptr_view,
						mapping->iommu_mapped, false);
	}
}

int rk_rga_map_userptr_sgt(struct rk_rga_import *import,
			   struct device *dev,
			   enum dma_data_direction dma_dir,
			   struct sg_table **sgt_out,
			   struct rk_rga_userptr_view **view_out,
			   dma_addr_t *iova_out,
			   struct iommu_domain **domain_out,
			   size_t *iova_size_out,
			   bool *iommu_mapped_out,
			   bool allow_rga2_mmu,
			   bool *rga2_mmu_out)
{
	struct rk_rga_userptr_view *view;
	struct sg_table *sgt;
	bool force_iommu;
	int ret;

	*sgt_out = NULL;
	*view_out = NULL;
	*domain_out = NULL;
	*iova_size_out = 0;
	*iommu_mapped_out = false;
	*rga2_mmu_out = false;

	ret = rk_rga_userptr_view_create(import, dev, dma_dir, &view);
	if (ret)
		return ret;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt) {
		ret = -ENOMEM;
		goto err_release_view;
	}

	/*
	 * RGA2 is limited to 32-bit DMA on a system with memory above 4 GiB, so
	 * dma_map_sgtable() may bounce USERPTR pages through SWIOTLB.  SWIOTLB has
	 * a strict per-mapping limit even when its pool is otherwise empty.  Do
	 * not coalesce physically adjacent pages into an entry larger than the
	 * selected DMA backend can map; RGA2's internal MMU already consumes the
	 * resulting multi-entry view.
	 */
	ret = sg_alloc_table_from_pages_segment(sgt, view->pages,
						import->page_count,
						import->page_offset,
						import->size,
						rk_rga_dma_max_segment_size(dev),
						GFP_KERNEL);
	if (ret)
		goto err_free_sgt;

	ret = dma_map_sgtable(dev, sgt, dma_dir, 0);
	if (ret)
		goto err_free_table;

	force_iommu = READ_ONCE(import->rga->route_b_force_remap);
	ret = rk_rga_check_dma_sgt(sgt, "userptr", import->size, iova_out,
				   false);
	if (!ret && !force_iommu) {
		dma_sync_sgtable_for_cpu(dev, sgt, dma_dir);
		view->cpu_owned = true;
		*sgt_out = sgt;
		*view_out = view;
		return 0;
	}
	if (!force_iommu && allow_rga2_mmu &&
	    (ret == -EOPNOTSUPP || ret == -EOVERFLOW) &&
	    !rk_rga_check_dma_sgt_coverage(sgt, import->size, iova_out)) {
		/*
		 * Keep the RGA2 DMA mapping alive. Its mapped DMA entries may
		 * include SWIOTLB storage, and the internal RGA MMU page table
		 * must point at exactly those device-visible addresses.
		 */
		dma_sync_sgtable_for_cpu(dev, sgt, dma_dir);
		view->cpu_owned = true;
		*iova_out = 0;
		*sgt_out = sgt;
		*view_out = view;
		*rga2_mmu_out = true;
		return 0;
	}

	/*
	 * Route B maps the pinned pages under a driver-owned IOVA, so the
	 * DMA-API mapping is abandoned here.  Release it and clear its
	 * bookkeeping before remapping: leaving a SWIOTLB-bounced mapping
	 * alive would point the later dma_sync_sgtable_*() calls at the bounce
	 * buffer instead of the pages the device reads and writes, and the
	 * copy-back in dma_unmap_sgtable() would overwrite the device's output
	 * with a pre-job snapshot.
	 */
	dma_unmap_sgtable(dev, sgt, dma_dir, 0);
	rk_rga_reset_sgt_dma_state(sgt);

	if (ret && ret != -EOPNOTSUPP && ret != -EOVERFLOW)
		goto err_free_table;

	atomic_inc(&import->rga->stats.route_b_attempt_count);
	ret = rk_rga_map_userptr_sgt_iommu(import, dev, dma_dir, sgt, iova_out,
					   domain_out, iova_size_out);
	if (ret)
		goto err_free_table;

	atomic_inc(&import->rga->stats.route_b_ok_count);
	atomic_inc(&import->rga->stats.route_b_active_count);

	*sgt_out = sgt;
	*view_out = view;
	*iommu_mapped_out = true;
	view->cpu_owned = true;

	return 0;

err_free_table:
	sg_free_table(sgt);
err_free_sgt:
	kfree(sgt);
err_release_view:
	rk_rga_userptr_view_release(view);
	return ret;
}
