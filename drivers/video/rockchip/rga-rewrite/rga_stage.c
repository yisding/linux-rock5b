// SPDX-License-Identifier: GPL-2.0-only
/*
 * A copy, below 4 GiB, of a DMA-BUF that RGA2 cannot reach.
 *
 * RGA2 has 32 address bits and no IOMMU.  The DMA API bounces what lies above,
 * but no piece larger than 256 KiB, and those of the system heap have up to
 * 1 MiB.  RGA3 can map such a buffer, so a task goes there if it can.  For one
 * that only RGA2 can run, the run takes pages of its own, and the CPU copies:
 * the whole buffer before the start, and what the engine has changed after the
 * end.  That does not depend on how the run ended: the buffer looks as if the
 * engine had written to it directly.
 *
 * As with user memory, the CPU owns the pages until rk_rga_stage_to_device()
 * and again after rk_rga_stage_to_cpu().
 *
 * A stage belongs to one run; hw->run_lock is held for all of it.
 */

#include "rga_drv.h"
#include <linux/dma-resv.h>
#include <linux/iosys-map.h>

/* So much memory below 4 GiB may one run take: two 8K frames in RGBA. */
#define RK_RGA_STAGE_MAX	SZ_256M

/* Rather fail a job than have something killed for it. */
#define RK_RGA_STAGE_GFP	(GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN)

struct rk_rga_stage {
	struct iosys_map origin;	/* all of the DMA-BUF, for the CPU */
	struct page **pages;		/* the copy that the engine gets */
	u32 page_count;
	struct sg_table sgt;		/* of these pages */
	void *before;	/* their content at the start; writable copies only */
};

static size_t rk_rga_stage_room(const struct rk_rga_run_mem *mem)
{
	size_t room = RK_RGA_STAGE_MAX;

	for (u32 i = 0; i < mem->count; i++)
		if (mem->maps[i].stage)
			room -= mem->maps[i].import->size;

	return room;
}

/*
 * Map pages of our own for the DMA-BUF of @map, which comes on top of @mem.
 * After an error, what has been done is for rk_rga_stage_unmap() to undo.
 */
int rk_rga_stage_map(struct rk_rga_hw *hw, const struct rk_rga_run_mem *mem,
		     struct rk_rga_mapping *map)
{
	struct dma_buf *dmabuf = map->import->dmabuf;
	const size_t size = map->import->size;
	const u32 page_count = DIV_ROUND_UP(size, PAGE_SIZE);
	struct rk_rga_stage *stage;
	int ret;

	if (size > rk_rga_stage_room(mem))
		return -ENOMEM;
	/* Neither RGA2 nor the CPU can get at it. */
	if (!dmabuf->ops->vmap)
		return -EIO;

	stage = kzalloc_obj(*stage, GFP_KERNEL);
	if (!stage)
		return -ENOMEM;
	map->stage = stage;
	atomic_inc(&hw->rga->stats.stage_active_count);

	rk_rga_dmabuf_lock(dmabuf);
	ret = dma_buf_vmap(dmabuf, &stage->origin);
	dma_resv_unlock(dmabuf->resv);
	if (ret)
		return ret;
	if (stage->origin.is_iomem)
		return -EIO;

	stage->pages = kvcalloc(page_count, sizeof(*stage->pages), GFP_KERNEL);
	if (!stage->pages)
		return -ENOMEM;
	while (stage->page_count < page_count) {
		/* Zeroed, because the engine can also see the end of the last. */
		struct page *page = alloc_page(RK_RGA_STAGE_GFP | GFP_DMA32 |
					       __GFP_ZERO);

		if (!page)
			return -ENOMEM;
		stage->pages[stage->page_count++] = page;
	}
	if (map->dir != DMA_TO_DEVICE) {
		stage->before = kvmalloc(size, RK_RGA_STAGE_GFP);
		if (!stage->before)
			return -ENOMEM;
	}

	ret = sg_alloc_table_from_pages_segment(&stage->sgt, stage->pages,
						page_count, 0, size,
						rk_rga_dma_max_segment_size(hw->dev),
						GFP_KERNEL);
	if (ret)
		return ret;
	ret = dma_map_sgtable(hw->dev, &stage->sgt, map->dir,
			      DMA_ATTR_SKIP_CPU_SYNC);
	if (ret)
		return ret;
	map->sgt = &stage->sgt;

	return 0;
}

