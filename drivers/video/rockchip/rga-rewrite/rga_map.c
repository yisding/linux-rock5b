// SPDX-License-Identifier: GPL-2.0-only
/*
 * The buffers that a run has mapped, and their way to the engine and back.
 *
 * Mapping needs hw->run_lock and a powered core: the IOMMU is in the core's
 * power domain and forgets to flush its TLB when that is off.  A mapping holds
 * the core and the device; the import it maps is held by the job.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

static void rk_rga_run_sync(struct rk_rga_hw *hw, struct rk_rga_run *run,
			    bool for_device)
{
	for (u32 i = 0; i < run->mem.count; i++) {
		struct rk_rga_mapping *mapping = &run->mem.maps[i];

		if (mapping->userptr && mapping->dev == hw->dev && mapping->sgt)
			rk_rga_sync_userptr_sgt(hw->dev, mapping->sgt,
						mapping->userptr_view,
						mapping->iommu_mapped,
						for_device);
	}
}

/*
 * Give userspace pages to the engine.  DMA-BUF mappings need nothing here:
 * their exporter did it when they were mapped.
 */
void rk_rga_run_to_device(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	rk_rga_run_sync(hw, run, true);
	run->mem.on_device = true;
}

/*
 * Undo rk_rga_run_map() and rk_rga_run_to_device().  The engine must have
 * stopped, and the core must still have power, which its IOMMU shares.  This
 * is where copies go back to the user's pages (bounce buffers, shadow pages),
 * so it comes before the job is reported as complete.
 */
void rk_rga_run_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	unsigned long flags;
	bool powered;

	lockdep_assert_held(&hw->run_lock);
	WARN_ON_ONCE(run->hw != hw);
	spin_lock_irqsave(&hw->job_lock, flags);
	powered = hw->regs_live_count;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	WARN_ON_ONCE(!powered);

	if (run->mem.on_device) {
		rk_rga_run_sync(hw, run, false);
		run->mem.on_device = false;
	}

	/* RGA2 page-table entries refer to the job mappings released below. */
	if (hw->engine->unmap)
		hw->engine->unmap(hw, run);

	for (u32 i = 0; i < run->mem.count; i++) {
		struct rk_rga_mapping *mapping = &run->mem.maps[i];

		if (mapping->sgt && mapping->userptr) {
			rk_rga_unmap_userptr_sgt(mapping->import->rga,
						 mapping->dev, mapping->sgt,
						 mapping->userptr_view,
						 mapping->domain,
						 mapping->iova,
						 mapping->iova_size,
						 mapping->page_offset,
						 mapping->iommu_mapped);
		} else if (mapping->sgt) {
			dma_buf_unmap_attachment_unlocked(mapping->attach,
							  mapping->sgt,
							  mapping->dma_dir);
		}
		kvfree(mapping->dmabuf_extents);
		if (mapping->attach)
			dma_buf_detach(mapping->import->dmabuf, mapping->attach);
		if (mapping->dev)
			put_device(mapping->dev);
		rk_rga_hw_put(mapping->hw);
	}

	run->mem.count = 0;
}

/*
 * RGA may read destination pixels for blending and overlap handling, so every
 * destination mapping is bidirectional.  A source mapping must not be: its
 * bounce or shadow copy would be written back over memory that the CPU, or
 * another mapping of the same pages, has changed since.
 */
VISIBLE_IF_KUNIT enum dma_data_direction
rk_rga_task_dma_dir(const struct rk_rga_task *task,
		    const struct rk_rga_import *import)
{
	for (u32 p = 0; p < RK_RGA_PLANES; p++)
		if (task->planes[RK_RGA_IMAGE_DST][p] == import)
			return DMA_BIDIRECTIONAL;

	return DMA_TO_DEVICE;
}

/* RGA2 cannot map one of the task's buffers: leave it to RGA3. */
VISIBLE_IF_KUNIT void rk_rga_run_exclude_rga2(struct rk_rga_run *run)
{
	rk_rga_run_task(run)->core_mask &= ~RK_RGA_CORE_RGA2_MASK;
}

