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

/* One table: guard entries, @page_count entries of an image, guard entries. */
struct rk_rga2_mmu_table {
	u32 *entries;
	dma_addr_t dma;
	size_t size;
	u32 page_count;
};

struct rk_rga2_mmu {
	struct rk_rga2_mmu_table tables[RK_RGA2_MMU_CHANNEL_COUNT];
};

/* Where the sink page of a channel is, in bytes from the first one. */
static size_t rk_rga2_mmu_sink_offset(u32 channel, u32 side)
{
	return (channel * RK_RGA2_MMU_SINK_SIDES + side) * PAGE_SIZE;
}

/* The table entry for that page. */
static u32 rk_rga2_mmu_sink_entry(const struct rk_rga_hw *hw, u32 channel,
				  u32 side)
{
	return lower_32_bits(hw->rga2_mmu_sink_dma +
			     rk_rga2_mmu_sink_offset(channel, side));
}

/*
 * Report and re-poison any sink page the engine wrote through a guard entry.
 * Runs with the engine stopped; reads that strayed are harmless and unseen.
 */
static void rk_rga2_mmu_check_sinks(struct rk_rga_hw *hw,
				    const struct rk_rga_run *run, u32 channel,
				    u32 page_count)
{
	static const char * const channel_names[] = {
		[RK_RGA2_MMU_SRC0] = "src0",
		[RK_RGA2_MMU_SRC1] = "src1",
		[RK_RGA2_MMU_DST] = "dst",
		[RK_RGA2_MMU_ELS] = "els",
	};
	const struct rga_req *task = &run->plan.req;

	for (u32 side = 0; side < RK_RGA2_MMU_SINK_SIDES; side++) {
		u8 *page = hw->rga2_mmu_sink +
			   rk_rga2_mmu_sink_offset(channel, side);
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
			first - page, last, page_count,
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

/* Free every table of @run, also after rk_rga2_map_image() has failed. */
void rk_rga2_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	struct rk_rga2_mmu *mmu = run->mem.rga2_mmu;

	if (!mmu)
		return;

	for (u32 i = 0; i < RK_RGA2_MMU_CHANNEL_COUNT; i++) {
		struct rk_rga2_mmu_table *table = &mmu->tables[i];

		if (!table->entries)
			continue;
		rk_rga2_mmu_check_sinks(hw, run, i, table->page_count);
		dma_free_coherent(hw->dev, table->size, table->entries,
				  table->dma);
	}
	kfree(mmu);
	run->mem.rga2_mmu = NULL;
}

/* Append the pages in which @length bytes from @address on lie. */
static int rk_rga2_mmu_append_range(u64 address, size_t length, u32 *page_table,
				    u32 capacity, u32 *page_count)
{
	u32 count = *page_count;
	u64 end;

	if (!length || check_add_overflow(address, (u64)length, &end))
		return -EINVAL;
	if (end - 1 > U32_MAX)
		return -EOPNOTSUPP;

	for (u64 page = address & PAGE_MASK; page < end; page += PAGE_SIZE) {
		if (count == capacity)
			return -EOVERFLOW;
		if (page_table)
			page_table[count] = page;
		count++;
	}
	*page_count = count;

	return 0;
}

/*
 * Append the first @length bytes of @sgt.  RGA2 sees pages that follow each
 * other, so a gap between two pieces must be between two pages as well.
 */
VISIBLE_IF_KUNIT int rk_rga2_mmu_append_sgt(struct sg_table *sgt, size_t length,
					    u32 *page_table, u32 capacity,
					    u32 *page_count)
{
	struct scatterlist *sg;
	size_t joined = 0;	/* bytes from @start on without a gap */
	u64 start = 0;
	unsigned int i;
	int ret;

	for_each_sgtable_dma_sg(sgt, sg, i) {
		size_t take = min_t(size_t, length, sg_dma_len(sg));
		u64 address = sg_dma_address(sg);

		if (joined && address != start + joined) {
			if (!PAGE_ALIGNED(start + joined) ||
			    !PAGE_ALIGNED(address))
				return -EOPNOTSUPP;
			ret = rk_rga2_mmu_append_range(start, joined,
						       page_table, capacity,
						       page_count);
			if (ret)
				return ret;
			joined = 0;
		}
		if (!joined)
			start = address;
		joined += take;
		length -= take;
		if (!length)
			return rk_rga2_mmu_append_range(start, joined,
							page_table, capacity,
							page_count);
	}

	return -EINVAL;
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
	dma_addr_t start = map->rga2_mmu_required ? sg_dma_address(map->sgt->sgl) :
					    map->iova;

	if (length > map->import->size)
		return -EINVAL;
	if (*page_count > U32_MAX >> PAGE_SHIFT)
		return -EOVERFLOW;
	*address = ((u64)*page_count << PAGE_SHIFT) + offset_in_page(start);

	return map->rga2_mmu_required ?
	       rk_rga2_mmu_append_sgt(map->sgt, length, page_table, capacity,
				      page_count) :
	       rk_rga2_mmu_append_range(start, length, page_table, capacity,
					page_count);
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

/*
 * Make the page table of @channel for one image.  After an error the end of the
 * run frees what there is of it.
 */
static int rk_rga2_mmu_make_table(struct rk_rga_hw *hw, struct rk_rga_run *run,
				  enum rk_rga2_mmu_channel channel,
				  const struct rk_rga_img_layout *layout,
				  const struct rk_rga_mapping *const planes[RK_RGA_PLANES],
				  u64 base[RK_RGA_PLANES])
{
	const u32 guard = RK_RGA2_MMU_GUARD_ENTRIES;
	struct rk_rga2_mmu_table *table;
	u32 page_count = 0;
	u32 filled = guard;
	u32 total;
	int ret;

	if (!run->mem.rga2_mmu)
		run->mem.rga2_mmu = kzalloc_obj(*run->mem.rga2_mmu, GFP_KERNEL);
	if (!run->mem.rga2_mmu)
		return -ENOMEM;
	table = &run->mem.rga2_mmu->tables[channel];
	if (WARN_ON_ONCE(table->entries))
		return -EINVAL;

	ret = rk_rga2_mmu_fill_img(layout, planes, NULL, U32_MAX, &page_count,
				   base);
	if (ret)
		return ret;
	if (check_add_overflow(page_count, 2 * guard, &total))
		return -EOVERFLOW;

	table->page_count = page_count;
	table->size = array_size(total, sizeof(*table->entries));
	table->entries = dma_alloc_coherent(hw->dev, table->size, &table->dma,
					    GFP_KERNEL);
	if (!table->entries)
		return -ENOMEM;
	/* A base of 0 would say that the channel has no table. */
	if (!table->dma || !IS_ALIGNED(table->dma, 16) ||
	    rk_rga_check_iova_span(table->dma, table->size, "RGA2 MMU table",
				   true))
		return -EOVERFLOW;

	/*
	 * The image's entries start after the head guard, so its RGA2 virtual
	 * addresses do too; anything the engine reaches below or above them
	 * resolves to this channel's head or tail sink page.
	 */
	memset32(table->entries, rk_rga2_mmu_sink_entry(hw, channel, 0), guard);
	ret = rk_rga2_mmu_fill_img(layout, planes, table->entries,
				   guard + page_count, &filled, base);
	if (ret)
		return ret;
	if (filled != guard + page_count)
		return -EINVAL;
	memset32(table->entries + filled,
		 rk_rga2_mmu_sink_entry(hw, channel, 1), guard);

	/* The entries are there before anything can tell RGA2 about them. */
	dma_wmb();
	run->plan.mmu_base[channel] = lower_32_bits(table->dma);

	return 0;
}

/* Give an image a page table if the DMA addresses of its planes will not do. */
int rk_rga2_map_image(struct rk_rga_hw *hw, struct rk_rga_run *run,
		      enum rk_rga_image which,
		      const struct rk_rga_img_layout *layout,
		      const struct rk_rga_mapping *const planes[RK_RGA_PLANES])
{
	struct rga_req *req = &run->plan.req;
	u64 base[RK_RGA_PLANES] = {};
	bool scattered = false;
	bool user = false;
	int ret;

	for (u32 p = 0; p < RK_RGA_PLANES && planes[p]; p++) {
		scattered |= planes[p]->rga2_mmu_required;
		user |= planes[p]->rga2_mmu_required && planes[p]->userptr;
	}
	if (!scattered)
		return 0;

	ret = rk_rga2_mmu_make_table(hw, run, rk_rga2_mmu_channel(req, which),
				     layout, planes, base);
	if (!ret)
		ret = rk_rga_img_place(rk_rga_req_image(req, which), layout,
				       rk_rga_run_task(run)->planes[which],
				       base);
	if (ret && user)
		atomic_inc(&hw->rga->stats.userptr_rga2_mmu_prepare_failure_count);

	return ret;
}
