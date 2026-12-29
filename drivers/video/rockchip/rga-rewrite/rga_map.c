// SPDX-License-Identifier: GPL-2.0-only
#include "rga_drv.h"
#include <kunit/visibility.h>

static void
__rk_rga_task_exec_release_mappings(struct rk_rga_task_exec *exec)
{
	/* RGA2 page-table entries refer to the job mappings released below. */
	rk_rga_task_exec_release_rga2_mmu(exec);

	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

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

	kfree(exec->mappings);
	exec->mappings = NULL;
	exec->mapping_count = 0;
}

/*
 * Retire every selected-core mapping while the core -- and therefore its
 * shared IOMMU power domain -- is still powered. Callers must have stopped the
 * engine first. DMA-BUF unmap may perform bounce-buffer copyback, and USERPTR
 * copyback must likewise finish before completion is published.
 */
void rk_rga_task_exec_release_mappings_powered(
	struct rk_rga_task_exec *exec, struct rk_rga_hw *hw)
{
	unsigned long flags;
	bool powered;

	lockdep_assert_held(&hw->run_lock);
	WARN_ON_ONCE(exec->hw != hw);
	spin_lock_irqsave(&hw->job_lock, flags);
	powered = hw->regs_live_count;
	spin_unlock_irqrestore(&hw->job_lock, flags);
	WARN_ON_ONCE(!powered);

	if (exec->userptr_device_owned) {
		rk_rga_task_exec_sync_userptr_for_cpu(exec, hw->dev);
		exec->userptr_device_owned = false;
	}