/* Undo rk_rga_stage_map(), also one that failed half way. */
void rk_rga_stage_unmap(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	struct rk_rga_stage *stage = map->stage;

	if (map->sgt)
		dma_unmap_sgtable(hw->dev, map->sgt, map->dir,
				  DMA_ATTR_SKIP_CPU_SYNC);
	sg_free_table(&stage->sgt);
	kvfree(stage->before);
	for (u32 i = 0; i < stage->page_count; i++)
		__free_page(stage->pages[i]);
	kvfree(stage->pages);
	if (!iosys_map_is_null(&stage->origin))
		dma_buf_vunmap_unlocked(map->import->dmabuf, &stage->origin);
	kfree(stage);
	atomic_dec(&hw->rga->stats.stage_active_count);
}

/*
 * Let the exporter make the buffer ready for the CPU.
 *
 * dma_buf_begin_cpu_access() would then also wait for the fences that others
 * have attached to the buffer.  We must not: our release fence has yet to
 * signal, and userspace can have attached that one, or one that waits for it.
 * What a job has to wait for are its acquire fences, and that is done.
 */
static int rk_rga_stage_begin_cpu_access(struct dma_buf *dmabuf,
					 enum dma_data_direction dir)
{
	if (!dmabuf->ops->begin_cpu_access)
		return 0;

	return dmabuf->ops->begin_cpu_access(dmabuf, dir);
}

/* Give the pages to the engine, with what is in the buffer. */
int rk_rga_stage_to_device(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	struct dma_buf *dmabuf = map->import->dmabuf;
	const size_t size = map->import->size;
	struct rk_rga_stage *stage = map->stage;
	int ret;

	ret = rk_rga_stage_begin_cpu_access(dmabuf, DMA_FROM_DEVICE);
	if (ret)
		return ret;
	for (u32 i = 0; i < stage->page_count; i++) {
		size_t at = (size_t)i << PAGE_SHIFT;
		size_t length = min(size - at, PAGE_SIZE);

		memcpy_to_page(stage->pages[i], 0, stage->origin.vaddr + at,
			       length);
		/* Not from the buffer, which others can have changed by now. */
		if (stage->before)
			memcpy_from_page(stage->before + at, stage->pages[i], 0,
					 length);
	}
	ret = dma_buf_end_cpu_access(dmabuf, DMA_FROM_DEVICE);
	if (ret)
		return ret;

	dma_sync_sgtable_for_device(hw->dev, map->sgt, map->dir);
	map->on_device = true;
	atomic64_add(size, &hw->rga->stats.stage_copy_to_bytes);

	return 0;
}

/*
 * Copy the cache lines in which @copy is not what it was @before, and return
 * how many bytes that were.  The task may own a few rows of the buffer, and
 * somebody else can have written the rest since we read it.  Lines are fine
 * enough for that: two writers cannot share one when one of them is a device.
 */
static size_t rk_rga_stage_copy_changed(void *to, const void *copy,
					const void *before, size_t length)
{
	size_t copied = 0;

	for (size_t at = 0; at < length; at += L1_CACHE_BYTES) {
		size_t line = min(length - at, L1_CACHE_BYTES);

		if (!memcmp(copy + at, before + at, line))
			continue;
		memcpy(to + at, copy + at, line);
		copied += line;
	}

	return copied;
}

/*
 * Take the pages back, and put what the engine has changed into the buffer.  If
 * that fails, the output of the run is lost.
 */
int rk_rga_stage_to_cpu(struct rk_rga_hw *hw, struct rk_rga_mapping *map)
{
	struct dma_buf *dmabuf = map->import->dmabuf;
	const size_t size = map->import->size;
	struct rk_rga_stage *stage = map->stage;
	size_t copied = 0;
	int ret;

	map->on_device = false;
	if (!stage->before)
		return 0;

	dma_sync_sgtable_for_cpu(hw->dev, map->sgt, map->dir);
	ret = rk_rga_stage_begin_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
	if (ret)
		return ret;
	for (u32 i = 0; i < stage->page_count; i++) {
		size_t at = (size_t)i << PAGE_SHIFT;
		void *copy = kmap_local_page(stage->pages[i]);

		copied += rk_rga_stage_copy_changed(stage->origin.vaddr + at,
						    copy, stage->before + at,
						    min(size - at, PAGE_SIZE));
		kunmap_local(copy);
	}
	atomic64_add(copied, &hw->rga->stats.stage_copy_from_bytes);

	return dma_buf_end_cpu_access(dmabuf, DMA_BIDIRECTIONAL);
}
