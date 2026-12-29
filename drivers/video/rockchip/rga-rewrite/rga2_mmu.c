// SPDX-License-Identifier: GPL-2.0-only
/*
 * Page tables for RGA2's own MMU.
 *
 * RGA2 takes scattered memory through a table of 32-bit page addresses, one per
 * channel, which lives as long as the run.  Guard entries around each table
 * send an access that strays outside the image to sink pages, which belong to
 * the core and are checked after every run.
 *
 * hw->run_lock is held for all of it.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

static void *rk_rga2_mmu_sink_page(const struct rk_rga_hw *hw, u32 channel,
				   u32 side)
{
	return hw->rga2_mmu_sink +
	       (size_t)(channel * RK_RGA2_MMU_SINK_SIDES + side) * PAGE_SIZE;
}

static dma_addr_t rk_rga2_mmu_sink_dma(const struct rk_rga_hw *hw, u32 channel,
				       u32 side)
{
	return hw->rga2_mmu_sink_dma +
	       (dma_addr_t)(channel * RK_RGA2_MMU_SINK_SIDES + side) * PAGE_SIZE;
}

static void rk_rga2_mmu_check_sinks(struct rk_rga_run *run, u32 channel,
				    const struct rk_rga2_mmu_table *table);

void rk_rga2_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	if (!run->mem.rga2_mmu)
		return;

	for (u32 i = 0; i < RK_RGA2_MMU_CHANNEL_COUNT; i++) {
		struct rk_rga2_mmu_table *table = &run->mem.rga2_mmu[i];

		if (table->vaddr)
			rk_rga2_mmu_check_sinks(run, i, table);
		if (table->vaddr)
			dma_free_coherent(table->dev, table->size, table->vaddr,
					  table->dma);
		if (table->dev)
			put_device(table->dev);
		memset(table, 0, sizeof(*table));
	}
	kfree(run->mem.rga2_mmu);
	run->mem.rga2_mmu = NULL;
}

struct rk_rga2_mmu_view {
	struct sg_table *sgt;
	dma_addr_t iova;
	size_t size;
	bool linear;
	bool required;
};

static bool rk_rga2_import_requires_mmu(struct rk_rga_job *job,
					struct rk_rga_import *import,
					struct rk_rga_hw *hw)
{
	struct rk_rga_mapping *mapping;

	mapping = rk_rga_job_find_mapping(job, import, hw);

	return mapping && mapping->rga2_mmu_required;
}

static bool
rk_rga2_img_uses_userptr_mmu(struct rk_rga_job *job,
			     const struct rk_rga_img_imports *imports,
			     struct rk_rga_hw *hw)
{
	struct rk_rga_import *plane_imports[] = {
		imports->yrgb, imports->uv, imports->v,
	};

	for (u32 i = 0; i < ARRAY_SIZE(plane_imports); i++) {
		struct rk_rga_import *import = plane_imports[i];

		if (import && import->type == RK_RGA_IMPORT_USERPTR &&
		    rk_rga2_import_requires_mmu(job, import, hw))
			return true;
	}

	return false;
}

static int rk_rga2_get_mmu_view(struct rk_rga_job *job,
				struct rk_rga_import *import,
				struct rk_rga_hw *hw,
				struct rk_rga2_mmu_view *view)
{
	struct rk_rga_mapping *mapping;

	if (!import || !view)
		return -EINVAL;

	mapping = rk_rga_job_find_mapping(job, import, hw);
	if (mapping) {
		*view = (struct rk_rga2_mmu_view) {
			.sgt = mapping->sgt,
			.iova = mapping->iova,
			.size = import->size,
			.linear = mapping->iommu_mapped,
			.required = mapping->rga2_mmu_required,
		};
	} else {
		return -ENOENT;
	}

	if ((!view->linear && (!view->sgt || !view->sgt->sgl)) ||
	    !view->size)
		return -EINVAL;

	return 0;
}

static int rk_rga2_mmu_emit_run(dma_addr_t address, size_t length,
				u32 *page_table, u32 capacity,
				u32 *page_count)
{
	u64 base = (u64)address & PAGE_MASK;
	u64 span;
	u64 pages;
	u64 new_count;

	if (!length ||
	    check_add_overflow((u64)offset_in_page(address), (u64)length,
			       &span))
		return -EINVAL;
	pages = DIV_ROUND_UP_ULL(span, PAGE_SIZE);
	if (check_add_overflow((u64)*page_count, pages, &new_count) ||
	    new_count > capacity)
		return -EOVERFLOW;

	for (u64 i = 0; i < pages; i++) {
		u64 pte;

		if (check_add_overflow(base, i << PAGE_SHIFT, &pte) ||
		    pte > U32_MAX - (PAGE_SIZE - 1))
			return -EOPNOTSUPP;
		if (page_table)
			page_table[*page_count + i] = (u32)pte;
	}
	*page_count = new_count;

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga2_mmu_append_sgt(struct sg_table *sgt, size_t offset,
					    size_t length, u32 *page_table,
					    u32 capacity, u32 *page_count,
					    u32 *head_offset)
{
	struct scatterlist *sg;
	dma_addr_t run_address = 0;
	size_t run_length = 0;
	size_t skip = offset;
	size_t remaining = length;
	unsigned int i;
	int ret;

	if (!sgt || !sgt->sgl || !length || !page_count || !head_offset)
		return -EINVAL;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		dma_addr_t address = sg_dma_address(sg);
		size_t dma_len = sg_dma_len(sg);
		size_t take;
		u64 end;

		if (!dma_len ||
		    check_add_overflow((u64)address, (u64)dma_len, &end))
			return -EOVERFLOW;
		if (skip >= dma_len) {
			skip -= dma_len;
			continue;
		}

		address += skip;
		dma_len -= skip;
		skip = 0;
		take = min(remaining, dma_len);
		if (remaining == length)
			*head_offset = offset_in_page(address);

		if (!run_length) {
			run_address = address;
			run_length = take;
		} else {
			u64 run_end;

			if (check_add_overflow((u64)run_address,
					       (u64)run_length, &run_end))
				return -EOVERFLOW;
			if (run_end == address) {
				if (check_add_overflow(run_length, take,
						       &run_length))
					return -EOVERFLOW;
			} else {
				if (!IS_ALIGNED(run_end, PAGE_SIZE) ||
				    !IS_ALIGNED(address, PAGE_SIZE))
					return -EOPNOTSUPP;
				ret = rk_rga2_mmu_emit_run(run_address,
						       run_length, page_table,
						       capacity, page_count);
				if (ret)
					return ret;
				run_address = address;
				run_length = take;
			}
		}

		remaining -= take;
		if (!remaining)
			break;
	}

	if (skip || remaining || !run_length)
		return -EINVAL;

	return rk_rga2_mmu_emit_run(run_address, run_length, page_table,
				    capacity, page_count);
}

static int rk_rga2_mmu_append_import(struct rk_rga_job *job,
				     struct rk_rga_import *import,
				     struct rk_rga_hw *hw,
				     size_t offset, size_t length,
				     u32 *page_table, u32 capacity,
				     u32 *page_count, __u64 *address)
{
	struct rk_rga2_mmu_view view;
	u32 first_page = *page_count;
	u32 head_offset;
	int ret;

	ret = rk_rga2_get_mmu_view(job, import, hw, &view);
	if (ret)
		return ret;
	if (offset > view.size || length > view.size - offset)
		return -EINVAL;

	if (view.linear) {
		dma_addr_t start;

		if (check_add_overflow(view.iova, (dma_addr_t)offset, &start))
			return -EOVERFLOW;
		head_offset = offset_in_page(start);
		ret = rk_rga2_mmu_emit_run(start, length, page_table, capacity,
					   page_count);
	} else {
		ret = rk_rga2_mmu_append_sgt(view.sgt, offset, length,
					     page_table, capacity, page_count,
					     &head_offset);
	}
	if (ret)
		return ret;
	if (first_page > U32_MAX >> PAGE_SHIFT)
		return -EOVERFLOW;
	*address = ((u64)first_page << PAGE_SHIFT) + head_offset;

	return 0;
}

VISIBLE_IF_KUNIT int rk_rga2_mmu_fill_img(struct rk_rga_job *job,
					  struct rga_img_info_t *img,
					  const struct rk_rga_img_imports *imports,
					  const struct rk_rga_img_layout *layout,
					  struct rk_rga_hw *hw, u32 *page_table,
					  u32 capacity, u32 *page_count)
{
	int ret;

	if (imports->uv == imports->yrgb &&
	    (!imports->v || imports->v == imports->yrgb)) {
		ret = rk_rga2_mmu_append_import(job, imports->yrgb, hw, 0,
						layout->total_size, page_table,
						capacity, page_count,
						&img->yrgb_addr);
		if (ret)
			return ret;
		if (rk_rga_img_single_buffer_compressed(img)) {
			img->uv_addr = img->yrgb_addr;
			img->v_addr = 0;
			return 0;
		}
		if (!layout->uv_size) {
			img->uv_addr = 0;
			img->v_addr = 0;
			return 0;
		}
		ret = rk_rga_addr_add_size(img->yrgb_addr, layout->yrgb_size,
					   &img->uv_addr);
		if (ret)
			return ret;
		if (layout->v_size)
			return rk_rga_addr_add_size(img->uv_addr,
						    layout->uv_size,
						    &img->v_addr);
		img->v_addr = 0;
		return 0;
	}

	ret = rk_rga2_mmu_append_import(job, imports->yrgb, hw, 0,
					layout->yrgb_size, page_table, capacity,
					page_count, &img->yrgb_addr);
	if (ret || !layout->uv_size)
		return ret;
	ret = rk_rga2_mmu_append_import(job, imports->uv, hw, 0,
					layout->uv_size, page_table, capacity,
					page_count, &img->uv_addr);
	if (ret)
		return ret;
	if (layout->v_size)
		return rk_rga2_mmu_append_import(job, imports->v, hw, 0,
						 layout->v_size, page_table,
						 capacity, page_count,
						 &img->v_addr);
	img->v_addr = 0;

	return 0;
}

static int rk_rga2_prepare_img_mmu(struct rk_rga_job *job,
				   struct rga_img_info_t *img,
				   const struct rk_rga_img_imports *imports,
				   const struct rk_rga_img_layout *layout,
				   struct rk_rga_hw *hw,
				   enum rk_rga2_mmu_channel channel)
{
	struct rk_rga_run *run = rk_rga_job_run(job);
	struct rk_rga2_mmu_table *table;
	struct rk_rga_import *plane_imports[] = {
		imports->yrgb, imports->uv, imports->v,
	};
	u32 guard = hw->rga2_mmu_sink ? RK_RGA2_MMU_GUARD_ENTRIES : 0;
	u32 page_count = 0;
	u32 filled;
	u32 total;
	u32 *entries;
	size_t size;
	bool required = false;
	int ret;

	for (u32 i = 0; i < ARRAY_SIZE(plane_imports); i++) {
		if (!plane_imports[i])
			continue;
		required |= rk_rga2_import_requires_mmu(job,
							 plane_imports[i], hw);
	}
	if (!required)
		return 0;
	if (channel >= RK_RGA2_MMU_CHANNEL_COUNT)
		return -EINVAL;
	if (WARN_ON_ONCE(!run))
		return -EUCLEAN;
	if (!run->mem.rga2_mmu) {
		run->mem.rga2_mmu = kcalloc(RK_RGA2_MMU_CHANNEL_COUNT,
					    sizeof(*run->mem.rga2_mmu),
					    GFP_KERNEL);
		if (!run->mem.rga2_mmu)
			return -ENOMEM;
	}
	table = &run->mem.rga2_mmu[channel];
	if (table->vaddr)
		return -EINVAL;

	ret = rk_rga2_mmu_fill_img(job, img, imports, layout, hw, NULL,
				   U32_MAX, &page_count);
	if (ret)
		return ret;
	if (!page_count || check_add_overflow(page_count, 2 * guard, &total) ||
	    check_mul_overflow((size_t)total, sizeof(u32), &size))
		return -EOVERFLOW;

	table->dev = get_device(hw->dev);
	table->size = size;
	table->page_count = page_count;
	table->guarded = guard != 0;
	table->vaddr = dma_alloc_coherent(hw->dev, size, &table->dma,
					  GFP_KERNEL);
	if (!table->vaddr) {
		put_device(table->dev);
		memset(table, 0, sizeof(*table));
		return -ENOMEM;
	}
	if (!IS_ALIGNED(table->dma, 16) ||
	    rk_rga_check_iova_span(table->dma, size, "RGA2 MMU table", true)) {
		ret = -EOVERFLOW;
		goto err_free_table;
	}

	/*
	 * The image's entries start after the head guard, so its RGA2 virtual
	 * addresses do too; anything the engine reaches below or above them
	 * resolves to this channel's head or tail sink page.
	 */
	entries = table->vaddr;
	for (u32 i = 0; i < guard; i++) {
		entries[i] = lower_32_bits(rk_rga2_mmu_sink_dma(hw, channel, 0));
		entries[guard + page_count + i] =
			lower_32_bits(rk_rga2_mmu_sink_dma(hw, channel, 1));
	}
	filled = guard;
	ret = rk_rga2_mmu_fill_img(job, img, imports, layout, hw,
				   table->vaddr, guard + page_count, &filled);
	if (ret)
		goto err_free_table;
	if (filled != guard + page_count) {
		ret = -EINVAL;
		goto err_free_table;
	}

	return 0;