/* Map @import, unless another plane of the task already did. */
static struct rk_rga_mapping *
rk_rga_run_map_import(struct rk_rga_hw *hw, struct rk_rga_run *run,
		      struct rk_rga_import *import)
{
	struct rk_rga_stats *stats = &hw->rga->stats;
	struct rk_rga_extent *dmabuf_extents = NULL;
	struct dma_buf_attachment *attach;
	struct rk_rga_mapping *mapping;
	struct device *dev = hw->dev;
	struct sg_table *sgt;
	unsigned int dmabuf_extent_count = 0;
	enum dma_data_direction dma_dir;
	bool rga2_mmu = false;
	dma_addr_t iova;
	int ret;

	for (u32 i = 0; i < run->mem.count; i++)
		if (run->mem.maps[i].import == import)
			return &run->mem.maps[i];

	/* There is room for every plane of a task. */
	if (WARN_ON_ONCE(run->mem.count == ARRAY_SIZE(run->mem.maps)))
		return ERR_PTR(-EOVERFLOW);
	mapping = &run->mem.maps[run->mem.count];
	refcount_inc(&hw->refs);
	dma_dir = rk_rga_task_dma_dir(rk_rga_run_task(run), import);

	if (import->type == RK_RGA_IMPORT_USERPTR) {
		struct iommu_domain *domain;
		struct rk_rga_userptr_view *view;
		size_t iova_size;
		bool iommu_mapped;

		if (hw->engine->scattered)
			atomic_inc(&stats->userptr_rga2_map_attempt_count);
		ret = rk_rga_map_userptr_sgt(import, dev, dma_dir, &sgt,
					     &view,
					     &iova, &domain,
					     &iova_size, &iommu_mapped,
					     hw->engine->scattered,
					     &rga2_mmu);
		if (ret) {
			if (hw->engine->scattered) {
				if (ret == -EIO)
					rk_rga_run_exclude_rga2(run);
				atomic_inc(&stats->userptr_rga2_map_failure_count);
			}
			rk_rga_hw_put(hw);
			return ERR_PTR(ret);
		}
		if (hw->engine->scattered && rga2_mmu)
			atomic_inc(&stats->userptr_rga2_mmu_mapping_count);

		*mapping = (struct rk_rga_mapping) {
			.import = import,
			.hw = hw,
			.dev = get_device(dev),
			.sgt = sgt,
			.userptr_view = view,
			.domain = domain,
			.iova = iova,
			.iova_size = iova_size,
			.page_offset = import->page_offset,
			.dma_dir = dma_dir,
			.userptr = true,
			.iommu_mapped = iommu_mapped,
			.rga2_mmu_required = rga2_mmu,
		};
		run->mem.count++;

		return mapping;
	}

	attach = dma_buf_attach(import->dmabuf, dev);
	if (IS_ERR(attach)) {
		rk_rga_hw_put(hw);
		return ERR_CAST(attach);
	}

