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

struct rk_rga2_mmu_table {
	struct device *dev;
	void *vaddr;
	dma_addr_t dma;
	size_t size;
	u32 page_count;
	bool guarded;
};

struct rk_rga2_mmu {
	struct rk_rga2_mmu_table tables[RK_RGA2_MMU_CHANNEL_COUNT];
};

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

static void rk_rga2_mmu_free_table(struct rk_rga2_mmu_table *table)
{
	dma_free_coherent(table->dev, table->size, table->vaddr, table->dma);
	put_device(table->dev);
	memset(table, 0, sizeof(*table));
}

void rk_rga2_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	struct rk_rga2_mmu *mmu = run->mem.rga2_mmu;

	if (!mmu)
		return;

	for (u32 i = 0; i < RK_RGA2_MMU_CHANNEL_COUNT; i++) {
		if (!mmu->tables[i].vaddr)
			continue;
		rk_rga2_mmu_check_sinks(run, i, &mmu->tables[i]);
		rk_rga2_mmu_free_table(&mmu->tables[i]);
	}
	kfree(mmu);
	run->mem.rga2_mmu = NULL;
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

/*
 * Append the first @length bytes of @map and say in @address where RGA2 finds
 * them through the table.
 */
static int rk_rga2_mmu_append_mapping(const struct rk_rga_mapping *map,
				      size_t length, u32 *page_table,
				      u32 capacity, u32 *page_count,
				      u64 *address)
{
	u32 first_page = *page_count;
	u32 head_offset;
	int ret;

	if (length > map->import->size)
		return -EINVAL;

	if (map->iommu_mapped) {
		head_offset = offset_in_page(map->iova);
		ret = rk_rga2_mmu_emit_run(map->iova, length, page_table,
					   capacity, page_count);
	} else {
		ret = rk_rga2_mmu_append_sgt(map->sgt, 0, length, page_table,
					     capacity, page_count,
					     &head_offset);
	}
	if (ret)
		return ret;
	if (first_page > U32_MAX >> PAGE_SHIFT)
		return -EOVERFLOW;
	*address = ((u64)first_page << PAGE_SHIFT) + head_offset;

	return 0;
}

/*
 * Append the entries of an image to @page_table, which may be NULL to count
 * them, and say in @base where RGA2 finds each of its imports through them.
 * Planes in one import stay one run of pages: they can share a page.
 */
VISIBLE_IF_KUNIT int
rk_rga2_mmu_fill_img(const struct rk_rga_img_layout *layout,
		     const struct rk_rga_mapping *const planes[RK_RGA_PLANES],
		     u32 *page_table, u32 capacity, u32 *page_count,
		     u64 base[RK_RGA_PLANES])
{
	size_t size[] = {
		layout->yrgb_size, layout->uv_size, layout->v_size
	};
	int ret;

	if (planes[1] == planes[0])
		size[0] = layout->total_size;
	for (u32 p = 0; p < RK_RGA_PLANES && planes[p]; p++) {
		if (p && planes[p] == planes[0])
			continue;
		ret = rk_rga2_mmu_append_mapping(planes[p], size[p], page_table,
						 capacity, page_count,
						 &base[p]);
		if (ret)
			return ret;
	}

	return 0;
}

/* The channel through which RGA2 accesses an image. */
static enum rk_rga2_mmu_channel
rk_rga2_mmu_channel(const struct rga_req *req, enum rk_rga_image which)
{
	switch (which) {
	case RK_RGA_IMAGE_SRC:
		return RK_RGA2_MMU_SRC0;
	case RK_RGA_IMAGE_DST:
		return RK_RGA2_MMU_DST;
	default:
		return req->render_mode == RK_RGA_RENDER_UPDATE_PALETTE ?
		       RK_RGA2_MMU_ELS : RK_RGA2_MMU_SRC1;
	}
}

