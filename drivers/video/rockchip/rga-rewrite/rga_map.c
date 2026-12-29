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

	kfree(run->mem.maps);
	run->mem.maps = NULL;
	run->mem.count = 0;
}

/*
 * RGA may read destination pixels for blending and overlap handling, so every
 * destination mapping is bidirectional.  A source mapping must not be: its
 * bounce or shadow copy would be written back over memory that the CPU, or
 * another mapping of the same pages, has changed since.
 */
VISIBLE_IF_KUNIT enum dma_data_direction
rk_rga_job_import_dma_dir(const struct rk_rga_job *job,
			  const struct rk_rga_import *import)
{
	const struct rk_rga_img_imports *dst;

	if (!job->task_imports || job->current_task >= job->task_count)
		return DMA_TO_DEVICE;
	dst = &job->task_imports[job->current_task].dst;
	if (dst->yrgb == import || dst->uv == import || dst->v == import)
		return DMA_BIDIRECTIONAL;

	return DMA_TO_DEVICE;
}

/* RGA2 cannot map one of the current task's buffers: leave it to RGA3. */
VISIBLE_IF_KUNIT void rk_rga_job_exclude_rga2(struct rk_rga_job *job)
{
	job->task_imports[job->current_task].core_mask &= ~RK_RGA_CORE_RGA2_MASK;
}

static int rk_rga_job_map_import(struct rk_rga_job *job,
				 struct rk_rga_import *import,
				 struct rk_rga_hw *hw,
				 dma_addr_t *iova)
{
	struct rk_rga_run *run = rk_rga_job_run(job);
	struct rk_rga_stats *stats = &job->rga->stats;
	struct rk_rga_extent *dmabuf_extents = NULL;
	struct dma_buf_attachment *attach;
	struct rk_rga_mapping *mappings;
	struct device *dev = hw->dev;
	struct sg_table *sgt;
	size_t bytes;
	unsigned int dmabuf_extent_count = 0;
	enum dma_data_direction dma_dir;
	bool rga2_mmu = false;
	u32 count;
	int ret;

	if (WARN_ON_ONCE(!run))
		return -EUCLEAN;
	for (u32 i = 0; i < run->mem.count; i++) {
		struct rk_rga_mapping *mapping = &run->mem.maps[i];

		if (mapping->import == import && mapping->hw == hw) {
			*iova = mapping->iova;
			return 0;
		}
	}

	if (check_add_overflow(run->mem.count, 1U, &count))
		return -EOVERFLOW;
	bytes = array_size(count, sizeof(*mappings));
	if (bytes == SIZE_MAX)
		return -EOVERFLOW;

	mappings = krealloc(run->mem.maps, bytes, GFP_KERNEL);
	if (!mappings)
		return -ENOMEM;
	run->mem.maps = mappings;
	refcount_inc(&hw->refs);
	dma_dir = rk_rga_job_import_dma_dir(job, import);

	if (import->type == RK_RGA_IMPORT_USERPTR) {
		dma_addr_t mapped_iova;
		struct iommu_domain *domain;
		struct rk_rga_userptr_view *view;
		size_t iova_size;
		bool iommu_mapped;
		bool rga2_mmu;

		if (hw->engine->scattered)
			atomic_inc(&stats->userptr_rga2_map_attempt_count);
		ret = rk_rga_map_userptr_sgt(import, dev, dma_dir, &sgt,
					     &view,
					     &mapped_iova, &domain,
					     &iova_size, &iommu_mapped,
					     hw->engine->scattered,
					     &rga2_mmu);
		if (ret) {
			if (hw->engine->scattered) {
				if (ret == -EIO)
					rk_rga_job_exclude_rga2(job);
				atomic_inc(&stats->userptr_rga2_map_failure_count);
			}
			rk_rga_hw_put(hw);
			return ret;
		}
		if (hw->engine->scattered && rga2_mmu)
			atomic_inc(&stats->userptr_rga2_mmu_mapping_count);

		run->mem.maps[run->mem.count] = (struct rk_rga_mapping) {
			.import = import,
			.hw = hw,
			.dev = get_device(dev),
			.sgt = sgt,
			.userptr_view = view,
			.domain = domain,
			.iova = mapped_iova,
			.iova_size = iova_size,
			.page_offset = import->page_offset,
			.dma_dir = dma_dir,
			.userptr = true,
			.iommu_mapped = iommu_mapped,
			.rga2_mmu_required = rga2_mmu,
		};
		*iova = run->mem.maps[run->mem.count].iova;
		run->mem.count = count;

		return 0;
	}

	attach = dma_buf_attach(import->dmabuf, dev);
	if (IS_ERR(attach)) {
		rk_rga_hw_put(hw);
		return PTR_ERR(attach);
	}

	sgt = dma_buf_map_attachment_unlocked(attach, dma_dir);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		if (hw->engine->scattered && ret == -EIO) {
			rk_rga_job_exclude_rga2(job);
			atomic_inc(&stats->dmabuf_rga2_map_failure_count);
		}
		dma_buf_detach(import->dmabuf, attach);
		rk_rga_hw_put(hw);
		return ret;
	}

	/*
	 * A discontinuous selected-device mapping is a normal RGA2 input: its
	 * internal MMU consumes the mapped DMA pages below.  Delay the rejection
	 * diagnostic until that fallback has also failed so a successful job does
	 * not leave a misleading "reject dma-buf remap" line in dmesg.
	 */
	ret = rk_rga_check_dma_sgt(sgt, "dma-buf remap", import->size, iova,
				   !hw->engine->scattered);
	if (ret && hw->engine->scattered &&
	    (ret == -EOPNOTSUPP || ret == -EOVERFLOW) &&
	    !rk_rga_check_dma_sgt_coverage(sgt, import->size, iova)) {
		/*
		 * RGA2's internal MMU can consume a discontinuous selected-device
		 * DMA mapping. Keep the attachment mapped so its page table can use
		 * these exact DMA entries, including any DMA-API bounce storage.
		 */
		*iova = 0;
		rga2_mmu = true;
		ret = 0;
	}
	if (ret) {
		if (hw->engine->scattered)
			rk_rga_check_dma_sgt(sgt, "dma-buf remap",
					     import->size, iova, true);
		dma_buf_unmap_attachment_unlocked(attach, sgt,
						  dma_dir);
		dma_buf_detach(import->dmabuf, attach);
		rk_rga_hw_put(hw);
		return ret;
	}

	ret = rk_rga_dmabuf_build_extents(dev, sgt, import->size,
					  &dmabuf_extents,
					  &dmabuf_extent_count);
	if (ret) {
		dma_buf_unmap_attachment_unlocked(attach, sgt, dma_dir);
		dma_buf_detach(import->dmabuf, attach);
		rk_rga_hw_put(hw);
		return ret;
	}

	for (u32 i = 0; i < run->mem.count; i++) {
		struct rk_rga_mapping *mapping = &run->mem.maps[i];

		if (mapping->userptr || mapping->hw != hw ||
		    mapping->import->dmabuf == import->dmabuf)
			continue;
		if (rk_rga_extents_overlap(
			    mapping->dmabuf_extents,
			    mapping->dmabuf_extent_count,
			    dmabuf_extents, dmabuf_extent_count)) {
			ret = -EOPNOTSUPP;
			goto err_unmap_dmabuf;
		}
	}

	run->mem.maps[run->mem.count] = (struct rk_rga_mapping) {
		.import = import,
		.hw = hw,
		.dev = get_device(dev),
		.attach = attach,
		.sgt = sgt,
		.dmabuf_extents = dmabuf_extents,
		.iova = *iova,
		.dmabuf_extent_count = dmabuf_extent_count,
		.dma_dir = dma_dir,
		.rga2_mmu_required = rga2_mmu,
	};
	run->mem.count = count;

	return 0;