	__rk_rga_task_exec_release_mappings(exec);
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
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);
	struct rk_rga_extent *dmabuf_extents = NULL;
	struct dma_buf_attachment *attach;
	struct rk_rga_job_mapping *mappings;
	struct device *dev = hw->dev;
	struct sg_table *sgt;
	size_t bytes;
	unsigned int dmabuf_extent_count = 0;
	enum dma_data_direction dma_dir;
	bool rga2_mmu = false;
	u32 count;
	int ret;

	if (WARN_ON_ONCE(!exec))
		return -EUCLEAN;
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->import == import && mapping->hw == hw) {
			*iova = mapping->iova;
			return 0;
		}
	}

	if (check_add_overflow(exec->mapping_count, 1U, &count))
		return -EOVERFLOW;
	bytes = array_size(count, sizeof(*mappings));
	if (bytes == SIZE_MAX)
		return -EOVERFLOW;

	mappings = krealloc(exec->mappings, bytes, GFP_KERNEL);
	if (!mappings)
		return -ENOMEM;
	exec->mappings = mappings;
	refcount_inc(&hw->refs);
	dma_dir = rk_rga_job_import_dma_dir(job, import);

	if (import->type == RK_RGA_IMPORT_USERPTR) {
		dma_addr_t mapped_iova;
		struct iommu_domain *domain;
		struct rk_rga_userptr_view *view;
		size_t iova_size;
		bool iommu_mapped;
		bool rga2_mmu;

		if (hw->type == RK_RGA_HW_RGA2)
			atomic_inc(&job->rga->userptr_rga2_map_attempt_count);
		ret = rk_rga_map_userptr_sgt(import, dev, dma_dir, &sgt,
					     &view,
					     &mapped_iova, &domain,
					     &iova_size, &iommu_mapped,
					     hw->type == RK_RGA_HW_RGA2,
					     &rga2_mmu);
		if (ret) {
			if (hw->type == RK_RGA_HW_RGA2) {
				if (ret == -EIO)
					rk_rga_job_exclude_rga2(job);
				atomic_inc(&job->rga->userptr_rga2_map_failure_count);
			}
			rk_rga_hw_put(hw);
			return ret;
		}
		if (hw->type == RK_RGA_HW_RGA2 && rga2_mmu)
			atomic_inc(&job->rga->userptr_rga2_mmu_mapping_count);

		exec->mappings[exec->mapping_count] = (struct rk_rga_job_mapping) {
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
		*iova = exec->mappings[exec->mapping_count].iova;
		exec->mapping_count = count;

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
		if (hw->type == RK_RGA_HW_RGA2 && ret == -EIO) {
			rk_rga_job_exclude_rga2(job);
			atomic_inc(&job->rga->dmabuf_rga2_map_failure_count);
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
				   hw->type != RK_RGA_HW_RGA2);
	if (ret && hw->type == RK_RGA_HW_RGA2 &&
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
		if (hw->type == RK_RGA_HW_RGA2)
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

	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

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

	exec->mappings[exec->mapping_count] = (struct rk_rga_job_mapping) {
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
	exec->mapping_count = count;

	return 0;

err_unmap_dmabuf:
	kvfree(dmabuf_extents);
	dma_buf_unmap_attachment_unlocked(attach, sgt, dma_dir);
	dma_buf_detach(import->dmabuf, attach);
	rk_rga_hw_put(hw);
	return ret;
}

struct rk_rga_job_mapping *
rk_rga_job_find_mapping(struct rk_rga_job *job,
			struct rk_rga_import *import,
			struct rk_rga_hw *hw)
{
	struct rk_rga_task_exec *exec = rk_rga_job_current_exec(job);

	if (!exec)
		return NULL;
	for (u32 i = 0; i < exec->mapping_count; i++) {
		struct rk_rga_job_mapping *mapping = &exec->mappings[i];

		if (mapping->import == import && mapping->hw == hw)
			return mapping;
	}

	return NULL;
}

static int rk_rga_check_mapped_base(struct rk_rga_job *job,
				    const struct rk_rga_hw *hw, dma_addr_t iova)
{
	if (hw->type != RK_RGA_HW_RGA3 || IS_ALIGNED(iova, RK_RGA3_BASE_ALIGN))
		return 0;
	atomic_inc(&job->rga->misaligned_base_reject_count);
	return -EINVAL;
}

VISIBLE_IF_KUNIT int rk_rga_job_rebase_img_to_hw(struct rk_rga_job *job,
						 struct rga_img_info_t *img,
						 const struct rk_rga_img_imports *img_imports,
						 struct rk_rga_hw *hw,
						 enum rk_rga2_mmu_channel channel)
{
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
		goto prepare_mmu;
	}
	if (!layout.uv_size) {
		if (img_imports->uv || img_imports->v)
			return -EINVAL;
		img->uv_addr = 0;
		img->v_addr = 0;
		goto prepare_mmu;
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

prepare_mmu:
	if (hw->type != RK_RGA_HW_RGA2)
		return 0;

	ret = rk_rga2_prepare_img_mmu(job, img, img_imports, &layout, hw,
				      channel);
	if (ret && rk_rga2_img_uses_userptr_mmu(job, img_imports, hw))
		atomic_inc(&job->rga->userptr_rga2_mmu_prepare_failure_count);
	if (ret)
		return ret;

	/* The plane addresses are final here, RGA2 MMU offsets included. */
	ret = rk_rga2_check_img_base_align(img, channel == RK_RGA2_MMU_DST);
	if (ret)
		atomic_inc(&job->rga->misaligned_base_reject_count);

	return ret;
}

int rk_rga_job_prepare_hw_mappings(struct rk_rga_hw *hw,
				   struct rk_rga_job *job)
{
	struct rga_req *task;
	struct rk_rga_task_imports *task_imports;
	int ret;

	if (!job->tasks || !job->task_imports ||
	    job->current_task >= job->task_count)
		return -EINVAL;

	task = &job->tasks[job->current_task];
	task_imports = &job->task_imports[job->current_task];

	if (task->render_mode == RK_RGA_RENDER_BITBLT ||
	    task->render_mode == RK_RGA_RENDER_COLOR_PALETTE) {
		ret = rk_rga_job_rebase_img_to_hw(job, &task->src,
						  &task_imports->src, hw,
						  RK_RGA2_MMU_SRC0);
		if (ret)
			return ret;
		ret = rk_rga_job_rebase_img_to_hw(job, &task->dst,
						  &task_imports->dst, hw,
						  RK_RGA2_MMU_DST);
		if (ret)
			return ret;
		if (task_imports->pat.yrgb)
			return rk_rga_job_rebase_img_to_hw(
				job, &task->pat, &task_imports->pat, hw,
				RK_RGA2_MMU_SRC1);
		return 0;
	}

	if (task->render_mode == RK_RGA_RENDER_COLOR_FILL)
		return rk_rga_job_rebase_img_to_hw(job, &task->dst,
						   &task_imports->dst, hw,
						   RK_RGA2_MMU_DST);
	if (task->render_mode == RK_RGA_RENDER_UPDATE_PALETTE)
		return rk_rga_job_rebase_img_to_hw(job, &task->pat,
						   &task_imports->pat, hw,
						   RK_RGA2_MMU_ELS);

	return -EOPNOTSUPP;
}