err_free_table:
	dma_free_coherent(table->dev, table->size, table->vaddr, table->dma);
	put_device(table->dev);
	memset(table, 0, sizeof(*table));
	return ret;
}

int rk_rga2_map_image(struct rk_rga_job *job, struct rga_img_info_t *img,
		      const struct rk_rga_img_imports *imports,
		      const struct rk_rga_img_layout *layout,
		      struct rk_rga_hw *hw, enum rk_rga2_mmu_channel channel)
{
	struct rk_rga_stats *stats = &job->rga->stats;
	int ret;

	ret = rk_rga2_prepare_img_mmu(job, img, imports, layout, hw, channel);
	if (ret && rk_rga2_img_uses_userptr_mmu(job, imports, hw))
		atomic_inc(&stats->userptr_rga2_mmu_prepare_failure_count);

	return ret;
}

/*
 * Report and re-poison any sink page the engine wrote through a guard entry.
 * Runs with the engine stopped; reads that strayed are harmless and unseen.
 */
static void rk_rga2_mmu_check_sinks(struct rk_rga_run *run, u32 channel,
				    const struct rk_rga2_mmu_table *table)
{
	static const char * const channel_names[] = {
		[RK_RGA2_MMU_SRC0] = "src0",
		[RK_RGA2_MMU_SRC1] = "src1",
		[RK_RGA2_MMU_DST] = "dst",
		[RK_RGA2_MMU_ELS] = "els",
	};
	struct rk_rga_hw *hw = run->hw;
	const struct rga_req *task = run->plan ? &run->plan->req : NULL;

	if (!hw || !hw->rga2_mmu_sink || !table->guarded)
		return;

	for (u32 side = 0; side < RK_RGA2_MMU_SINK_SIDES; side++) {
		u8 *page = rk_rga2_mmu_sink_page(hw, channel, side);
		u8 *first = memchr_inv(page, RK_RGA2_MMU_SINK_POISON,
				       PAGE_SIZE);
		u32 dirty = 0;
		u32 last = 0;

		if (!first)
			continue;
		for (u32 i = first - page; i < PAGE_SIZE; i++) {
			if (page[i] != RK_RGA2_MMU_SINK_POISON) {
				dirty++;
				last = i;
			}
		}
		atomic_inc(&hw->rga->stats.rga2_mmu_sink_hit_count);
		dev_err_ratelimited(hw->dev,
			"RGA2 MMU %s %s guard written: %u bytes at sink offset %#tx..%#x, table %u pages; mode %u src %ux%u+%u+%u vir %ux%u fmt %#x rot %#x dst %ux%u+%u+%u vir %ux%u fmt %#x rot %#x\n",
			channel_names[channel], side ? "tail" : "head", dirty,
			first - page, last, table->page_count,
			task ? task->render_mode : 0,
			task ? task->src.act_w : 0, task ? task->src.act_h : 0,
			task ? task->src.x_offset : 0,
			task ? task->src.y_offset : 0,
			task ? task->src.vir_w : 0, task ? task->src.vir_h : 0,
			task ? task->src.format : 0,
			task ? task->src.rotate_mode : 0,
			task ? task->dst.act_w : 0, task ? task->dst.act_h : 0,
			task ? task->dst.x_offset : 0,
			task ? task->dst.y_offset : 0,
			task ? task->dst.vir_w : 0, task ? task->dst.vir_h : 0,
			task ? task->dst.format : 0,
			task ? task->dst.rotate_mode : 0);
		memset(page, RK_RGA2_MMU_SINK_POISON, PAGE_SIZE);
	}
}