err_unmap_dmabuf:
	kvfree(dmabuf_extents);
	dma_buf_unmap_attachment_unlocked(attach, sgt, dma_dir);
	dma_buf_detach(import->dmabuf, attach);
	rk_rga_hw_put(hw);
	return ret;
}

struct rk_rga_mapping *rk_rga_job_find_mapping(struct rk_rga_job *job,
					       struct rk_rga_import *import,
					       struct rk_rga_hw *hw)
{
	struct rk_rga_run *run = rk_rga_job_run(job);

	if (!run)
		return NULL;
	for (u32 i = 0; i < run->mem.count; i++) {
		struct rk_rga_mapping *mapping = &run->mem.maps[i];

		if (mapping->import == import && mapping->hw == hw)
			return mapping;
	}

	return NULL;
}

static int rk_rga_check_mapped_base(struct rk_rga_job *job,
				    const struct rk_rga_hw *hw, dma_addr_t iova)
{
	if (IS_ALIGNED(iova, hw->engine->base_align))
		return 0;
	atomic_inc(&job->rga->stats.misaligned_base_reject_count);
	return -EINVAL;
}

VISIBLE_IF_KUNIT int rk_rga_job_rebase_img_to_hw(struct rk_rga_job *job,
						 struct rga_img_info_t *img,
						 const struct rk_rga_img_imports *img_imports,
						 struct rk_rga_hw *hw,
						 enum rk_rga2_mmu_channel channel)
{
	const struct rk_rga_engine *engine = hw->engine;
	struct rk_rga_img_layout layout;
	dma_addr_t iova;
	int ret;