/* Allocate @table for @page_count entries of an image and its guards. */
static int rk_rga2_mmu_alloc_table(struct rk_rga_hw *hw, u32 channel,
				   struct rk_rga2_mmu_table *table,
				   u32 page_count, u32 guard)
{
	u32 *entries;
	size_t size;
	u32 total;

	if (!page_count || check_add_overflow(page_count, 2 * guard, &total) ||
	    check_mul_overflow((size_t)total, sizeof(u32), &size))
		return -EOVERFLOW;

	entries = dma_alloc_coherent(hw->dev, size, &table->dma, GFP_KERNEL);
	if (!entries)
		return -ENOMEM;
	table->vaddr = entries;
	table->dev = get_device(hw->dev);
	table->size = size;
	table->page_count = page_count;
	table->guarded = guard != 0;
	/* A base of 0 would say that the channel has no table. */
	if (!table->dma || !IS_ALIGNED(table->dma, 16) ||
	    rk_rga_check_iova_span(table->dma, size, "RGA2 MMU table", true)) {
		rk_rga2_mmu_free_table(table);
		return -EOVERFLOW;
	}

	/*
	 * The image's entries start after the head guard, so its RGA2 virtual
	 * addresses do too; anything the engine reaches below or above them
	 * resolves to this channel's head or tail sink page.
	 */
	for (u32 i = 0; i < guard; i++) {
		entries[i] = lower_32_bits(rk_rga2_mmu_sink_dma(hw, channel, 0));
		entries[guard + page_count + i] =
			lower_32_bits(rk_rga2_mmu_sink_dma(hw, channel, 1));
	}

	return 0;
}

/* Make the page table of @channel for one image. */
static int rk_rga2_mmu_make_table(struct rk_rga_hw *hw, struct rk_rga_run *run,
				  enum rk_rga2_mmu_channel channel,
				  const struct rk_rga_img_layout *layout,
				  const struct rk_rga_mapping *const planes[RK_RGA_PLANES],
				  u64 base[RK_RGA_PLANES])
{
	u32 guard = hw->rga2_mmu_sink ? RK_RGA2_MMU_GUARD_ENTRIES : 0;
	struct rk_rga2_mmu *mmu = run->mem.rga2_mmu;
	struct rk_rga2_mmu_table *table;
	u32 page_count = 0;
	u32 filled = guard;
	int ret;

	if (!mmu) {
		mmu = kzalloc(sizeof(*mmu), GFP_KERNEL);
		if (!mmu)
			return -ENOMEM;
		run->mem.rga2_mmu = mmu;
	}
	table = &mmu->tables[channel];
	if (WARN_ON_ONCE(table->vaddr))
		return -EINVAL;

	ret = rk_rga2_mmu_fill_img(layout, planes, NULL, U32_MAX, &page_count,
				   base);
	if (ret)
		return ret;
	ret = rk_rga2_mmu_alloc_table(hw, channel, table, page_count, guard);
	if (ret)
		return ret;
	ret = rk_rga2_mmu_fill_img(layout, planes, table->vaddr,
				   guard + page_count, &filled, base);
	if (!ret && filled != guard + page_count)
		ret = -EINVAL;
	if (ret) {
		rk_rga2_mmu_free_table(table);
		return ret;
	}
	/* The entries are there before anything can tell RGA2 about them. */
	dma_wmb();
	run->plan.mmu_base[channel] = lower_32_bits(table->dma);

	return 0;
}

int rk_rga2_map_image(struct rk_rga_hw *hw, struct rk_rga_run *run,
		      enum rk_rga_image which,
		      const struct rk_rga_img_layout *layout,
		      const struct rk_rga_mapping *const planes[RK_RGA_PLANES])
{
	struct rga_req *req = &run->plan.req;
	u64 base[RK_RGA_PLANES] = {};
	bool required = false;
	bool userptr = false;
	int ret;

	for (u32 p = 0; p < RK_RGA_PLANES; p++) {
		if (planes[p] && planes[p]->rga2_mmu_required) {
			required = true;
			userptr |= planes[p]->userptr;
		}
	}
	/* The DMA addresses do as they are. */
	if (!required)
		return 0;

	ret = rk_rga2_mmu_make_table(hw, run, rk_rga2_mmu_channel(req, which),
				     layout, planes, base);
	if (!ret)
		ret = rk_rga_img_place(rk_rga_req_image(req, which), layout,
				       rk_rga_run_task(run)->planes[which],
				       base);
	if (ret && userptr)
		atomic_inc(&hw->rga->stats.userptr_rga2_mmu_prepare_failure_count);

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
	const struct rga_req *task = &run->plan.req;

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
			task->render_mode,
			task->src.act_w, task->src.act_h,
			task->src.x_offset, task->src.y_offset,
			task->src.vir_w, task->src.vir_h,
			task->src.format, task->src.rotate_mode,
			task->dst.act_w, task->dst.act_h,
			task->dst.x_offset, task->dst.y_offset,
			task->dst.vir_w, task->dst.vir_h,
			task->dst.format, task->dst.rotate_mode);
		memset(page, RK_RGA2_MMU_SINK_POISON, PAGE_SIZE);
	}
}
