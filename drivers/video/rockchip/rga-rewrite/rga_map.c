// SPDX-License-Identifier: GPL-2.0-only
/*
 * The buffers that a run has mapped, and their way to the engine and back.
 *
 * Mapping needs hw->run_lock and a powered core: the IOMMU is in the core's
 * power domain and forgets to flush its TLB when that is off.  The job holds
 * the core and the imports for longer than their mappings last.
 *
 * A mapping is set up with user pages in the hands of the CPU.  They are the
 * engine's between rk_rga_run_to_device() and rk_rga_run_unmap(), as
 * run->mem.on_device says, so a run that fails before has nothing to copy back.
 */

#include "rga_drv.h"
#include <linux/dma-resv.h>
#include <kunit/visibility.h>

/*
 * Give userspace pages to the engine.  DMA-BUF mappings need nothing here:
 * their exporter did it when they were mapped.
 */
void rk_rga_run_to_device(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	for (u32 i = 0; i < run->mem.count; i++)
		if (run->mem.maps[i].view)
			rk_rga_userptr_to_device(hw, &run->mem.maps[i]);
	run->mem.on_device = true;
}

/* Undo what the fields of @map say was done. */
static void rk_rga_mapping_release(struct rk_rga_hw *hw,
				   struct rk_rga_mapping *map)
{
	if (map->view) {
		rk_rga_userptr_unmap(hw, map);
	} else if (map->attach) {
		if (map->sgt)
			dma_buf_unmap_attachment_unlocked(map->attach, map->sgt,
							  map->dir);
		dma_buf_detach(map->import->dmabuf, map->attach);
		kvfree(map->extents);
	}
	memset(map, 0, sizeof(*map));
}

/*
 * Undo rk_rga_run_map(), also one that failed, and rk_rga_run_to_device().  The
 * engine must have stopped, and the core must still have power, which its IOMMU
 * shares.  This is where copies go back to the user's pages (bounce buffers,
 * shadow pages), so it comes before the job is reported as complete.
 */
void rk_rga_run_unmap(struct rk_rga_hw *hw, struct rk_rga_run *run)
{
	struct rk_rga_run_mem *mem = &run->mem;

	lockdep_assert_held(&hw->run_lock);

	if (mem->on_device) {
		for (u32 i = 0; i < mem->count; i++)
			if (mem->maps[i].view)
				rk_rga_userptr_to_cpu(hw, &mem->maps[i]);
		mem->on_device = false;
	}

	/* RGA2's page tables refer to the mappings released below. */
	if (hw->engine->unmap)
		hw->engine->unmap(hw, run);

	for (u32 i = 0; i < mem->count; i++)
		rk_rga_mapping_release(hw, &mem->maps[i]);
	mem->count = 0;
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

static int rk_rga_run_map_userptr(struct rk_rga_hw *hw, struct rk_rga_run *run,
				  struct rk_rga_mapping *map)
{
	struct rk_rga_stats *stats = &hw->rga->stats;
	int ret;

	if (!hw->engine->scattered)
		return rk_rga_userptr_map(hw, map);

	atomic_inc(&stats->userptr_rga2_map_attempt_count);
	ret = rk_rga_userptr_map(hw, map);
	if (ret == -EIO)
		rk_rga_run_exclude_rga2(run);
	if (ret)
		atomic_inc(&stats->userptr_rga2_map_failure_count);
	else if (map->scattered)
		atomic_inc(&stats->userptr_rga2_mmu_mapping_count);

	return ret;
}

/*
 * Mapping ends with a wait for the fences of the exporter, for example while it
 * moves the buffer, and a pending signal breaks that off.  But a job is often
 * started by a thread of another process, whose signals must not fail it.  So
 * wait before, without minding signals; the lock keeps new fences out.
 */
static struct sg_table *
rk_rga_dmabuf_map_attachment(struct dma_buf_attachment *attach,
			     enum dma_data_direction dir)
{
	struct dma_resv *resv = attach->dmabuf->resv;
	struct sg_table *sgt;

	dma_resv_lock(resv, NULL);
	dma_resv_wait_timeout(resv, DMA_RESV_USAGE_KERNEL, false,
			      MAX_SCHEDULE_TIMEOUT);
	sgt = dma_buf_map_attachment(attach, dir);
	dma_resv_unlock(resv);

	return sgt;
}

/*
 * The attachment is that of the core which runs the task: another one can get
 * other addresses, bounce buffers or a staging copy from the exporter.
 */
static int rk_rga_run_map_dmabuf(struct rk_rga_hw *hw, struct rk_rga_run *run,
				 struct rk_rga_mapping *map)
{
	struct dma_buf_attachment *attach;
	struct sg_table *sgt;
	int ret;

	attach = dma_buf_attach(map->import->dmabuf, hw->dev);
	if (IS_ERR(attach))
		return PTR_ERR(attach);
	map->attach = attach;

	sgt = rk_rga_dmabuf_map_attachment(attach, map->dir);
	if (IS_ERR(sgt)) {
		ret = PTR_ERR(sgt);
		if (ret == -EIO && hw->engine->scattered) {
			rk_rga_run_exclude_rga2(run);
			atomic_inc(&hw->rga->stats.dmabuf_rga2_map_failure_count);
		}
		return ret;
	}
	map->sgt = sgt;

	ret = rk_rga_mapping_find_iova(hw, map, sgt);
	if (ret) {
		/* Nothing is left to try, so now it is worth a line in the log. */
		rk_rga_check_dma_sgt(sgt, map->import->size, &map->iova, true);
		return ret;
	}

	ret = rk_rga_dmabuf_build_extents(hw, map);
	if (ret)
		return ret;

	/*
	 * The rules about overlapping images compare imports.  Two DMA-BUFs
	 * with some memory in common would get around them.
	 */
	for (u32 i = 0; i < run->mem.count; i++) {
		const struct rk_rga_mapping *other = &run->mem.maps[i];

		if (rk_rga_extents_overlap(other->extents, other->extent_count,
					   map->extents, map->extent_count))
			return -EOPNOTSUPP;
	}

	return 0;
}

/* Map @import, unless another plane of the task already did. */
static struct rk_rga_mapping *
rk_rga_run_map_import(struct rk_rga_hw *hw, struct rk_rga_run *run,
		      const struct rk_rga_import *import)
{
	struct rk_rga_run_mem *mem = &run->mem;
	struct rk_rga_mapping *map;
	int ret;

	for (u32 i = 0; i < mem->count; i++)
		if (mem->maps[i].import == import)
			return &mem->maps[i];

	/* There is room for every plane of a task. */
	if (WARN_ON_ONCE(mem->count == ARRAY_SIZE(mem->maps)))
		return ERR_PTR(-EOVERFLOW);
	map = &mem->maps[mem->count];
	*map = (struct rk_rga_mapping) {
		.import = import,
		.dir = rk_rga_task_dma_dir(rk_rga_run_task(run), import),
	};
	ret = import->type == RK_RGA_IMPORT_USERPTR ?
	      rk_rga_run_map_userptr(hw, run, map) :
	      rk_rga_run_map_dmabuf(hw, run, map);
	if (ret) {
		rk_rga_mapping_release(hw, map);
		return ERR_PTR(ret);
	}
	/* Only from here on does it exist for anybody else. */
	mem->count++;

	return map;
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