	if (!img_imports || !img_imports->yrgb)
		return -EINVAL;
	ret = rk_rga_img_layout(img, &layout);
	if (ret)
		return ret;

	ret = rk_rga_job_map_import(job, img_imports->yrgb, hw, &iova);
	if (ret)
		return ret;
	ret = rk_rga_check_mapped_base(job, hw, iova);
	if (ret)
		return ret;
	img->yrgb_addr = iova;
	if (rk_rga_img_single_buffer_compressed(img)) {
		if (img_imports->uv != img_imports->yrgb || img_imports->v)
			return -EINVAL;
		img->uv_addr = img->yrgb_addr;
		img->v_addr = 0;
		goto map_image;
	}
	if (!layout.uv_size) {
		if (img_imports->uv || img_imports->v)
			return -EINVAL;
		img->uv_addr = 0;
		img->v_addr = 0;
		goto map_image;
	}
	if (!img_imports->uv)
		return -EINVAL;

	if (img_imports->uv == img_imports->yrgb) {
		ret = rk_rga_addr_add_size(img->yrgb_addr, layout.yrgb_size,
					   &img->uv_addr);
		if (ret)
			return ret;
	} else {
		ret = rk_rga_job_map_import(job, img_imports->uv, hw, &iova);
		if (ret)
			return ret;
		ret = rk_rga_check_mapped_base(job, hw, iova);
		if (ret)
			return ret;
		img->uv_addr = iova;
	}

	if (layout.v_size) {
		if (!img_imports->v)
			return -EINVAL;
		if (img_imports->v == img_imports->yrgb) {
			if (img_imports->uv != img_imports->yrgb)
				return -EINVAL;
			ret = rk_rga_addr_add_size(img->uv_addr,
						   layout.uv_size,
						   &img->v_addr);
			if (ret)
				return ret;
		} else {
			if (img_imports->v == img_imports->uv)
				return -EINVAL;
			ret = rk_rga_job_map_import(job, img_imports->v, hw,
						    &iova);
			if (ret)
				return ret;
			ret = rk_rga_check_mapped_base(job, hw, iova);
			if (ret)
				return ret;
			img->v_addr = iova;
		}
	} else {
		if (img_imports->v)
			return -EINVAL;
		img->v_addr = 0;
	}

map_image:
	if (engine->map_image) {
		ret = engine->map_image(job, img, img_imports, &layout, hw,
					channel);
		if (ret)
			return ret;
	}
	if (!engine->check_bases)
		return 0;

	/* The plane addresses are final here, RGA2 MMU offsets included. */
	ret = engine->check_bases(img, channel == RK_RGA2_MMU_DST);
	if (ret)
		atomic_inc(&job->rga->stats.misaligned_base_reject_count);

	return ret;
}

/* Map what the task of @run names, and put the addresses into its plan. */
int rk_rga_run_map(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	struct rk_rga_job *job = run->job;
	struct rga_req *req = &run->plan.req;
	struct rga_img_info_t *images[] = { &req->src, &req->dst, &req->pat };
	const struct rk_rga_task_imports *task_imports;
	int ret;

	if (!job->task_imports || job->current_task >= job->task_count)
		return -EINVAL;
	task_imports = &job->task_imports[job->current_task];

	/* What userspace wrote there is not an address the engine may get. */
	for (u32 i = 0; i < ARRAY_SIZE(images); i++) {
		images[i]->yrgb_addr = 0;
		images[i]->uv_addr = 0;
		images[i]->v_addr = 0;
	}

	if (req->render_mode == RK_RGA_RENDER_BITBLT ||
	    req->render_mode == RK_RGA_RENDER_COLOR_PALETTE) {
		ret = rk_rga_job_rebase_img_to_hw(job, &req->src,
						  &task_imports->src, hw,
						  RK_RGA2_MMU_SRC0);
		if (ret)
			return ret;
		ret = rk_rga_job_rebase_img_to_hw(job, &req->dst,
						  &task_imports->dst, hw,
						  RK_RGA2_MMU_DST);
		if (ret)
			return ret;
		if (task_imports->pat.yrgb)
			return rk_rga_job_rebase_img_to_hw(
				job, &req->pat, &task_imports->pat, hw,
				RK_RGA2_MMU_SRC1);
		return 0;
	}

	if (req->render_mode == RK_RGA_RENDER_COLOR_FILL)
		return rk_rga_job_rebase_img_to_hw(job, &req->dst,
						   &task_imports->dst, hw,
						   RK_RGA2_MMU_DST);
	if (req->render_mode == RK_RGA_RENDER_UPDATE_PALETTE)
		return rk_rga_job_rebase_img_to_hw(job, &req->pat,
						   &task_imports->pat, hw,
						   RK_RGA2_MMU_ELS);

	return -EOPNOTSUPP;
}