	sgt = dma_buf_map_attachment_unlocked(attach, dma_dir);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		if (hw->engine->scattered && ret == -EIO) {
			rk_rga_run_exclude_rga2(run);
			atomic_inc(&stats->dmabuf_rga2_map_failure_count);
		}
		dma_buf_detach(import->dmabuf, attach);
		rk_rga_hw_put(hw);
		return ERR_PTR(ret);
	}

	/*
	 * A discontinuous selected-device mapping is a normal RGA2 input: its
	 * internal MMU consumes the mapped DMA pages below.  Delay the rejection
	 * diagnostic until that fallback has also failed so a successful job does
	 * not leave a misleading "reject dma-buf remap" line in dmesg.
	 */
	ret = rk_rga_check_dma_sgt(sgt, "dma-buf remap", import->size, &iova,
				   !hw->engine->scattered);
	if (ret && hw->engine->scattered &&
	    (ret == -EOPNOTSUPP || ret == -EOVERFLOW) &&
	    !rk_rga_check_dma_sgt_coverage(sgt, import->size, &iova)) {
		/*
		 * RGA2's internal MMU can consume a discontinuous selected-device
		 * DMA mapping. Keep the attachment mapped so its page table can use
		 * these exact DMA entries, including any DMA-API bounce storage.
		 */
		iova = 0;
		rga2_mmu = true;
		ret = 0;
	}
	if (ret) {
		if (hw->engine->scattered)
			rk_rga_check_dma_sgt(sgt, "dma-buf remap",
					     import->size, &iova, true);
		dma_buf_unmap_attachment_unlocked(attach, sgt,
						  dma_dir);
		dma_buf_detach(import->dmabuf, attach);
		rk_rga_hw_put(hw);
		return ERR_PTR(ret);
	}

	ret = rk_rga_dmabuf_build_extents(dev, sgt, import->size,
					  &dmabuf_extents,
					  &dmabuf_extent_count);
	if (ret) {
		dma_buf_unmap_attachment_unlocked(attach, sgt, dma_dir);
		dma_buf_detach(import->dmabuf, attach);
		rk_rga_hw_put(hw);
		return ERR_PTR(ret);
	}

	for (u32 i = 0; i < run->mem.count; i++) {
		const struct rk_rga_mapping *other = &run->mem.maps[i];

		if (other->userptr || other->import->dmabuf == import->dmabuf)
			continue;
		if (rk_rga_extents_overlap(other->dmabuf_extents,
					   other->dmabuf_extent_count,
					   dmabuf_extents,
					   dmabuf_extent_count)) {
			ret = -EOPNOTSUPP;
			goto err_unmap_dmabuf;
		}
	}

	*mapping = (struct rk_rga_mapping) {
		.import = import,
		.hw = hw,
		.dev = get_device(dev),
		.attach = attach,
		.sgt = sgt,
		.dmabuf_extents = dmabuf_extents,
		.iova = iova,
		.dmabuf_extent_count = dmabuf_extent_count,
		.dma_dir = dma_dir,
		.rga2_mmu_required = rga2_mmu,
	};
	run->mem.count++;

	return mapping;

err_unmap_dmabuf:
	kvfree(dmabuf_extents);
	dma_buf_unmap_attachment_unlocked(attach, sgt, dma_dir);
	dma_buf_detach(import->dmabuf, attach);
	rk_rga_hw_put(hw);
	return ERR_PTR(ret);
}

/* Map image @which of the task and put its addresses into the plan. */
static int rk_rga_run_map_image(struct rk_rga_hw *hw, struct rk_rga_run *run,
				enum rk_rga_image which)
{
	struct rk_rga_import *const *planes = rk_rga_run_task(run)->planes[which];
	struct rga_img_info_t *img = rk_rga_req_image(&run->plan.req, which);
	atomic_t *misaligned = &hw->rga->stats.misaligned_base_reject_count;
	const struct rk_rga_mapping *maps[RK_RGA_PLANES] = {};
	const struct rk_rga_engine *engine = hw->engine;
	struct rk_rga_img_layout layout;
	u64 base[RK_RGA_PLANES] = {};
	int ret;

	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	for (u32 p = 0; p < RK_RGA_PLANES && planes[p]; p++) {
		maps[p] = rk_rga_run_map_import(hw, run, planes[p]);
		if (IS_ERR(maps[p]))
			return PTR_ERR(maps[p]);
		base[p] = maps[p]->iova;
		if (!IS_ALIGNED(base[p], engine->base_align)) {
			atomic_inc(misaligned);
			return -EINVAL;
		}
	}
	ret = rk_rga_img_place(img, &layout, planes, base);
	if (!ret && engine->map_image)
		ret = engine->map_image(hw, run, which, &layout, maps);
	if (ret || !engine->check_bases)
		return ret;

	/* The plane addresses are final here, RGA2 MMU offsets included. */
	ret = engine->check_bases(img, which == RK_RGA_IMAGE_DST);
	if (ret)
		atomic_inc(misaligned);

	return ret;
}

/* Map the images of the task and put their addresses into the plan. */
int rk_rga_run_map(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	const struct rk_rga_task *task = rk_rga_run_task(run);
	int ret;

	lockdep_assert_held(&hw->run_lock);

	/* The engine must not get an import's identity for an address. */
	for (u32 i = 0; i < RK_RGA_IMAGES; i++) {
		struct rga_img_info_t *img = rk_rga_req_image(&run->plan.req, i);

		img->yrgb_addr = 0;
		img->uv_addr = 0;
		img->v_addr = 0;
	}

	for (u32 i = 0; i < RK_RGA_IMAGES; i++) {
		if (!task->planes[i][0])
			continue;
		ret = rk_rga_run_map_image(hw, run, i);
		if (ret)
			return ret;
	}

	return 0;
}
